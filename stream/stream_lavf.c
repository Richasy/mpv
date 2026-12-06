/*
 * This file is part of mpv.
 *
 * mpv is free software; you can redistribute it and/or
 * modify it under the terms of the GNU Lesser General Public
 * License as published by the Free Software Foundation; either
 * version 2.1 of the License, or (at your option) any later version.
 *
 * mpv is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 * GNU Lesser General Public License for more details.
 *
 * You should have received a copy of the GNU Lesser General Public
 * License along with mpv.  If not, see <http://www.gnu.org/licenses/>.
 */

#include <libavformat/avformat.h>
#include <libavformat/avio.h>
#include <libavutil/opt.h>
#include <inttypes.h>

#include "options/path.h"
#include "common/common.h"
#include "common/msg.h"
#include "common/av_common.h"
#include "misc/thread_tools.h"
#include "stream.h"
#include "network.h"
#include "options/m_config.h"
#include "options/m_option.h"
#include "osdep/timer.h"

#include "cookies.h"

#include "misc/bstr.h"
#include "mpv_talloc.h"

#define OPT_BASE_STRUCT struct stream_lavf_opts

struct stream_lavf_opts {
    char **avopts;
};

const struct m_sub_options stream_lavf_conf = {
    .opts = (const m_option_t[]) {
        {"stream-lavf-o", OPT_KEYVALUELIST(avopts)},
        {0}
    },
    .size = sizeof(struct stream_lavf_opts),
};

static const char *const http_like[] =
    {"http", "https", "mmsh", "mmshttp", "httproxy", NULL};

static int open_f(stream_t *stream);
static struct mp_tags *read_icy(stream_t *stream);

struct lavf_priv {
    AVIOContext *avio;
    struct stream *stream;
    bool network_diagnostics;
    bool report_next_read;
    const char *operation;
    uint64_t operation_id;
    int64_t operation_offset;
    int operation_size;
    int64_t operation_started;
    int64_t next_slow_report;
    int slow_reports;
    bool report_operation;
    int64_t deadline;
    int64_t bytes_read;
    bool timed_out;
};

static void begin_io(struct lavf_priv *p, const char *operation,
                     int64_t offset, int size, bool report)
{
    if (!p->network_diagnostics)
        return;

    p->operation = operation;
    p->operation_id++;
    p->operation_offset = offset;
    p->operation_size = size;
    p->operation_started = mp_time_ns();
    p->deadline = strcmp(operation, "close")
        ? stream_get_io_deadline(p->stream) : 0;
    p->timed_out = false;
    p->bytes_read = p->avio ? p->avio->bytes_read : 0;
    p->next_slow_report = p->operation_started + MP_TIME_S_TO_NS(15);
    p->slow_reports = 0;
    p->report_operation = report;
    if (report) {
        MP_VERBOSE(p->stream, "network_io begin id=%"PRIu64" operation=%s "
                   "offset=%"PRId64" requested=%d\n",
                   p->operation_id, operation, offset, size);
    }
}

static int64_t end_io(struct lavf_priv *p, int64_t result, bool failure)
{
    if (!p->network_diagnostics)
        return result;

    int64_t elapsed = mp_time_ns() - p->operation_started;
    bool cancelled = mp_cancel_test(p->stream->cancel);
    if (p->timed_out && !cancelled) {
        if (result < 0)
            result = AVERROR(ETIMEDOUT);
        if (p->avio && p->avio->error == AVERROR_EXIT)
            p->avio->error = AVERROR(ETIMEDOUT);
        p->stream->error = AVERROR(ETIMEDOUT);
        failure = true;
    }
    int avio_error = p->avio ? p->avio->error : 0;
    bool eof = p->avio && p->avio->eof_reached;
    int error = result < 0 ? (int)result : avio_error;
    bool slow = elapsed >= MP_TIME_S_TO_NS(15);
    if (p->report_operation || failure || slow || cancelled) {
        int level = (failure || slow) && !cancelled ? MSGL_WARN : MSGL_V;
        mp_msg(p->stream->log, level,
               "network_io end id=%"PRIu64" operation=%s offset=%"PRId64
               " requested=%d result=%"PRId64" avio_error=%d error_text=%s "
               "eof=%d cancelled=%d elapsed_ms=%.3f\n",
               p->operation_id, p->operation, p->operation_offset,
               p->operation_size, result, avio_error,
               error < 0 ? av_err2str(error) : "none",
               eof, cancelled, MP_TIME_NS_TO_MS(elapsed));
    }
    p->operation = NULL;
    return result;
}

