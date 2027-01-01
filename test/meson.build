# So we don't have to reorganize the entire directory tree.
incdir = include_directories('../')
outdir = join_paths(build_root, 'test', 'out')
refdir = ''

# Convenient testing libraries. An adhoc collection of
# mpv objects that test_utils.c needs. Stuff will probably
# break if core things are carelessly moved around.
test_utils_args = []
test_utils_files = [
    'audio/chmap.c',
    'audio/format.c',
    'common/common.c',
    'misc/bstr.c',
    'misc/dispatch.c',
    'misc/json.c',
    'misc/language.c',
    'misc/node.c',
    'misc/path_utils.c',
    'misc/random.c',
    'misc/thread_tools.c',
    'options/m_config_core.c',
    'options/m_config_frontend.c',
    'options/m_option.c',
    'osdep/io.c',
    'osdep/timer.c',
    timer_source,
    'ta/ta.c',
    'ta/ta_talloc.c',
    'ta/ta_utils.c'
]

test_utils_deps = [libavutil, libm]

if win32
    test_utils_files += 'osdep/windows_utils.c'
endif

if features['pthread-debug']
    test_utils_files += 'osdep/threads-posix.c'
endif

# The zimg code requires using threads.
if not features['win32-threads']
    test_utils_deps += pthreads
endif

if features['win32-desktop']
    test_utils_deps += [cc.find_library('imm32'),
                        cc.find_library('pathcch'),
                        cc.find_library('winmm')]
endif
test_utils_objects = libmpv.extract_objects(test_utils_files)
test_utils = static_library('test-utils', 'test_utils.c', include_directories: incdir,
                            c_args: test_utils_args, objects: test_utils_objects,
                            dependencies: test_utils_deps)

# For getting imgfmts and stuff.
img_utils_files = [
    'misc/thread_pool.c',
    'video/csputils.c',
    'video/fmt-conversion.c',
    'video/img_format.c',
    'video/mp_image.c',
    'video/sws_utils.c'
]
if features['zimg']
    img_utils_files += ['video/repack.c', 'video/zimg.c']
endif

img_utils_objects = libmpv.extract_objects(img_utils_files)
img_utils = static_library('img-utils', 'img_utils.c', include_directories: incdir,
                           dependencies: [libavcodec, libplacebo], objects: img_utils_objects)

# The actual tests.
decoder_stall = executable(
    'decoder-stall', 'decoder_stall.c',
    objects: libmpv.extract_objects('player/decoder_stall.c'),
    include_directories: incdir,
)
test('decoder-stall', decoder_stall)

dovi_split_objects = libmpv.extract_objects(
    'demux/dovi_split.c',
    'demux/packet.c',
    'demux/packet_pool.c',
)
dovi_split = executable(
    'dovi-split', 'dovi_split.c',
    objects: dovi_split_objects,
    include_directories: incdir,
    dependencies: [libavcodec, libavutil],
    link_with: test_utils,
)
test('dovi-split', dovi_split)

enhancement_pair_objects = libmpv.extract_objects(
    'filters/f_enhancement_pair.c',
    'filters/filter.c',
    'filters/frame.c',
    'demux/packet.c',
    'demux/packet_pool.c',
    'audio/aframe.c',
    'audio/chmap_avchannel.c',
    'audio/fmt-conversion.c',
)
enhancement_pair = executable(
    'enhancement-pair', 'enhancement_pair.c',
    objects: enhancement_pair_objects,
    include_directories: incdir,
    dependencies: [libavcodec, libavutil, libplacebo],
    link_with: [img_utils, test_utils],
)
test('enhancement-pair', enhancement_pair)

chmap_files = [
    'audio/chmap_avchannel.c',
    'audio/chmap_sel.c',
]
chmap_objects = libmpv.extract_objects(chmap_files)
chmap = executable('chmap', 'chmap.c', include_directories: incdir,
                   dependencies: [libavutil], objects: chmap_objects,
                   link_with: test_utils)
test('chmap', chmap)

