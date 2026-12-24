get_property(src_glad TARGET glad PROPERTY _EP_SOURCE_DIR)
get_property(src_fast_float TARGET fast_float PROPERTY _EP_SOURCE_DIR)

set(libplacebo_git_repo "https://github.com/Richasy/libplacebo.git")
if(DEFINED ENV{LIBPLACEBO_REPO} AND NOT "$ENV{LIBPLACEBO_REPO}" STREQUAL "")
    set(libplacebo_git_repo "$ENV{LIBPLACEBO_REPO}")
endif()

set(libplacebo_git_tag "edb10622de384b7dc899e51ad404942794914812")
if(DEFINED ENV{LIBPLACEBO_COMMIT} AND NOT "$ENV{LIBPLACEBO_COMMIT}" STREQUAL "")
    set(libplacebo_git_tag "$ENV{LIBPLACEBO_COMMIT}")
endif()

set(libplacebo_git_clone_flags "--filter=tree:0")
if(libplacebo_git_repo MATCHES "^file://")
    set(libplacebo_git_clone_flags "")
endif()

ExternalProject_Add(libplacebo
    DEPENDS
        vulkan
        shaderc
        spirv-cross
        lcms2
        glad
        fast_float
        xxhash
    GIT_REPOSITORY ${libplacebo_git_repo}
    GIT_TAG "${libplacebo_git_tag}"
    SOURCE_DIR ${SOURCE_LOCATION}
    GIT_CLONE_FLAGS "${libplacebo_git_clone_flags}"
    GIT_SUBMODULES ""
    UPDATE_COMMAND ""
    CONFIGURE_COMMAND ""
    COMMAND bash -c "rm -rf <SOURCE_DIR>/3rdparty/glad"
    COMMAND bash -c "rm -rf <SOURCE_DIR>/3rdparty/fast_float"
    COMMAND bash -c "ln -s ${src_glad} <SOURCE_DIR>/3rdparty/glad"
    COMMAND bash -c "ln -s ${src_fast_float} <SOURCE_DIR>/3rdparty/fast_float"
    COMMAND ${EXEC} CONF=1 meson setup <BINARY_DIR> <SOURCE_DIR>
        --prefix=${MINGW_INSTALL_PREFIX}
        --libdir=${MINGW_INSTALL_PREFIX}/lib
        --cross-file=${MESON_CROSS}
        --default-library=static
        -Dd3d11=enabled
        -Ddovi=enabled
        -Ddebug=true
        -Db_ndebug=true
        -Doptimization=3
        -Dvulkan-registry='${MINGW_INSTALL_PREFIX}/share/vulkan/registry/vk.xml'
        -Ddemos=false
    BUILD_COMMAND ${EXEC} ninja -C <BINARY_DIR>
    INSTALL_COMMAND ${EXEC} ninja -C <BINARY_DIR> install
    LOG_DOWNLOAD 1 LOG_UPDATE 1 LOG_CONFIGURE 1 LOG_BUILD 1 LOG_INSTALL 1
)

force_rebuild_git(libplacebo)
force_meson_configure(libplacebo)
cleanup(libplacebo install)
