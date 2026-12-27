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

#include <stdlib.h>
#include <assert.h>
#include <string.h>
#include <math.h>
#include <limits.h>
#include <stdint.h>

#include <libavutil/common.h>
#include <ass/ass.h>

#include "mpv_talloc.h"

#include "config.h"
#include "options/m_config.h"
#include "options/options.h"
#include "options/path.h"
#include "common/common.h"
#include "common/msg.h"
#include "demux/demux.h"
#include "demux/packet_pool.h"
#include "player/sub_translate.h"
#include "video/csputils.h"
#include "video/mp_image.h"
#include "dec_sub.h"
#include "ass_mp.h"
#include "packer.h"
#include "sd.h"

struct sd_ass_priv {
    struct ass_library *ass_library;
    struct ass_renderer *ass_renderer;
    struct ass_renderer *ass_renderer_unscaled;
    struct ass_track *ass_track;
    struct ass_track *shadow_track; // for --sub-ass=no rendering
    bool ass_configured;
    bool ass_unscaled_configured;
    bool is_converted;
    struct lavc_conv *converter;
    struct sd_filter **filters;
    int num_filters;
    bool clear_once;
    struct mp_sub_packer *packer;
    struct sub_bitmap_copy_cache *copy_cache;
    bstr last_text;
    struct mp_image_params video_params;
    struct mp_image_params last_params;
    struct mp_osd_res osd;
    struct seen_packet *seen_packets;
    int num_seen_packets;
    bool check_animated;
    struct sub_text_replacement *replacements;
    int num_replacements;
    uint64_t layout_sample_hash;
    double ass_font_scale;
    double ass_base_font_scale;
    int converted_unscaled_margin_v;
    bool ass_preserve_layout;
    bool last_bottom_only;
    uint64_t last_bottom_run_sig;
    bool force_repack;
};

struct seen_packet {
    int64_t sig;
    double pts;
    int animated; // -1 is unknown
};

#undef OPT_BASE_STRUCT
#define OPT_BASE_STRUCT struct mp_sub_filter_opts

const struct m_sub_options mp_sub_filter_opts = {
    .opts = (const struct m_option[]){
        {"sdh", OPT_BOOL(sub_filter_SDH)},
        {"sdh-harder", OPT_BOOL(sub_filter_SDH_harder)},
        {"sdh-enclosures", OPT_STRINGLIST(sub_filter_SDH_enclosures)},
        {"regex-enable", OPT_BOOL(rf_enable)},
        {"regex-plain", OPT_BOOL(rf_plain)},
        {"regex", OPT_STRINGLIST(rf_items)},
        {"jsre", OPT_STRINGLIST(jsre_items)},
        {"regex-warn", OPT_BOOL(rf_warn)},
        {0}
    },
    .size = sizeof(OPT_BASE_STRUCT),
    .defaults = &(OPT_BASE_STRUCT){
        .sub_filter_SDH_enclosures = (char *[]) {
            "()",
            "[]",
            "\uFF08\uFF09",
            NULL
        },
        .rf_enable = true,
    },
    .change_flags = UPDATE_SUB_FILT,
};

static void mangle_colors(struct sd *sd, struct sub_bitmaps *parts);
static void fill_plaintext(struct sd *sd, double pts);

static const struct sd_filter_functions *const filters[] = {
    // Note: list order defines filter order.
    &sd_filter_sdh,
#if HAVE_POSIX
    &sd_filter_regex,
#endif
#if HAVE_JAVASCRIPT
    &sd_filter_jsre,
#endif
    NULL,
};

// Add default styles, if the track does not have any styles yet.
// Apply style overrides if the user provides any.
static void mp_ass_add_default_styles(struct sd *sd, ASS_Track *track, struct mp_subtitle_opts *opts,
                                      struct mp_subtitle_shared_opts *shared_opts)
{
    if (opts->ass_styles_file && shared_opts->ass_style_override[sd->order]) {
        char *file = mp_get_user_path(NULL, sd->global, opts->ass_styles_file);
        ass_read_styles(track, file, NULL);
        talloc_free(file);
    }

    if (track->n_styles == 0) {
        if (!track->PlayResY) {
            track->PlayResX = MP_ASS_FONT_PLAYRESX;
            track->PlayResY = MP_ASS_FONT_PLAYRESY;
        }
        track->Kerning = true;
        int sid = ass_alloc_style(track);
        track->default_style = sid;
        ASS_Style *style = track->styles + sid;
        style->Name = strdup("Default");
        mp_ass_set_style(style, track->PlayResY, opts->sub_style);
    }

    if (shared_opts->ass_style_override[sd->order])
        ass_process_force_style(track);
}

static const char *const font_mimetypes[] = {
    "application/x-truetype-font",
    "application/vnd.ms-opentype",
    "application/x-font-otf",
    "application/x-font-ttf",
    "application/x-font", // probably incorrect
    "application/font-sfnt",
    "font/collection",
    "font/otf",
    "font/sfnt",
    "font/ttf",
    NULL
};

static const char *const font_exts[] = {".ttf", ".ttc", ".otf", ".otc", NULL};

static bool attachment_is_font(struct mp_log *log, struct demux_attachment *f)
{
    if (!f->name || !f->type || !f->data || !f->data_size)
        return false;
    for (int n = 0; font_mimetypes[n]; n++) {
        if (strcmp(font_mimetypes[n], f->type) == 0)
            return true;
    }
    // fallback: match against file extension
    char *ext = strlen(f->name) > 4 ? f->name + strlen(f->name) - 4 : "";
    for (int n = 0; font_exts[n]; n++) {
        if (strcasecmp(ext, font_exts[n]) == 0) {
            mp_warn(log, "Loading font attachment '%s' with MIME type %s. "
                    "Assuming this is a broken Matroska file, which was "
                    "muxed without setting a correct font MIME type.\n",
                    f->name, f->type);
            return true;
        }
    }
    return false;
}

static void add_subtitle_fonts(struct sd *sd)
{
    struct sd_ass_priv *ctx = sd->priv;
    struct mp_subtitle_opts *opts = sd->opts;
    if (!opts->ass_enabled || !opts->use_embedded_fonts || !sd->attachments)
        return;
    for (int i = 0; i < sd->attachments->num_entries; i++) {
        struct demux_attachment *f = &sd->attachments->entries[i];
        if (attachment_is_font(sd->log, f))
            ass_add_font(ctx->ass_library, f->name, f->data, f->data_size);
    }
}

static void filters_destroy(struct sd *sd)
{
    struct sd_ass_priv *ctx = sd->priv;

    for (int n = 0; n < ctx->num_filters; n++) {
        struct sd_filter *ft = ctx->filters[n];
        if (ft->driver->uninit)
            ft->driver->uninit(ft);
        talloc_free(ft);
    }
    ctx->num_filters = 0;
}

static void filters_init(struct sd *sd)
{
    struct sd_ass_priv *ctx = sd->priv;

    filters_destroy(sd);

    for (int n = 0; filters[n]; n++) {
        struct sd_filter *ft = talloc_ptrtype(ctx, ft);
        *ft = (struct sd_filter){
            .global = sd->global,
            .log = sd->log,
            .packet_pool = demux_packet_pool_get(sd->global),
            .opts = mp_get_config_group(ft, sd->global, &mp_sub_filter_opts),
            .driver = filters[n],
            .codec = "ass",
            .event_format = talloc_strdup(ft, ctx->ass_track->event_format),
        };
        if (ft->driver->init(ft)) {
            MP_TARRAY_APPEND(ctx, ctx->filters, ctx->num_filters, ft);
        } else {
            talloc_free(ft);
        }
    }
}

static void enable_output(struct sd *sd, bool enable)
{
    struct sd_ass_priv *ctx = sd->priv;
    if (!enable && ctx->ass_renderer_unscaled) {
        ass_renderer_done(ctx->ass_renderer_unscaled);
        ctx->ass_renderer_unscaled = NULL;
        ctx->ass_unscaled_configured = false;
    }
    if (enable == !!ctx->ass_renderer)
        return;
    if (ctx->ass_renderer) {
        ass_renderer_done(ctx->ass_renderer);
        ctx->ass_renderer = NULL;
    } else {
        ctx->ass_renderer = ass_renderer_init(ctx->ass_library);

        mp_ass_configure_fonts(ctx->ass_renderer, sd->opts->sub_style,
                               sd->global, sd->log);
    }
}

static void assobjects_init(struct sd *sd)
{
    struct sd_ass_priv *ctx = sd->priv;
    struct mp_subtitle_opts *opts = sd->opts;
    struct mp_subtitle_shared_opts *shared_opts = sd->shared_opts;

    ctx->ass_library = mp_ass_init(sd->global, sd->opts->sub_style, sd->log);
    ass_set_extract_fonts(ctx->ass_library, opts->use_embedded_fonts);

    add_subtitle_fonts(sd);

    if (shared_opts->ass_style_override[sd->order])
        ass_set_style_overrides(ctx->ass_library, opts->ass_style_override_list);

    ctx->ass_track = ass_new_track(ctx->ass_library);
    ctx->ass_track->track_type = TRACK_TYPE_ASS;

    ctx->shadow_track = ass_new_track(ctx->ass_library);
    ctx->shadow_track->PlayResX = MP_ASS_FONT_PLAYRESX;
    ctx->shadow_track->PlayResY = MP_ASS_FONT_PLAYRESY;
    mp_ass_add_default_styles(sd, ctx->shadow_track, opts, shared_opts);

    char *extradata = sd->codec->extradata;
    int extradata_size = sd->codec->extradata_size;
    if (ctx->converter) {
        extradata = lavc_conv_get_extradata(ctx->converter);
        extradata_size = extradata ? strlen(extradata) : 0;
    }
    if (extradata)
        ass_process_codec_private(ctx->ass_track, extradata, extradata_size);

    mp_ass_add_default_styles(sd, ctx->ass_track, opts, shared_opts);

#if LIBASS_VERSION >= 0x01600010
    // For whisper-generated live captions, enable Unicode-aware line
    // wrapping so long CJK / no-space segments wrap inside the window
    // instead of overflowing past the right edge. The whisper track is
    // tagged via codec_profile in demux.c (demuxer_get_af_sub_locked).
    {
        const char *profile = sd->codec->codec_profile;
        if (profile &&
            (strcmp(profile, "whisper") == 0 ||
             strcmp(profile, "translated") == 0))
        {
            ass_track_set_feature(ctx->ass_track, ASS_FEATURE_WRAP_UNICODE, 1);
        }
    }
#endif

#if LIBASS_VERSION >= 0x01302000
    ass_set_check_readorder(ctx->ass_track, sd->opts->sub_clear_on_seek ? 0 : 1);
#endif

#if LIBASS_VERSION >= 0x01703010
    ass_configure_prune(ctx->ass_track, sd->opts->ass_prune_delay * 1000.0);
#endif

    enable_output(sd, true);
    ass_set_cache_limits(ctx->ass_renderer, sd->opts->sub_glyph_limit, sd->opts->sub_bitmap_max_size);
}

static void assobjects_destroy(struct sd *sd)
{
    struct sd_ass_priv *ctx = sd->priv;

    ass_free_track(ctx->ass_track);
    ass_free_track(ctx->shadow_track);
    enable_output(sd, false);
    ass_library_done(ctx->ass_library);
}

