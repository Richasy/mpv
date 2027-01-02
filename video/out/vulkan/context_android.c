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

#include <vulkan/vulkan.h>
#include <vulkan/vulkan_android.h>

#include "options/m_config.h"
#include "video/out/android_common.h"
#include "common.h"
#include "context.h"
#include "utils.h"

struct priv {
    struct mpvk_ctx vk;
    int64_t bound_wid;
};

static void android_uninit(struct ra_ctx *ctx)
{
    struct priv *p = ctx->priv;
    ra_vk_ctx_uninit(ctx);
    mpvk_uninit(&p->vk);

    vo_android_uninit(ctx->vo);
    p->bound_wid = 0;
}

static bool android_init(struct ra_ctx *ctx)
{
    struct priv *p = ctx->priv = talloc_zero(ctx, struct priv);
    struct mpvk_ctx *vk = &p->vk;
    int msgl = ctx->opts.probing ? MSGL_V : MSGL_ERR;

    if (!vo_android_init(ctx->vo))
        goto fail;

    if (!mpvk_init(vk, ctx, VK_KHR_ANDROID_SURFACE_EXTENSION_NAME))
        goto fail;

    VkAndroidSurfaceCreateInfoKHR info = {
         .sType = VK_STRUCTURE_TYPE_ANDROID_SURFACE_CREATE_INFO_KHR,
         .window = vo_android_native_window(ctx->vo)
    };

    struct ra_ctx_params params = {0};

    VkInstance inst = vk->vkinst->instance;
    VkResult res = vkCreateAndroidSurfaceKHR(inst, &info, NULL, &vk->surface);
    if (res != VK_SUCCESS) {
        MP_MSG(ctx, msgl, "Failed creating Android surface\n");
        goto fail;
    }

    if (!ra_vk_ctx_init(ctx, vk, params, VK_PRESENT_MODE_FIFO_KHR))
        goto fail;

    p->bound_wid = ctx->vo->opts->WinID;
    return true;
fail:
    android_uninit(ctx);
    return false;
}

static bool android_reconfig(struct ra_ctx *ctx)
{
    struct priv *p = ctx->priv;
    if (!p->vk.swapchain || !vo_android_native_window(ctx->vo))
        return true;

    int w, h;
    if (!vo_android_surface_size(ctx->vo, &w, &h))
        return false;

    // Update window geometry to prevent screen tearing
    ANativeWindow *native_window = vo_android_native_window(ctx->vo);
    if (native_window) {
        int32_t current_format = ANativeWindow_getFormat(native_window);
        ANativeWindow_setBuffersGeometry(native_window, w, h, current_format);
    }

    ra_vk_ctx_resize(ctx, w, h);
    return true;
}

static int android_control(struct ra_ctx *ctx, int *events, int request, void *arg)
{
    struct priv *p = ctx->priv;
    struct mpvk_ctx *vk = &p->vk;

    switch (request) {
    case VOCTRL_ANDROID_UPDATE_SURFACE: {
        m_config_cache_update(ctx->vo->opts_cache);
        int64_t new_wid = ctx->vo->opts->WinID;
        if (new_wid == p->bound_wid)
            return VO_TRUE;

        // Release old swapchain, VkSurfaceKHR, and ANativeWindow while
        // keeping VkDevice / pl_gpu / pl_renderer / shader cache warm.
        ra_vk_ctx_destroy_swapchain(ctx);
        if (vk->surface) {
            vkDestroySurfaceKHR(vk->vkinst->instance, vk->surface, NULL);
            vk->surface = VK_NULL_HANDLE;
        }
        vo_android_uninit(ctx->vo);
        p->bound_wid = 0;

        if (new_wid == 0 || new_wid == -1) {
            MP_VERBOSE(ctx, "Android Vulkan surface suspended (VkDevice kept warm)\n");
            return VO_TRUE;
        }

        if (!vo_android_init(ctx->vo))
            return VO_FALSE;

        VkAndroidSurfaceCreateInfoKHR info = {
            .sType = VK_STRUCTURE_TYPE_ANDROID_SURFACE_CREATE_INFO_KHR,
            .window = vo_android_native_window(ctx->vo),
        };
        VkSurfaceKHR new_surface = VK_NULL_HANDLE;
        VkResult res = vkCreateAndroidSurfaceKHR(vk->vkinst->instance, &info, NULL, &new_surface);
        if (res != VK_SUCCESS || new_surface == VK_NULL_HANDLE) {
            MP_ERR(ctx, "Failed recreating Android surface (%d)\n", res);
            vo_android_uninit(ctx->vo);
            return VO_FALSE;
        }
        vk->surface = new_surface;

        if (!ra_vk_ctx_recreate_swapchain(ctx, VK_PRESENT_MODE_FIFO_KHR)) {
            MP_ERR(ctx, "Failed recreating Android swapchain\n");
            vkDestroySurfaceKHR(vk->vkinst->instance, vk->surface, NULL);
            vk->surface = VK_NULL_HANDLE;
            vo_android_uninit(ctx->vo);
            return VO_FALSE;
        }

        int w = 0, h = 0;
        if (!vo_android_surface_size(ctx->vo, &w, &h) || w <= 0 || h <= 0) {
            w = ctx->vo->dwidth;
            h = ctx->vo->dheight;
        }
        if (w <= 0 || h <= 0 || !ra_vk_ctx_resize(ctx, w, h)) {
            MP_ERR(ctx, "Failed initializing Android Vulkan swapchain (%dx%d)\n", w, h);
            ra_vk_ctx_destroy_swapchain(ctx);
            vkDestroySurfaceKHR(vk->vkinst->instance, vk->surface, NULL);
            vk->surface = VK_NULL_HANDLE;
            vo_android_uninit(ctx->vo);
            return VO_FALSE;
        }

        p->bound_wid = new_wid;
        *events |= VO_EVENT_RESIZE | VO_EVENT_EXPOSE;
        MP_VERBOSE(ctx, "Android Vulkan surface reattached in-place (%dx%d)\n",
                   ctx->vo->dwidth, ctx->vo->dheight);
        return VO_TRUE;
    }
    default:
        return VO_NOTIMPL;
    }
}

const struct ra_ctx_fns ra_ctx_vulkan_android = {
    .type           = "vulkan",
    .name           = "androidvk",
    .description    = "Android/Vulkan",
    .reconfig       = android_reconfig,
    .control        = android_control,
    .init           = android_init,
    .uninit         = android_uninit,
};