static bool read_ready(struct stream *s)
{
    struct lavf_priv *p = s->priv;
    return p && p->avio && p->avio->buf_ptr < p->avio->buf_end;
}

static void report_slow_io(struct lavf_priv *p)
{
    if (!p || !p->network_diagnostics || !p->operation || p->slow_reports >= 3)
        return;

    int64_t now = mp_time_ns();
    if (now < p->next_slow_report)
        return;

    p->slow_reports++;
    p->next_slow_report = now + MP_TIME_S_TO_NS(30);
    MP_WARN(p->stream, "network_io pending id=%"PRIu64" operation=%s "
            "offset=%"PRId64" requested=%d elapsed_ms=%.3f report=%d/3\n",
            p->operation_id, p->operation, p->operation_offset,
            p->operation_size, MP_TIME_NS_TO_MS(now - p->operation_started),
            p->slow_reports);
}

static const char *numeric_option(AVDictionary *dict, const char *name)
{
    const AVDictionaryEntry *entry = av_dict_get(dict, name, NULL, 0);
    if (!entry)
        return "unset";
    size_t length = strlen(entry->value);
    if (!length || length > 20 ||
        strspn(entry->value, "-0123456789") != length)
        return "non-numeric";
    return entry->value;
}

static void lavf_record_stream_error(stream_t *s, AVIOContext *avio, int err,
                                     bool redirected)
{
    if (!err || mp_cancel_test(s->cancel))
        return;
    s->net_status.error_code = err;
    s->net_status.redirected = redirected;
    int64_t exact_http_code = 0;
    if (avio &&
        av_opt_get_int(avio, "http_code", AV_OPT_SEARCH_CHILDREN,
                       &exact_http_code) >= 0 &&
        exact_http_code >= 400 && exact_http_code < 600)
    {
        s->net_status.error_domain = STREAM_ERR_DOMAIN_HTTP;
        s->net_status.http_status = (int)exact_http_code;
        return;
    }
    if (err == AVERROR_HTTP_FORBIDDEN) {
        s->net_status.error_domain = STREAM_ERR_DOMAIN_HTTP;
        s->net_status.http_status = 403;
    } else if (err == AVERROR_HTTP_NOT_FOUND) {
        s->net_status.error_domain = STREAM_ERR_DOMAIN_HTTP;
        s->net_status.http_status = 404;
    } else if (err == AVERROR_HTTP_UNAUTHORIZED) {
        s->net_status.error_domain = STREAM_ERR_DOMAIN_HTTP;
        s->net_status.http_status = 401;
    } else if (err == AVERROR_HTTP_BAD_REQUEST) {
        s->net_status.error_domain = STREAM_ERR_DOMAIN_HTTP;
        s->net_status.http_status = 400;
    } else if (err == AVERROR_HTTP_TOO_MANY_REQUESTS) {
        s->net_status.error_domain = STREAM_ERR_DOMAIN_HTTP;
        s->net_status.http_status = 429;
    } else if (err == AVERROR_HTTP_OTHER_4XX || err == AVERROR_HTTP_SERVER_ERROR) {
        s->net_status.error_domain = STREAM_ERR_DOMAIN_HTTP;
        s->net_status.http_status = 0;
    } else if (err == AVERROR(ETIMEDOUT)) {
        s->net_status.error_domain = STREAM_ERR_DOMAIN_TIMEOUT;
        s->net_status.http_status = 0;
    } else {
        s->net_status.error_domain = STREAM_ERR_DOMAIN_TRANSPORT;
        s->net_status.http_status = 0;
    }
}

static bool lavf_is_redirected(stream_t *s)
{
    return s->net_status.redirected ||
        (s->effective_url && s->url && strcmp(s->effective_url, s->url) != 0);
}

static int fill_buffer(stream_t *s, void *buffer, int max_len)
{
    struct lavf_priv *p = s->priv;
    AVIOContext *avio = p ? p->avio : NULL;
    if (!avio)
        return -1;
    begin_io(p, "read", avio_tell(avio), max_len, p->report_next_read);
    int r = avio_read_partial(avio, buffer, max_len);
    r = end_io(p, r, (r < 0 && r != AVERROR_EOF) ||
                    (avio->error && avio->error != AVERROR_EOF));
    p->report_next_read = false;
    if (r <= 0) {
        // Distinguish a real I/O error from a clean EOF. avio->error is set
        // by libavformat when the underlying transport (HTTP, file, ...) hit
        // an error, including HTTP 4xx/5xx mapped to AVERROR_HTTP_*.
        // Without this propagation, callers see the same return value for
        // EOF and error, and a mid-stream HTTP 403 (e.g. expired CDN ticket)
        // gets silently treated as natural end-of-file by demux_lavf.
        if (avio->error && avio->error != AVERROR_EOF) {
            s->error = avio->error;
        } else {
            s->error = r < 0 && r != AVERROR_EOF ? r : 0;
        }
        lavf_record_stream_error(
            s, avio, s->error, lavf_is_redirected(s));
        return -1;
    }
    s->error = 0;
    return r;
}