static int init(struct sd *sd)
{
    struct sd_ass_priv *ctx = talloc_zero(sd, struct sd_ass_priv);
    sd->priv = ctx;

    // Note: accept "null" as alias for "ass", so EDL delay_open subtitle
    //       streams work.
    if (strcmp(sd->codec->codec, "ass") != 0 &&
        strcmp(sd->codec->codec, "null") != 0)
    {
        ctx->is_converted = true;
        ctx->converter = lavc_conv_create(sd);
        if (!ctx->converter)
            return -1;
    }

    assobjects_init(sd);
    filters_init(sd);

    ctx->packer = mp_sub_packer_alloc(ctx);

    // Subtitles does not have any profile value, so put the converted type as a profile.
    const char *_Atomic *desc = ctx->converter ? &sd->codec->codec_profile : &sd->codec->codec_desc;
    switch (ctx->ass_track->track_type) {
    case TRACK_TYPE_ASS:
        *desc = "Advanced Sub Station Alpha";
        break;
    case TRACK_TYPE_SSA:
        *desc = "Sub Station Alpha";
        break;
    }

    MP_INFO(sd, "sd_ass init: codec='%s' is_converted=%d n_styles=%d "
            "PlayResX=%d PlayResY=%d extradata_size=%d\n",
            sd->codec->codec, ctx->is_converted,
            ctx->ass_track->n_styles,
            ctx->ass_track->PlayResX, ctx->ass_track->PlayResY,
            sd->codec->extradata_size);

    return 0;
}

// Check if subtitle has events that would cause it to be animated inside {}
static bool is_animated(const char *str)
{
    const char *begin = str;
    while ((str = strchr(str, '{'))) {
        if (str++ > begin && str[-2] == '\\')
            continue;

        const char *end = strchr(str, '}');
        if (!end)
            return false;

        while ((str = memchr(str, '\\', end - str))) {
            while (str[0] == '\\')
                ++str;
            while (str[0] == ' ' || str[0] == '\t')
                ++str;
            if (str[0] == 'k' || str[0] == 'K' || str[0] == 't' ||
                (str[0] == 'f' && str[1] == 'a' && str[2] == 'd') ||
                (str[0] == 'm' && str[1] == 'o' && str[2] == 'v' && str[3] == 'e'))
            {
                return true;
            }
        }

        str = end + 1;
    }

    return false;
}

void mp_ass_clip_whisper_cues(ASS_Track *track, int first,
                              const char *codec_profile)
{
    if (!codec_profile || strcmp(codec_profile, "whisper") != 0)
        return;

    // Translation results can arrive on either side of an existing cue.
    for (int n = first; n < track->n_events; n++) {
        ASS_Event *added = &track->events[n];
        for (int i = 0; i < track->n_events; i++) {
            ASS_Event *other = &track->events[i];
            if (added->Start == other->Start)
                continue;
            ASS_Event *earlier = added->Start < other->Start ? added : other;
            ASS_Event *later = earlier == added ? other : added;
            long long until_next = later->Start - earlier->Start;
            if (earlier->Duration > until_next)
                earlier->Duration = until_next;
        }
    }
}

// Note: pkt is not necessarily a fully valid refcounted packet.
static int filter_and_add(struct sd *sd, struct demux_packet *pkt)
{
    struct sd_ass_priv *ctx = sd->priv;
    struct demux_packet *orig_pkt = pkt;
    ASS_Track *track = ctx->ass_track;
    int old_n_events = track->n_events;

    for (int n = 0; n < ctx->num_filters; n++) {
        struct sd_filter *ft = ctx->filters[n];
        struct demux_packet *npkt = ft->driver->filter(ft, pkt);
        if (pkt != npkt && pkt != orig_pkt)
            talloc_free(pkt);
        pkt = npkt;
        if (!pkt)
            return -1;
    }

    ass_process_chunk(ctx->ass_track, pkt->buffer, pkt->len,
                      floor(pkt->pts * 1000 + 1e-6),
                      floor(pkt->duration * 1000 + 1e-6));
    if (!ctx->is_converted)
        mp_ass_clip_whisper_cues(track, old_n_events, sd->codec->codec_profile);
    if (pkt != orig_pkt)
        talloc_free(pkt);
    // the seen and animated state is kept on the original packet
    pkt = orig_pkt;

    // This bookkeeping only has any practical use for ASS subs
    // over a VO with no video.
    if (!ctx->is_converted) {
        if (!pkt->seen) {
            for (int n = track->n_events - 1; n >= 0; n--) {
                if (n + 1 == old_n_events || pkt->animated == 1)
                    break;
                ASS_Event *event = &track->events[n];
                // Might as well mark pkt->animated here with effects if we can.
                pkt->animated = (event->Effect && event->Effect[0]) ? 1 : -1;
                if (ctx->check_animated && pkt->animated != 1)
                    pkt->animated = is_animated(event->Text);
            }
            ctx->seen_packets[pkt->seen_pos].animated = pkt->animated;
        } else {
            if (ctx->check_animated && ctx->seen_packets[pkt->seen_pos].animated == -1) {
                for (int n = track->n_events - 1; n >= 0; n--) {
                    if (n + 1 == old_n_events || pkt->animated == 1)
                        break;
                    ASS_Event *event = &track->events[n];
                    ctx->seen_packets[pkt->seen_pos].animated = is_animated(event->Text);
                    pkt->animated = ctx->seen_packets[pkt->seen_pos].animated;
                }
            } else {
                pkt->animated = ctx->seen_packets[pkt->seen_pos].animated;
            }
        }
    }
    return old_n_events;
}

// 64-bit FNV-1a
static inline uint64_t hash_data(const unsigned char *data, size_t len)
{
    uint64_t hash = 0xcbf29ce484222325; // offset basis
    for (size_t n = 0; n < len; n++)
        hash = (hash ^ data[n]) * 0x100000001b3; // FNV prime
    return hash;
}

// Test if the packet with the given file position and pts was already consumed.
// Return false if the packet is new (and add it to the internal list), and
// return true if it was already seen. Packets without a file position are
// identified by a hash of their contents instead.
static bool check_packet_seen(struct sd *sd, struct demux_packet *packet)
{
    struct sd_ass_priv *priv = sd->priv;
    int64_t sig = packet->pos >= 0 ? packet->pos
                                   : hash_data(packet->buffer, packet->len);
    int a = 0;
    int b = priv->num_seen_packets;
    while (a < b) {
        int mid = a + (b - a) / 2;
        struct seen_packet *seen_packet = &priv->seen_packets[mid];
        if (sig == seen_packet->sig && packet->pts == seen_packet->pts) {
            packet->seen_pos = mid;
            return true;
        }
        if (sig > seen_packet->sig ||
            (sig == seen_packet->sig && packet->pts > seen_packet->pts)) {
            a = mid + 1;
        } else {
            b = mid;
        }
    }
    packet->seen_pos = a;
    MP_TARRAY_INSERT_AT(priv, priv->seen_packets, priv->num_seen_packets, a,
                        (struct seen_packet){sig, packet->pts, -1});
    return false;
}

#define UNKNOWN_DURATION (INT_MAX / 1000)

static uint64_t cue_hash_value(uint64_t hash, uint64_t value)
{
    for (int n = 0; n < 8; n++) {
        hash ^= value & 0xff;
        hash *= UINT64_C(1099511628211);
        value >>= 8;
    }
    return hash;
}

uint64_t mp_ass_event_id(const ASS_Event *event)
{
    uint64_t hash = UINT64_C(1469598103934665603);
    hash = cue_hash_value(hash, (uint64_t)(uint32_t)event->ReadOrder);
    hash = cue_hash_value(hash, (uint64_t)event->Start);
    hash = cue_hash_value(hash, (uint64_t)(uint32_t)event->Layer);
    hash = cue_hash_value(hash, (uint64_t)(uint32_t)event->Style);
    for (const unsigned char *text =
             (const unsigned char *)(event->Text ? event->Text : "");
         *text; text++)
    {
        hash ^= *text;
        hash *= UINT64_C(1099511628211);
    }
    return hash;
}

static char *replacement_text(const struct sub_text_replacement *replacements,
                              int num_replacements, ASS_Event *event)
{
    if (num_replacements && event->Text) {
        uint64_t id = mp_ass_event_id(event);
        for (int n = 0; n < num_replacements; n++) {
            const struct sub_text_replacement *r = &replacements[n];
            if (r->id == id && strcmp(r->source, event->Text) == 0)
                return (char *)r->text;
        }
    }
    return event->Text;
}

static char *event_text(struct sd_ass_priv *ctx, ASS_Event *event)
{
    return replacement_text(ctx->replacements, ctx->num_replacements, event);
}

struct ass_event_layout {
    int index;
    int layer;
    int orig_read_order;
    int orig_margin_v;
    int valign;
    bool is_explicit;
    bool detect_collisions;
    bool hidden;
    char *orig_text;
    char *render_text;
    int render_margin_v;
    int render_read_order;
};

static bool match_ass_tag(const char **p, const char *name)
{
    size_t len = strlen(name);
    if (strncmp(*p, name, len) != 0)
        return false;
    *p += len;
    return true;
}

static bool ass_effect_is_scroll(const char *effect)
{
    if (!effect || !effect[0])
        return false;
    return strncmp(effect, "Banner;", 7) == 0 ||
           strncmp(effect, "Scroll up;", 10) == 0 ||
           strncmp(effect, "Scroll down;", 12) == 0;
}

// Matches libass ass_event_has_hard_overrides().
static bool ass_text_has_hard_overrides(const char *str)
{
    if (!str)
        return false;
    while (*str) {
        if (str[0] == '\\' && str[1] != '\0') {
            str += 2;
        } else if (str[0] == '{') {
            str++;
            while (*str && *str != '}') {
                if (*str == '\\') {
                    const char *p = str + 1;
                    if (match_ass_tag(&p, "pos") || match_ass_tag(&p, "move") ||
                        match_ass_tag(&p, "clip") || match_ass_tag(&p, "iclip") ||
                        match_ass_tag(&p, "org") || match_ass_tag(&p, "pbo") ||
                        match_ass_tag(&p, "p"))
                        return true;
                }
                str++;
            }
        } else {
            str++;
        }
    }
    return false;
}

static int parse_ass_int(const char *p, const char *end)
{
    while (p < end && (*p == ' ' || *p == '\t'))
        p++;
    bool neg = false;
    if (p < end && (*p == '+' || *p == '-')) {
        neg = (*p == '-');
        p++;
    }
    int64_t val = 0;
    while (p < end && *p >= '0' && *p <= '9') {
        if (val < INT_MAX)
            val = val * 10 + (*p - '0');
        p++;
    }
    if (neg)
        val = -val;
    return (int)MPCLAMP(val, INT_MIN, INT_MAX);
}

static int ass_numpad_to_align(int val)
{
    int halign = ((val - 1) % 3) + 1;
    if (val <= 3)
        return VALIGN_SUB | halign;
    if (val <= 6)
        return VALIGN_CENTER | halign;
    return VALIGN_TOP | halign;
}

