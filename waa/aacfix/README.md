# aacfix: AAC media for the stock receiver (stream mode `aac`)

`libwaa-aacfix.so` is preloaded into the stock `aap_service` only by the wireless candidate configuration
(`aa-dr/packaging/common.sh stage_waa_candidate`: first in aap_service's `LD_PRELOAD`, in front of
oem-aa-mod's `libpatch-aap_service.so` on the owner's car). A start with wireless off never loads it.

Why: in stream mode `aac` the receiver advertises an AAC-LC media sink (`waa/shim/CONTROL.md` v3.6). Android
Auto sends the AudioSpecificConfig and then raw AAC access units; the stock player (`libaap_adplayer.so`,
appsrc -> aacparse -> beepdec) cannot parse raw units and plays silence. The adapter adds a 7-byte ADTS header.

What it touches: only players whose configuration block said AAC (codec word 1..2) when the stock library
constructed them (the bus-watch registration inside `gst_media_audio_player_init`), and it counts the PCM media
player (codec 3, stream 0xa03) the same way. The block is never read later: in an aac-mode start aap_service's
`cc_audiosink_init` builds the PCM and then the AAC media player from one block, writing its codec word before each
construction, so afterwards both players point at a block that says AAC. On the owner's car (2026-11-23,
`aa-dr/private-data/vehicle-logs/cmu-20261123-f7c4`) the phone set its media up as PCM, and reading the block at
call time counted the PCM player's four Starts and 2,664 buffers as AAC without a configuration (gate case M
reproduces it). A PCM player is never changed, whatever the block says. Per player, the first buffer after
`gst_media_audio_player_play` is the configuration (the stock aap_service replays the configuration at the
front of the queue at each playback start, AudioDataWorkItem::run) when it is 2..5 bytes and parses as an
AudioSpecificConfig (rate index < 13, 1..7 channels): object type 2 (AAC-LC) is taken (`configs`, `asc=<hex>`);
object type 5 or 29 (HE-AAC) is taken but marks the stream as not LC (`bad_config`; its units then pass raw and
are counted `no_config`, never framed as LC); anything else is an access unit. A raw AAC-LC frame from an encoder
starts with an SCE or CPE element of instance tag 0, whose first five bits read 0 or 4..7, never 2, 5 or 29, so
the two cannot be confused. Every later buffer is an access unit.
Default framing: when no configuration came for the player (none this Start, none kept from an earlier one), its
access units are framed with the format the receiver advertised for its only AAC media sink, AAC_LC_48KHZ_2
(AAC-LC, 48 kHz, 2 channels; the XML handler and `cc_audiosink_init` accept no other AAC media type), counted once
per Start in `defaulted`. A configuration that comes later wins (gate E2: 44.1 kHz). open-headunit, a head unit
with real AAC sessions, does the same: its decoder starts from a default AudioSpecificConfig built from the
advertised sink format and replaces it when a valid MEDIA_MESSAGE_CODEC_CONFIG arrives. This is safe only because
the adapter knows the player IS the AAC player (its codec taken at construction, 8a20e5a); c9d58ca was reverted
for reading the codec from the shared block. A unit too large for ADTS passes unchanged (`oversize`; AAC-LC stereo
is at most 1536 bytes a frame). PCM players and every other call pass through untouched. The
next definitions are resolved in the constructor. A configuration belongs to one player object: it is kept
across that object's Stop/Start and dropped when the stock player registers a new AAC player's bus watch (its
construction), so a new player at a freed player's address does not inherit it.

