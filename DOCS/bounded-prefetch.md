# Bounded next-file prefetch

The experimental `prefetch-file <url>` command prepares one HTTP(S) input in
the current player instance, without replacing the playing file, starting a
decoder, or advancing the playlist. The caller must only supply a direct-file
URL whose acquisition does not start server-side transcoding.

The speculative input uses the curl transport and the current network and
demuxer options without artificial range-count, redirect-count, or 2 MiB
chunking limits. Demuxer readahead stops cleanly at two seconds of buffered
media or 64 MiB of queued packets (whichever comes first; disk caching activates
on adoption), pausing the curl transfer once ready so large high-bitrate
Blu-ray/4K streams prepare without failing. A 256 MiB transport ceiling and a
60-second preparation deadline (alongside normal curl stall detection and
`curl-max-redirects`) guard against runaway or stalled inputs. Servers must
advertise byte-range support (`206` or `200` with `Accept-Ranges: bytes`).
Retries, nested resources, playlists, and ordered-chapter timelines are not
prepared. If a remote server closes the idle connection or a host network
change occurs after preparation reaches ready, the prepared demuxer stays ready
and resumes from its byte offset on adoption.

`prefetch-state` is 0 for no pending input, 1 while preparing, 2 when ready,
and 3 after preparation failed. `prefetch-bytes` and `prefetch-requests` expose
non-secret work counters (`prefetch-requests` includes redirects).
`prefetch-adoptions` counts successful transfers into ordinary playback. These
properties can be read without any URL or header disclosure.

Once ready, loading the exact same URL with compatible effective options adopts
the prepared demuxer and removes its speculative limits. A `stop` followed by
`loadfile` on an idle-enabled instance can retain this preparation. A different
URL, incompatible options, or an unfinished/failed preparation uses the normal
loading path. `prefetch-cancel` releases only the speculative input; it does not
stop the playing file. Final instance shutdown also releases it.

The application owns the decision to prepare a next item, cancellation on route
changes, provider-session ownership, and playback reporting. In particular,
preparation is not evidence that the user started or watched the next item.

Run `python -B test/libmpv_prefetch.py <library>` against a locally built runtime
to exercise bounded redirects, cancellation, rate-limit refusal without retry,
and same-instance adoption followed by byte-exact playback.