static int scale_ass_margin_v(int orig_margin_v, int play_res_y,
                              double font_scale)
{
    if (orig_margin_v <= 0 || font_scale <= 0.0 ||
        fabs(font_scale - 1.0) <= 1e-6)
        return orig_margin_v;
    if (play_res_y <= 0)
        play_res_y = MP_ASS_FONT_PLAYRESY;
    long scaled = lrint((double)orig_margin_v * font_scale);
    if (scaled < 1)
        scaled = 1;
    if (font_scale > 1.0) {
        int max_margin = MPMAX(orig_margin_v, play_res_y / 2);
        if (scaled > max_margin)
            scaled = max_margin;
    }
    return (int)MPCLAMP(scaled, 1, INT_MAX);
}

static struct ass_event_layout inspect_ass_event_layout(
    const ASS_Track *track, const ASS_Event *event, char *render_text, int index)
{
    const ASS_Style *style = (event->Style >= 0 && event->Style < track->n_styles)
        ? &track->styles[event->Style] : NULL;
    int style_align = style ? style->Alignment : (VALIGN_SUB | HALIGN_CENTER);
    int align = style_align;
    bool parsed_align = false;
    bool is_explicit = ass_effect_is_scroll(event->Effect) ||
                       ass_text_has_hard_overrides(render_text);
    bool detect_collisions = !is_explicit;

    if (!is_explicit && render_text) {
        const char *p = render_text;
        while (*p) {
            if (p[0] == '\\' && p[1] != '\0') {
                p += 2;
                continue;
            }
            if (p[0] != '{') {
                p++;
                continue;
            }
            p++;
            while (*p && *p != '}') {
                if (*p != '\\') {
                    p++;
                    continue;
                }
                p++;
                while (*p == ' ' || *p == '\t')
                    p++;
                const char *tag_start = p;
                while (*p && *p != '\\' && *p != '}' && *p != '(')
                    p++;
                const char *tag_end = p;
                bool has_paren = (*p == '(');
                if (has_paren) {
                    p++;
                    while (*p && *p != ')' && *p != '}') {
                        if (*p == '\\') {
                            while (*p && *p != ')' && *p != '}')
                                p++;
                            break;
                        }
                        p++;
                    }
                    if (*p == ')')
                        p++;
                }
                while (tag_end > tag_start &&
                       (tag_end[-1] == ' ' || tag_end[-1] == '\t'))
                    tag_end--;
                const char *t = tag_start;
                if (has_paren && match_ass_tag(&t, "t") && t == tag_end) {
                    detect_collisions = false;
                } else if (match_ass_tag(&t, "alpha")) {
                    // Ignore \alpha so it cannot match \a below.
                } else if (match_ass_tag(&t, "an")) {
                    if (!parsed_align) {
                        int val = parse_ass_int(t, tag_end);
                        align = (val >= 1 && val <= 9)
                            ? ass_numpad_to_align(val) : style_align;
                        parsed_align = true;
                    }
                } else if (match_ass_tag(&t, "a")) {
                    if (!parsed_align) {
                        int val = parse_ass_int(t, tag_end);
                        align = (val >= 1 && val <= 11)
                            ? (((val & 3) == 0) ? 5 : val) : style_align;
                        parsed_align = true;
                    }
                }
            }
            if (*p == '}')
                p++;
        }
    }

    int orig_margin_v = event->MarginV ? event->MarginV
                                       : (style ? style->MarginV : 0);
    return (struct ass_event_layout){
        .index = index,
        .layer = event->Layer,
        .orig_read_order = event->ReadOrder,
        .orig_margin_v = orig_margin_v,
        .valign = align & 12,
        .is_explicit = is_explicit,
        .detect_collisions = detect_collisions,
        .orig_text = event->Text,
        .render_text = render_text,
        .render_margin_v = event->MarginV,
        .render_read_order = event->ReadOrder,
    };
}

static int cmp_layout_by_layer_readorder(const void *a, const void *b)
{
    const struct ass_event_layout *ea = a;
    const struct ass_event_layout *eb = b;
    if (ea->layer != eb->layer)
        return (ea->layer > eb->layer) - (ea->layer < eb->layer);
    if (ea->orig_read_order != eb->orig_read_order)
        return (ea->orig_read_order > eb->orig_read_order) -
               (ea->orig_read_order < eb->orig_read_order);
    return (ea->index > eb->index) - (ea->index < eb->index);
}

static int cmp_layout_by_margin(const void *a, const void *b)
{
    const struct ass_event_layout *ea = a;
    const struct ass_event_layout *eb = b;
    if (ea->orig_margin_v != eb->orig_margin_v)
        return (ea->orig_margin_v > eb->orig_margin_v) -
               (ea->orig_margin_v < eb->orig_margin_v);
    if (ea->orig_read_order != eb->orig_read_order)
        return (ea->orig_read_order > eb->orig_read_order) -
               (ea->orig_read_order < eb->orig_read_order);
    return (ea->index > eb->index) - (ea->index < eb->index);
}

// Keep colliding dialogue events ordered from the nearest screen edge outward
// (ascending MarginV) so font scaling or wrapping pushes outer lines further
// inward instead of flipping inner lines past them.
static bool stabilize_layer_collision_order(void *tmp,
                                            struct ass_event_layout *active,
                                            int n_active)
{
    if (n_active < 2)
        return false;

    qsort(active, n_active, sizeof(*active), cmp_layout_by_layer_readorder);

    bool changed_any = false;
    int *slots = talloc_array(tmp, int, n_active);
    struct ass_event_layout *group = talloc_array(tmp, struct ass_event_layout, n_active);

    static const int valigns[] = { VALIGN_SUB, VALIGN_TOP };

    for (int start = 0; start < n_active;) {
        int end = start + 1;
        while (end < n_active && active[end].layer == active[start].layer)
            end++;

        bool layer_changed = false;
        if (end - start >= 2) {
            for (int v = 0; v < MP_ARRAY_SIZE(valigns); v++) {
                int n_group = 0;
                bool out_of_order = false;
                for (int i = start; i < end; i++) {
                    if (active[i].hidden || active[i].is_explicit ||
                        !active[i].detect_collisions ||
                        active[i].valign != valigns[v])
                        continue;
                    if (n_group > 0 &&
                        active[i].orig_margin_v < group[n_group - 1].orig_margin_v)
                        out_of_order = true;
                    slots[n_group] = i;
                    group[n_group] = active[i];
                    n_group++;
                }
                if (!out_of_order)
                    continue;
                qsort(group, n_group, sizeof(*group), cmp_layout_by_margin);
                for (int k = 0; k < n_group; k++)
                    active[slots[k]] = group[k];
                layer_changed = true;
            }
        }
        if (layer_changed) {
            for (int i = start; i < end; i++)
                active[i].render_read_order = i - start;
            changed_any = true;
        }
        start = end;
    }
    return changed_any;
}

static bool is_ass_bottom_dialogue(const ASS_Track *track,
                                   const struct ass_event_layout *item)
{
    if (item->is_explicit || item->valign != VALIGN_SUB)
        return false;
    int play_res_y = track->PlayResY > 0 ? track->PlayResY : MP_ASS_FONT_PLAYRESY;
    // Bottom-aligned events whose MarginV lifts their baseline into the upper
    // half of the script canvas are upper-screen text, not bottom dialogue.
    if (item->orig_margin_v * 2 >= play_res_y)
        return false;
    return true;
}

ASS_Image *mp_ass_render_frame(
    ASS_Renderer *renderer, ASS_Track *track, long long ts, int *changed,
    const struct mp_ass_render_opts *opts)
{
    const struct sub_text_replacement *replacements = opts ? opts->replacements : NULL;
    int num_replacements = opts ? opts->num_replacements : 0;
    long long prune_delay = opts ? opts->prune_delay : -1;
    double font_scale = opts ? opts->font_scale : 1.0;
    bool preserve_layout = opts ? opts->preserve_layout : false;
    enum mp_ass_event_filter event_filter =
        opts ? opts->event_filter : MP_ASS_EVENT_ALL;
    bool defer_prune = opts ? opts->defer_prune : false;
    int unscaled_default_margin_v =
        opts ? opts->unscaled_default_margin_v : 0;
#if LIBASS_VERSION < 0x01703010
    (void)prune_delay;
#endif
    // No packet parsing or decoder callbacks can run while the caller holds
    // its lock. Active events may receive temporary Text, MarginV, ReadOrder,
    // or Duration overrides during rendering and are restored before pruning.
    void *tmp = NULL;
    struct ass_event_layout *active = NULL;
    int n_active = 0;
    int n_kept = 0;
    bool need_override = false;
    bool need_layout = preserve_layout || event_filter != MP_ASS_EVENT_ALL;

    if (track->n_events && (num_replacements || need_layout)) {
        for (int n = 0; n < track->n_events; n++) {
            ASS_Event *event = &track->events[n];
            if (ts >= event->Start && ts < event->Start + event->Duration)
                n_active++;
        }
    }

    if (n_active > 0) {
        tmp = talloc_new(NULL);
        active = talloc_array(tmp, struct ass_event_layout, n_active);
        int pos = 0;
        for (int n = 0; n < track->n_events; n++) {
            ASS_Event *event = &track->events[n];
            if (ts < event->Start || ts >= event->Start + event->Duration)
                continue;
            char *rtext = replacement_text(replacements, num_replacements, event);
            if (rtext != event->Text)
                need_override = true;
            struct ass_event_layout item = need_layout
                ? inspect_ass_event_layout(track, event, rtext, n)
                : (struct ass_event_layout){
                    .index = n,
                    .orig_text = event->Text,
                    .render_text = rtext,
                    .render_margin_v = event->MarginV,
                    .render_read_order = event->ReadOrder,
                };
            bool is_bottom = is_ass_bottom_dialogue(track, &item);
            bool keep = event_filter == MP_ASS_EVENT_ALL ||
                        (event_filter == MP_ASS_EVENT_BOTTOM_ONLY && is_bottom) ||
                        (event_filter == MP_ASS_EVENT_NON_BOTTOM_ONLY && !is_bottom);
            if (!keep) {
                item.hidden = true;
                need_override = true;
            } else {
                n_kept++;
                if (event_filter == MP_ASS_EVENT_NON_BOTTOM_ONLY) {
                    if (unscaled_default_margin_v > 0 && event->MarginV == 0) {
                        item.render_margin_v = unscaled_default_margin_v;
                        need_override = true;
                    }
                } else if (preserve_layout && !item.is_explicit &&
                           (item.valign == VALIGN_SUB || item.valign == VALIGN_TOP) &&
                           item.orig_margin_v > 0)
                {
                    int scaled = scale_ass_margin_v(item.orig_margin_v,
                                                    track->PlayResY, font_scale);
                    if (scaled != item.orig_margin_v) {
                        item.render_margin_v = scaled;
                        need_override = true;
                    }
                }
            }
            active[pos++] = item;
        }
        if (event_filter != MP_ASS_EVENT_ALL && n_kept == 0) {
            if (changed)
                *changed = 0;
#if LIBASS_VERSION >= 0x01703010
            if (!defer_prune) {
                ass_configure_prune(track, prune_delay);
                if (prune_delay >= 0)
                    ass_prune_events(track, ts - prune_delay);
            }
#endif
            talloc_free(tmp);
            return NULL;
        }
        if (preserve_layout && event_filter != MP_ASS_EVENT_NON_BOTTOM_ONLY &&
            stabilize_layer_collision_order(tmp, active, n_active))
        {
            need_override = true;
        }
    } else if (event_filter != MP_ASS_EVENT_ALL) {
        if (changed)
            *changed = 0;
#if LIBASS_VERSION >= 0x01703010
        if (!defer_prune) {
            ass_configure_prune(track, prune_delay);
            if (prune_delay >= 0)
                ass_prune_events(track, ts - prune_delay);
        }
#endif
        return NULL;
    }

    int *saved_margin_v = NULL;
    int *saved_read_order = NULL;
    long long *saved_duration = NULL;
    if (need_override || defer_prune) {
#if LIBASS_VERSION >= 0x01703010
        // libass may compact/free events during rendering. Delay that until
        // canonical fields are restored, preserving the user's prune policy.
        ass_configure_prune(track, -1);
#endif
    }
    if (need_override) {
        saved_margin_v = talloc_array(tmp, int, n_active);
        saved_read_order = talloc_array(tmp, int, n_active);
        saved_duration = talloc_array(tmp, long long, n_active);
        for (int i = 0; i < n_active; i++) {
            ASS_Event *event = &track->events[active[i].index];
            saved_margin_v[i] = event->MarginV;
            saved_read_order[i] = event->ReadOrder;
            saved_duration[i] = event->Duration;
            if (active[i].hidden) {
                event->Duration = 0;
            } else {
                event->Text = active[i].render_text;
                event->MarginV = active[i].render_margin_v;
                event->ReadOrder = active[i].render_read_order;
            }
        }
    }

    ASS_Image *images = ass_render_frame(renderer, track, ts, changed);

    if (need_override) {
        for (int i = 0; i < n_active; i++) {
            ASS_Event *event = &track->events[active[i].index];
            event->Text = active[i].orig_text;
            event->MarginV = saved_margin_v[i];
            event->ReadOrder = saved_read_order[i];
            event->Duration = saved_duration[i];
        }
    }
#if LIBASS_VERSION >= 0x01703010
    if ((need_override || defer_prune) && !defer_prune) {
        ass_configure_prune(track, prune_delay);
        if (prune_delay >= 0)
            ass_prune_events(track, ts - prune_delay);
    }
#endif
    talloc_free(tmp);
    return images;
}

