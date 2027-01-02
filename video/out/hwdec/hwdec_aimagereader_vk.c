/*
 * Android MediaCodec AImageReader -> Vulkan zero-copy YCbCr hwdec driver
 *
 * Imports MediaCodec AHardwareBuffer frames directly into Vulkan via
 * VK_ANDROID_external_memory_android_hardware_buffer, samples raw YCbCr
 * planes using VK_SAMPLER_YCBCR_MODEL_CONVERSION_RGB_IDENTITY + ITU_FULL +
 * NEAREST, and unpacks them via a lightweight compute pass into ping-pong
 * libplacebo NV12 (r8/rg8) or P010 (r16/rg16) textures for full libplacebo
 * color management (HDR10, HLG, Dolby Vision RPU, tone mapping, scaling).
 *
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

#include <assert.h>
#include <dlfcn.h>
#include <errno.h>
#include <inttypes.h>
#include <poll.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include <android/hardware_buffer.h>
#include <android/native_window_jni.h>
#include <media/NdkImageReader.h>
#include <libavcodec/mediacodec.h>
#include <libavutil/hwcontext.h>
#include <libavutil/hwcontext_mediacodec.h>

#include "config.h"
#include "misc/jni.h"
#include "osdep/threads.h"
#include "osdep/timer.h"
#include "video/out/gpu/hwdec.h"
#include "video/out/placebo/ra_pl.h"
#include "video/out/vulkan/common.h"
#include "video/out/vulkan/context.h"

#define NUM_OUT_SLOTS    2
#define NUM_RING_SLOTS   4
#define NUM_DIRECT_SLOTS 6
#define AHB_CACHE_SIZE   32

/*
 * Precompiled SPIR-V compute shaders (glslc -O, GLSL 450, local_size 16x16x1).
 *
 * Bindings (set 0):
 *   binding 0: combined image sampler with immutable YCbCr conversion
 *              (RGB_IDENTITY, ITU_FULL, NEAREST -> r=Cr, g=Y, b=Cb)
 *   binding 1: writeonly image2D dstY  (r8 for NV12, r16 for P010)
 *   binding 2: writeonly image2D dstUV (rg8 for NV12, rg16 for P010)
 *
 * Push constants (28 bytes):
 *   vec2  invSrcSize;
 *   ivec2 cropOrigin;
 *   ivec2 dstSize;
 *   float scale; // 1.0 for NV12, 65472.0 / 65535.0 for P010
 */
static const uint32_t unpack_nv12_spv[785] = {
    0x07230203, 0x00010000, 0x000d000b, 0x000000e0, 0x00000000, 0x00020011, 0x00000001, 0x00020011,
    0x00000031, 0x0006000b, 0x00000001, 0x4c534c47, 0x6474732e, 0x3035342e, 0x00000000, 0x0003000e,
    0x00000000, 0x00000001, 0x0006000f, 0x00000005, 0x00000004, 0x6e69616d, 0x00000000, 0x0000000d,
    0x00060010, 0x00000004, 0x00000011, 0x00000010, 0x00000010, 0x00000001, 0x00040047, 0x0000000d,
    0x0000000b, 0x0000001c, 0x00050048, 0x00000015, 0x00000000, 0x00000023, 0x00000000, 0x00050048,
    0x00000015, 0x00000001, 0x00000023, 0x00000008, 0x00050048, 0x00000015, 0x00000002, 0x00000023,
    0x00000010, 0x00050048, 0x00000015, 0x00000003, 0x00000023, 0x00000018, 0x00030047, 0x00000015,
    0x00000002, 0x00040047, 0x0000004a, 0x00000022, 0x00000000, 0x00040047, 0x0000004a, 0x00000021,
    0x00000000, 0x00040047, 0x00000056, 0x00000022, 0x00000000, 0x00040047, 0x00000056, 0x00000021,
    0x00000001, 0x00030047, 0x00000056, 0x00000019, 0x00040047, 0x00000065, 0x00000022, 0x00000000,
    0x00040047, 0x00000065, 0x00000021, 0x00000002, 0x00030047, 0x00000065, 0x00000019, 0x00040047,
    0x000000c7, 0x0000000b, 0x00000019, 0x00020013, 0x00000002, 0x00030021, 0x00000003, 0x00000002,
    0x00040015, 0x00000006, 0x00000020, 0x00000001, 0x00040017, 0x00000007, 0x00000006, 0x00000002,
    0x00040015, 0x0000000a, 0x00000020, 0x00000000, 0x00040017, 0x0000000b, 0x0000000a, 0x00000003,
    0x00040020, 0x0000000c, 0x00000001, 0x0000000b, 0x0004003b, 0x0000000c, 0x0000000d, 0x00000001,
    0x00040017, 0x0000000e, 0x0000000a, 0x00000002, 0x00030016, 0x00000013, 0x00000020, 0x00040017,
    0x00000014, 0x00000013, 0x00000002, 0x0006001e, 0x00000015, 0x00000014, 0x00000007, 0x00000007,
    0x00000013, 0x00040020, 0x00000016, 0x00000009, 0x00000015, 0x0004003b, 0x00000016, 0x00000017,
    0x00000009, 0x0004002b, 0x00000006, 0x00000018, 0x00000002, 0x00040020, 0x00000019, 0x00000009,
    0x00000007, 0x0004002b, 0x00000006, 0x0000001c, 0x00000001, 0x00020014, 0x00000021, 0x0004002b,
    0x0000000a, 0x00000022, 0x00000000, 0x0004002b, 0x0000000a, 0x0000002c, 0x00000001, 0x0004002b,
    0x00000013, 0x00000041, 0x3f000000, 0x0005002c, 0x00000014, 0x00000042, 0x00000041, 0x00000041,
    0x00040017, 0x00000044, 0x00000013, 0x00000004, 0x00090019, 0x00000047, 0x00000013, 0x00000001,
    0x00000000, 0x00000000, 0x00000000, 0x00000001, 0x00000000, 0x0003001b, 0x00000048, 0x00000047,
    0x00040020, 0x00000049, 0x00000000, 0x00000048, 0x0004003b, 0x00000049, 0x0000004a, 0x00000000,
    0x0004002b, 0x00000006, 0x0000004d, 0x00000000, 0x00040020, 0x0000004e, 0x00000009, 0x00000014,
    0x0004002b, 0x00000013, 0x00000052, 0x00000000, 0x00090019, 0x00000054, 0x00000013, 0x00000001,
    0x00000000, 0x00000000, 0x00000000, 0x00000002, 0x0000000f, 0x00040020, 0x00000055, 0x00000000,
    0x00000054, 0x0004003b, 0x00000055, 0x00000056, 0x00000000, 0x0004002b, 0x00000006, 0x0000005c,
    0x00000003, 0x00040020, 0x0000005d, 0x00000009, 0x00000013, 0x0004002b, 0x00000013, 0x00000061,
    0x3f800000, 0x00090019, 0x00000063, 0x00000013, 0x00000001, 0x00000000, 0x00000000, 0x00000000,
    0x00000002, 0x0000000d, 0x00040020, 0x00000064, 0x00000000, 0x00000063, 0x0004003b, 0x00000064,
    0x00000065, 0x00000000, 0x00040020, 0x00000077, 0x00000009, 0x00000006, 0x0005002c, 0x00000007,
    0x00000088, 0x0000001c, 0x0000004d, 0x0005002c, 0x00000007, 0x000000a3, 0x0000004d, 0x0000001c,
    0x0005002c, 0x00000007, 0x000000be, 0x0000001c, 0x0000001c, 0x0004002b, 0x0000000a, 0x000000c6,
    0x00000010, 0x0006002c, 0x0000000b, 0x000000c7, 0x000000c6, 0x000000c6, 0x0000002c, 0x0005002c,
    0x00000007, 0x000000db, 0x00000018, 0x00000018, 0x0004002b, 0x00000013, 0x000000dc, 0x3fc00000,
    0x0005002c, 0x00000014, 0x000000dd, 0x000000dc, 0x00000041, 0x0005002c, 0x00000014, 0x000000de,
    0x00000041, 0x000000dc, 0x0005002c, 0x00000014, 0x000000df, 0x000000dc, 0x000000dc, 0x00050036,
    0x00000002, 0x00000004, 0x00000000, 0x00000003, 0x000200f8, 0x00000005, 0x000300f7, 0x000000c8,
    0x00000000, 0x000300fb, 0x00000022, 0x000000c9, 0x000200f8, 0x000000c9, 0x0004003d, 0x0000000b,
    0x0000000f, 0x0000000d, 0x0007004f, 0x0000000e, 0x00000010, 0x0000000f, 0x0000000f, 0x00000000,
    0x00000001, 0x0004007c, 0x00000007, 0x00000011, 0x00000010, 0x00050041, 0x00000019, 0x0000001a,
    0x00000017, 0x00000018, 0x0004003d, 0x00000007, 0x0000001b, 0x0000001a, 0x00050080, 0x00000007,
    0x0000001e, 0x0000001b, 0x000000be, 0x000500c3, 0x00000007, 0x00000020, 0x0000001e, 0x000000be,
    0x00050051, 0x00000006, 0x00000025, 0x00000011, 0x00000000, 0x00050051, 0x00000006, 0x00000027,
    0x00000020, 0x00000000, 0x000500af, 0x00000021, 0x00000028, 0x00000025, 0x00000027, 0x000400a8,
    0x00000021, 0x00000029, 0x00000028, 0x000300f7, 0x0000002b, 0x00000000, 0x000400fa, 0x00000029,
    0x0000002a, 0x0000002b, 0x000200f8, 0x0000002a, 0x00050051, 0x00000006, 0x0000002e, 0x00000011,
    0x00000001, 0x00050051, 0x00000006, 0x00000030, 0x00000020, 0x00000001, 0x000500af, 0x00000021,
    0x00000031, 0x0000002e, 0x00000030, 0x000200f9, 0x0000002b, 0x000200f8, 0x0000002b, 0x000700f5,
    0x00000021, 0x00000032, 0x00000028, 0x000000c9, 0x00000031, 0x0000002a, 0x000300f7, 0x00000034,
    0x00000000, 0x000400fa, 0x00000032, 0x00000033, 0x00000034, 0x000200f8, 0x00000033, 0x000200f9,
    0x000000c8, 0x000200f8, 0x00000034, 0x00050084, 0x00000007, 0x00000039, 0x00000011, 0x000000db,
    0x00050041, 0x00000019, 0x0000003c, 0x00000017, 0x0000001c, 0x0004003d, 0x00000007, 0x0000003d,
    0x0000003c, 0x00050080, 0x00000007, 0x0000003f, 0x0000003d, 0x00000039, 0x0004006f, 0x00000014,
    0x00000040, 0x0000003f, 0x00050081, 0x00000014, 0x00000043, 0x00000040, 0x00000042, 0x0004003d,
    0x00000048, 0x0000004b, 0x0000004a, 0x00050041, 0x0000004e, 0x0000004f, 0x00000017, 0x0000004d,
    0x0004003d, 0x00000014, 0x00000050, 0x0000004f, 0x00050085, 0x00000014, 0x00000051, 0x00000043,
    0x00000050, 0x00070058, 0x00000044, 0x00000053, 0x0000004b, 0x00000051, 0x00000002, 0x00000052,
    0x0004003d, 0x00000054, 0x00000057, 0x00000056, 0x00050051, 0x00000013, 0x0000005b, 0x00000053,
    0x00000001, 0x00050041, 0x0000005d, 0x0000005e, 0x00000017, 0x0000005c, 0x0004003d, 0x00000013,
    0x0000005f, 0x0000005e, 0x00050085, 0x00000013, 0x00000060, 0x0000005b, 0x0000005f, 0x00070050,
    0x00000044, 0x00000062, 0x00000060, 0x00000052, 0x00000052, 0x00000061, 0x00040063, 0x00000057,
    0x00000039, 0x00000062, 0x0004003d, 0x00000063, 0x00000066, 0x00000065, 0x00050051, 0x00000013,
    0x0000006a, 0x00000053, 0x00000002, 0x00050085, 0x00000013, 0x0000006d, 0x0000006a, 0x0000005f,
    0x00050051, 0x00000013, 0x0000006f, 0x00000053, 0x00000000, 0x00050085, 0x00000013, 0x00000072,
    0x0000006f, 0x0000005f, 0x00070050, 0x00000044, 0x00000073, 0x0000006d, 0x00000072, 0x00000052,
    0x00000061, 0x00040063, 0x00000066, 0x00000011, 0x00000073, 0x00050051, 0x00000006, 0x00000075,
    0x00000039, 0x00000000, 0x00050080, 0x00000006, 0x00000076, 0x00000075, 0x0000001c, 0x00060041,
    0x00000077, 0x00000078, 0x00000017, 0x00000018, 0x00000022, 0x0004003d, 0x00000006, 0x00000079,
    0x00000078, 0x000500b1, 0x00000021, 0x0000007a, 0x00000076, 0x00000079, 0x000300f7, 0x0000007c,
    0x00000000, 0x000400fa, 0x0000007a, 0x0000007b, 0x0000007c, 0x000200f8, 0x0000007b, 0x00050081,
    0x00000014, 0x00000081, 0x00000040, 0x000000dd, 0x00050085, 0x00000014, 0x00000084, 0x00000081,
    0x00000050, 0x00070058, 0x00000044, 0x00000085, 0x0000004b, 0x00000084, 0x00000002, 0x00000052,
    0x0004003d, 0x00000054, 0x00000086, 0x00000056, 0x00050080, 0x00000007, 0x00000089, 0x00000039,
    0x00000088, 0x00050051, 0x00000013, 0x0000008b, 0x00000085, 0x00000001, 0x00050085, 0x00000013,
    0x0000008e, 0x0000008b, 0x0000005f, 0x00070050, 0x00000044, 0x0000008f, 0x0000008e, 0x00000052,
    0x00000052, 0x00000061, 0x00040063, 0x00000086, 0x00000089, 0x0000008f, 0x000200f9, 0x0000007c,
    0x000200f8, 0x0000007c, 0x00050051, 0x00000006, 0x00000091, 0x00000039, 0x00000001, 0x00050080,
    0x00000006, 0x00000092, 0x00000091, 0x0000001c, 0x00060041, 0x00000077, 0x00000093, 0x00000017,
    0x00000018, 0x0000002c, 0x0004003d, 0x00000006, 0x00000094, 0x00000093, 0x000500b1, 0x00000021,
    0x00000095, 0x00000092, 0x00000094, 0x000300f7, 0x00000097, 0x00000000, 0x000400fa, 0x00000095,
    0x00000096, 0x00000097, 0x000200f8, 0x00000096, 0x00050081, 0x00000014, 0x0000009c, 0x00000040,
    0x000000de, 0x00050085, 0x00000014, 0x0000009f, 0x0000009c, 0x00000050, 0x00070058, 0x00000044,
    0x000000a0, 0x0000004b, 0x0000009f, 0x00000002, 0x00000052, 0x0004003d, 0x00000054, 0x000000a1,
    0x00000056, 0x00050080, 0x00000007, 0x000000a4, 0x00000039, 0x000000a3, 0x00050051, 0x00000013,
    0x000000a6, 0x000000a0, 0x00000001, 0x00050085, 0x00000013, 0x000000a9, 0x000000a6, 0x0000005f,
    0x00070050, 0x00000044, 0x000000aa, 0x000000a9, 0x00000052, 0x00000052, 0x00000061, 0x00040063,
    0x000000a1, 0x000000a4, 0x000000aa, 0x000300f7, 0x000000b2, 0x00000000, 0x000400fa, 0x0000007a,
    0x000000b1, 0x000000b2, 0x000200f8, 0x000000b1, 0x00050081, 0x00000014, 0x000000b7, 0x00000040,
    0x000000df, 0x00050085, 0x00000014, 0x000000ba, 0x000000b7, 0x00000050, 0x00070058, 0x00000044,
    0x000000bb, 0x0000004b, 0x000000ba, 0x00000002, 0x00000052, 0x0004003d, 0x00000054, 0x000000bc,
    0x00000056, 0x00050080, 0x00000007, 0x000000bf, 0x00000039, 0x000000be, 0x00050051, 0x00000013,
    0x000000c1, 0x000000bb, 0x00000001, 0x00050085, 0x00000013, 0x000000c4, 0x000000c1, 0x0000005f,
    0x00070050, 0x00000044, 0x000000c5, 0x000000c4, 0x00000052, 0x00000052, 0x00000061, 0x00040063,
    0x000000bc, 0x000000bf, 0x000000c5, 0x000200f9, 0x000000b2, 0x000200f8, 0x000000b2, 0x000200f9,
    0x00000097, 0x000200f8, 0x00000097, 0x000200f9, 0x000000c8, 0x000200f8, 0x000000c8, 0x000100fd,
    0x00010038,
};