swresample_files = [
    'audio/aframe.c',
    'audio/chmap_avchannel.c',
    'audio/fmt-conversion.c',
    'demux/packet.c',
    'demux/packet_pool.c',
    'filters/f_swresample.c',
    'filters/filter.c',
    'filters/frame.c',
]
swresample_objects = libmpv.extract_objects(swresample_files)
swresample = executable('swresample', 'swresample.c', include_directories: incdir,
                        dependencies: [libavcodec, libavutil, libswresample, libplacebo],
                        objects: swresample_objects, link_with: [img_utils, test_utils])
test('swresample', swresample)

gl_video_objects = libmpv.extract_objects('video/out/gpu/ra.c',
                                          'video/out/gpu/utils.c')
gl_video = executable('gl-video', 'gl_video.c', objects: gl_video_objects,
                      dependencies: [libavutil, libplacebo], include_directories: incdir,
                      link_with: [img_utils, test_utils])
test('gl-video', gl_video)

json = executable('json', 'json.c', include_directories: [incdir, incdir_public], link_with: test_utils)
test('json', json)

translation_objects = libmpv.extract_objects(
    'player/translation.c',
    'player/whisper_translate.c',
    'player/sub_translate_policy.c',
    'player/sub_translate_utils.c',
)
translation_test = executable(
    'translation',
    'translation.c',
    include_directories: incdir,
    objects: translation_objects,
    dependencies: [cc.find_library('winhttp'), cc.find_library('ws2_32')],
    link_with: test_utils,
)
test('translation', translation_test)

if features['sub-ocr']
    ocr_policy_test = executable(
        'ocr-policy', 'ocr_policy.c',
        objects: libmpv.extract_objects('sub/ocr_policy.c'),
        include_directories: incdir,
    )
    test('ocr-policy', ocr_policy_test)
    ocr_engine_test = executable(
        'ocr-engine', 'ocr_engine.c',
        include_directories: incdir,
        dependencies: dependencies,
        link_with: test_utils,
    )
    test('ocr-engine', ocr_engine_test)
    sub_ocr_worker_test = executable(
        'sub-ocr-worker', 'sub_ocr_worker.c',
        objects: libmpv.extract_objects('player/sub_ocr.c'),
        include_directories: incdir,
        dependencies: dependencies,
        link_with: test_utils,
    )
    test('sub-ocr-worker', sub_ocr_worker_test, timeout: 15)
endif

translation_provider = executable(
    'translation-provider',
    'translation_provider.c',
    include_directories: incdir,
    objects: libmpv.extract_objects('player/whisper_translate.c'),
    dependencies: [cc.find_library('winhttp'), cc.find_library('ws2_32')],
    link_with: test_utils,
)
translation_provider_lifetime_fixture = shared_library(
    'translation-provider-lifetime-fixture',
    'translation_provider_lifetime_fixture.c',
    name_prefix: '',
    include_directories: incdir,
    objects: libmpv.extract_objects('player/whisper_translate.c'),
    dependencies: [cc.find_library('winhttp'), cc.find_library('ws2_32')],
    link_with: test_utils,
)
test('translation-provider', translation_provider,
     depends: translation_provider_lifetime_fixture)

subtitle_timing = executable(
    'subtitle-timing',
    'subtitle_timing.c',
    include_directories: incdir,
    objects: libmpv.extract_all_objects(recursive: true),
    dependencies: dependencies,
)
test('subtitle-timing', subtitle_timing)

disc_track_switch = executable(
    'disc-track-switch',
    'disc_track_switch.c',
    include_directories: [incdir, incdir_public],
    objects: libmpv.extract_all_objects(recursive: true),
    dependencies: dependencies,
    override_options: ['b_ndebug=false'],
)
test('disc-track-switch', disc_track_switch)

if features['libbluray']
    disc_io = executable(
        'disc-io', 'disc_io.c',
        objects: libmpv.extract_objects('stream/bluray_files.c'),
        include_directories: incdir,
        dependencies: libbluray,
        link_with: test_utils,
        override_options: ['b_ndebug=false'],
    )
    test('disc-io', disc_io, suite: 'libmpv-disc')
endif

