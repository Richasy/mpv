#pragma once

#include <stdbool.h>
#include <stdint.h>

static inline bool mp_rife_slot_ready(int in_flight,
                                      uint64_t consumer_fence_value,
                                      uint64_t completed_fence_value)
{
    return !in_flight &&
           (!consumer_fence_value ||
            completed_fence_value >= consumer_fence_value);
}

struct mp_rife_output_spec {
    double pts;
    double duration;
    float  t;       // interpolation timestep in (0, 1) when !is_cur
    bool   is_cur;  // true -> copy source `cur` directly (no ML inference)
};

// Plan the output frames to emit for a source pair (prev_pts, cur_pts).
//
// When target_fps <= 0, emits `multiplier` evenly spaced outputs:
//   i = 1..N-1 interpolated at t = i/N, followed by `cur` (is_cur = true).
//
// When target_fps > 0, maintains a continuous output PTS cursor in
// `*next_pts_io` advancing by `1.0 / target_fps` and emits every output tick
// falling inside (prev_pts, cur_pts]. Ticks within 2% of `cur_pts` snap to
// the exact source `cur` frame (skipping ML inference). If the source frame
// interval is already <= the target interval (source FPS >= target FPS) or
// timestamps are invalid/discontinuous, emits only `cur`.
//
// Returns the number of specs written into `out` (in [0, max_out]).
static inline int mp_rife_plan_pair(double prev_pts, double cur_pts,
                                    double cur_duration, bool valid_pts,
                                    int multiplier, double target_fps,
                                    double *next_pts_io, bool *next_pts_valid,
                                    struct mp_rife_output_spec *out,
                                    int max_out)
{
    if (max_out <= 0 || !out)
        return 0;

    if (target_fps <= 0.0) {
        int n = multiplier;
        if (n < 2) n = 2;
        if (n > max_out) n = max_out;
        double dt = valid_pts ? (cur_pts - prev_pts) : 0.0;
        double step = (valid_pts && dt > 0.0) ? (dt / (double)n) : 0.0;
        for (int i = 1; i < n; i++) {
            out[i - 1] = (struct mp_rife_output_spec){
                .pts      = valid_pts ? (prev_pts + dt * ((double)i / (double)n))
                                      : cur_pts,
                .duration = step,
                .t        = (float)i / (float)n,
                .is_cur   = false,
            };
        }
        out[n - 1] = (struct mp_rife_output_spec){
            .pts      = cur_pts,
            .duration = cur_duration,
            .t        = 1.0f,
            .is_cur   = true,
        };
        return n;
    }

    const double out_step = 1.0 / target_fps;
    const double dt = valid_pts ? (cur_pts - prev_pts) : 0.0;

    // Invalid timestamps, discontinuity (> 1s gap), or source already >= target FPS:
    // emit `cur` verbatim (preserving its original PTS/duration) and re-anchor.
    if (!valid_pts || dt <= 0.0 || dt > 1.0 || dt <= out_step * 1.01) {
        if (next_pts_io && next_pts_valid) {
            if (valid_pts) {
                *next_pts_io = cur_pts + out_step;
                *next_pts_valid = true;
            } else {
                *next_pts_valid = false;
            }
        }
        out[0] = (struct mp_rife_output_spec){
            .pts      = cur_pts,
            .duration = (valid_pts && dt > 0.0) ? dt : cur_duration,
            .t        = 1.0f,
            .is_cur   = true,
        };
        return 1;
    }

    double next_pts = (next_pts_io && next_pts_valid && *next_pts_valid)
        ? *next_pts_io
        : (prev_pts + out_step);

    // Re-anchor if the cursor drifted behind prev_pts or far ahead of cur_pts.
    if (next_pts <= prev_pts + out_step * 1e-3 || next_pts > cur_pts + dt)
        next_pts = prev_pts + out_step;

    const double eps = out_step * 1e-3;
    const double snap_eps = 0.02;
    int count = 0;

    while (next_pts <= cur_pts + eps && count < max_out) {
        double tk = (next_pts - prev_pts) / dt;
        if (tk >= 1.0 - snap_eps) {
            out[count++] = (struct mp_rife_output_spec){
                .pts      = next_pts,
                .duration = out_step,
                .t        = 1.0f,
                .is_cur   = true,
            };
        } else {
            if (tk < snap_eps)
                tk = snap_eps;
            out[count++] = (struct mp_rife_output_spec){
                .pts      = next_pts,
                .duration = out_step,
                .t        = (float)tk,
                .is_cur   = false,
            };
        }
        next_pts += out_step;
    }

    if (next_pts_io && next_pts_valid) {
        *next_pts_io = next_pts;
        *next_pts_valid = true;
    }
    return count;
}

// Returns true when `mp_rife_plan_pair()` stopped at `max_out` with more
// target-fps ticks still falling inside `(prev_pts, cur_pts]`, signaling that
// the caller should retain `(prev, cur)` and drain the next bounded batch.
static inline bool mp_rife_pair_has_more_ticks(double cur_pts,
                                               bool valid_pts,
                                               double target_fps,
                                               double next_pts,
                                               bool next_pts_valid)
{
    if (target_fps <= 0.0 || !valid_pts || !next_pts_valid)
        return false;
    const double out_step = 1.0 / target_fps;
    return next_pts <= cur_pts + out_step * 1e-3;
}