ASS_Image *mp_ass_render_replacements(
    ASS_Renderer *renderer, ASS_Track *track, long long ts, int *changed,
    const struct sub_text_replacement *replacements, int num_replacements,
    long long prune_delay)
{
    struct mp_ass_render_opts opts = {
        .replacements = replacements,
        .num_replacements = num_replacements,
        .prune_delay = prune_delay,
        .font_scale = 1.0,
        .preserve_layout = false,
    };
    return mp_ass_render_frame(renderer, track, ts, changed, &opts);
}

static void clear_replacements(struct sd_ass_priv *ctx)
{
    TA_FREEP(&ctx->replacements);
    ctx->num_replacements = 0;
}

static struct sub_translate_ass_sample layout_sample(
    struct sd_ass_priv *ctx, ASS_Event *event)
{
    ASS_Track *track = ctx->ass_track;
    ASS_Style *style = event->Style >= 0 && event->Style < track->n_styles
        ? &track->styles[event->Style] : NULL;
    return (struct sub_translate_ass_sample){
        .text = event->Text,
        .style = event->Style,
        .font_size = style ? style->FontSize : 0,
        .start = event->Start / 1000.0,
        .duration = event->Duration / 1000.0,
        .normal_layout = !ctx->is_converted && style &&
            style->Alignment == 2 && !style->Italic && style->Angle == 0 &&
            style->ScaleX == 1 && style->ScaleY == 1 &&
            !event->Layer && !event->MarginL && !event->MarginR &&
            !event->MarginV && (!event->Name || !event->Name[0]) &&
            (!event->Effect || !event->Effect[0]),
    };
}

static int layout_samples(struct sd *sd,
                          struct sub_translate_ass_sample *samples,
                          bool *changed)
{
    struct sd_ass_priv *ctx = sd->priv;
    if (ctx->is_converted) {
        *changed = false;
        return 0;
    }
    int count = MPMIN(ctx->ass_track->n_events, SUB_TRANSLATE_ASS_LAYOUT_SAMPLES);
    uint64_t hash = UINT64_C(1469598103934665603);
    for (int n = 0; n < count; n++) {
        ASS_Event *event = &ctx->ass_track->events[n];
        samples[n] = layout_sample(ctx, event);
        hash = cue_hash_value(hash, mp_ass_event_id(event));
        hash = cue_hash_value(hash, event->Duration);
    }
    *changed = ctx->layout_sample_hash != hash;
    ctx->layout_sample_hash = hash;
    return count;
}

static void emit_text_event(struct sd *sd, ASS_Event *event,
                            const struct sub_translate_ass_sample *samples,
                            int num_samples)
{
    struct sd_ass_priv *ctx = sd->priv;
    if (!sd->text_cue_callback || !event->Text)
        return;

    char *plain = NULL;
    bstr text = sd_ass_to_plaintext(&plain, event->Text);
    bool visible = false;
    for (int n = 0; n < text.len; n++) {
        if (text.start[n] != ' ' && text.start[n] != '\t' &&
            text.start[n] != '\r' && text.start[n] != '\n')
        {
            visible = true;
            break;
        }
    }
    if (visible) {
        struct sub_translate_ass_sample sample = layout_sample(ctx, event);
        struct sub_text_cue cue = {
            .id = mp_ass_event_id(event),
            .start = event->Start / 1000.0,
            .duration = event->Duration / 1000.0,
            .text = plain,
            .ass = !ctx->is_converted || lavc_conv_is_styled(ctx->converter)
                ? event->Text : NULL,
            .ass_primary_end =
                sub_translate_ass_primary_end(samples, num_samples, &sample),
        };
        sd->text_cue_callback(sd->text_cue_callback_ctx, &cue);
    }
    talloc_free(plain);
}

static void emit_text_events_from(struct sd *sd, int first)
{
    struct sd_ass_priv *ctx = sd->priv;
    if (!sd->text_cue_callback)
        return;
    struct sub_translate_ass_sample samples[SUB_TRANSLATE_ASS_LAYOUT_SAMPLES];
    bool changed;
    int num_samples = layout_samples(sd, samples, &changed);
    // Newly decoded evidence can change an earlier cue's translation scope.
    // Re-emission bumps its controller revision, rejecting old full-cue work.
    if (changed)
        first = 0;
    first = MPCLAMP(first, 0, ctx->ass_track->n_events);
    for (int n = first; n < ctx->ass_track->n_events; n++)
        emit_text_event(sd, &ctx->ass_track->events[n], samples, num_samples);
}

static void decode(struct sd *sd, struct demux_packet *packet)
{
    struct sd_ass_priv *ctx = sd->priv;
    ASS_Track *track = ctx->ass_track;
    int publish_from = track->n_events;

    packet->sub_duration = packet->duration;

    if (ctx->converter) {
        if (!sd->opts->sub_clear_on_seek && check_packet_seen(sd, packet))
            return;

        double sub_pts = 0;
        double sub_duration = 0;
        char **r = lavc_conv_decode(ctx->converter, packet, &sub_pts,
                                    &sub_duration);
        if (sd->opts->sub_stretch_durations ||
            packet->duration < 0 || sub_duration == UINT32_MAX) {
            MP_VERBOSE(sd, "Subtitle with unknown duration.\n");
            sub_duration = UNKNOWN_DURATION;
        }

        for (int n = 0; r && r[n]; n++) {
            struct demux_packet pkt2 = {
                .pts = sub_pts,
                .duration = sub_duration,
                .buffer = r[n],
                .len = strlen(r[n]),
            };
            int added_from = filter_and_add(sd, &pkt2);
            if (added_from >= 0)
                publish_from = MPMIN(publish_from, added_from);
        }
        for (int n = track->n_events - 1; n >= 0; n--) {
            if (track->events[track->n_events - 1].Start == track->events[n].Start)
                continue;
            if (track->events[n].Duration == UNKNOWN_DURATION * 1000) {
                if (track->events[n].Start < track->events[n + 1].Start) {
                    track->events[n].Duration = track->events[n + 1].Start -
                                                track->events[n].Start;
                    publish_from = MPMIN(publish_from, n);
                } else if (track->events[n].Start == track->events[n + 1].Start) {
                    track->events[n].Duration = track->events[n + 1].Duration;
                    publish_from = MPMIN(publish_from, n);
                }
            }
            if (n > 0 && track->events[n].Start != track->events[n - 1].Start)
                break;
        }
        emit_text_events_from(sd, publish_from);
    } else {
        // Note that for this packet format, libass has an internal mechanism
        // for discarding duplicate (already seen) packets but we check this
        // anyways for our purposes for ASS subtitles.
        packet->seen = check_packet_seen(sd, packet);
        int added_from = filter_and_add(sd, packet);
        if (added_from >= 0)
            emit_text_events_from(sd, added_from);
    }
}

// Calculate the height used for scaling subtitle text size so --sub-scale-with-window
// can undo this scale and use frame size instead. The algorithm used is the following:
// - If use_margins is disabled, the text is scaled with the visual size of the video.
// - If use_margins is enabled, the text is scaled with the size of the video
//   as if the video is resized to "fit" the size of the frame.
static float get_libass_scale_height(struct mp_osd_res *dim, bool use_margins)
{
    float vidw = dim->w - (dim->ml + dim->mr);
    float vidh = dim->h - (dim->mt + dim->mb);
    if (!use_margins || vidw < 1.0)
        return vidh;
    else
        return MPMIN(dim->h, dim->w / vidw * vidh);
}