if features['libass']
    subtitle_ass_translation = executable(
        'subtitle-ass-translation',
        'subtitle_ass_translation.c',
        include_directories: incdir,
        objects: libmpv.extract_all_objects(recursive: true),
        dependencies: dependencies,
    )
    test('subtitle-ass-translation', subtitle_ass_translation,
         args: files('samples/sub_translate.ass'))
    subtitle_ass_scale = executable(
        'subtitle-ass-scale',
        'subtitle_ass_scale.c',
        include_directories: incdir,
        objects: libmpv.extract_all_objects(recursive: true),
        dependencies: dependencies,
    )
    test('subtitle-ass-scale', subtitle_ass_scale)
endif

linked_list = executable('linked-list', files('linked_list.c'), include_directories: incdir)
test('linked-list', linked_list)

timer = executable('timer', files('timer.c'), include_directories: incdir, link_with: test_utils)
test('timer', timer)

format = executable('format', files('format.c'), include_directories: incdir, link_with: test_utils)
test('format', format)

language = executable('language', files('language.c'), include_directories: incdir, link_with: test_utils)
test('language', language)

codepoint_width = executable('codepoint-width', files('codepoint_width.c'),
                             objects: libmpv.extract_objects('misc/codepoint_width.c'),
                             include_directories: incdir, link_with: test_utils)
test('codepoint-width', codepoint_width)

paths_objects = libmpv.extract_objects('options/path.c', path_source)
paths = executable('paths', 'paths.c', include_directories: incdir,
                   objects: paths_objects, link_with: test_utils)
paths_outdir = join_paths(outdir, 'paths')
paths_home = join_paths(paths_outdir, 'environment')
paths_env = environment()
paths_env.set('MPV_HOME', paths_home)
test('paths', paths, args: [paths_outdir, paths_home], env: paths_env)

display_surface_objects = libmpv.extract_objects('video/out/display_surface.c')
display_surface = executable('display-surface', 'display_surface.c',
                             include_directories: incdir,
                             objects: display_surface_objects,
                             link_with: test_utils)
test('display-surface', display_surface)

d3d11_adapter = executable('d3d11-adapter',
                           ['d3d11_adapter.c',
                            '../video/out/gpu/d3d11_adapter.c'],
                           include_directories: incdir)
test('d3d11-adapter', d3d11_adapter)

paused_refresh = executable('paused-refresh', 'paused_refresh.c',
                            objects: libmpv.extract_objects(
                                'player/paused_refresh.c', 'video/out/frame_result.c'),
                            include_directories: incdir, dependencies: libm)
test('paused-refresh', paused_refresh)

if features['d3d-hwaccel']
    d3d11vpp_vsr_policy = executable(
        'd3d11vpp-vsr-policy',
        'd3d11vpp_vsr_policy_test.c',
        objects: libmpv.extract_objects(
            'video/filter/d3d11vpp_vsr_policy.c'),
        include_directories: incdir,
    )
    test('d3d11vpp-vsr-policy', d3d11vpp_vsr_policy)
endif

if features['libcurl']
    avio_crypto_objects = libmpv.extract_objects('demux/avio_crypto.c')
    avio_crypto = executable('avio-crypto', files('avio_crypto.c'),
                             include_directories: incdir,
                             dependencies: [libavformat, libavutil],
                             objects: avio_crypto_objects,
                             link_with: test_utils)
    test('avio-crypto', avio_crypto)
endif

