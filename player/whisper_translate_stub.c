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

#include <stdio.h>
#include <string.h>

#include "whisper_translate.h"

struct whisper_translator *whisper_translator_create(
    void *talloc_parent, struct mp_log *log,
    enum wt_provider provider,
    const char *source_lang, const char *target_lang)
{
    (void)talloc_parent;
    (void)log;
    (void)provider;
    (void)source_lang;
    (void)target_lang;
    return NULL;
}

struct whisper_translator *whisper_translator_create_openai(
    void *talloc_parent, struct mp_log *log,
    const struct wt_openai_config *cfg)
{
    (void)talloc_parent;
    (void)log;
    (void)cfg;
    return NULL;
}

void whisper_translator_destroy(struct whisper_translator **tr)
{
    if (tr)
        *tr = NULL;
}

void whisper_translator_cancel(struct whisper_translator *tr)
{
    (void)tr;
}

void whisper_translate_call(struct whisper_translator *tr,
                            void *talloc_ctx,
                            const char *text,
                            struct wt_call_result *out)
{
    (void)tr;
    (void)talloc_ctx;
    (void)text;
    if (!out)
        return;
    memset(out, 0, sizeof(*out));
    snprintf(out->error, sizeof(out->error), "%s",
             "subtitle translation transport unavailable on this platform");
}

struct whisper_translator *whisper_translator_acquire(
    struct whisper_translator *tr)
{
    return tr;
}

void whisper_translator_release(struct whisper_translator **tr)
{
    if (tr)
        *tr = NULL;
}

char *whisper_translate(struct whisper_translator *tr,
                        void *talloc_ctx, const char *text)
{
    struct wt_call_result r;
    whisper_translate_call(tr, talloc_ctx, text, &r);
    return r.translated;
}

void whisper_translator_get_status(struct whisper_translator *tr,
                                   struct wt_status *out)
{
    (void)tr;
    if (!out)
        return;
    memset(out, 0, sizeof(*out));
}

int whisper_translate_retained_cleanup_count(void)
{
    return 0;
}
