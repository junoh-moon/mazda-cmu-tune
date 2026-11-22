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
