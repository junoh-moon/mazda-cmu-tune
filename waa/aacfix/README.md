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

Gate: `waa/tests/aacfix/run.sh` (stock player under qemu-user; cases A B C D E F P in `gate.py`).
Only the car can show: whether the phone opens the AAC sink, its bitrate, the i.MX6 decoder's timing and CPU,
the real ALSA device and the audio manager's AudioActive.

## Video window (`vwin.c`)

What it changes: the video `max_unacked` the stock receiver sends to the phone in the video channel's media Config
(0x8003, field 2): how many video frames the phone may have sent without an acknowledgement. Stock: 4. The stock
receiver acknowledges a frame when the player takes it (VideoDataWorkItem::run 0x41ab4..0x41bac, before decoding;
its work queue is an unbounded deque, appsrc has no max-bytes), so the window bounds only the frames in flight on
the link, not the decoder's queue.

Where: `usr/bin/aap_service` (sha256 a0187afa...46cd) is an ET_EXEC linked at 0x8000 (first PT_LOAD: offset 0, file
size 0x1e3668, R+X; entry 0x16d10), so the address is fixed and the file offset is vaddr - 0x8000.
CCVideoSink::cc_videosink_init (0x3fcb4, A32 code) stores the window into the VideoSink at +28, which
MediaSinkBase::sendConfig (0x179a98) passes to Config::set_max_unacked (a local symbol, not interposable). The
fingerprint is the 8 words at 0x40094 (file 0x38094):
`e5943018 e594100c e3530000 e3a03004 e581301c e3a03003 e5813014 0a000026`
(`ldr r3,[r4,#24]; ldr r1,[r4,#12]; cmp r3,#0; mov r3,#4; str r3,[r1,#28]; mov r3,#3; str r3,[r1,#20]; beq`).
The word at 0x400a0 (`mov r3,#4`) becomes `e3a030NN` (`mov r3,#NN`). The 8-byte pair `mov r3,#4; str r3,[r1,#28]`
occurs once in the file. The neighbouring `3` at +20 is the sink's codec type (H264_BP, read by
VideoSink::addDiscoveryInfo), not a decoder depth; it is not touched.

How (constructor, before `main`): not `/usr/bin/aap_service` (/proc/self/exe) -> nothing, no state. The mode file
`/data_persist/mx5-aa-dr/waa/video-window` (beside `stream-mode`, the same checks as the shim's read: regular, not
a symlink, this uid, not group/other-writable, at most 64 bytes): first line an integer 4..12 -> that window;
`stock`, absent or anything else -> nothing. Then the main program must be mapped as above (dl_iterate_phdr's first
object: load bias 0, the first PT_LOAD as listed; ELF header ET_EXEC, entry 0x16d10) and the 32 bytes must match ->
else nothing. Then mprotect of the page to RWX, one aligned 32-bit store, mprotect back to R+X (on failure the stock
word is written back), `__clear_cache` over the word. oem-aa-mod's libpatch-aap_service.so patches other places of
this binary the same way (mprotect + __clear_cache) on the owner's car; it does not touch this page's fingerprint.

State: `/tmp/waa-aac/vwin`, one line: `window=<n> pid=<pid>` | `stock why=<absent|stock|invalid> pid=..` |
`mismatch at=0x400a0 pid=..` | `error why=<mprotect|restore> pid=..`.

Value: 8, written by the installer. At 60 fps 8 frames cover 133 ms of acknowledgement delay (4: 67 ms), at 30 fps
267 ms (4: 133 ms); the car's measured round-trip tail is 92.5 ms (a dozing phone, one beacon interval), which 4
frames at 60 fps do not cover. Extra bytes in flight: at most 4 more frames; the car's busiest second (6.9 Mbit/s at
about 25 fps) averages about 34 KB a frame, so about 140 KB more at most, on a link with >= 2x headroom (PHY 72 Mbit/s). The bound 12 is the
highest value a public receiver uses for wireless video with a hardware decoder (headunit-revived: 12 wireless, 16
USB); open-android-auto's troubleshooting guide says >= 10 and openauto-prodigy sends 10; openauto/aasdk and
headunit (mikereidis) send 1. 8 doubles the stock cushion while staying under the values others run; it does not
change the frame rate. Whether Gearhead honours it (no public source shows a phone-side clamp; one author reports a
phone exceeding an announced 12) shows only on the car: the vidmon gap rows of a session with `vwin state=window=8`.

Fallback: `waa/daemon/vwin.c` (`waa/daemon/README.md` "Video window") writes `stock` for the next start when a
patched CONNECTED session got no video frame. Gate: `waa/tests/vwin/run.sh` (stock aap_service under qemu-user,
fixture phone; cases in `gate.py`).
