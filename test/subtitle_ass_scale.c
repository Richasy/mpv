/*
 * This file is part of mpv.
 * SPDX-License-Identifier: LGPL-2.1-or-later
 */

#include <assert.h>
#include <limits.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "mpv_talloc.h"
#include "sub/ass_mp.h"

struct color_y_bounds {
    int y_min;
    int y_max;
    bool found;
};

static struct color_y_bounds find_color_y(ASS_Image *img, uint32_t rgb_mask)
{
    struct color_y_bounds b = { .y_min = INT_MAX, .y_max = INT_MIN, .found = false };
    for (; img; img = img->next) {
        if (img->w <= 0 || img->h <= 0 || img->type != IMAGE_TYPE_CHARACTER)
            continue;
        if ((img->color & 0xFFFFFF00u) != rgb_mask)
            continue;
        for (int y = 0; y < img->h; y++) {
            const unsigned char *row = img->bitmap + y * img->stride;
            for (int x = 0; x < img->w; x++) {
                if (row[x] > 16) {
                    int py = img->dst_y + y;
                    if (py < b.y_min)
                        b.y_min = py;
                    if (py > b.y_max)
                        b.y_max = py;
                    b.found = true;
                    break;
                }
            }
        }
    }
    return b;
}

static ASS_Track *load_script(ASS_Library *lib, const char *script)
{
    ASS_Track *track = ass_read_memory(lib, (char *)script, strlen(script), NULL);
    assert(track);
    return track;
}

static void assert_track_intact(const ASS_Track *track,
                                const ASS_Event *orig_events, int n_events,
                                const ASS_Style *orig_styles, int n_styles)
{
    assert(track->n_events == n_events);
    assert(track->n_styles == n_styles);
    for (int i = 0; i < n_events; i++) {
        assert(track->events[i].Text == orig_events[i].Text);
        assert(track->events[i].MarginV == orig_events[i].MarginV);
        assert(track->events[i].ReadOrder == orig_events[i].ReadOrder);
        assert(track->events[i].Layer == orig_events[i].Layer);
    }
    assert(!memcmp(track->styles, orig_styles, n_styles * sizeof(*orig_styles)));
}

static ASS_Image *render_scaled(ASS_Renderer *renderer, ASS_Track *track,
                                long long ts, double scale, bool preserve_layout,
                                long long prune_delay)
{
    ass_set_selective_style_override_enabled(
        renderer, ASS_OVERRIDE_BIT_SELECTIVE_FONT_SCALE);
    ass_set_font_scale(renderer, scale);
    int changed = 0;
    struct mp_ass_render_opts opts = {
        .prune_delay = prune_delay,
        .font_scale = scale,
        .preserve_layout = preserve_layout,
    };
    return mp_ass_render_frame(renderer, track, ts, &changed, &opts);
}

static void test_bilingual_bottom_scaling(ASS_Library *lib, ASS_Renderer *renderer)
{
    static const char script[] =
        "[Script Info]\n"
        "ScriptType: v4.00+\n"
        "PlayResX: 1920\n"
        "PlayResY: 1080\n"
        "ScaledBorderAndShadow: yes\n"
        "\n"
        "[V4+ Styles]\n"
        "Format: Name,Fontname,Fontsize,PrimaryColour,SecondaryColour,"
        "OutlineColour,BackColour,Bold,Italic,Underline,StrikeOut,"
        "ScaleX,ScaleY,Spacing,Angle,BorderStyle,Outline,Shadow,"
        "Alignment,MarginL,MarginR,MarginV,Encoding\n"
        "Style: CHS,Arial,62,&H00FFFFFF,&H00FFFFFF,&H00000000,&H80000000,"
        "0,0,0,0,100,100,0,0,1,2,0,2,20,20,82,1\n"
        "Style: ENG,Arial,44,&H0000A0FF,&H0000A0FF,&H00000000,&H80000000,"
        "0,0,0,0,100,100,0,0,1,2,0,2,20,20,30,1\n"
        "\n"
        "[Events]\n"
        "Format: Layer,Start,End,Style,Name,MarginL,MarginR,MarginV,Effect,Text\n"
        "Dialogue: 0,0:00:00.00,0:00:08.00,CHS,,0,0,0,,TOP_WHITE_LINE\n"
        "Dialogue: 0,0:00:00.00,0:00:08.00,ENG,,0,0,0,,BOTTOM_ORANGE_LINE\n";

    ASS_Track *track = load_script(lib, script);
    int n_events = track->n_events;
    int n_styles = track->n_styles;
    ASS_Event *orig_events = talloc_memdup(NULL, track->events,
                                           n_events * sizeof(*orig_events));
    ASS_Style *orig_styles = talloc_memdup(NULL, track->styles,
                                           n_styles * sizeof(*orig_styles));

    // Control: without layout preservation, scale=1.2 triggers the inversion.
    ASS_Image *raw_12 = render_scaled(renderer, track, 1000, 1.2, false, -1);
    struct color_y_bounds raw_white = find_color_y(raw_12, 0xFFFFFF00u);
    struct color_y_bounds raw_orange = find_color_y(raw_12, 0xFFA00000u);
    assert(raw_white.found && raw_orange.found);
    assert(raw_orange.y_min < raw_white.y_min && raw_orange.y_max < raw_white.y_max);

    // With layout preservation, white (larger MarginV) stays strictly above
    // orange (smaller MarginV) across shrink and enlarge scales.
    const double scales[] = { 0.7, 1.0, 1.1, 1.2, 1.5, 2.0, 2.5 };
    for (size_t i = 0; i < sizeof(scales) / sizeof(scales[0]); i++) {
        ASS_Image *imgs = render_scaled(renderer, track, 1000, scales[i], true, -1);
        struct color_y_bounds white = find_color_y(imgs, 0xFFFFFF00u);
        struct color_y_bounds orange = find_color_y(imgs, 0xFFA00000u);
        assert(white.found && orange.found);
        assert(white.y_max < orange.y_min);
        assert_track_intact(track, orig_events, n_events, orig_styles, n_styles);
    }

    talloc_free(orig_events);
    talloc_free(orig_styles);
    ass_free_track(track);
}

