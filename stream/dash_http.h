/* Typed media response admission and strict numeric Content-Range parsing. */
#pragma once
#include <stdbool.h>
#include <stdint.h>
#include <limits.h>
#include <string.h>
#include "mpv/client.h"

static inline mpv_dash_source_failure mp_dash_curl_status(
    int status, bool nonzero_offset, bool bounded_window, mpv_dash_failure_origin *origin)
{
    *origin = MPV_DASH_ORIGIN_OTHER;
    if (status == 401 || status == 403)
        return MPV_DASH_FAILURE_HTTP_AUTH;
    if (status == 412)
        return MPV_DASH_FAILURE_HTTP_RISK;
    if (status >= 300 && status < 400) {
        *origin = MPV_DASH_ORIGIN_REDIRECT;
        return MPV_DASH_FAILURE_HTTP_STATUS;
    }
    // A server error has no media range to validate, even on a continuation.
    if (status >= 500 && status <= 599) {
        *origin = MPV_DASH_ORIGIN_HTTP_SERVER_STATUS;
        return MPV_DASH_FAILURE_HTTP_STATUS;
    }
    if (status != 206 && nonzero_offset) {
        *origin = MPV_DASH_ORIGIN_NONZERO_OFFSET;
        return MPV_DASH_FAILURE_HTTP_RANGE;
    }
    if (status == 416 && bounded_window) {
        *origin = MPV_DASH_ORIGIN_CONSUMER_WINDOW;
        return MPV_DASH_FAILURE_HTTP_RANGE;
    }
    return MPV_DASH_FAILURE_NONE;
}

static inline bool mp_dash_http_number(const char **at, uint64_t *value)
{
    const char *p = *at;
    uint64_t n = 0;
    if (*p < '0' || *p > '9') return false;
    while (*p >= '0' && *p <= '9') {
        unsigned digit = *p++ - '0';
        if (n > ((uint64_t)INT64_MAX - digit) / 10) return false;
        n = n * 10 + digit;
    }
    *at = p; *value = n;
    return true;
}

static inline bool mp_dash_http_range(const char *at, uint64_t start,
                                     uint64_t maximum, int64_t known_total,
                                     uint64_t *length, int64_t *total)
{
    uint64_t first, last, size;
    if (!at || strncmp(at, "bytes ", 6)) return false;
    at += 6;
    if (!mp_dash_http_number(&at, &first) || *at++ != '-' ||
        !mp_dash_http_number(&at, &last) || *at++ != '/' ||
        !mp_dash_http_number(&at, &size) || *at || !size ||
        first != start || last < first || last >= size || last > maximum ||
        (known_total > 0 && size != known_total)) return false;
    *length = last - first + 1; *total = size;
    return true;
}