if get_option('libmpv')
    file = join_paths(source_root, 'etc', 'mpv-icon-8bit-16x16.png')

    if win32
        executable('libmpv-test-subtitle-positioning',
                   'libmpv_test_subtitle_positioning.c',
                   include_directories: incdir_public)
    endif

    exe = executable('libmpv-test-file-loading', 'libmpv_test_file_loading.c',
                     include_directories: incdir, dependencies: libmpv_dep)
    test('libmpv-test-file-loading', exe, args: file, suite: 'libmpv')

    exe = executable('libmpv-test-lavfi-complex', 'libmpv_test_lavfi_complex.c',
                     include_directories: incdir, dependencies: libmpv_dep)
    test('libmpv-test-lavfi-complex', exe, args: file, suite: 'libmpv')

    exe = executable('libmpv-test-options', 'libmpv_test_options.c',
                     include_directories: incdir, dependencies: libmpv_dep)
    test('libmpv-test-options', exe, suite: 'libmpv')

    exe = executable('libmpv-test-aes-ctr', 'libmpv_test_aes_ctr.c',
                     include_directories: incdir,
                     dependencies: [libmpv_dep, libavutil])
    test('libmpv-test-aes-ctr', exe, suite: 'libmpv')

    # Old versions of ffmpeg are bugged when setting forced tracks and older
    # versions of meson don't support the custom version checking argument.
    if meson.version().version_compare('>= 1.5.0')
        ffmpeg = find_program('ffmpeg', required: false, version: '>= 6.1', version_argument: '-version')
        if ffmpeg.found()
            subdir('samples')
        endif
    endif

    exe = executable('libmpv-encode', 'libmpv_encode.c',
                     include_directories: incdir, dependencies: libmpv_dep)
    test('libmpv-encode', exe, suite: 'libmpv')

    mpvlib = libmpv
    shared = get_option('default_library') == 'shared'
    if get_option('default_library') == 'both'
        mpvlib = libmpv.get_shared_lib()
        shared = true
    endif
    if shared
        if win32
            long_paths = executable(
                'libmpv-long-paths', 'libmpv_test_long_paths.c',
                include_directories: incdir_public,
                link_args: cc.get_supported_link_arguments('-municode'),
            )
            test('libmpv-long-paths', long_paths, args: [mpvlib.full_path()],
                 depends: mpvlib, timeout: 30)
        endif
        test('libmpv-paused-refresh', python,
             args: [files('libmpv_paused_refresh.py'), mpvlib.full_path(),
                    join_paths(outdir, 'paused-refresh')],
             depends: mpvlib, suite: 'libmpv', timeout: 60)
        test('libmpv-paused-refresh-render', python,
             args: [files('libmpv_paused_refresh_render.py'), mpvlib.full_path(),
                    join_paths(outdir, 'paused-refresh-render')],
             depends: mpvlib, suite: 'libmpv', timeout: 60)
        exe = executable('libmpv-lifetime', sources: 'libmpv_lifetime.c',
                         include_directories: incdir_public)
        test('libmpv-lifetime', exe, depends: mpvlib, suite: 'libmpv')

        network_diagnostics = executable('libmpv-test-network-diagnostics',
                                         'libmpv_test_network_diagnostics.c',
                                         include_directories: incdir,
                                         link_with: test_utils,
                                         dependencies: libmpv_dep)
        test('libmpv-network-diagnostics', python,
             args: [files('libmpv_network_diagnostics.py'), network_diagnostics],
             depends: network_diagnostics, suite: 'libmpv-network',
             timeout: 65)

        if not meson.is_cross_build() and features['libcurl']
            test('libmpv-network-proxy', python,
                 args: [files('libmpv_network_proxy.py'), mpvlib.full_path()],
                 depends: mpvlib, suite: 'libmpv-network', timeout: 120)
        endif

        if not meson.is_cross_build()
            audio_ffmpeg = find_program('ffmpeg', required: false)
            if audio_ffmpeg.found()
                test('libmpv-audio-output-recovery', python,
                     args: ['-B', files('libmpv_audio_output_recovery.py'),
                            mpvlib.full_path(), '--ffmpeg', audio_ffmpeg],
                     depends: mpvlib, timeout: 180)
            endif
            test('libmpv-decoder-stall', python,
                 args: ['-B', files('libmpv_decoder_stall.py'),
                        mpvlib.full_path()],
                 depends: mpvlib, suite: 'libmpv-network', timeout: 45)
            test('libmpv-network-family', python,
                 args: [files('libmpv_network_family.py'), mpvlib.full_path()],
                 depends: mpvlib, suite: 'libmpv-network', timeout: 120)
            if features['libcurl']
                test('libmpv-curl-network-family', python,
                     args: [files('libmpv_network_family.py'),
                            mpvlib.full_path(), '--curl'],
                     depends: mpvlib, suite: 'libmpv-network', timeout: 120)
                test('libmpv-curl-settings', python,
                     args: ['-B', files('libmpv_curl_settings.py'),
                            mpvlib.full_path()],
                     depends: mpvlib, suite: 'libmpv-network', timeout: 120)
                test('libmpv-curl-diagnostics', python,
                     args: ['-B', files('libmpv_curl_diagnostics.py'),
                            mpvlib.full_path()],
                     depends: mpvlib, suite: 'libmpv-network', timeout: 180)
                test('libmpv-curl-paused-requests', python,
                     args: ['-B', files('libmpv_curl_paused_requests.py'),
                            mpvlib.full_path(), '--verify'],
                     depends: mpvlib, suite: 'libmpv-network', timeout: 120)
            endif
            test('libmpv-network-cursors', python,
                 args: [files('libmpv_network_cursors.py'), mpvlib.full_path()],
                 depends: mpvlib, suite: 'libmpv-network', timeout: 300)
            wait_args = ['-B', files('libmpv_network_wait.py'), mpvlib.full_path()]
            if not features['libcurl']
                wait_args += '--lavf-only'
            endif
            test('libmpv-network-wait', python, args: wait_args,
                 depends: mpvlib, suite: 'libmpv-network', timeout: 90)
            tsmuxer = find_program('tsMuxeR', required: false)
            disc_ffmpeg = find_program('ffmpeg', required: false)
            if features['libbluray'] and tsmuxer.found() and disc_ffmpeg.found()
                test('libmpv-disc-streaming', python,
                     args: ['-B', files('libmpv_disc_streaming.py'),
                            mpvlib.full_path(), '--tsmuxer', tsmuxer,
                            '--ffmpeg', disc_ffmpeg],
                     depends: mpvlib, suite: 'libmpv-disc', timeout: 180)
                test('libmpv-disc-tracks', python,
                     args: ['-B', files('libmpv_disc_tracks.py'),
                            mpvlib.full_path(), '--tsmuxer', tsmuxer,
                            '--ffmpeg', disc_ffmpeg],
                     depends: mpvlib, suite: 'libmpv-disc', timeout: 180)
            endif
        endif
    endif
