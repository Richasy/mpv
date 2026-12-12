function(cleanup _name _last_step)
    get_property(_build_in_source TARGET ${_name} PROPERTY _EP_BUILD_IN_SOURCE)
    get_property(_git_repository TARGET ${_name} PROPERTY _EP_GIT_REPOSITORY)
    get_property(_url TARGET ${_name} PROPERTY _EP_URL)
    get_property(git_tag TARGET ${_name} PROPERTY _EP_GIT_TAG)
    get_property(git_remote_name TARGET ${_name} PROPERTY _EP_GIT_REMOTE_NAME)
    get_property(stamp_dir TARGET ${_name} PROPERTY _EP_STAMP_DIR)
    get_property(source_dir TARGET ${_name} PROPERTY _EP_SOURCE_DIR)

    if("${git_remote_name}" STREQUAL "" AND NOT "${git_tag}" STREQUAL "")
        # GIT_REMOTE_NAME is not set when commit hash is specified
        set(git_tag "")
    else()
        set(git_tag "@{u}")
    endif()

    if(_git_repository)
        if(_build_in_source)
            set(remove_cmd "git -C <SOURCE_DIR> clean -dfx")
        else()
            set(remove_cmd "find <BINARY_DIR> -mindepth 1 -delete && git -C <SOURCE_DIR> clean -df")
        endif()
        set(COMMAND_FORCE_UPDATE COMMAND bash -c "git -C <SOURCE_DIR> am --abort 2> /dev/null || true"
                                 COMMAND ${stamp_dir}/reset_head.sh
                                 COMMAND bash -c "git -C <SOURCE_DIR> restore .")
    endif()

    # <STAMP_DIR> doesn't resolve into full path, so <LOG_DIR> is used instead since its same folder.
    ExternalProject_Add_Step(${_name} fullclean
        COMMAND ${EXEC} find <LOG_DIR> -type f " ! -iname '*.cmake' " -size 0c -delete # remove 0 byte files which are stamp files
        ${COMMAND_FORCE_UPDATE}
        ALWAYS TRUE
        EXCLUDE_FROM_MAIN TRUE
        INDEPENDENT TRUE
        LOG 1
        COMMENT "Deleting all stamp files of ${_name} package"
    )

    ExternalProject_Add_Step(${_name} liteclean
        COMMAND ${EXEC} rm -f <LOG_DIR>/${_name}-build
                              <LOG_DIR>/${_name}-install
        ALWAYS TRUE
        EXCLUDE_FROM_MAIN TRUE
        INDEPENDENT TRUE
        LOG 1
        COMMENT "Deleting build, install stamp files of ${_name} package"
    )

    ExternalProject_Add_Step(${_name} postremovebuild
        DEPENDEES ${_last_step}
        COMMAND ${EXEC} ${remove_cmd}
        ${COMMAND_FORCE_UPDATE}
        LOG 1
        COMMENT "Deleting build directory of ${_name} package after install"
    )

    ExternalProject_Add_Step(${_name} removebuild
        DEPENDEES fullclean
        COMMAND ${EXEC} ${remove_cmd}
        ALWAYS TRUE
        EXCLUDE_FROM_MAIN TRUE
        INDEPENDENT TRUE
        LOG 1
        COMMENT "Deleting build directory of ${_name} package"
    )

    ExternalProject_Add_Step(${_name} removeprefix
        COMMAND ${EXEC} rm -rf <INSTALL_DIR> ${source_dir}
        COMMAND ${CMAKE_COMMAND} --build ${CMAKE_BINARY_DIR} --target rebuild_cache
        ALWAYS TRUE
        EXCLUDE_FROM_MAIN TRUE
        INDEPENDENT TRUE
        LOG 1
        COMMENT "Deleting everything about ${_name} package"
    )
    ExternalProject_Add_StepTargets(${_name} fullclean liteclean removeprefix removebuild)
endfunction()