static int write_buffer(stream_t *s, void *buffer, int len)
{
    struct lavf_priv *p = s->priv;
    AVIOContext *avio = p ? p->avio : NULL;
    if (!avio)
        return -1;
    begin_io(p, "write", avio_tell(avio), len, false);
    avio_write(avio, buffer, len);
    avio_flush(avio);
    end_io(p, avio->error ? avio->error : len, avio->error != 0);
    if (avio->error)
        return -1;
    return len;
}

static int seek(stream_t *s, int64_t newpos)
{
    struct lavf_priv *p = s->priv;
    AVIOContext *avio = p ? p->avio : NULL;
    // Backend torn down by a failed in-place reopen: refuse rather than
    // dereference a NULL avio (the stream should already be marked broken).
    if (!avio) {
        s->error = AVERROR_EXTERNAL;
        return 0;
    }
    bool moved = newpos != avio_tell(avio);
    if (moved)
        MP_VERBOSE(s, "stream_lavf seek to %" PRId64 "\n", newpos);
    begin_io(p, "seek", newpos, 0, moved);
    int64_t r = avio_seek(avio, newpos, SEEK_SET);
    r = end_io(p, r, r < 0);
    p->report_next_read |= moved;
    if (r < 0) {
        // Record the error so a subsequent fill_buffer that returns short
        // because of the failed seek still surfaces it as an error rather
        // than as benign EOF.
        s->error = avio->error ? avio->error : AVERROR_EXTERNAL;
        lavf_record_stream_error(s, avio, s->error, lavf_is_redirected(s));
        return 0;
    }
    s->error = 0;
    return 1;
}

static int64_t get_size(stream_t *s)
{
    struct lavf_priv *p = s->priv;
    AVIOContext *avio = p ? p->avio : NULL;
    if (!avio)
        return -1;
    begin_io(p, "size", -1, 0, false);
    int64_t result = avio_size(avio);
    end_io(p, result, false);
    return result;
}

static void close_f(stream_t *stream)
{
    struct lavf_priv *p = stream->priv;
    AVIOContext *avio = p ? p->avio : NULL;
    /* NOTE: As of 2011 write streams must be manually flushed before close.
     * Currently write_buffer() always flushes them after writing.
     * avio_close() could return an error, but we have no way to return that
     * with the current stream API.
     */
    if (avio) {
        begin_io(p, "close", -1, 0, false);
        p->avio = NULL;
        int result = avio_close(avio);
        end_io(p, result, result < 0);
    }
}

// Tear down and reopen the AVIOContext in place, positioned at pos (see
// stream.h::reconnect). open_f() is idempotent for our purposes: it re-runs
// the URL parse + avio_open2 + option dict construction, repopulating
// stream->seek / fill_buffer / get_size / control / close / wants_lru_cache
// / streaming / is_network with the same values it set the first time. The
// stream-layer LRU cache pointer (stream->lru_cache) lives outside open_f
// and is preserved across the call. A ranged open reaches pos with a single
// request; otherwise the transport restarts at 0 and seeks.
//
// On open failure stream->priv is left NULL and STREAM_* error code is
// returned; the caller treats this as "backend dead" (cache_lru.c disables
// itself, the stream is marked broken) so the demuxer surfaces the error
// rather than spinning.
static int reconnect_f(stream_t *stream, int64_t pos)
{
    close_f(stream);
    talloc_free(stream->priv);
    stream->priv = NULL;
    stream->open_offset = pos;
    int res = open_f(stream);
    stream->open_offset = 0;
    if (res == STREAM_OK && pos > 0 && !stream->open_offset_ok &&
        (!stream->seek || seek(stream, pos) <= 0))
    {
        close_f(stream);
        talloc_free(stream->priv);
        stream->priv = NULL;
        res = STREAM_ERROR;
    }
    if (res != STREAM_OK) {
        MP_WARN(stream, "stream_lavf reconnect failed (res=%d)\n", res);
    } else {
        MP_VERBOSE(stream, "stream_lavf reconnect ok at %" PRId64 "\n", pos);
    }
    return res;
}

