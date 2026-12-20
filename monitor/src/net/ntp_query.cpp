// Copyright (c) 2026 Dickson Chow (https://github.com/dicksondickson)
// SPDX-License-Identifier: MIT

// One SNTP client query (RFC 4330) at a time, over lwIP's raw UDP API. The
// poller calls start() in the gap after a poll and poll() from the main
// loop; the datagram never overlaps a metrics request (upstream v0.1.8).
// The reply's nonce echo, mode and stratum are checked by net/ntp_parse.cpp
// before the clock is set.

#include "net/ntp_query.h"

#include "app_config.h"
#include "serial_log.h"

#include <string.h>

#include "lwip/dns.h"
#include "lwip/pbuf.h"
#include "lwip/udp.h"
#include "net/ntp_parse.h"
#include "pico/rand.h"
#include "pico/stdlib.h"

namespace ntp {

namespace {

constexpr uint32_t REPLY_MS = 800;  // answer must land within this

enum class State : uint8_t { IDLE, DNS, QUERY, DONE };

State g_state = State::IDLE;
udp_pcb* g_pcb = nullptr;
ip_addr_t g_server;
uint8_t g_nonce[8];  // our transmit timestamp: the server must echo it
uint32_t g_start_ms = 0, g_activity_ms = 0;
bool g_ok = false;
bool g_result_valid = false;
uint32_t g_result_ms = 0;

uint32_t ms_now() { return to_ms_since_boot(get_absolute_time()); }

// Where the validated answer lands; wifi.cpp collects it on poll().
uint32_t g_fix_epoch_s = 0, g_fix_at_ms = 0;
bool g_have_fix = false;

void finish(bool ok) {
  if (g_state == State::DONE) return;
  g_ok = ok;
  g_result_ms = ms_now() - g_start_ms;
  g_result_valid = true;
  g_state = State::DONE;
  if (g_pcb) {
    udp_remove(g_pcb);  // detaches our recv callback
    g_pcb = nullptr;
  }
}

void recv_cb(void*, udp_pcb*, pbuf* p, const ip_addr_t*, u16_t) {
  if (g_state != State::QUERY) {  // late or unsolicited datagram
    if (p) pbuf_free(p);
    return;
  }
  uint8_t resp[48];
  const uint16_t n = p ? (p->tot_len < sizeof resp ? p->tot_len : sizeof resp) : 0;
  if (p && n) pbuf_copy_partial(p, resp, n, 0);
  pbuf_free(p);

  uint32_t unix_s, frac_s;
  if (!ntp::validate(resp, n, g_nonce, &unix_s, &frac_s)) return;
  // A bad datagram (replay, spoof, kiss-o'-death) leaves us waiting until
  // the timeout — the real answer may still arrive.
  g_fix_epoch_s = unix_s;
  g_fix_at_ms = ms_now();
  g_have_fix = true;
  finish(true);
}

void dns_cb(const char*, const ip_addr_t* addr, void*) {
  if (g_state != State::DNS) return;  // timed out / stale callback
  if (!addr || ip_addr_isany(addr)) {
    finish(false);
    return;
  }
  g_server = *addr;
  g_pcb = udp_new();
  if (!g_pcb || udp_bind(g_pcb, IP_ADDR_ANY, 0) != ERR_OK) {
    finish(false);
    return;
  }
  udp_recv(g_pcb, recv_cb, nullptr);

  // 48-byte client request: LI=0 (no warning), VN=4, Mode=3 (client).
  pbuf* out = pbuf_alloc(PBUF_TRANSPORT, 48, PBUF_RAM);
  if (!out) {
    finish(false);
    return;
  }
  uint8_t* req = (uint8_t*)out->payload;
  memset(req, 0, 48);
  req[0] = 0x23;
  for (uint8_t& b : g_nonce) b = (uint8_t)get_rand_32();
  memcpy(req + 40, g_nonce, sizeof g_nonce);  // transmit timestamp
  g_start_ms = g_activity_ms = ms_now();
  const err_t e = udp_sendto(g_pcb, out, &g_server, 123);
  pbuf_free(out);
  if (e != ERR_OK) {
    finish(false);
    return;
  }
  g_state = State::QUERY;
}

}  // namespace

bool start(unsigned index) {
  if (g_state != State::IDLE) return false;
  g_result_valid = false;
  g_state = State::DNS;
  const char* host = kNtpServers[index < kNtpServerCount ? index : 0];
  const err_t e = dns_gethostbyname(host, &g_server, dns_cb, nullptr);
  if (e == ERR_OK) {
    dns_cb(host, &g_server, nullptr);  // numeric or cached: query immediately
  } else if (e != ERR_INPROGRESS) {
    finish(false);
  }
  return true;
}

bool busy() { return g_state == State::DNS || g_state == State::QUERY; }

void task() {
  if (g_state == State::QUERY && (int32_t)(ms_now() - g_activity_ms) > (int32_t)REPLY_MS) {
    finish(false);  // no answer in time
  }
}

bool poll(bool& ok, uint32_t& ms) {
  task();
  if (!g_result_valid) return false;
  g_result_valid = false;
  g_state = State::IDLE;
  ok = g_ok;
  ms = g_result_ms;
  return true;
}

void reset() {
  if (g_state != State::IDLE && g_state != State::DONE) finish(false);
  g_result_valid = false;
  g_state = State::IDLE;
}

// Wifi.cpp's sync scheduler collects the fix through these.
bool takeFix(uint32_t& epoch_s, uint32_t& at_ms) {
  if (!g_have_fix) return false;
  g_have_fix = false;
  epoch_s = g_fix_epoch_s;
  at_ms = g_fix_at_ms;
  return true;
}

}  // namespace ntp
