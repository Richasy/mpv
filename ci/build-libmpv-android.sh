#!/usr/bin/env bash
set -euo pipefail

# =============================================================================
# Independent Android arm64-v8a (API 35, 16 KB ELF page-aligned) libmpv build
# script for Richasy/mpv CI and local reproducible builds.
#
# Builds into an isolated workspace ($ANDROID_BUILD_ROOT, default
# $HOME/android-mpv-build) and reads $CACHE_SRC_PACKAGES strictly read-only so
# it NEVER mutates Windows build trees, Clang toolchains, or Windows outputs.
# =============================================================================

export PATH="$HOME/.local/bin:/usr/local/bin:/usr/bin:/bin:$PATH"

readonly DEFAULT_ANDROID_FFMPEG_REPO="https://github.com/Richasy/FFmpeg.git"
readonly DEFAULT_ANDROID_FFMPEG_COMMIT="365b2e62cb3df1e7e97131c05ec011df65564b0b"
readonly DEFAULT_ANDROID_LIBPLACEBO_REPO="https://github.com/Richasy/libplacebo.git"
readonly DEFAULT_ANDROID_LIBPLACEBO_COMMIT="c19c28c2811c64f2527b95664243e0143fc6b2ae"
readonly NDK_VERSION="r28b"

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
ANDROID_BUILD_ROOT="${ANDROID_BUILD_ROOT:-$HOME/android-mpv-build}"
NDK_DIR="${NDK_DIR:-$ANDROID_BUILD_ROOT/ndk/android-ndk-${NDK_VERSION}}"
API_LEVEL="${API_LEVEL:-35}"
CACHE_SRC_PACKAGES="${CACHE_SRC_PACKAGES:-$HOME/programs/src_packages}"
MPV_SRC="${MPV_SRC:-$(cd "$SCRIPT_DIR/.." && pwd)}"
FFMPEG_SRC="${FFMPEG_SRC:-}"
LIBPLACEBO_SRC="${LIBPLACEBO_SRC:-}"
ANDROID_FFMPEG_REPO="${ANDROID_FFMPEG_REPO:-$DEFAULT_ANDROID_FFMPEG_REPO}"
ANDROID_FFMPEG_COMMIT="${ANDROID_FFMPEG_COMMIT:-$DEFAULT_ANDROID_FFMPEG_COMMIT}"
ANDROID_LIBPLACEBO_REPO="${ANDROID_LIBPLACEBO_REPO:-$DEFAULT_ANDROID_LIBPLACEBO_REPO}"
ANDROID_LIBPLACEBO_COMMIT="${ANDROID_LIBPLACEBO_COMMIT:-$DEFAULT_ANDROID_LIBPLACEBO_COMMIT}"
OUT_DIR="${OUT_DIR:-${OUTPUT_DIR:-$HOME/programs/libmpv-android-output}}"
JOBS="${JOBS:-$(nproc)}"
REBUILD_TARGET="${1:-${REBUILD_TARGET:-all}}"

TARGET="aarch64-linux-android"
TARGET_API="${TARGET}${API_LEVEL}"

PREFIX="$ANDROID_BUILD_ROOT/prefix/arm64-v8a"
SRC_DIR="$ANDROID_BUILD_ROOT/src"
WORK_DIR="$ANDROID_BUILD_ROOT/work/arm64-v8a"
STAMPS_DIR="$ANDROID_BUILD_ROOT/stamps/arm64-v8a"
LOG_DIR="$ANDROID_BUILD_ROOT/logs"
CROSS_FILE="$WORK_DIR/meson-android-arm64.ini"

mkdir -p "$PREFIX/lib/pkgconfig" "$PREFIX/include" "$SRC_DIR" "$WORK_DIR" "$STAMPS_DIR" "$LOG_DIR" "$OUT_DIR"

ensure_ndk() {
    if [[ -x "$NDK_DIR/toolchains/llvm/prebuilt/linux-x86_64/bin/${TARGET_API}-clang" ]]; then
        return 0
    fi
    echo "[android-mpv] Installing Android NDK ${NDK_VERSION} into $NDK_DIR..."
    local ndk_parent zip_path
    ndk_parent="$(dirname "$NDK_DIR")"
    mkdir -p "$ndk_parent"
    zip_path="$ndk_parent/android-ndk-${NDK_VERSION}-linux.zip"
    curl -fsSL --retry 3 --retry-delay 5 \
        "https://dl.google.com/android/repository/android-ndk-${NDK_VERSION}-linux.zip" \
        -o "$zip_path"
    unzip -q "$zip_path" -d "$ndk_parent"
    rm -f "$zip_path"
}

ensure_ndk

TOOLCHAIN="$NDK_DIR/toolchains/llvm/prebuilt/linux-x86_64"
SYSROOT="$TOOLCHAIN/sysroot"
CMAKE_TOOLCHAIN="$NDK_DIR/build/cmake/android.toolchain.cmake"

export CC="$TOOLCHAIN/bin/${TARGET_API}-clang"
export CXX="$TOOLCHAIN/bin/${TARGET_API}-clang++"
export AR="$TOOLCHAIN/bin/llvm-ar"
export NM="$TOOLCHAIN/bin/llvm-nm"
export RANLIB="$TOOLCHAIN/bin/llvm-ranlib"
export STRIP="$TOOLCHAIN/bin/llvm-strip"
export READELF="$TOOLCHAIN/bin/llvm-readelf"
export PKG_CONFIG_LIBDIR="$PREFIX/lib/pkgconfig:$PREFIX/share/pkgconfig"
export PKG_CONFIG_PATH="$PREFIX/lib/pkgconfig:$PREFIX/share/pkgconfig"
unset PKG_CONFIG_SYSROOT_DIR || true