static int control(stream_t *s, int cmd, void *arg)
{
    struct lavf_priv *p = s->priv;
    AVIOContext *avio = p ? p->avio : NULL;
    if (!avio)
        return STREAM_ERROR;
    switch(cmd) {
    case STREAM_CTRL_AVSEEK: {
        struct stream_avseek *c = arg;
        begin_io(p, "time-seek", -1, 0, true);
        int64_t r = avio_seek_time(avio, c->stream_index, c->timestamp, c->flags);
        r = end_io(p, r, r < 0);
        p->report_next_read = true;
        if (r >= 0) {
            s->error = 0;
            stream_drop_buffers(s);
            return 1;
        }
        s->error = avio->error ? avio->error : AVERROR_EXTERNAL;
        break;
    }
    case STREAM_CTRL_HAS_AVSEEK: {
        // Starting at some point, read_seek is always available, and runtime
        // behavior decides whether it exists or not. FFmpeg's API doesn't
        // return anything helpful to determine seekability upfront, so here's
        // a hardcoded whitelist. Not our fault.
        // In addition we also have to jump through ridiculous hoops just to
        // get the fucking protocol name.
        const char *proto = NULL;
        if (avio->av_class && avio->av_class->child_next) {
            // This usually yields the URLContext (why does it even exist?),
            // which holds the name of the actual protocol implementation.
            void *child = avio->av_class->child_next(avio, NULL);
            AVClass *cl = child ? *(AVClass **)child : NULL;
            if (cl && cl->item_name)
                proto = cl->item_name(child);
        }
        static const char *const has_read_seek[] = {
            "rtmp", "rtmpt", "rtmpe", "rtmpte", "rtmps", "rtmpts", "mmsh", 0};
        for (int n = 0; has_read_seek[n]; n++) {
            if (avio->read_seek && proto && strcmp(proto, has_read_seek[n]) == 0)
                return 1;
        }
        break;
    }
    case STREAM_CTRL_GET_METADATA: {
        *(struct mp_tags **)arg = read_icy(s);
        if (!*(struct mp_tags **)arg)
            break;
        return 1;
    }
    }
    return STREAM_UNSUPPORTED;
}

static int interrupt_cb(void *ctx)
{
    struct stream *stream = ctx;
    bool cancelled = mp_cancel_test(stream->cancel);
    if (!cancelled)
        report_slow_io(stream->priv);
    struct lavf_priv *p = stream->priv;
    if (!cancelled && p && p->operation && p->avio &&
        p->avio->bytes_read > p->bytes_read)
    {
        p->bytes_read = p->avio->bytes_read;
        stream_note_read_progress(stream);
        p->deadline = stream_get_io_deadline(stream);
    }
    if (!cancelled && p && p->network_diagnostics && p->operation &&
        p->deadline && mp_time_ns() >= p->deadline)
    {
        p->timed_out = true;
        return 1;
    }
    return cancelled;
}

static const char * const prefix[] = { "lavf://", "ffmpeg://" };

void mp_setup_av_network_options(AVDictionary **dict, const char *target_fmt,
                                 struct mpv_global *global, struct mp_log *log)
{
    void *temp = talloc_new(NULL);
    struct mp_network_opts *opts =
        mp_get_config_group(temp, global, &mp_network_conf);