endif

# Supported libavutil versions that work with these tests.
# Will need to be manually updated when ffmpeg adds/removes more formats in the future.
if libavutil.version().version_compare('>= 60.8.100') and libavutil.version().version_compare('< 61.0.100')
    refdir = join_paths(source_root, 'test', 'ref', 'ffmpeg8')
elif libavutil.version().version_compare('>= 59.0.100') and libavutil.version().version_compare('< 60.0.100')
    refdir = join_paths(source_root, 'test', 'ref', 'ffmpeg7')
elif libavutil.version().version_compare('>= 58.27.100') and libavutil.version().version_compare('< 59.0.100')
    refdir = join_paths(source_root, 'test', 'ref', 'ffmpeg6')
endif

if refdir != ''
# The CI can randomly fail if libavutil isn't explicitly linked again here.
    img_format = executable('img-format', 'img_format.c', include_directories: incdir,
                            dependencies: [libavutil, libplacebo], link_with: [img_utils, test_utils])
    test('img-format', img_format, args: [refdir, outdir], suite: 'ffmpeg')


    scale_sws_objects = libmpv.extract_objects('video/image_writer.c',
                                               'video/repack.c')
    scale_sws = executable('scale-sws', ['scale_sws.c', 'scale_test.c'], include_directories: incdir,
                           objects: scale_sws_objects, dependencies: [libavutil, libavformat, libswscale, jpeg, zimg, libplacebo],
                           link_with: [img_utils, test_utils])
    test('scale-sws', scale_sws, args: [refdir, outdir], suite: 'ffmpeg')

    if features['zimg']
        repack_objects = libmpv.extract_objects('sub/draw_bmp.c')
        repack = executable('repack', 'repack.c', include_directories: incdir, objects: repack_objects,
                            dependencies: [libavutil, libswscale, zimg, libplacebo], link_with: [img_utils, test_utils])
        test('repack', repack, args: [refdir, outdir], suite: 'ffmpeg')

        scale_zimg_objects = libmpv.extract_objects('video/image_writer.c')
        scale_zimg = executable('scale-zimg', ['scale_test.c', 'scale_zimg.c'], include_directories: incdir,
                                objects: scale_zimg_objects, dependencies:[libavutil, libavformat, libswscale, jpeg, zimg, libplacebo],
                                link_with: [img_utils, test_utils])
        test('scale-zimg', scale_zimg, args: [refdir, outdir], suite: 'ffmpeg')
    endif
endif
