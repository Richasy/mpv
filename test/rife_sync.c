#include <assert.h>
#include <stdint.h>

#include "video/filter/rife_sync.h"

static void assert_near(double a, double b, double eps)
{
    double d = a - b;
    assert((d < 0.0 ? -d : d) <= eps);
}

int main(void)
{
    assert(mp_rife_slot_ready(0, 0, 0));
    assert(!mp_rife_slot_ready(1, 0, UINT64_MAX));
    assert(!mp_rife_slot_ready(0, 42, 41));
    assert(mp_rife_slot_ready(0, 42, 42));
    assert(mp_rife_slot_ready(0, 42, 43));

    struct mp_rife_output_spec specs[16];
    double next_pts = 0.0;
    bool next_valid = false;

    // Integer multiplier mode (3x)
    int n = mp_rife_plan_pair(1.0, 1.0 + 1.0 / 24.0, 1.0 / 24.0, true,
                              3, 0.0, &next_pts, &next_valid, specs, 16);
    assert(n == 3);
    assert(!specs[0].is_cur && !specs[1].is_cur && specs[2].is_cur);
    assert_near(specs[0].t, 1.0 / 3.0, 1e-5);
    assert_near(specs[1].t, 2.0 / 3.0, 1e-5);
    assert_near(specs[2].pts, 1.0 + 1.0 / 24.0, 1e-9);

    // 24fps -> 60Hz (2.5x): pair 1 emits t=0.4, 0.8; pair 2 emits t=0.2, 0.6, cur(1.0)
    next_pts = 1.0 / 60.0;
    next_valid = true;
    n = mp_rife_plan_pair(0.0, 1.0 / 24.0, 1.0 / 24.0, true,
                          2, 60.0, &next_pts, &next_valid, specs, 16);
    assert(n == 2);
    assert(!specs[0].is_cur && !specs[1].is_cur);
    assert_near(specs[0].t, 0.4, 1e-5);
    assert_near(specs[1].t, 0.8, 1e-5);
    assert_near(specs[0].pts, 1.0 / 60.0, 1e-9);
    assert_near(specs[1].pts, 2.0 / 60.0, 1e-9);

    n = mp_rife_plan_pair(1.0 / 24.0, 2.0 / 24.0, 1.0 / 24.0, true,
                          2, 60.0, &next_pts, &next_valid, specs, 16);
    assert(n == 3);
    assert(!specs[0].is_cur && !specs[1].is_cur && specs[2].is_cur);
    assert_near(specs[0].t, 0.2, 1e-5);
    assert_near(specs[1].t, 0.6, 1e-5);
    assert_near(specs[2].pts, 5.0 / 60.0, 1e-9);

    // 24fps -> 144Hz (6x): 5 interpolated frames + 1 snapped source cur
    next_pts = 1.0 / 144.0;
    next_valid = true;
    n = mp_rife_plan_pair(0.0, 1.0 / 24.0, 1.0 / 24.0, true,
                          2, 144.0, &next_pts, &next_valid, specs, 16);
    assert(n == 6);
    for (int i = 0; i < 5; i++) {
        assert(!specs[i].is_cur);
        assert_near(specs[i].t, (i + 1) / 6.0, 1e-5);
    }
    assert(specs[5].is_cur);

    // High refresh 24fps -> 360Hz (15x): fits inside capacity 16 with zero dropped ticks
    next_pts = 1.0 / 360.0;
    next_valid = true;
    n = mp_rife_plan_pair(0.0, 1.0 / 24.0, 1.0 / 24.0, true,
                          2, 360.0, &next_pts, &next_valid, specs, 16);
    assert(n == 15);
    assert(!mp_rife_pair_has_more_ticks(1.0 / 24.0, true, 360.0, next_pts, next_valid));
    for (int i = 0; i < 15; i++)
        assert_near(specs[i].pts, (i + 1) / 360.0, 1e-9);
    assert(specs[14].is_cur);

    // VFR double-duration frame (2/24s at 360Hz = 30 ticks): drained across two bounded batches
    // with zero dropped ticks when caller retains (prev, cur) while mp_rife_pair_has_more_ticks().
    next_pts = 1.0 / 360.0;
    next_valid = true;
    int total_vfr = 0;
    while (total_vfr == 0 || mp_rife_pair_has_more_ticks(2.0 / 24.0, true, 360.0, next_pts, next_valid)) {
        int batch = mp_rife_plan_pair(0.0, 2.0 / 24.0, 2.0 / 24.0, true,
                                      2, 360.0, &next_pts, &next_valid, specs, 16);
        assert(batch > 0);
        for (int i = 0; i < batch; i++) {
            total_vfr++;
            assert_near(specs[i].pts, (double)total_vfr / 360.0, 1e-9);
        }
    }
    assert(total_vfr == 30);
    assert(specs[13].is_cur);

    // Invalid prev PTS must preserve valid cur PTS (never fabricate 0.0)
    next_valid = true;
    n = mp_rife_plan_pair(-1e30, 120.0, 1.0 / 24.0, false,
                          2, 60.0, &next_pts, &next_valid, specs, 16);
    assert(n == 1 && specs[0].is_cur);
    assert_near(specs[0].pts, 120.0, 1e-9);
    assert(!next_valid);

    // Source already >= target FPS (60fps on 60Hz): zero ML inference, emit cur only
    next_valid = false;
    n = mp_rife_plan_pair(0.0, 1.0 / 60.0, 1.0 / 60.0, true,
                          2, 60.0, &next_pts, &next_valid, specs, 16);
    assert(n == 1 && specs[0].is_cur);

    // Discontinuity (>1s gap): re-anchor and emit cur only
    n = mp_rife_plan_pair(1.0, 3.5, 1.0 / 24.0, true,
                          2, 60.0, &next_pts, &next_valid, specs, 16);
    assert(n == 1 && specs[0].is_cur);

    return 0;
}
