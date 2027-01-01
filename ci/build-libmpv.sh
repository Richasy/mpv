#!/bin/bash
set -e

# =============================================================================
# Build libmpv-2.dll for Windows using MinGW cross-compilation from Linux
# Uses mpv-winbuild-cmake with Clang toolchain
#
# Required environment variables:
#   BUILD_DIR     - path to build directory (per-arch)
#   CLANG_ROOT    - path to clang/LLVM install prefix
#   SRC_PACKAGES  - path to shared source package cache
#   RUSTUP_LOC    - path to rustup installation
#   OUTPUT_DIR    - path to output directory for artifacts
#   TARGET_ARCH   - x86_64 or aarch64
#
# Optional environment variables:
#   MPV_REPO      - mpv git repository URL (default: https://github.com/Richasy/mpv.git)
#   MPV_COMMIT    - mpv git commit/branch/tag (default: master)
#   FFMPEG_COMMIT - Richasy/FFmpeg git commit/branch/tag
#                   (default: 63619f49028ff8f828c8d18b0e45c2f9aa804768)
#   MPV_SRC_DIR   - path to mpv source (for copying headers)
#   BUILD_TYPE    - 'release' (default) or 'debug'. Debug switches mpv meson
#                   options to -Doptimization=0 -Db_lto=false -Db_ndebug=false
#                   so PDBs are stepable and asserts are kept on. PDB=1 is
#                   already always passed to ninja so PDBs are produced for
#                   release builds too (handy for crash-dump symbolication).
# =============================================================================

export PATH="$HOME/.local/bin:$PATH"

# Colors
RED='\033[0;31m'
GREEN='\033[0;32m'
YELLOW='\033[1;33m'
NC='\033[0m'

log() { echo -e "${GREEN}[BUILD]${NC} $1"; }
warn() { echo -e "${YELLOW}[WARN]${NC} $1"; }
err() { echo -e "${RED}[ERROR]${NC} $1"; exit 1; }

readonly DEFAULT_FFMPEG_COMMIT=63619f49028ff8f828c8d18b0e45c2f9aa804768
readonly DEFAULT_LIBPLACEBO_COMMIT=7b50a77036d1515bc08d1c8cc5c97c244dee18af
readonly FREETYPE2_COMMIT=cee8c45a74ccf249caad9d926d0d8f11e283f5c8
readonly LIBASS_COMMIT=09cf8a213e6e758f65948e6376bde7a1019a0451
readonly DAVS2_COMMIT=21d64c8f8e36af71fc7a488cd6f789c86cdd1200
readonly UAVS3D_COMMIT=0e20d2c291853f196c68922a264bcd8471d75b68
readonly AVS_PATCH_COMMIT=6788d317a3a67c44f799d02c4ff83f95d6b10165

# Validate required env vars
: "${BUILD_DIR:?BUILD_DIR is required}"
: "${CLANG_ROOT:?CLANG_ROOT is required}"
: "${SRC_PACKAGES:?SRC_PACKAGES is required}"
: "${RUSTUP_LOC:?RUSTUP_LOC is required}"
: "${OUTPUT_DIR:?OUTPUT_DIR is required}"
: "${TARGET_ARCH:?TARGET_ARCH is required (x86_64 or aarch64)}"
case "$TARGET_ARCH" in
    x86_64|aarch64) ;;
    *) err "TARGET_ARCH must be x86_64 or aarch64, got: $TARGET_ARCH" ;;
esac

# Auto-detect WINBUILD_DIR from script location
WINBUILD_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)/winbuild"

MPV_REPO="${MPV_REPO:-https://github.com/Richasy/mpv.git}"
MPV_COMMIT="${MPV_COMMIT:-master}"
export FFMPEG_COMMIT="${FFMPEG_COMMIT:-$DEFAULT_FFMPEG_COMMIT}"
export LIBPLACEBO_REPO="${LIBPLACEBO_REPO:-https://github.com/Richasy/libplacebo.git}"
export LIBPLACEBO_COMMIT="${LIBPLACEBO_COMMIT:-$DEFAULT_LIBPLACEBO_COMMIT}"
# Keep the default synchronized with the Player native dependency pin.
BUILD_TYPE="${BUILD_TYPE:-release}"
case "$BUILD_TYPE" in
    release|debug) ;;
    *) err "BUILD_TYPE must be 'release' or 'debug', got: $BUILD_TYPE" ;;
esac