COMMON_FLAGS="-O3 -fPIC"
COMMON_LDFLAGS="-Wl,-z,max-page-size=16384 -Wl,-z,common-page-size=16384 -L${PREFIX}/lib"

echo "[android-mpv] Build root: $ANDROID_BUILD_ROOT"
echo "[android-mpv] NDK:        $NDK_DIR (API $API_LEVEL, $TARGET)"
echo "[android-mpv] Output:     $OUT_DIR"
echo "[android-mpv] Jobs:       $JOBS | Target: $REBUILD_TARGET"

if [[ ! -x "$CC" ]]; then
    echo "ERROR: NDK compiler not found at $CC" >&2
    exit 1
fi

write_meson_cross() {
    cat > "$CROSS_FILE" <<EOF
[binaries]
c = '$CC'
cpp = '$CXX'
ar = '$AR'
strip = '$STRIP'
pkg-config = '/usr/bin/pkg-config'
cmake = '/usr/bin/cmake'

[built-in options]
c_args = ['-O3', '-fPIC', '-I${PREFIX}/include']
cpp_args = ['-O3', '-fPIC', '-I${PREFIX}/include']
c_link_args = ['-Wl,-z,max-page-size=16384', '-Wl,-z,common-page-size=16384', '-L${PREFIX}/lib']
cpp_link_args = ['-Wl,-z,max-page-size=16384', '-Wl,-z,common-page-size=16384', '-L${PREFIX}/lib']

[properties]
pkg_config_libdir = '${PREFIX}/lib/pkgconfig:${PREFIX}/share/pkgconfig'

[host_machine]
system = 'android'
cpu_family = 'aarch64'
cpu = 'armv8-a'
endian = 'little'
EOF
}

write_meson_cross

seed_src() {
    local name="$1"
    local cache_name="$2"
    local git_url="$3"
    local git_ref="$4"
    local dest="$SRC_DIR/$name"

    if [[ -d "$dest" && -f "$dest/.seeded" ]]; then
        return 0
    fi

    rm -rf "$dest"
    if [[ -n "$cache_name" && -d "$CACHE_SRC_PACKAGES/$cache_name" ]]; then
        echo "[seed] Copying read-only cache $cache_name -> $dest"
        mkdir -p "$dest"
        rsync -a "$CACHE_SRC_PACKAGES/$cache_name/" "$dest/"
    else
        echo "[seed] Cloning $git_url ($git_ref) -> $dest"
        git clone --filter=tree:0 --quiet "$git_url" "$dest"
        if [[ -n "$git_ref" ]]; then
            git -C "$dest" checkout --quiet "$git_ref"
        fi
    fi
    touch "$dest/.seeded"
}

sync_worktree() {
    local name="$1"
    local src="$2"
    local dest="$SRC_DIR/$name"
    echo "[sync] Snapshotting $src -> $dest"
    mkdir -p "$dest"
    rsync -a --delete \
        --exclude='/.git' \
        --exclude='/build' \
        --exclude='/out' \
        "$src/" "$dest/"
    python3 - "$dest" <<'PY'
import os, sys

root = sys.argv[1]
converted = 0
for dirpath, _, filenames in os.walk(root):
    for fn in filenames:
        path = os.path.join(dirpath, fn)
        if os.path.islink(path):
            continue
        try:
            with open(path, 'rb') as f:
                data = f.read()
        except OSError:
            continue
        if b'\x00' in data or b'\r\n' not in data:
            continue
        new_data = data.replace(b'\r\n', b'\n')
        st = os.stat(path)
        with open(path, 'wb') as f:
            f.write(new_data)
        os.chmod(path, st.st_mode)
        converted += 1
if converted:
    print(f"[sync] Normalized CRLF -> LF in {converted} text files under {root}")
PY
    if [[ -f "$dest/configure" ]]; then
        chmod +x "$dest/configure"
    fi
    find "$dest" -maxdepth 3 -name '*.sh' -exec chmod +x {} + 2>/dev/null || true
}

prepare_git_checkout() {
    local name="$1"
    local repo_url="$2"
    local commit="$3"
    local repo_dir="$SRC_DIR/${name}-git"
    if [[ ! -d "$repo_dir/.git" ]]; then
        rm -rf "$repo_dir"
        echo "[git] Cloning $repo_url -> $repo_dir"
        git clone --filter=tree:0 --no-checkout --quiet "$repo_url" "$repo_dir"
    fi
    git -C "$repo_dir" remote set-url origin "$repo_url"
    if ! git -C "$repo_dir" cat-file -e "${commit}^{commit}" 2>/dev/null; then
        echo "[git] Fetching $commit from $repo_url"
        git -C "$repo_dir" fetch --depth=1 origin "$commit" 2>/dev/null || \
            git -C "$repo_dir" fetch origin
    fi
    git -C "$repo_dir" checkout --force --detach --quiet "$commit"
    git -C "$repo_dir" clean -fdx --quiet
    sync_worktree "$name" "$repo_dir"
}