static const uint32_t unpack_p010_spv[785] = {
    0x07230203, 0x00010000, 0x000d000b, 0x000000e0, 0x00000000, 0x00020011, 0x00000001, 0x00020011,
    0x00000031, 0x0006000b, 0x00000001, 0x4c534c47, 0x6474732e, 0x3035342e, 0x00000000, 0x0003000e,
    0x00000000, 0x00000001, 0x0006000f, 0x00000005, 0x00000004, 0x6e69616d, 0x00000000, 0x0000000d,
    0x00060010, 0x00000004, 0x00000011, 0x00000010, 0x00000010, 0x00000001, 0x00040047, 0x0000000d,
    0x0000000b, 0x0000001c, 0x00050048, 0x00000015, 0x00000000, 0x00000023, 0x00000000, 0x00050048,
    0x00000015, 0x00000001, 0x00000023, 0x00000008, 0x00050048, 0x00000015, 0x00000002, 0x00000023,
    0x00000010, 0x00050048, 0x00000015, 0x00000003, 0x00000023, 0x00000018, 0x00030047, 0x00000015,
    0x00000002, 0x00040047, 0x0000004a, 0x00000022, 0x00000000, 0x00040047, 0x0000004a, 0x00000021,
    0x00000000, 0x00040047, 0x00000056, 0x00000022, 0x00000000, 0x00040047, 0x00000056, 0x00000021,
    0x00000001, 0x00030047, 0x00000056, 0x00000019, 0x00040047, 0x00000065, 0x00000022, 0x00000000,
    0x00040047, 0x00000065, 0x00000021, 0x00000002, 0x00030047, 0x00000065, 0x00000019, 0x00040047,
    0x000000c7, 0x0000000b, 0x00000019, 0x00020013, 0x00000002, 0x00030021, 0x00000003, 0x00000002,
    0x00040015, 0x00000006, 0x00000020, 0x00000001, 0x00040017, 0x00000007, 0x00000006, 0x00000002,
    0x00040015, 0x0000000a, 0x00000020, 0x00000000, 0x00040017, 0x0000000b, 0x0000000a, 0x00000003,
    0x00040020, 0x0000000c, 0x00000001, 0x0000000b, 0x0004003b, 0x0000000c, 0x0000000d, 0x00000001,
    0x00040017, 0x0000000e, 0x0000000a, 0x00000002, 0x00030016, 0x00000013, 0x00000020, 0x00040017,
    0x00000014, 0x00000013, 0x00000002, 0x0006001e, 0x00000015, 0x00000014, 0x00000007, 0x00000007,
    0x00000013, 0x00040020, 0x00000016, 0x00000009, 0x00000015, 0x0004003b, 0x00000016, 0x00000017,
    0x00000009, 0x0004002b, 0x00000006, 0x00000018, 0x00000002, 0x00040020, 0x00000019, 0x00000009,
    0x00000007, 0x0004002b, 0x00000006, 0x0000001c, 0x00000001, 0x00020014, 0x00000021, 0x0004002b,
    0x0000000a, 0x00000022, 0x00000000, 0x0004002b, 0x0000000a, 0x0000002c, 0x00000001, 0x0004002b,
    0x00000013, 0x00000041, 0x3f000000, 0x0005002c, 0x00000014, 0x00000042, 0x00000041, 0x00000041,
    0x00040017, 0x00000044, 0x00000013, 0x00000004, 0x00090019, 0x00000047, 0x00000013, 0x00000001,
    0x00000000, 0x00000000, 0x00000000, 0x00000001, 0x00000000, 0x0003001b, 0x00000048, 0x00000047,
    0x00040020, 0x00000049, 0x00000000, 0x00000048, 0x0004003b, 0x00000049, 0x0000004a, 0x00000000,
    0x0004002b, 0x00000006, 0x0000004d, 0x00000000, 0x00040020, 0x0000004e, 0x00000009, 0x00000014,
    0x0004002b, 0x00000013, 0x00000052, 0x00000000, 0x00090019, 0x00000054, 0x00000013, 0x00000001,
    0x00000000, 0x00000000, 0x00000000, 0x00000002, 0x0000000e, 0x00040020, 0x00000055, 0x00000000,
    0x00000054, 0x0004003b, 0x00000055, 0x00000056, 0x00000000, 0x0004002b, 0x00000006, 0x0000005c,
    0x00000003, 0x00040020, 0x0000005d, 0x00000009, 0x00000013, 0x0004002b, 0x00000013, 0x00000061,
    0x3f800000, 0x00090019, 0x00000063, 0x00000013, 0x00000001, 0x00000000, 0x00000000, 0x00000000,
    0x00000002, 0x0000000c, 0x00040020, 0x00000064, 0x00000000, 0x00000063, 0x0004003b, 0x00000064,
    0x00000065, 0x00000000, 0x00040020, 0x00000077, 0x00000009, 0x00000006, 0x0005002c, 0x00000007,
    0x00000088, 0x0000001c, 0x0000004d, 0x0005002c, 0x00000007, 0x000000a3, 0x0000004d, 0x0000001c,
    0x0005002c, 0x00000007, 0x000000be, 0x0000001c, 0x0000001c, 0x0004002b, 0x0000000a, 0x000000c6,
    0x00000010, 0x0006002c, 0x0000000b, 0x000000c7, 0x000000c6, 0x000000c6, 0x0000002c, 0x0005002c,
    0x00000007, 0x000000db, 0x00000018, 0x00000018, 0x0004002b, 0x00000013, 0x000000dc, 0x3fc00000,
    0x0005002c, 0x00000014, 0x000000dd, 0x000000dc, 0x00000041, 0x0005002c, 0x00000014, 0x000000de,
    0x00000041, 0x000000dc, 0x0005002c, 0x00000014, 0x000000df, 0x000000dc, 0x000000dc, 0x00050036,
    0x00000002, 0x00000004, 0x00000000, 0x00000003, 0x000200f8, 0x00000005, 0x000300f7, 0x000000c8,
    0x00000000, 0x000300fb, 0x00000022, 0x000000c9, 0x000200f8, 0x000000c9, 0x0004003d, 0x0000000b,
    0x0000000f, 0x0000000d, 0x0007004f, 0x0000000e, 0x00000010, 0x0000000f, 0x0000000f, 0x00000000,
    0x00000001, 0x0004007c, 0x00000007, 0x00000011, 0x00000010, 0x00050041, 0x00000019, 0x0000001a,
    0x00000017, 0x00000018, 0x0004003d, 0x00000007, 0x0000001b, 0x0000001a, 0x00050080, 0x00000007,
    0x0000001e, 0x0000001b, 0x000000be, 0x000500c3, 0x00000007, 0x00000020, 0x0000001e, 0x000000be,
    0x00050051, 0x00000006, 0x00000025, 0x00000011, 0x00000000, 0x00050051, 0x00000006, 0x00000027,
    0x00000020, 0x00000000, 0x000500af, 0x00000021, 0x00000028, 0x00000025, 0x00000027, 0x000400a8,
    0x00000021, 0x00000029, 0x00000028, 0x000300f7, 0x0000002b, 0x00000000, 0x000400fa, 0x00000029,
    0x0000002a, 0x0000002b, 0x000200f8, 0x0000002a, 0x00050051, 0x00000006, 0x0000002e, 0x00000011,
    0x00000001, 0x00050051, 0x00000006, 0x00000030, 0x00000020, 0x00000001, 0x000500af, 0x00000021,
    0x00000031, 0x0000002e, 0x00000030, 0x000200f9, 0x0000002b, 0x000200f8, 0x0000002b, 0x000700f5,
    0x00000021, 0x00000032, 0x00000028, 0x000000c9, 0x00000031, 0x0000002a, 0x000300f7, 0x00000034,
    0x00000000, 0x000400fa, 0x00000032, 0x00000033, 0x00000034, 0x000200f8, 0x00000033, 0x000200f9,
    0x000000c8, 0x000200f8, 0x00000034, 0x00050084, 0x00000007, 0x00000039, 0x00000011, 0x000000db,
    0x00050041, 0x00000019, 0x0000003c, 0x00000017, 0x0000001c, 0x0004003d, 0x00000007, 0x0000003d,
    0x0000003c, 0x00050080, 0x00000007, 0x0000003f, 0x0000003d, 0x00000039, 0x0004006f, 0x00000014,
    0x00000040, 0x0000003f, 0x00050081, 0x00000014, 0x00000043, 0x00000040, 0x00000042, 0x0004003d,
    0x00000048, 0x0000004b, 0x0000004a, 0x00050041, 0x0000004e, 0x0000004f, 0x00000017, 0x0000004d,
    0x0004003d, 0x00000014, 0x00000050, 0x0000004f, 0x00050085, 0x00000014, 0x00000051, 0x00000043,
    0x00000050, 0x00070058, 0x00000044, 0x00000053, 0x0000004b, 0x00000051, 0x00000002, 0x00000052,
    0x0004003d, 0x00000054, 0x00000057, 0x00000056, 0x00050051, 0x00000013, 0x0000005b, 0x00000053,
    0x00000001, 0x00050041, 0x0000005d, 0x0000005e, 0x00000017, 0x0000005c, 0x0004003d, 0x00000013,
    0x0000005f, 0x0000005e, 0x00050085, 0x00000013, 0x00000060, 0x0000005b, 0x0000005f, 0x00070050,
    0x00000044, 0x00000062, 0x00000060, 0x00000052, 0x00000052, 0x00000061, 0x00040063, 0x00000057,
    0x00000039, 0x00000062, 0x0004003d, 0x00000063, 0x00000066, 0x00000065, 0x00050051, 0x00000013,
    0x0000006a, 0x00000053, 0x00000002, 0x00050085, 0x00000013, 0x0000006d, 0x0000006a, 0x0000005f,
    0x00050051, 0x00000013, 0x0000006f, 0x00000053, 0x00000000, 0x00050085, 0x00000013, 0x00000072,
    0x0000006f, 0x0000005f, 0x00070050, 0x00000044, 0x00000073, 0x0000006d, 0x00000072, 0x00000052,
    0x00000061, 0x00040063, 0x00000066, 0x00000011, 0x00000073, 0x00050051, 0x00000006, 0x00000075,
    0x00000039, 0x00000000, 0x00050080, 0x00000006, 0x00000076, 0x00000075, 0x0000001c, 0x00060041,
    0x00000077, 0x00000078, 0x00000017, 0x00000018, 0x00000022, 0x0004003d, 0x00000006, 0x00000079,
    0x00000078, 0x000500b1, 0x00000021, 0x0000007a, 0x00000076, 0x00000079, 0x000300f7, 0x0000007c,
    0x00000000, 0x000400fa, 0x0000007a, 0x0000007b, 0x0000007c, 0x000200f8, 0x0000007b, 0x00050081,
    0x00000014, 0x00000081, 0x00000040, 0x000000dd, 0x00050085, 0x00000014, 0x00000084, 0x00000081,
    0x00000050, 0x00070058, 0x00000044, 0x00000085, 0x0000004b, 0x00000084, 0x00000002, 0x00000052,
    0x0004003d, 0x00000054, 0x00000086, 0x00000056, 0x00050080, 0x00000007, 0x00000089, 0x00000039,
    0x00000088, 0x00050051, 0x00000013, 0x0000008b, 0x00000085, 0x00000001, 0x00050085, 0x00000013,
    0x0000008e, 0x0000008b, 0x0000005f, 0x00070050, 0x00000044, 0x0000008f, 0x0000008e, 0x00000052,
    0x00000052, 0x00000061, 0x00040063, 0x00000086, 0x00000089, 0x0000008f, 0x000200f9, 0x0000007c,
    0x000200f8, 0x0000007c, 0x00050051, 0x00000006, 0x00000091, 0x00000039, 0x00000001, 0x00050080,
    0x00000006, 0x00000092, 0x00000091, 0x0000001c, 0x00060041, 0x00000077, 0x00000093, 0x00000017,
    0x00000018, 0x0000002c, 0x0004003d, 0x00000006, 0x00000094, 0x00000093, 0x000500b1, 0x00000021,
    0x00000095, 0x00000092, 0x00000094, 0x000300f7, 0x00000097, 0x00000000, 0x000400fa, 0x00000095,
    0x00000096, 0x00000097, 0x000200f8, 0x00000096, 0x00050081, 0x00000014, 0x0000009c, 0x00000040,
    0x000000de, 0x00050085, 0x00000014, 0x0000009f, 0x0000009c, 0x00000050, 0x00070058, 0x00000044,
    0x000000a0, 0x0000004b, 0x0000009f, 0x00000002, 0x00000052, 0x0004003d, 0x00000054, 0x000000a1,
    0x00000056, 0x00050080, 0x00000007, 0x000000a4, 0x00000039, 0x000000a3, 0x00050051, 0x00000013,
    0x000000a6, 0x000000a0, 0x00000001, 0x00050085, 0x00000013, 0x000000a9, 0x000000a6, 0x0000005f,
    0x00070050, 0x00000044, 0x000000aa, 0x000000a9, 0x00000052, 0x00000052, 0x00000061, 0x00040063,
    0x000000a1, 0x000000a4, 0x000000aa, 0x000300f7, 0x000000b2, 0x00000000, 0x000400fa, 0x0000007a,
    0x000000b1, 0x000000b2, 0x000200f8, 0x000000b1, 0x00050081, 0x00000014, 0x000000b7, 0x00000040,
    0x000000df, 0x00050085, 0x00000014, 0x000000ba, 0x000000b7, 0x00000050, 0x00070058, 0x00000044,
    0x000000bb, 0x0000004b, 0x000000ba, 0x00000002, 0x00000052, 0x0004003d, 0x00000054, 0x000000bc,
    0x00000056, 0x00050080, 0x00000007, 0x000000bf, 0x00000039, 0x000000be, 0x00050051, 0x00000013,
    0x000000c1, 0x000000bb, 0x00000001, 0x00050085, 0x00000013, 0x000000c4, 0x000000c1, 0x0000005f,
    0x00070050, 0x00000044, 0x000000c5, 0x000000c4, 0x00000052, 0x00000052, 0x00000061, 0x00040063,
    0x000000bc, 0x000000bf, 0x000000c5, 0x000200f9, 0x000000b2, 0x000200f8, 0x000000b2, 0x000200f9,
    0x00000097, 0x000200f8, 0x00000097, 0x000200f9, 0x000000c8, 0x000200f8, 0x000000c8, 0x000100fd,
    0x00010038,
};

struct unpack_push_constants {
    float inv_src_size[2];
    int32_t crop_origin[2];
    int32_t dst_size[2];
    float scale;
};

struct vk_funcs {
    PFN_vkGetDeviceQueue GetDeviceQueue;
    PFN_vkCreateShaderModule CreateShaderModule;
    PFN_vkDestroyShaderModule DestroyShaderModule;
    PFN_vkCreateCommandPool CreateCommandPool;
    PFN_vkDestroyCommandPool DestroyCommandPool;
    PFN_vkAllocateCommandBuffers AllocateCommandBuffers;
    PFN_vkResetCommandBuffer ResetCommandBuffer;
    PFN_vkBeginCommandBuffer BeginCommandBuffer;
    PFN_vkEndCommandBuffer EndCommandBuffer;
    PFN_vkCreateFence CreateFence;
    PFN_vkDestroyFence DestroyFence;
    PFN_vkGetFenceStatus GetFenceStatus;
    PFN_vkWaitForFences WaitForFences;
    PFN_vkResetFences ResetFences;
    PFN_vkCreateSemaphore CreateSemaphore;
    PFN_vkDestroySemaphore DestroySemaphore;
    PFN_vkCreateImage CreateImage;
    PFN_vkDestroyImage DestroyImage;
    PFN_vkAllocateMemory AllocateMemory;
    PFN_vkFreeMemory FreeMemory;
    PFN_vkBindImageMemory BindImageMemory;
    PFN_vkCreateImageView CreateImageView;
    PFN_vkDestroyImageView DestroyImageView;
    PFN_vkCreateSamplerYcbcrConversion CreateSamplerYcbcrConversion;
    PFN_vkDestroySamplerYcbcrConversion DestroySamplerYcbcrConversion;
    PFN_vkCreateSampler CreateSampler;
    PFN_vkDestroySampler DestroySampler;
    PFN_vkCreateDescriptorSetLayout CreateDescriptorSetLayout;
    PFN_vkDestroyDescriptorSetLayout DestroyDescriptorSetLayout;
    PFN_vkCreateDescriptorPool CreateDescriptorPool;
    PFN_vkDestroyDescriptorPool DestroyDescriptorPool;
    PFN_vkAllocateDescriptorSets AllocateDescriptorSets;
    PFN_vkUpdateDescriptorSets UpdateDescriptorSets;
    PFN_vkCreatePipelineLayout CreatePipelineLayout;
    PFN_vkDestroyPipelineLayout DestroyPipelineLayout;
    PFN_vkCreateComputePipelines CreateComputePipelines;
    PFN_vkDestroyPipeline DestroyPipeline;
    PFN_vkCmdPipelineBarrier CmdPipelineBarrier;
    PFN_vkCmdBindPipeline CmdBindPipeline;
    PFN_vkCmdBindDescriptorSets CmdBindDescriptorSets;
    PFN_vkCmdPushConstants CmdPushConstants;
    PFN_vkCmdDispatch CmdDispatch;
    PFN_vkQueueSubmit QueueSubmit;
    PFN_vkDeviceWaitIdle DeviceWaitIdle;
    PFN_vkGetPhysicalDeviceImageFormatProperties2 GetPhysicalDeviceImageFormatProperties2;
    PFN_vkGetAndroidHardwareBufferPropertiesANDROID GetAndroidHardwareBufferPropertiesANDROID;
    PFN_vkImportSemaphoreFdKHR ImportSemaphoreFdKHR;
    PFN_vkGetSemaphoreFdKHR GetSemaphoreFdKHR;
    PFN_vkGetSemaphoreCounterValue GetSemaphoreCounterValue;
    PFN_vkWaitSemaphores WaitSemaphores;
};

struct priv_owner {
    struct mp_hwdec_ctx hwctx;
    pl_gpu gpu;
    pl_vulkan vk;
    AImageReader *reader;
    jobject surface;
    void *lib_handle;
    bool direct_disabled;

    bool cb_sync_inited;
    bool listener_set;
    bool buffer_removed_listener_set;
    mp_mutex cb_lock;
    mp_cond cb_cond;
    bool image_available;
    uint64_t removed_ahb_ids[AHB_CACHE_SIZE];
    int removed_ahb_count;
    bool removed_ahb_overflow;