static void test_wrapped_lower_line_and_event_margin(ASS_Library *lib,
                                                     ASS_Renderer *renderer)
{
    static const char script[] =
        "[Script Info]\n"
        "ScriptType: v4.00+\n"
        "PlayResX: 1920\n"
        "PlayResY: 1080\n"
        "ScaledBorderAndShadow: yes\n"
        "\n"
        "[V4+ Styles]\n"
        "Format: Name,Fontname,Fontsize,PrimaryColour,SecondaryColour,"
        "OutlineColour,BackColour,Bold,Italic,Underline,StrikeOut,"
        "ScaleX,ScaleY,Spacing,Angle,BorderStyle,Outline,Shadow,"
        "Alignment,MarginL,MarginR,MarginV,Encoding\n"
        "Style: Base,Arial,52,&H00FFFFFF,&H00FFFFFF,&H00000000,&H80000000,"
        "0,0,0,0,100,100,0,0,1,2,0,2,120,120,24,1\n"
        "\n"
        "[Events]\n"
        "Format: Layer,Start,End,Style,Name,MarginL,MarginR,MarginV,Effect,Text\n"
        "Dialogue: 0,0:00:00.00,0:00:08.00,Base,,0,0,84,,{\\alpha&H00&}UPPER_DIALOGUE_LINE\n"
        "Dialogue: 0,0:00:00.00,0:00:08.00,Base,,0,0,0,,{\\c&H00A0FF&}"
        "We have shown the council historical proof that our missions are peaceful and long enough to wrap across multiple lines\n";

    ASS_Track *track = load_script(lib, script);
    // Also exercise duplicate ReadOrder values.
    track->events[0].ReadOrder = 0;
    track->events[1].ReadOrder = 0;

    const double scales[] = { 1.0, 1.2, 1.5, 2.0 };
    for (size_t i = 0; i < sizeof(scales) / sizeof(scales[0]); i++) {
        ASS_Image *imgs = render_scaled(renderer, track, 1000, scales[i], true, -1);
        struct color_y_bounds white = find_color_y(imgs, 0xFFFFFF00u);
        struct color_y_bounds orange = find_color_y(imgs, 0xFFA00000u);
        assert(white.found && orange.found);
        assert(white.y_max < orange.y_min);
        assert(track->events[0].ReadOrder == 0 && track->events[1].ReadOrder == 0);
        assert(track->events[0].MarginV == 84 && track->events[1].MarginV == 0);
    }

    ass_free_track(track);
}

