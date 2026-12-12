// Copyright (c) 2026 Dickson Chow (https://github.com/dicksondickson)
// SPDX-License-Identifier: MIT

// Wi-Fi + SNTP on the Presto's CYW43 (Pico W-class radio), replacing the
// ESP32 WiFi.h implementation. Station mode with retry; the link state
// machine matches upstream's semantics (JOINING / CANT_JOIN / LOST). The
// header clock comes from SNTP (started once the link is up) evaluated
// through a POSIX TZ string (net/posix_tz.cpp).

#include "net/wifi.h"

#include <cstdio>
#include <cstring>

#include "app_config.h"
#include "serial_log.h"
#include "lwip/apps/sntp.h"
#include "lwip/dhcp.h"
#include "lwip/dns.h"
#include "net/posix_tz.h"
#include "net/ntp_query.h"
#include "net/http_get.h"
#include "ui/fmt.h"
#include "pico/cyw43_arch.h"
#include "pico/stdlib.h"
#include "pico/time.h"

namespace net {

namespace {

bool g_enabled = false;
bool g_ever_up = false;
bool g_sntp_started = false;
uint32_t g_begin_ms = 0;
uint32_t g_retry_at_ms = 0;
char g_ssid[33] = "";
char g_pass[65] = "";

// SNTP epoch, and the boot-time it was set at (for interpolation).
volatile uint32_t g_epoch_sec = 0;
volatile uint32_t g_epoch_ms = 0;

posix_tz::Rules g_tz;

uint32_t ms() { return to_ms_since_boot(get_absolute_time()); }

constexpr uint32_t RETRY_MS = 10000;  // re-issue the join while down

// Applies WIFI_GATEWAY once, if DHCP bound an address but no usable router.
static void checkGateway() {
  static bool checked = false;
  if (checked || !g_enabled) return;
  struct netif* n = netif_default;
  // dhcp_supplied_address: only trust the fields once DHCP has actually
  // bound — mid-negotiation the netif fields hold transient values.
  if (!n || !netif_is_up(n) || !dhcp_supplied_address(n)) return;
  checked = true;
  const ip4_addr_t* gw = netif_ip4_gw(n);
  // Bogus router offers happen (seen on this AP: gw == netmask ==
  // 255.255.255.0): treat them like no gateway at all so the configured
  // fallback applies — off-subnet destinations would otherwise fail at ARP.
  const bool bogus = ip4_addr_isany_val(*gw) || ip4_addr_eq(gw, netif_ip4_netmask(n)) ||
                     ip4_addr_isbroadcast(gw, n);
  if (bogus) {
    ip4_addr_t fallback;
    if (ipaddr_aton(WIFI_GATEWAY, &fallback)) {
      netif_set_gw(n, &fallback);
      LOGF("wifi: DHCP gateway %s unusable, set %s\n", ipaddr_ntoa(gw), WIFI_GATEWAY);
    } else {
      LOGF("wifi: DHCP gateway %s unusable, WIFI_GATEWAY unparseable\n", ipaddr_ntoa(gw));
    }
  } else {
    // ipaddr_ntoa() returns ONE static buffer: snapshot each address before
    // printing, or all three %s show the last-converted value.
    char ip_s[16], gw_s[16], nm_s[16];
    snprintf(ip_s, sizeof ip_s, "%s", ip4addr_ntoa(netif_ip4_addr(n)));
    snprintf(gw_s, sizeof gw_s, "%s", ip4addr_ntoa(gw));
    snprintf(nm_s, sizeof nm_s, "%s", ip4addr_ntoa(netif_ip4_netmask(n)));
    LOGF("wifi: ip %s gw %s nm %s\n", ip_s, gw_s, nm_s);
  }
  stdio_flush();
}

// M2 diagnostics: set to 1 to trace every firmware event (auth/link/psk_sup
// + reasons) and every received Ethernet frame. Off for normal running.
#define WIFI_EVENT_TRACE 0

void maintainJoin() {
  if (!g_enabled) return;
  const uint32_t now = ms();
  const int status = cyw43_wifi_link_status(&cyw43_state, CYW43_ITF_STA);
  static int last_status = -99;
  if (status != last_status) {  // transition log: idle → join → up (or failure)
    LOGF("wifi: link status %d at %u ms\n", status, now);
    last_status = status;
  }
  static uint32_t last_diag = 0;  // M2 diagnostics: join state machine + host-wake line
#if WIFI_EVENT_TRACE
  if (now - last_diag >= 3000) {
    last_diag = now;
    const ip4_addr_t* a = netif_default ? netif_ip4_addr(netif_default) : nullptr;
    LOGF("wifi: diag join_state=0x%04x host_wake=%d tcpip_status=%d ip=%s dhcp=%d\n",
           cyw43_state.wifi_join_state, (int)gpio_get(CYW43_PIN_WL_HOST_WAKE),
           cyw43_tcpip_link_status(&cyw43_state, CYW43_ITF_STA),
           a ? ip4addr_ntoa(a) : "(no netif)",
           (int)dhcp_supplied_address(netif_default));
    stdio_flush();
  }
#else
  (void)last_diag;
#endif
  if (up()) {
    g_retry_at_ms = 0;
    return;
  }
  if ((int32_t)(now - g_retry_at_ms) < 0) return;
  g_retry_at_ms = now + RETRY_MS;
  // JOIN/NOIP: a join attempt is still in flight; retry only on terminal states.
  if (status == CYW43_LINK_JOIN || status == CYW43_LINK_NOIP) return;
  LOGF("wifi: (re)joining \"%s\" (link status %d)\n", g_ssid, status);
  cyw43_arch_wifi_connect_async(g_ssid, g_pass[0] ? g_pass : nullptr, CYW43_AUTH_WPA2_AES_PSK);
}

// Time sync (upstream v0.1.8): our own SNTP query instead of lwIP's
// background client, which sends whenever its timer fires — overlapping a
// metrics request on this single-radio board. The poller drives it through
// syncTimeIfDue() in the gap after a poll (net/ntp_query.cpp does the
// datagram work asynchronously; a query blocks nothing here). Servers and
// interval: NTP_SERVERS / NTP_SYNC_H in config.h (app_config.h).
constexpr uint32_t NTP_SYNC_MS = NTP_SYNC_H * 60u * 60 * 1000;  // after a good answer
constexpr uint32_t NTP_RETRY_MS = 60u * 1000;           // after a failure; doubles per failure…
constexpr uint32_t NTP_RETRY_MAX_MS = 60u * 60 * 1000;  // …up to this
constexpr uint32_t NTP_RETRY_COUNT_MAX = 6;             // 1 min << 6 == 1 h

bool g_sync_tried = false;  // a query has gone out since boot
uint32_t g_sync_at = 0;     // boot-time of the next query
uint32_t g_sync_fails = 0;
uint8_t g_sync_host = 0;    // index into kNtpServers
bool g_sync_in_flight = false;  // a query the scheduler hasn't accounted yet
bool g_ntp_ok = false;          // its outcome (from ntp::poll)
uint32_t g_ntp_ms = 0;

}  // namespace

// Time sync scheduler (upstream v0.1.8, public API): the poller drives it —
// syncTimeIfDue() in the gap after a poll, timeSyncBusy() gating the next
// metrics request. serviceTimeSync() is called from the main loop via
// link() and collects the async engine's results.
namespace {

// Drives the async query engine and applies the fix it returns. Called from
// the main loop via link() (any state), and its *start* decision only fires
// from syncTimeIfDue() in the poller's gap.
void serviceTimeSync() {
  // Collect a fix from a finished query (clock set exactly once per query).
  uint32_t epoch_s, at_ms;
  if (ntp::takeFix(epoch_s, at_ms)) {
    g_epoch_sec = epoch_s;
    g_epoch_ms = at_ms;
    LOGF("ntp: clock set from %s\n", kNtpServers[g_sync_host]);
  }
  if (!g_sync_in_flight) return;
  // The query's outcome: poll() returns true exactly once per query — when
  // it has finished (answer, DNS failure or the 800 ms deadline). It also
  // moves the engine from DONE back to IDLE, so it must be called even
  // though busy() has already gone false: skipping it left the in-flight
  // flag set forever and the metrics request deferred for good.
  if (!ntp::poll(g_ntp_ok, g_ntp_ms)) return;  // still on the air
  g_sync_in_flight = false;
  // Upstream's schedule: interval after success; 1 min doubling per failure,
  // capped at 1 h, moving on to the next server.
  uint32_t wait;
  if (g_ntp_ok) {
    g_sync_fails = 0;
    wait = NTP_SYNC_MS;
    LOGF("ntp: %s ok, %u ms, next sync in %u h\n", kNtpServers[g_sync_host],
         g_ntp_ms, (unsigned)(wait / 3600000));
  } else {
    wait = NTP_RETRY_MS << (g_sync_fails < NTP_RETRY_COUNT_MAX ? g_sync_fails : NTP_RETRY_COUNT_MAX);
    if (g_sync_fails < NTP_RETRY_COUNT_MAX) g_sync_fails++;
    if (wait > NTP_RETRY_MAX_MS) wait = NTP_RETRY_MAX_MS;
    g_sync_host = (g_sync_host + 1) % kNtpServerCount;
    LOGF("ntp: %s failed (%u ms), next try %s in %u min\n", kNtpServers[(g_sync_host + kNtpServerCount - 1) % kNtpServerCount],
         g_ntp_ms, kNtpServers[g_sync_host], (unsigned)(wait / 60000));
  }
  g_sync_at = ms() + wait;
}

void syncTimeIfDue() {
  if (!g_enabled || !up()) return;
  // First sync as soon as the link is up; after that, only when due.
  if (g_sync_tried && (int32_t)(ms() - g_sync_at) < 0) return;
  if (ntp::busy() || g_sync_in_flight) return;
  if (http::busy()) return;  // never on the air with a metrics request
  if (!ntp::start(g_sync_host)) return;
  g_sync_tried = true;
  g_sync_in_flight = true;
}

}  // namespace

void service() { maintainJoin(); }

WifiLink link() {
  if (!g_enabled) return WifiLink::CANT_JOIN;
  maintainJoin();
  checkGateway();
  if (up()) {
    g_ever_up = true;
    serviceTimeSync();
    return WifiLink::UP;
  }
  if (g_ever_up) return WifiLink::LOST;
  return ms() - g_begin_ms < JOIN_GRACE_MS ? WifiLink::JOINING : WifiLink::CANT_JOIN;
}

void syncTimeIfDue() {
  if (!g_enabled || !up()) return;
  // First sync as soon as the link is up; after that, only when due.
  if (g_sync_tried && (int32_t)(ms() - g_sync_at) < 0) return;
  if (ntp::busy() || g_sync_in_flight) return;
  if (http::busy()) return;  // never on the air with a metrics request
  if (!ntp::start(g_sync_host)) return;
  g_sync_tried = true;
  g_sync_in_flight = true;
}

bool timeSyncBusy() { return g_sync_in_flight; }

void begin(const char* ssid, const char* pass, const char* tz, const char* hostname) {
  if (!ssid || !ssid[0]) {
    LOGF("wifi: no SSID configured (include/config.h), staying offline\n");
    return;
  }
  snprintf(g_ssid, sizeof g_ssid, "%s", ssid);
  snprintf(g_pass, sizeof g_pass, "%s", pass ? pass : "");
  if (!posix_tz::parse(tz, g_tz)) LOGF("wifi: could not parse TZ \"%s\"; clock stays UTC-less\n", tz);

  // UK country code: the WORLDWIDE default leaves channels 12-13 passive-only,
  // and association then stalls forever on routers parked there.
  if (cyw43_arch_init_with_country(CYW43_COUNTRY_UK)) {
    LOGF("wifi: cyw43_arch_init failed\n");
    return;
  }
  cyw43_arch_enable_sta_mode();
  // Name the board gives the router via DHCP (upstream v0.1.2); lwIP's
  // DHCP client sends it in the host-name option of every request.
  if (hostname && hostname[0]) netif_set_hostname(&cyw43_state.netif[CYW43_ITF_STA], hostname);
#if WIFI_EVENT_TRACE
  // Dump every firmware event: invaluable for bring-up, far too chatty to run.
  cyw43_state.trace_flags |= CYW43_TRACE_ASYNC_EV;
#endif
  g_enabled = true;
  g_begin_ms = ms();
  // Issue the join immediately: MicroPython's Presto module brings Wi-Fi up
  // *before* the display scanout starts ("WiFi - must happen before Presto
  // bringup"), and joining after the panel is live stalls at LINK_JOIN.
  g_retry_at_ms = ms() + RETRY_MS;  // service() takes over retries from here
  cyw43_arch_wifi_connect_async(g_ssid, g_pass[0] ? g_pass : nullptr, CYW43_AUTH_WPA2_AES_PSK);
  LOGF("wifi: connecting to \"%s\"\n", ssid);
}

bool up() {
  // The poll arch does all Wi-Fi/lwIP processing here, synchronously: no
  // IRQ worker. Called from the main loop (~1 kHz) and on every redraw.
  if (g_enabled) cyw43_arch_poll();
  // NOTE: cyw43_wifi_link_status() never reports UP for the STA interface —
  // it only maps the join state machine, which resets to ACTIVE on success.
  // The authoritative signal (netif up + link up + IP acquired) is here:
  return g_enabled && cyw43_tcpip_link_status(&cyw43_state, CYW43_ITF_STA) == CYW43_LINK_UP;
}

bool configured() {
  return up() && netif_default && dhcp_supplied_address(netif_default);
}

void info(char* ip, size_t ip_len, int8_t* bars) {
  if (!up()) {
    ip[0] = '\0';
    *bars = -1;
    return;
  }
  const ip4_addr_t* a = netif_ip4_addr(netif_default);
  snprintf(ip, ip_len, "%s", a ? ip4addr_ntoa(a) : "");
  int32_t rssi = 0;
  cyw43_wifi_get_rssi(&cyw43_state, &rssi);
  *bars = rssi >= -55 ? 4 : rssi >= -67 ? 3 : rssi >= -75 ? 2 : rssi >= -85 ? 1 : 0;
}

int rssi() {
  int32_t r = 0;
  if (up()) cyw43_wifi_get_rssi(&cyw43_state, &r);
  return (int)r;
}

void clock(char* out, size_t len) {
  out[0] = '\0';
  if (!g_enabled || !g_epoch_sec) return;
  const uint64_t now = ms();
  uint64_t utc = g_epoch_sec;
  if (now > g_epoch_ms) utc += (now - g_epoch_ms) / 1000;
  // Reject nonsense (SNTP not set yet / pre-2024 board clock)
  if (utc < 1704067200ull || utc > 4102444800ull) return;
  struct tm t;
  if (!posix_tz::to_local(g_tz, utc, &t)) return;
  // "09-Nov-26" (fmt::date): the spelled-out month makes the day/month order
  // self-evident — the old MM-DD-YY read as 9th November in the US and as
  // 11th September in the UK. Date first, then 12-hour time.
  char time[16];
  int hour12 = t.tm_hour % 12;
  if (hour12 == 0) hour12 = 12;
  snprintf(time, sizeof time, "%d:%02d:%02d %s", hour12, t.tm_min, t.tm_sec,
           t.tm_hour < 12 ? "AM" : "PM");
  snprintf(out, len, "%s %s", fmt::date(t.tm_year + 1900, t.tm_mon + 1, t.tm_mday).s,
           time);
}

}  // namespace net