static double configure_ass_renderer(struct sd *sd, ASS_Renderer *priv,
                                     struct mp_osd_res *dim, bool converted,
                                     bool apply_user_scale)
{
    struct mp_subtitle_opts *opts = sd->opts;
    struct mp_subtitle_shared_opts *shared_opts = sd->shared_opts;

    ass_set_frame_size(priv, dim->w, dim->h);
    ass_set_margins(priv, dim->mt, dim->mb, dim->ml, dim->mr);

    bool set_use_margins = false;
    float set_sub_pos = 0.0f;
    float set_line_spacing = 0;
    float set_font_scale = 1;
    int set_hinting = 0;
    bool set_scale_with_window = false;
    bool set_scale_by_window = true;
    bool total_override = false;

    // With forced overrides, apply the --sub-* specific options
    if (converted || shared_opts->ass_style_override[sd->order] == ASS_STYLE_OVERRIDE_FORCE) {
        set_scale_with_window = opts->sub_scale_with_window;
        set_use_margins = opts->sub_use_margins;
        set_scale_by_window = opts->sub_scale_by_window;
        total_override = true;
    } else {
        set_scale_with_window = opts->ass_scale_with_window;
        set_use_margins = opts->ass_use_margins;
    }
    if (converted || shared_opts->ass_style_override[sd->order]) {
        if (apply_user_scale &&
            shared_opts->sub_pos_mode[sd->order] != SUB_POSITION_RELATIVE)
            set_sub_pos = 100.0f - shared_opts->sub_pos[sd->order];
        set_line_spacing = opts->sub_line_spacing;
        set_hinting = opts->sub_hinting;
    }
    if (apply_user_scale &&
        (total_override || shared_opts->ass_style_override[sd->order] == ASS_STYLE_OVERRIDE_SCALE))
    {
        set_font_scale = shared_opts->sub_scale[sd->order];
    }
    if (set_scale_with_window) {
        set_font_scale *= dim->h / MPMAX(get_libass_scale_height(dim, set_use_margins), 1);
    }
    if (!set_scale_by_window) {
        double factor = dim->h / 720.0;
        if (factor != 0.0)
            set_font_scale /= factor;
    }
    ass_set_use_margins(priv, set_use_margins);
    ass_set_line_position(priv, set_sub_pos);
    ass_set_shaper(priv, opts->sub_shaper);
    int set_force_flags = 0;
    if (total_override) {
        set_force_flags |= ASS_OVERRIDE_BIT_FONT_NAME
                            | ASS_OVERRIDE_BIT_FONT_SIZE_FIELDS
                            | ASS_OVERRIDE_BIT_COLORS
                            | ASS_OVERRIDE_BIT_BORDER;
        if (!opts->sub_scale_signs)
            set_force_flags |= ASS_OVERRIDE_BIT_SELECTIVE_FONT_SCALE;
#if LIBASS_VERSION >= 0x01703020
        set_force_flags |= ASS_OVERRIDE_BIT_BLUR;
#endif
    }
    if (shared_opts->ass_style_override[sd->order] == ASS_STYLE_OVERRIDE_SCALE &&
        !opts->sub_scale_signs)
        set_force_flags |= ASS_OVERRIDE_BIT_SELECTIVE_FONT_SCALE;
    if (converted)
        set_force_flags |= ASS_OVERRIDE_BIT_ALIGNMENT;
#if LIBASS_VERSION >= 0x01306000
    if ((converted || shared_opts->ass_style_override[sd->order]) && opts->ass_justify)
        set_force_flags |= ASS_OVERRIDE_BIT_JUSTIFY;
#endif
    ass_set_selective_style_override_enabled(priv, set_force_flags);
    ASS_Style style = {0};
    mp_ass_set_style(&style, MP_ASS_FONT_PLAYRESY, opts->sub_style);
    ass_set_selective_style_override(priv, &style);
    free(style.FontName);
    ass_set_font_scale(priv, set_font_scale);
    ass_set_hinting(priv, set_hinting);
    ass_set_line_spacing(priv, set_line_spacing);
    return set_font_scale;
}

static void configure_ass(struct sd *sd, struct mp_osd_res *dim,
                          bool converted, ASS_Track *track)
{
    struct mp_subtitle_opts *opts = sd->opts;
    struct mp_subtitle_shared_opts *shared_opts = sd->shared_opts;
    struct sd_ass_priv *ctx = sd->priv;

    double set_font_scale = configure_ass_renderer(
        sd, ctx->ass_renderer, dim, converted, true);
    ctx->ass_font_scale = set_font_scale;
    ctx->ass_base_font_scale = 1.0;
    {
        bool total_override = converted ||
            shared_opts->ass_style_override[sd->order] == ASS_STYLE_OVERRIDE_FORCE;
        bool use_margins = total_override ? opts->sub_use_margins : opts->ass_use_margins;
        bool scale_with_window = total_override
            ? opts->sub_scale_with_window : opts->ass_scale_with_window;
        bool scale_by_window = total_override ? opts->sub_scale_by_window : true;
        if (scale_with_window) {
            ctx->ass_base_font_scale *=
                dim->h / MPMAX(get_libass_scale_height(dim, use_margins), 1);
        }
        if (!scale_by_window) {
            double factor = dim->h / 720.0;
            if (factor != 0.0)
                ctx->ass_base_font_scale /= factor;
        }
    }
    ctx->converted_unscaled_margin_v = 0;
    ctx->ass_unscaled_configured = false;

    if (converted && track->default_style < track->n_styles) {
        mp_ass_set_style(track->styles + track->default_style,
                         track->PlayResY, opts->sub_style);
    }
    ctx->ass_preserve_layout =
        !converted &&
        shared_opts->ass_style_override[sd->order] != ASS_STYLE_OVERRIDE_NONE;
#if LIBASS_VERSION >= 0x01600010
    if (converted) {
        ass_track_set_feature(track, ASS_FEATURE_WRAP_UNICODE, 1);
        if (!opts->sub_vsfilter_bidi_compat) {
            for (int n = 0; n < track->n_styles; n++) {
                track->styles[n].Encoding = -1;
            }
            ass_track_set_feature(track, ASS_FEATURE_BIDI_BRACKETS, 1);
            ass_track_set_feature(track, ASS_FEATURE_WHOLE_TEXT_LAYOUT, 1);
        }
    }
#endif
    if (converted) {
        bool override_playres = true;
        char **ass_style_override_list = opts->ass_style_override_list;
        for (int i = 0; ass_style_override_list && ass_style_override_list[i]; i++) {
            if (bstr_find0(bstr0(ass_style_override_list[i]), "PlayResX") >= 0)
                override_playres = false;
        }

        // srt to ass conversion from ffmpeg has fixed PlayResX of 384 with an
        // aspect of 4:3. Starting with libass f08f8ea5 (pre 0.17) PlayResX
        // affects shadow and border widths, among others, so to render borders
        // and shadows correctly, we adjust PlayResX according to the DAR.
        // But PlayResX also affects margins, so we adjust those too.
        // This should ensure basic srt-to-ass ffmpeg conversion has correct
        // borders, but there could be other issues with some srt extensions
        // and/or different source formats which would be exposed over time.
        // Make these adjustments only if the user didn't set PlayResX.
        if (override_playres) {
            int vidw = dim->w - (dim->ml + dim->mr);
            int vidh = dim->h - (dim->mt + dim->mb);
            track->PlayResX = track->PlayResY * (double)vidw / MPMAX(vidh, 1);
            // ffmpeg and mpv use a default PlayResX of 384 when it is not known,
            // this comes from VSFilter.
            double fix_margins = track->PlayResX / (double)MP_ASS_FONT_PLAYRESX;
            if (track->default_style >= 0 && track->default_style < track->n_styles) {
                ctx->converted_unscaled_margin_v = lrint(
                    track->styles[track->default_style].MarginV *
                    ctx->ass_base_font_scale);
            }
            for (int n = 0; n < track->n_styles; n++) {
                track->styles[n].MarginL = lrint(track->styles[n].MarginL * fix_margins);
                track->styles[n].MarginR = lrint(track->styles[n].MarginR * fix_margins);
                track->styles[n].MarginV = lrint(track->styles[n].MarginV * set_font_scale);
            }
        }
    }
}

static bool has_overrides(char *s)
{
    if (!s)
        return false;
    return strstr(s, "\\pos") || strstr(s, "\\move") || strstr(s, "\\clip") ||
           strstr(s, "\\iclip") || strstr(s, "\\org") || strstr(s, "\\p");
}

#define END(ev) ((ev)->Start + (ev)->Duration)

static long long find_timestamp(struct sd *sd, double pts)
{
    struct sd_ass_priv *priv = sd->priv;
    if (pts == MP_NOPTS_VALUE)
        return 0;

    long long ts = floor(pts * 1000 + 1e-6);

    if (!sd->opts->sub_fix_timing ||
        sd->shared_opts->ass_style_override[sd->order] == ASS_STYLE_OVERRIDE_NONE)
        return ts;

    // Try to fix small gaps and overlaps.
    ASS_Track *track = priv->ass_track;
    int threshold = sd->opts->sub_fix_timing_threshold;
    int keep = sd->opts->sub_fix_timing_keep;

    // Find the "current" event.
    ASS_Event *ev[2] = {0};
    int n_ev = 0;
    for (int n = 0; n < track->n_events; n++) {
        ASS_Event *event = &track->events[n];
        if (ts >= event->Start - threshold && ts <= END(event) + threshold) {
            if (n_ev >= MP_ARRAY_SIZE(ev))
                return ts; // multiple overlaps - give up (probably complex subs)
            ev[n_ev++] = event;
        }
    }

    if (n_ev != 2)
        return ts;

    // Simple/minor heuristic against destroying typesetting.
    if (ev[0]->Style != ev[1]->Style || has_overrides(ev[0]->Text) ||
        has_overrides(ev[1]->Text))
        return ts;

    // Sort by start timestamps.
    if (ev[0]->Start > ev[1]->Start)
        MPSWAP(ASS_Event*, ev[0], ev[1]);

    // We want to fix partial overlaps only.
    if (END(ev[0]) >= END(ev[1]))
        return ts;

    if (ev[0]->Duration < keep || ev[1]->Duration < keep)
        return ts;

    // Gap between the events -> move ts to show the end of the first event.
    if (ts >= END(ev[0]) && ts < ev[1]->Start && END(ev[0]) < ev[1]->Start &&
        END(ev[0]) + threshold >= ev[1]->Start)
        return END(ev[0]) - 1;

    // Overlap -> move ts to the (exclusive) end of the first event.
    // Relies on the fact that the ASS_Renderer has no overlap registered, even
    // if there is one. This happens to work because we never render the
    // overlapped state, and libass never resolves a collision.
    if (ts >= ev[1]->Start && ts <= END(ev[0]) && END(ev[0]) > ev[1]->Start &&
        END(ev[0]) <= ev[1]->Start + threshold)
        return END(ev[0]);

    return ts;
}

#undef END

static ASS_Image *clone_ass_image_list(void *talloc_ctx, const ASS_Image *src)
{
    ASS_Image *head = NULL;
    ASS_Image **tail = &head;
    for (const ASS_Image *img = src; img; img = img->next) {
        if (img->w <= 0 || img->h <= 0 || !img->bitmap)
            continue;
        ASS_Image *copy = talloc_zero(talloc_ctx, ASS_Image);
        *copy = *img;
        copy->next = NULL;
        copy->stride = img->w;
        size_t size = (size_t)img->w * (size_t)img->h;
        copy->bitmap = talloc_array(talloc_ctx, unsigned char, size);
        memcpy_pic(copy->bitmap, img->bitmap, img->w, img->h,
                   copy->stride, img->stride);
        *tail = copy;
        tail = &copy->next;
    }
    return head;
}

// Rewrite an ASS event's text so libass computes identical glyph metrics and
// reserves the exact same collision box, while suppressing every visible pixel
// (alpha = 0xFF on all channels, immune to inline \alpha/\1a-\4a/\r overrides).
static char *make_ghost_event_text(void *talloc_ctx, const char *text)
{
    static const char hide_tags[] = "\\alpha&HFF&\\1a&HFF&\\2a&HFF&\\3a&HFF&\\4a&HFF&";
    if (!text || !text[0])
        return talloc_strdup(talloc_ctx, "");

    bstr out = {0};
    bstr_xappend(talloc_ctx, &out, bstr0("{"));
    bstr_xappend(talloc_ctx, &out, bstr0(hide_tags));
    bstr_xappend(talloc_ctx, &out, bstr0("}"));

    const char *p = text;
    while (*p) {
        if (*p != '{') {
            const char *start = p;
            while (*p && *p != '{')
                p++;
            bstr_xappend(talloc_ctx, &out, (bstr){(char *)start, p - start});
            continue;
        }
        bstr_xappend(talloc_ctx, &out, bstr0("{"));
        p++;
        while (*p && *p != '}') {
            if (*p == '\\') {
                const char *tag = p + 1;
                bool is_alpha_tag =
                    (strncmp(tag, "alpha", 5) == 0) ||
                    ((tag[0] >= '1' && tag[0] <= '4') && tag[1] == 'a');
                if (is_alpha_tag) {
                    p = tag;
                    while (*p && *p != '\\' && *p != '}' && *p != ')')
                        p++;
                    continue;
                }
            }
            const char *ch = p++;
            bstr_xappend(talloc_ctx, &out, (bstr){(char *)ch, 1});
        }
        bstr_xappend(talloc_ctx, &out, bstr0(hide_tags));
        if (*p == '}') {
            bstr_xappend(talloc_ctx, &out, bstr0("}"));
            p++;
        } else {
            bstr_xappend(talloc_ctx, &out, bstr0("}"));
        }
    }
    return out.start ? (char *)out.start : talloc_strdup(talloc_ctx, "");
}