# =============================================================================
# Install prerequisites (run with --install-deps)
# =============================================================================
install_deps() {
    log "Installing build dependencies..."
    sudo apt-get update
    sudo apt-get install -y \
        build-essential checkinstall bison flex gettext git mercurial subversion \
        ninja-build gyp cmake yasm nasm automake pkgconf libtool libtool-bin \
        gcc-multilib g++-multilib clang lld libc++1 libc++abi1 \
        libc++-dev libc++abi-dev \
        libgmp-dev libmpfr-dev libmpc-dev libgcrypt-dev \
        gperf ragel texinfo autopoint re2c asciidoc \
        python3-pip docbook2x unzip p7zip-full curl ccache \
        glslc

    pip3 install --break-system-packages --user rst2pdf meson mako jsonschema 2>/dev/null || \
    pip3 install --user rst2pdf meson mako jsonschema

    MESON_VER=$(meson --version 2>/dev/null)
    if [ -z "$MESON_VER" ]; then
        err "meson not found after installation"
    fi
    log "Meson version: $MESON_VER"
}

# =============================================================================
# Patch mpv.cmake to use specified repo and commit
# =============================================================================
patch_mpv_cmake() {
    log "Patching mpv.cmake (repo: $MPV_REPO, commit: $MPV_COMMIT, build: $BUILD_TYPE)..."
    local mpv_cmake="$WINBUILD_DIR/packages/mpv.cmake"

    if [ ! -f "$mpv_cmake.orig" ]; then
        cp "$mpv_cmake" "$mpv_cmake.orig"
    fi

    cp "$mpv_cmake.orig" "$mpv_cmake"

    sed -i "s|GIT_REPOSITORY https://github.com/Richasy/mpv.git|GIT_REPOSITORY ${MPV_REPO}|" "$mpv_cmake"
    sed -i "s|GIT_TAG master|GIT_TAG ${MPV_COMMIT}|" "$mpv_cmake"

    if [ "$BUILD_TYPE" = "debug" ]; then
        log "Switching meson options to debug build (no optimization, no LTO, asserts on)..."
        sed -i "s|-Db_ndebug=true|-Db_ndebug=false|" "$mpv_cmake"
        sed -i "s|-Doptimization=3|-Doptimization=0|" "$mpv_cmake"
        sed -i "s|-Db_lto=true|-Db_lto=false|" "$mpv_cmake"
    fi

    log "mpv.cmake patched successfully"
}