stamp_done() {
    [[ -f "$STAMPS_DIR/$1.done" ]]
}

mark_done() {
    touch "$STAMPS_DIR/$1.done"
    echo "[ok] $1"
}

cmake_build() {
    local name="$1"
    local src="$2"
    shift 2
    local bdir="$WORK_DIR/$name"
    rm -rf "$bdir"
    cmake -S "$src" -B "$bdir" -G Ninja \
        -DCMAKE_TOOLCHAIN_FILE="$CMAKE_TOOLCHAIN" \
        -DANDROID_ABI=arm64-v8a \
        -DANDROID_PLATFORM="android-${API_LEVEL}" \
        -DANDROID_STL=c++_shared \
        -DCMAKE_BUILD_TYPE=Release \
        -DCMAKE_INSTALL_PREFIX="$PREFIX" \
        -DCMAKE_FIND_ROOT_PATH="$PREFIX" \
        -DCMAKE_PREFIX_PATH="$PREFIX" \
        -DCMAKE_POLICY_VERSION_MINIMUM=3.5 \
        -DCMAKE_C_FLAGS="$COMMON_FLAGS -I${PREFIX}/include" \
        -DCMAKE_CXX_FLAGS="$COMMON_FLAGS -I${PREFIX}/include" \
        -DCMAKE_SHARED_LINKER_FLAGS="$COMMON_LDFLAGS" \
        -DCMAKE_EXE_LINKER_FLAGS="$COMMON_LDFLAGS" \
        "$@"
    ninja -C "$bdir" -j"$JOBS"
    ninja -C "$bdir" install
}

meson_build_static() {
    local name="$1"
    local src="$2"
    shift 2
    local bdir="$WORK_DIR/$name"
    rm -rf "$bdir"
    meson setup "$bdir" "$src" \
        --cross-file="$CROSS_FILE" \
        --prefix="$PREFIX" \
        --libdir=lib \
        --buildtype=release \
        --default-library=static \
        "$@"
    ninja -C "$bdir" -j"$JOBS"
    ninja -C "$bdir" install
}

