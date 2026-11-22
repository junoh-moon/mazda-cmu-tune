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
AudioSpecificConfig (by its leading bits: object type 2, a tabled sampling index, 1..7 channels, at most 16
bytes, so also one with SBR/PS extension signalling; its size is `config_len`); every later buffer is an access
unit. Without a configuration (the owner's Galaxy S25 sent none the adapter accepted in any of four Starts on
2026-11-23, `aa-dr/private-data/vehicle-logs/cmu-20261123-f7c4`: raw units, no sound), units are framed with
the receiver's only advertised AAC type, AAC_LC_48KHZ_2 (AAC-LC, sampling index 3, 2 channels), counted in
`defaulted`; a valid configuration after a later Start replaces it. ADTS frames pass as they came; a unit too
large for ADTS passes unchanged (`oversize`). The latest Start's first buffer is recorded (`first_len`,
`first_bytes`: its length and first two bytes, which identify the format). PCM players and every other call
pass through untouched. The
next definitions are resolved in the constructor. A configuration belongs to one player object: it is kept
across that object's Stop/Start and dropped when the stock player registers a new AAC player's bus watch (its
construction), so a new player at a freed player's address does not inherit it.

Counters: `/tmp/waa-aac/state` (one line: `starts configs bad_config no_config wrapped adts oversize push_fail
errors playing start_ms playing_ms aac_players pcm_media_players pcm_media_pushes aac_bytes pcm_bytes audio_ms
gap200 gap1000 gap_max gap_at unit_ms push_wait wait_run defaulted config_len first_len first_bytes`; `no_config`
and `bad_config` stay 0 since units are framed with the advertised format), read by the daemon per session
(`waa/daemon/stream.c`): an error, a failed or oversize push, or no PLAYING within
5 s of the first audio after the phone's latest AAC Start (`unit_ms`, wrapped or ADTS, cleared at each Start) sets `stream-mode` to `stock` for the next start (`why=aac-<what>`);
only a new INSTALL or TURN OFF then TURN ON sets `aac` again.

Arrival evidence (read-only, for the owner's questions "when and how long did the sound cut" and "what bitrate";
the daemon never falls back on it): for AAC players and the PCM media player (stream 0xa03), each media push
reads CLOCK_MONOTONIC once (the clock the push already read for the once-a-second publication) and, under the
existing mutex, adds the time since the same player's previous push to `audio_ms`, counts it in `gap200` when it
is 200 ms or more and in `gap1000` when it is 1 s or more, and keeps the longest (`gap_max`, ms) with the stamp
of the push that ended it (`gap_at`, CLOCK_MONOTONIC ms, the clock of the daemon's row prefix). `aac_bytes` is the
payload of the wrapped access units (without the 7-byte header), `pcm_bytes` that of the PCM media pushes. The
configuration is not an arrival. Each `gst_media_audio_player_play` (Start) starts the player's measurement
again, so a pause (the phone's Stop ... Start; aap_service pushes nothing between them) is no gap; it shows as one
more `starts` (AAC) and as time missing from `audio_ms`. `gap_max`/`gap_at` restart with each new media player
(aap_service creates them per session). The state file is written exactly as before: no new publication point.
The once-a-second rule counts from each attempt, so a state file that cannot be written costs one try a second,
not one per push; the counts stay for the next successful one.
200 ms: the stock pipeline (appsrc -> aacparse -> beepdec -> alsasink, or audioconvert for PCM) has no queue
element and sets no alsasink buffer-time, so the sink's default 200 ms ring is the only buffer it always has; a
longer gap is a cut unless the phone had sent ahead. 1 s: a cut unless the phone had sent more than a second
ahead. How far ahead it runs is not bounded by the receiver: aap_service acknowledges each frame when it is
pushed, so its window (24 unacknowledged frames: ~1 s of PCM, ~0.5 s of AAC) limits what waits before the push,
not the audio queued behind it in appsrc. The phone's real lead is car-only.
The stock push's -2 for an AAC player (the buffer kept for later, or no GstBuffer) is counted in `push_wait`, with
`wait_run` the ones since the last accepted push; neither is a failure for the fallback.
The timestamp aap_service passes with each push is not the phone's: `AudioDataWorkItem::run` replaces the
phone's timestamp with its own `gettimeofday` just before the push, so phone-side lateness cannot be measured
here and is not recorded.

Gate: `waa/tests/aacfix/run.sh` (stock player under qemu-user; cases A B B2 B3 B4 C D E F P G H Q in `gate.py`, and
S: the adapter built for the host in front of `standin.c` with a player at a fixed address, for a replacement
player at a freed player's address, which the qemu allocator does not reproduce;
G, H and Q check the gap fields against the driver's own clock around each push, the byte totals exactly).
Only the car can show: whether the phone opens the AAC sink, its bitrate (now in the row: `aac_bytes` over
`audio_ms`), the i.MX6 decoder's timing and CPU, the real ALSA device and the audio manager's AudioActive, and
whether the gaps the row records are what the owner hears as cuts.