    media_status_t (*AImageReader_newWithUsage)(
        int32_t, int32_t, int32_t, uint64_t, int32_t, AImageReader **);
    media_status_t (*AImageReader_getWindow)(
        AImageReader *, ANativeWindow **);
    media_status_t (*AImageReader_setImageListener)(
        AImageReader *, AImageReader_ImageListener *);
    media_status_t (*AImageReader_setBufferRemovedListener)(
        AImageReader *, AImageReader_BufferRemovedListener *); // optional (API 26+)
    media_status_t (*AImageReader_acquireLatestImage)(AImageReader *, AImage **);
    media_status_t (*AImageReader_acquireLatestImageAsync)(
        AImageReader *, AImage **, int *); // optional
    void (*AImageReader_delete)(AImageReader *);
    media_status_t (*AImage_getHardwareBuffer)(const AImage *, AHardwareBuffer **);
    media_status_t (*AImage_getCropRect)(const AImage *, AImageCropRect *); // optional
    void (*AImage_delete)(AImage *);
    void (*AImage_deleteAsync)(AImage *, int); // optional
    void (*AHardwareBuffer_describe)(const AHardwareBuffer *, AHardwareBuffer_Desc *);
    int (*AHardwareBuffer_getId)(const AHardwareBuffer *, uint64_t *); // optional (API 31+)
    void (*AHardwareBuffer_acquire)(AHardwareBuffer *); // optional
    void (*AHardwareBuffer_release)(AHardwareBuffer *); // optional
    jobject (*ANativeWindow_toSurface)(JNIEnv *, ANativeWindow *);
};

struct ahb_cache_entry {
    bool valid;
    bool retired;
    uint64_t id;
    AHardwareBuffer *hwbuf;
    uint32_t width;
    uint32_t height;
    VkImage image;
    VkDeviceMemory mem;
    VkImageView view;
    uint64_t last_used;
    int in_flight;
};

struct out_buf {
    pl_tex pl_tex[2];
    struct ra_tex *ra_tex[2];
    VkImage img[2];
    VkImageView view[2];
    VkSemaphore sem[2];
    uint64_t sem_val[2];
    VkImageLayout layout[2];
    bool held;
};

struct ring_slot {
    VkCommandBuffer cmd;
    VkFence fence;
    VkSemaphore acquire_sem;
    VkSemaphore release_sem;
    bool release_sem_dirty;
    VkDescriptorSet desc_set;
    struct ahb_cache_entry *cached_ahb;
    VkImage src_image;
    VkDeviceMemory src_mem;
    VkImageView src_view;
    AImage *image; // non-NULL only when fallback synchronous delete is used
    bool in_use;
};

struct direct_slot {
    VkImage vk_image;
    VkDeviceMemory vk_mem;
    pl_tex pl_tex;
    struct ra_tex *ra_tex;
    VkSemaphore acquire_sem;
    VkSemaphore release_sem;
    uint64_t release_sem_val;
    int release_fence_fd;
    bool release_sem_is_timeline;
    bool release_sem_dirty;
    bool gpu_signaled;
    bool needs_gpu_finish;
    AImage *image;
    bool held;
    bool in_use;
    bool retiring;
    uint64_t seq;
};

struct priv {
    struct mp_log *log;
    struct priv_owner *owner;
    struct vk_funcs vk;
    VkDevice dev;
    uint32_t qf;
    uint32_t foreign_qf;
    VkQueue queue;
    bool use_direct;
    pl_fmt direct_sample_fmt;
    uint32_t vk_qfs[3];
    uint32_t vk_num_qfs;
    bool use_sync_fd_release;
    bool use_ahb_cache;
    bool device_lost;
    bool is_10bit;
    int dst_w;
    int dst_h;

    struct direct_slot direct[NUM_DIRECT_SLOTS];
    int direct_pos;
    int cur_direct;
    uint64_t direct_seq;

    VkShaderModule shader;
    VkCommandPool cmd_pool;

    // Cached YCbCr conversion + compute pipeline keyed by AHB format
    bool fmt_valid;
    VkFormat cached_format;
    uint64_t cached_ext_format;
    VkComponentMapping cached_components;
    VkChromaLocation cached_x_off;
    VkChromaLocation cached_y_off;
    VkSamplerYcbcrConversion ycbcr_conv;
    VkSampler sampler;
    VkDescriptorSetLayout desc_layout;
    VkDescriptorPool desc_pool;
    VkPipelineLayout pipe_layout;
    VkPipeline pipeline;

    struct ahb_cache_entry ahb_cache[AHB_CACHE_SIZE];
    uint64_t ahb_lru_tick;
    uint64_t ahb_cache_hits;
    uint64_t ahb_cache_misses;

    struct out_buf out[NUM_OUT_SLOTS];
    struct ring_slot ring[NUM_RING_SLOTS];
    int ring_pos;
    int cur_out;
    bool has_mapped;
    bool accessed;
};

static const struct { const char *symbol; int offset; bool optional; } lib_functions[] = {
    { "AImageReader_newWithUsage", offsetof(struct priv_owner, AImageReader_newWithUsage) },
    { "AImageReader_getWindow", offsetof(struct priv_owner, AImageReader_getWindow) },
    { "AImageReader_setImageListener", offsetof(struct priv_owner, AImageReader_setImageListener) },
    { "AImageReader_setBufferRemovedListener", offsetof(struct priv_owner, AImageReader_setBufferRemovedListener), true },
    { "AImageReader_acquireLatestImage", offsetof(struct priv_owner, AImageReader_acquireLatestImage) },
    { "AImageReader_acquireLatestImageAsync", offsetof(struct priv_owner, AImageReader_acquireLatestImageAsync), true },
    { "AImageReader_delete", offsetof(struct priv_owner, AImageReader_delete) },
    { "AImage_getHardwareBuffer", offsetof(struct priv_owner, AImage_getHardwareBuffer) },
    { "AImage_getCropRect", offsetof(struct priv_owner, AImage_getCropRect), true },
    { "AImage_delete", offsetof(struct priv_owner, AImage_delete) },
    { "AImage_deleteAsync", offsetof(struct priv_owner, AImage_deleteAsync), true },
    { "AHardwareBuffer_describe", offsetof(struct priv_owner, AHardwareBuffer_describe) },
    { "AHardwareBuffer_getId", offsetof(struct priv_owner, AHardwareBuffer_getId), true },
    { "AHardwareBuffer_acquire", offsetof(struct priv_owner, AHardwareBuffer_acquire), true },
    { "AHardwareBuffer_release", offsetof(struct priv_owner, AHardwareBuffer_release), true },
    { "ANativeWindow_toSurface", offsetof(struct priv_owner, ANativeWindow_toSurface) },
    { NULL, 0 },
};

static bool vk_has_extension(pl_vulkan vk, const char *name)
{
    for (int i = 0; i < vk->num_extensions; i++) {
        if (strcmp(vk->extensions[i], name) == 0)
            return true;
    }
    return false;
}