build_deps() {
    # 1. Vulkan-Headers (>= 1.4.309) + vk.xml + vulkan.pc
    if ! stamp_done vulkan-header; then
        seed_src vulkan-header vulkan-header "https://github.com/KhronosGroup/Vulkan-Headers.git" "main"
        cmake_build vulkan-header "$SRC_DIR/vulkan-header" \
            -DVULKAN_HEADERS_ENABLE_TESTS=OFF \
            -DVULKAN_HEADERS_ENABLE_MODULE=OFF
        local vk_ver
        vk_ver="$(grep -m1 '#define VK_HEADER_VERSION ' "$PREFIX/include/vulkan/vulkan_core.h" | awk '{print $3}')"
        cat > "$PREFIX/lib/pkgconfig/vulkan.pc" <<EOF
prefix=${PREFIX}
includedir=\${prefix}/include

Name: Vulkan-Loader
Description: Android Vulkan Loader (NDK sysroot) with Khronos Vulkan-Headers
Version: 1.4.${vk_ver:-372}
Libs: -lvulkan
Cflags: -I\${includedir}
EOF
        mark_done vulkan-header
    fi

    # 2. zlib (zlib-ng compat static)
    if ! stamp_done zlib; then
        seed_src zlib zlib "https://github.com/zlib-ng/zlib-ng.git" "develop"
        cmake_build zlib "$SRC_DIR/zlib" \
            -DBUILD_SHARED_LIBS=OFF \
            -DZLIB_COMPAT=ON \
            -DZLIB_ENABLE_TESTS=OFF \
            -DWITH_GTEST=OFF
        mark_done zlib
    fi

    # 3. libiconv
    if ! stamp_done libiconv; then
        local iconv_src="$SRC_DIR/libiconv-unpacked"
        if [[ ! -d "$iconv_src" ]]; then
            mkdir -p "$iconv_src"
            local tgz="$CACHE_SRC_PACKAGES/libiconv/libiconv-1.18.tar.gz"
            if [[ -f "$tgz" ]]; then
                tar -xzf "$tgz" -C "$iconv_src" --strip-components=1
            else
                curl -fsSL "https://ftp.gnu.org/pub/gnu/libiconv/libiconv-1.18.tar.gz" | tar -xz -C "$iconv_src" --strip-components=1
            fi
        fi
        local bdir="$WORK_DIR/libiconv"
        rm -rf "$bdir" && mkdir -p "$bdir"
        (
            cd "$bdir"
            CFLAGS="$COMMON_FLAGS" LDFLAGS="$COMMON_LDFLAGS" \
            "$iconv_src/configure" \
                --host="$TARGET" \
                --prefix="$PREFIX" \
                --disable-shared \
                --enable-static \
                --disable-nls \
                --enable-extra-encodings
            make -j"$JOBS"
            make install
        )
        mark_done libiconv
    fi

    # 4. expat
    if ! stamp_done expat; then
        seed_src expat expat "https://github.com/libexpat/libexpat.git" "master"
        cmake_build expat "$SRC_DIR/expat/expat" \
            -DEXPAT_SHARED_LIBS=OFF \
            -DEXPAT_BUILD_TOOLS=OFF \
            -DEXPAT_BUILD_EXAMPLES=OFF \
            -DEXPAT_BUILD_TESTS=OFF \
            -DEXPAT_BUILD_DOCS=OFF
        mark_done expat
    fi

    # 5. libpng
    if ! stamp_done libpng; then
        seed_src libpng libpng "https://github.com/glennrp/libpng.git" "libpng16"
        cmake_build libpng "$SRC_DIR/libpng" \
            -DPNG_SHARED=OFF \
            -DPNG_STATIC=ON \
            -DPNG_TESTS=OFF \
            -DPNG_TOOLS=OFF \
            -DPNG_HARDWARE_OPTIMIZATIONS=ON \
            -DZLIB_LIBRARY="$PREFIX/lib/libz.a" \
            -DZLIB_INCLUDE_DIR="$PREFIX/include"
        mark_done libpng
    fi

    # 6. freetype2
    if ! stamp_done freetype2; then
        seed_src freetype2 freetype2 "https://github.com/freetype/freetype.git" "master"
        meson_build_static freetype2 "$SRC_DIR/freetype2" \
            -Dbrotli=disabled \
            -Dbzip2=disabled \
            -Dharfbuzz=disabled \
            -Dpng=enabled \
            -Dzlib=enabled \
            -Dtests=disabled
        mark_done freetype2
    fi

    # 7. fribidi
    if ! stamp_done fribidi; then
        seed_src fribidi fribidi "https://github.com/fribidi/fribidi.git" "master"
        meson_build_static fribidi "$SRC_DIR/fribidi" \
            -Ddocs=false \
            -Dtests=false \
            -Dbin=false
        mark_done fribidi
    fi

    # 8. harfbuzz
    if ! stamp_done harfbuzz; then
        seed_src harfbuzz harfbuzz "https://github.com/harfbuzz/harfbuzz.git" "main"
        meson_build_static harfbuzz "$SRC_DIR/harfbuzz" \
            -Dfreetype=enabled \
            -Dglib=disabled \
            -Dgobject=disabled \
            -Dcairo=disabled \
            -Dicu=disabled \
            -Dchafa=disabled \
            -Dtests=disabled \
            -Ddocs=disabled \
            -Dintrospection=disabled \
            -Dutilities=disabled
        mark_done harfbuzz
    fi

    # 9. libunibreak
    if ! stamp_done libunibreak; then
        seed_src libunibreak libunibreak "https://github.com/adah1972/libunibreak.git" "master"
        (
            cd "$SRC_DIR/libunibreak"
            if [[ ! -f configure ]]; then
                autoreconf -fi
            fi
        )
        local bdir="$WORK_DIR/libunibreak"
        rm -rf "$bdir" && mkdir -p "$bdir"
        (
            cd "$bdir"
            CFLAGS="$COMMON_FLAGS" LDFLAGS="$COMMON_LDFLAGS" \
            "$SRC_DIR/libunibreak/configure" \
                --host="$TARGET" \
                --prefix="$PREFIX" \
                --disable-shared \
                --enable-static
            make -j"$JOBS"
            make install
        )
        mark_done libunibreak
    fi

    # 10. fontconfig (configured for Android system font directories)
    if ! stamp_done fontconfig; then
        seed_src fontconfig fontconfig "https://gitlab.freedesktop.org/fontconfig/fontconfig.git" "main"
        sed -i 's/both_libraries/library/g' "$SRC_DIR/fontconfig/src/meson.build"
        meson_build_static fontconfig "$SRC_DIR/fontconfig" \
            -Ddoc=disabled \
            -Dtests=disabled \
            -Dtools=disabled \
            -Dcache-build=disabled \
            -Dnls=disabled \
            -Diconv=enabled \
            -Dxml-backend=expat \
            -Ddefault-fonts-dirs="['/system/fonts','/product/fonts','/system_ext/fonts','/vendor/fonts']"
        mark_done fontconfig
    fi

    # 11. libass
    if ! stamp_done libass; then
        seed_src libass libass "https://github.com/libass/libass.git" "master"
        meson_build_static libass "$SRC_DIR/libass" \
            -Dfontconfig=enabled \
            -Ddirectwrite=disabled \
            -Dcoretext=disabled \
            -Dasm=enabled \
            -Dlibunibreak=enabled \
            -Dtest=disabled \
            -Dcompare=disabled \
            -Dprofile=disabled \
            -Dfuzz=disabled \
            -Dcheckasm=disabled
        mark_done libass
    fi

    # 12. OpenSSL (android-arm64 static)
    if ! stamp_done openssl; then
        seed_src openssl openssl "https://github.com/openssl/openssl.git" "master"
        local bdir="$WORK_DIR/openssl"
        rm -rf "$bdir" && mkdir -p "$bdir/apps/include" "$SRC_DIR/openssl/apps/include"
        (
            cd "$bdir"
            export ANDROID_NDK_ROOT="$NDK_DIR"
            export PATH="$TOOLCHAIN/bin:$PATH"
            "$SRC_DIR/openssl/Configure" android-arm64 \
                "-D__ANDROID_API__=${API_LEVEL}" \
                --prefix="$PREFIX" \
                --openssldir=/apex/com.android.conscrypt \
                --libdir=lib \
                no-shared \
                no-tests \
                no-ui-console \
                no-apps
            make -j"$JOBS" build_libs
            make install_dev
        )
        mark_done openssl
    fi

    # 13. curl (with Richasy IP-family preference patch)
    if ! stamp_done curl; then
        seed_src curl curl "https://github.com/curl/curl.git" "eaa9103225bff16bdf1bb2842f312897b1342e85"
        local curl_patch="$MPV_SRC/ci/winbuild/packages/curl-0001-ip-family-preference.patch"
        (
            cd "$SRC_DIR/curl"
            if [[ -f "$curl_patch" ]] && ! grep -q "CURL_IPRESOLVE_V4_PREFERRED" include/curl/curl.h; then
                git apply "$curl_patch"
            fi
            if [[ ! -f configure ]]; then
                autoreconf -fi
            fi
        )
        local bdir="$WORK_DIR/curl"
        rm -rf "$bdir" && mkdir -p "$bdir"
        (
            cd "$bdir"
            CFLAGS="$COMMON_FLAGS -I${PREFIX}/include" \
            LDFLAGS="$COMMON_LDFLAGS" \
            LIBS="-lssl -lcrypto -lz" \
            "$SRC_DIR/curl/configure" \
                --host="$TARGET" \
                --prefix="$PREFIX" \
                --disable-shared \
                --enable-static \
                --with-openssl="$PREFIX" \
                --without-ca-bundle \
                --with-ca-path=/apex/com.android.conscrypt/cacerts \
                --with-zlib="$PREFIX" \
                --without-libpsl \
                --without-zstd \
                --without-brotli \
                --without-nghttp2 \
                --without-libidn2 \
                --disable-ldap \
                --disable-ldaps \
                --disable-manual \
                --disable-docs \
                --disable-curl-tool
            make -j"$JOBS"
            make install
        )
        mark_done curl
    fi

    # 14. xxhash
    if ! stamp_done xxhash; then
        seed_src xxhash xxhash "https://github.com/Cyan4973/xxHash.git" "dev"
        (
            cd "$SRC_DIR/xxhash"
            "$CC" $COMMON_FLAGS -c xxhash.c -o "$WORK_DIR/xxhash.o"
            "$AR" rcs "$PREFIX/lib/libxxhash.a" "$WORK_DIR/xxhash.o"
            cp xxhash.h xxh3.h "$PREFIX/include/"
            local ver
            ver="$(awk '/XXH_VERSION_MAJOR/{maj=$3} /XXH_VERSION_MINOR/{min=$3} /XXH_VERSION_RELEASE/{rel=$3} END{printf "%s.%s.%s", maj, min, rel}' xxhash.h)"
            cat > "$PREFIX/lib/pkgconfig/libxxhash.pc" <<EOF
prefix=${PREFIX}
libdir=\${prefix}/lib
includedir=\${prefix}/include

Name: xxhash
Description: extremely fast hash algorithm
Version: ${ver:-0.8.3}
Libs: -L\${libdir} -lxxhash
Cflags: -I\${includedir}
EOF
        )
        mark_done xxhash
    fi

    # 15. dav1d
    if ! stamp_done dav1d; then
        seed_src dav1d dav1d "https://code.videolan.org/videolan/dav1d.git" "master"
        meson_build_static dav1d "$SRC_DIR/dav1d" \
            -Denable_tools=false \
            -Denable_tests=false \
            -Denable_examples=false \
            -Denable_asm=true
        mark_done dav1d
    fi

    # 16. lcms2
    if ! stamp_done lcms2; then
        seed_src lcms2 lcms2 "https://github.com/mm2/Little-CMS.git" "master"
        meson_build_static lcms2 "$SRC_DIR/lcms2" \
            -Dtests=disabled \
            -Dutils=false \
            -Djpeg=disabled \
            -Dtiff=disabled
        mark_done lcms2
    fi

    # 17. uchardet
    if ! stamp_done uchardet; then
        seed_src uchardet uchardet "https://gitlab.freedesktop.org/uchardet/uchardet.git" "master"
        cmake_build uchardet "$SRC_DIR/uchardet" \
            -DBUILD_SHARED_LIBS=OFF \
            -DBUILD_STATIC=ON \
            -DBUILD_BINARY=OFF \
            -DCHECK_SSE2=OFF
        mark_done uchardet
    fi

    # 18. libxml2
    if ! stamp_done libxml2; then
        seed_src libxml2 libxml2 "https://github.com/GNOME/libxml2.git" "master"
        cmake_build libxml2 "$SRC_DIR/libxml2" \
            -DBUILD_SHARED_LIBS=OFF \
            -DLIBXML2_WITH_ICONV=OFF \
            -DLIBXML2_WITH_LZMA=OFF \
            -DLIBXML2_WITH_PYTHON=OFF \
            -DLIBXML2_WITH_TESTS=OFF \
            -DLIBXML2_WITH_PROGRAMS=OFF \
            -DLIBXML2_WITH_ZLIB=ON \
            -DZLIB_LIBRARY="$PREFIX/lib/libz.a" \
            -DZLIB_INCLUDE_DIR="$PREFIX/include"
        mark_done libxml2
    fi

    # 19. libudfread + libbluray
    if ! stamp_done libudfread; then
        seed_src libudfread libudfread "https://code.videolan.org/videolan/libudfread.git" "master"
        meson_build_static libudfread "$SRC_DIR/libudfread"
        mark_done libudfread
    fi

    if ! stamp_done libbluray; then
        seed_src libbluray libbluray "https://code.videolan.org/videolan/libbluray.git" "master"
        meson_build_static libbluray "$SRC_DIR/libbluray" \
            -Denable_docs=false \
            -Denable_tools=false \
            -Denable_devtools=false \
            -Denable_examples=false \
            -Dbdj_jar=disabled \
            -Dembed_udfread=false \
            -Dfontconfig=enabled \
            -Dfreetype=enabled \
            -Dlibxml2=enabled
        mark_done libbluray
    fi

    # 20. shaderc (glslang + spirv-headers + spirv-tools)
    if ! stamp_done shaderc; then
        seed_src shaderc shaderc "https://github.com/google/shaderc.git" "main"
        seed_src glslang glslang "https://github.com/KhronosGroup/glslang.git" "main"
        seed_src spirv-headers spirv-headers "https://github.com/KhronosGroup/SPIRV-Headers.git" "main"
        seed_src spirv-tools spirv-tools "https://github.com/KhronosGroup/SPIRV-Tools.git" "main"
        rm -rf "$SRC_DIR/shaderc/third_party/glslang" \
               "$SRC_DIR/shaderc/third_party/spirv-headers" \
               "$SRC_DIR/shaderc/third_party/spirv-tools"
        ln -s "$SRC_DIR/glslang" "$SRC_DIR/shaderc/third_party/glslang"
        ln -s "$SRC_DIR/spirv-headers" "$SRC_DIR/shaderc/third_party/spirv-headers"
        ln -s "$SRC_DIR/spirv-tools" "$SRC_DIR/shaderc/third_party/spirv-tools"

        local bdir="$WORK_DIR/shaderc"
        rm -rf "$bdir"
        cmake -S "$SRC_DIR/shaderc" -B "$bdir" -G Ninja \
            -DCMAKE_TOOLCHAIN_FILE="$CMAKE_TOOLCHAIN" \
            -DANDROID_ABI=arm64-v8a \
            -DANDROID_PLATFORM="android-${API_LEVEL}" \
            -DANDROID_STL=c++_shared \
            -DCMAKE_BUILD_TYPE=Release \
            -DCMAKE_INSTALL_PREFIX="$PREFIX" \
            -DCMAKE_POLICY_VERSION_MINIMUM=3.5 \
            -DBUILD_SHARED_LIBS=OFF \
            -DSHADERC_SKIP_TESTS=ON \
            -DSHADERC_SKIP_EXAMPLES=ON \
            -DSHADERC_SKIP_EXECUTABLES=ON \
            -DSHADERC_SKIP_COPYRIGHT_CHECK=ON \
            -DSPIRV_SKIP_EXECUTABLES=ON \
            -DSPIRV_SKIP_TESTS=ON \
            -DENABLE_GLSLANG_BINARIES=OFF \
            -DSPIRV_TOOLS_BUILD_STATIC=ON \
            -DSPIRV_TOOLS_LIBRARY_TYPE=STATIC \
            -DCMAKE_CXX_FLAGS="$COMMON_FLAGS -std=c++17"
        ninja -C "$bdir" -j"$JOBS" shaderc_combined
        mkdir -p "$PREFIX/include/shaderc"
        cp -r "$SRC_DIR/shaderc/libshaderc/include/shaderc/." "$PREFIX/include/shaderc/"
        cp "$bdir/libshaderc/libshaderc_combined.a" "$PREFIX/lib/libshaderc_combined.a"
        cat > "$PREFIX/lib/pkgconfig/shaderc.pc" <<EOF
prefix=${PREFIX}
libdir=\${prefix}/lib
includedir=\${prefix}/include

Name: shaderc
Description: Tools and library for Vulkan shader compilation
Version: 2025.1
Libs: -L\${libdir} -lshaderc_combined -lc++_shared
Cflags: -I\${includedir}
EOF
        mark_done shaderc
    fi

    # 21. spirv-cross
    if ! stamp_done spirv-cross; then
        seed_src spirv-cross spirv-cross "https://github.com/KhronosGroup/SPIRV-Cross.git" "main"
        cmake_build spirv-cross "$SRC_DIR/spirv-cross" \
            -DBUILD_SHARED_LIBS=OFF \
            -DSPIRV_CROSS_STATIC=ON \
            -DSPIRV_CROSS_SHARED=OFF \
            -DSPIRV_CROSS_CLI=OFF \
            -DSPIRV_CROSS_ENABLE_TESTS=OFF \
            -DSPIRV_CROSS_ENABLE_C_API=ON \
            -DSPIRV_CROSS_ENABLE_GLSL=ON \
            -DSPIRV_CROSS_ENABLE_HLSL=OFF \
            -DSPIRV_CROSS_ENABLE_MSL=OFF \
            -DSPIRV_CROSS_ENABLE_CPP=OFF \
            -DSPIRV_CROSS_ENABLE_REFLECT=ON
        if [[ -f "$PREFIX/lib/pkgconfig/spirv-cross-c.pc" ]]; then
            cp "$PREFIX/lib/pkgconfig/spirv-cross-c.pc" "$PREFIX/lib/pkgconfig/spirv-cross.pc"
            if ! grep -q "lc++_shared" "$PREFIX/lib/pkgconfig/spirv-cross.pc"; then
                sed -i 's/^Libs:/Libs: -lc++_shared /' "$PREFIX/lib/pkgconfig/spirv-cross.pc"
            fi
        fi
        mark_done spirv-cross
    fi

    # glad & fast_float for libplacebo
    seed_src glad glad "https://github.com/Dav1dde/glad.git" "v2.0.8"
    seed_src fast_float fast_float "https://github.com/fastfloat/fast_float.git" "main"
}

