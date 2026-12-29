// SPDX-License-Identifier: LGPL-2.1-or-later

#undef NDEBUG
#include <assert.h>
#include <math.h>
#include <stdint.h>
#include <string.h>

#include <libavcodec/avcodec.h>
#include <libavcodec/bsf.h>

#include "common/av_common.h"
#include "common/common.h"
#include "common/global.h"
#include "common/msg.h"
#include "demux/demux.h"
#include "demux/dovi_split.h"
#include "demux/packet.h"
#include "demux/packet_pool.h"
#include "demux/stheader.h"
#include "mpv_talloc.h"

static int added_stream_count;
static struct sh_stream *added_stream;
static int absent_transitions;
static bool last_absent_value;

AVCodecParameters *mp_codec_params_to_av(const struct mp_codec_params *c)
{
    AVCodecParameters *par = avcodec_parameters_alloc();
    assert(par);
    par->codec_type = AVMEDIA_TYPE_VIDEO;
    par->codec_id = AV_CODEC_ID_HEVC;
    par->width = 96;
    par->height = 64;
    return par;
}

AVRational mp_get_codec_timebase(const struct mp_codec_params *c)
{
    return (AVRational){ c->native_tb_num, c->native_tb_den };
}

struct sh_stream *demux_alloc_sh_stream(enum stream_type type)
{
    struct sh_stream *sh = talloc_zero(NULL, struct sh_stream);
    sh->type = type;
    sh->codec = talloc_zero(sh, struct mp_codec_params);
    sh->codec->type = type;
    sh->codec->native_tb_num = 1;
    sh->codec->native_tb_den = 1000;
    return sh;
}

void demux_add_sh_stream(struct demuxer *demuxer, struct sh_stream *sh)
{
    sh->index = ++added_stream_count;
    added_stream = sh;
    talloc_steal(demuxer, sh);
}

void demux_set_stream_absent(struct demuxer *demuxer, struct sh_stream *sh,
                             bool absent)
{
    sh->absent = absent;
    absent_transitions++;
    last_absent_value = absent;
}

int main(void)
{
    if (!av_bsf_get_by_name("dovi_split"))
        return 77;

    struct mpv_global *global = talloc_zero(NULL, struct mpv_global);
    demux_packet_pool_init(global);

    struct demuxer *demuxer = talloc_zero(global, struct demuxer);
    demuxer->log = mp_null_log;
    demuxer->packet_pool = demux_packet_pool_get(global);

    struct sh_stream *bl = demux_alloc_sh_stream(STREAM_VIDEO);
    talloc_steal(demuxer, bl);
    bl->index = 0;
    bl->codec->codec = "hevc";
    bl->codec->dovi = true;
    bl->codec->dv_profile = 7;
    bl->codec->dv_el_present = true;

    struct mp_dovi_split *splitter = mp_dovi_split_create(demuxer, bl);
    assert(splitter);
    struct sh_stream *el = mp_dovi_split_el_stream(splitter);
    assert(el && el == added_stream && el->dependent_track);

    // 1. BL-only AU (HEVC AUD NAL type 35, Annex-B) marks virtual EL absent.
    static const uint8_t bl_only_au[] = { 0x00, 0x00, 0x00, 0x01, 0x46, 0x01, 0x50 };
    struct demux_packet *p0 = new_demux_packet_from(
        demuxer->packet_pool, (void *)bl_only_au, sizeof(bl_only_au));
    assert(p0);
    p0->pts = 1.0;
    p0->dts = MP_NOPTS_VALUE;
    p0->pos = 1024;
    p0->duration = 0.0417;
    p0->keyframe = true;

    assert(mp_dovi_split_dispatch(splitter, p0) == NULL);
    assert(absent_transitions == 1 && last_absent_value == true);
    demux_packet_pool_push(demuxer->packet_pool, p0);

    // 2. BL + EL AU (HEVC AUD + UNSPEC63 EL NAL wrapping a slice) must mirror
    //    bl_dp->pos alongside timing so demuxer cache seek/refresh invariants hold.
    static const uint8_t bl_el_au[] = {
        0x00, 0x00, 0x00, 0x01, 0x46, 0x01, 0x50,
        0x00, 0x00, 0x00, 0x01, 0x7e, 0x01, 0x46, 0x01, 0x50,
    };
    struct demux_packet *p1 = new_demux_packet_from(
        demuxer->packet_pool, (void *)bl_el_au, sizeof(bl_el_au));
    assert(p1);
    p1->pts = 12.5;
    p1->dts = MP_NOPTS_VALUE;
    p1->pos = 4096;
    p1->duration = 0.0417;
    p1->keyframe = true;

    struct demux_packet *el1 = mp_dovi_split_dispatch(splitter, p1);
    assert(el1);
    assert(absent_transitions == 2 && last_absent_value == false);
    assert(el1->pts == 12.5);
    assert(el1->dts == MP_NOPTS_VALUE);
    assert(el1->pos == 4096);
    assert(fabs(el1->duration - 0.0417) < 1e-9);
    assert(el1->keyframe == true);
    assert(el1->stream == el->index);
    demux_packet_pool_push(demuxer->packet_pool, el1);
    demux_packet_pool_push(demuxer->packet_pool, p1);

    // 3. Subsequent packet preserves strictly increasing byte offset.
    struct demux_packet *p2 = new_demux_packet_from(
        demuxer->packet_pool, (void *)bl_el_au, sizeof(bl_el_au));
    assert(p2);
    p2->pts = 12.5417;
    p2->dts = MP_NOPTS_VALUE;
    p2->pos = 8192;
    p2->duration = 0.0417;
    p2->keyframe = false;

    struct demux_packet *el2 = mp_dovi_split_dispatch(splitter, p2);
    assert(el2);
    assert(el2->pos == 8192);
    assert(el2->keyframe == false);
    demux_packet_pool_push(demuxer->packet_pool, el2);
    demux_packet_pool_push(demuxer->packet_pool, p2);

    talloc_free(global);
    return 0;
}