static bool load_vk_functions(pl_vulkan vk, struct vk_funcs *f, struct mp_log *log)
{
    PFN_vkGetDeviceProcAddr gdpa = (PFN_vkGetDeviceProcAddr)
        vk->get_proc_addr(vk->instance, "vkGetDeviceProcAddr");
    if (!gdpa)
        return false;

#define LOAD_VK(name) do {                                            \
    f->name = (PFN_vk##name) gdpa(vk->device, "vk" #name);            \
    if (!f->name) {                                                   \
        mp_err(log, "Could not resolve Vulkan symbol vk%s\n", #name); \
        return false;                                                 \
    }                                                                 \
} while (0)

#define LOAD_VK_OPT(name) do {                                        \
    f->name = (PFN_vk##name) gdpa(vk->device, "vk" #name);            \
} while (0)

    LOAD_VK(GetDeviceQueue);
    LOAD_VK(CreateShaderModule);
    LOAD_VK(DestroyShaderModule);
    LOAD_VK(CreateCommandPool);
    LOAD_VK(DestroyCommandPool);
    LOAD_VK(AllocateCommandBuffers);
    LOAD_VK(ResetCommandBuffer);
    LOAD_VK(BeginCommandBuffer);
    LOAD_VK(EndCommandBuffer);
    LOAD_VK(CreateFence);
    LOAD_VK(DestroyFence);
    LOAD_VK(GetFenceStatus);
    LOAD_VK(WaitForFences);
    LOAD_VK(ResetFences);
    LOAD_VK(CreateSemaphore);
    LOAD_VK(DestroySemaphore);
    LOAD_VK(CreateImage);
    LOAD_VK(DestroyImage);
    LOAD_VK(AllocateMemory);
    LOAD_VK(FreeMemory);
    LOAD_VK(BindImageMemory);
    LOAD_VK(CreateImageView);
    LOAD_VK(DestroyImageView);
    LOAD_VK(CreateSamplerYcbcrConversion);
    LOAD_VK(DestroySamplerYcbcrConversion);
    LOAD_VK(CreateSampler);
    LOAD_VK(DestroySampler);
    LOAD_VK(CreateDescriptorSetLayout);
    LOAD_VK(DestroyDescriptorSetLayout);
    LOAD_VK(CreateDescriptorPool);
    LOAD_VK(DestroyDescriptorPool);
    LOAD_VK(AllocateDescriptorSets);
    LOAD_VK(UpdateDescriptorSets);
    LOAD_VK(CreatePipelineLayout);
    LOAD_VK(DestroyPipelineLayout);
    LOAD_VK(CreateComputePipelines);
    LOAD_VK(DestroyPipeline);
    LOAD_VK(CmdPipelineBarrier);
    LOAD_VK(CmdBindPipeline);
    LOAD_VK(CmdBindDescriptorSets);
    LOAD_VK(CmdPushConstants);
    LOAD_VK(CmdDispatch);
    LOAD_VK(QueueSubmit);
    LOAD_VK(DeviceWaitIdle);
    LOAD_VK(GetAndroidHardwareBufferPropertiesANDROID);
    LOAD_VK_OPT(ImportSemaphoreFdKHR);
    LOAD_VK_OPT(GetSemaphoreFdKHR);
    LOAD_VK_OPT(GetSemaphoreCounterValue);
    if (!f->GetSemaphoreCounterValue)
        f->GetSemaphoreCounterValue =
            (PFN_vkGetSemaphoreCounterValue) gdpa(vk->device, "vkGetSemaphoreCounterValueKHR");
    LOAD_VK_OPT(WaitSemaphores);
    if (!f->WaitSemaphores)
        f->WaitSemaphores =
            (PFN_vkWaitSemaphores) gdpa(vk->device, "vkWaitSemaphoresKHR");
    f->GetPhysicalDeviceImageFormatProperties2 =
        (PFN_vkGetPhysicalDeviceImageFormatProperties2)
            vk->get_proc_addr(vk->instance, "vkGetPhysicalDeviceImageFormatProperties2");

#undef LOAD_VK
#undef LOAD_VK_OPT
    return true;
}

static AVBufferRef *create_mediacodec_device_ref(jobject surface)
{
    AVBufferRef *device_ref = av_hwdevice_ctx_alloc(AV_HWDEVICE_TYPE_MEDIACODEC);
    if (!device_ref)
        return NULL;

    AVHWDeviceContext *ctx = (void *)device_ref->data;
    AVMediaCodecDeviceContext *hwctx = ctx->hwctx;
    hwctx->surface = surface;

    if (av_hwdevice_ctx_init(device_ref) < 0)
        av_buffer_unref(&device_ref);

    return device_ref;
}

static bool load_lib_functions(struct priv_owner *p, struct mp_log *log)
{
    p->lib_handle = dlopen("libmediandk.so", RTLD_NOW | RTLD_GLOBAL);
    if (!p->lib_handle)
        return false;
    for (int i = 0; lib_functions[i].symbol; i++) {
        const char *sym = lib_functions[i].symbol;
        void *fun = dlsym(p->lib_handle, sym);
        if (!fun)
            fun = dlsym(RTLD_DEFAULT, sym);
        if (!fun) {
            mp_warn(log, "Could not resolve symbol %s\n", sym);
            if (!lib_functions[i].optional)
                return false;
        }
        *(void **) ((uint8_t *)p + lib_functions[i].offset) = fun;
    }
    return true;
}

static void release_surface(struct ra_hwdec *hw, JNIEnv *env, jobject surface)
{
    jclass surface_class = (*env)->GetObjectClass(env, surface);
    if (!surface_class) {
        MP_JNI_EXCEPTION_LOG(hw);
        return;
    }

    jmethodID release = (*env)->GetMethodID(env, surface_class, "release", "()V");
    MP_JNI_LOCAL_FREEP(&surface_class);
    if (!release) {
        MP_JNI_EXCEPTION_LOG(hw);
        return;
    }

    MP_JNI_CALL_VOID(surface, release);
    MP_JNI_EXCEPTION_LOG(hw);
}

static int init(struct ra_hwdec *hw)
{
    struct priv_owner *p = hw->priv;
    int level = hw->probing ? MSGL_V : MSGL_ERR;

    if (!ra_vk_ctx_get(hw->ra_ctx))
        return -1;

    p->gpu = ra_pl_get(hw->ra_ctx->ra);
    if (!p->gpu)
        return -1;

    p->vk = pl_vulkan_get(p->gpu);
    if (!p->vk)
        return -1;

    if (!vk_has_extension(p->vk, VK_ANDROID_EXTERNAL_MEMORY_ANDROID_HARDWARE_BUFFER_EXTENSION_NAME)) {
        MP_MSG(hw, level, "Vulkan device lacks %s\n",
               VK_ANDROID_EXTERNAL_MEMORY_ANDROID_HARDWARE_BUFFER_EXTENSION_NAME);
        return -1;
    }

    const enum pl_fmt_caps req_caps = PL_FMT_CAP_SAMPLEABLE | PL_FMT_CAP_STORABLE;
    pl_fmt fmt_y = pl_find_named_fmt(p->gpu, "r8");
    pl_fmt fmt_uv = pl_find_named_fmt(p->gpu, "rg8");
    pl_fmt fmt_rgba = pl_find_named_fmt(p->gpu, "rgba8");
    bool can_compute = fmt_y && (fmt_y->caps & req_caps) == req_caps &&
                       fmt_uv && (fmt_uv->caps & req_caps) == req_caps;
    bool can_direct = fmt_rgba && (fmt_rgba->caps & PL_FMT_CAP_SAMPLEABLE);
    if (!can_direct && !can_compute) {
        MP_MSG(hw, level, "Vulkan GPU lacks required formats for aimagereader-vk\n");
        return -1;
    }

    if (p->vk->queue_compute.count == 0 && p->vk->queue_graphics.count == 0) {
        MP_MSG(hw, level, "Vulkan device lacks compute/graphics queue for aimagereader-vk\n");
        return -1;
    }

    struct vk_funcs probe_vk = {0};
    if (!load_vk_functions(p->vk, &probe_vk, hw->log)) {
        MP_MSG(hw, level, "Vulkan device lacks required functions for aimagereader-vk\n");
        return -1;
    }

    JNIEnv *env = MP_JNI_GET_ENV(hw);
    if (!env)
        return -1;

    if (!load_lib_functions(p, hw->log))
        return -1;

    mp_mutex_init(&p->cb_lock);
    mp_cond_init(&p->cb_cond);
    p->cb_sync_inited = true;

    const int max_images = 6;
    media_status_t ret = p->AImageReader_newWithUsage(
        16, 16, AIMAGE_FORMAT_PRIVATE,
        AHARDWAREBUFFER_USAGE_GPU_SAMPLED_IMAGE,
        max_images, &p->reader);
    if (ret != AMEDIA_OK) {
        MP_ERR(hw, "AImageReader_newWithUsage failed: %d\n", ret);
        return -1;
    }
    mp_assert(p->reader);

    ANativeWindow *window = NULL;
    ret = p->AImageReader_getWindow(p->reader, &window);
    if (ret != AMEDIA_OK) {
        MP_ERR(hw, "AImageReader_getWindow failed: %d\n", ret);
        return -1;
    }
    mp_assert(window);

    jobject surface = p->ANativeWindow_toSurface(env, window);
    if (MP_JNI_EXCEPTION_LOG(hw) < 0 || !surface) {
        if (surface) {
            release_surface(hw, env, surface);
            MP_JNI_LOCAL_FREEP(&surface);
        }
        MP_ERR(hw, "ANativeWindow_toSurface failed\n");
        return -1;
    }
    p->surface = (*env)->NewGlobalRef(env, surface);
    if (!p->surface) {
        MP_JNI_EXCEPTION_LOG(hw);
        release_surface(hw, env, surface);
        MP_JNI_LOCAL_FREEP(&surface);
        MP_ERR(hw, "Could not retain decoder Surface\n");
        return -1;
    }
    MP_JNI_LOCAL_FREEP(&surface);

    p->hwctx = (struct mp_hwdec_ctx) {
        .driver_name = hw->driver->name,
        .av_device_ref = create_mediacodec_device_ref(p->surface),
        .hw_imgfmt = IMGFMT_MEDIACODEC,
    };
    if (!p->hwctx.av_device_ref) {
        MP_VERBOSE(hw, "Failed to create MediaCodec hwdevice_ctx\n");
        return -1;
    }

    hwdec_devices_add(hw->devs, &p->hwctx);
    return 0;
}

static void uninit(struct ra_hwdec *hw)
{
    struct priv_owner *p = hw->priv;

    hwdec_devices_remove(hw->devs, &p->hwctx);
    av_buffer_unref(&p->hwctx.av_device_ref);

    if (p->surface) {
        JNIEnv *env = MP_JNI_GET_ENV(hw);
        mp_assert(env);
        release_surface(hw, env, p->surface);
        MP_JNI_GLOBAL_FREEP(&p->surface);
    }

    if (p->reader) {
        if (p->buffer_removed_listener_set && p->AImageReader_setBufferRemovedListener) {
            p->AImageReader_setBufferRemovedListener(p->reader, NULL);
            p->buffer_removed_listener_set = false;
        }
        if (p->listener_set && p->AImageReader_setImageListener) {
            p->AImageReader_setImageListener(p->reader, NULL);
            p->listener_set = false;
        }
        p->AImageReader_delete(p->reader);
        p->reader = NULL;
    }

    // Destroy reader-owned callback synchronization only after AImageReader_delete
    // has drained all MediaNDK listener threads.
    if (p->cb_sync_inited) {
        mp_mutex_destroy(&p->cb_lock);
        mp_cond_destroy(&p->cb_cond);
        p->cb_sync_inited = false;
    }

    if (p->lib_handle) {
        dlclose(p->lib_handle);
        p->lib_handle = NULL;
    }
}

static void image_callback(void *context, AImageReader *reader)
{
    struct priv_owner *o = context;

    mp_mutex_lock(&o->cb_lock);
    o->image_available = true;
    mp_cond_signal(&o->cb_cond);
    mp_mutex_unlock(&o->cb_lock);
}

static void buffer_removed_callback(void *context, AImageReader *reader,
                                    AHardwareBuffer *buffer)
{
    struct priv_owner *o = context;
    uint64_t id = 0;
    bool have_id = buffer && o && o->AHardwareBuffer_getId &&
        o->AHardwareBuffer_getId(buffer, &id) == 0 && id != 0;

    mp_mutex_lock(&o->cb_lock);
    if (!have_id) {
        o->removed_ahb_overflow = true;
    } else if (o->removed_ahb_count < AHB_CACHE_SIZE) {
        o->removed_ahb_ids[o->removed_ahb_count++] = id;
    } else {
        o->removed_ahb_overflow = true;
    }
    mp_mutex_unlock(&o->cb_lock);
}

static void destroy_ahb_cache_entry(struct priv *p, struct priv_owner *o,
                                    struct ahb_cache_entry *e)
{
    if (!e->valid)
        return;
    if (e->view) {
        p->vk.DestroyImageView(p->dev, e->view, NULL);
        e->view = VK_NULL_HANDLE;
    }
    if (e->image) {
        p->vk.DestroyImage(p->dev, e->image, NULL);
        e->image = VK_NULL_HANDLE;
    }
    if (e->mem) {
        p->vk.FreeMemory(p->dev, e->mem, NULL);
        e->mem = VK_NULL_HANDLE;
    }
    if (e->hwbuf && o->AHardwareBuffer_release) {
        o->AHardwareBuffer_release(e->hwbuf);
        e->hwbuf = NULL;
    }
    e->id = 0;
    e->width = 0;
    e->height = 0;
    e->last_used = 0;
    e->in_flight = 0;
    e->retired = false;
    e->valid = false;
}

static void destroy_ahb_cache(struct priv *p, struct priv_owner *o)
{
    for (int i = 0; i < AHB_CACHE_SIZE; i++)
        destroy_ahb_cache_entry(p, o, &p->ahb_cache[i]);
}

static void drain_removed_ahbs(struct priv *p, struct priv_owner *o)
{
    if (!o->cb_sync_inited || !p->use_ahb_cache)
        return;

    uint64_t ids[AHB_CACHE_SIZE];
    int count = 0;
    bool overflow = false;

    mp_mutex_lock(&o->cb_lock);
    count = o->removed_ahb_count;
    if (count > 0)
        memcpy(ids, o->removed_ahb_ids, count * sizeof(ids[0]));
    overflow = o->removed_ahb_overflow;
    o->removed_ahb_count = 0;
    o->removed_ahb_overflow = false;
    mp_mutex_unlock(&o->cb_lock);

    if (!overflow && count == 0)
        return;

    for (int i = 0; i < AHB_CACHE_SIZE; i++) {
        struct ahb_cache_entry *e = &p->ahb_cache[i];
        if (!e->valid)
            continue;
        bool match = overflow;
        for (int j = 0; !match && j < count; j++) {
            if (e->id == ids[j])
                match = true;
        }
        if (match) {
            e->retired = true;
            if (e->in_flight == 0)
                destroy_ahb_cache_entry(p, o, e);
        }
    }
}

static struct ahb_cache_entry *find_ahb_cache_entry(struct priv *p, uint64_t id,
                                                    uint32_t width, uint32_t height)
{
    for (int i = 0; i < AHB_CACHE_SIZE; i++) {
        struct ahb_cache_entry *e = &p->ahb_cache[i];
        if (e->valid && !e->retired && e->id == id &&
            e->width == width && e->height == height)
            return e;
    }
    return NULL;
}

static struct ahb_cache_entry *alloc_ahb_cache_slot(struct priv *p, struct priv_owner *o,
                                                    uint32_t width, uint32_t height)
{
    struct ahb_cache_entry *free_slot = NULL;
    struct ahb_cache_entry *victim = NULL;
    for (int i = 0; i < AHB_CACHE_SIZE; i++) {
        struct ahb_cache_entry *e = &p->ahb_cache[i];
        if (!e->valid) {
            if (!free_slot)
                free_slot = e;
            continue;
        }
        if (e->in_flight == 0 && (e->retired || e->width != width || e->height != height)) {
            destroy_ahb_cache_entry(p, o, e);
            if (!free_slot)
                free_slot = e;
            continue;
        }
        if (e->in_flight == 0 && (!victim || e->last_used < victim->last_used))
            victim = e;
    }
    if (free_slot)
        return free_slot;
    if (victim)
        destroy_ahb_cache_entry(p, o, victim);
    return victim;
}

static void recreate_release_sem(struct priv *p, struct ring_slot *slot)
{
    if (slot->release_sem) {
        p->vk.DestroySemaphore(p->dev, slot->release_sem, NULL);
        slot->release_sem = VK_NULL_HANDLE;
    }
    if (!p->use_sync_fd_release)
        return;

    VkExportSemaphoreCreateInfo export_sem_info = {
        .sType = VK_STRUCTURE_TYPE_EXPORT_SEMAPHORE_CREATE_INFO,
        .handleTypes = VK_EXTERNAL_SEMAPHORE_HANDLE_TYPE_SYNC_FD_BIT,
    };
    VkSemaphoreCreateInfo rel_sem_info = {
        .sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO,
        .pNext = &export_sem_info,
    };
    if (p->vk.CreateSemaphore(p->dev, &rel_sem_info, NULL, &slot->release_sem) != VK_SUCCESS) {
        MP_WARN(p, "Failed recreating SYNC_FD release semaphore; disabling async release\n");
        slot->release_sem = VK_NULL_HANDLE;
        p->use_sync_fd_release = false;
    }
}

static bool wait_sync_fd(int fd, int timeout_ms)
{
    int64_t deadline_ns = mp_time_ns() + MP_TIME_MS_TO_NS(timeout_ms);
    for (;;) {
        int64_t rem_ns = deadline_ns - mp_time_ns();
        if (rem_ns <= 0)
            return false;
        int rem_ms = (int)((rem_ns + 999999LL) / 1000000LL);
        struct pollfd pfd = { .fd = fd, .events = POLLIN };
        int r = poll(&pfd, 1, rem_ms);
        if (r > 0)
            return (pfd.revents & POLLIN) != 0 && (pfd.revents & POLLNVAL) == 0;
        if (r == 0)
            return false;
        if (errno != EINTR)
            return false;
    }
}

static void cleanup_slot_src(struct priv *p, struct priv_owner *o, struct ring_slot *slot)
{
    if (slot->cached_ahb) {
        struct ahb_cache_entry *e = slot->cached_ahb;
        slot->cached_ahb = NULL;
        if (e->in_flight > 0)
            e->in_flight--;
        if (e->retired && e->in_flight == 0)
            destroy_ahb_cache_entry(p, o, e);
    }
    if (slot->src_view) {
        p->vk.DestroyImageView(p->dev, slot->src_view, NULL);
        slot->src_view = VK_NULL_HANDLE;
    }
    if (slot->src_image) {
        p->vk.DestroyImage(p->dev, slot->src_image, NULL);
        slot->src_image = VK_NULL_HANDLE;
    }
    if (slot->src_mem) {
        p->vk.FreeMemory(p->dev, slot->src_mem, NULL);
        slot->src_mem = VK_NULL_HANDLE;
    }
    if (slot->image) {
        o->AImage_delete(slot->image);
        slot->image = NULL;
    }
    if (slot->release_sem_dirty) {
        slot->release_sem_dirty = false;
        recreate_release_sem(p, slot);
    }
    slot->in_use = false;
}

static void reap_completed_slots(struct priv *p, struct priv_owner *o)
{
    drain_removed_ahbs(p, o);
    for (int i = 0; i < NUM_RING_SLOTS; i++) {
        struct ring_slot *slot = &p->ring[i];
        if (!slot->in_use)
            continue;
        VkResult st = p->vk.GetFenceStatus(p->dev, slot->fence);
        if (st == VK_SUCCESS)
            cleanup_slot_src(p, o, slot);
        else if (st == VK_ERROR_DEVICE_LOST)
            p->device_lost = true;
    }
}

static VkResult wait_slot(struct priv *p, struct priv_owner *o, struct ring_slot *slot)
{
    if (!slot->in_use)
        return VK_SUCCESS;
    VkResult res = p->vk.WaitForFences(p->dev, 1, &slot->fence, VK_TRUE,
                                       MP_TIME_S_TO_NS(2));
    if (res == VK_SUCCESS) {
        cleanup_slot_src(p, o, slot);
        return VK_SUCCESS;
    }
    if (res == VK_ERROR_DEVICE_LOST) {
        p->device_lost = true;
        MP_ERR(p, "Vulkan device lost while waiting for unpack compute fence\n");
    } else {
        MP_ERR(p, "Waiting for unpack compute fence failed (%d); keeping slot in flight\n", res);
    }
    return res;
}

static VkResult wait_all_slots(struct priv *p, struct priv_owner *o)
{
    VkResult first_err = VK_SUCCESS;
    for (int i = 0; i < NUM_RING_SLOTS; i++) {
        VkResult res = wait_slot(p, o, &p->ring[i]);
        if (res != VK_SUCCESS) {
            if (res == VK_ERROR_DEVICE_LOST || first_err == VK_SUCCESS)
                first_err = res;
        }
    }
    return first_err;
}

static void destroy_pipeline_cache(struct priv *p, struct priv_owner *o)
{
    destroy_ahb_cache(p, o);
    if (p->pipeline) {
        p->vk.DestroyPipeline(p->dev, p->pipeline, NULL);
        p->pipeline = VK_NULL_HANDLE;
    }
    if (p->pipe_layout) {
        p->vk.DestroyPipelineLayout(p->dev, p->pipe_layout, NULL);
        p->pipe_layout = VK_NULL_HANDLE;
    }
    if (p->desc_pool) {
        p->vk.DestroyDescriptorPool(p->dev, p->desc_pool, NULL);
        p->desc_pool = VK_NULL_HANDLE;
        for (int i = 0; i < NUM_RING_SLOTS; i++)
            p->ring[i].desc_set = VK_NULL_HANDLE;
    }
    if (p->desc_layout) {
        p->vk.DestroyDescriptorSetLayout(p->dev, p->desc_layout, NULL);
        p->desc_layout = VK_NULL_HANDLE;
    }
    if (p->sampler) {
        p->vk.DestroySampler(p->dev, p->sampler, NULL);
        p->sampler = VK_NULL_HANDLE;
    }
    if (p->ycbcr_conv) {
        p->vk.DestroySamplerYcbcrConversion(p->dev, p->ycbcr_conv, NULL);
        p->ycbcr_conv = VK_NULL_HANDLE;
    }
    p->fmt_valid = false;
}

static bool ensure_pipeline_for_ahb(struct priv *p, struct priv_owner *o,
                                    const VkAndroidHardwareBufferFormatPropertiesANDROID *ahb_fmt)
{
    VkFormat format = ahb_fmt->format;
    uint64_t ext_format = ahb_fmt->externalFormat;
    VkComponentMapping comps = ahb_fmt->samplerYcbcrConversionComponents;

    bool has_cosited = (ahb_fmt->formatFeatures & VK_FORMAT_FEATURE_COSITED_CHROMA_SAMPLES_BIT) != 0;
    bool has_midpoint = (ahb_fmt->formatFeatures & VK_FORMAT_FEATURE_MIDPOINT_CHROMA_SAMPLES_BIT) != 0;
    VkChromaLocation x_off = ahb_fmt->suggestedXChromaOffset;
    VkChromaLocation y_off = ahb_fmt->suggestedYChromaOffset;
    if (!has_cosited && has_midpoint) {
        x_off = VK_CHROMA_LOCATION_MIDPOINT;
        y_off = VK_CHROMA_LOCATION_MIDPOINT;
    } else if (has_cosited && !has_midpoint) {
        x_off = VK_CHROMA_LOCATION_COSITED_EVEN;
        y_off = VK_CHROMA_LOCATION_COSITED_EVEN;
    }

    if (p->fmt_valid &&
        p->cached_format == format &&
        p->cached_ext_format == ext_format &&
        memcmp(&p->cached_components, &comps, sizeof(comps)) == 0 &&
        p->cached_x_off == x_off &&
        p->cached_y_off == y_off)
        return true;

    if (wait_all_slots(p, o) != VK_SUCCESS) {
        MP_ERR(p, "Cannot reconfigure unpack pipeline while GPU slots are still in flight\n");
        return false;
    }
    destroy_pipeline_cache(p, o);

    VkExternalFormatANDROID ext_fmt_info = {
        .sType = VK_STRUCTURE_TYPE_EXTERNAL_FORMAT_ANDROID,
        .externalFormat = ext_format,
    };
    VkSamplerYcbcrConversionCreateInfo conv_info = {
        .sType = VK_STRUCTURE_TYPE_SAMPLER_YCBCR_CONVERSION_CREATE_INFO,
        .pNext = (format == VK_FORMAT_UNDEFINED) ? &ext_fmt_info : NULL,
        .format = format,
        .ycbcrModel = VK_SAMPLER_YCBCR_MODEL_CONVERSION_RGB_IDENTITY,
        .ycbcrRange = VK_SAMPLER_YCBCR_RANGE_ITU_FULL,
        .components = comps,
        .xChromaOffset = x_off,
        .yChromaOffset = y_off,
        .chromaFilter = VK_FILTER_NEAREST,
        .forceExplicitReconstruction = VK_FALSE,
    };
    if (p->vk.CreateSamplerYcbcrConversion(p->dev, &conv_info, NULL, &p->ycbcr_conv) != VK_SUCCESS) {
        MP_ERR(p, "vkCreateSamplerYcbcrConversion failed (fmt=%d, ext=0x%"PRIx64")\n",
               format, ext_format);
        goto fail;
    }

    VkSamplerYcbcrConversionInfo sampler_ycbcr = {
        .sType = VK_STRUCTURE_TYPE_SAMPLER_YCBCR_CONVERSION_INFO,
        .conversion = p->ycbcr_conv,
    };
    VkSamplerCreateInfo sampler_info = {
        .sType = VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO,
        .pNext = &sampler_ycbcr,
        .magFilter = VK_FILTER_NEAREST,
        .minFilter = VK_FILTER_NEAREST,
        .mipmapMode = VK_SAMPLER_MIPMAP_MODE_NEAREST,
        .addressModeU = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE,
        .addressModeV = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE,
        .addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE,
        .unnormalizedCoordinates = VK_FALSE,
    };
    if (p->vk.CreateSampler(p->dev, &sampler_info, NULL, &p->sampler) != VK_SUCCESS) {
        MP_ERR(p, "vkCreateSampler failed\n");
        goto fail;
    }

    VkDescriptorSetLayoutBinding bindings[3] = {
        {
            .binding = 0,
            .descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,
            .descriptorCount = 1,
            .stageFlags = VK_SHADER_STAGE_COMPUTE_BIT,
            .pImmutableSamplers = &p->sampler,
        },
        {
            .binding = 1,
            .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE,
            .descriptorCount = 1,
            .stageFlags = VK_SHADER_STAGE_COMPUTE_BIT,
        },
        {
            .binding = 2,
            .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE,
            .descriptorCount = 1,
            .stageFlags = VK_SHADER_STAGE_COMPUTE_BIT,
        },
    };
    VkDescriptorSetLayoutCreateInfo dsl_info = {
        .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO,
        .bindingCount = 3,
        .pBindings = bindings,
    };
    if (p->vk.CreateDescriptorSetLayout(p->dev, &dsl_info, NULL, &p->desc_layout) != VK_SUCCESS) {
        MP_ERR(p, "vkCreateDescriptorSetLayout failed\n");
        goto fail;
    }

    uint32_t ycbcr_desc_count = 3;
    if (format != VK_FORMAT_UNDEFINED && p->vk.GetPhysicalDeviceImageFormatProperties2 &&
        o->vk->phys_device) {
        VkPhysicalDeviceExternalImageFormatInfo ext_info = {
            .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTERNAL_IMAGE_FORMAT_INFO,
            .handleType = VK_EXTERNAL_MEMORY_HANDLE_TYPE_ANDROID_HARDWARE_BUFFER_BIT_ANDROID,
        };
        VkPhysicalDeviceImageFormatInfo2 fmt_info = {
            .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_IMAGE_FORMAT_INFO_2,
            .pNext = &ext_info,
            .format = format,
            .type = VK_IMAGE_TYPE_2D,
            .tiling = VK_IMAGE_TILING_OPTIMAL,
            .usage = VK_IMAGE_USAGE_SAMPLED_BIT,
        };
        VkSamplerYcbcrConversionImageFormatProperties ycbcr_props = {
            .sType = VK_STRUCTURE_TYPE_SAMPLER_YCBCR_CONVERSION_IMAGE_FORMAT_PROPERTIES,
        };
        VkImageFormatProperties2 fmt_props = {
            .sType = VK_STRUCTURE_TYPE_IMAGE_FORMAT_PROPERTIES_2,
            .pNext = &ycbcr_props,
        };
        if (p->vk.GetPhysicalDeviceImageFormatProperties2(
                o->vk->phys_device, &fmt_info, &fmt_props) == VK_SUCCESS &&
            ycbcr_props.combinedImageSamplerDescriptorCount > ycbcr_desc_count) {
            ycbcr_desc_count = ycbcr_props.combinedImageSamplerDescriptorCount;
        }
    }

    VkDescriptorPoolSize pool_sizes[2] = {
        {
            .type = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,
            .descriptorCount = ycbcr_desc_count * NUM_RING_SLOTS,
        },
        {
            .type = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE,
            .descriptorCount = 2 * NUM_RING_SLOTS,
        },
    };
    VkDescriptorPoolCreateInfo dp_info = {
        .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO,
        .maxSets = NUM_RING_SLOTS,
        .poolSizeCount = 2,
        .pPoolSizes = pool_sizes,
    };
    if (p->vk.CreateDescriptorPool(p->dev, &dp_info, NULL, &p->desc_pool) != VK_SUCCESS) {
        MP_ERR(p, "vkCreateDescriptorPool failed\n");
        goto fail;
    }

    VkDescriptorSetLayout set_layouts[NUM_RING_SLOTS];
    VkDescriptorSet sets[NUM_RING_SLOTS];
    for (int i = 0; i < NUM_RING_SLOTS; i++)
        set_layouts[i] = p->desc_layout;
    VkDescriptorSetAllocateInfo ds_alloc = {
        .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO,
        .descriptorPool = p->desc_pool,
        .descriptorSetCount = NUM_RING_SLOTS,
        .pSetLayouts = set_layouts,
    };
    if (p->vk.AllocateDescriptorSets(p->dev, &ds_alloc, sets) != VK_SUCCESS) {
        MP_ERR(p, "vkAllocateDescriptorSets failed\n");
        goto fail;
    }
    for (int i = 0; i < NUM_RING_SLOTS; i++)
        p->ring[i].desc_set = sets[i];

    VkPushConstantRange pc_range = {
        .stageFlags = VK_SHADER_STAGE_COMPUTE_BIT,
        .offset = 0,
        .size = sizeof(struct unpack_push_constants),
    };
    VkPipelineLayoutCreateInfo pl_info = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO,
        .setLayoutCount = 1,
        .pSetLayouts = &p->desc_layout,
        .pushConstantRangeCount = 1,
        .pPushConstantRanges = &pc_range,
    };
    if (p->vk.CreatePipelineLayout(p->dev, &pl_info, NULL, &p->pipe_layout) != VK_SUCCESS) {
        MP_ERR(p, "vkCreatePipelineLayout failed\n");
        goto fail;
    }

    VkComputePipelineCreateInfo pipe_info = {
        .sType = VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO,
        .stage = {
            .sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
            .stage = VK_SHADER_STAGE_COMPUTE_BIT,
            .module = p->shader,
            .pName = "main",
        },
        .layout = p->pipe_layout,
    };
    if (p->vk.CreateComputePipelines(p->dev, VK_NULL_HANDLE, 1, &pipe_info, NULL, &p->pipeline) != VK_SUCCESS) {
        MP_ERR(p, "vkCreateComputePipelines failed\n");
        goto fail;
    }

    p->cached_format = format;
    p->cached_ext_format = ext_format;
    p->cached_components = comps;
    p->cached_x_off = x_off;
    p->cached_y_off = y_off;
    p->fmt_valid = true;
    MP_VERBOSE(p, "Initialized AHB Vulkan unpack pipeline (fmt=%d, ext=0x%"PRIx64
               ", swizzle=%d/%d/%d/%d, model=%d, range=%d, chroma=%d/%d, feat=0x%x, %s)\n",
               format, ext_format,
               comps.r, comps.g, comps.b, comps.a,
               ahb_fmt->suggestedYcbcrModel, ahb_fmt->suggestedYcbcrRange,
               x_off, y_off, ahb_fmt->formatFeatures,
               p->is_10bit ? "P010" : "NV12");
    return true;

fail:
    destroy_pipeline_cache(p, o);
    return false;
}