# =============================================================================
# Build for the target architecture
# =============================================================================
build() {
    local ARCH="$TARGET_ARCH"
    local MINGW_PREFIX="$BUILD_DIR/${ARCH}-w64-mingw32"

    log "=========================================="
    log "Building libmpv for $ARCH"
    log "=========================================="

    # Preflight: ggml-vulkan needs a HOST glslc (Google shaderc) to compile shaders.
    # The mingw-cross shaderc dll built for the Windows target is useless here.
    # Self-hosted runners need /usr/bin/glslc installed (Ubuntu pkg: glslc).
    if ! command -v glslc >/dev/null 2>&1; then
        err "host glslc not found in PATH (required by ggml-vulkan). Install Ubuntu pkg 'glslc' on the runner."
    fi
    log "Host glslc: $(command -v glslc) ($(glslc --version 2>&1 | head -n1))"

    # IMPORTANT: Remove mpv source cache BEFORE cmake configure.
    # custom_steps.cmake's force_rebuild_git() checks if(EXISTS source_dir/.git)
    # at configure time. If the source dir exists, it generates a check-git step
    # that fakes the download stamp, causing ExternalProject to skip git clone.
    # By removing the source dir first, cmake sees no .git and generates a proper
    # clone step instead.
    log "Removing mpv source cache and stamp files to force re-clone..."
    rm -rf "$SRC_PACKAGES/mpv" 2>/dev/null || true
    rm -rf "$BUILD_DIR/packages/mpv-prefix/src/mpv-stamp" 2>/dev/null || true
    rm -rf "$BUILD_DIR/packages/mpv-prefix/src/mpv-build" 2>/dev/null || true
    rm -rf "$BUILD_DIR/mpv-dev-"* 2>/dev/null || true

    # Force libplacebo re-patch/rebuild by clearing its stamp and build dirs
    log "Removing libplacebo cache to force re-patch and rebuild..."
    rm -rf "$SRC_PACKAGES/libplacebo" 2>/dev/null || true
    rm -rf "$BUILD_DIR/packages/libplacebo-prefix/src/libplacebo-stamp" 2>/dev/null || true
    rm -rf "$BUILD_DIR/packages/libplacebo-prefix/src/libplacebo-build" 2>/dev/null || true

    # FreeType is pinned past the LLP64 FT_Matrix_Check 32-bit overflow fix
    # (c30faba496) and ULABS macro fix (05f343a64b). Verify both the shared
    # source checkout and this architecture's build stamp so stale runner
    # caches cannot silently ship an older FreeType on x86_64 or aarch64.
    local cached_ft_head=""
    if [ -d "$SRC_PACKAGES/freetype2/.git" ]; then
        cached_ft_head=$(git -C "$SRC_PACKAGES/freetype2" rev-parse HEAD 2>/dev/null || true)
    fi
    if [ "$cached_ft_head" != "$FREETYPE2_COMMIT" ] ||
       [ -n "$(git -C "$SRC_PACKAGES/freetype2" status --porcelain)" ]; then
        log "Removing stale freetype2 source cache (found '${cached_ft_head:-none}', expected $FREETYPE2_COMMIT)..."
        rm -rf "$SRC_PACKAGES/freetype2"
    fi
    local built_ft_head=""
    if [ -f "$BUILD_DIR/packages/freetype2-prefix/src/freetype2-stamp/INSTALLED_HEAD" ]; then
        built_ft_head=$(tr -d '\r\n' < "$BUILD_DIR/packages/freetype2-prefix/src/freetype2-stamp/INSTALLED_HEAD")
    fi
    if [ "$built_ft_head" != "$FREETYPE2_COMMIT" ] ||
       [ ! -f "$BUILD_DIR/packages/freetype2-prefix/src/freetype2-stamp/freetype2-install" ] ||
       [ ! -f "$MINGW_PREFIX/lib/libfreetype.a" ]; then
        log "Refreshing freetype2 build/install state for $ARCH (installed '${built_ft_head:-none}', expected $FREETYPE2_COMMIT)..."
        rm -rf "$BUILD_DIR/packages/freetype2-prefix"
        rm -rf "$MINGW_PREFIX/include/freetype2"
        rm -f "$MINGW_PREFIX/lib/libfreetype"* "$MINGW_PREFIX/lib/pkgconfig/freetype2.pc"
        local ft_dep
        for ft_dep in fontconfig libass libaribcaption libbluray subrandr; do
            if [ -d "$SRC_PACKAGES/$ft_dep/.git" ]; then
                git -C "$SRC_PACKAGES/$ft_dep" restore .
            fi
            rm -f "$BUILD_DIR/packages/${ft_dep}-prefix/src/${ft_dep}-stamp/${ft_dep}-"{patch,configure,force-meson-configure,build,install,done,postremovebuild}
        done
    fi

    # Cached HarfBuzz checkouts can predate the gpu Meson option used by this
    # build; force a fresh clone instead of reconfiguring the stale checkout.
    log "Removing HarfBuzz cache to force re-clone..."
    rm -rf "$SRC_PACKAGES/harfbuzz" 2>/dev/null || true
    rm -rf "$BUILD_DIR/packages/harfbuzz-prefix/src/harfbuzz-stamp" 2>/dev/null || true
    rm -rf "$BUILD_DIR/packages/harfbuzz-prefix/src/harfbuzz-build" 2>/dev/null || true

    # The pinned Vulkan Loader requires headers newer than a cached legacy
    # runner checkout; refresh the main-tracking headers before configuring it.
    log "Removing Vulkan-Headers cache to force re-clone..."
    rm -rf "$SRC_PACKAGES/vulkan-header" 2>/dev/null || true
    rm -rf "$BUILD_DIR/packages/vulkan-header-prefix/src/vulkan-header-stamp" 2>/dev/null || true
    rm -rf "$BUILD_DIR/packages/vulkan-header-prefix/src/vulkan-header-build" 2>/dev/null || true

    # A retained Loader checkout can lose its static-linking patch while old
    # ExternalProject stamps still suppress the patch step.
    log "Removing Vulkan Loader cache to reapply the pinned static-loader patch..."
    rm -rf -- "$SRC_PACKAGES/vulkan" "$BUILD_DIR/packages/vulkan-prefix"

    # Force ffmpeg re-clone to pick up new configure options (e.g. --enable-whisper)
    log "Removing ffmpeg source cache to force re-clone..."
    rm -rf "$SRC_PACKAGES/ffmpeg" 2>/dev/null || true
    rm -rf "$BUILD_DIR/packages/ffmpeg-prefix/src/ffmpeg-stamp" 2>/dev/null || true
    rm -rf "$BUILD_DIR/packages/ffmpeg-prefix/src/ffmpeg-build" 2>/dev/null || true

    # AVS sources and patches are pinned. Remove shared source and package
    # caches so a prior checkout cannot bypass the exact repository, revision,
    # or architecture-specific patch selection.
    log "Removing AVS decoder caches to force exact re-clones..."
    rm -rf "$SRC_PACKAGES/davs2" "$SRC_PACKAGES/uavs3d" 2>/dev/null || true
    rm -rf "$BUILD_DIR/packages/davs2-prefix" 2>/dev/null || true
    rm -rf "$BUILD_DIR/packages/uavs3d-prefix" 2>/dev/null || true
    rm -f "$MINGW_PREFIX/lib/libdavs2.a" 2>/dev/null || true
    rm -f "$MINGW_PREFIX/lib/libuavs3d.a" 2>/dev/null || true
    rm -f "$MINGW_PREFIX/lib/pkgconfig/davs2.pc" 2>/dev/null || true
    rm -f "$MINGW_PREFIX/lib/pkgconfig/uavs3d.pc" 2>/dev/null || true
    rm -f "$MINGW_PREFIX/include/davs2.h" 2>/dev/null || true
    rm -f "$MINGW_PREFIX/include/uavs3d.h" 2>/dev/null || true

    # Force amf-headers re-clone + re-install so the freshly-cloned ffmpeg's
    # newer AMF code builds against up-to-date AMF SDK headers. ffmpeg is
    # re-cloned every build (above), but the AMF headers were previously left
    # cached/stale; when upstream ffmpeg added AMFSurface1 host-memory mapping
    # (libavutil/hwcontext_amf.c, 2026-06) the stale headers broke the build:
    #   error: unknown type name 'AMFSurface1'; did you mean 'AMFSurface'?
    # Removing the source dir before cmake configure makes force_rebuild_git
    # generate a proper fresh clone; wiping the installed AMF dir forces re-copy.
    log "Removing amf-headers cache to force re-clone..."
    rm -rf "$SRC_PACKAGES/amf-headers" 2>/dev/null || true
    rm -rf "$BUILD_DIR/packages/amf-headers-prefix/src/amf-headers-stamp" 2>/dev/null || true
    rm -rf "$BUILD_DIR/${ARCH}-w64-mingw32/include/AMF" 2>/dev/null || true

    # Reapply the pinned curl address-family preference patch on every build.
    log "Removing curl cache to force re-clone..."
    rm -rf "$SRC_PACKAGES/curl" 2>/dev/null || true
    rm -rf "$BUILD_DIR/packages/curl-prefix" 2>/dev/null || true

    # Reapply the pinned libass variable-font and DirectWrite fallback patch on every build.
    log "Removing libass cache to force exact re-clone and patch..."
    rm -rf "$SRC_PACKAGES/libass" "$BUILD_DIR/packages/libass-prefix" 2>/dev/null || true
    rm -f "$MINGW_PREFIX/lib/libass"* "$MINGW_PREFIX/lib/pkgconfig/libass.pc" 2>/dev/null || true

    # Force whisper re-build
    log "Removing whisper cache to force rebuild..."
    rm -rf "$SRC_PACKAGES/whisper" 2>/dev/null || true
    rm -rf "$BUILD_DIR/packages/whisper-prefix/src/whisper-stamp" 2>/dev/null || true
    rm -rf "$BUILD_DIR/packages/whisper-prefix/src/whisper-build" 2>/dev/null || true
    # Wipe stale ggml/whisper install artifacts. Switching whisper.cpp between
    # BUILD_SHARED_LIBS ON/OFF leaves both libggml.a (static archive) and
    # libggml.dll.a (import library) in the prefix; the linker may then pick
    # the wrong one (e.g. linking against libggml.a's ggml-backend-reg.cpp
    # symbols when ggml-cpu has been moved into ggml-cpu.dll, producing
    # "undefined symbol: ggml_backend_cpu_reg").
    log "Wiping stale ggml/whisper install artifacts..."
    rm -f "$BUILD_DIR/${ARCH}-w64-mingw32/lib/"libwhisper.{a,dll.a} 2>/dev/null || true
    rm -f "$BUILD_DIR/${ARCH}-w64-mingw32/lib/"whisper.{a,dll.a} 2>/dev/null || true
    rm -f "$BUILD_DIR/${ARCH}-w64-mingw32/lib/"libggml*.{a,dll.a} 2>/dev/null || true
    rm -f "$BUILD_DIR/${ARCH}-w64-mingw32/lib/"ggml*.{a,dll.a} 2>/dev/null || true
    rm -f "$BUILD_DIR/${ARCH}-w64-mingw32/bin/"libwhisper.dll 2>/dev/null || true
    rm -f "$BUILD_DIR/${ARCH}-w64-mingw32/bin/"whisper.dll 2>/dev/null || true
    rm -f "$BUILD_DIR/${ARCH}-w64-mingw32/bin/"libggml*.dll 2>/dev/null || true
    rm -f "$BUILD_DIR/${ARCH}-w64-mingw32/bin/"ggml*.dll 2>/dev/null || true
    rm -f "$BUILD_DIR/${ARCH}-w64-mingw32/lib/pkgconfig/whisper.pc" 2>/dev/null || true

    # Configure CMake
    log "Configuring CMake for $ARCH..."
    cmake \
        -DTARGET_ARCH=${ARCH}-w64-mingw32 \
        -DCOMPILER_TOOLCHAIN=clang \
        -DCMAKE_INSTALL_PREFIX="$CLANG_ROOT" \
        -DMINGW_INSTALL_PREFIX="$MINGW_PREFIX" \
        -DSINGLE_SOURCE_LOCATION="$SRC_PACKAGES" \
        -DRUSTUP_LOCATION="$RUSTUP_LOC" \
        -DENABLE_CCACHE=ON \
        -G Ninja --fresh \
        -B "$BUILD_DIR" \
        -S "$WINBUILD_DIR"

    # Download sources
    log "Downloading sources..."
    ninja -C "$BUILD_DIR" download || true

    # Build LLVM (only needed once, shared across architectures)
    if [ ! -f "$CLANG_ROOT/.llvm_built" ]; then
        log "Building LLVM toolchain..."
        ninja -C "$BUILD_DIR" llvm
        touch "$CLANG_ROOT/.llvm_built"
    else
        log "LLVM already built, skipping..."
    fi

    # Build Rust toolchain
    log "Building Rust toolchain..."
    ninja -C "$BUILD_DIR" rustup || true

    # Build clang for this target
    log "Building clang for $ARCH target..."
    ninja -C "$BUILD_DIR" llvm-clang

    # Build mpv (and all dependencies)
    log "Building mpv and all dependencies for $ARCH..."
    ninja -C "$BUILD_DIR" mpv

    log "$ARCH build complete!"
}