    // HTTP specific options (other protocols ignore them)
    const char *ua = opts->useragent;
    if (!ua || !ua[0])
        ua = opts->default_useragent;
    if (ua)
        av_dict_set(dict, "user_agent", ua, 0);
    if (opts->cookies_enabled) {
        char *file = opts->cookies_file;
        if (file && file[0])
            file = mp_get_user_path(temp, global, file);
        char *cookies = cookies_lavf(temp, global, log, file);
        if (cookies && cookies[0])
            av_dict_set(dict, "cookies", cookies, 0);
    }
    av_dict_set(dict, "tls_verify", opts->tls_verify ? "1" : "0", 0);
    if (opts->tls_ca_file) {
        char *file = mp_get_user_path(temp, global, opts->tls_ca_file);
        av_dict_set(dict, "ca_file", file, 0);
    }
    if (opts->tls_cert_file) {
        char *file = mp_get_user_path(temp, global, opts->tls_cert_file);
        av_dict_set(dict, "cert_file", file, 0);
    }
    if (opts->tls_key_file) {
        char *file = mp_get_user_path(temp, global, opts->tls_key_file);
        av_dict_set(dict, "key_file", file, 0);
    }
    char *cust_headers = talloc_strdup(temp, "");
    if (opts->referrer) {
        cust_headers = talloc_asprintf_append(cust_headers, "Referer: %s\r\n",
                                              opts->referrer);
    }
    if (opts->http_header_fields) {
        for (int n = 0; opts->http_header_fields[n]; n++) {
            cust_headers = talloc_asprintf_append(cust_headers, "%s\r\n",
                                                  opts->http_header_fields[n]);
        }
    }
    if (strlen(cust_headers))
        av_dict_set(dict, "headers", cust_headers, 0);
    av_dict_set(dict, "icy", "1", 0);
    // So far, every known protocol uses microseconds for this
    // Except rtsp.
    if (opts->timeout > 0) {
        if (target_fmt && strcmp(target_fmt, "rtsp") == 0) {
            mp_verbose(log, "Broken FFmpeg RTSP API => not setting timeout.\n");
        } else {
            char buf[80];
            snprintf(buf, sizeof(buf), "%lld", (long long)(opts->timeout * 1e6));
            av_dict_set(dict, "timeout", buf, 0);
        }
    }
    // An explicitly empty proxy disables the backend's environment fallback.
    if (opts->http_proxy)
        av_dict_set(dict, "http_proxy", opts->http_proxy, 0);

    struct stream_lavf_opts *lavf_opts =
        mp_get_config_group(temp, global, &stream_lavf_conf);
    mp_set_avdict(dict, lavf_opts->avopts);

    talloc_free(temp);
}

#define PROTO(...) (const char *[]){__VA_ARGS__, NULL}

// List of safe protocols and their aliases
static const char **safe_protos[] = {
    PROTO("data"),
    PROTO("gopher"),
    PROTO("gophers"),
    PROTO("http", "dav", "webdav"),
    PROTO("httpproxy"),
    PROTO("https", "davs", "webdavs"),
    PROTO("ipfs"),
    PROTO("ipns"),
    PROTO("mmsh", "mms", "mmshttp"),
    PROTO("mmst"),
    PROTO("rist"),
    PROTO("rtmp"),
    PROTO("rtmpe"),
    PROTO("rtmps"),
    PROTO("rtmpt"),
    PROTO("rtmpte"),
    PROTO("rtmpts"),
    PROTO("rtp"),
    PROTO("srt"),
    PROTO("srtp"),
    NULL,
};

static char **get_safe_protocols(void)
{
    int num = 0;
    char **protocols = NULL;
    char **ffmpeg_demuxers = mp_get_lavf_demuxers();
    char **ffmpeg_protos = mp_get_lavf_protocols();

    for (int i = 0; ffmpeg_protos[i]; i++) {
        for (int j = 0; safe_protos[j]; j++) {
            if (strcmp(ffmpeg_protos[i], safe_protos[j][0]) != 0)
                continue;
            for (int k = 0; safe_protos[j][k]; k++)
                MP_TARRAY_APPEND(NULL, protocols, num, talloc_strdup(protocols, safe_protos[j][k]));
            break;
        }
    }

    // rtsp is a demuxer not protocol in ffmpeg so it is handled separately
    for (int i = 0; ffmpeg_demuxers[i]; i++) {
        if (strcmp("rtsp", ffmpeg_demuxers[i]) == 0) {
            MP_TARRAY_APPEND(NULL, protocols, num, talloc_strdup(protocols, "rtsp"));
            MP_TARRAY_APPEND(NULL, protocols, num, talloc_strdup(protocols, "rtsps"));
            break;
        }
    }

    MP_TARRAY_APPEND(NULL, protocols, num, NULL);

    talloc_free(ffmpeg_demuxers);
    talloc_free(ffmpeg_protos);

    return protocols;
}

