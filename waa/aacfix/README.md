# aacfix: AAC media for the stock receiver (stream mode `aac`)

`libwaa-aacfix.so` is preloaded into the stock `aap_service` only by the wireless candidate configuration
(`aa-dr/packaging/common.sh stage_waa_candidate`: first in aap_service's `LD_PRELOAD`, in front of
oem-aa-mod's `libpatch-aap_service.so` on the owner's car). A start with wireless off never loads it.
Its four state files (`/tmp/waa-aac/state`, `video`, `chswap`, `vwin`) have one writer, `state.c`
(`waa_state_write`: a private 0700 directory of this uid, `<name>.tmp` opened `O_NOFOLLOW` 0600 and truncated, renamed
over `<name>`, removed on failure; cancellation off for the write).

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
reproduces it). A PCM player is never changed, whatever the block says. Per player, a buffer is the configuration
(the stock aap_service replays it at the front of the queue at each playback start, AudioDataWorkItem::run, but it
is taken wherever it comes: gate F, host S) when it is 2..5 bytes and parses as an AudioSpecificConfig (rate index
< 13, 1..7 channels): object type 2 (AAC-LC) is taken (`configs`, `asc=<hex>`); object type 5 or 29 (HE-AAC) is
taken but marks the stream as not LC (`bad_config`; its units then pass raw and are counted `no_config`, never
framed as LC); anything else is an access unit. A raw AAC-LC frame from an encoder starts with an SCE or CPE
element of instance tag 0, whose first five bits read 0 or 4..7, never 2, 5 or 29, so the two cannot be confused.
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
is one of the installer's derived files (`/data_persist/mx5-aa-dr/waa/aap-ucp.aac.xml`, `aap-plain.aac.xml`), AAC is
offered (`offer=aac`) only when, in this process, (1) the slot repair is armed, (2) this unit's decoder self-test
passed: `/data_persist/mx5-aa-dr/waa/aac-selftest` begins with the word `pass` (SPEC.md "Interface"; written by the
installer and the daemon), and (3) in aap_service, the AAC-only advert below is in force. Otherwise the live file it
was derived from (`/etc/aap_system_attributes_UCP.xml`, `/etc/aap_system_attributes.xml`) is opened instead
(`offer=stock`, `offer_why=slot-unarmed|selftest|advert`). The decision is taken at the first open and kept for the
process (the stock code opens the file twice: size, then parse). Every other path passes through. The installer
derives the files only on the pinned `usr/lib/libaap_adplayer.so` (`aa-dr/packaging/common.sh` `WAA_PLAYER_SHA256`).
Gate cases S (unarmed, host), O (armed, self-test passed), O2 O3 O4 (no marker, `fail ...`, `passed`: the live file).