static void destroy_out_bufs(struct ra_hwdec_mapper *mapper)
{
    struct priv *p = mapper->priv;
    struct priv_owner *o = mapper->owner->priv;

    for (int s = 0; s < NUM_OUT_SLOTS; s++) {
        struct out_buf *out = &p->out[s];
        for (int i = 0; i < 2; i++) {
            if (out->view[i]) {
                p->vk.DestroyImageView(p->dev, out->view[i], NULL);
                out->view[i] = VK_NULL_HANDLE;
            }
            if (out->ra_tex[i]) {
                ra_tex_free(mapper->ra, &out->ra_tex[i]);
                out->pl_tex[i] = NULL;
            } else if (out->pl_tex[i]) {
                pl_tex_destroy(o->gpu, &out->pl_tex[i]);
            }
            if (out->sem[i]) {
                p->vk.DestroySemaphore(p->dev, out->sem[i], NULL);
                out->sem[i] = VK_NULL_HANDLE;
            }
            out->img[i] = VK_NULL_HANDLE;
        }
        out->held = false;
    }
    mapper->tex[0] = NULL;
    mapper->tex[1] = NULL;
}

static void add_unique_qf(struct priv *p, uint32_t qf)
{
    for (uint32_t i = 0; i < p->vk_num_qfs; i++) {
        if (p->vk_qfs[i] == qf)
            return;
    }
    if (p->vk_num_qfs < MP_ARRAY_SIZE(p->vk_qfs))
        p->vk_qfs[p->vk_num_qfs++] = qf;
}

static bool recreate_direct_release_sem(struct priv *p, struct direct_slot *slot)
{
    if (slot->release_sem) {
        p->vk.DestroySemaphore(p->dev, slot->release_sem, NULL);
        slot->release_sem = VK_NULL_HANDLE;
    }
    slot->release_sem_is_timeline = false;
    slot->release_sem_val = 0;

    if (p->use_sync_fd_release) {
        VkExportSemaphoreCreateInfo export_sem_info = {
            .sType = VK_STRUCTURE_TYPE_EXPORT_SEMAPHORE_CREATE_INFO,
            .handleTypes = VK_EXTERNAL_SEMAPHORE_HANDLE_TYPE_SYNC_FD_BIT,
        };
        VkSemaphoreCreateInfo rel_sem_info = {
            .sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO,
            .pNext = &export_sem_info,
        };
        VkSemaphore sem = VK_NULL_HANDLE;
        if (p->vk.CreateSemaphore(p->dev, &rel_sem_info, NULL, &sem) == VK_SUCCESS &&
            sem != VK_NULL_HANDLE) {
            slot->release_sem = sem;
            return true;
        }
        MP_WARN(p, "Failed creating direct SYNC_FD release semaphore; using timeline fallback\n");
        p->use_sync_fd_release = false;
    }

    VkSemaphoreTypeCreateInfo tl_type = {
        .sType = VK_STRUCTURE_TYPE_SEMAPHORE_TYPE_CREATE_INFO,
        .semaphoreType = VK_SEMAPHORE_TYPE_TIMELINE,
        .initialValue = 0,
    };
    VkSemaphoreCreateInfo tl_sem_info = {
        .sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO,
        .pNext = &tl_type,
    };
    VkSemaphore tl_sem = VK_NULL_HANDLE;
    if (p->vk.CreateSemaphore(p->dev, &tl_sem_info, NULL, &tl_sem) != VK_SUCCESS ||
        tl_sem == VK_NULL_HANDLE) {
        return false;
    }
    slot->release_sem = tl_sem;
    slot->release_sem_is_timeline = true;
    return true;
}

static void cleanup_direct_slot(struct ra_hwdec_mapper *mapper, struct direct_slot *slot)
{
    struct priv *p = mapper->priv;
    struct priv_owner *o = mapper->owner->priv;

    if (slot->release_fence_fd >= 0) {
        close(slot->release_fence_fd);
        slot->release_fence_fd = -1;
    }
    if (slot->ra_tex) {
        ra_tex_free(mapper->ra, &slot->ra_tex);
        slot->pl_tex = NULL;
    } else if (slot->pl_tex) {
        pl_tex_destroy(o->gpu, &slot->pl_tex);
    }
    if (slot->vk_image) {
        p->vk.DestroyImage(p->dev, slot->vk_image, NULL);
        slot->vk_image = VK_NULL_HANDLE;
    }
    if (slot->vk_mem) {
        p->vk.FreeMemory(p->dev, slot->vk_mem, NULL);
        slot->vk_mem = VK_NULL_HANDLE;
    }
    if (slot->image) {
        o->AImage_delete(slot->image);
        slot->image = NULL;
    }
    if (slot->release_sem_dirty) {
        slot->release_sem_dirty = false;
        recreate_direct_release_sem(p, slot);
    }
    slot->held = false;
    slot->in_use = false;
    slot->retiring = false;
    slot->gpu_signaled = false;
    slot->needs_gpu_finish = false;
}

static bool direct_slot_is_done(struct priv *p, struct direct_slot *slot)
{
    if (!slot->in_use)
        return true;
    if (slot->needs_gpu_finish)
        return false;
    if (slot->gpu_signaled)
        return true;
    if (slot->release_fence_fd >= 0) {
        struct pollfd pfd = {
            .fd = slot->release_fence_fd,
            .events = POLLIN,
        };
        return poll(&pfd, 1, 0) > 0;
    }
    if (slot->release_sem_is_timeline && slot->release_sem && p->vk.GetSemaphoreCounterValue) {
        uint64_t val = 0;
        if (p->vk.GetSemaphoreCounterValue(p->dev, slot->release_sem, &val) == VK_SUCCESS &&
            val >= slot->release_sem_val)
            return true;
    }
    return false;
}

static void wait_direct_slot(struct ra_hwdec_mapper *mapper, struct direct_slot *slot)
{
    struct priv *p = mapper->priv;
    struct priv_owner *o = mapper->owner->priv;

    if (direct_slot_is_done(p, slot))
        return;

    if (!slot->needs_gpu_finish && slot->release_fence_fd >= 0) {
        if (wait_sync_fd(slot->release_fence_fd, 500)) {
            slot->gpu_signaled = true;
            return;
        }
    }

    if (!slot->needs_gpu_finish && slot->release_sem_is_timeline &&
        slot->release_sem && p->vk.WaitSemaphores) {
        VkSemaphoreWaitInfo wi = {
            .sType = VK_STRUCTURE_TYPE_SEMAPHORE_WAIT_INFO,
            .semaphoreCount = 1,
            .pSemaphores = &slot->release_sem,
            .pValues = &slot->release_sem_val,
        };
        if (p->vk.WaitSemaphores(p->dev, &wi, 500000000ULL) == VK_SUCCESS) {
            slot->gpu_signaled = true;
            return;
        }
    }

    // Drain all queued libplacebo GPU work before destroying VkImage/VkDeviceMemory.
    if (o->gpu)
        pl_gpu_finish(o->gpu);
    slot->needs_gpu_finish = false;
    slot->gpu_signaled = true;
}

static void reap_direct_slots(struct ra_hwdec_mapper *mapper)
{
    struct priv *p = mapper->priv;

    for (int i = 0; i < NUM_DIRECT_SLOTS; i++) {
        struct direct_slot *slot = &p->direct[i];
        if (!slot->retiring)
            continue;
        if (direct_slot_is_done(p, slot))
            cleanup_direct_slot(mapper, slot);
    }
}

static void retire_direct_slot(struct ra_hwdec_mapper *mapper, int idx)
{
    struct priv *p = mapper->priv;
    struct priv_owner *o = mapper->owner->priv;

    if (idx < 0 || idx >= NUM_DIRECT_SLOTS)
        return;

    struct direct_slot *slot = &p->direct[idx];
    if (!slot->in_use || slot->retiring)
        return;

    if (slot->release_fence_fd >= 0) {
        close(slot->release_fence_fd);
        slot->release_fence_fd = -1;
    }
    slot->gpu_signaled = false;
    slot->needs_gpu_finish = false;

    if (!slot->held && slot->pl_tex) {
        if (!slot->release_sem)
            recreate_direct_release_sem(p, slot);

        pl_vulkan_sem sig = {
            .sem = slot->release_sem,
            .value = slot->release_sem_is_timeline ? (slot->release_sem_val + 1) : 0,
        };
        bool held = slot->release_sem && pl_vulkan_hold_ex(o->gpu, pl_vulkan_hold_params(
            .tex = slot->pl_tex,
            .layout = VK_IMAGE_LAYOUT_GENERAL,
            .qf = p->foreign_qf,
            .semaphore = sig,
        ));
        if (held) {
            slot->held = true;
            if (slot->release_sem_is_timeline) {
                slot->release_sem_val = sig.value;
            } else {
                // Binary SYNC_FD semaphore: always export to consume/reset its signal state.
                int release_fd = -1;
                VkSemaphoreGetFdInfoKHR get_fd = {
                    .sType = VK_STRUCTURE_TYPE_SEMAPHORE_GET_FD_INFO_KHR,
                    .semaphore = slot->release_sem,
                    .handleType = VK_EXTERNAL_SEMAPHORE_HANDLE_TYPE_SYNC_FD_BIT,
                };
                if (p->vk.GetSemaphoreFdKHR &&
                    p->vk.GetSemaphoreFdKHR(p->dev, &get_fd, &release_fd) == VK_SUCCESS) {
                    if (release_fd >= 0) {
                        slot->release_fence_fd = dup(release_fd);
                        if (slot->release_fence_fd < 0)
                            slot->needs_gpu_finish = true;
                        if (slot->image && o->AImage_deleteAsync) {
                            o->AImage_deleteAsync(slot->image, release_fd);
                            slot->image = NULL;
                        } else {
                            close(release_fd);
                        }
                    } else {
                        slot->gpu_signaled = true;
                        if (slot->image) {
                            o->AImage_delete(slot->image);
                            slot->image = NULL;
                        }
                    }
                } else {
                    slot->release_sem_dirty = true;
                    slot->needs_gpu_finish = true;
                }
            }
        } else {
            slot->needs_gpu_finish = true;
        }
    } else if (!slot->pl_tex) {
        slot->gpu_signaled = true;
    }

    slot->retiring = true;
    if (direct_slot_is_done(p, slot))
        cleanup_direct_slot(mapper, slot);
}