static char **get_unsafe_protocols(void)
{
    int num = 0;
    char **protocols = NULL;
    char **safe_protocols = get_safe_protocols();
    char **ffmpeg_protos = mp_get_lavf_protocols();

    for (int i = 0; ffmpeg_protos[i]; i++) {
        bool safe_protocol = false;
        for (int j = 0; safe_protocols[j]; j++) {
            if (strcmp(ffmpeg_protos[i], safe_protocols[j]) == 0) {
                safe_protocol = true;
                break;
            }
        }
        // Skip to avoid name conflict with builtin mpv protocol.
        if (strcmp(ffmpeg_protos[i], "bluray") == 0 || strcmp(ffmpeg_protos[i], "dvd") == 0)
            continue;

        if (!safe_protocol)
            MP_TARRAY_APPEND(NULL, protocols, num, talloc_strdup(protocols, ffmpeg_protos[i]));
    }

    MP_TARRAY_APPEND(NULL, protocols, num, talloc_strdup(protocols, "ffmpeg"));
    MP_TARRAY_APPEND(NULL, protocols, num, talloc_strdup(protocols, "lavf"));

    MP_TARRAY_APPEND(NULL, protocols, num, NULL);

    talloc_free(ffmpeg_protos);
    talloc_free(safe_protocols);
    return protocols;
}

// Escape http URLs with unescaped, invalid characters in them.
// libavformat's http protocol does not do this, and a patch to add this
// in a 100% safe case (spaces only) was rejected.
static char *normalize_url(void *ta_parent, const char *filename)
{
    bstr proto = mp_split_proto(bstr0(filename), NULL);
    for (int n = 0; http_like[n]; n++) {
        if (bstr_equals0(proto, http_like[n]))
            // Escape everything but reserved characters.
            // Also don't double-scape, so include '%'. '#' is escaped too, so a
            // literal '#' in a filename is not mistaken for a URL fragment.
            return mp_url_escape(ta_parent, filename, ":/?[]@!$&'()*+,;=%");
    }
    return (char *)filename;
}