build_libplacebo() {
    if [[ -n "$LIBPLACEBO_SRC" ]]; then
        sync_worktree libplacebo "$LIBPLACEBO_SRC"
    else
        prepare_git_checkout libplacebo "$ANDROID_LIBPLACEBO_REPO" "$ANDROID_LIBPLACEBO_COMMIT"
    fi
    rm -rf "$SRC_DIR/libplacebo/3rdparty/glad" "$SRC_DIR/libplacebo/3rdparty/fast_float"
    ln -s "$SRC_DIR/glad" "$SRC_DIR/libplacebo/3rdparty/glad"
    ln -s "$SRC_DIR/fast_float" "$SRC_DIR/libplacebo/3rdparty/fast_float"

    meson_build_static libplacebo "$SRC_DIR/libplacebo" \
        -Dvulkan=enabled \
        -Dopengl=enabled \
        -Dshaderc=enabled \
        -Dglslang=disabled \
        -Dlcms=enabled \
        -Ddovi=enabled \
        -Dlibdovi=disabled \
        -Dxxhash=enabled \
        -Dd3d11=disabled \
        -Dvulkan-registry="$PREFIX/share/vulkan/registry/vk.xml" \
        -Ddemos=false \
        -Dtests=false \
        -Dbench=false \
        -Dfuzz=false
    mark_done libplacebo
}