static void test_top_aligned_bilingual(ASS_Library *lib, ASS_Renderer *renderer)
{
    static const char script[] =
        "[Script Info]\n"
        "ScriptType: v4.00+\n"
        "PlayResX: 1920\n"
        "PlayResY: 1080\n"
        "ScaledBorderAndShadow: yes\n"
        "\n"
        "[V4+ Styles]\n"
        "Format: Name,Fontname,Fontsize,PrimaryColour,SecondaryColour,"
        "OutlineColour,BackColour,Bold,Italic,Underline,StrikeOut,"
        "ScaleX,ScaleY,Spacing,Angle,BorderStyle,Outline,Shadow,"
        "Alignment,MarginL,MarginR,MarginV,Encoding\n"
        "Style: Default,Arial,50,&H00FFFFFF,&H00FFFFFF,&H00000000,&H80000000,"
        "0,0,0,0,100,100,0,0,1,2,0,2,20,20,30,1\n"
        "\n"
        "[Events]\n"
        "Format: Layer,Start,End,Style,Name,MarginL,MarginR,MarginV,Effect,Text\n"
        "Dialogue: 0,0:00:00.00,0:00:08.00,Default,,0,0,82,,{\\an8}LOWER_TOP_WHITE\n"
        "Dialogue: 0,0:00:00.00,0:00:08.00,Default,,0,0,30,,{\\alpha&H00&\\a6\\c&H00A0FF&}UPPER_TOP_ORANGE\n";

    ASS_Track *track = load_script(lib, script);
    const double scales[] = { 1.0, 1.2, 1.5, 2.0 };
    for (size_t i = 0; i < sizeof(scales) / sizeof(scales[0]); i++) {
        ASS_Image *imgs = render_scaled(renderer, track, 1000, scales[i], true, -1);
        struct color_y_bounds white = find_color_y(imgs, 0xFFFFFF00u);
        struct color_y_bounds orange = find_color_y(imgs, 0xFFA00000u);
        assert(white.found && orange.found);
        assert(orange.y_max < white.y_min);
    }

    ass_free_track(track);
}

static void test_staggered_start_and_positioned_sign(ASS_Library *lib,
                                                     ASS_Renderer *renderer)
{
    static const char script[] =
        "[Script Info]\n"
        "ScriptType: v4.00+\n"
        "PlayResX: 1920\n"
        "PlayResY: 1080\n"
        "ScaledBorderAndShadow: yes\n"
        "\n"
        "[V4+ Styles]\n"
        "Format: Name,Fontname,Fontsize,PrimaryColour,SecondaryColour,"
        "OutlineColour,BackColour,Bold,Italic,Underline,StrikeOut,"
        "ScaleX,ScaleY,Spacing,Angle,BorderStyle,Outline,Shadow,"
        "Alignment,MarginL,MarginR,MarginV,Encoding\n"
        "Style: CHS,Arial,62,&H00FFFFFF,&H00FFFFFF,&H00000000,&H80000000,"
        "0,0,0,0,100,100,0,0,1,2,0,2,20,20,82,1\n"
        "Style: ENG,Arial,44,&H0000A0FF,&H0000A0FF,&H00000000,&H80000000,"
        "0,0,0,0,100,100,0,0,1,2,0,2,20,20,30,1\n"
        "Style: SIGN,Arial,44,&H0000FF00,&H0000FF00,&H00000000,&H80000000,"
        "0,0,0,0,100,100,0,0,1,2,0,7,20,20,40,1\n"
        "\n"
        "[Events]\n"
        "Format: Layer,Start,End,Style,Name,MarginL,MarginR,MarginV,Effect,Text\n"
        "Dialogue: 0,0:00:00.00,0:00:08.00,SIGN,,0,0,0,,{\\pos(100,100)}FIXED_SIGN\n"
        "Dialogue: 0,0:00:00.00,0:00:08.00,CHS,,0,0,0,,STAGGERED_WHITE\n"
        "Dialogue: 0,0:00:00.50,0:00:08.00,ENG,,0,0,0,,STAGGERED_ORANGE\n";

    ASS_Track *track = load_script(lib, script);
    ASS_Image *ref_sign_imgs = render_scaled(renderer, track, 200, 1.0, false, -1);
    struct color_y_bounds ref_sign = find_color_y(ref_sign_imgs, 0x00FF0000u);
    assert(ref_sign.found);

    // Render CHS alone at 200ms with scale=1.5, then render both at 1000ms.
    ASS_Image *first = render_scaled(renderer, track, 200, 1.5, true, -1);
    struct color_y_bounds sign_15 = find_color_y(first, 0x00FF0000u);
    assert(sign_15.found);
    assert(sign_15.y_min == ref_sign.y_min && sign_15.y_max == ref_sign.y_max);

    ASS_Image *both = render_scaled(renderer, track, 1000, 1.5, true, -1);
    struct color_y_bounds white = find_color_y(both, 0xFFFFFF00u);
    struct color_y_bounds orange = find_color_y(both, 0xFFA00000u);
    assert(white.found && orange.found);
    assert(white.y_max < orange.y_min);

    ass_free_track(track);
}