static void render_ass_bottom_only(struct sd *sd, ASS_Renderer *renderer,
                                   ASS_Renderer *unscaled, ASS_Track *track,
                                   long long ts, bool converted, bool no_ass,
                                   int format, struct sub_bitmaps *res)
{
    struct sd_ass_priv *ctx = sd->priv;
    struct mp_subtitle_opts *opts = sd->opts;
    double prune_delay = opts->ass_prune_delay * 1000.0;
    const struct sub_text_replacement *replacements = ctx->replacements;
    int num_replacements = no_ass ? 0 : ctx->num_replacements;

    int n_active = 0;
    for (int n = 0; n < track->n_events; n++) {
        ASS_Event *event = &track->events[n];
        if (ts >= event->Start && ts < event->Start + event->Duration)
            n_active++;
    }

    if (n_active == 0) {
#if LIBASS_VERSION >= 0x01703010
        ass_configure_prune(track, prune_delay);
        if (prune_delay >= 0)
            ass_prune_events(track, ts - prune_delay);
#endif
        bool repack = ctx->force_repack || !ctx->last_bottom_only ||
                      ctx->last_bottom_run_sig != 0;
        mp_sub_packer_pack_ass(ctx->packer, NULL, NULL, 0, repack,
                               !converted, format, res);
        ctx->force_repack = false;
        ctx->last_bottom_only = true;
        ctx->last_bottom_run_sig = 0;
        return;
    }

    void *tmp = talloc_new(NULL);
    struct ass_event_layout *active =
        talloc_array(tmp, struct ass_event_layout, n_active);
    int pos = 0;
    for (int n = 0; n < track->n_events; n++) {
        ASS_Event *event = &track->events[n];
        if (ts < event->Start || ts >= event->Start + event->Duration)
            continue;
        char *rtext = replacement_text(replacements, num_replacements, event);
        active[pos++] = inspect_ass_event_layout(track, event, rtext, n);
    }

    // Sort active events in exact ASS compositing order: (Layer, ReadOrder, index).
    qsort(active, n_active, sizeof(*active), cmp_layout_by_layer_readorder);

    int *saved_margin_v = talloc_array(tmp, int, n_active);
    int *saved_read_order = talloc_array(tmp, int, n_active);
    long long *saved_duration = talloc_array(tmp, long long, n_active);
    bool *event_is_bottom = talloc_array(tmp, bool, n_active);
    int *event_run = talloc_array(tmp, int, n_active);
    bool *run_is_bottom = talloc_array(tmp, bool, n_active);
    int *effective_margin_v = talloc_array(tmp, int, n_active);
    int *effective_read_order = talloc_array(tmp, int, n_active);
    char **ghost_texts = talloc_zero_array(tmp, char *, n_active);

    int num_runs = 0;
    for (int i = 0; i < n_active; i++) {
        ASS_Event *event = &track->events[active[i].index];
        saved_margin_v[i] = event->MarginV;
        saved_read_order[i] = event->ReadOrder;
        saved_duration[i] = event->Duration;

        bool is_bottom = is_ass_bottom_dialogue(track, &active[i]);
        event_is_bottom[i] = is_bottom;
        if (num_runs == 0 || run_is_bottom[num_runs - 1] != is_bottom) {
            run_is_bottom[num_runs] = is_bottom;
            num_runs++;
        }
        event_run[i] = num_runs - 1;

        effective_margin_v[i] = saved_margin_v[i];
        effective_read_order[i] = saved_read_order[i];
        if (!is_bottom) {
            if (converted && ctx->converted_unscaled_margin_v > 0 &&
                saved_margin_v[i] == 0)
            {
                effective_margin_v[i] = ctx->converted_unscaled_margin_v;
            }
        } else if (ctx->ass_preserve_layout && !active[i].is_explicit &&
                   active[i].valign == VALIGN_SUB && active[i].orig_margin_v > 0)
        {
            effective_margin_v[i] = scale_ass_margin_v(
                active[i].orig_margin_v, track->PlayResY, ctx->ass_font_scale);
        }
    }

    // Stabilize collision stacking order across all active bottom events once
    // so split same-layer bottom runs agree on vertical stacking placement.
    if (ctx->ass_preserve_layout) {
        struct ass_event_layout *bottom_all =
            talloc_array(tmp, struct ass_event_layout, n_active);
        int *bottom_pos = talloc_array(tmp, int, n_active);
        int n_bottom = 0;
        for (int i = 0; i < n_active; i++) {
            if (event_is_bottom[i]) {
                bottom_pos[n_bottom] = i;
                bottom_all[n_bottom] = active[i];
                bottom_all[n_bottom].hidden = false;
                bottom_all[n_bottom].render_read_order = effective_read_order[i];
                n_bottom++;
            }
        }
        if (n_bottom >= 2 &&
            stabilize_layer_collision_order(tmp, bottom_all, n_bottom))
        {
            for (int k = 0; k < n_bottom; k++) {
                // Map stabilized ReadOrder back to active[idx] by event index.
                for (int m = 0; m < n_bottom; m++) {
                    if (active[bottom_pos[m]].index == bottom_all[k].index) {
                        effective_read_order[bottom_pos[m]] =
                            bottom_all[k].render_read_order;
                        break;
                    }
                }
            }
        }
    }

    int n_bottom_runs = 0, n_other_runs = 0;
    for (int r = 0; r < num_runs; r++) {
        if (run_is_bottom[r])
            n_bottom_runs++;
        else
            n_other_runs++;
    }
    bool multi_pass = (n_bottom_runs > 1 || n_other_runs > 1);

#if LIBASS_VERSION >= 0x01703010
    ass_configure_prune(track, -1);
#endif

    ASS_Image **lists = talloc_zero_array(tmp, ASS_Image *, num_runs);
    bool *no_pos = talloc_zero_array(tmp, bool, num_runs);
    bool any_changed = false;
    uint64_t run_sig = 0xcbf29ce484222325ULL;

    for (int r = 0; r < num_runs; r++) {
        bool is_bottom = run_is_bottom[r];
        no_pos[r] = !is_bottom;
        ASS_Renderer *r_ctx = is_bottom ? renderer : unscaled;
        if (!r_ctx) {
            run_sig = (run_sig ^ (uint64_t)(is_bottom ? 1 : 0)) * 0x100000001b3ULL;
            continue;
        }

        // Earlier same-layer same-kind colliding events remain active as
        // invisible ghost blockers so later split runs reserve their exact
        // libass collision boxes without double-drawing or reordering layers.
        for (int i = 0; i < n_active; i++) {
            ASS_Event *event = &track->events[active[i].index];
            if (event_run[i] == r) {
                event->Text = active[i].render_text;
                event->MarginV = effective_margin_v[i];
                event->ReadOrder = effective_read_order[i];
                event->Duration = saved_duration[i];
                continue;
            }

            bool is_ghost = false;
            if (event_run[i] < r && event_is_bottom[i] == is_bottom &&
                active[i].detect_collisions)
            {
                for (int j = 0; j < n_active; j++) {
                    if (event_run[j] == r && active[j].detect_collisions &&
                        active[j].layer == active[i].layer)
                    {
                        is_ghost = true;
                        break;
                    }
                }
            }

            if (is_ghost) {
                if (!ghost_texts[i])
                    ghost_texts[i] = make_ghost_event_text(tmp, active[i].render_text);
                event->Text = ghost_texts[i];
                event->MarginV = effective_margin_v[i];
                event->ReadOrder = effective_read_order[i];
                event->Duration = saved_duration[i];
            } else {
                event->Duration = 0;
            }
        }

        int run_changed = 0;
        ASS_Image *imgs = ass_render_frame(r_ctx, track, ts, &run_changed);
        if (run_changed)
            any_changed = true;

        bool reused_later = false;
        if (multi_pass && imgs) {
            for (int r2 = r + 1; r2 < num_runs; r2++) {
                if (run_is_bottom[r2] == is_bottom) {
                    reused_later = true;
                    break;
                }
            }
        }
        lists[r] = reused_later ? clone_ass_image_list(tmp, imgs) : imgs;

        uint64_t tag = (is_bottom ? 1ULL : 0ULL) | ((lists[r] != NULL) ? 2ULL : 0ULL);
        run_sig = (run_sig ^ (tag + 1)) * 0x100000001b3ULL;
    }

    for (int i = 0; i < n_active; i++) {
        ASS_Event *event = &track->events[active[i].index];
        event->Text = active[i].orig_text;
        event->MarginV = saved_margin_v[i];
        event->ReadOrder = saved_read_order[i];
        event->Duration = saved_duration[i];
    }

#if LIBASS_VERSION >= 0x01703010
    ass_configure_prune(track, prune_delay);
    if (prune_delay >= 0)
        ass_prune_events(track, ts - prune_delay);
#endif

    bool repack = any_changed || multi_pass || ctx->force_repack ||
                  !ctx->last_bottom_only || run_sig != ctx->last_bottom_run_sig;
    mp_sub_packer_pack_ass(ctx->packer, lists, no_pos, num_runs, repack,
                           !converted, format, res);
    ctx->force_repack = false;
    ctx->last_bottom_only = true;
    ctx->last_bottom_run_sig = run_sig;
    talloc_free(tmp);
}

