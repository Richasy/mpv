// SPDX-License-Identifier: LGPL-2.1-or-later

#undef NDEBUG
#include <assert.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#include <libavutil/buffer.h>
#include <libplacebo/colorspace.h>

#include "common/av_common.h"
#include "common/common.h"
#include "common/global.h"
#include "common/msg.h"
#include "demux/stheader.h"
#include "filters/f_decoder_wrapper.h"
#include "filters/f_enhancement_pair.h"
#include "filters/filter.h"
#include "filters/filter_internal.h"
#include "filters/frame.h"
#include "mpv_talloc.h"
#include "video/hwdec.h"
#include "video/mp_image.h"

int64_t mp_pts_to_av(double mp_pts, AVRational *tb)
{
    (void)mp_pts;
    (void)tb;
    abort();
}

double mp_pts_from_av(int64_t av_pts, AVRational *tb)
{
    (void)av_pts;
    (void)tb;
    abort();
}

void hwdec_devices_request_for_img_fmt(struct mp_hwdec_devices *devs,
                                       struct hwdec_imgfmt_request *params)
{
    (void)devs;
    (void)params;
    abort();
}

struct mp_hwdec_ctx *hwdec_devices_get_by_imgfmt_and_type(
    struct mp_hwdec_devices *devs, int hw_imgfmt,
    enum AVHWDeviceType device_type)
{
    (void)devs;
    (void)hw_imgfmt;
    (void)device_type;
    abort();
}

struct stub_src_priv {
    struct mp_image *queued[16];
    size_t head;
    size_t tail;
    bool eof;
};

static struct stub_src_priv *g_el_src;

static void stub_src_process(struct mp_filter *f)
{
    struct stub_src_priv *p = f->priv;
    struct mp_pin *out = f->ppins[0];
    if (!mp_pin_in_needs_data(out))
        return;
    if (p->head < p->tail) {
        struct mp_image *img = p->queued[p->head++];
        assert(mp_pin_in_write(out, MAKE_FRAME(MP_FRAME_VIDEO, img)));
    } else if (p->eof) {
        assert(mp_pin_in_write(out, MP_EOF_FRAME));
    }
}

static void stub_src_reset(struct mp_filter *f)
{
    struct stub_src_priv *p = f->priv;
    while (p->head < p->tail)
        talloc_free(p->queued[p->head++]);
    p->head = p->tail = 0;
    p->eof = false;
}

static void stub_src_destroy(struct mp_filter *f)
{
    stub_src_reset(f);
    if (g_el_src == f->priv)
        g_el_src = NULL;
}

static const struct mp_filter_info stub_src_info = {
    .name = "stub_el_src",
    .priv_size = sizeof(struct stub_src_priv),
    .process = stub_src_process,
    .reset = stub_src_reset,
    .destroy = stub_src_destroy,
};

struct mp_decoder_wrapper *mp_decoder_wrapper_create(struct mp_filter *parent,
                                                     struct sh_stream *src)
{
    (void)src;
    struct mp_filter *f = mp_filter_create(parent, &stub_src_info);
    assert(f);
    mp_filter_add_pin(f, MP_PIN_OUT, "out");
    g_el_src = f->priv;
    struct mp_decoder_wrapper *d = talloc_zero(f, struct mp_decoder_wrapper);
    d->f = f;
    return d;
}

void mp_decoder_wrapper_set_extra_hw_frames(struct mp_decoder_wrapper *d, int n)
{
    assert(d && n > 0);
}

bool mp_decoder_wrapper_reinit(struct mp_decoder_wrapper *d)
{
    return d != NULL;
}

static struct mp_image *make_image(int w, int h, double pts, bool with_dovi,
                                   float nlq_offset)
{
    struct mp_image *img = mp_image_new_dummy_ref(NULL);
    assert(img);
    mp_image_setfmt(img, IMGFMT_420P);
    mp_image_set_size(img, w, h);
    img->pts = pts;
    if (with_dovi) {
        img->dovi = av_buffer_allocz(sizeof(struct pl_dovi_metadata));
        assert(img->dovi);
        struct pl_dovi_metadata *meta = (void *)img->dovi->data;
        meta->nlq_active = true;
        meta->nlq[0].offset = nlq_offset;
        img->params.repr.dovi = meta;
        img->params.repr.sys = PL_COLOR_SYSTEM_DOLBYVISION;
        img->params.color.primaries = PL_COLOR_PRIM_BT_2020;
        img->params.color.transfer = PL_COLOR_TRC_PQ;
    }
    return img;
}

static void push_el(struct mp_image *el)
{
    assert(g_el_src && g_el_src->tail < MP_ARRAY_SIZE(g_el_src->queued));
    g_el_src->queued[g_el_src->tail++] = el;
}

