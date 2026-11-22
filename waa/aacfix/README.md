# aacfix: AAC media for the stock receiver (stream mode `aac`)

`libwaa-aacfix.so` is preloaded into the stock `aap_service` only by the wireless candidate configuration
(`aa-dr/packaging/common.sh stage_waa_candidate`: first in aap_service's `LD_PRELOAD`, in front of
oem-aa-mod's `libpatch-aap_service.so` on the owner's car). A start with wireless off never loads it.

Why: in stream mode `aac` the receiver advertises an AAC-LC media sink (`waa/shim/CONTROL.md` v3.6). Android
Auto sends the AudioSpecificConfig and then raw AAC access units; the stock player (`libaap_adplayer.so`,
appsrc -> aacparse -> beepdec) cannot parse raw units and plays silence. The adapter adds a 7-byte ADTS header.

What it touches: only players whose config codec word is AAC (1..2). Per player, the first buffer after
`gst_media_audio_player_play` is the configuration (the stock aap_service replays the configuration at the
front of the queue at each playback start, AudioDataWorkItem::run) and is taken only if it parses as an AAC-LC
AudioSpecificConfig; every later buffer is an access unit. Before a configuration, and for a unit too large for
ADTS, buffers pass unchanged and are counted. PCM players and every other call pass through untouched. The
next definitions are resolved in the constructor.

Counters: `/tmp/waa-aac/state` (one line: `starts configs bad_config no_config wrapped adts oversize push_fail
errors playing start_ms playing_ms aac_players pcm_media_players`), read by the daemon per session
(`waa/daemon/stream.c`): an error, a failed or oversize push, a missing/invalid configuration, or no PLAYING within
5 s of the phone starting an AAC stream sets `stream-mode` to `stock` for the next start (`why=aac-<what>`);
only a new INSTALL or TURN OFF then TURN ON sets `aac` again.

Gate: `waa/tests/aacfix/run.sh` (stock players under qemu-user; cases A B C D E F P V in `gate.py`).
Only the car can show: whether the phone opens the AAC sink, its bitrate, the i.MX6 decoder's timing and CPU,
the real ALSA device and the audio manager's AudioActive.

## Video measurement (`vidmon.c`)

The same library measures the stock video path, read-only, for the daemon's `video` rows
(`waa/daemon/README.md` "Reading a parked trial"). Every hook calls the next definition with the same arguments
and returns its value; a missing next definition returns the stock function's own failure code (1).

Hooks (all reached through `libaap_vdplayer.so`'s PLT; signatures from its disassembly: each takes the player
record and its second word, the push also the data, size and a 64-bit timestamp on the stack):
- `gst_media_video_player_appsrc_push_buffer(player, hi, data, size, ts)`: one call per H.264 message from
  `aap_plat_vplayer_process_data`. Before the stock push: the arrival time, the size, the phone's own timestamp
  (`ts`: aap_service's `AAPVideoPlayer::aap_videoplayer_push_buffer` hands it on unchanged through
  `process_data`; the stock push does not use it; taken as microseconds, Android Auto's unit) and whether the
  first slice NAL in its first 64 bytes is an IDR or SPS (a key frame); a nonzero return counts as `fails`.
- `gst_element_factory_make`: for the factory `mfw_v4lsink` only (the stock display sink, `sync=FALSE`) a buffer
  probe on the new sink's `sink` pad that takes the time of each decoded frame reaching it and returns TRUE (the
  buffer passes untouched); every other element is made untouched.
- `gst_media_video_player_play`: a (re)start, the next frame closes no gap. `gst_media_video_player_deinit`: the
  record is published with `ended=1`; the next frame or play starts a new record (`sid`+1). Frames still reaching
  the display after a deinit belong to no record.

Per frame: one clock read and a few additions under a mutex; per long gap (over 100 ms, among the ten longest) a
walk of the last 128 arrivals for the second before it. State: `/tmp/waa-aac/video`, one line replaced by rename at
the first event of each new second, at a play and at a deinit (at most about once a second, about 2 KB): the
session counts (`frames out bytes keys fails frame_max gap100 gap250 gap500 gap_max gap_at out_gap100 out_gap250
out_gap500 out_max out_at first_ms last_ms starts sid ended probe`), the per-second lists of the latest 64 seconds
ending at `sec` (`fin fout kib fmax`: frames in, frames shown, KiB, largest message in KiB) and the ten longest gaps
(`worst=at/gap/size/before_frames/before_kib/after_frames/after_kib/key/quiet/step,...` with `step` the phone's
timestamp step across the gap in ms, `oworst=at/gap,...`), and the busiest 500 ms of the current and the previous
clock minute by bytes (`burst=minute/at/frames/bytes_kib/arrival_ms/phone_ms,...`: a sliding window over the
latest 128 arrivals, a few additions per frame). Frames after the latest publication in the same second reach the
file with the next publication (the next second's first frame, a play, the deinit); when the stream stops without
a deinit, up to a second of them waits for it.

Gate: case V of `waa/tests/aacfix/run.sh` drives the stock push under qemu-user (the stock init needs the i.MX
decoder and sink, so the driver's appsrc feeds a filesink registered under the name `mfw_v4lsink`). Not covered:
the real `vpudec` and `mfw_v4lsink` (whether the probe sits on the car's sink pad shows as `probe=1` and `out` > 0
in the car's rows), the phone's real messages (whether they start with an Annex B start code: `keys` > 0; whether
its timestamps are microseconds: `step` about 33 between frames at 30 fps), and the cost on the i.MX6.