build_ffmpeg() {
    if [[ -n "$FFMPEG_SRC" ]]; then
        sync_worktree ffmpeg "$FFMPEG_SRC"
    else
        prepare_git_checkout ffmpeg "$ANDROID_FFMPEG_REPO" "$ANDROID_FFMPEG_COMMIT"
    fi
    local bdir="$WORK_DIR/ffmpeg"
    rm -rf "$bdir" && mkdir -p "$bdir"
    (
        cd "$bdir"
        "$SRC_DIR/ffmpeg/configure" \
            --prefix="$PREFIX" \
            --arch=aarch64 \
            --cpu=armv8-a \
            --target-os=android \
            --enable-cross-compile \
            --cc="$CC" \
            --cxx="$CXX" \
            --ar="$AR" \
            --nm="$NM" \
            --ranlib="$RANLIB" \
            --strip="$STRIP" \
            --pkg-config=/usr/bin/pkg-config \
            --pkg-config-flags="--static" \
            --enable-pic \
            --enable-neon \
            --enable-asm \
            --disable-shared \
            --enable-static \
            --enable-gpl \
            --enable-version3 \
            --enable-jni \
            --enable-mediacodec \
            --enable-vulkan \
            --enable-openssl \
            --enable-libdav1d \
            --enable-libxml2 \
            --enable-zlib \
            --disable-programs \
            --disable-doc \
            --disable-avdevice \
            --disable-encoders \
            --enable-encoder=png,mjpeg \
            --disable-muxers \
            --disable-vdpau \
            --disable-vaapi \
            --disable-videotoolbox \
            --disable-cuda \
            --disable-cuvid \
            --disable-nvenc \
            --disable-nvdec \
            --extra-cflags="$COMMON_FLAGS -I${PREFIX}/include -Wno-error=int-conversion" \
            --extra-ldflags="$COMMON_LDFLAGS" \
            --extra-libs="-lm -lz"
        make -j"$JOBS"
        make install
    )
    mark_done ffmpeg
}