static int mapper_init(struct ra_hwdec_mapper *mapper)
{
    struct priv *p = mapper->priv;
    struct priv_owner *o = mapper->owner->priv;

    p->log = mapper->log;
    p->owner = o;
    p->dev = o->vk->device;
    p->cur_direct = -1;
    for (int i = 0; i < NUM_DIRECT_SLOTS; i++)
        p->direct[i].release_fence_fd = -1;

    if (!load_vk_functions(o->vk, &p->vk, mapper->log))
        return -1;

    // Prefer dedicated compute queue if available, otherwise graphics queue.
    if (o->vk->queue_compute.count > 0)
        p->qf = o->vk->queue_compute.index;
    else
        p->qf = o->vk->queue_graphics.index;
    p->vk.GetDeviceQueue(p->dev, p->qf, 0, &p->queue);

    if (o->vk->queue_graphics.count > 0)
        add_unique_qf(p, o->vk->queue_graphics.index);
    if (o->vk->queue_compute.count > 0)
        add_unique_qf(p, o->vk->queue_compute.index);
    if (o->vk->queue_transfer.count > 0)
        add_unique_qf(p, o->vk->queue_transfer.index);

    p->foreign_qf = vk_has_extension(o->vk, VK_EXT_QUEUE_FAMILY_FOREIGN_EXTENSION_NAME)
        ? VK_QUEUE_FAMILY_FOREIGN_EXT
        : VK_QUEUE_FAMILY_EXTERNAL;

    p->use_sync_fd_release = o->AImage_deleteAsync && p->vk.GetSemaphoreFdKHR &&
        vk_has_extension(o->vk, VK_KHR_EXTERNAL_SEMAPHORE_FD_EXTENSION_NAME);
    // Keep only in-flight ring slots imported in Vulkan instead of caching the
    // entire MediaCodec AHardwareBuffer pool, which otherwise inflates KGSL
    // EGL mtrack / graphics PSS by ~250-280 MB on 4K10 streams.
    p->use_ahb_cache = false;

    bool want_10bit = mapper->src_params.hw_subfmt == IMGFMT_P010;
    p->dst_w = mapper->src_params.w;
    p->dst_h = mapper->src_params.h;
    if (p->dst_w <= 0 || p->dst_h <= 0)
        return -1;

    const char *force_compute = getenv("RODEL_MPV_VK_FORCE_COMPUTE");
    bool want_direct = !o->direct_disabled && !(force_compute && force_compute[0] == '1');
    pl_fmt direct_fmt = NULL;
    if (want_direct) {
        if (want_10bit) {
            direct_fmt = pl_find_named_fmt(o->gpu, "rgba16");
            if (!direct_fmt || !(direct_fmt->caps & PL_FMT_CAP_SAMPLEABLE))
                direct_fmt = pl_find_named_fmt(o->gpu, "rgba16f");
        }
        if (!direct_fmt || !(direct_fmt->caps & PL_FMT_CAP_SAMPLEABLE))
            direct_fmt = pl_find_named_fmt(o->gpu, "rgba8");
    }

    if (want_direct && direct_fmt && (direct_fmt->caps & PL_FMT_CAP_SAMPLEABLE)) {
        VkSemaphoreCreateInfo bin_sem_info = {
            .sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO,
        };
        bool direct_ok = true;
        for (int i = 0; i < NUM_DIRECT_SLOTS; i++) {
            VkSemaphore acq_sem = VK_NULL_HANDLE;
            if (p->vk.CreateSemaphore(p->dev, &bin_sem_info, NULL, &acq_sem) != VK_SUCCESS ||
                acq_sem == VK_NULL_HANDLE) {
                direct_ok = false;
                break;
            }
            p->direct[i].acquire_sem = acq_sem;
            if (!recreate_direct_release_sem(p, &p->direct[i])) {
                direct_ok = false;
                break;
            }
        }
        if (direct_ok && !p->use_sync_fd_release) {
            // Keep semaphore mode uniform across all slots if SYNC_FD fell back mid-loop.
            for (int i = 0; i < NUM_DIRECT_SLOTS; i++) {
                if (!p->direct[i].release_sem_is_timeline &&
                    !recreate_direct_release_sem(p, &p->direct[i])) {
                    direct_ok = false;
                    break;
                }
            }
        }

        if (direct_ok) {
            p->use_direct = true;
            p->direct_sample_fmt = direct_fmt;
            p->is_10bit = want_10bit;

            mapper->dst_params = mapper->src_params;
            mapper->dst_params.imgfmt = p->is_10bit ? IMGFMT_VYU10 : IMGFMT_VYU8;
            mapper->dst_params.hw_subfmt = 0;
            mapper->dst_params.repr.bits = p->is_10bit
                ? (struct pl_bit_encoding) { .sample_depth = 10, .color_depth = 10, .bit_shift = 0 }
                : (struct pl_bit_encoding) { .sample_depth = 8, .color_depth = 8, .bit_shift = 0 };

            mp_mutex_lock(&o->cb_lock);
            o->image_available = false;
            o->removed_ahb_count = 0;
            o->removed_ahb_overflow = false;
            mp_mutex_unlock(&o->cb_lock);

            AImageReader_ImageListener listener = {
                .context = o,
                .onImageAvailable = image_callback,
            };
            o->AImageReader_setImageListener(o->reader, &listener);
            o->listener_set = true;

            MP_VERBOSE(p, "aimagereader-vk mapper ready (direct YCbCr %dx%d %s, fmt=%s, qfs=%u, sync_fd=%d)\n",
                       p->dst_w, p->dst_h, p->is_10bit ? "VYU10" : "VYU8",
                       p->direct_sample_fmt->name, p->vk_num_qfs, (int)p->use_sync_fd_release);
            return 0;
        }

        MP_WARN(p, "Direct YCbCr semaphore initialization failed; falling back to compute unpack\n");
        for (int i = 0; i < NUM_DIRECT_SLOTS; i++) {
            if (p->direct[i].acquire_sem) {
                p->vk.DestroySemaphore(p->dev, p->direct[i].acquire_sem, NULL);
                p->direct[i].acquire_sem = VK_NULL_HANDLE;
            }
            if (p->direct[i].release_sem) {
                p->vk.DestroySemaphore(p->dev, p->direct[i].release_sem, NULL);
                p->direct[i].release_sem = VK_NULL_HANDLE;
            }
            p->direct[i].release_sem_is_timeline = false;
            p->direct[i].release_sem_val = 0;
        }
        o->direct_disabled = true;
    }

    const enum pl_fmt_caps req_caps = PL_FMT_CAP_SAMPLEABLE | PL_FMT_CAP_STORABLE;
    pl_fmt fmt_y = pl_find_named_fmt(o->gpu, want_10bit ? "r16" : "r8");
    pl_fmt fmt_uv = pl_find_named_fmt(o->gpu, want_10bit ? "rg16" : "rg8");
    if (want_10bit &&
        (!fmt_y || (fmt_y->caps & req_caps) != req_caps ||
         !fmt_uv || (fmt_uv->caps & req_caps) != req_caps)) {
        MP_WARN(p, "GPU lacks storable r16/rg16, falling back to 8-bit NV12\n");
        want_10bit = false;
        fmt_y = pl_find_named_fmt(o->gpu, "r8");
        fmt_uv = pl_find_named_fmt(o->gpu, "rg8");
    }
    if (!fmt_y || (fmt_y->caps & req_caps) != req_caps ||
        !fmt_uv || (fmt_uv->caps & req_caps) != req_caps) {
        MP_ERR(p, "GPU lacks required sampleable+storable NV12/P010 plane formats\n");
        return -1;
    }

    p->is_10bit = want_10bit;

    mapper->dst_params = mapper->src_params;
    mapper->dst_params.imgfmt = p->is_10bit ? IMGFMT_P010 : IMGFMT_NV12;
    mapper->dst_params.hw_subfmt = 0;
    mapper->dst_params.repr.bits = p->is_10bit
        ? (struct pl_bit_encoding) { .sample_depth = 16, .color_depth = 10, .bit_shift = 6 }
        : (struct pl_bit_encoding) { .sample_depth = 8, .color_depth = 8, .bit_shift = 0 };

    const uint32_t *spv = p->is_10bit ? unpack_p010_spv : unpack_nv12_spv;
    size_t spv_size = p->is_10bit ? sizeof(unpack_p010_spv) : sizeof(unpack_nv12_spv);
    VkShaderModuleCreateInfo sm_info = {
        .sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO,
        .codeSize = spv_size,
        .pCode = spv,
    };
    if (p->vk.CreateShaderModule(p->dev, &sm_info, NULL, &p->shader) != VK_SUCCESS) {
        MP_ERR(p, "vkCreateShaderModule failed\n");
        return -1;
    }

    VkCommandPoolCreateInfo cp_info = {
        .sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO,
        .flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT,
        .queueFamilyIndex = p->qf,
    };
    if (p->vk.CreateCommandPool(p->dev, &cp_info, NULL, &p->cmd_pool) != VK_SUCCESS) {
        MP_ERR(p, "vkCreateCommandPool failed\n");
        return -1;
    }

    VkCommandBuffer cmds[NUM_RING_SLOTS];
    VkCommandBufferAllocateInfo cb_alloc = {
        .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO,
        .commandPool = p->cmd_pool,
        .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY,
        .commandBufferCount = NUM_RING_SLOTS,
    };
    if (p->vk.AllocateCommandBuffers(p->dev, &cb_alloc, cmds) != VK_SUCCESS) {
        MP_ERR(p, "vkAllocateCommandBuffers failed\n");
        return -1;
    }

    VkFenceCreateInfo fence_info = {
        .sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO,
        .flags = VK_FENCE_CREATE_SIGNALED_BIT,
    };
    VkSemaphoreCreateInfo bin_sem_info = {
        .sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO,
    };
    VkExportSemaphoreCreateInfo export_sem_info = {
        .sType = VK_STRUCTURE_TYPE_EXPORT_SEMAPHORE_CREATE_INFO,
        .handleTypes = VK_EXTERNAL_SEMAPHORE_HANDLE_TYPE_SYNC_FD_BIT,
    };
    VkSemaphoreCreateInfo rel_sem_info = {
        .sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO,
        .pNext = &export_sem_info,
    };

    for (int i = 0; i < NUM_RING_SLOTS; i++) {
        p->ring[i].cmd = cmds[i];
        if (p->vk.CreateFence(p->dev, &fence_info, NULL, &p->ring[i].fence) != VK_SUCCESS)
            return -1;
        if (p->vk.CreateSemaphore(p->dev, &bin_sem_info, NULL, &p->ring[i].acquire_sem) != VK_SUCCESS)
            return -1;
        if (p->use_sync_fd_release) {
            if (p->vk.CreateSemaphore(p->dev, &rel_sem_info, NULL, &p->ring[i].release_sem) != VK_SUCCESS) {
                MP_WARN(p, "Failed creating SYNC_FD export semaphore, using fence fallback\n");
                p->use_sync_fd_release = false;
            }
        }
    }

    int plane_w[2] = { p->dst_w, (p->dst_w + 1) >> 1 };
    int plane_h[2] = { p->dst_h, (p->dst_h + 1) >> 1 };
    pl_fmt plane_fmt[2] = { fmt_y, fmt_uv };
    VkFormat vk_plane_fmt[2] = {
        p->is_10bit ? VK_FORMAT_R16_UNORM : VK_FORMAT_R8_UNORM,
        p->is_10bit ? VK_FORMAT_R16G16_UNORM : VK_FORMAT_R8G8_UNORM,
    };

    VkSemaphoreTypeCreateInfo tl_type = {
        .sType = VK_STRUCTURE_TYPE_SEMAPHORE_TYPE_CREATE_INFO,
        .semaphoreType = VK_SEMAPHORE_TYPE_TIMELINE,
        .initialValue = 0,
    };
    VkSemaphoreCreateInfo tl_sem_info = {
        .sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO,
        .pNext = &tl_type,
    };

    for (int s = 0; s < NUM_OUT_SLOTS; s++) {
        struct out_buf *out = &p->out[s];
        for (int i = 0; i < 2; i++) {
            out->pl_tex[i] = pl_tex_create(o->gpu, pl_tex_params(
                .w = plane_w[i],
                .h = plane_h[i],
                .format = plane_fmt[i],
                .sampleable = true,
                .storable = true,
            ));
            if (!out->pl_tex[i])
                return -1;

            out->ra_tex[i] = talloc_ptrtype(NULL, out->ra_tex[i]);
            if (!mppl_wrap_tex(mapper->ra, out->pl_tex[i], out->ra_tex[i])) {
                talloc_free(out->ra_tex[i]);
                out->ra_tex[i] = NULL;
                return -1;
            }

            VkFormat unwrapped_fmt = VK_FORMAT_UNDEFINED;
            out->img[i] = pl_vulkan_unwrap(o->gpu, out->pl_tex[i], &unwrapped_fmt, NULL);
            if (!out->img[i])
                return -1;

            VkImageViewCreateInfo iv_info = {
                .sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO,
                .image = out->img[i],
                .viewType = VK_IMAGE_VIEW_TYPE_2D,
                .format = unwrapped_fmt ? unwrapped_fmt : vk_plane_fmt[i],
                .subresourceRange = {
                    .aspectMask = VK_IMAGE_ASPECT_COLOR_BIT,
                    .baseMipLevel = 0,
                    .levelCount = 1,
                    .baseArrayLayer = 0,
                    .layerCount = 1,
                },
            };
            if (p->vk.CreateImageView(p->dev, &iv_info, NULL, &out->view[i]) != VK_SUCCESS)
                return -1;

            if (p->vk.CreateSemaphore(p->dev, &tl_sem_info, NULL, &out->sem[i]) != VK_SUCCESS)
                return -1;
            out->sem_val[i] = 0;
            out->layout[i] = VK_IMAGE_LAYOUT_UNDEFINED;
        }
        out->held = false;
    }

    mp_mutex_lock(&o->cb_lock);
    o->image_available = false;
    o->removed_ahb_count = 0;
    o->removed_ahb_overflow = false;
    mp_mutex_unlock(&o->cb_lock);

    AImageReader_ImageListener listener = {
        .context = o,
        .onImageAvailable = image_callback,
    };
    o->AImageReader_setImageListener(o->reader, &listener);
    o->listener_set = true;

    if (p->use_ahb_cache) {
        AImageReader_BufferRemovedListener removed_listener = {
            .context = o,
            .onBufferRemoved = buffer_removed_callback,
        };
        if (o->AImageReader_setBufferRemovedListener(o->reader, &removed_listener) == AMEDIA_OK) {
            o->buffer_removed_listener_set = true;
        } else {
            MP_WARN(p, "Failed registering AImageReader buffer-removed listener; disabling AHB cache\n");
            p->use_ahb_cache = false;
        }
    }

    MP_VERBOSE(p, "aimagereader-vk mapper ready (%dx%d %s, qf=%u, sync_fd=%d, ahb_cache=%d)\n",
               p->dst_w, p->dst_h, p->is_10bit ? "P010" : "NV12",
               p->qf, (int)p->use_sync_fd_release, (int)p->use_ahb_cache);
    return 0;
}

static void mapper_uninit(struct ra_hwdec_mapper *mapper)
{
    struct priv *p = mapper->priv;
    struct priv_owner *o = mapper->owner->priv;

    if (p->use_ahb_cache && (p->ahb_cache_hits || p->ahb_cache_misses)) {
        MP_VERBOSE(p, "aimagereader-vk AHB cache stats: hits=%" PRIu64 " misses=%" PRIu64 "\n",
                   p->ahb_cache_hits, p->ahb_cache_misses);
    }

    if (o->buffer_removed_listener_set && o->reader && o->AImageReader_setBufferRemovedListener) {
        o->AImageReader_setBufferRemovedListener(o->reader, NULL);
        o->buffer_removed_listener_set = false;
    }

    if (o->listener_set && o->reader && o->AImageReader_setImageListener) {
        o->AImageReader_setImageListener(o->reader, NULL);
        o->listener_set = false;
    }

    if (o->reader && o->AImageReader_acquireLatestImage && o->AImage_delete) {
        AImage *stale = NULL;
        if (o->AImageReader_acquireLatestImage(o->reader, &stale) == AMEDIA_OK && stale)
            o->AImage_delete(stale);
    }

    if (o->cb_sync_inited) {
        mp_mutex_lock(&o->cb_lock);
        o->image_available = false;
        o->removed_ahb_count = 0;
        o->removed_ahb_overflow = false;
        mp_mutex_unlock(&o->cb_lock);
    }

    if (p->use_direct) {
        if (p->cur_direct >= 0) {
            retire_direct_slot(mapper, p->cur_direct);
            p->cur_direct = -1;
        }
        if (o->gpu)
            pl_gpu_finish(o->gpu);
        for (int i = 0; i < NUM_DIRECT_SLOTS; i++) {
            cleanup_direct_slot(mapper, &p->direct[i]);
            if (p->dev && p->direct[i].acquire_sem) {
                p->vk.DestroySemaphore(p->dev, p->direct[i].acquire_sem, NULL);
                p->direct[i].acquire_sem = VK_NULL_HANDLE;
            }
            if (p->dev && p->direct[i].release_sem) {
                p->vk.DestroySemaphore(p->dev, p->direct[i].release_sem, NULL);
                p->direct[i].release_sem = VK_NULL_HANDLE;
            }
        }
        mapper->tex[0] = NULL;
        mapper->tex[1] = NULL;
        return;
    }

    bool gpu_idle = true;
    if (p->dev && p->vk.WaitForFences) {
        VkResult drain_res = wait_all_slots(p, o);
        if (drain_res != VK_SUCCESS && !p->device_lost && p->vk.DeviceWaitIdle)
            drain_res = p->vk.DeviceWaitIdle(p->dev);
        gpu_idle = (drain_res == VK_SUCCESS || drain_res == VK_ERROR_DEVICE_LOST || p->device_lost);
        if (gpu_idle) {
            for (int i = 0; i < NUM_RING_SLOTS; i++) {
                if (p->ring[i].in_use)
                    cleanup_slot_src(p, o, &p->ring[i]);
            }
        } else {
            MP_ERR(p, "GPU slots did not settle on uninit (%d); leaking busy Vulkan handles to avoid UAF\n",
                   drain_res);
        }
    }

    if (o->gpu)
        pl_gpu_finish(o->gpu);

    if (p->dev && gpu_idle) {
        destroy_out_bufs(mapper);
        destroy_pipeline_cache(p, o);

        for (int i = 0; i < NUM_RING_SLOTS; i++) {
            if (p->ring[i].fence) {
                p->vk.DestroyFence(p->dev, p->ring[i].fence, NULL);
                p->ring[i].fence = VK_NULL_HANDLE;
            }
            if (p->ring[i].acquire_sem) {
                p->vk.DestroySemaphore(p->dev, p->ring[i].acquire_sem, NULL);
                p->ring[i].acquire_sem = VK_NULL_HANDLE;
            }
            if (p->ring[i].release_sem) {
                p->vk.DestroySemaphore(p->dev, p->ring[i].release_sem, NULL);
                p->ring[i].release_sem = VK_NULL_HANDLE;
            }
        }
        if (p->cmd_pool) {
            p->vk.DestroyCommandPool(p->dev, p->cmd_pool, NULL);
            p->cmd_pool = VK_NULL_HANDLE;
        }
        if (p->shader) {
            p->vk.DestroyShaderModule(p->dev, p->shader, NULL);
            p->shader = VK_NULL_HANDLE;
        }
    }
}

static int mapper_begin_access(struct ra_hwdec_mapper *mapper)
{
    struct priv *p = mapper->priv;
    struct priv_owner *o = mapper->owner->priv;

    if (p->use_direct) {
        if (p->cur_direct < 0 || !p->direct[p->cur_direct].in_use)
            return -1;
        p->accessed = true;
        return 0;
    }

    if (!p->has_mapped)
        return -1;

    struct out_buf *out = &p->out[p->cur_out];
    if (out->held) {
        for (int i = 0; i < 2; i++) {
            pl_vulkan_release_ex(o->gpu, pl_vulkan_release_params(
                .tex = out->pl_tex[i],
                .layout = out->layout[i],
                .qf = VK_QUEUE_FAMILY_IGNORED,
                .semaphore = (pl_vulkan_sem) {
                    .sem = out->sem[i],
                    .value = out->sem_val[i],
                },
            ));
        }
        out->held = false;
    }

    p->accessed = true;
    return 0;
}

static void mapper_end_access(struct ra_hwdec_mapper *mapper)
{
    struct priv *p = mapper->priv;
    struct priv_owner *o = mapper->owner->priv;

    p->accessed = false;
    if (p->use_direct) {
        reap_direct_slots(mapper);
        return;
    }
    reap_completed_slots(p, o);
}

static void mapper_unmap(struct ra_hwdec_mapper *mapper)
{
    struct priv *p = mapper->priv;
    struct priv_owner *o = mapper->owner->priv;

    if (p->use_direct) {
        p->accessed = false;
        if (p->cur_direct >= 0) {
            retire_direct_slot(mapper, p->cur_direct);
            p->cur_direct = -1;
        }
        mapper->tex[0] = NULL;
        mapper->tex[1] = NULL;
        reap_direct_slots(mapper);
        return;
    }

    mapper_end_access(mapper);
    reap_completed_slots(p, o);
}

static void ensure_direct_slot_headroom(struct ra_hwdec_mapper *mapper)
{
    struct priv *p = mapper->priv;

    reap_direct_slots(mapper);

    for (int i = 0; i < NUM_DIRECT_SLOTS; i++) {
        if (!p->direct[i].in_use)
            return;
    }

    // All direct slots are still in use, which would saturate AImageReader
    // (max_images == NUM_DIRECT_SLOTS) before acquireLatestImageAsync() runs.
    // Reclaim the oldest non-current slot up front so the reader has headroom.
    int oldest_idx = -1;
    for (int i = 0; i < NUM_DIRECT_SLOTS; i++) {
        if (i == p->cur_direct)
            continue;
        if (oldest_idx < 0 || p->direct[i].seq < p->direct[oldest_idx].seq)
            oldest_idx = i;
    }
    if (oldest_idx < 0)
        oldest_idx = 0;

    struct direct_slot *slot = &p->direct[oldest_idx];
    if (!slot->retiring)
        retire_direct_slot(mapper, oldest_idx);
    if (slot->in_use)
        wait_direct_slot(mapper, slot);
    cleanup_direct_slot(mapper, slot);
}