static void test_compatibility_matrix(void)
{
    struct mp_image bl = {0}, el = {0};

    // Valid isotropic 1:2 and 1:1 FEL geometries
    const int valid[][4] = {
        { 3840, 2160, 1920, 1080 }, // standard UHD BD FEL
        { 3840, 2160, 3840, 2160 }, // full-res 1:1 FEL
        { 4096, 2160, 2048, 1080 }, // DCI 4K FEL
        { 3840, 1506, 1920,  754 }, // proportionally cropped BL+EL (odd-half +1)
        { 3840, 1506, 1920,  752 }, // proportionally cropped BL+EL (odd-half -1)
        { 3840, 1600, 1920,  800 }, // proportionally cropped 2.39:1
    };
    for (size_t i = 0; i < MP_ARRAY_SIZE(valid); i++) {
        bl.w = valid[i][0]; bl.h = valid[i][1];
        el.w = valid[i][2]; el.h = valid[i][3];
        assert(mp_enhancement_layer_compatible(&bl, &el));
    }

    // Container/user PixelCrop on an uncropped 4K+1080p stream must stay valid
    bl.w = 3840; bl.h = 2160;
    bl.params.crop = (struct mp_rect){ 0, 327, 3840, 1833 };
    el.w = 1920; el.h = 1080;
    el.params.crop = (struct mp_rect){ 0, 0, 1920, 1080 };
    assert(mp_enhancement_layer_compatible(&bl, &el));

    // Invalid cropped-BL + uncropped-EL and anisotropic ratios
    const int invalid[][4] = {
        { 3840, 1506, 1920, 1080 }, // La La Land 2.55:1 cropped BL + uncropped EL
        { 3840, 1600, 1920, 1080 }, // 2.39:1 cropped BL + uncropped EL
        { 3840, 1632, 1920, 1080 }, // 2.35:1 cropped BL + uncropped EL
        { 3840, 1920, 1920, 1080 }, // 2.00:1 cropped BL + uncropped EL
        { 3840, 2076, 1920, 1080 }, // 1.85:1 cropped BL + uncropped EL
        { 1920, 1080, 1920,  540 }, // anisotropic 1:1 x 1:2
        { 3840, 2160, 1280,  720 }, // 1:3 unsupported scale
        {    0, 2160, 1920, 1080 }, // zero dimension
        { 3840, 2160, 1920,    0 }, // zero dimension
    };
    for (size_t i = 0; i < MP_ARRAY_SIZE(invalid); i++) {
        bl.w = invalid[i][0]; bl.h = invalid[i][1];
        el.w = invalid[i][2]; el.h = invalid[i][3];
        assert(!mp_enhancement_layer_compatible(&bl, &el));
    }
    assert(!mp_enhancement_layer_compatible(NULL, &el));
    assert(!mp_enhancement_layer_compatible(&bl, NULL));
}

static struct mp_frame pump_pair(struct mp_filter *pair,
                                 struct mp_image *bl, struct mp_image *el)
{
    push_el(el);
    for (int iter = 0; iter < 64; iter++) {
        if (mp_pin_out_request_data(pair->pins[1]))
            return mp_pin_out_read(pair->pins[1]);
        if (bl && mp_pin_in_needs_data(pair->pins[0])) {
            assert(mp_pin_in_write(pair->pins[0],
                                   MAKE_FRAME(MP_FRAME_VIDEO, bl)));
            bl = NULL;
        }
    }
    assert(!"enhancement_pair did not emit paired frame");
    return MP_NO_FRAME;
}

static void test_filter_pairing_fallback(void)
{
    struct mpv_global *global = talloc_zero(NULL, struct mpv_global);
    struct mp_filter *root = mp_filter_create_root(global);
    assert(root);
    root->log = mp_null_log;

    struct sh_stream el_sh = { .type = STREAM_VIDEO };
    struct mp_filter *pair = mp_enhancement_pair_create(root, &el_sh);
    assert(pair);

    // 1. Mismatched dual-track cropped-BL (3840x1506) + uncropped-EL (1920x1080)
    //    with RPU on EL must drop EL pixels while retaining a valid ref to the
    //    inherited RPU metadata after EL disposal.
    struct mp_frame fr1 = pump_pair(
        pair,
        make_image(3840, 1506, 1.0, false, 0.0f),
        make_image(1920, 1080, 1.0, true, 512.0f));
    assert(fr1.type == MP_FRAME_VIDEO);
    struct mp_image *out1 = fr1.data;
    assert(out1->enhancement_layer == NULL);
    assert(out1->dovi != NULL);
    assert(out1->params.repr.dovi == (const void *)out1->dovi->data);
    assert(out1->params.repr.dovi->nlq[0].offset == 512.0f);
    assert(out1->params.repr.sys == PL_COLOR_SYSTEM_DOLBYVISION);
    mp_frame_unref(&fr1);

    // 2. Mismatched single-track stream where BL already carries its own RPU
    //    must keep BL's RPU intact and drop EL pixels.
    mp_filter_reset(root);
    struct mp_frame fr2 = pump_pair(
        pair,
        make_image(3840, 1506, 2.0, true, 256.0f),
        make_image(1920, 1080, 2.0, true, 512.0f));
    assert(fr2.type == MP_FRAME_VIDEO);
    struct mp_image *out2 = fr2.data;
    assert(out2->enhancement_layer == NULL);
    assert(out2->dovi != NULL);
    assert(out2->params.repr.dovi == (const void *)out2->dovi->data);
    assert(out2->params.repr.dovi->nlq[0].offset == 256.0f);
    mp_frame_unref(&fr2);

    // 3. Compatible UHD BL (3840x2160) + FHD EL (1920x1080) attaches EL.
    mp_filter_reset(root);
    struct mp_frame fr3 = pump_pair(
        pair,
        make_image(3840, 2160, 3.0, false, 0.0f),
        make_image(1920, 1080, 3.0, true, 512.0f));
    assert(fr3.type == MP_FRAME_VIDEO);
    struct mp_image *out3 = fr3.data;
    assert(out3->enhancement_layer != NULL);
    assert(out3->enhancement_layer->w == 1920 && out3->enhancement_layer->h == 1080);
    assert(out3->dovi != NULL);
    assert(out3->params.repr.dovi->nlq[0].offset == 512.0f);
    mp_frame_unref(&fr3);

    talloc_free(root);
    talloc_free(global);
}

int main(void)
{
    test_compatibility_matrix();
    test_filter_pairing_fallback();
    return 0;
}
