set(ffmpeg_git_repo "https://github.com/Richasy/FFmpeg.git")
if(DEFINED ENV{FFMPEG_REPO} AND NOT "$ENV{FFMPEG_REPO}" STREQUAL "")
    set(ffmpeg_git_repo "$ENV{FFMPEG_REPO}")
endif()

set(ffmpeg_git_tag master)
if(DEFINED ENV{FFMPEG_COMMIT} AND NOT "$ENV{FFMPEG_COMMIT}" STREQUAL "")
    set(ffmpeg_git_tag "$ENV{FFMPEG_COMMIT}")
endif()

set(ffmpeg_git_clone_flags "--sparse --filter=tree:0")
if(ffmpeg_git_repo MATCHES "^file://")
    set(ffmpeg_git_clone_flags "--sparse")
endif()

ExternalProject_Add(ffmpeg
    DEPENDS
        amf-headers
        ${nvcodec_headers}
        bzip2
        lcms2
        openssl
        libssh
        libsrt
        libass
        libbluray
        libdvdnav
        libdvdread
        libpng
        libsoxr
        libbs2b
        libvpx
        libwebp
        libzimg
        libmysofa
        fontconfig
        harfbuzz
        opus
        speex
        vorbis
        libxml2
        libvpl
        libjxl
        shaderc
        libplacebo
        libaribcaption
        davs2
        dav1d
        uavs3d
        rubberband
        openal-soft
        whisper
    GIT_REPOSITORY ${ffmpeg_git_repo}
    GIT_TAG "${ffmpeg_git_tag}"
    SOURCE_DIR ${SOURCE_LOCATION}
    GIT_CLONE_FLAGS "${ffmpeg_git_clone_flags}"
    GIT_CLONE_POST_COMMAND "sparse-checkout set --no-cone /* !tests/ref/fate"
    UPDATE_COMMAND ""
    CONFIGURE_COMMAND ${EXEC} CONF=1 <SOURCE_DIR>/configure
        --cross-prefix=${TARGET_ARCH}-
        --prefix=${MINGW_INSTALL_PREFIX}
        --arch=${TARGET_CPU}
        --target-os=mingw32
        --pkg-config-flags=--static
        --enable-cross-compile
        --enable-runtime-cpudetect
        --enable-gpl
        --enable-version3
        --enable-libass
        --enable-libbluray
        --enable-libdvdnav
        --enable-libdvdread
        --enable-libfreetype
        --enable-libfribidi
        --enable-libfontconfig
        --enable-libharfbuzz
        --enable-lcms2
        --enable-libopus
        --enable-libsoxr
        --enable-libspeex
        --enable-libvorbis
        --enable-libbs2b
        --enable-librubberband
        --enable-libvpx
        --enable-libwebp
        --enable-libdavs2
        --enable-libdav1d
        --enable-libuavs3d
        --enable-libzimg
        --enable-openssl
        --enable-libxml2
        --enable-libmysofa
        --enable-libssh
        --enable-libsrt
        --enable-libvpl
        --enable-libjxl
        --enable-libplacebo
        --enable-libaribcaption
        ${ffmpeg_cuda}
        --enable-amf
        --enable-openal
        --enable-whisper
        --enable-opengl
        --disable-doc
        --disable-ffplay
        --disable-ffprobe
        --disable-vdpau
        --disable-videotoolbox
        ${ffmpeg_lto}
        --extra-cflags='-Wno-error=int-conversion'
        "--extra-libs='${ffmpeg_extra_libs}'" # -lstdc++ / -lc++ needed by libjxl
    COMMAND ${CMAKE_COMMAND}
        -DFFMPEG_CONFIG_MAK=<BINARY_DIR>/ffbuild/config.mak
        -P ${CMAKE_CURRENT_SOURCE_DIR}/../verify-ffmpeg-avs.cmake
    BUILD_COMMAND ${MAKE}
    COMMAND ${CMAKE_COMMAND}
        -DFFMPEG_CONFIG_MAK=<BINARY_DIR>/ffbuild/config.mak
        -DFFMPEG_ARCHIVE=<BINARY_DIR>/libavcodec/libavcodec.a
        -DLLVM_NM=${CMAKE_INSTALL_PREFIX}/bin/${TARGET_ARCH}-nm
        -P ${CMAKE_CURRENT_SOURCE_DIR}/../verify-ffmpeg-avs.cmake
    INSTALL_COMMAND ${MAKE} install
    LOG_DOWNLOAD 1 LOG_UPDATE 1 LOG_CONFIGURE 1 LOG_BUILD 1 LOG_INSTALL 1
)

force_rebuild_git(ffmpeg)
cleanup(ffmpeg install)