static struct direct_slot *acquire_free_direct_slot(struct ra_hwdec_mapper *mapper, int *out_idx)
{
    struct priv *p = mapper->priv;
    struct priv_owner *o = mapper->owner->priv;

    reap_direct_slots(mapper);

    for (int i = 0; i < NUM_DIRECT_SLOTS; i++) {
        int idx = (p->direct_pos + i) % NUM_DIRECT_SLOTS;
        if (!p->direct[idx].in_use) {
            if (out_idx)
                *out_idx = idx;
            return &p->direct[idx];
        }
    }

    int oldest_idx = 0;
    for (int i = 1; i < NUM_DIRECT_SLOTS; i++) {
        if (p->direct[i].seq < p->direct[oldest_idx].seq)
            oldest_idx = i;
    }
    struct direct_slot *slot = &p->direct[oldest_idx];
    if (!slot->retiring)
        retire_direct_slot(mapper, oldest_idx);
    if (slot->in_use)
        wait_direct_slot(mapper, slot);
    cleanup_direct_slot(mapper, slot);
    if (out_idx)
        *out_idx = oldest_idx;
    return slot;
}

static int mapper_map_direct(struct ra_hwdec_mapper *mapper, AImage *image,
                             int acquire_fd, AHardwareBuffer *hwbuf,
                             const AHardwareBuffer_Desc *ahb_desc,
                             int32_t crop_x, int32_t crop_y)
{
    struct priv *p = mapper->priv;
    struct priv_owner *o = mapper->owner->priv;

    if (crop_x != 0 || crop_y != 0) {
        MP_WARN(p, "AImage crop origin (%d,%d) is non-zero; switching from direct YCbCr to compute unpack\n",
                crop_x, crop_y);
        o->direct_disabled = true;
        mapper->needs_reinit = true;
        if (acquire_fd >= 0)
            close(acquire_fd);
        if (image)
            o->AImage_delete(image);
        return -1;
    }

    if (p->cur_direct >= 0) {
        retire_direct_slot(mapper, p->cur_direct);
        p->cur_direct = -1;
        mapper->tex[0] = NULL;
    }

    int chosen_idx = 0;
    struct direct_slot *slot = acquire_free_direct_slot(mapper, &chosen_idx);
    p->direct_pos = (chosen_idx + 1) % NUM_DIRECT_SLOTS;

    VkAndroidHardwareBufferFormatPropertiesANDROID ahb_fmt = {
        .sType = VK_STRUCTURE_TYPE_ANDROID_HARDWARE_BUFFER_FORMAT_PROPERTIES_ANDROID,
    };
    VkAndroidHardwareBufferPropertiesANDROID ahb_props = {
        .sType = VK_STRUCTURE_TYPE_ANDROID_HARDWARE_BUFFER_PROPERTIES_ANDROID,
        .pNext = &ahb_fmt,
    };
    if (p->vk.GetAndroidHardwareBufferPropertiesANDROID(p->dev, hwbuf, &ahb_props) != VK_SUCCESS ||
        !ahb_props.memoryTypeBits) {
        MP_ERR(p, "vkGetAndroidHardwareBufferPropertiesANDROID failed (direct)\n");
        goto fail;
    }

    VkExternalFormatANDROID img_ext_fmt = {
        .sType = VK_STRUCTURE_TYPE_EXTERNAL_FORMAT_ANDROID,
        .externalFormat = ahb_fmt.externalFormat,
    };
    VkExternalMemoryImageCreateInfo ext_mem_img = {
        .sType = VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_IMAGE_CREATE_INFO,
        .pNext = (ahb_fmt.format == VK_FORMAT_UNDEFINED) ? &img_ext_fmt : NULL,
        .handleTypes = VK_EXTERNAL_MEMORY_HANDLE_TYPE_ANDROID_HARDWARE_BUFFER_BIT_ANDROID,
    };
    VkImageCreateInfo img_info = {
        .sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO,
        .pNext = &ext_mem_img,
        .imageType = VK_IMAGE_TYPE_2D,
        .format = ahb_fmt.format,
        .extent = { ahb_desc->width, ahb_desc->height, 1 },
        .mipLevels = 1,
        .arrayLayers = 1,
        .samples = VK_SAMPLE_COUNT_1_BIT,
        .tiling = VK_IMAGE_TILING_OPTIMAL,
        .usage = VK_IMAGE_USAGE_SAMPLED_BIT,
        .sharingMode = (p->vk_num_qfs > 1) ? VK_SHARING_MODE_CONCURRENT : VK_SHARING_MODE_EXCLUSIVE,
        .queueFamilyIndexCount = (p->vk_num_qfs > 1) ? p->vk_num_qfs : 0,
        .pQueueFamilyIndices = (p->vk_num_qfs > 1) ? p->vk_qfs : NULL,
        .initialLayout = VK_IMAGE_LAYOUT_UNDEFINED,
    };
    if (p->vk.CreateImage(p->dev, &img_info, NULL, &slot->vk_image) != VK_SUCCESS) {
        MP_ERR(p, "vkCreateImage for direct AHB failed\n");
        goto fail;
    }

    VkImportAndroidHardwareBufferInfoANDROID import_ahb = {
        .sType = VK_STRUCTURE_TYPE_IMPORT_ANDROID_HARDWARE_BUFFER_INFO_ANDROID,
        .buffer = hwbuf,
    };
    VkMemoryDedicatedAllocateInfo ded_alloc = {
        .sType = VK_STRUCTURE_TYPE_MEMORY_DEDICATED_ALLOCATE_INFO,
        .pNext = &import_ahb,
        .image = slot->vk_image,
    };
    VkMemoryAllocateInfo mem_alloc = {
        .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
        .pNext = &ded_alloc,
        .allocationSize = ahb_props.allocationSize,
        .memoryTypeIndex = (uint32_t)__builtin_ctz(ahb_props.memoryTypeBits),
    };
    if (p->vk.AllocateMemory(p->dev, &mem_alloc, NULL, &slot->vk_mem) != VK_SUCCESS) {
        MP_ERR(p, "vkAllocateMemory for direct AHB failed\n");
        goto fail;
    }
    if (p->vk.BindImageMemory(p->dev, slot->vk_image, slot->vk_mem, 0) != VK_SUCCESS) {
        MP_ERR(p, "vkBindImageMemory for direct AHB failed\n");
        goto fail;
    }

    bool has_cosited = (ahb_fmt.formatFeatures & VK_FORMAT_FEATURE_COSITED_CHROMA_SAMPLES_BIT) != 0;
    bool has_midpoint = (ahb_fmt.formatFeatures & VK_FORMAT_FEATURE_MIDPOINT_CHROMA_SAMPLES_BIT) != 0;
    VkChromaLocation x_off = ahb_fmt.suggestedXChromaOffset;
    VkChromaLocation y_off = ahb_fmt.suggestedYChromaOffset;
    if (!has_cosited && has_midpoint) {
        x_off = VK_CHROMA_LOCATION_MIDPOINT;
        y_off = VK_CHROMA_LOCATION_MIDPOINT;
    } else if (has_cosited && !has_midpoint) {
        x_off = VK_CHROMA_LOCATION_COSITED_EVEN;
        y_off = VK_CHROMA_LOCATION_COSITED_EVEN;
    }

    bool can_linear = (ahb_fmt.formatFeatures & VK_FORMAT_FEATURE_SAMPLED_IMAGE_FILTER_LINEAR_BIT) != 0;
    bool can_chroma_linear =
        (ahb_fmt.formatFeatures & VK_FORMAT_FEATURE_SAMPLED_IMAGE_YCBCR_CONVERSION_LINEAR_FILTER_BIT) != 0;
    bool can_separate_filter =
        (ahb_fmt.formatFeatures & VK_FORMAT_FEATURE_SAMPLED_IMAGE_YCBCR_CONVERSION_SEPARATE_RECONSTRUCTION_FILTER_BIT) != 0;
    VkFilter chroma_filter = can_chroma_linear ? VK_FILTER_LINEAR : VK_FILTER_NEAREST;
    VkFilter sample_filter = can_separate_filter
        ? (can_linear ? VK_FILTER_LINEAR : VK_FILTER_NEAREST)
        : chroma_filter;

    struct pl_vulkan_ycbcr_params ycbcr = {
        .external_format = (ahb_fmt.format == VK_FORMAT_UNDEFINED) ? ahb_fmt.externalFormat : 0,
        .ycbcr_model = VK_SAMPLER_YCBCR_MODEL_CONVERSION_RGB_IDENTITY,
        .ycbcr_range = VK_SAMPLER_YCBCR_RANGE_ITU_FULL,
        .components = ahb_fmt.samplerYcbcrConversionComponents,
        .x_chroma_offset = x_off,
        .y_chroma_offset = y_off,
        .chroma_filter = chroma_filter,
        .mag_filter = sample_filter,
        .min_filter = sample_filter,
        .force_explicit_reconstruction = false,
    };

    slot->pl_tex = pl_vulkan_wrap(o->gpu, pl_vulkan_wrap_params(
        .image = slot->vk_image,
        .width = ahb_desc->width,
        .height = ahb_desc->height,
        .format = ahb_fmt.format,
        .usage = VK_IMAGE_USAGE_SAMPLED_BIT,
        .sample_format = p->direct_sample_fmt,
        .ycbcr = &ycbcr,
    ));
    if (!slot->pl_tex) {
        MP_ERR(p, "pl_vulkan_wrap failed for direct AHB (fmt=%d, ext=0x%"PRIx64"); falling back to compute unpack\n",
               ahb_fmt.format, ahb_fmt.externalFormat);
        o->direct_disabled = true;
        mapper->needs_reinit = true;
        goto fail;
    }

    slot->ra_tex = talloc_ptrtype(NULL, slot->ra_tex);
    if (!mppl_wrap_tex(mapper->ra, slot->pl_tex, slot->ra_tex)) {
        talloc_free(slot->ra_tex);
        slot->ra_tex = NULL;
        goto fail;
    }

    pl_vulkan_sem wait_sem = {0};
    if (acquire_fd >= 0) {
        bool imported = false;
        if (p->vk.ImportSemaphoreFdKHR) {
            VkImportSemaphoreFdInfoKHR imp = {
                .sType = VK_STRUCTURE_TYPE_IMPORT_SEMAPHORE_FD_INFO_KHR,
                .semaphore = slot->acquire_sem,
                .flags = VK_SEMAPHORE_IMPORT_TEMPORARY_BIT,
                .handleType = VK_EXTERNAL_SEMAPHORE_HANDLE_TYPE_SYNC_FD_BIT,
                .fd = acquire_fd,
            };
            if (p->vk.ImportSemaphoreFdKHR(p->dev, &imp) == VK_SUCCESS) {
                acquire_fd = -1;
                wait_sem.sem = slot->acquire_sem;
                imported = true;
            }
        }
        if (!imported) {
            bool ready = wait_sync_fd(acquire_fd, 500);
            close(acquire_fd);
            acquire_fd = -1;
            if (!ready) {
                MP_ERR(p, "Timed out waiting on AImageReader acquire sync_fd (direct)\n");
                goto fail;
            }
        }
    }

    pl_vulkan_release_ex(o->gpu, pl_vulkan_release_params(
        .tex = slot->pl_tex,
        .layout = VK_IMAGE_LAYOUT_GENERAL,
        .qf = p->foreign_qf,
        .semaphore = wait_sem,
    ));

    slot->image = image;
    slot->held = false;
    slot->in_use = true;
    slot->retiring = false;
    slot->seq = ++p->direct_seq;

    p->cur_direct = chosen_idx;
    p->has_mapped = true;
    mapper->tex[0] = slot->ra_tex;
    mapper->tex[1] = NULL;
    return 0;

fail:
    if (acquire_fd >= 0)
        close(acquire_fd);
    cleanup_direct_slot(mapper, slot);
    if (image)
        o->AImage_delete(image);
    return -1;
}

