// Copyright (c) 2026 Dickson Chow (https://github.com/dicksondickson)
// SPDX-License-Identifier: MIT

#include "net/ntp_parse.h"

namespace ntp {

bool validate(const uint8_t* resp, size_t len, const uint8_t nonce[8],
              uint32_t* unix_s, uint32_t* frac_s) {
  if (!resp || !unix_s || !frac_s) return false;
  if (len < 48) return false;
  // First byte: leap indicator (2 bits) | version (3) | mode (3). The LI of
  // an alarm state is checked via the stratum, so only the mode matters here.
  if ((resp[0] & 0x07) != 4) return false;      // 4 = server
  const uint8_t stratum = resp[1];
  if (stratum < 1 || stratum > 15) return false;  // 0 = kiss-o'-death
  // Originate timestamp: the server copies our transmit timestamp there. A
  // request we didn't send (or one replayed from earlier) fails this check.
  if (__builtin_memcmp(resp + 24, nonce, 8) != 0) return false;
  const uint32_t secs =
      (uint32_t)resp[40] << 24 | (uint32_t)resp[41] << 16 | (uint32_t)resp[42] << 8 | resp[43];
  if (!secs) return false;
  // Era: the top bit of the 32-bit seconds field is set through era 0
  // (1968-2036) and clear in era 1 (2036 onward), whose seconds continue
  // from 2^32. Subtracting the 1900 offset converts either to Unix time.
  *unix_s = secs + (secs & 0x80000000u ? 0 : (uint64_t)1 << 32) - NTP_UNIX_OFFSET;
  *frac_s =
      (uint32_t)resp[44] << 24 | (uint32_t)resp[45] << 16 | (uint32_t)resp[46] << 8 | resp[47];
  return true;
}

}  // namespace ntp