static void test_large_margin_clamp_and_pruning(ASS_Library *lib,
                                                ASS_Renderer *renderer)
{
    static const char script[] =
        "[Script Info]\n"
        "ScriptType: v4.00+\n"
        "PlayResX: 1920\n"
        "PlayResY: 1080\n"
        "ScaledBorderAndShadow: yes\n"
        "\n"
        "[V4+ Styles]\n"
        "Format: Name,Fontname,Fontsize,PrimaryColour,SecondaryColour,"
        "OutlineColour,BackColour,Bold,Italic,Underline,StrikeOut,"
        "ScaleX,ScaleY,Spacing,Angle,BorderStyle,Outline,Shadow,"
        "Alignment,MarginL,MarginR,MarginV,Encoding\n"
        "Style: Mid,Arial,50,&H00FFFFFF,&H00FFFFFF,&H00000000,&H80000000,"
        "0,0,0,0,100,100,0,0,1,2,0,2,20,20,450,1\n"
        "\n"
        "[Events]\n"
        "Format: Layer,Start,End,Style,Name,MarginL,MarginR,MarginV,Effect,Text\n"
        "Dialogue: 0,0:00:00.00,0:00:01.00,Mid,,0,0,0,,EARLY_LINE\n"
        "Dialogue: 0,0:00:02.00,0:00:05.00,Mid,,0,0,0,,ACTIVE_MID_LINE\n"
        "Dialogue: 0,0:00:10.00,0:00:12.00,Mid,,0,0,0,,FUTURE_LINE\n";

    ASS_Track *track = load_script(lib, script);
    ASS_Image *imgs = render_scaled(renderer, track, 2500, 2.5, true, -1);
    struct color_y_bounds white = find_color_y(imgs, 0xFFFFFF00u);
    assert(white.found);
    assert(white.y_min >= 0 && white.y_max <= 720);

#if LIBASS_VERSION >= 0x01703010
    ass_configure_prune(track, 0);
    imgs = render_scaled(renderer, track, 2500, 2.5, true, 0);
    assert(imgs);
    assert(track->n_events == 2);
    assert(!strcmp(track->events[0].Text, "ACTIVE_MID_LINE"));
    assert(track->events[0].MarginV == 0);
    assert(!strcmp(track->events[1].Text, "FUTURE_LINE"));
#endif

    ass_free_track(track);
}