function(force_rebuild_git _name)
    get_property(git_tag TARGET ${_name} PROPERTY _EP_GIT_TAG)
    get_property(git_reset TARGET ${_name} PROPERTY _EP_GIT_RESET)
    get_property(git_remote_name TARGET ${_name} PROPERTY _EP_GIT_REMOTE_NAME)
    get_property(stamp_dir TARGET ${_name} PROPERTY _EP_STAMP_DIR)
    get_property(source_dir TARGET ${_name} PROPERTY _EP_SOURCE_DIR)

    set(_effective_pin "")
    if(NOT "${git_reset}" STREQUAL "")
        set(_effective_pin "${git_reset}")
    elseif(NOT "${git_tag}" STREQUAL "")
        set(_effective_pin "${git_tag}")
    endif()

    set(_is_commit_pin FALSE)
    if(NOT "${_effective_pin}" STREQUAL "")
        string(LENGTH "${_effective_pin}" _effective_pin_len)
        if(_effective_pin_len EQUAL 40 AND _effective_pin MATCHES "^[0-9A-Fa-f]+$")
            set(_is_commit_pin TRUE)
        endif()
    endif()

    if(_is_commit_pin OR NOT "${git_reset}" STREQUAL "")
        set(_resolve_target_cmd
"target_commit=$(git -C \"${source_dir}\" rev-parse --verify \"${_effective_pin}^{commit}\")")
    elseif(NOT "${git_tag}" STREQUAL "")
        set(_target_remote "${git_remote_name}")
        if("${_target_remote}" STREQUAL "")
            set(_target_remote "origin")
        endif()
        set(_resolve_target_cmd
"if target_commit=$(git -C \"${source_dir}\" rev-parse --verify \"refs/remotes/${_target_remote}/${git_tag}^{commit}\" 2>/dev/null); then
    :
else
    target_commit=$(git -C \"${source_dir}\" rev-parse --verify \"${git_tag}^{commit}\")
fi")
    else()
        set(_resolve_target_cmd
"if target_commit=$(git -C \"${source_dir}\" rev-parse --verify \"@{u}^{commit}\" 2>/dev/null); then
    :
else
    target_commit=$(git -C \"${source_dir}\" rev-parse --verify \"HEAD^{commit}\")
fi")
    endif()

file(WRITE ${stamp_dir}/reset_head.sh
"#!/bin/bash
set -euo pipefail
${_resolve_target_cmd}
stamp_head=\"\"
if [[ -f \"${stamp_dir}/HEAD\" ]]; then
    stamp_head=$(tr -d '\\r\\n' < \"${stamp_dir}/HEAD\")
fi
if [[ ! -f \"${stamp_dir}/${_name}-patch\" || \"${stamp_dir}/${_name}-download\" -nt \"${stamp_dir}/${_name}-patch\" || -z \"\${stamp_head}\" || \"\${stamp_head}\" != \"\${target_commit}\" ]]; then
    git -C \"${source_dir}\" reset --hard \"\${target_commit}\" -q
    find \"${stamp_dir}\" -type f ! -iname '*.cmake' -size 0c -delete
    rm -f \"${stamp_dir}/HEAD\" \"${stamp_dir}/INSTALLED_HEAD\"
    echo \"Removing ${_name} stamp files.\"
else
    git -C \"${source_dir}\" reset --hard \"\${target_commit}\" -q
    if [[ -f \"${stamp_dir}/${_name}-install\" ]]; then
        printf '%s\\n' \"\${target_commit}\" > \"${stamp_dir}/INSTALLED_HEAD\"
    fi
fi")
file(CHMOD ${stamp_dir}/reset_head.sh 
PERMISSIONS OWNER_READ OWNER_WRITE OWNER_EXECUTE GROUP_READ GROUP_EXECUTE WORLD_READ WORLD_EXECUTE)

    ExternalProject_Add_Step(${_name} force-update
        ALWAYS TRUE
        EXCLUDE_FROM_MAIN TRUE
        INDEPENDENT TRUE
        WORKING_DIRECTORY <SOURCE_DIR>
        COMMAND bash -c "git am --abort 2> /dev/null || true"
        COMMAND bash -c "git fetch --filter=tree:0 --no-recurse-submodules || true"
        COMMAND ${stamp_dir}/reset_head.sh
    )
    ExternalProject_Add_StepTargets(${_name} force-update)

    if(_is_commit_pin OR NOT "${git_reset}" STREQUAL "")
        set(_write_head_body
"#!/bin/bash
set -euo pipefail
git -C \"${source_dir}\" reset --hard \"${_effective_pin}\" -q
git -C \"${source_dir}\" rev-parse HEAD > \"${stamp_dir}/HEAD\"
")
        file(WRITE ${stamp_dir}/write_head.sh "${_write_head_body}")
        file(CHMOD ${stamp_dir}/write_head.sh
            PERMISSIONS OWNER_READ OWNER_WRITE OWNER_EXECUTE GROUP_READ GROUP_EXECUTE WORLD_READ WORLD_EXECUTE)

        ExternalProject_Add_Step(${_name} write-head
            DEPENDEES download
            DEPENDERS patch
            INDEPENDENT TRUE
            WORKING_DIRECTORY <SOURCE_DIR>
            COMMAND ${stamp_dir}/write_head.sh
            LOG 1
        )
    else()
        ExternalProject_Add_Step(${_name} write-head
            DEPENDERS patch
            INDEPENDENT TRUE
            WORKING_DIRECTORY <SOURCE_DIR>
            COMMAND bash -c "git rev-parse HEAD > ${stamp_dir}/HEAD"
            LOG 1
        )
    endif()

    set(_use_cached_git FALSE)
    if(EXISTS "${source_dir}/.git")
        set(_use_cached_git TRUE)
        if(_is_commit_pin)
            execute_process(
                COMMAND git -C "${source_dir}" rev-parse --verify HEAD
                OUTPUT_VARIABLE _cached_git_head
                OUTPUT_STRIP_TRAILING_WHITESPACE
                ERROR_QUIET
                RESULT_VARIABLE _cached_git_res
            )
            if(NOT _cached_git_res EQUAL 0 OR NOT "${_cached_git_head}" STREQUAL "${_effective_pin}")
                set(_use_cached_git FALSE)
            endif()
        endif()
    endif()

    if(_use_cached_git)
        if(_is_commit_pin AND EXISTS "${stamp_dir}")
            set(_installed_git_head "")
            if(EXISTS "${stamp_dir}/INSTALLED_HEAD")
                file(READ "${stamp_dir}/INSTALLED_HEAD" _installed_git_head)
                string(STRIP "${_installed_git_head}" _installed_git_head)
            endif()
            if(NOT "${_installed_git_head}" STREQUAL "${_effective_pin}" OR NOT EXISTS "${stamp_dir}/${_name}-install")
                execute_process(
                    WORKING_DIRECTORY "${stamp_dir}"
                    COMMAND ${CMAKE_COMMAND} -E rm -f
                        ${_name}-write-head
                        ${_name}-patch
                        ${_name}-configure
                        ${_name}-force-meson-configure
                        ${_name}-build
                        ${_name}-install
                        ${_name}-done
                        ${_name}-postremovebuild
                        INSTALLED_HEAD
                    ERROR_QUIET
                )
            endif()
        endif()
        ExternalProject_Add_Step(${_name} check-git
            DEPENDERS download
            INDEPENDENT TRUE
            WORKING_DIRECTORY ${stamp_dir}
            COMMAND ${CMAKE_COMMAND} -E touch <INSTALL_DIR>/src/${_name}-stamp/${_name}-download
            COMMAND ${CMAKE_COMMAND} -E copy ${_name}-gitinfo.txt ${_name}-gitclone-lastrun.txt
            LOG 1
        )
    else()
        if(EXISTS "${stamp_dir}")
            execute_process(
                WORKING_DIRECTORY "${stamp_dir}"
                COMMAND ${CMAKE_COMMAND} -E rm -f
                    ${_name}-gitclone-lastrun.txt
                    ${_name}-download
                    ${_name}-write-head
                    ${_name}-patch
                    ${_name}-configure
                    ${_name}-force-meson-configure
                    ${_name}-build
                    ${_name}-install
                    ${_name}-done
                    ${_name}-postremovebuild
                    HEAD
                    INSTALLED_HEAD
                ERROR_QUIET
            )
        endif()
    endif()
endfunction()

function(force_rebuild_svn _name)
    ExternalProject_Add_Step(${_name} force-update
        DEPENDEES download update
        DEPENDERS patch build install
        COMMAND svn revert -R .
        COMMAND svn up
        WORKING_DIRECTORY <SOURCE_DIR>
        LOG 1
    )
endfunction()

function(force_rebuild_hg _name)
    ExternalProject_Add_Step(${_name} force-update
        DEPENDEES download update
        DEPENDERS patch build install
        COMMAND hg --config "extensions.purge=" purge --all
        COMMAND hg update -C
        WORKING_DIRECTORY <SOURCE_DIR>
        LOG 1
    )
endfunction()

function(force_meson_configure _name)
    ExternalProject_Add_Step(${_name} force-meson-configure
        DEPENDERS configure
        COMMAND ${EXEC} rm -rf <BINARY_DIR>/meson-*
        LOG 1
    )
endfunction()