static int open_f(stream_t *stream)
{
    struct lavf_priv *p = stream->priv;
    AVIOContext *avio = NULL;
    int res = STREAM_ERROR;
    AVDictionary *dict = NULL;
    void *temp = talloc_new(NULL);

    stream->seek = NULL;
    stream->seekable = false;

    int flags = stream->mode == STREAM_WRITE ? AVIO_FLAG_WRITE : AVIO_FLAG_READ;
#ifdef FUZZING_BUILD_MODE_UNSAFE_FOR_PRODUCTION
    if (flags & AVIO_FLAG_WRITE)
        goto out;
#endif

    const char *filename = stream->url;
    if (!filename) {
        MP_ERR(stream, "No URL\n");
        goto out;
    }
    for (int i = 0; i < MP_ARRAY_SIZE(prefix); i++)
        if (!strncmp(filename, prefix[i], strlen(prefix[i])))
            filename += strlen(prefix[i]);
    // URLs that libavformat handles in a demuxer rather than in a protocol.
    // The demuxer opens the URL itself, so there is no stream layer and
    // demux_lavf does all the real work.
    char *lavf_demuxer = NULL;
    if (!strncmp(filename, "rtsp:", 5) || !strncmp(filename, "rtsps:", 6)) {
        lavf_demuxer = "rtsp";
    } else if (!strncmp(filename, "rtp:", 4)) {
        lavf_demuxer = "rtp";
    }
    if (lavf_demuxer) {
        stream->demuxer = "lavf";
        stream->lavf_type = lavf_demuxer;
        stream->streaming = true;
        if (stream->info->stream_origin == STREAM_ORIGIN_NET)
            stream->is_network = true;
        talloc_free(temp);
        return STREAM_OK;
    }

    // Replace "mms://" with "mmsh://", so that most mms:// URLs just work.
    // Replace "dav://" or "webdav://" with "http://" and "davs://" or "webdavs://" with "https://"
    bstr b_filename = bstr0(filename);
    if (bstr_eatstart0(&b_filename, "mms://") ||
        bstr_eatstart0(&b_filename, "mmshttp://"))
    {
        filename = talloc_asprintf(temp, "mmsh://%.*s", BSTR_P(b_filename));
    } else if (bstr_eatstart0(&b_filename, "dav://") || bstr_eatstart0(&b_filename, "webdav://"))
    {
        filename = talloc_asprintf(temp, "http://%.*s", BSTR_P(b_filename));
    } else if (bstr_eatstart0(&b_filename, "davs://") || bstr_eatstart0(&b_filename, "webdavs://"))
    {
        filename = talloc_asprintf(temp, "https://%.*s", BSTR_P(b_filename));
    }

    av_dict_set(&dict, "reconnect", "1", 0);
    av_dict_set(&dict, "reconnect_delay_max", "7", 0);
    /* Persistent HTTP connections. Lets ffmpeg send Connection: keep-alive
     * and reuse the socket for adjacent / short seeks instead of forcing a
     * fresh TCP + TLS handshake on every byte-range request. For large
     * cross-byte seeks where the previous response body has not been
     * drained, ffmpeg still opens a new connection, but the option remains
     * a strict net positive for typical seek-heavy MP4 / MKV playback over
     * HTTPS. Can be overridden via --stream-lavf-o=multiple_requests=0. */
    av_dict_set(&dict, "multiple_requests", "1", 0);

    mp_setup_av_network_options(&dict, NULL, stream->global, stream->log);

#ifdef FUZZING_BUILD_MODE_UNSAFE_FOR_PRODUCTION
    av_dict_set(&dict, "protocol_blacklist", "fd,pipe", 0);
#endif

    if (!p) {
        p = talloc_zero(stream, struct lavf_priv);
        p->stream = stream;
        stream->priv = p;
    }
    bstr protocol = mp_split_proto(bstr0(filename), NULL);
    for (int n = 0; http_like[n]; n++)
        p->network_diagnostics |= bstr_equals0(protocol, http_like[n]);

    // Start the transfer right at open_offset with a ranged request
    // (libavformat's http "offset" option). That protocol rejects a
    // response beginning at any other byte instead of silently starting
    // elsewhere, so a successful open is exactly positioned.
    int64_t open_offset = stream->mode == STREAM_READ ? stream->open_offset : 0;
    bool ranged_open = open_offset > 0 &&
        (bstr_equals0(protocol, "http") || bstr_equals0(protocol, "https"));
    stream->open_offset_ok = false;
    AVDictionary *plain_dict = NULL;
    if (ranged_open) {
        av_dict_copy(&plain_dict, dict, 0);
        av_dict_set_int(&dict, "offset", open_offset, 0);
    }
    if (p->network_diagnostics) {
        MP_VERBOSE(stream, "network_io requested_options timeout_us=%s "
                   "rw_timeout_us=%s seekable=%s multiple_requests=%s reconnect=%s "
                   "reconnect_on_network_error=%s reconnect_delay_max=%s\n",
                   numeric_option(dict, "timeout"),
                   numeric_option(dict, "rw_timeout"),
                   numeric_option(dict, "seekable"),
                   numeric_option(dict, "multiple_requests"),
                   numeric_option(dict, "reconnect"),
                   numeric_option(dict, "reconnect_on_network_error"),
                   numeric_option(dict, "reconnect_delay_max"));
    }

    AVIOInterruptCB cb = {
        .callback = interrupt_cb,
        .opaque = stream,
    };

    filename = normalize_url(stream, filename);

    if (strncmp(filename, "rtmp", 4) == 0) {
        stream->demuxer = "lavf";
        stream->lavf_type = "flv";
        // Setting timeout enables listen mode - force it to disabled.
        av_dict_set(&dict, "timeout", "0", 0);
    }

    begin_io(p, "open", open_offset, 0, true);
    int err = avio_open2(&avio, filename, flags, &cb, &dict);
    p->avio = avio;
    err = end_io(p, err, err < 0);
    if (err == AVERROR(EIO) && ranged_open && !mp_cancel_test(stream->cancel)) {
        // A server that ignores the range of the first request answers from
        // the beginning, which the http protocol reports as EIO. Open from
        // the start and let the caller seek.
        MP_VERBOSE(stream, "network_io ranged open at %" PRId64 " failed; "
                   "opening from the start\n", open_offset);
        av_dict_free(&dict);
        dict = plain_dict;
        plain_dict = NULL;
        ranged_open = false;
        begin_io(p, "open", 0, 0, true);
        err = avio_open2(&avio, filename, flags, &cb, &dict);
        p->avio = avio;
        err = end_io(p, err, err < 0);
    }
    av_dict_free(&plain_dict);
    if (err < 0) {
        if (err == AVERROR_PROTOCOL_NOT_FOUND)
            MP_ERR(stream, "Protocol not found. Make sure"
                   " FFmpeg is compiled with networking support.\n");
        if (!mp_cancel_test(stream->cancel)) {
            stream->error = err;
            lavf_record_stream_error(stream, NULL, err, lavf_is_redirected(stream));
        }
        goto out;
    }

    if (ranged_open && !av_dict_get(dict, "offset", NULL, 0)) {
        // The transport starts at open_offset while the fresh AVIOContext
        // still counts from 0. Its buffer is empty, so moving its file
        // position is all avio_tell() and avio_seek() need to agree with the
        // transport.
        avio->pos = open_offset;
        stream->open_offset_ok = true;
    }

    mp_avdict_print_unset(stream->log, MSGL_V, dict);

    if (avio->av_class) {
        uint8_t *mt = NULL;
        if (av_opt_get(avio, "mime_type", AV_OPT_SEARCH_CHILDREN, &mt) >= 0) {
            stream->mime_type = talloc_strdup(stream, mt);
            av_free(mt);
        }
        uint8_t *location = NULL;
        if (av_opt_get(avio, "location", AV_OPT_SEARCH_CHILDREN, &location) >= 0) {
            if (*location) {
                talloc_free(stream->effective_url);
                stream->effective_url = talloc_strdup(stream, location);
                stream->net_status.redirected =
                    stream->url && strcmp(stream->effective_url, stream->url) != 0;
            }
            av_free(location);
        }
    }

    p->report_next_read = true;
    stream->seekable = avio->seekable & AVIO_SEEKABLE_NORMAL;
    stream->seek = stream->seekable ? seek : NULL;
    stream->fill_buffer = fill_buffer;
    stream->read_ready = read_ready;
    stream->write_buffer = write_buffer;
    stream->get_size = get_size;
    stream->control = control;
    stream->close = close_f;
    // enable cache (should be avoided for files, but no way to detect this)
    stream->streaming = true;
    if (stream->info->stream_origin == STREAM_ORIGIN_NET)
        stream->is_network = true;

    // Opt in to the byte-range LRU cache for HTTP-like protocols where
    // every backend seek pays a TLS-handshake-and-redirect-chain cost.
    // The stream layer makes the final decision based on seekability,
    // file size and user options. Local file:// / pipe / data:// etc.
    // pass through unchanged.
    if (stream->mode == STREAM_READ && stream->seekable) {
        bstr proto = mp_split_proto(bstr0(stream->url), NULL);
        for (int i = 0; http_like[i]; i++) {
            if (bstr_equals0(proto, http_like[i])) {
                stream->wants_lru_cache = true;
                break;
            }
        }
    }

    // Only LRU-cached HTTP-like backends need the reconnect hook (see
    // stream.h::reconnect). Setting it for non-network backends would be
    // harmless but pointless, and we want a NULL value to signal "this
    // backend cannot recover" to the cache.
    stream->reconnect = stream->wants_lru_cache ? reconnect_f : NULL;

    res = STREAM_OK;

out:
    if (res != STREAM_OK) {
        stream->priv = NULL;
        talloc_free(p);
    }
    av_dict_free(&dict);
    talloc_free(temp);
    return res;
}

