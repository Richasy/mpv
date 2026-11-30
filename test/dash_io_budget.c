/* SPDX-License-Identifier: LGPL-2.1-or-later */
#include <assert.h>
#include <stdio.h>
#include "stream/dash_io_budget.h"

int main(void)
{
    struct mp_dash_io_budget b = {0};
    assert(mp_dash_io_admit(&b, 100, 2, 32, 1));
    assert(mp_dash_io_take(&b, 16, 32));
    assert(mp_dash_io_admit(&b, 150, 2, 32, 1));
    assert(!mp_dash_io_admit(&b, 160, 2, 32, 1));
    assert(!mp_dash_io_take(&b, 17, 32) && b.body_bytes == 16);
    assert(mp_dash_io_take(&b, 16, 32));
    assert(!mp_dash_io_admit(&b, 160, 10, 32, 1));
    assert(mp_dash_io_time_ok(&b, INT64_C(1000000099), 1));
    assert(!mp_dash_io_admit(&b, INT64_C(1000000100), 0, 0, 1));
    assert(!mp_dash_io_time_ok(&b, 99, 1));
    assert(mp_dash_io_time_ok(&b, INT64_MAX, 0));
    b.body_bytes = UINT64_MAX - 1;
    assert(!mp_dash_io_take(&b, 2, 0));
    puts("DASH_IO_BUDGET_PASS");
    return 0;
}
