// Copyright (c) 2026 Dickson Chow (https://github.com/dicksondickson)
// SPDX-License-Identifier: MIT

// SNTP reply validation (net/ntp_parse.cpp) against crafted packets: the
// nonce echo, mode and stratum checks that stop a replayed or spoofed
// datagram from setting the clock, plus the 2036 era rollover.
#include <unity.h>

#include <string.h>

#include "net/ntp_parse.h"

void setUp() {}
void tearDown() {}

static uint8_t good[48];  // a valid server reply: mode 4, stratum 2, echoing nonce

static void makeGood() {
  memset(good, 0, sizeof good);
  good[0] = 0x24;  // LI=0, VN=4, mode=4 (server)
  good[1] = 2;     // stratum 2
  const uint8_t nonce[8] = {0xAA, 0x55, 0x01, 0x02, 0x03, 0x04, 0x05, 0x06};
  memcpy(good + 24, nonce, 8);   // originate: echoes our transmit timestamp
  good[40] = 0xEE;               // NTP seconds 4003225440 (0xEE9C5F60) =
  good[41] = 0x9C;               //   unix 1794236640 (2026-11-09 15:04 UTC),
  good[42] = 0x5F;               //   era 0 (top bit set). Verified with date(1).
  good[43] = 0x60;
}

static void test_valid_reply() {
  makeGood();
  uint32_t unix_s, frac_s;
  TEST_ASSERT_TRUE(ntp::validate(good, sizeof good, good + 24, &unix_s, &frac_s));
  // 0x6AFC9AE0 has the top bit set (era 0): unix = secs - 2208988800.
  TEST_ASSERT_EQUAL_UINT32(1794236640, unix_s);
}

static void test_rejects_replay_and_spoof() {
  makeGood();
  const uint8_t other_nonce[8] = {1, 2, 3, 4, 5, 6, 7, 8};
  uint32_t unix_s, frac_s;
  // A different nonce than the one we sent: not our request's answer.
  TEST_ASSERT_FALSE(ntp::validate(good, sizeof good, other_nonce, &unix_s, &frac_s));
}

static void test_rejects_wrong_mode_and_stratum() {
  makeGood();
  uint32_t unix_s, frac_s;
  good[0] = 0x23;  // mode 3 (client): servers don't send this
  TEST_ASSERT_FALSE(ntp::validate(good, sizeof good, good + 24, &unix_s, &frac_s));
  good[0] = 0x20;  // version 0
  TEST_ASSERT_FALSE(ntp::validate(good, sizeof good, good + 24, &unix_s, &frac_s));
  good[0] = 0x24;
  good[1] = 0;    // kiss-o'-death
  TEST_ASSERT_FALSE(ntp::validate(good, sizeof good, good + 24, &unix_s, &frac_s));
  good[1] = 16;   // unsynchronised
  TEST_ASSERT_FALSE(ntp::validate(good, sizeof good, good + 24, &unix_s, &frac_s));
}

static void test_rejects_short_packet_and_null() {
  makeGood();
  uint32_t unix_s, frac_s;
  const uint8_t nonce[8] = {};
  TEST_ASSERT_FALSE(ntp::validate(good, 47, nonce, &unix_s, &frac_s));  // truncated
  TEST_ASSERT_FALSE(ntp::validate(nullptr, 48, nonce, &unix_s, &frac_s));
  good[43] = 0;  // zero seconds: no real timestamp
  TEST_ASSERT_FALSE(ntp::validate(good, sizeof good, nonce, &unix_s, &frac_s));
}

static void test_2036_rollover() {
  makeGood();
  // Era 1 (top bit clear): seconds continue from 2^32. A server just past
  // the 2036 rollover sends e.g. 0x00000001 and the converter must land at
  // 2^32 + 1 - 2208988800.
  good[40] = 0; good[41] = 0; good[42] = 0; good[43] = 1;
  uint32_t unix_s, frac_s;
  TEST_ASSERT_TRUE(ntp::validate(good, sizeof good, good + 24, &unix_s, &frac_s));
  TEST_ASSERT_EQUAL_UINT32((1ULL << 32) + 1 - 2208988800ULL, unix_s);
}

int main() {
  UNITY_BEGIN();
  RUN_TEST(test_valid_reply);
  RUN_TEST(test_rejects_replay_and_spoof);
  RUN_TEST(test_rejects_wrong_mode_and_stratum);
  RUN_TEST(test_rejects_short_packet_and_null);
  RUN_TEST(test_2036_rollover);
  return UNITY_END();
}