static struct sub_bitmaps *get_bitmaps(struct sd *sd, struct mp_osd_res dim,
                                       int format, double pts)
{
    struct sd_ass_priv *ctx = sd->priv;
    struct mp_subtitle_opts *opts = sd->opts;
    struct mp_subtitle_shared_opts *shared_opts = sd->shared_opts;
    bool no_ass = !opts->ass_enabled ||
        shared_opts->ass_style_override[sd->order] == ASS_STYLE_OVERRIDE_STRIP;
    bool converted = (ctx->is_converted && !lavc_conv_is_styled(ctx->converter)) || no_ass;
    ASS_Track *track = no_ass ? ctx->shadow_track : ctx->ass_track;
    ASS_Renderer *renderer = ctx->ass_renderer;
    struct sub_bitmaps *res = &(struct sub_bitmaps){0};

    // Always update the osd_res
    struct mp_osd_res old_osd = ctx->osd;
    ctx->osd = dim;

    if (pts == MP_NOPTS_VALUE || !renderer)
        goto done;

    // Currently no supported text sub formats support a distinction between forced
    // and unforced lines, so we just assume everything's unforced and discard everything.
    // If we ever see a format that makes this distinction, we can add support here.
    if (opts->sub_forced_events_only)
        goto done;

    double scale = dim.display_par;
    if (!converted && (!shared_opts->ass_style_override[sd->order] ||
                       opts->ass_use_video_data >= 1))
    {
        // Let's factor in video PAR for vsfilter compatibility:
        double par = opts->ass_video_aspect > 0 ?
                opts->ass_video_aspect :
                ctx->video_params.p_w / (double)ctx->video_params.p_h;
        if (isnormal(par))
            scale *= par;
    }
    if (!ctx->ass_configured || !osd_res_equals(old_osd, ctx->osd)) {
        configure_ass(sd, &dim, converted, track);
        ctx->ass_configured = true;
    }
    bool use_storage_size = !converted &&
        (!shared_opts->ass_style_override[sd->order] ||
         opts->ass_use_video_data >= 2);
    ass_set_pixel_aspect(renderer, scale);
    if (use_storage_size) {
        ass_set_storage_size(renderer, ctx->video_params.w, ctx->video_params.h);
    } else {
        ass_set_storage_size(renderer, 0, 0);
    }
    long long ts = find_timestamp(sd, pts);

    if (no_ass)
        fill_plaintext(sd, pts);

    bool bottom_only = shared_opts->sub_adjust_bottom_only && sd->order == 0;
    if (!bottom_only) {
        int changed = 0;
        struct mp_ass_render_opts render_opts = {
            .replacements = ctx->replacements,
            .num_replacements = no_ass ? 0 : ctx->num_replacements,
            .prune_delay = opts->ass_prune_delay * 1000.0,
            .font_scale = ctx->ass_font_scale,
            .preserve_layout = ctx->ass_preserve_layout,
        };
        ASS_Image *imgs = mp_ass_render_frame(
            renderer, track, ts, &changed, &render_opts);
        bool repack = changed || ctx->force_repack || ctx->last_bottom_only;
        mp_sub_packer_pack_ass(ctx->packer, &imgs, NULL, 1, repack, !converted, format, res);
        ctx->force_repack = false;
        ctx->last_bottom_only = false;
        ctx->last_bottom_run_sig = 0;
    } else {
        if (!ctx->ass_renderer_unscaled) {
            ctx->ass_renderer_unscaled = ass_renderer_init(ctx->ass_library);
            if (ctx->ass_renderer_unscaled) {
                mp_ass_configure_fonts(ctx->ass_renderer_unscaled, opts->sub_style,
                                       sd->global, sd->log);
                ass_set_cache_limits(ctx->ass_renderer_unscaled,
                                     opts->sub_glyph_limit,
                                     opts->sub_bitmap_max_size);
                ctx->ass_unscaled_configured = false;
            }
        }
        ASS_Renderer *unscaled = ctx->ass_renderer_unscaled;
        if (unscaled) {
            if (!ctx->ass_unscaled_configured) {
                configure_ass_renderer(sd, unscaled, &dim, converted, false);
                ctx->ass_unscaled_configured = true;
            }
            ass_set_pixel_aspect(unscaled, scale);
            if (use_storage_size) {
                ass_set_storage_size(unscaled, ctx->video_params.w, ctx->video_params.h);
            } else {
                ass_set_storage_size(unscaled, 0, 0);
            }
        }

        render_ass_bottom_only(sd, renderer, unscaled, track, ts,
                               converted, no_ass, format, res);
    }

done:
    // mangle_colors() modifies the color field, so copy the thing _before_.
    res = sub_bitmaps_copy(&ctx->copy_cache, res);

    if (!converted && res)
        mangle_colors(sd, res);

    return res;
}

#define MAX_BUF_SIZE 1024 * 1024
#define MIN_EXPAND_SIZE 4096

static void append(bstr *b, char c)
{
    bstr_xappend(NULL, b, (bstr){&c, 1});
}

static void ass_to_plaintext(bstr *b, const char *in)
{
    const char *open_tag_pos = NULL;
    bool in_drawing = false;
    while (*in) {
        if (open_tag_pos) {
            if (in[0] == '}') {
                in += 1;
                open_tag_pos = NULL;
            } else if (in[0] == '\\' && in[1] == 'p' && in[2] != 'o') {
                in += 2;
                // Skip text between \pN and \p0 tags. A \p without a number
                // is the same as \p0, and leading 0s are also allowed.
                in_drawing = false;
                while (in[0] >= '0' && in[0] <= '9') {
                    if (in[0] != '0')
                        in_drawing = true;
                    in += 1;
                }
            } else {
                in += 1;
            }
        } else {
            if (in[0] == '\\' && (in[1] == 'N' || in[1] == 'n')) {
                in += 2;
                append(b, '\n');
            } else if (in[0] == '\\' && in[1] == 'h') {
                in += 2;
                append(b, ' ');
            } else if (in[0] == '{') {
                open_tag_pos = in;
                in += 1;
            } else {
                if (!in_drawing)
                    append(b, in[0]);
                in += 1;
            }
        }
    }
    // A '{' without a closing '}' is always visible.
    if (open_tag_pos) {
        bstr_xappend(NULL, b, bstr0(open_tag_pos));
    }
}

// Empty string counts as whitespace.
static bool is_whitespace_only(bstr b)
{
    for (int n = 0; n < b.len; n++) {
        if (b.start[n] != ' ' && b.start[n] != '\t')
            return false;
    }
    return true;
}

static bstr get_text_buf(struct sd *sd, double pts, enum sd_text_type type)
{
    struct sd_ass_priv *ctx = sd->priv;
    ASS_Track *track = ctx->ass_track;

    if (pts == MP_NOPTS_VALUE)
        return (bstr){0};
    long long ipts = find_timestamp(sd, pts);

    bstr *b = &ctx->last_text;

    if (!b->start)
        b->start = talloc_size(ctx, 4096);

    b->len = 0;

    for (int i = 0; i < track->n_events; ++i) {
        ASS_Event *event = track->events + i;
        if (ipts >= event->Start && ipts < event->Start + event->Duration) {
            const char *text = event_text(ctx, event);
            if (text) {
                int start = b->len;
                if (type == SD_TEXT_TYPE_PLAIN) {
                    ass_to_plaintext(b, text);
                } else if (type == SD_TEXT_TYPE_ASS_FULL) {
                    long long s = event->Start;
                    long long e = s + event->Duration;

                    ASS_Style *style = (event->Style < 0 || event->Style >= track->n_styles) ? NULL : &track->styles[event->Style];

                    int sh = (s / 60 / 60 / 1000);
                    int sm = (s / 60 / 1000) % 60;
                    int ss = (s / 1000) % 60;
                    int sc = (s / 10) % 100;
                    int eh = (e / 60 / 60 / 1000);
                    int em = (e / 60 / 1000) % 60;
                    int es = (e / 1000) % 60;
                    int ec = (e / 10) % 100;

                    bstr_xappend_asprintf(NULL, b, "Dialogue: %d,%d:%02d:%02d.%02d,%d:%02d:%02d.%02d,%s,%s,%04d,%04d,%04d,%s,%s",
                        event->Layer,
                        sh, sm, ss, sc,
                        eh, em, es, ec,
                        (style && style->Name) ? style->Name : "", event->Name,
                        event->MarginL, event->MarginR, event->MarginV,
                        event->Effect, text);
                } else {
                    bstr_xappend(NULL, b, bstr0(text));
                }
                if (is_whitespace_only(bstr_cut(*b, start))) {
                    b->len = start;
                } else {
                    append(b, '\n');
                }
            }
        }
    }

    bstr_eatend(b, (bstr)bstr0_lit("\n"));

    return *b;
}

static char *get_text(struct sd *sd, double pts, enum sd_text_type type)
{
    return bstrto0(NULL, get_text_buf(sd, pts, type));
}

static struct sd_times get_times(struct sd *sd, double pts)
{
    struct sd_ass_priv *ctx = sd->priv;
    ASS_Track *track = ctx->ass_track;
    struct sd_times res = { .start = MP_NOPTS_VALUE, .end = MP_NOPTS_VALUE };

    if (pts == MP_NOPTS_VALUE)
        return res;

    long long ipts = find_timestamp(sd, pts);

    for (int i = 0; i < track->n_events; ++i) {
        ASS_Event *event = track->events + i;
        if (ipts >= event->Start && ipts < event->Start + event->Duration) {
            double start = event->Start / 1000.0;
            double end = event->Duration == UNKNOWN_DURATION ?
                MP_NOPTS_VALUE : (event->Start + event->Duration) / 1000.0;

            if (res.start == MP_NOPTS_VALUE || res.start > start)
                res.start = start;

            if (res.end == MP_NOPTS_VALUE || res.end < end)
                res.end = end;
        }
    }

    return res;
}

static void fill_plaintext(struct sd *sd, double pts)
{
    struct sd_ass_priv *ctx = sd->priv;
    ASS_Track *track = ctx->shadow_track;

    ass_flush_events(track);

    bstr text = get_text_buf(sd, pts, SD_TEXT_TYPE_PLAIN);
    if (!text.len)
        return;

    bstr dst = {0};

    while (text.len) {
        if (*text.start == '{') {
            bstr_xappend(NULL, &dst, bstr0("\\{"));
            text = bstr_cut(text, 1);
        } else if (*text.start == '\\') {
            bstr_xappend(NULL, &dst, bstr0("\\"));
            // Break ASS escapes with U+2060 WORD JOINER
            mp_append_utf8_bstr(NULL, &dst, 0x2060);
            text = bstr_cut(text, 1);
        }

        int i = bstrcspn(text, "{\\");
        bstr_xappend(NULL, &dst, (bstr){text.start, i});
        text = bstr_cut(text, i);
    }

    if (!dst.start)
        return;

    int n = ass_alloc_event(track);
    ASS_Event *event = track->events + n;
    event->Start = 0;
    event->Duration = INT_MAX;
    event->Style = track->default_style;
    event->Text = strdup(dst.start);

    talloc_free(dst.start);
}

static void reset(struct sd *sd)
{
    struct sd_ass_priv *ctx = sd->priv;
    ctx->layout_sample_hash = 0;
    clear_replacements(ctx);
    if (sd->opts->sub_clear_on_seek || ctx->clear_once) {
        ass_flush_events(ctx->ass_track);
        ctx->num_seen_packets = 0;
        sd->preload_ok = false;
        ctx->clear_once = false;
    }
    if (ctx->converter)
        lavc_conv_reset(ctx->converter);
}

static void uninit(struct sd *sd)
{
    struct sd_ass_priv *ctx = sd->priv;

    filters_destroy(sd);
    if (ctx->converter)
        lavc_conv_uninit(ctx->converter);
    assobjects_destroy(sd);
    talloc_free(ctx->copy_cache);
}

static struct sub_lines *get_lines(struct sd *sd)
{
    struct sd_ass_priv *ctx = sd->priv;
    ASS_Track *track = ctx->ass_track;
    struct sub_lines *res = talloc_zero(NULL, struct sub_lines);

    for (int i = 0; i < track->n_events; i++) {
        ASS_Event *event = &track->events[i];
        if (!event->Text)
            continue;

        char *plain = NULL;
        bstr result = sd_ass_to_plaintext(&plain, event_text(ctx, event));

        // ASS subtitle lines can have many empty lines after stripping tags,
        // but empty lines are useful in LRC.
        if (is_whitespace_only(result)) {
            talloc_free(plain);
            if (!strcmp(sd->codec->codec, "ass"))
                continue;
            plain = talloc_strdup(res, "");
        } else {
            talloc_steal(res, plain);
        }

        struct sub_line line = {
            .text  = plain,
            .start = event->Start / 1000.0,
            .end   = event->Duration == UNKNOWN_DURATION * 1000
                         ? MP_NOPTS_VALUE
                         : (event->Start + event->Duration) / 1000.0,
        };
        MP_TARRAY_APPEND(res, res->entries, res->num_entries, line);
    }