resolve_commit() {
    local dir="$1"
    local fallback="$2"
    if [[ -n "$dir" && -d "$dir/.git" ]]; then
        git -C "$dir" rev-parse HEAD 2>/dev/null || echo "$fallback"
    else
        echo "$fallback"
    fi
}

verify_artifact() {
    local so_file="$1"
    echo "[verify] Checking 16 KB ELF page alignment on $so_file"
    local bad_align
    bad_align="$("$READELF" -l "$so_file" | awk '$1=="LOAD" { align=$NF; if (align != "0x4000" && align != "0x8000" && align != "0x10000") print $0 }')"
    if [[ -n "$bad_align" ]]; then
        echo "ERROR: Non-16KB PT_LOAD alignment detected in $so_file:" >&2
        echo "$bad_align" >&2
        exit 1
    fi
    "$READELF" -l "$so_file" | grep -E 'Type|LOAD|GNU_RELRO'

    if [[ "$(basename "$so_file")" == "libmpv.so" ]]; then
        echo "[verify] Checking DT_SONAME and DT_NEEDED on $so_file"
        local soname
        soname="$("$READELF" -d "$so_file" | awk '/\(SONAME\)/ {print $NF}')"
        echo "  SONAME: $soname"
        if [[ "$soname" != "[libmpv.so]" ]]; then
            echo "ERROR: Expected SONAME [libmpv.so], got $soname" >&2
            exit 1
        fi
        "$READELF" -d "$so_file" | grep '(NEEDED)'

        echo "[verify] Checking required exported symbols on $so_file"
        local syms
        syms="$("$NM" -D --defined-only "$so_file")"
        for required in mpv_create mpv_initialize mpv_command_async mpv_wait_event mpv_set_option_string mpv_get_property_string av_jni_set_java_vm; do
            if ! grep -qw "$required" <<< "$syms"; then
                echo "ERROR: Missing required exported symbol '$required' in $so_file" >&2
                exit 1
            fi
        done
        echo "[verify] All required symbols present and 16 KB aligned ($(stat -c%s "$so_file") bytes)."
    fi
}