# =============================================================================
# Collect build artifacts
# =============================================================================
collect() {
    local ARCH="$TARGET_ARCH"
    local ARCH_OUTPUT="$OUTPUT_DIR/$ARCH"

    # Wipe any stale artifacts from previous runs so removed dependencies
    # (e.g. nvngx_vsr.dll, NvOFFRUC.dll, onnxruntime.dll, DirectML.dll)
    # do not leak back into the uploaded archive.
    log "Wiping previous artifacts at $ARCH_OUTPUT..."
    rm -rf "$ARCH_OUTPUT"
    mkdir -p "$ARCH_OUTPUT/include/mpv"

    log "Collecting build artifacts for $ARCH..."

    # Copy ONNX Runtime + DirectML DLLs for vf_rife (silently skip if SDK
    # is not provisioned on this runner).
    local ORT_PKG="/home/richasy/programs/microsoft.ml.onnxruntime.directml"
    local DML_PKG="/home/richasy/programs/microsoft.ai.directml"
    local ORT_ARCH_DIR DML_ARCH_DIR
    if [ "$TARGET_ARCH" = "aarch64" ]; then
        ORT_ARCH_DIR="win-arm64"
        DML_ARCH_DIR="arm64-win"
    else
        ORT_ARCH_DIR="win-x64"
        DML_ARCH_DIR="x64-win"
    fi
    local ORT_DLL="$ORT_PKG/runtimes/$ORT_ARCH_DIR/native/onnxruntime.dll"
    local ORT_SHARED_DLL="$ORT_PKG/runtimes/$ORT_ARCH_DIR/native/onnxruntime_providers_shared.dll"
    local DML_DLL="$DML_PKG/bin/$DML_ARCH_DIR/DirectML.dll"
    if [ -f "$ORT_DLL" ]; then
        cp "$ORT_DLL" "$ARCH_OUTPUT/"
        log "onnxruntime.dll copied ($ORT_ARCH_DIR)"
    else
        warn "onnxruntime.dll not found at $ORT_DLL, skipping"
    fi
    if [ -f "$ORT_SHARED_DLL" ]; then
        cp "$ORT_SHARED_DLL" "$ARCH_OUTPUT/"
        log "onnxruntime_providers_shared.dll copied ($ORT_ARCH_DIR)"
    fi
    if [ -f "$DML_DLL" ]; then
        cp "$DML_DLL" "$ARCH_OUTPUT/"
        log "DirectML.dll copied ($DML_ARCH_DIR)"
    else
        warn "DirectML.dll not found at $DML_DLL, skipping"
    fi

    # Find and copy libmpv-2.dll (and libmpv-2.pdb when produced - PDB=1 is
    # always passed to the linker so PDBs exist for both release and debug
    # builds; debug builds simply produce more useful PDBs).
    local MPV_DEV_DIR=$(find "$BUILD_DIR" -path "*/mpv-dev*" -type d 2>/dev/null | head -1)
    local DLL_DIR=""
    if [ -n "$MPV_DEV_DIR" ] && [ -f "$MPV_DEV_DIR/libmpv-2.dll" ]; then
        cp "$MPV_DEV_DIR/libmpv-2.dll" "$ARCH_OUTPUT/"
        cp "$MPV_DEV_DIR/libmpv.dll.a" "$ARCH_OUTPUT/" 2>/dev/null || true
        DLL_DIR="$MPV_DEV_DIR"
        log "libmpv-2.dll copied from $MPV_DEV_DIR"
    else
        local DLL_PATH=$(find "$BUILD_DIR" -name "libmpv-2.dll" -type f 2>/dev/null | head -1)
        if [ -n "$DLL_PATH" ]; then
            cp "$DLL_PATH" "$ARCH_OUTPUT/"
            DLL_DIR=$(dirname "$DLL_PATH")
            cp "$DLL_DIR/libmpv.dll.a" "$ARCH_OUTPUT/" 2>/dev/null || true
            log "libmpv-2.dll copied from $DLL_DIR"
        else
            err "libmpv-2.dll not found for $ARCH"
        fi
    fi

    if [ "$ARCH" = "x86_64" ]; then
        if [ ! -f "$DLL_DIR/mpv-nvngx.dll" ]; then
            err "mpv-nvngx.dll not found beside libmpv-2.dll"
        fi
        cp "$DLL_DIR/mpv-nvngx.dll" "$ARCH_OUTPUT/"
        if [ -f "$DLL_DIR/mpv-nvngx.pdb" ]; then
            cp "$DLL_DIR/mpv-nvngx.pdb" "$ARCH_OUTPUT/"
        fi
        log "Original mpv NGX bridge copied (no NVIDIA model is bundled)"
    fi

    # copy-binary preserves the PDB in mpv-dev before winbuild cleanup removes
    # the linker BINARY_DIR. Keep a fallback search for older build trees.
    local PDB_PATH=""
    if [ -n "$DLL_DIR" ] && [ -f "$DLL_DIR/libmpv-2.pdb" ]; then
        PDB_PATH="$DLL_DIR/libmpv-2.pdb"
    else
        PDB_PATH=$(find "$BUILD_DIR" -name "libmpv-2.pdb" -type f 2>/dev/null | head -1)
    fi
    if [ -n "$PDB_PATH" ] && [ -f "$PDB_PATH" ]; then
        cp "$PDB_PATH" "$ARCH_OUTPUT/"
        log "libmpv-2.pdb copied from $(dirname "$PDB_PATH") ($(du -h "$PDB_PATH" | cut -f1))"
    else
        err "libmpv-2.pdb not found - refusing to publish an unsymbolizable build"
    fi

    local MPV_BUILD_COMMIT="${MPV_COMMIT:-unknown}"
    local FFMPEG_BUILD_COMMIT="unknown"
    local FREETYPE2_BUILD_COMMIT="unknown"
    local FREETYPE2_STAMP_COMMIT="unknown"
    local LIBASS_BUILD_COMMIT="unknown"
    local LIBASS_PATCH_STAMP="unknown"
    local LIBASS_PATCH_EXPECTED="unknown"
    local CURL_BUILD_COMMIT="unknown"
    local LIBPLACEBO_BUILD_COMMIT="unknown"
    local DAVS2_BUILD_COMMIT="unknown"
    local UAVS3D_BUILD_COMMIT="unknown"
    local COMPILER_VERSION="unknown"
    local PDB_GUID="unknown"
    local DAVS2_CPU_PATH="unknown"
    local UAVS3D_CPU_PATH="unknown"
    if [ -n "${MPV_SRC_DIR:-}" ] && git -C "$MPV_SRC_DIR" rev-parse HEAD >/dev/null 2>&1; then
        MPV_BUILD_COMMIT=$(git -C "$MPV_SRC_DIR" rev-parse HEAD)
    fi
    if git -C "$SRC_PACKAGES/ffmpeg" rev-parse HEAD >/dev/null 2>&1; then
        FFMPEG_BUILD_COMMIT=$(git -C "$SRC_PACKAGES/ffmpeg" rev-parse HEAD)
    fi
    if git -C "$SRC_PACKAGES/freetype2" rev-parse HEAD >/dev/null 2>&1; then
        FREETYPE2_BUILD_COMMIT=$(git -C "$SRC_PACKAGES/freetype2" rev-parse HEAD)
    fi
    if [ -f "$BUILD_DIR/packages/freetype2-prefix/src/freetype2-stamp/INSTALLED_HEAD" ]; then
        FREETYPE2_STAMP_COMMIT=$(tr -d '\r\n' < "$BUILD_DIR/packages/freetype2-prefix/src/freetype2-stamp/INSTALLED_HEAD")
    fi
    if git -C "$SRC_PACKAGES/curl" rev-parse HEAD >/dev/null 2>&1; then
        CURL_BUILD_COMMIT=$(git -C "$SRC_PACKAGES/curl" rev-parse HEAD)
    fi
    if git -C "$SRC_PACKAGES/libass" rev-parse HEAD >/dev/null 2>&1; then
        LIBASS_BUILD_COMMIT=$(git -C "$SRC_PACKAGES/libass" rev-parse HEAD)
    fi
    if [ -f "$BUILD_DIR/packages/libass-prefix/src/libass-stamp/PATCH_SHA256" ]; then
        LIBASS_PATCH_STAMP=$(tr -d '\r\n' < "$BUILD_DIR/packages/libass-prefix/src/libass-stamp/PATCH_SHA256")
    fi
    LIBASS_PATCH_EXPECTED=$(sha256sum "$WINBUILD_DIR/packages/libass-0001-variable-font-weight-and-directwrite-fallback.patch" | awk '{print $1}')
    if git -C "$SRC_PACKAGES/libplacebo" rev-parse HEAD >/dev/null 2>&1; then
        LIBPLACEBO_BUILD_COMMIT=$(git -C "$SRC_PACKAGES/libplacebo" rev-parse HEAD)
    fi
    if git -C "$SRC_PACKAGES/davs2" rev-parse HEAD >/dev/null 2>&1; then
        DAVS2_BUILD_COMMIT=$(git -C "$SRC_PACKAGES/davs2" rev-parse HEAD)
    fi
    if git -C "$SRC_PACKAGES/uavs3d" rev-parse HEAD >/dev/null 2>&1; then
        UAVS3D_BUILD_COMMIT=$(git -C "$SRC_PACKAGES/uavs3d" rev-parse HEAD)
    fi
    if [ "$FREETYPE2_BUILD_COMMIT" != "$FREETYPE2_COMMIT" ]; then
        err "freetype2 source mismatch: expected $FREETYPE2_COMMIT, got $FREETYPE2_BUILD_COMMIT"
    fi
    if [ "$FREETYPE2_STAMP_COMMIT" != "$FREETYPE2_COMMIT" ] ||
       [ ! -f "$BUILD_DIR/packages/freetype2-prefix/src/freetype2-stamp/freetype2-install" ]; then
        err "freetype2 installed stamp mismatch for $ARCH: expected $FREETYPE2_COMMIT, got $FREETYPE2_STAMP_COMMIT"
    fi
    local FT_HEADER="$BUILD_DIR/${ARCH}-w64-mingw32/include/freetype2/freetype/freetype.h"
    if [ ! -f "$FT_HEADER" ] ||
       ! grep -Eq '^[[:space:]]*#define[[:space:]]+FREETYPE_MAJOR[[:space:]]+2\b' "$FT_HEADER" ||
       ! grep -Eq '^[[:space:]]*#define[[:space:]]+FREETYPE_MINOR[[:space:]]+15\b' "$FT_HEADER"; then
        err "freetype2 installed header check failed at $FT_HEADER (expected FreeType 2.15.x)"
    fi
    if [ "$LIBASS_BUILD_COMMIT" != "$LIBASS_COMMIT" ]; then
        err "libass source mismatch: expected $LIBASS_COMMIT, got $LIBASS_BUILD_COMMIT"
    fi
    if [ ! -f "$BUILD_DIR/packages/libass-prefix/src/libass-stamp/libass-install" ] ||
       [ "$LIBASS_PATCH_STAMP" != "$LIBASS_PATCH_EXPECTED" ]; then
        err "libass installed patch stamp mismatch for $ARCH: expected $LIBASS_PATCH_EXPECTED, got $LIBASS_PATCH_STAMP"
    fi
    if [ "$DAVS2_BUILD_COMMIT" != "$DAVS2_COMMIT" ]; then
        err "davs2 source mismatch: expected $DAVS2_COMMIT, got $DAVS2_BUILD_COMMIT"
    fi
    if [ "$UAVS3D_BUILD_COMMIT" != "$UAVS3D_COMMIT" ]; then
        err "uavs3d source mismatch: expected $UAVS3D_COMMIT, got $UAVS3D_BUILD_COMMIT"
    fi
    if [ "$ARCH" = "aarch64" ]; then
        DAVS2_CPU_PATH="aarch64-neon-intrinsics-no-asm"
        UAVS3D_CPU_PATH="portable-c"
    else
        DAVS2_CPU_PATH="x86_64-nasm"
        UAVS3D_CPU_PATH="x86_64-simd"
    fi
    if [ -x "$CLANG_ROOT/bin/clang" ]; then
        COMPILER_VERSION=$("$CLANG_ROOT/bin/clang" --version | head -n1)
    fi
    if [ -x "$CLANG_ROOT/bin/llvm-readobj" ]; then
        PDB_GUID=$("$CLANG_ROOT/bin/llvm-readobj" --coff-debug-directory \
            "$ARCH_OUTPUT/libmpv-2.dll" |
            sed -n 's/.*PDBGUID: {\(.*\)}/\1/p' | head -n1)
        PDB_GUID="${PDB_GUID:-unknown}"
    fi
    cat > "$ARCH_OUTPUT/build-info.txt" <<EOF
mpv_commit=$MPV_BUILD_COMMIT
ffmpeg_commit=$FFMPEG_BUILD_COMMIT
freetype2_commit=$FREETYPE2_BUILD_COMMIT
libass_commit=$LIBASS_BUILD_COMMIT
libass_vf_fallback_patch_sha256=$LIBASS_PATCH_STAMP
curl_commit=$CURL_BUILD_COMMIT
curl_ip_preference_patch_sha256=$(sha256sum "$WINBUILD_DIR/packages/curl-0001-ip-family-preference.patch" | awk '{print $1}')
libplacebo_commit=$LIBPLACEBO_BUILD_COMMIT
davs2_commit=$DAVS2_BUILD_COMMIT
uavs3d_commit=$UAVS3D_BUILD_COMMIT
avs_patch_commit=$AVS_PATCH_COMMIT
davs2_build=static-bit-depth-10
uavs3d_build=static-8-and-10-bit
davs2_cpu_path=$DAVS2_CPU_PATH
uavs3d_cpu_path=$UAVS3D_CPU_PATH
avs_registration_proof=config-and-static-archive-symbols
target_arch=$TARGET_ARCH
build_type=$BUILD_TYPE
compiler=$COMPILER_VERSION
pdb_guid=$PDB_GUID
EOF
    log "Build metadata written to $ARCH_OUTPUT/build-info.txt"

    for notice in \
        AVS-THIRD-PARTY-NOTICES.txt \
        GPL-2.0.txt \
        GPL-3.0.txt \
        UAVS3D-BSD-3-Clause.txt; do
        if [ ! -f "$WINBUILD_DIR/notices/$notice" ]; then
            err "Required distribution notice is missing: $notice"
        fi
        cp "$WINBUILD_DIR/notices/$notice" "$ARCH_OUTPUT/"
    done
    log "AVS source and license notices copied"

    # Copy ggml/whisper shared libraries. whisper.cpp is now built as
    # BUILD_SHARED_LIBS=ON so af_whisper (static-linked into libmpv-2.dll)
    # and any externally loaded ggml backend dll (ggml-vulkan.dll /
    # ggml-cuda.dll) share a single ggml backend registry living inside
    # ggml-base.dll. These four DLLs MUST be deployed alongside libmpv-2.dll.
    local MINGW_PREFIX_DIR="$BUILD_DIR/${ARCH}-w64-mingw32"
    local GGML_BIN_DIR="$MINGW_PREFIX_DIR/bin"
    local ggml_dll_count=0
    for dll in libwhisper.dll libggml.dll libggml-base.dll libggml-cpu.dll libggml-vulkan.dll \
               whisper.dll ggml.dll ggml-base.dll ggml-cpu.dll ggml-vulkan.dll; do
        if [ -f "$GGML_BIN_DIR/$dll" ]; then
            cp "$GGML_BIN_DIR/$dll" "$ARCH_OUTPUT/"
            ggml_dll_count=$((ggml_dll_count + 1))
            log "  $dll copied"
        fi
    done
    if [ "$ggml_dll_count" -lt 4 ]; then
        err "Only $ggml_dll_count ggml/whisper DLL(s) copied — expected at least 4 (whisper, ggml, ggml-base, ggml-cpu). Check whisper.cmake BUILD_SHARED_LIBS setting."
    fi

    # Copy headers
    local HEADERS_SRC="${MPV_SRC_DIR:-}"
    if [ -z "$HEADERS_SRC" ] || [ ! -d "$HEADERS_SRC/include/mpv" ]; then
        HEADERS_SRC=$(find "$BUILD_DIR" -path "*/mpv-prefix/src/mpv" -maxdepth 5 -type d 2>/dev/null | head -1)
    fi
    if [ -n "$HEADERS_SRC" ] && [ -d "$HEADERS_SRC/include/mpv" ]; then
        cp "$HEADERS_SRC/include/mpv/client.h" "$ARCH_OUTPUT/include/mpv/"
        cp "$HEADERS_SRC/include/mpv/stream_cb.h" "$ARCH_OUTPUT/include/mpv/"
        cp "$HEADERS_SRC/include/mpv/render.h" "$ARCH_OUTPUT/include/mpv/"
        cp "$HEADERS_SRC/include/mpv/render_gl.h" "$ARCH_OUTPUT/include/mpv/"
        cp "$HEADERS_SRC/include/mpv/render_d3d11.h" "$ARCH_OUTPUT/include/mpv/"
        log "Headers copied to $ARCH_OUTPUT/include/mpv/"
    else
        warn "Headers not found, skipping header copy"
    fi

    log "Artifacts for $ARCH:"
    ls -lh "$ARCH_OUTPUT/"
    ls -lh "$ARCH_OUTPUT/include/mpv/" 2>/dev/null || true
}

# =============================================================================
# Main
# =============================================================================
main() {
    local COMMAND="${1:-all}"

    case "$COMMAND" in
        --install-deps)
            install_deps
            ;;
        --patch)
            patch_mpv_cmake
            ;;
        --build)
            patch_mpv_cmake
            build
            ;;
        --collect)
            collect
            ;;
        all)
            patch_mpv_cmake
            build
            collect
            ;;
        *)
            echo "Usage: $0 [--install-deps|--patch|--build|--collect|all]"
            echo ""
            echo "Commands:"
            echo "  --install-deps  Install build prerequisites"
            echo "  --patch         Patch mpv.cmake only"
            echo "  --build         Patch and build"
            echo "  --collect       Collect artifacts to OUTPUT_DIR"
            echo "  all             Patch, build, and collect (default)"
            echo ""
            echo "Required env vars: BUILD_DIR, CLANG_ROOT,"
            echo "  SRC_PACKAGES, RUSTUP_LOC, OUTPUT_DIR, TARGET_ARCH"
            exit 1
            ;;
    esac
}

main "$@"