static struct mp_tags *read_icy(stream_t *s)
{
    struct lavf_priv *p = s->priv;
    AVIOContext *avio = p ? p->avio : NULL;

    if (!avio || !avio->av_class)
        return NULL;

    uint8_t *icy_header = NULL;
    if (av_opt_get(avio, "icy_metadata_headers", AV_OPT_SEARCH_CHILDREN,
                   &icy_header) < 0)
        icy_header = NULL;

    uint8_t *icy_packet;
    if (av_opt_get(avio, "icy_metadata_packet", AV_OPT_SEARCH_CHILDREN,
                   &icy_packet) < 0)
        icy_packet = NULL;

    // Send a metadata update only 1. on start, and 2. on a new metadata packet.
    // To detect new packages, set the icy_metadata_packet to "-" once we've
    // read it (a bit hacky, but works).
    struct mp_tags *res = NULL;
    bstr packet = bstr0(icy_packet);
    if (!bstr_equals0(packet, "-"))
        res = mp_parse_icy_metadata(s, bstr0(icy_header), packet);

    if (res)
        av_opt_set(avio, "icy_metadata_packet", "-", AV_OPT_SEARCH_CHILDREN);

    av_free(icy_header);
    av_free(icy_packet);
    return res;
}

const stream_info_t stream_info_ffmpeg = {
    .name = "ffmpeg",
    .open = open_f,
    .get_protocols = get_safe_protocols,
    .can_write = true,
    .stream_origin = STREAM_ORIGIN_NET,
};

// Unlike above, this is not marked as safe, and can contain protocols which
// may do insecure things. (Such as "ffmpeg", which can access the "lavfi"
// pseudo-demuxer, which in turn gives access to filters that can access the
// local filesystem.)
const stream_info_t stream_info_ffmpeg_unsafe = {
    .name = "ffmpeg",
    .open = open_f,
    .get_protocols = get_unsafe_protocols,
    .stream_origin = STREAM_ORIGIN_UNSAFE,
    .can_write = true,
};
