// Copyright (c) 2026 Dickson Chow (https://github.com/dicksondickson)
// SPDX-License-Identifier: MIT
#pragma once
#include <stddef.h>
#include <stdint.h>

// Our own SNTP query engine (upstream v0.1.8), async over lwIP's raw UDP
// API — the port of upstream's blocking socket version, which would stall
// this board's cooperative main loop (touch + watchdog) for up to a second.
// Semantics are upstream's: the poller drives the query in the gap after a
// poll, so the NTP datagram is never on the air together with a metrics
// request. Servers and interval come from NTP_SERVERS / NTP_SYNC_H
// (config.h via app_config.h).
namespace ntp {

// Kicks a query to servers[index] (0-based). Returns false while a query is
// already in flight (its result hasn't been collected).
bool start(unsigned index);

bool busy();

// True when the query finished (any outcome); exactly one true per query.
// ok says whether the clock was set; ms is the total query time.
bool poll(bool& ok, uint32_t& ms);

// Deadline checks; call from the main loop (same shape as http::task()):
// turns an unanswered query into a failure once its 800 ms window passes.
void task();

// Recovery hatch, same contract as http::reset(): abort any in-flight
// query and return to idle.
void reset();

// Collects the validated clock fix from the last successful query: the
// Unix epoch seconds and the boot-time it was read at. Returns false when
// the last query failed (or hasn't run).
bool takeFix(uint32_t& epoch_s, uint32_t& at_ms);

}  // namespace ntp