    return res;
}

static void emit_text_cues(struct sd *sd, double start, double end)
{
    struct sd_ass_priv *ctx = sd->priv;
    ASS_Track *track = ctx->ass_track;
    struct sub_translate_ass_sample samples[SUB_TRANSLATE_ASS_LAYOUT_SAMPLES];
    bool changed;
    int num_samples = layout_samples(sd, samples, &changed);
    if (changed) {
        start = -INFINITY;
        end = INFINITY;
    }
    for (int n = 0; n < track->n_events; n++) {
        ASS_Event *event = &track->events[n];
        double cue_start = event->Start / 1000.0;
        double cue_end = (event->Start + event->Duration) / 1000.0;
        if (isfinite(start) && cue_end < start)
            continue;
        if (isfinite(end) && cue_start > end)
            continue;
        emit_text_event(sd, event, samples, num_samples);
    }
}

static int control(struct sd *sd, enum sd_ctrl cmd, void *arg)
{
    struct sd_ass_priv *ctx = sd->priv;
    switch (cmd) {
    case SD_CTRL_SET_TEXT_REPLACEMENT: {
        struct sub_text_replacement *replacement = arg;
        if (!replacement) {
            clear_replacements(ctx);
            return CONTROL_OK;
        }
        for (int n = 0; n < ctx->num_replacements; n++) {
            struct sub_text_replacement *r = &ctx->replacements[n];
            if (r->id != replacement->id)
                continue;
            talloc_free((char *)r->source);
            talloc_free((char *)r->text);
            MP_TARRAY_REMOVE_AT(ctx->replacements, ctx->num_replacements, n);
            break;
        }
        if (replacement->text) {
            struct sub_text_replacement r = *replacement;
            MP_TARRAY_APPEND(ctx, ctx->replacements, ctx->num_replacements, r);
            struct sub_text_replacement *stored =
                &ctx->replacements[ctx->num_replacements - 1];
            stored->source = talloc_strdup(ctx->replacements, r.source);
            stored->text = talloc_strdup(ctx->replacements, r.text);
        }
        return CONTROL_OK;
    }
    case SD_CTRL_SUB_STEP: {
        double *a = arg;
        long long ts = floor(a[0] * 1000.0 + 1e-6);
        long long res = ass_step_sub(ctx->ass_track, ts, a[1]);
        if (!res)
            return false;
        // Try to account for overlapping durations
        a[0] += res / 1000.0 + SUB_SEEK_OFFSET;
        return true;
    }
    case SD_CTRL_SET_ANIMATED_CHECK:
        ctx->check_animated = *(bool *)arg;
        return CONTROL_OK;
    case SD_CTRL_RESET_SOFT:
        ctx->clear_once = true;
        reset(sd);
        return CONTROL_OK;
    case SD_CTRL_SET_VIDEO_PARAMS:
        ctx->video_params = *(struct mp_image_params *)arg;
        return CONTROL_OK;
    case SD_CTRL_UPDATE_OPTS: {
        uint64_t flags = *(uint64_t *)arg;
        if (flags & UPDATE_SUB_FILT) {
            filters_destroy(sd);
            filters_init(sd);
            ctx->clear_once = true; // allow reloading on seeks
            reset(sd);
        }
        if (flags & UPDATE_SUB_HARD) {
            // ass_track will be recreated, so clear duplicate cache
            ctx->clear_once = true;
            reset(sd);
            assobjects_destroy(sd);
            assobjects_init(sd);
        }
        ctx->ass_configured = false; // ass always needs to be reconfigured
        ctx->ass_unscaled_configured = false;
        ctx->force_repack = true;
        return CONTROL_OK;
    }
    default:
        return CONTROL_UNKNOWN;
    }
}

const struct sd_functions sd_ass = {
    .name = "ass",
    .accept_packets_in_advance = true,
    .init = init,
    .decode = decode,
    .get_bitmaps = get_bitmaps,
    .get_text = get_text,
    .get_times = get_times,
    .get_lines = get_lines,
    .emit_text_cues = emit_text_cues,
    .control = control,
    .reset = reset,
    .select = enable_output,
    .uninit = uninit,
};

// Disgusting hack for (xy-)vsfilter color compatibility.
static void mangle_colors(struct sd *sd, struct sub_bitmaps *parts)
{
    struct mp_subtitle_opts *opts = sd->opts;
    struct sd_ass_priv *ctx = sd->priv;
    enum pl_color_system csp = 0;
    enum pl_color_levels levels = 0;
    if (opts->ass_vsfilter_color_compat == 0) // "no"
        return;
    bool force_601 = opts->ass_vsfilter_color_compat == 3;
    ASS_Track *track = ctx->ass_track;
    static const int ass_csp[] = {
        [YCBCR_BT601_TV]        = PL_COLOR_SYSTEM_BT_601,
        [YCBCR_BT601_PC]        = PL_COLOR_SYSTEM_BT_601,
        [YCBCR_BT709_TV]        = PL_COLOR_SYSTEM_BT_709,
        [YCBCR_BT709_PC]        = PL_COLOR_SYSTEM_BT_709,
        [YCBCR_SMPTE240M_TV]    = PL_COLOR_SYSTEM_SMPTE_240M,
        [YCBCR_SMPTE240M_PC]    = PL_COLOR_SYSTEM_SMPTE_240M,
    };
    static const int ass_levels[] = {
        [YCBCR_BT601_TV]        = PL_COLOR_LEVELS_LIMITED,
        [YCBCR_BT601_PC]        = PL_COLOR_LEVELS_FULL,
        [YCBCR_BT709_TV]        = PL_COLOR_LEVELS_LIMITED,
        [YCBCR_BT709_PC]        = PL_COLOR_LEVELS_FULL,
        [YCBCR_SMPTE240M_TV]    = PL_COLOR_LEVELS_LIMITED,
        [YCBCR_SMPTE240M_PC]    = PL_COLOR_LEVELS_FULL,
    };
    int trackcsp = track->YCbCrMatrix;
    if (force_601)
        trackcsp = YCBCR_BT601_TV;
    // NONE is a bit random, but the intention is: don't modify colors.
    if (trackcsp == YCBCR_NONE)
        return;
    if (trackcsp < MP_ARRAY_SIZE(ass_csp))
        csp = ass_csp[trackcsp];
    if (trackcsp <  MP_ARRAY_SIZE(ass_levels))
        levels = ass_levels[trackcsp];
    if (trackcsp == YCBCR_DEFAULT) {
        csp = PL_COLOR_SYSTEM_BT_601;
        levels = PL_COLOR_LEVELS_LIMITED;
    }
    // Unknown colorspace (either YCBCR_UNKNOWN, or a valid value unknown to us)
    if (!csp || !levels)
        return;

    struct mp_image_params params = ctx->video_params;

    if (force_601) {
        params.repr = (struct pl_color_repr){
            .sys = PL_COLOR_SYSTEM_BT_709,
            .levels = PL_COLOR_LEVELS_LIMITED,
        };
    }

    if ((csp == params.repr.sys && levels == params.repr.levels) ||
            params.repr.sys == PL_COLOR_SYSTEM_RGB) // Even VSFilter doesn't mangle on RGB video
        return;

    bool basic_conv = params.repr.sys == PL_COLOR_SYSTEM_BT_709 &&
                      params.repr.levels == PL_COLOR_LEVELS_LIMITED &&
                      csp == PL_COLOR_SYSTEM_BT_601 &&
                      levels == PL_COLOR_LEVELS_LIMITED;

    // With "basic", only do as much as needed for basic compatibility.
    if (opts->ass_vsfilter_color_compat == 1 && !basic_conv)
        return;

    if (params.repr.sys != ctx->last_params.repr.sys ||
        params.repr.levels != ctx->last_params.repr.levels)
    {
        int msgl = basic_conv ? MSGL_V : MSGL_WARN;
        ctx->last_params = params;
        MP_MSG(sd, msgl, "mangling colors like vsfilter: "
               "RGB -> %s %s -> %s %s -> RGB\n",
               m_opt_choice_str(pl_csp_names, csp),
               m_opt_choice_str(pl_csp_levels_names, levels),
               m_opt_choice_str(pl_csp_names, params.repr.sys),
               m_opt_choice_str(pl_csp_names, params.repr.levels));
    }

    // Conversion that VSFilter would use
    struct mp_csp_params vs_params = MP_CSP_PARAMS_DEFAULTS;
    vs_params.repr.sys = csp;
    vs_params.repr.levels = levels;
    struct pl_transform3x3 vs_yuv2rgb;
    mp_get_csp_matrix(&vs_params, &vs_yuv2rgb);
    pl_transform3x3_invert(&vs_yuv2rgb);

    // Proper conversion to RGB
    struct mp_csp_params rgb_params = MP_CSP_PARAMS_DEFAULTS;
    rgb_params.repr = params.repr;
    rgb_params.color = params.color;
    struct pl_transform3x3 vs2rgb;
    mp_get_csp_matrix(&rgb_params, &vs2rgb);

    for (int n = 0; n < parts->num_parts; n++) {
        struct sub_bitmap *sb = &parts->parts[n];
        uint32_t color = sb->libass.color;
        int r = (color >> 24u) & 0xff;
        int g = (color >> 16u) & 0xff;
        int b = (color >>  8u) & 0xff;
        int a = 0xff - (color & 0xff);
        int rgb[3] = {r, g, b}, yuv[3];
        mp_map_fixp_color(&vs_yuv2rgb, 8, rgb, 8, yuv);
        mp_map_fixp_color(&vs2rgb, 8, yuv, 8, rgb);
        sb->libass.color = MP_ASS_RGBA(rgb[0], rgb[1], rgb[2], a);
    }
}

int sd_ass_fmt_offset(const char *evt_fmt)
{
    // "Text" is always last (as it's arbitrary content in buf), e.g. format:
    // "Layer, Start, End, Style, Name, MarginL, MarginR, MarginV, Effect, Text"
    int n = 0;
    while (evt_fmt && (evt_fmt = strchr(evt_fmt, ',')))
         evt_fmt++, n++;
    return n-1;  // buffer is without the format's Start/End, with ReadOrder
}

bstr sd_ass_pkt_text(struct sd_filter *ft, struct demux_packet *pkt, int offset)
{
    // e.g. pkt->buffer ("4" is ReadOrder): "4,0,Default,,0,0,0,,fifth line"
    bstr txt = {(char *)pkt->buffer, pkt->len}, t0 = txt;
    while (offset-- > 0) {
        int n = bstrchr(txt, ',');
        if (n < 0) {  // shouldn't happen
            MP_WARN(ft, "Malformed event '%.*s'\n", BSTR_P(t0));
            return (bstr){NULL, 0};
        }
        txt = bstr_cut(txt, n+1);
    }
    return txt;
}

bstr sd_ass_to_plaintext(char **out, const char *in)
{
    bstr b = {*out};
    ass_to_plaintext(&b, in);
    *out = b.start;
    return b;
}