static int mapper_map(struct ra_hwdec_mapper *mapper)
{
    struct priv *p = mapper->priv;
    struct priv_owner *o = mapper->owner->priv;

    if (p->use_direct)
        ensure_direct_slot_headroom(mapper);
    else
        reap_completed_slots(p, o);

    if (p->device_lost)
        return -1;

    if (mapper->src->imgfmt != IMGFMT_MEDIACODEC)
        return -1;

    mp_mutex_lock(&o->cb_lock);
    o->image_available = false;
    mp_mutex_unlock(&o->cb_lock);

    {
        AVMediaCodecBuffer *buffer = (AVMediaCodecBuffer *)mapper->src->planes[3];
        int err = av_mediacodec_release_buffer(buffer, 1);
        if (err != 0) {
            char errstr[80];
            av_strerror(err, errstr, sizeof(errstr));
            MP_ERR(p, "Failed to render MediaCodec buffer: %s\n", errstr);
            return (err == AVERROR(ENOENT) && mapper->tex[0] != NULL) ? 0 : -1;
        }
    }

    bool image_available = false;
    mp_mutex_lock(&o->cb_lock);
    if (!o->image_available)
        mp_cond_timedwait(&o->cb_cond, &o->cb_lock, MP_TIME_MS_TO_NS(100));
    image_available = o->image_available;
    mp_mutex_unlock(&o->cb_lock);
    if (!image_available)
        MP_WARN(p, "Waiting for AImageReader frame timed out!\n");

    AImage *image = NULL;
    int acquire_fd = -1;
    media_status_t status;
    if (o->AImageReader_acquireLatestImageAsync) {
        status = o->AImageReader_acquireLatestImageAsync(o->reader, &image, &acquire_fd);
    } else {
        status = o->AImageReader_acquireLatestImage(o->reader, &image);
    }
    if (status != AMEDIA_OK) {
        MP_ERR(p, "acquireLatestImage failed: %d\n", status);
        return (status == AMEDIA_IMGREADER_NO_BUFFER_AVAILABLE && !image_available &&
                mapper->tex[0] != NULL)
            ? 0 : -1;
    }
    mp_assert(image);

    AHardwareBuffer *hwbuf = NULL;
    status = o->AImage_getHardwareBuffer(image, &hwbuf);
    if (status != AMEDIA_OK || !hwbuf) {
        MP_ERR(p, "AImage_getHardwareBuffer failed: %d\n", status);
        if (acquire_fd >= 0)
            close(acquire_fd);
        o->AImage_delete(image);
        return -1;
    }

    AHardwareBuffer_Desc ahb_desc;
    o->AHardwareBuffer_describe(hwbuf, &ahb_desc);
    if (ahb_desc.width == 0 || ahb_desc.height == 0) {
        if (acquire_fd >= 0)
            close(acquire_fd);
        o->AImage_delete(image);
        return -1;
    }

    int32_t crop_x = 0;
    int32_t crop_y = 0;
    if (o->AImage_getCropRect) {
        AImageCropRect crop = {0};
        if (o->AImage_getCropRect(image, &crop) == AMEDIA_OK &&
            crop.left >= 0 && crop.top >= 0 &&
            crop.left + p->dst_w <= (int32_t)ahb_desc.width &&
            crop.top + p->dst_h <= (int32_t)ahb_desc.height) {
            crop_x = crop.left;
            crop_y = crop.top;
        }
    }

    if (p->use_direct)
        return mapper_map_direct(mapper, image, acquire_fd, hwbuf, &ahb_desc, crop_x, crop_y);

    struct ahb_cache_entry *cached_ahb = NULL;
    uint64_t ahb_id = 0;
    bool have_ahb_id = false;
    if (p->use_ahb_cache) {
        drain_removed_ahbs(p, o);
        if (o->AHardwareBuffer_getId(hwbuf, &ahb_id) == 0 && ahb_id != 0) {
            have_ahb_id = true;
            if (p->fmt_valid)
                cached_ahb = find_ahb_cache_entry(p, ahb_id, ahb_desc.width, ahb_desc.height);
        }
    }

    VkAndroidHardwareBufferFormatPropertiesANDROID ahb_fmt = {
        .sType = VK_STRUCTURE_TYPE_ANDROID_HARDWARE_BUFFER_FORMAT_PROPERTIES_ANDROID,
    };
    VkAndroidHardwareBufferPropertiesANDROID ahb_props = {
        .sType = VK_STRUCTURE_TYPE_ANDROID_HARDWARE_BUFFER_PROPERTIES_ANDROID,
        .pNext = &ahb_fmt,
    };
    if (!cached_ahb) {
        if (p->vk.GetAndroidHardwareBufferPropertiesANDROID(p->dev, hwbuf, &ahb_props) != VK_SUCCESS ||
            !ahb_props.memoryTypeBits) {
            MP_ERR(p, "vkGetAndroidHardwareBufferPropertiesANDROID failed\n");
            if (acquire_fd >= 0)
                close(acquire_fd);
            o->AImage_delete(image);
            return -1;
        }

        if (!ensure_pipeline_for_ahb(p, o, &ahb_fmt)) {
            if (acquire_fd >= 0)
                close(acquire_fd);
            o->AImage_delete(image);
            return -1;
        }
    }

    int next_out = p->has_mapped ? (1 - p->cur_out) : 0;
    struct out_buf *out = &p->out[next_out];
    if (!out->held) {
        int held_count = 0;
        for (int i = 0; i < 2; i++) {
            uint64_t next_val = out->sem_val[i] + 1;
            if (!pl_vulkan_hold_ex(o->gpu, pl_vulkan_hold_params(
                    .tex = out->pl_tex[i],
                    .out_layout = &out->layout[i],
                    .qf = VK_QUEUE_FAMILY_IGNORED,
                    .semaphore = (pl_vulkan_sem) {
                        .sem = out->sem[i],
                        .value = next_val,
                    }))) {
                MP_ERR(p, "pl_vulkan_hold_ex failed for plane %d\n", i);
                for (int j = 0; j < held_count; j++) {
                    pl_vulkan_release_ex(o->gpu, pl_vulkan_release_params(
                        .tex = out->pl_tex[j],
                        .layout = out->layout[j],
                        .qf = VK_QUEUE_FAMILY_IGNORED,
                        .semaphore = (pl_vulkan_sem) {
                            .sem = out->sem[j],
                            .value = out->sem_val[j],
                        },
                    ));
                }
                if (held_count > 0)
                    pl_gpu_flush(o->gpu);
                if (acquire_fd >= 0)
                    close(acquire_fd);
                o->AImage_delete(image);
                return -1;
            }
            out->sem_val[i] = next_val;
            held_count++;
        }
        pl_gpu_flush(o->gpu);
        out->held = true;
    }

    struct ring_slot *slot = NULL;
    int chosen_idx = -1;
    for (int i = 0; i < NUM_RING_SLOTS; i++) {
        int idx = (p->ring_pos + i) % NUM_RING_SLOTS;
        if (!p->ring[idx].in_use) {
            slot = &p->ring[idx];
            chosen_idx = idx;
            break;
        }
    }
    if (!slot) {
        chosen_idx = p->ring_pos;
        slot = &p->ring[chosen_idx];
        if (wait_slot(p, o, slot) != VK_SUCCESS) {
            if (acquire_fd >= 0)
                close(acquire_fd);
            o->AImage_delete(image);
            return -1;
        }
    }
    p->ring_pos = (chosen_idx + 1) % NUM_RING_SLOTS;

    VkImage src_image = VK_NULL_HANDLE;
    VkImageView src_view = VK_NULL_HANDLE;

    if (cached_ahb) {
        cached_ahb->last_used = ++p->ahb_lru_tick;
        cached_ahb->in_flight++;
        slot->cached_ahb = cached_ahb;
        src_image = cached_ahb->image;
        src_view = cached_ahb->view;
        p->ahb_cache_hits++;
    } else {
        VkExternalFormatANDROID img_ext_fmt = {
            .sType = VK_STRUCTURE_TYPE_EXTERNAL_FORMAT_ANDROID,
            .externalFormat = ahb_fmt.externalFormat,
        };
        VkExternalMemoryImageCreateInfo ext_mem_img = {
            .sType = VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_IMAGE_CREATE_INFO,
            .pNext = (ahb_fmt.format == VK_FORMAT_UNDEFINED) ? &img_ext_fmt : NULL,
            .handleTypes = VK_EXTERNAL_MEMORY_HANDLE_TYPE_ANDROID_HARDWARE_BUFFER_BIT_ANDROID,
        };
        VkImageCreateInfo img_info = {
            .sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO,
            .pNext = &ext_mem_img,
            .imageType = VK_IMAGE_TYPE_2D,
            .format = ahb_fmt.format,
            .extent = { ahb_desc.width, ahb_desc.height, 1 },
            .mipLevels = 1,
            .arrayLayers = 1,
            .samples = VK_SAMPLE_COUNT_1_BIT,
            .tiling = VK_IMAGE_TILING_OPTIMAL,
            .usage = VK_IMAGE_USAGE_SAMPLED_BIT,
            .sharingMode = VK_SHARING_MODE_EXCLUSIVE,
            .initialLayout = VK_IMAGE_LAYOUT_UNDEFINED,
        };
        if (p->vk.CreateImage(p->dev, &img_info, NULL, &slot->src_image) != VK_SUCCESS) {
            MP_ERR(p, "vkCreateImage for AHB failed\n");
            goto fail_slot;
        }

        VkImportAndroidHardwareBufferInfoANDROID import_ahb = {
            .sType = VK_STRUCTURE_TYPE_IMPORT_ANDROID_HARDWARE_BUFFER_INFO_ANDROID,
            .buffer = hwbuf,
        };
        VkMemoryDedicatedAllocateInfo ded_alloc = {
            .sType = VK_STRUCTURE_TYPE_MEMORY_DEDICATED_ALLOCATE_INFO,
            .pNext = &import_ahb,
            .image = slot->src_image,
        };
        VkMemoryAllocateInfo mem_alloc = {
            .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
            .pNext = &ded_alloc,
            .allocationSize = ahb_props.allocationSize,
            .memoryTypeIndex = (uint32_t)__builtin_ctz(ahb_props.memoryTypeBits),
        };
        if (p->vk.AllocateMemory(p->dev, &mem_alloc, NULL, &slot->src_mem) != VK_SUCCESS) {
            MP_ERR(p, "vkAllocateMemory (AHB import) failed\n");
            goto fail_slot;
        }
        if (p->vk.BindImageMemory(p->dev, slot->src_image, slot->src_mem, 0) != VK_SUCCESS) {
            MP_ERR(p, "vkBindImageMemory (AHB) failed\n");
            goto fail_slot;
        }

        VkSamplerYcbcrConversionInfo iv_ycbcr = {
            .sType = VK_STRUCTURE_TYPE_SAMPLER_YCBCR_CONVERSION_INFO,
            .conversion = p->ycbcr_conv,
        };
        VkImageViewCreateInfo iv_info = {
            .sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO,
            .pNext = &iv_ycbcr,
            .image = slot->src_image,
            .viewType = VK_IMAGE_VIEW_TYPE_2D,
            .format = ahb_fmt.format,
            .subresourceRange = {
                .aspectMask = VK_IMAGE_ASPECT_COLOR_BIT,
                .baseMipLevel = 0,
                .levelCount = 1,
                .baseArrayLayer = 0,
                .layerCount = 1,
            },
        };
        if (p->vk.CreateImageView(p->dev, &iv_info, NULL, &slot->src_view) != VK_SUCCESS) {
            MP_ERR(p, "vkCreateImageView (AHB) failed\n");
            goto fail_slot;
        }

        if (have_ahb_id) {
            struct ahb_cache_entry *entry = alloc_ahb_cache_slot(
                p, o, ahb_desc.width, ahb_desc.height);
            if (entry) {
                o->AHardwareBuffer_acquire(hwbuf);
                entry->valid = true;
                entry->retired = false;
                entry->id = ahb_id;
                entry->hwbuf = hwbuf;
                entry->width = ahb_desc.width;
                entry->height = ahb_desc.height;
                entry->image = slot->src_image;
                entry->mem = slot->src_mem;
                entry->view = slot->src_view;
                entry->last_used = ++p->ahb_lru_tick;
                entry->in_flight = 1;
                slot->cached_ahb = entry;
                slot->src_image = VK_NULL_HANDLE;
                slot->src_mem = VK_NULL_HANDLE;
                slot->src_view = VK_NULL_HANDLE;
                src_image = entry->image;
                src_view = entry->view;
            } else {
                src_image = slot->src_image;
                src_view = slot->src_view;
            }
            p->ahb_cache_misses++;
        } else {
            src_image = slot->src_image;
            src_view = slot->src_view;
        }
    }

    VkDescriptorImageInfo img_descs[3] = {
        {
            .imageView = src_view,
            .imageLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
        },
        {
            .imageView = out->view[0],
            .imageLayout = VK_IMAGE_LAYOUT_GENERAL,
        },
        {
            .imageView = out->view[1],
            .imageLayout = VK_IMAGE_LAYOUT_GENERAL,
        },
    };
    VkWriteDescriptorSet writes[3] = {
        {
            .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
            .dstSet = slot->desc_set,
            .dstBinding = 0,
            .descriptorCount = 1,
            .descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,
            .pImageInfo = &img_descs[0],
        },
        {
            .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
            .dstSet = slot->desc_set,
            .dstBinding = 1,
            .descriptorCount = 1,
            .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE,
            .pImageInfo = &img_descs[1],
        },
        {
            .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
            .dstSet = slot->desc_set,
            .dstBinding = 2,
            .descriptorCount = 1,
            .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE,
            .pImageInfo = &img_descs[2],
        },
    };
    p->vk.UpdateDescriptorSets(p->dev, 3, writes, 0, NULL);

    if (p->vk.ResetCommandBuffer(slot->cmd, 0) != VK_SUCCESS)
        goto fail_slot;
    VkCommandBufferBeginInfo begin_info = {
        .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO,
        .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT,
    };
    if (p->vk.BeginCommandBuffer(slot->cmd, &begin_info) != VK_SUCCESS)
        goto fail_slot;

    VkImageMemoryBarrier pre_barriers[3] = {
        {
            .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
            .srcAccessMask = 0,
            .dstAccessMask = VK_ACCESS_SHADER_READ_BIT,
            .oldLayout = VK_IMAGE_LAYOUT_GENERAL,
            .newLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
            .srcQueueFamilyIndex = p->foreign_qf,
            .dstQueueFamilyIndex = p->qf,
            .image = src_image,
            .subresourceRange = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 },
        },
        {
            .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
            .srcAccessMask = 0,
            .dstAccessMask = VK_ACCESS_SHADER_WRITE_BIT,
            .oldLayout = VK_IMAGE_LAYOUT_UNDEFINED,
            .newLayout = VK_IMAGE_LAYOUT_GENERAL,
            .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
            .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
            .image = out->img[0],
            .subresourceRange = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 },
        },
        {
            .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
            .srcAccessMask = 0,
            .dstAccessMask = VK_ACCESS_SHADER_WRITE_BIT,
            .oldLayout = VK_IMAGE_LAYOUT_UNDEFINED,
            .newLayout = VK_IMAGE_LAYOUT_GENERAL,
            .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
            .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
            .image = out->img[1],
            .subresourceRange = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 },
        },
    };
    p->vk.CmdPipelineBarrier(slot->cmd,
                             VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,
                             VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                             0, 0, NULL, 0, NULL, 3, pre_barriers);

    p->vk.CmdBindPipeline(slot->cmd, VK_PIPELINE_BIND_POINT_COMPUTE, p->pipeline);
    p->vk.CmdBindDescriptorSets(slot->cmd, VK_PIPELINE_BIND_POINT_COMPUTE,
                                p->pipe_layout, 0, 1, &slot->desc_set, 0, NULL);

    struct unpack_push_constants pc = {
        .inv_src_size = { 1.0f / (float)ahb_desc.width, 1.0f / (float)ahb_desc.height },
        .crop_origin = { crop_x, crop_y },
        .dst_size = { p->dst_w, p->dst_h },
        .scale = p->is_10bit ? (65472.0f / 65535.0f) : 1.0f,
    };
    p->vk.CmdPushConstants(slot->cmd, p->pipe_layout, VK_SHADER_STAGE_COMPUTE_BIT,
                           0, sizeof(pc), &pc);

    uint32_t uv_w = (uint32_t)((p->dst_w + 1) >> 1);
    uint32_t uv_h = (uint32_t)((p->dst_h + 1) >> 1);
    p->vk.CmdDispatch(slot->cmd, (uv_w + 15) / 16, (uv_h + 15) / 16, 1);

    VkImageMemoryBarrier post_barriers[3] = {
        {
            .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
            .srcAccessMask = VK_ACCESS_SHADER_READ_BIT,
            .dstAccessMask = 0,
            .oldLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
            .newLayout = VK_IMAGE_LAYOUT_GENERAL,
            .srcQueueFamilyIndex = p->qf,
            .dstQueueFamilyIndex = p->foreign_qf,
            .image = src_image,
            .subresourceRange = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 },
        },
        {
            .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
            .srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT,
            .dstAccessMask = 0,
            .oldLayout = VK_IMAGE_LAYOUT_GENERAL,
            .newLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
            .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
            .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
            .image = out->img[0],
            .subresourceRange = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 },
        },
        {
            .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
            .srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT,
            .dstAccessMask = 0,
            .oldLayout = VK_IMAGE_LAYOUT_GENERAL,
            .newLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
            .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
            .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
            .image = out->img[1],
            .subresourceRange = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 },
        },
    };
    p->vk.CmdPipelineBarrier(slot->cmd,
                             VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                             VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT,
                             0, 0, NULL, 0, NULL, 3, post_barriers);

    if (p->vk.EndCommandBuffer(slot->cmd) != VK_SUCCESS)
        goto fail_slot;

    VkSemaphore wait_sems[3] = { out->sem[0], out->sem[1] };
    uint64_t wait_vals[3] = { out->sem_val[0], out->sem_val[1] };
    VkPipelineStageFlags wait_stages[3] = {
        VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
        VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
        VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
    };
    uint32_t wait_count = 2;

    if (acquire_fd >= 0) {
        bool imported = false;
        if (p->vk.ImportSemaphoreFdKHR) {
            VkImportSemaphoreFdInfoKHR imp = {
                .sType = VK_STRUCTURE_TYPE_IMPORT_SEMAPHORE_FD_INFO_KHR,
                .semaphore = slot->acquire_sem,
                .flags = VK_SEMAPHORE_IMPORT_TEMPORARY_BIT,
                .handleType = VK_EXTERNAL_SEMAPHORE_HANDLE_TYPE_SYNC_FD_BIT,
                .fd = acquire_fd,
            };
            if (p->vk.ImportSemaphoreFdKHR(p->dev, &imp) == VK_SUCCESS) {
                acquire_fd = -1; // ownership transferred to Vulkan
                wait_sems[wait_count] = slot->acquire_sem;
                wait_vals[wait_count] = 0;
                wait_count++;
                imported = true;
            }
        }
        if (!imported) {
            bool ready = wait_sync_fd(acquire_fd, 500);
            close(acquire_fd);
            acquire_fd = -1;
            if (!ready) {
                MP_ERR(p, "Timed out waiting on AImageReader acquire sync_fd; skipping frame\n");
                goto fail_slot;
            }
        }
    }

    uint64_t next_sig0 = out->sem_val[0] + 1;
    uint64_t next_sig1 = out->sem_val[1] + 1;
    VkSemaphore sig_sems[3] = { out->sem[0], out->sem[1] };
    uint64_t sig_vals[3] = { next_sig0, next_sig1 };
    uint32_t sig_count = 2;
    if (p->use_sync_fd_release && slot->release_sem) {
        sig_sems[sig_count] = slot->release_sem;
        sig_vals[sig_count] = 0;
        sig_count++;
    }

    VkTimelineSemaphoreSubmitInfo tl_submit = {
        .sType = VK_STRUCTURE_TYPE_TIMELINE_SEMAPHORE_SUBMIT_INFO,
        .waitSemaphoreValueCount = wait_count,
        .pWaitSemaphoreValues = wait_vals,
        .signalSemaphoreValueCount = sig_count,
        .pSignalSemaphoreValues = sig_vals,
    };
    VkSubmitInfo submit_info = {
        .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO,
        .pNext = &tl_submit,
        .waitSemaphoreCount = wait_count,
        .pWaitSemaphores = wait_sems,
        .pWaitDstStageMask = wait_stages,
        .commandBufferCount = 1,
        .pCommandBuffers = &slot->cmd,
        .signalSemaphoreCount = sig_count,
        .pSignalSemaphores = sig_sems,
    };

    if (p->vk.ResetFences(p->dev, 1, &slot->fence) != VK_SUCCESS)
        goto fail_slot;

    o->vk->lock_queue(o->vk, p->qf, 0);
    VkResult submit_res = p->vk.QueueSubmit(p->queue, 1, &submit_info, slot->fence);
    o->vk->unlock_queue(o->vk, p->qf, 0);
    if (submit_res != VK_SUCCESS) {
        if (submit_res == VK_ERROR_DEVICE_LOST)
            p->device_lost = true;
        MP_ERR(p, "vkQueueSubmit for AHB unpack failed: %d\n", submit_res);
        goto fail_slot;
    }

    out->sem_val[0] = next_sig0;
    out->sem_val[1] = next_sig1;
    out->layout[0] = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
    out->layout[1] = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
    slot->in_use = true;

    if (sig_count == 3) {
        int release_fd = -1;
        VkSemaphoreGetFdInfoKHR get_fd = {
            .sType = VK_STRUCTURE_TYPE_SEMAPHORE_GET_FD_INFO_KHR,
            .semaphore = slot->release_sem,
            .handleType = VK_EXTERNAL_SEMAPHORE_HANDLE_TYPE_SYNC_FD_BIT,
        };
        if (p->vk.GetSemaphoreFdKHR(p->dev, &get_fd, &release_fd) == VK_SUCCESS) {
            if (release_fd >= 0)
                o->AImage_deleteAsync(image, release_fd);
            else
                o->AImage_delete(image);
            image = NULL;
        } else {
            // Semaphore remains signaled on the device; retire and recreate it on fence completion.
            slot->release_sem_dirty = true;
            slot->image = image;
            image = NULL;
        }
    } else {
        slot->image = image;
        image = NULL;
    }

    p->cur_out = next_out;
    p->has_mapped = true;
    mapper->tex[0] = out->ra_tex[0];
    mapper->tex[1] = out->ra_tex[1];
    return 0;

fail_slot:
    if (acquire_fd >= 0)
        close(acquire_fd);
    cleanup_slot_src(p, o, slot);
    if (image)
        o->AImage_delete(image);
    return -1;
}

const struct ra_hwdec_driver ra_hwdec_aimagereader_vk = {
    .name = "aimagereader-vk",
    .priv_size = sizeof(struct priv_owner),
    .imgfmts = {IMGFMT_MEDIACODEC, 0},
    .device_type = AV_HWDEVICE_TYPE_MEDIACODEC,
    .init = init,
    .uninit = uninit,
    .mapper = &(const struct ra_hwdec_mapper_driver){
        .priv_size = sizeof(struct priv),
        .init = mapper_init,
        .uninit = mapper_uninit,
        .map = mapper_map,
        .unmap = mapper_unmap,
        .begin_access = mapper_begin_access,
        .end_access = mapper_end_access,
    },
};