Slot repair: the stock `libaap_adplayer.so` keeps ONE activation slot per stream id (media 0xa03: .bss 0xe774; the
player at +8, its mutex at +0x0c, a "valid" byte at +0x24). `gst_media_audio_player_start` (0x39f4, run by init)
writes every new player into it; `AudioActive` (0x49a8, the audio manager's activation, reached through the library's
own PLT) locks the mutex and moves the slot's player to PLAYING; `gst_media_audio_player_play` (0x3c7c) only flags
the player it is given; each 0xa03 `deinit` clears valid and the player. In an aac-mode start aap_service builds the
PCM and then the AAC media player, so the AAC player owns the slot. The owner's phone played the PCM sink: its play
and data went to the PCM player, the activation to the AAC player, and the music was silent (2026-11-23,
`cmu-20261123-f7c4`; gate case M reproduces the car's rows `AudioActive. IsPlayed=0` and `Active request denay`).
At the play of a media player P (aap_service's call through the library's PLT, before the audio manager's
activation) the adapter puts P in the slot, under the slot's mutex, when the slot is valid and holds the other media
player (`slot_moved`). When that player had already been activated (its byte +0x69, set by AudioActive and cleared
by stop: the activation came before the play), the adapter calls the library's `AudioActive(0xa03, 1)` after P's
play (`reactivated`): with ONE player the stock library activates even a player that was not played yet (gate
case L), so the repaired pair recovers the same way (M5). With one media player (a stock-advert start) the slot
already holds P and nothing changes. Armed (`armed=1`) only when the mapped library is the pinned build: its
`AudioActive` at +0x49a8, `gst_media_audio_player_play` at +0x3c7c, and the four PC-relative references to the slot
(start's store, AudioActive's read, deinit's two clears) decode to +0xe774 with their own instruction words;
otherwise play passes through untouched (`armed=0`). Gate cases M M2 M3 M4 M5 (both creation orders, data to either
player, activation before play), L (the stock single-player behaviour), P (one player: armed and idle).

Offer guard: aap_service parses the attribute file the shim handed to `aap_create_session` once per start, at create
session, opening it with `fopen` (its `ales_osal_fopen`, also for the size). The adapter exports `fopen`: when the path
is one of the installer's derived files (`/data_persist/mx5-aa-dr/waa/aap-ucp.aac.xml`, `aap-plain.aac.xml`) and the
slot repair is NOT armed in this process, the live file it was derived from (`/etc/aap_system_attributes_UCP.xml`,
`/etc/aap_system_attributes.xml`) is opened instead (`offer=stock`; the daemon's row says `why=slot-unarmed`): an AAC
advert without the repair is the v1.6.3 silent case, and this is the last point before the receiver reads the
advert, in the process that holds the repair. Armed: the derived file is opened as asked (`offer=aac`), and chswap
runs once. Every other path passes through. The installer derives the files only on the pinned
`usr/lib/libaap_adplayer.so` (`aa-dr/packaging/common.sh` `WAA_PLAYER_SHA256`). Gate cases S (unarmed, host) and O
(armed, qemu).

AAC first (`chswap.c`): with the AAC advert, the receiver's media codec list is [PCM_48KHZ_2, AAC_LC_48KHZ_2] and
`CCAudioSink::cc_audiosink_init` (0x45b14) registers each media sink on a channel fixed by its codec (`mov r6,#15` for
AAC at 0x46238, `mov r6,#4` for PCM at 0x46240); the ServiceDiscoveryResponse lists services by channel id, so the
stock order is PCM (4) before AAC (15). When the offer guard lets the derived file through, chswap exchanges the two
immediates in the running aap_service (pinned executable: first PT_LOAD at 0x8000 R+X size 0x1e3668, ET_EXEC, entry
0x16d10, and the media codec branch 0x461fc..0x4620b plus both assignments; mprotect, two stores, mprotect back,
`__clear_cache`): the AAC sink is listed first on channel 4, the PCM sink on 15 (`first=aac`; `/tmp/waa-aac/chswap`
`aac-first`, else `mismatch`, `error why=...`, `skip why=exe`). The parse comes long before any session builds its
sinks (the owner's car: 49.1 s and 75.8 s), so no thread runs that code meanwhile. The guidance sink (channel 5) and
everything else of both media sinks stay as they were. Proof: `waa/tests/receiver` media cases (the stock
aap_service with this adapter and the real player; the phone sets up either sink and the tone plays).

Counters: `/tmp/waa-aac/state` (one line: `starts configs bad_config no_config wrapped adts oversize push_fail
errors playing start_ms playing_ms aac_players pcm_media_players pcm_media_pushes aac_bytes pcm_bytes audio_ms
gap200 gap1000 gap_max gap_at unit_ms push_wait wait_run armed pcm_starts slot_moved reactivated offer first
defaulted asc`;
`pcm_starts`: plays of the PCM media player; `offer`/`first`: `-` until the derived file was opened), read by the
daemon per session
(`waa/daemon/stream.c`): an error, a failed or oversize push, a missing/invalid configuration, or no PLAYING within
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

Gate: `waa/tests/aacfix/run.sh` (stock player under qemu-user; cases O A B K B2 B3 B4 C D E E2 E3 F P M K2 M2 M3 M4 L M5 G H Q in
`gate.py`, and
S: the adapter built for the host in front of `standin.c` with a player at a fixed address, for a replacement
player at a freed player's address, which the qemu allocator does not reproduce;
G, H and Q check the gap fields against the driver's own clock around each push, the byte totals exactly).
Only the car can show: whether the phone opens the AAC sink, its bitrate (now in the row: `aac_bytes` over
`audio_ms`), the i.MX6 decoder's timing and CPU, the real ALSA device and the audio manager's AudioActive, and
whether the gaps the row records are what the owner hears as cuts.
