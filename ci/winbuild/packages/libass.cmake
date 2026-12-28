ExternalProject_Add(libass
    DEPENDS
        harfbuzz
        freetype2
        fribidi
        libiconv
        fontconfig
        libunibreak
    GIT_REPOSITORY https://github.com/libass/libass.git
    GIT_TAG 09cf8a213e6e758f65948e6376bde7a1019a0451
    SOURCE_DIR ${SOURCE_LOCATION}
    GIT_CLONE_FLAGS "--filter=tree:0"
    UPDATE_COMMAND ""
    PATCH_COMMAND ${EXEC} git apply ${CMAKE_CURRENT_SOURCE_DIR}/libass-0001-variable-font-weight-and-directwrite-fallback.patch
    CONFIGURE_COMMAND ${EXEC} CONF=1 meson setup <BINARY_DIR> <SOURCE_DIR>
        --prefix=${MINGW_INSTALL_PREFIX}
        --libdir=${MINGW_INSTALL_PREFIX}/lib
        --cross-file=${MESON_CROSS}
        --buildtype=release
        --default-library=static
        -Dfontconfig=enabled
        -Ddirectwrite=enabled
        -Dasm=enabled
        -Dlibunibreak=enabled
        -Dtest=disabled
        -Dcompare=disabled
        -Dprofile=disabled
        -Dfuzz=disabled
        -Dcheckasm=disabled
    BUILD_COMMAND ${EXEC} ninja -C <BINARY_DIR>
    INSTALL_COMMAND ${EXEC} ninja -C <BINARY_DIR> install
    LOG_DOWNLOAD 1 LOG_UPDATE 1 LOG_CONFIGURE 1 LOG_BUILD 1 LOG_INSTALL 1
)

force_rebuild_git(libass)
force_meson_configure(libass)
cleanup(libass install)

get_property(_libass_stamp_dir TARGET libass PROPERTY _EP_STAMP_DIR)
set(_libass_patch_file "${CMAKE_CURRENT_SOURCE_DIR}/libass-0001-variable-font-weight-and-directwrite-fallback.patch")
file(WRITE "${_libass_stamp_dir}/write_patch_sha256.cmake"
    "file(SHA256 \"${_libass_patch_file}\" _sha)\nfile(WRITE \"${_libass_stamp_dir}/PATCH_SHA256\" \"\${_sha}\\n\")\n")
ExternalProject_Add_Step(libass record-patch-sha256
    DEPENDEES install
    DEPENDERS postremovebuild
    COMMAND ${CMAKE_COMMAND} -P "${_libass_stamp_dir}/write_patch_sha256.cmake"
    LOG 1
)
