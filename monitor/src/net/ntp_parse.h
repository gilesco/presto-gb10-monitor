// Copyright (c) 2026 Dickson Chow (https://github.com/dicksondickson)
// SPDX-License-Identifier: MIT
#pragma once
#include <stddef.h>
#include <stdint.h>

// SNTP reply validation (RFC 4330), factored out of the query engine so the
// host tests can exercise it against crafted packets. Upstream v0.1.8
// accepts a reply only when it proves the server really answered *this*
// request — the same checks here.
namespace ntp {

// Validates a 48-byte SNTP server reply against the 8-byte transmit
// timestamp (the nonce) the client sent.
//
// Rejects: short packets, mode != 4 (server), stratum outside 1-15
// (0 is kiss-o'-death, 16 unsynchronised), and an originate timestamp that
// doesn't echo our nonce — so a replayed or spoofed datagram can't set the
// clock.
//
// On success: *unix_s is the server's transmit timestamp as Unix seconds
// (the 2036 rollover handled: a clear top bit means era 1), *frac_s its
// 32-bit fraction of a second.
bool validate(const uint8_t* resp, size_t len, const uint8_t nonce[8],
              uint32_t* unix_s, uint32_t* frac_s);

// Seconds between the NTP epoch (1900) and the Unix epoch (1970).
constexpr uint32_t NTP_UNIX_OFFSET = 2208988800u;

}  // namespace ntp