static void test_bottom_only_event_filtering(ASS_Library *lib,
                                             ASS_Renderer *scaled_renderer)
{
    static const char script[] =
        "[Script Info]\n"
        "ScriptType: v4.00+\n"
        "PlayResX: 1920\n"
        "PlayResY: 1080\n"
        "ScaledBorderAndShadow: yes\n"
        "\n"
        "[V4+ Styles]\n"
        "Format: Name,Fontname,Fontsize,PrimaryColour,SecondaryColour,"
        "OutlineColour,BackColour,Bold,Italic,Underline,StrikeOut,"
        "ScaleX,ScaleY,Spacing,Angle,BorderStyle,Outline,Shadow,"
        "Alignment,MarginL,MarginR,MarginV,Encoding\n"
        "Style: Default,Arial,54,&H00FFFFFF,&H00FFFFFF,&H00000000,&H80000000,"
        "0,0,0,0,100,100,0,0,1,2,0,2,20,20,30,1\n"
        "Style: TopNote,Arial,40,&H0000A0FF,&H0000A0FF,&H00000000,&H80000000,"
        "0,0,0,0,100,100,0,0,1,2,0,8,20,20,24,1\n"
        "Style: Sign,Arial,40,&H0000FF00,&H0000FF00,&H00000000,&H80000000,"
        "0,0,0,0,100,100,0,0,1,2,0,4,20,20,20,1\n"
        "\n"
        "[Events]\n"
        "Format: Layer,Start,End,Style,Name,MarginL,MarginR,MarginV,Effect,Text\n"
        "Dialogue: 0,0:00:00.00,0:00:08.00,Default,,0,0,0,,BOTTOM_DIALOGUE\n"
        "Dialogue: 0,0:00:00.00,0:00:08.00,TopNote,,0,0,0,,TOP_TRANSLATOR_NOTE\n"
        "Dialogue: 0,0:00:00.00,0:00:08.00,Sign,,0,0,0,,{\\pos(320,900)}BOTTOM_HALF_SIGN\n";

    ASS_Renderer *unscaled_renderer = ass_renderer_init(lib);
    assert(unscaled_renderer);
    ass_set_frame_size(unscaled_renderer, 1280, 720);
    ass_set_storage_size(unscaled_renderer, 1280, 720);
    ass_set_fonts(unscaled_renderer, NULL, "sans-serif",
                  ASS_FONTPROVIDER_AUTODETECT, NULL, 1);

    ASS_Track *track = load_script(lib, script);
    int n_events = track->n_events;
    int n_styles = track->n_styles;
    ASS_Event *orig_events = talloc_memdup(NULL, track->events,
                                           n_events * sizeof(*orig_events));
    ASS_Style *orig_styles = talloc_memdup(NULL, track->styles,
                                           n_styles * sizeof(*orig_styles));

    ASS_Image *ref = render_scaled(scaled_renderer, track, 1000, 1.0, false, -1);
    struct color_y_bounds ref_bottom = find_color_y(ref, 0xFFFFFF00u);
    struct color_y_bounds ref_top = find_color_y(ref, 0xFFA00000u);
    struct color_y_bounds ref_sign = find_color_y(ref, 0x00FF0000u);
    assert(ref_bottom.found && ref_top.found && ref_sign.found);

    ass_set_selective_style_override_enabled(
        unscaled_renderer, ASS_OVERRIDE_BIT_SELECTIVE_FONT_SCALE);
    ass_set_font_scale(unscaled_renderer, 1.0);
    int changed_other = 0;
    struct mp_ass_render_opts other_opts = {
        .prune_delay = -1,
        .font_scale = 1.0,
        .preserve_layout = false,
        .event_filter = MP_ASS_EVENT_NON_BOTTOM_ONLY,
        .defer_prune = true,
    };
    ASS_Image *other_imgs = mp_ass_render_frame(
        unscaled_renderer, track, 1000, &changed_other, &other_opts);
    struct color_y_bounds other_bottom = find_color_y(other_imgs, 0xFFFFFF00u);
    struct color_y_bounds other_top = find_color_y(other_imgs, 0xFFA00000u);
    struct color_y_bounds other_sign = find_color_y(other_imgs, 0x00FF0000u);
    assert(!other_bottom.found);
    assert(other_top.found && other_top.y_min == ref_top.y_min && other_top.y_max == ref_top.y_max);
    assert(other_sign.found && other_sign.y_min == ref_sign.y_min && other_sign.y_max == ref_sign.y_max);

    ass_set_selective_style_override_enabled(
        scaled_renderer, ASS_OVERRIDE_BIT_SELECTIVE_FONT_SCALE);
    ass_set_font_scale(scaled_renderer, 1.8);
    int changed_bottom = 0;
    struct mp_ass_render_opts bottom_opts = {
        .prune_delay = -1,
        .font_scale = 1.8,
        .preserve_layout = true,
        .event_filter = MP_ASS_EVENT_BOTTOM_ONLY,
        .defer_prune = false,
    };
    ASS_Image *bottom_imgs = mp_ass_render_frame(
        scaled_renderer, track, 1000, &changed_bottom, &bottom_opts);
    struct color_y_bounds scaled_bottom = find_color_y(bottom_imgs, 0xFFFFFF00u);
    struct color_y_bounds scaled_top = find_color_y(bottom_imgs, 0xFFA00000u);
    struct color_y_bounds scaled_sign = find_color_y(bottom_imgs, 0x00FF0000u);
    assert(scaled_bottom.found);
    assert(!scaled_top.found && !scaled_sign.found);
    assert((scaled_bottom.y_max - scaled_bottom.y_min) >
           (ref_bottom.y_max - ref_bottom.y_min));
    assert_track_intact(track, orig_events, n_events, orig_styles, n_styles);

    talloc_free(orig_events);
    talloc_free(orig_styles);
    ass_free_track(track);
    ass_renderer_done(unscaled_renderer);
}

int main(void)
{
    ASS_Library *lib = ass_library_init();
    assert(lib);
    ASS_Renderer *renderer = ass_renderer_init(lib);
    assert(renderer);
    ass_set_frame_size(renderer, 1280, 720);
    ass_set_storage_size(renderer, 1280, 720);
    ass_set_fonts(renderer, NULL, "sans-serif",
                  ASS_FONTPROVIDER_AUTODETECT, NULL, 1);

    test_bilingual_bottom_scaling(lib, renderer);
    test_wrapped_lower_line_and_event_margin(lib, renderer);
    test_top_aligned_bilingual(lib, renderer);
    test_staggered_start_and_positioned_sign(lib, renderer);
    test_large_margin_clamp_and_pruning(lib, renderer);
    test_bottom_only_event_filtering(lib, renderer);

    ass_renderer_done(renderer);
    ass_library_done(lib);
    return 0;
}