build_mpv() {
    sync_worktree mpv "$MPV_SRC"
    local bdir="$WORK_DIR/mpv"
    rm -rf "$bdir"
    meson setup "$bdir" "$SRC_DIR/mpv" \
        --cross-file="$CROSS_FILE" \
        --prefix="$PREFIX" \
        --libdir=lib \
        --default-library=shared \
        -Doptimization=3 \
        -Db_ndebug=true \
        -Dlibmpv=true \
        -Dcplayer=false \
        -Dandroid-media-ndk=enabled \
        -Dvulkan=enabled \
        -Dshaderc=disabled \
        -Degl-android=enabled \
        -Dgl=enabled \
        -Daudiotrack=enabled \
        -Daaudio=enabled \
        -Dopensles=enabled \
        -Dlibcurl=enabled \
        -Duchardet=enabled \
        -Dlcms2=enabled \
        -Dspirv-cross=disabled \
        -Dlibbluray=enabled \
        -Diconv=enabled \
        -Dzlib=enabled \
        -Dd3d11=disabled \
        -Dwasapi=disabled \
        -Ddlssnr=disabled \
        -Drife=disabled \
        -Dsub-ocr=disabled \
        -Dlua=disabled \
        -Djavascript=disabled \
        -Dlibarchive=disabled \
        -Ddvdnav=disabled \
        -Drubberband=disabled \
        -Dopenal=disabled \
        -Dsubrandr=disabled \
        -Dpdf-build=disabled \
        -Dmanpage-build=disabled \
        -Dhtml-build=disabled \
        -Dtests=false \
        -Dc_args="-O3 -fPIC -I${PREFIX}/include -Wno-error=int-conversion" \
        -Dc_link_args="-Wl,-z,max-page-size=16384 -Wl,-z,common-page-size=16384 -Wl,-soname,libmpv.so -Wl,--export-dynamic-symbol=av_jni_set_java_vm -L${PREFIX}/lib -lc++_shared -llog"
    ninja -C "$bdir" -j"$JOBS"
    ninja -C "$bdir" install

    local built_so
    built_so="$(readlink -f "$bdir/libmpv.so")"
    if [[ ! -f "$built_so" ]]; then
        echo "ERROR: libmpv.so not found in $bdir" >&2
        exit 1
    fi

    local abi_out="$OUT_DIR/arm64-v8a"
    rm -rf "$abi_out"
    mkdir -p "$abi_out/include/mpv" "$abi_out/include/libavcodec"
    cp "$built_so" "$abi_out/libmpv.so"
    "$STRIP" --strip-unneeded "$abi_out/libmpv.so"

    cp "$SRC_DIR/mpv/include/mpv/client.h" \
       "$SRC_DIR/mpv/include/mpv/render.h" \
       "$SRC_DIR/mpv/include/mpv/render_gl.h" \
       "$SRC_DIR/mpv/include/mpv/stream_cb.h" \
       "$abi_out/include/mpv/"
    cp "$PREFIX/include/libavcodec/jni.h" "$abi_out/include/libavcodec/jni.h"

    verify_artifact "$abi_out/libmpv.so"
    verify_artifact "$SYSROOT/usr/lib/aarch64-linux-android/libc++_shared.so"

    local mpv_commit ffmpeg_commit lp_commit so_size so_sha built_utc
    mpv_commit="${MPV_COMMIT:-$(resolve_commit "$MPV_SRC" "unknown")}"
    ffmpeg_commit="$(resolve_commit "$FFMPEG_SRC" "$ANDROID_FFMPEG_COMMIT")"
    lp_commit="$(resolve_commit "$LIBPLACEBO_SRC" "$ANDROID_LIBPLACEBO_COMMIT")"
    so_size="$(stat -c%s "$abi_out/libmpv.so")"
    so_sha="$(sha256sum "$abi_out/libmpv.so" | awk '{print $1}')"
    built_utc="$(date -u +%Y-%m-%dT%H:%M:%SZ)"

    cat > "$abi_out/build-info.txt" <<EOF
mpv_commit=${mpv_commit}
ffmpeg_commit=${ffmpeg_commit}
libplacebo_commit=${lp_commit}
target_arch=arm64-v8a
api_level=${API_LEVEL}
page_size_bytes=16384
build_type=release
libmpv_size=${so_size}
libmpv_sha256=${so_sha}
built_at_utc=${built_utc}
EOF
    cat "$abi_out/build-info.txt"
    mark_done mpv
}

case "$REBUILD_TARGET" in
    all)
        build_deps
        build_libplacebo
        build_ffmpeg
        build_mpv
        ;;
    deps)
        build_deps
        ;;
    libplacebo)
        build_libplacebo
        ;;
    ffmpeg)
        build_ffmpeg
        ;;
    mpv)
        build_mpv
        ;;
    core)
        build_libplacebo
        build_ffmpeg
        build_mpv
        ;;
    *)
        echo "ERROR: Unknown target '$REBUILD_TARGET' (expected: all|deps|libplacebo|ffmpeg|mpv|core)" >&2
        exit 1
        ;;
esac
