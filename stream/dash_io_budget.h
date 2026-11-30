/* SPDX-License-Identifier: LGPL-2.1-or-later */
#pragma once
#include <stdbool.h>
#include <stdint.h>

// One curl worker owns this state across both typed tracks, seeks and retries.
// Zero limits leave the ordinary playback path unchanged.
struct mp_dash_io_budget {
    uint64_t requests, body_bytes;
    int64_t first_request_ns;
    bool started;
};

static inline bool mp_dash_io_time_ok(const struct mp_dash_io_budget *b,
                                      int64_t now, int seconds)
{
    return !seconds || !b->started ||
        (now >= b->first_request_ns && now - b->first_request_ns <
         (int64_t)seconds * INT64_C(1000000000));
}

static inline bool mp_dash_io_admit(struct mp_dash_io_budget *b, int64_t now,
                                    unsigned max_requests, uint64_t max_bytes, int seconds)
{
    if (!mp_dash_io_time_ok(b, now, seconds) ||
        (max_requests && b->requests >= max_requests) ||
        (max_bytes && b->body_bytes >= max_bytes))
        return false;
    if (!b->started) {
        b->started = true;
        b->first_request_ns = now;
    }
    b->requests++;
    return true;
}

static inline bool mp_dash_io_take(struct mp_dash_io_budget *b, uint64_t bytes,
                                   uint64_t max_bytes)
{
    if (UINT64_MAX - b->body_bytes < bytes ||
        (max_bytes && (b->body_bytes > max_bytes || bytes > max_bytes - b->body_bytes)))
        return false;
    b->body_bytes += bytes;
    return true;
}