AAC-only advert (`chswap.c` `waa_advert`): the phone keeps one sink per audio stream and over Wi-Fi prefers PCM when
both are offered, so AAC must be the ONLY media sink. CoreController::cc_init zeroes a two-word array on its stack
(0x390b0/0x390b4), fills it through AAPConfigurations::aap_config_get_audio_config (0x1757c; its media case ends at
0x177c4..0x177d4 with `ldm r8,{r0,r1}` / `stm r5,{r0,r1}`, r8 = the attribute list [PCM_48KHZ_2, AAC_LC_48KHZ_2] of the
derived file) and hands it to `CCAudioSink::cc_audiosink_init` (0x39160), which stops at the first zero entry as for
a stock one-entry list; the getter runs at every session. AAC only (`advert=aac`, `/tmp/waa-aac/chswap` `aac-only`):
0x177c8 `e8980003` -> `e5980004` (`ldr r0,[r8,#4]`) and 0x177d4 `e8850003` -> `e5850000` (`str r0,[r5]`): [AAC, 0];
and the channel words `mov r6,#15`/`mov r6,#4` at 0x46238/0x46240 exchanged so the AAC sink sits on channel 4, the
stock media channel. PCM only (`advert=pcm`, `pcm-only`; applied at a verdict, for every LATER session of the
process): 0x177c8 back to `e8980003`, 0x177d4 `e5850000`: [PCM, 0], channel words back to stock (PCM on 4).
Pinned executable (first PT_LOAD at 0x8000 R+X size 0x1e3668, ET_EXEC, entry 0x16d10), the getter's five words
0x177c4..0x177d4 (each patched word stock or ours), the media codec branch 0x461fc..0x4620b and the channel words
(stock or swapped); otherwise `mismatch` and nothing changes. The list is patched first (a failure there:
`error why=<page|mprotect|restore> step=list`, nothing advertised differently, and the offer guard opens the live
file: `offer_why=advert`); a failed channel step keeps the list (`aac-only error ... step=channel`: the one media sink
on channel 15). The sequence (`waa_aap_exe`, `waa_pinned_text`, `waa_patch`: mprotect, stores, mprotect back,
`__clear_cache`) is one hidden copy that `vwin.c` uses too; gate case PH drives its failure paths. The parse comes
long before any session builds its sinks (the owner's car: 49.1 s and 75.8 s). Guidance (channel 5) and the other
sinks are untouched. Proof: `waa/tests/receiver` media cases.

Playback paths (SPEC.md, aac3; `aacfix.c` "the playback paths"): with an AAC offer (`offer=aac`) the phone's media
reaches the one AAC player; nothing ends the session. `path=` names the path of the current (or the ended) session:
- `own` (primary): at the session's first unit the adapter builds the rescue PCM player (the stock
  `gst_media_audio_player_init` with the PCM media block: 2 ch, 48000 Hz, 16 bit, codec 3, stream 0xa03, the AAC
  player's device), plays it through its own play hook (the slot repair) and, when the AAC player had been activated
  already, activates it (`AudioActive(0xa03,1)`); and its own pipeline `appsrc max-bytes=32768 ! aacparse ! beepdec !
  audioresample ! audio/x-raw-int,rate=48000,width=16,depth=16,channels=2,signed=true,endianness=1234 ! appsink
  sync=false max-buffers=8` (GStreamer 0.10 and libgstapp resolved from aap_service's global scope: no NEEDED of
  ours). Every unit, ADTS-framed as above (the default framing when no configuration came), goes into the appsrc
  (`own_units`); the appsink's buffers go into the rescue player's stock push (`own_pcm` bytes, `rescued` pushes;
  the stock push answers -2 while the player is not active yet and keeps up to 50 buffers itself, `own_wait`).
  `own_first_ms`: from the session's first unit to the first PCM. The units are answered 0 at once.
- `stock` (secondary): from OWN_FIRST_MS (3 s) after the session's first unit on, the own path must have produced at
  least half the PCM its units stand for (4096 bytes each), and its bus must be free of errors; otherwise (and when
  the pipeline cannot be built) the adapter switches in the same session (`switch=1`): pipeline to NULL and released,
  rescue player stopped, the AAC player back in the 0xa03 slot and activated, and from this unit on the units go
  ADTS-framed into the stock AAC player as before (its chain resamples to 44.1 kHz).
- `pcm`: a media buffer longer than any AAC-LC unit (> 2048 bytes; a stereo AAC-LC unit is at most 1536) at the AAC
  player is PCM sent into the AAC sink: played through the rescue player at once (`rescued`). The daemon settles on
  stock after the session (`why=phone-pcm`) only when NO AAC unit came (`own_units=0`, `wrapped=adts=0`): `rescued`
  also counts the PCM the own decoder produced, so it is not by itself a sign that the phone sent PCM.
Verdict (`verdict=`, `verdict_ms=` CLOCK_MONOTONIC): `aac-dead` when the stock path, from STOCK_PLAYING_MS (5 s) after
its first unit, is not PLAYING, or its AAC player's bus has posted an error in this session, or the media device got
less than half the frames its units stand for (the adapter counts the frames written to that ALSA device through
its `snd_pcm_writei` hook while the stock path runs: beepdec can fail on every frame without telling the bus);
`aac-he` (an HE-AAC configuration: nothing here decodes it as LC); `aac-unknown-player` (media pushes to a player
whose construction was not seen). At the verdict the adapter publishes the state at once and switches the advert to
PCM only for every LATER session of the process (`advert=pcm`); the session itself is not ended. Stop (the phone's
pause): the own pipeline goes and is rebuilt at the next unit (no stale audio after a Start), the rescue player
stops with the AAC player. deinit (the session's end): the pipeline and the rescue player go before the stock AAC
player; the next session starts from nothing (the counts and the verdict stay). A session without media builds
nothing. Gate: `waa/tests/aacfix` W1..W7, `waa/tests/receiver` media cases. Fault builds for the gates only:
`make OWN_CHAIN="<elements>"` replaces the chain (a chain that cannot be built; one that never outputs).

Self-test (`aac-selftest.sh`, `aac-selftest.aac`: payload files next to `libwaa-aacfix.so`; SPEC.md "Interface"):
`sh aac-selftest.sh <clip> <private tmpfs dir>` decodes the 3 s clip (the gate's 1 kHz AAC-LC 48 kHz stereo tone,
ADTS) through the own path's chain into a file in the directory, with a private registry of the four plugins it
needs (`libgstcoreelements`, `libgstaudioparsers`, `libgstaudioresample`, `libmfw_gst_beep`; the stock registry is
never read or written), at nice 19, killed by its own clock after 15 s; prints `pass ms=<n> bytes=<n>` (exit 0) or
`fail why=<eos|error|short|timeout|missing> ms=<n>` (exit 1); the caller appends `build=`. Pass: "Got EOS", no
"ERROR:", at least 518400 bytes. It removes what it created. Gate T1..T4 (stock BusyBox ash, qemu): pass in about
1.5 s under qemu (581632 bytes), a corrupt clip `fail why=error`, a hanging decoder `fail why=timeout` at 15.1 s, a
missing plugin `fail why=missing`. Test seams for the gate only: `GST_LAUNCH`, `GST_PLUGIN_DIR`.

Counters: `/tmp/waa-aac/state` (one line: `starts configs bad_config no_config wrapped adts oversize push_fail
errors playing start_ms playing_ms aac_players pcm_media_players pcm_media_pushes aac_bytes pcm_bytes audio_ms
gap200 gap1000 gap_max gap_at unit_ms push_wait wait_run armed pcm_starts slot_moved reactivated offer first
defaulted asc unknown_media_pushes unplayed advert offer_why path own_units own_pcm own_first_ms own_err own_wait
rescued switch verdict verdict_ms`; `advert`: `aac` (AAC only), `pcm` (PCM only after a
verdict) or `stock` (unpatched); `offer_why`: why the live file was opened (`-` none);
`pcm_starts`: plays of the PCM media player; `offer`/`first`: `-` until the derived file was opened;
`unknown_media_pushes`: in an AAC offer, pushes to a media-stream (0xa03) player whose construction the adapter did
not see, so its AAC passed raw and nothing else counted: a fingerprint or wrapping change; guidance and voice
players are not counted, gate case O; `unplayed`: AAC Starts whose first audio did not reach PLAYING within 5 s and
that a later Start replaced, so a quiet Start does not erase the earlier unmet PLAYING; `starts` counts only plays
the stock play took), read by the daemon per session and at each minute sample of an active session
(`waa/daemon/stream.c`): an error, an oversize push, a missing/invalid configuration, no PLAYING within
5 s of the first audio after the phone's latest AAC Start (`unit_ms`, wrapped or ADTS, cleared at each Start) or of
an earlier one (`unplayed`), 500 refusals in a row by the stock push after PLAYING (`wait_run`: -2 is its only
refusal; `push_fail`, any other answer, is counted on both framing paths but stays 0 on this firmware), or media only
to unknown players sets `stream-mode` to `stock` for the next start (`why=aac-<what>`) only for an adapter that
reports no playback path. The ladder (SPEC.md "The design"; `waa/daemon/README.md` "Stream mode"): INSTALL runs
this unit's decoder self-test and writes `aac` only when the marker says `pass`, otherwise `stock
why=selftest-<reason>` (`aa-dr/packaging/common.sh` `waa_selftest_run`/`waa_selftest_default`); the daemon's start-time re-run and its
1 s verdict poll write the same marker and mode rules. A derived session the adapter judged healthy keeps `aac`: `path=own` with `own_pcm>0`, or
`path=stock` with wrapped/ADTS frames after the switch. `path=pcm` with rescued PCM and no AAC unit settles on
`stock why=phone-pcm` at the session's end; a verdict (`aac-dead`, `aac-he`, `aac-unknown-player`) writes `stock`
at once, in the running session. Nothing lifts `stock`: TURN ON and a rebaseline keep it until the next INSTALL.
The daemon rows are `stream` (whose `media=`/`aac_frames=` tell the truth: `aac_frames=own_units` on the own path),
`stream-aac advert= path= own_units= own_pcm= own_first_ms= rescued= switch= offer_why= own_wait= session=`,
`stream-repair`, `stream_verdict why= at= session=` and `stream_selftest <marker line>` at start.
The state is written on the audio thread that changed a count, under the adapter's mutex (a tmpfs write of about
800 bytes, at most about once a second), with cancellation disabled for the write (Fable F5: a cancelled audio
thread would otherwise leave the mutex locked and stop every later push; gate case S). It stays there: handing it
to the video publisher thread would change when the daemon and the gate see the counts.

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
`wait_run` the ones since the last accepted push; before PLAYING after the latest Start a run is the ordinary wait for
the audio manager's activation, after it a run of 500 is the daemon's `aac-push-wait`.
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

## Video measurement (`vidmon.c`)

The same library measures the stock video path, read-only, for the daemon's `video` rows
(`waa/daemon/README.md` "Reading a parked trial"). Every hook calls the next definition with the same arguments
and returns its value; a missing next definition returns the stock function's own failure code (1).

Hooks (all reached through `libaap_vdplayer.so`'s PLT; signatures from its disassembly: each takes the player
record and its second word, the push also the data, size and a 64-bit timestamp on the stack):
- `gst_media_video_player_appsrc_push_buffer(player, hi, data, size, ts)`: one call per H.264 message from
  `aap_plat_vplayer_process_data`. Before the stock push: the arrival time, the size and whether the first slice
  NAL in its first 64 bytes is an IDR or SPS (a key frame); a nonzero return counts as `fails`. `ts` is not read:
  the stock receiver puts its own dequeue time there, not the phone's, and the stock push does not use it.
- `gst_element_factory_make`: for the factory `mfw_v4lsink` only (the stock display sink, `sync=FALSE`) a buffer
  probe on the new sink's `sink` pad that takes the time of each decoded frame reaching it and returns TRUE (the
  buffer passes untouched); every other element is made untouched.
- `gst_media_video_player_play`: a (re)start, the next frame closes no gap. `gst_media_video_player_deinit`: the
  record ends (`ended=1`) and is kept apart for its publication; the next frame or play starts a new record
  (`sid`+1). Frames still reaching the display after a deinit belong to no record.

Per frame: one clock read and a few additions under a mutex; per long gap (over 100 ms, among the ten longest) a
walk of the last 128 arrivals for the second before it. State: `/tmp/waa-aac/video`, one line replaced by rename at
the first arrival of each new second, at a play and at a deinit (at most about once a second, about 2 KB). Under the
mutex both video hooks share, a publication only copies the published counts (about 2.4 KB); the line is formatted
and written after it is released (hy4 R1). The once-a-second publication runs in a publisher thread of the library
(started at the first frame, play or deinit: detached, 64 KiB stack, every signal blocked, waiting on a condition variable while
idle, ending with the process), which the arrival hook only wakes after the stock push: neither video thread
formats or writes the file, so neither the display nor the receiver's acknowledgement of a frame to the phone waits
for it (Codex A03); a publisher that falls behind misses a second. Play and deinit only ask the publisher too (hy4
F4: they ran a whole publication under the publisher's mutex, so a play at an app transition could wait for a
stalled write): a play marks the current record, a deinit copies the ended record aside (under the mutex the hooks
share, before a next frame can start the next record) and the publisher writes it first, then the current record if
it is due. A deinit is in the file after at most the write running at that moment plus its own (two writes; on
tmpfs well under a second, checked within 1 s by case V); the frames counted before the deinit are in it. A record
kept aside is replaced only by the next deinit, so only a whole session shorter than one stalled write could be
lost. Without the thread (its creation failed; the line says `pub=edges`, else `pub=thread`) the frames publish
nothing (Codex P1: no formatting or file write on the frame path; their counts wait in memory) and play and deinit
publish themselves with a try-lock, never waiting; when the lock is busy, its holder sees the request after its
write. aap_service cancels its threads (deferred cancellation, Fable F5): no hook holds one of our mutexes across a
cancellation point, and the one write that does run under a mutex on a stock thread (that fallback, the audio
state below, chswap's state) runs with cancellation disabled, so a cancelled thread never leaves a lock behind (VH,
S). A play without any frame is published whole (`starts=1 frames=0`, `sec=-1`, the four lists 64 zeros, `worst=-`),
and its deinit keeps `starts=1` with `ended=1` (Codex V1; the daemon judges such a record, `waa/daemon/video.c`).
The publisher thread: made with `PTHREAD_EXPLICIT_SCHED` and `SCHED_OTHER` (not the scheduling of the thread that
asks first: aap_service runs some threads at real-time priorities; the inherited attributes only if the explicit ones
are refused). Stack: its deepest call is the line of ten gaps; our frames are about 1 KB on ARM (`-fstack-usage`:
`write_snap` 832 bytes, the 4 KiB line buffer is static, no other large automatic array) plus `snprintf`/`qsort` of
libc; case VH measures the whole thread's high-water at about 11 KB of its 64 KiB in its AddressSanitizer build on
x86-64 (larger frames than the car's), checked at most 16 KiB. A wake-up during a write is not lost (`q_want` is set
again; the next pass sees it). After `fork()` (aap_service calls `system()`; the child execs at once) a hook run in
the child would not wait on a lock held by the parent's publisher at the fork: no hook takes `p_mx` except with a
try-lock; `v_mx` and `q_mx` are held only for a copy or a flag (VH forks during a stalled write and runs push, play
and deinit in the child); no `pthread_atfork`. A process that exits during a write leaves `video.tmp`: the next
start's first publication truncates and replaces it (`O_CREAT|O_TRUNC|O_NOFOLLOW`; VH).
`starts` counts the plays the stock play took; `probe` counts the display probes installed since the last deinit
(the session's own sink). The line holds the
session counts (`frames out bytes keys fails frame_max gap100 gap250 gap500 gap_max gap_at out_gap100 out_gap250
out_gap500 out_max out_at first_ms last_ms starts sid ended probe`), the per-second lists of the latest 64 seconds
ending at `sec` (`fin fout kib fmax`: frames in, frames shown, KiB, largest message in KiB) and the ten longest gaps
(`worst=at/gap/size/before_frames/before_kib/after_frames/after_kib/key/quiet,...`, `oworst=at/gap,...`), and the
busiest 500 ms of the current and the previous clock minute by bytes (`burst=minute/at/frames/bytes_kib/arrival_ms,...`:
a sliding window over the latest 128 arrivals, a few additions per frame). Every field is a count or a
CLOCK_MONOTONIC time: ten long gaps make about 1.3 KB; only the types' extremes (20-digit times, 10-digit
per-second counts) reach 4509 bytes, over the daemon's 4095, so a line that does not fit the 4096-byte buffer is
not written at all (never a cut line; VH builds a 1024-byte buffer to see it, `VIDMON_LINE`). Frames after the latest publication in the same second reach the
file with the next publication (the next second's first arrival, a play, the deinit); when the stream stops without
a deinit, up to a second of them waits for it.

Gate: case V of `waa/tests/aacfix/run.sh` drives the stock push under qemu-user (the stock init needs the i.MX
decoder and sink, so the driver's appsrc feeds a filesink registered under the name `mfw_v4lsink`); case VH runs
`vidmon.c` on the host with the two hooks on two threads and a stalled state directory. Not covered:
the real `vpudec` and `mfw_v4lsink` (whether the probe sits on the car's sink pad shows as `probe=1` and `out` > 0
in the car's rows), the phone's real messages (whether they start with an Annex B start code: `keys` > 0), and the
cost on the i.MX6.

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
Fable F7 (restoring R+X unconditionally): oem-aa-mod 0.10.0's patcher (`mazda/patches/aap_service/navi/navi.cpp`,
its constructor) writes one code word at 0x173eb4 (page 0x173000) between its own mprotect RW and R+X, and a vtable
slot at 0x1f7d2c (page 0x1f7000) between RW and R; it never leaves a code page writable to write later, and neither
page is ours (0x40000 here, 0x46000 for chswap), so restoring R+X changes nothing of its; no code change.

State: `/tmp/waa-aac/vwin`, one line: `window=<n> pid=<pid>` | `stock why=<absent|stock|invalid> pid=..` |
`mismatch at=0x400a0 pid=..` | `error why=<mprotect|restore> pid=..`.

Value: 8, written by the installer (`aa-dr/packaging/common.sh` `waa_stream_prepare`, as for `stream-mode`): every
INSTALL that leaves wireless on writes 8, also over the daemon's `stock`; TURN ON and a rebaseline keep a valid value
(`stock` or 4..12) and write 8 only over an absent or invalid entry; TURN OFF keeps it; REMOVE deletes it. At 60 fps 8 frames cover 133 ms of acknowledgement delay (4: 67 ms), at 30 fps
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
