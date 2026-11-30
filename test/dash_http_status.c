/* SPDX-License-Identifier: LGPL-2.1-or-later */
#include <assert.h>
#include <stdio.h>
#include "stream/dash_http.h"

int main(void)
{
    mpv_dash_failure_origin origin;
    for (int status = 500; status <= 599; status++) {
        for (int nonzero = 0; nonzero <= 1; nonzero++) {
            assert(mp_dash_curl_status(status, nonzero, true, &origin) == MPV_DASH_FAILURE_HTTP_STATUS);
            assert(origin == MPV_DASH_ORIGIN_HTTP_SERVER_STATUS);
        }
    }
    assert(mp_dash_curl_status(200, true, false, &origin) == MPV_DASH_FAILURE_HTTP_RANGE);
    assert(origin == MPV_DASH_ORIGIN_NONZERO_OFFSET);
    assert(mp_dash_curl_status(416, false, true, &origin) == MPV_DASH_FAILURE_HTTP_RANGE);
    assert(origin == MPV_DASH_ORIGIN_CONSUMER_WINDOW);
    assert(mp_dash_curl_status(206, true, true, &origin) == MPV_DASH_FAILURE_NONE);
    assert(mp_dash_curl_status(401, true, true, &origin) == MPV_DASH_FAILURE_HTTP_AUTH);
    assert(mp_dash_curl_status(403, true, true, &origin) == MPV_DASH_FAILURE_HTTP_AUTH);
    assert(mp_dash_curl_status(412, true, true, &origin) == MPV_DASH_FAILURE_HTTP_RISK);
    puts("DASH_HTTP_STATUS_PASS");
    return 0;
}
