# aacfix: AAC media for the stock receiver (stream mode `aac`)

`libwaa-aacfix.so` is preloaded into the stock `aap_service` only by the wireless candidate configuration
(`aa-dr/packaging/common.sh stage_waa_candidate`: first in aap_service's `LD_PRELOAD`, in front of
oem-aa-mod's `libpatch-aap_service.so` on the owner's car). A start with wireless off never loads it.
Its nine state files (`/tmp/waa-aac/{state,video,video-play,video-starts,inputs,chswap,vwin,ping,gaps}`) share the writer in `state.c`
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
for reading the codec from the shared block. At the AAC sink, a buffer over 2,048 bytes is treated as PCM (`pcm_bytes`); otherwise a unit whose ADTS frame would exceed 8,191 bytes passes unchanged (`oversize`) (AAC-LC stereo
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
is one of the installer's derived files (`/data_persist/mx5-aa-dr/waa/aap-ucp.aac.xml`, `aap-plain.aac.xml`), it opens the 30 fps copy
and offers AAC (`offer=aac`) only when, in this process, (1) the slot repair is armed, (2) this unit's decoder self-test
passed: `/data_persist/mx5-aa-dr/waa/aac-selftest` begins with the word `pass` (SPEC.md "Interface"; written by the
installer and the daemon), and (3) in aap_service, the AAC-only advert below is in force. Otherwise the live file it
was derived from (`/etc/aap_system_attributes_UCP.xml`, `/etc/aap_system_attributes.xml`) is opened instead
(`offer=stock`, `offer_why=slot-unarmed|selftest|advert`), so discovery keeps the live 60 fps. The decision is taken at the first open and kept for the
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

Playback path (SPEC3.md, aac3; `aacfix.c` "the playback path"): with an AAC offer (`offer=aac`) the phone's units go
to one path, our own decoder into the rescue PCM player (`path=own`); the stock AAC player receives the stream's play,
stop and deinit but never a buffer. `path=` is `none` until this session carried media; an ended session's values stay
until the next session begins.
- The rescue PCM player: at the session's first unit the stock `gst_media_audio_player_init` with the PCM media block
  (2 ch, 48000 Hz, 16 bit, codec 3, stream 0xa03, the AAC player's device), played through our play hook (the slot
  repair) and activated when the AAC player had been activated already (`AudioActive(0xa03,1)`).
- The own pipeline, a fresh one at the first unit after every Start: `appsrc ! aacparse ! beepdec ! audioresample !
  audio/x-raw-int,rate=48000,width=16,depth=16,channels=2,signed=true,endianness=1234 ! appsink sync=false
  max-buffers=8` (GStreamer 0.10 and libgstapp from aap_service's global scope: no NEEDED of ours). Every unit,
  ADTS-framed as above, goes into the appsrc (`own_units`); each decoded buffer into the rescue player's stock push
  (`own_pcm` bytes, `rescued` pushes, taken `resc_ok`, refused `resc_wait`). The units are answered 0 at once.
- The newest audio: when more than 47 units (1 s) wait undecoded and callbacks arrive less than 10 ms apart, the decoded
  PCM is discarded at our appsink, not pushed (`own_skip`, in units): the decoder still decodes every unit in order
  and catches up, and the rescue player gets the freshest second (also no 40/200 ms refusal sleep throttles the
  decoder while it is behind). While the rescue player is not activated it is handed at most 50 buffers per Start
  (the stock push keeps everything it accepts before the activation on a session's first Start: 192 kB/s), the rest
  is discarded the same way; after a late activation at most about 1 s of old audio plays. Feed-side bound: a unit that would leave more than 141 units fed and not decoded is
  dropped (`own_drop`, also the units a pipeline held when it went, and the units that arrive while no pipeline may
  be built; `own_q_max`). A catch-up burst is not a failure. Below the decoder the rescue player's stock queue keeps
  the newest 50 buffers, as for the PCM path.
- Failure of a pipeline, judged at each unit, only on what the adapter observes itself: a bus ERROR of our pipeline;
  before its first PCM, 141 units offered AND 8 s since its first unit (`own-noout`: a cold decoder may be reading its
  codec library from a stalled flash); after it, 141 units offered AND 3 s since its last PCM (`own-stall`); it
  cannot be built (`own-build`; a missing element fails, a part-built pipeline is not used). Decoded silence is PCM
  like any other (counted in bytes, never by amplitude). Every failure destroys the pipeline and rebuilds it
  (`own_rebuild`): the first rebuild of a failure streak at once, the next ones at most one per 141 units received
  since the previous rebuild (the units between are dropped), before and after a verdict alike: a transient cause
  that goes away brings the music back in the same session. The streak is per session: +1 at each failure, 0 again
  when one pipeline gave 1410 units' worth (30 s) of PCM. The verdict: a streak of 2 when the failing pipeline gave
  no PCM at all, or a streak of 4 (pipelines that play a little and die again and again); `verdict_why` is the
  reason of the failure that completed it. A Start always gets a fresh pipeline at its first unit; no pipeline is
  built between a Stop and the next Start; a Start that finds a pipeline still running (no Stop before it) destroys it
  first, so every Start has fresh evidence.
- Not routed (the v1.6.3 symptom), keyed on the rescue player's activation byte (+0x69, set by the audio manager's
  `AudioActive`; acceptance proves nothing: on a session's first Start the stock push accepts and keeps every buffer
  before the activation), while the media device got no non-zero frame in this Start (`dev_nz`, counted by the
  adapter's `snd_pcm_writei` hook on the AAC player's device): (a) activated: 235 units' worth (about 5 s) of
  non-zero PCM handed to the rescue player since the byte was first seen set in this Start (`own_nz`); (b) never
  activated in this Start: 600 units' worth of non-zero PCM decoded in this Start, handed over or not (`own_nz0`;
  600, not 470: with the 50-buffer hold below nothing throttles the decoder, so 470 is reached after about 10 s of
  media, and a first Start whose activation comes after 520 units, about 11 s, must not be judged; 600 is about 13 s
  of media, on a first Start and on a later one alike). Silence in, no evidence.
  Volume and mute are mixer controls below the hook (`etc/asound.conf.LHD`: `androidautoMainAudio` is a plug into
  the softvol `AndroidAutoVol`, control `aautoMuxAAutoIn`, into `telephony_asymed`), so they do not change what it
  sees. A refusal (-2) is never a fault by itself (it is counted): the stock push
  refuses every buffer between a Start and its activation (car log 2026-11-23: 0.3 to 0.5 s, up to 14 pushes).
  What the car does with the stream (same log, parked): the assistant and guidance take focus as "Mix", the media
  stream stays granted and the phone stops media by itself (165 ms after the microphone opened); at a call the
  audio manager takes the stream away (mute, amplifier source to the telephone) 3.1 s BEFORE the phone's Stop and
  does not tell the players: the activation byte stays set until the stock stop. (a) needs a Start whose device
  count is still zero, so it cannot fire in a Start that already reached the device, and no interval in that log
  comes near (b). A phone's Stop alone changes nothing at the audio manager.
  Known limit: a media Start made while a call holds the cabin is never activated; if the phone streams audible
  media into it for 12.8 s, (b) fires (one strike, PCM for this boot). A healthy session clears it for later sessions and
  later boots; a later fault in the SAME session that cleared it counts on from the cleared strike (daemon
  README, strike rule). Not seen in
  the car logs so far.
- `pcm`: a media buffer longer than any AAC-LC unit (> 2048 bytes; a stereo AAC-LC unit is at most 1536) at the AAC
  player is PCM sent into the AAC sink: played through the rescue player (`rescued`). While the rescue player is not
  activated it is handed at most 50 of them per Start, as on the own path; the rest is discarded, answered 0 (taken:
  the receiver does not retry it) and counted in `own_skip` (its bytes in 4096-byte units); `pcm_bytes` counts every
  buffer that arrived (gate case W31). The daemon settles on
  stock (`why=phone-pcm`) only after two wireless sessions in a row in which NO AAC unit came (`own_units=0`,
  `wrapped=adts=0`): `rescued` also counts the PCM the own decoder produced. Not authorised by the negotiated
  setup codec: the preload never sees the Setup.
Verdict (`verdict=aac-dead`, `verdict_why=` `own-error|own-noout|own-stall|own-build|not-routed`, `verdict_ms=`
CLOCK_MONOTONIC, `win_units`/`win_out`: units offered and PCM bytes of the failing pipeline, or units of sound and
device frames; also `aac-he` (`he-aac`) and `aac-unknown-player` (`unknown-player`)): for the process. The adapter
publishes at once and patches the list to PCM only for every later session of the process; `advert=` is what the
list really holds, `advert_req=` the request when they differ (a failed change is tried again when the next session
begins). After a verdict a Start still gets a fresh pipeline, not judged again.
Stop (the phone's pause; a mute press on this car): the own pipeline goes; the rescue player is stopped first, then
the AAC player, both on this thread: the stock players of stream 0xa03 share one retry list (`libaap_adplayer.so`
`listGstBufMedia`, drained by a stop and by a push), so no two stock operations on it may run at once (Codex R01).
The whole Stop of a media player (the own pipeline's teardown, both stop calls, the finished Start's latch) runs under
one mutex taken first (the adapter's own lock may be taken inside it, never the other way round), so the session-end
stop (session thread: exe 0x35c68 -> 0x4571c -> 0x45740) and a queued phone Stop (media work thread) run one after the
other: a second Stop that came in while the first was joining the decoder could otherwise stop the AAC player before
the rescue player, the AAC stop drained refused PCM of the shared retry list into the AAC player's appsrc, and that
player's next activation crashed (Fable N1; gate cases W34, W35). The session's AAC player is known from its play in an AAC offer, so a Stop
before its first unit stops the session too: a unit or a PCM buffer queued behind any Stop (or arriving after the
deinit) builds no pipeline and no rescue player and is answered 0 (units in `own_drop`, PCM in `own_skip`; gate cases
W32, W33) until the next Start. `stop_ms_max`: the session's longest; under qemu 0.48-0.71 s in the gates' order (the activation before the first
unit), about 0.88 s in the car's order (the first unit before the activation: the idle AAC player's stock stop then
waits its full 550 ms; 1.12-1.18 s inside the activation delay), about 1.1 s with refused buffers held. It runs on the
media sink's own work thread; only the next media Start waits behind it. Expect 860-880 ms on the car.
The adapter's own lock `g_mx` inherits priority (PTHREAD_PRIO_INHERIT): the media work thread (SCHED_FIFO 15 on the
car) takes it in the push hook while the decode thread (SCHED_OTHER) may hold it across the state file write. `pi=1`
only when both `pthread_mutexattr_setprotocol` and `pthread_mutex_init` answered 0; `pi=0` is the static normal mutex
(qemu gate: `pi=1`; host case S refuses the protocol call: `pi=0`). The
`snd_pcm_writei` hook on the stock audio sink thread counts with atomic adds and takes the lock only for the
session's one `first_write_ms` stamp. deinit: the pipeline and the
rescue player go before the stock AAC player. A new AAC player's construction begins a new session (`sess=`); a
pipeline or rescue player its predecessor left without our deinit hook is released first, with its configuration.
Scheduling: on this car aap_service runs its audio sink thread at SCHED_FIFO 15 on CPU 0 (car logs: "Setting thread
priority to 15, Policy 1", "Setting thread affinity to 0"; exe 0x45aa8 `set_thread_prio`, 0x5a9c4 takes a CPU
number), and the stock audio code pins its stream threads to CPU 0 at SCHED_RR 16 (`libaap_adplayer.so`
stream-status handler lib+0x2420) and its run thread at SCHED_RR 10. CPU 0 was the busy core of the car's drive
(idle 132 of 9417 ticks against 4533 of 9458 on CPU 1). Our streaming thread comes from GLib's shared pool and inherits
either; at its first buffer, inside the task before any element works on it (appsrc's src pad probe), it takes
SCHED_OTHER priority 0 and every online CPU (0x3 on the car), never a real-time policy; no stock thread is touched.
`own_sched=<inherited>><after>` (each `<policy>/<prio>`, policy `fifo|rr|other|x`, priority shown as 0..99) is what
the task carried when it came and what it observes after those calls, `>fail` appended when one was refused (e.g.
`fifo/15>other/0`, `rr/16>rr/16>fail`; at most 22 characters, `other/99>other/99>fail`); `own_aff=<mask>` the CPUs
after them (host case SC with interposed calls: under qemu as non-root the real-time policies cannot be held, so the car
is where these two keys tell). `own_cpu_ms`: the streaming threads' CPU as deltas of their thread clock from their
first buffer, plus the feeding of the appsrc on the media work thread; not the rescue player's own threads.
Device evidence (`dev_nz first_write_ms xrun`): the `snd_pcm_writei` hook counts writes to the media device (the AAC
or PCM media player's ALSA device, else `androidautoMainAudio`) from the session's first media push to its end, through
any media player: the own path, PCM into the AAC sink, and the stock PCM media player (a stock-mode start, a PCM-only
advert after a verdict, the phone's PCM in an aac-mode start; gate cases P and M). The adapter is in aap_service's
preload in every wireless start, stock mode or aac (`aa-dr/packaging/common.sh stage_waa_candidate`: the candidate
configuration always carries it; the stream mode only chooses the attribute file); a start with wireless off never
loads it. USB takeover of a wireless-start receiver retains the preload and can produce wired state. Per write: the device name and the zero scan, as before; the lock
only for the one stamp; own AAC also samples the separate player meter. `dev_nz`: non-zero frames (reset at each AAC Start and at each play of the stock PCM media
player, not at the rescue player's own play; gate case P2); `first_write_ms`: the session's first media push to the first non-zero write; `xrun`: writes answered -EPIPE.
`own_fail`: the reason of the session's latest pipeline failure (`-` none), also when no verdict followed.
`switch=0` and `switch_why=-` are constants (v3 has no second path; kept for the daemon's parser).

Measurement keys (the daemon samples the line during a session: a drive ends with a power cut, so a value that is not
on the line when the power goes does not exist afterwards):
- `pi=<0|1>` as above.
- `stops=` Stops of the session's AAC player (every one, also a second Stop of a paused player at the session's end).
- `act_ms=` the latest AAC Start: its play to the first time the rescue player's activation byte (+0x69, the audio
  manager's `AudioActive`) is seen set, `-1` not seen. Read where PCM is handed to the rescue player (each decoded
  buffer of the own path, each PCM buffer sent into the AAC sink, there after the rescue player's construction and
  play), so it is an upper bound: the byte is seen at the next buffer after it was set. On the own path that is the
  next DECODED buffer, so on a healthy Start `act_ms` is the later of the activation and the first PCM (gate W1: about
  650 ms for an activation 100 ms after the play). `ls_wait`/`resc_wait` count the rescue pushes the stock push
  refused: evidence of refusals, not an activation delay (the stock player can accept before the activation and
  refuse after it; gate W31 had `act_ms=3703` with `resc_wait=0`). `act_max=` the session's longest, `-1` none.
- `own_rx=` units received by the own path this session, fed or not (`own_units` counts only those fed; the rest are
  in `own_drop`).
- The finished Start, latched by the Stop hook once its own pipeline is gone (nothing more is handed over; the next
  play resets them), published once the stock stops returned (one state write per Stop): `ls_n` Starts finished by a Stop this session (a Start ended by a session
  end or by the next play without a Stop is not latched); `ls_dur` ms from its play to the Stop; `ls_act` its
  `act_ms`; `ls_stop` ms the Stop took (own pipeline, rescue stop, AAC stop; as `stop_ms_max`); `ls_units` units
  received in it; `ls_nz0`, `ls_nz` its `own_nz0`, `own_nz`; `ls_dev` its `dev_nz` when the stock stops returned
  (the writes of their drain included; a Start begun meanwhile on another thread: when the Stop took the Start);
  `ls_wait` rescue pushes refused in it.
`own_nz`: units' worth of non-zero PCM handed to the rescue player since its activation byte was first seen set in
this Start, accepted or refused; `own_nz0`: units' worth of non-zero PCM decoded in this Start.

Scope of every key (as `aacfix.c` keeps them; a session's values stay until the next session begins):

| Scope | Reset | Keys |
|---|---|---|
| process | never | `pid gen sess starts wrapped errors push_fail oversize no_config bad_config pcm_media_players pcm_media_pushes aac_bytes pcm_bytes audio_ms gap200 gap1000 adts push_wait wait_run pcm_starts slot_moved reactivated defaulted unknown_media_pushes unplayed own_units own_pcm own_err rescued playing aac_players configs own_wait asc` |
| process, set once | the verdict / the offer / the constructor | `verdict verdict_why verdict_ms`; `offer first offer_why advert advert_req armed`; `resolved pi`; constants `switch switch_why` |
| process, latest AAC Start | its play | `start_ms unit_ms playing_ms` |
| process, newest media player | its construction | `gap_max gap_at` |
| session | its first media player's construction | `path own_first_ms first_write_ms resc_ok resc_wait own_drop own_skip own_q_max own_rebuild own_fail own_cpu_ms xrun stop_ms_max win_units win_out own_aff own_sched stops act_max own_rx ls_n` and the finished Start `ls_dur ls_act ls_stop ls_units ls_nz0 ls_nz ls_dev ls_wait` (replaced at each Stop that finishes a Start; `ls_dev` taken when the stock stops returned, the rest once the own pipeline is gone) |
| latest AAC Start | its play | `own_nz own_nz0 act_ms`; `dev_nz` also at each play of the stock PCM media player |
| session | its first media player's construction | `ag200` through `ag2000` count intervals between media arrivals. `zr200` through `zr2000` count uninterrupted runs of all-zero device writes that end with sound. The six lower bounds are 200, 300, 500, 700, 1000 and 2000 ms. |

`own_first_ms` is the session's first pipeline only; `win_units win_out` belong to the session in which the verdict
fell (later sessions of the process show 0 with the process's `verdict`); `sess` is the preload's count of sessions.
Gate: `waa/tests/aacfix` W0..W36, SC, SW; `waa/tests/receiver` media cases. Fault builds for the gates only: `make
OWN_CHAIN="<elements>"` (a chain that cannot be built, one that never outputs, a slow one, a bus error after 5, 100
or 1500 buffers), `make COLD_MS=<ms>` (the streaming thread stalls at its first buffer), `make STALL_AFTER=<n>`
(every pipeline gives no PCM after n buffers), `make FAIL_FIRST=<n>` (the first n pipelines give none), `make
REFUSE_AFTER=<n>` (the rescue push refuses from the n-th push of a Start on, sleeping 40 ms as the stock one does).

Self-test (`aac-selftest.sh`, `aac-selftest.aac`: payload files next to `libwaa-aacfix.so`; SPEC.md "Interface"):
`sh aac-selftest.sh <clip> <private tmpfs dir>` decodes the 3 s clip (the gate's 1 kHz AAC-LC 48 kHz stereo tone,
ADTS) through the own path's chain into a file in the directory, with a private registry of the four plugins it
needs (`libgstcoreelements`, `libgstaudioparsers`, `libgstaudioresample`, `libmfw_gst_beep`; the stock registry is
never read or written), at nice 19, killed by its own clock after 15 s; prints `pass ms=<n> bytes=<n>` (exit 0) or
`fail why=<eos|error|short|timeout|missing> ms=<n>` (exit 1); the caller appends `build=`. Pass: "Got EOS", no
"ERROR:", at least 518400 bytes. It removes what it created. Gate T1..T4 (stock BusyBox ash, qemu): pass in about
1.5 s under qemu (581632 bytes), a corrupt clip `fail why=error`, a hanging decoder `fail why=timeout` at 15.1 s, a
missing plugin `fail why=missing`. Test seams for the gate only: `GST_LAUNCH`, `GST_PLUGIN_DIR`.

Counters: `/tmp/waa-aac/state` (one line: `pid gen sess starts wrapped errors push_fail oversize no_config bad_config
pcm_media_players pcm_media_pushes aac_bytes pcm_bytes audio_ms gap200 gap1000 adts push_wait pcm_starts slot_moved
reactivated defaulted unknown_media_pushes unplayed own_units own_pcm own_err own_first_ms rescued switch verdict_ms
start_ms playing_ms gap_max gap_at unit_ms wait_run armed offer first asc advert path verdict playing resc_ok resc_wait
own_drop own_skip own_cpu_ms first_write_ms switch_why verdict_why win_units win_out advert_req own_rebuild own_fail stop_ms_max dev_nz
own_nz own_nz0 own_q_max xrun resolved aac_players configs offer_why own_wait own_aff own_sched pi stops act_ms act_max
own_rx ls_n ls_dur ls_act ls_stop ls_units ls_nz0 ls_nz ls_dev ls_wait
ag200 ag300 ag500 ag700 ag1000 ag2000 zr200 zr300 zr500 zr700 zr1000 zr2000`; at its widest (counts saturated at 7 digits,
64-bit values at 10) under 2048 bytes, every value at most 22 characters (gate case SW); `advert`: `aac` (AAC only), `pcm` (PCM only after a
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
why=selftest-<reason>` (`aa-dr/packaging/common.sh` `waa_selftest_run`/`waa_selftest_default`); the daemon's start-time re-run applies the same marker and mode rules. Its
1 s verdict poll applies the strike rules. Health that clears strike debt requires a verdict-free own path, at least 141 fed units,
at least 288,768 PCM bytes, a rescue accept and a first device write. Two consecutive accepted wireless PCM-only sessions at the AAC sink
select `stock why=phone-pcm`; a session can vote at the minute sample or at its end. A fresh decoder verdict requests PCM for this process.
Decoder strikes on two different boots select persistent `stock why=aac-dead`. An intact wireless Setup trace with guidance only and no media activity can
select `stock why=no-media-setup`; later AAC-advert media evidence can restore AAC within the same daemon lifetime (see `stream_setup_revoked`). Nothing lifts `stock` selected for decoder strikes or repeated phone PCM: TURN ON and a rebaseline keep it until the next INSTALL.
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

### Music lead and device silence

This build keeps direct AAC music playback (media stream `0xa03`) because the 300 ms reserve
reduced modelled silences of at least 50 ms only from 40.6 to 37.2 per playing hour on OLD
and from 73.2 to 60.4 on N3, with the count at 200 ms unchanged on OLD.
The reserve stays out of this build because a 1.3 s sink refusal silenced music until Stop in the stock-player test, while direct
playback recovered and played 8.9 s of the second tone.
A 1.8 s arrival hole during prefill moved the first audible write from 497 ms to 2,368 ms.

On the next drive, match each minute’s worst device silence (`z`) to the timed arrival gaps.
Use `p` and `q` to see how much decoded music still awaited an ALSA write.
The device can hold additional frames after accepting the write. Use `tail` to measure the
time from Stop to the last accepted write of old music.

The stock advert sends guidance to its PCM alternate device. Assistant microphone capture uses the
voice device. Hands-free calls use Bluetooth SCO. Only decoded music is metered here. Anything the
phone mixes into that music shares its path.

The following optional fields accompany a finished `agap` record. Times use the daemon's monotonic clock.

- `p` holds two characters per listed interval in onset order, including terminal lower bounds.
  The first samples decoded PCM still awaiting acceptance by ALSA at the preceding arrival.
  The second samples it before feeding the returning unit, or on entry to Stop/deinit.
  Concatenate the parts' `p` strings. Each character uses the gap alphabet below. Index 0
  means unknown, 1 means less than 1 ms, and 2 through 62 give upper edges of 20 through
  1,220 whole milliseconds. Index 63 means above 1,220 ms.
- `q=<lead>/<cap drops>/<prefills>` gives the last upstream lead in the record and the direct
  path's two zero counters. A closed player reports unknown lead. The meter counts 48 kHz stereo
  frames handed to the rescue player and nonzero frames ALSA accepted. A later nonzero frame
  confirms the earlier source zeros. Until then, a lead is known only if both possible counts
  fall in the same bin. A retained refusal makes the lead unknown until the writer witnesses all
  submitted sound and the retry prefix. An xrun or inconsistent counts invalidate it for this Start.
- `ad=<offset ms>/<frames>` gives the last successful nonnegative delay returned by a stock
  `snd_pcm_delay` call on the observed media handle. The offset runs from the record start to
  the call's return. Zero frames is a measured zero. An absent field means device delay is
  unknown. The sample applies only at that timestamp. Neither `p` nor `q` includes device
  delay, undecoded AAC or amplifier latency.
- `z=<count>[,<end offset>/<length>...]` counts consecutive runs of **all-zero accepted writes**
  lasting at least 50 ms. Only the longest includes its closing clock offset in ms relative to this
  record's start and its accepted frame count in ms. Shorter runs contribute to the count. A run belongs to the minute in which sound
  resumes or the run closes at the stream boundary. Content silence also counts. The session histograms
  keep their existing thresholds and reset rules.
- `tail=<ms>` records the longest interval from an observed music Stop to a subsequent nonzero device
  write for that Stop in this record. Zero means no later observed sound write at millisecond resolution.
  Audio already accepted by the device can still play. Compare the field with `stop_ms`, which includes
  the time for both stock stops to return.

The meter examines one stereo word per frame at hand-off and accepted write (up to 192 kB/s
per hook at 48 kHz). In the stock GStreamer audio sink, an audio-clock read calls the ALSA
sink's delay method. In W37 under emulation, stock made four media delay calls over 7.46 s of
writes, at startup and teardown. It made none during steady playback or the 1.5 s input gap.
The delay hook forwards each stock call once and skips its observation if the meter lock is busy.
The sink submits the original buffer, then posts its accepted-frame counts to a 256-entry ring.
Hand-off, arrival, Stop and the once-per-second publisher read those counts inside their existing
critical sections. At the observed 480-frame write size the ring holds 2.56 s of writes.
If observations are lost, the affected unfinished music records omit the optional fields.
The next Start measures again.

Projecting one timed silence and a maximum-width `ad` on every music record adds 74 B/min on
OLD and 50 B/min on N3 (2,522 and 2,511 B/min total). Those means exceed the 2,352 B/min
ordinary-minute target and fit the sustained writer rate of 3,360 B/min. The largest projected
rows occupy 379 and 378 bytes including the newline.

### Every arrival gap (`gaps.c`, file `/tmp/waa-aac/gaps`)

Why: the first drive (2026-11-24) had 758 media arrival gaps of 200 ms or more in an hour, but only the longest one
was timed (`gap_max`/`gap_at`) and the daemon's TCP stall detector saw 0 of 1,000 stalls of 200-300 ms (private
research stall-20261125, SYNTHESIS.md 5 A1). With longer gaps timed and shorter ones counted by duration, gaps can be compared by minute,
by session and aligned with the radio rows from the same interval.

- What: every interval of 100 ms or more between consecutive media pushes of one playing media player (the same
  pushes as `audio_ms`: AAC units, PCM media buffers). Each interval enters the ring with its start, its end
  (CLOCK_MONOTONIC ms, the clock of the daemon's rows) and the Play generation. The first push
  after a Play is not a gap. A Stop or the deinit closes the interval since the player's last push and ends its
  playing time: when that silence is 100 ms or more it is kept as a LOWER BOUND (flag `lb`; the phone's next unit
  never came). Lower bounds of 200 ms or more can appear in the list. The closed-gap counters and histogram
  exclude lower bounds. The pause between a Stop and the next Play contributes no gap. A new
  player (a new session) never completes the previous one's gap.
- Where: `arrival_locked` calls `gap_push` under `g_mx`, the lock it already holds: it updates the closing minute's playing time. Gaps enter a
  fixed ring of 1,024 events. The own AAC path snapshots the player meter under its leaf mutex. Play bumps the generation; Stop and deinit call `gap_end`.
- Publication: a thread of the library (`gap_main`: started at the process's first media push, SCHED_OTHER, every
  signal blocked, 64 KiB stack) wakes once a second, copies the new events out under `g_mx` (a few events; a full
  ring is 24 KiB, never reached at 10 gaps a second) and folds them into records of one CLOCK_MONOTONIC minute each
  (a gap belongs to the minute it ENDED in). A record is finished 2.5 s after its minute, when a gap of a later
  minute arrives, or at the deinit, which publishes on its own thread (aap_service's session end; cancellation off)
  so the session's last record is in the file before the stock deinit returns. A playing minute without a gap is a
  record too (counts 0). The file holds the newest 8 finished records. The publisher replaces it in
  tmpfs when a record finishes and at media deinit.
- File: `gaps=1 pid=<pid> rseq=<newest>`. Each following line holds one record: `<rseq> <from> <to> <play_ms> <n100> <n200>
  <n1000> <list threshold> <ov> <g0> <crc32> <list|-> h=<100-119>/<120-139>/<140-159>/<160-179>/<180-199>/<total ms>`.
  The histogram counts retained closed gaps of 100–199 ms by length and records their combined duration in ms.
  Older records have no `h=` field. `play_ms`: the intervals between pushes that closed in it
  (an interval longer than the minute counts whole in the minute it ended in; `-1` unknown when the publisher was
  more than a minute late); `n100/n200/n1000`: closed gaps of 100, 200, 1000 ms and more; `ov`: events lost (the
  ring overwritten before the copy, or more than 1,200 in a record); `g0`: the record's reference generation.
- List: per gap three values, each written as 5-bit groups least significant first, one character a group from
  `0-9A-Za-z-_`, every group but the last + 32: the onset (the first relative to `from`, zigzag, since a gap can
  start in the minute before; then from the previous onset), `(length - 100) * 2 + lb`, the generation (zigzag,
  from the previous). The list starts at 200 ms, with the same exact onsets, lengths, generations and lower-bound
  flags as before. The existing 900-character cap raises the threshold to 500, 1000, 2000 or 5000 ms in a
  dense record. The closed-gap counts and short-gap histogram still cover the retained closed gaps.
- Proof: `waa/tests/aacfix/gap_test.c` (host): pushes every 21.333 ms with a stall of L ms at 1,000 onset phases:
  every stall of 200, 201, 300, 500, 1,000 and 4,062 ms is recorded once, its length L+1..L+22 ms (within one push
  interval); 100 and 199 ms too; an interval of 99 ms between two pushes is never recorded, of 100 ms always (a
  stall of 99 ms shows as an interval of 100-121 ms, the part of the push period before it included: it is
  recorded as such). `waa/tests/daemon/test_agap.py`: gaps.c's file through the daemon's `agap` rows back through
  the reader (`waa/tests/daemon/agap.py`): sparse, dense (150; then 600), a gap across a minute boundary, a
  terminal gap at the deinit and the same minute in the next session, an overrun of 76, an empty playing minute, a
  lost row part, missed records and a new process. Gate case W3 (qemu, the stock player): the 6 s gap within the
  driver clock's bounds, counted, and the driver's 2 s from its last unit to its Stop as a lower bound.
- Cost: on the audio path a few instructions per push under the existing lock; the thread's one wake a second, a
copy of a few events, a minute's fold (sorting at most 1,200 events) and a tmpfs write when a record finishes, deinit runs or a write needs retry.
The writer buffer is 15,776 bytes including terminator space. The ring has 1,024 event slots; the publisher holds 1,200 more and eight formatted records.

Gate: `waa/tests/aacfix/run.sh` (stock player under qemu-user; cases O A B K B2 B3 B4 C D E E2 E3 F P M K2 M2 M3 M4 L M5 G H Q in
`gate.py`, and
S: the adapter built for the host in front of `standin.c` with a player at a fixed address, for a replacement
player at a freed player's address, which the qemu allocator does not reproduce;
G, H and Q check the gap fields against the driver's own clock around each push, the byte totals exactly).
Only the car can show: whether the phone opens the AAC sink, its bitrate (now in the row: `aac_bytes` over
`audio_ms`), the i.MX6 decoder's timing and CPU, the real ALSA device and the audio manager's AudioActive, and
whether the gaps the row records are what the owner hears as cuts.

## Video measurement (`vidmon.c`)

The same library measures the stock video path for the daemon's `video` rows
(`waa/daemon/README.md` "Reading a parked trial"). Every hook calls the next definition with the same arguments
and returns its value; a missing next definition returns the stock function's own failure code (1).

Hooks (all reached through `libaap_vdplayer.so`'s PLT; signatures from its disassembly: each takes the player
record and its second word, the push also the data, size and a 64-bit timestamp on the stack):
- `gst_media_video_player_appsrc_push_buffer(player, hi, data, size, ts)`: one call per H.264 message from
  `aap_plat_vplayer_process_data`. Before the stock push: the arrival time, the size and whether the first slice
  NAL in its first 64 bytes is an IDR or SPS (a key frame); a nonzero return counts as `fails`. `ts` is not read:
  the stock receiver puts its own dequeue time there, not the phone's, and the stock push does not use it.
- `gst_element_factory_make` installs a buffer probe on the stock `mfw_v4lsink` sink pad and disables
  the `vpudec` decoder's periodic QoS drops. The probe timestamps admitted decoded pictures and performs
  the bounded catch-up described below. A second probe observes flush events.
- `gst_media_video_player_stop` releases a waiting picture before stock sets the pipeline to NULL.
- `gst_media_video_player_play`: a (re)start, the next frame closes no gap. `gst_media_video_player_deinit`: the
  record ends (`ended=1`) and is kept apart for its publication; the next frame or play starts a new record
  (`sid`+1). Frames still reaching the display after a deinit belong to no record.

The publisher writes accepted Play and Stop entry times in boot milliseconds to `video-play`.
Each record holds `<pid> <sid> <play>/<stop>,…` for the last 16 playback intervals.
A zero end marks ongoing playback. Deinit closes the last interval. A Stop updates this file
independently because the video-window recovery check uses the frame file's modification time.

The frame counts use monotonic one-second bins, and the display lag uses actual arrival and sink
times. Both apply at 30 fps with the same gap thresholds, timestamps and `lag=` tuple.

The arrival hook also keeps short-gap histograms for four boot-clock minutes in a
power-of-two ring (one mask per arrival, no divide) and keeps a reservoir of four 101–250 ms
gaps per minute. Its xorshift is seeded with a multiplicative hash of the minute so adjacent
small boot minutes do not always evict the same arrival position. It uses the same clock
read and assigns each interval to the minute in which the next message arrived. Play resets
the previous arrival, so an interval across Play is excluded. The state field
`short=<minute>/<eight counts>:<end_ms>/<duration_ms>,…` uses semicolons between minutes
and `-` for an empty sample. It is independent of the decoder and its sink probe. The daemon
writes a compact `video_short` row from it; see the daemon README's "Short video arrival gaps".
That row uses a separate balance accumulated from refill left after stall paths. A stored balance can pay for a later minute even without new surplus.
Insufficient balance or main-writer headroom suppresses the minute without an immediate loss report; only a `short_overflow` receipt at
a teardown the surplus can pay for says how many minutes were refused.

Per frame: one clock read and a few additions under a mutex; per long gap (over 100 ms, among the ten longest) a
walk of the last 128 arrivals for the second before it. State: `/tmp/waa-aac/video`, one line replaced by rename at
the first arrival of each new second, at play, at deinit, when catch-up switches off and when its timed hand-off is admitted (about 2 KB). Under the
mutex both video hooks share, a publication copies the counters and the newly matched delay samples (four bytes per sample); the line is formatted
and written after it is released (hy4 R1). The once-a-second publication runs in a publisher thread of the library
(started at receiver initialization or the first video call: detached, 64 KiB stack, every signal blocked, waiting on a futex while
idle, ending with the process). The hooks wake it for a due snapshot or a catch-up deadline: neither video thread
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
`write_snap` was measured at 832 bytes in that build; the current 8 KiB line buffer is static) plus `snprintf`/`qsort` of
libc; case VH measures the whole thread's high-water at about 11 KB of its 64 KiB in its AddressSanitizer build on
x86-64 (larger frames than the car's), checked at most 16 KiB. A wake-up during a write is not lost (`q_want` is set
again; the next pass sees it). After `fork()` (aap_service calls `system()`; the child execs at once) a hook run in
the child would not wait on a lock held by the parent's publisher at the fork: no hook takes `p_mx` except with a
try-lock; `v_mx` is held only for an update or a copy (VH forks during a stalled write and runs push, play
and deinit in the child); no `pthread_atfork`. A process that exits during a write leaves `video.tmp`: the next
start's first publication truncates and replaces it (`O_CREAT|O_TRUNC|O_NOFOLLOW`; VH).
`starts` counts the plays the stock play took; `probe` counts the display probes installed since the last deinit
(the session's own sink); `vdrop` is the decoder's display drop of the session ("Decoder display drop"). The line holds the
session counts (`frames out bytes keys fails frame_max gap100 gap250 gap500 gap_max gap_at out_gap100 out_gap250
out_gap500 out_max out_at first_ms last_ms starts sid ended probe vdrop`), the per-second lists of the latest 64 seconds
ending at `sec` (`fin fout kib fmax`: frames in, frames shown, KiB, largest message in KiB) and the ten longest gaps
(`worst=at/gap/size/before_frames/before_kib/after_frames/after_kib/key/quiet[/ordered_lag_ms],…`, `oworst=at/gap,…`), and the
busiest 500 ms of the current and the previous clock minute by bytes (`burst=minute/at/frames/bytes_kib/arrival_ms,...`:
a sliding window over the latest 128 arrivals, a few additions per frame). The optional `pics=<arrival ms>/<preceding picture gap ms>,…` records up to 128 recent picture gaps of at least 500 ms, in time order. It covers 90 seconds subject to that capacity. Codec parameter sets do not end a picture gap. The daemon joins these monotonic times to socket recoveries from the existing publication. The complete line must fit the 8 KiB buffer. An oversized publication is skipped (`VIDMON_LINE` in the small-buffer test). Frames after the latest publication in the same second reach the
file with the next publication (the next second's first arrival, a play, the deinit); when the stream stops without
a deinit, up to a second of them waits for it.

### Input-to-sink delay

With a confirmed `vdrop=off` and one sink probe, vidmon records each arrival's monotonic time before
the stock appsrc push. The stock player gives every buffer `GST_CLOCK_TIME_NONE`. Its live appsrc has
automatic timestamping disabled. In a stock ARM src-pad probe the first timestamp was zero and the next
seven were NONE. The decoder obtains its output timestamp from the Freescale timestamp manager, which
can advance the previous time by a frame interval. This path provides no per-frame identifier.

The pinned receiver queues codec configuration as work kind 2 and picture data as kind 1.
Both call the same player push with the original bytes and no kind argument
(`aap_service` 0x42d00, 0x41958–0x41964 and 0x41ab4, `libaap_vdplayer.so` 0x2c2c).
The monitor counts all messages in the arrival, byte, key and gap rows. An Annex B message
containing only SPS/PPS NAL units (types 7 and 8) needs no decoded picture. It passes to
stock as usual and contributes no pending input, unmatched input or recovery deadline.
The monitor checks the whole sequence of NAL headers before excluding a message.
An SPS/PPS followed by a slice is one picture input, even if the slice starts after byte 64.
Unrecognised framing retains its ordinary place in the FIFO.

Each sink hand-off takes the oldest picture input in a 128-entry FIFO. **Every delay is an order estimate.**
The daemon marks each estimate with a trailing `o`, including estimates on individual gap and worst rows.
The preload publishes `lat=minute/p50/p95/max/stretch/peak/unmatched/ordered/stamped,...` by the sink
hand-off's clock minute. `ordered` counts the pairs used. `stamped` counts those pairs whose sink
timestamp differs from the NONE written by the stock push. Even a zero timestamp counts as stamped.
This cross-check shows how often a timestamp appeared downstream. Equal counts cannot establish identity.

A Play also starts a short observation at entry to the stock call. A successful Play keeps
callbacks that happened during the call. A refused Play discards its observation. For the first
eight nonempty pushes, vidmon reads the Annex B headers across the whole message, keeps the set
of NAL types and a size class, and marks any real decoded callback on the sink pad before the next
push. The trace also counts each decoded callback observed from input one until the trace
closes (`c` on the journal row), including several callbacks between the same two pushes.
A held picture counts on its original callback. Timed redelivery adds zero. Callbacks
before input one have their own count (`p`).

The eighth interval closes on its first decode or the ninth arrival. Stop, deinit or another
Play closes a shorter trace. An unfinished last interval with no observed decode is unknown.
The publisher retains the last 16 completed starts in `/tmp/waa-aac/video-starts`. It writes on
completion and retries a failed write on its next publication. Only the first eight inputs incur
the diagnostic NAL scan. The state contains no payload, exact frame size or sender timestamp.
The daemon writes one `video_start` key row per retained Play at its next early, minute or end
sample. See the [wire format and an example](../daemon/README.md#video-start-rows).

The stock receiver gate passes one SPS+PPS work item as one push. The i.MX plugin's
`low-latency` setting permits another decode iteration with the same input consumed.
The hardware wrapper's display-ready result controls when the first decoded buffer can leave.
A startup lag tuple alone cannot distinguish a delayed picture from a push with no picture.
Compare the new row with that minute's lag and key counts.

Times are whole milliseconds. The publisher copies new samples and sorts its copy outside the frame mutex.
Three clock minutes are retained. The percentiles use nearest rank and read −1 with zero or over 4,096
samples. The maximum reads −1 with zero samples. Stretch is the longest span of consecutive hand-offs
above 100 ms while frames remain outstanding. It ends on a delay of 100 ms or less, an empty queue, or lost
alignment, and also ends at a catch-up discard. A stretch crossing a minute boundary contributes its overlap to each observed minute.
Peak includes a picture input still in the stock push. The gap tuple carries the ordered delay of its ending input
(−1 while unknown). `lnear` holds delay + 1 of the closest paired hand-off to each second boundary,
or zero when unavailable.

Pending inputs carry over minute boundaries. A failed push removes its input. Excess outputs, overwritten
timestamps and inputs abandoned at play or deinit count as unmatched. After overflow, the corresponding
oldest outputs are skipped. When both probes have been quiet for 500 ms and a new input arrives, the
resumption minute counts the forgotten inputs as unmatched. If the decoder still holds the previous
frame, its hand-off can look like a fast response to the new input. A silent decoder loss can shift every
later pair, even with unmatched at zero. With display drop on or unconfirmed, vidmon omits lag.
Both probes reuse their clocks and mutex.

Gate: case V of `waa/tests/aacfix/run.sh` drives the stock push under qemu-user (the stock init needs the i.MX
decoder and sink, so the driver's appsrc feeds a filesink registered under the name `mfw_v4lsink`); case VH runs
`vidmon.c` on the host with the two hooks on two threads and a stalled state directory. Not covered here:
the real `vpudec` (its drop and the hook's setting on it: `waa/tests/vpudec`, "Decoder display drop") and `mfw_v4lsink` (whether the probe sits on the car's sink pad shows as `probe=1` and `out` > 0
in the car's rows), the phone's real messages (whether they start with an Annex B start code: `keys` > 0), and the
cost on the i.MX6.

### Decoded-picture catch-up

The default admits every picture until one decoded hand-off empties the arrival FIFO. A burst
requires 4–11 accepted picture inputs pending. Four must have arrived since the last decoded callback,
or the latest four accepted picture inputs must span at most 33 ms. Four evenly spaced at 60 fps span
50 ms. The stock push still in progress is excluded. Catch-up requires one monitored sink,
confirmed `vdrop=off`, flush and Stop observation, and both timer threads running.

The first eligible decoded picture stays available in one VPU buffer. Each newer decoded picture
can replace the waiting one. Only that replacement counts as a discard. At most the initial
burst depth minus one pictures can be discarded. New input cannot extend the run. A delivered
picture and another empty FIFO are required before a new run. After Play, separate parameter
sets leave the first picture free to drain the FIFO and arm catch-up on that hand-off. No silence
or fixed number of startup messages is needed. A newer decoded picture must still confirm every discard. The receiver acknowledges input at the stock push. Catch-up saves
display service slots when several pictures arrive after a transport stall, including at 30 fps.

Each held picture has its own **34 ms** deadline, about two 60 Hz refresh periods. At
expiry a dedicated thread takes a pad reference and waits for the sink's stream lock. A newer decode or teardown winning that lock
can immediately return the old VPU slot. Once inside, the worker rechecks the held picture and
transfers its reference to `gst_pad_chain`. The public chain takes the same recursive lock and
runs the probe before calling the sink. Stop, flush and deinit invalidate a pending delivery
before forwarding. A Play without a preceding Stop preserves the latest picture. While the worker
is occupied, other players pass every picture. The worker sleeps on a monotonic condition and
uses the process default thread stack for the stock render call. The journal publisher has its
own thread. OS scheduling, an occupied stream lock and the stock display driver can add time
after the deadline.

On the pinned ARM GStreamer core, `gst_pad_chain` branches at 0x57588 to the common chain, which
loads the pad's stream mutex at 0x55360 and locks it at 0x55378. Both the probe at 0x55438 and
the element chain at 0x55500 run under that lock. Probe FALSE consumes the downstream reference
at 0x55aa0. The decoder takes that reference at 0x38a0 before its push at 0x39b0. Its own skip
at 0x39bc takes none. The decoder excludes its latest generation at 0x48f0 before checking
older slots for writability at 0x4904 and returning them at 0x493c.

The stock player sets `frame-plus=2` at 0x20a4. The decoder adds it to the VPU minimum at
0x4564–0x4574 and registers that total at 0x5ad4. The negotiated count of five includes the
three required frames and both extras. The sink normally retains one displayed buffer. Its
outstanding count rises after successful QBUF at 0x80f4 and falls after DQBUF at 0x5988.
The probe holds at most one other picture, the newest generation already excluded from reclamation.

The publisher allows 100 ms for a hand-off during catch-up and for the next decoded
callback when input is pending after a normal target. A successful timed chain confirms
its own return. A silent screen then needs no further picture. Queue growth keeps the
original discard budget. Stop, flush and deinit cancel the pending run.
Once catch-up has been tried, a failed push, an output without input, or expiry of the
100 ms check selects pass-through until the player record ends.

The affected minute's `lat` tuple adds `:drops/longest/before/after`. The confirming decode
determines the minute. The two depths come from retiring the first and last held pictures'
inputs in that minute's longest run. A held picture keeps its original arrival for a timed
hand-off. An interrupted hold contributes one unmatched input at teardown. Only admitted pictures
supply `out`, gaps and ordered lag. The transition minute carries `!p` for a failed
push, `!u` for output without input, or `!t` for the 100 ms recovery timeout. The snapshot
keeps `fallback=p|u|t` for the end row. The daemon writes the cause once at the transition
and once at session end. An ordinary minute adds zero journal bytes. ` d=!t` adds five.

The ARM gate exercises the pinned decoder output step, pad, flush and player lifecycle. Its
player-start case sends parameter sets, thirteen paced pictures and a four-picture burst
through the player push in the pinned receiver. It checks lag against the measured time
from each paced push to decoder output and checks that the newest burst picture reaches the sink. It
substitutes a counting sink chain for hardware rendering. With four accepted inputs and three
decoded pictures, only the third reaches that chain after silence. The deterministic display
model uses 3 ms per decode and a 17 ms display slot. It admits the newest of eight 30 ms after
the final arrival. Physical VPU return, V4L2 progress and visible panel timing require the car.

### Driver input episodes

On NA 74.00.324A, touch (screen or pad), bound keys including long presses, and
absolute and relative controller movements all reach `InputSource::sendInputReport`.
The stock executable serializes message 0x8001 before calling `queueOutgoing`.
At the common exit of `InputReport::SerializeWithCachedSizes` the stock code
calls the imported `std::string::data() const` with return address 0xc586c.
`input_hook.c` forwards the original call and result and observes that one
caller in the pinned service. It records the CMU monotonic time only. The hook
reads no key, coordinates or string contents. The ARM gate verifies that both
stock serializers preserve bytes and errno. In separate runs, Ack produces zero
episodes and InputReport produces one during complete video silence.
`std::string::data() const` remains interposed when the firmware pin fails,
so the preload is safe only on the pinned build.

Consecutive reports up to 500 ms apart form one episode, even across a minute
boundary or during a continuous drag. Its window is the half-open second
starting at the first report. The existing arrival and sink probes update at most
two overlapping windows. The arrival side counts every nonempty push, including configuration and later-refused pushes; the sink side counts admitted pictures under the
same lock the publisher uses to close a window. The hand-off time belongs to the first admitted picture at or after the first
arrival's serial in the same player record. It uses the same ordered match and limitations as the [input-to-sink delay](#input-to-sink-delay). Overall
sink counts include earlier pictures handed off during the window. An episode
starting before sink creation can count hand-offs once the probe is installed.
A failed probe leaves the sink count and gap unavailable. The largest
quiet interval includes the leading and trailing silence, reaching 1000 ms on
an empty side. A report and the next picture can describe different map states.

The video publisher wakes at the end of an open window even if no frame arrives.
It atomically replaces the private tmpfs file `inputs` with completed windows from
the past 72 s (144 slots) and the process's missed-observation count. An
input that finds the video lock busy increments that count and returns. The
input path never waits for the video lock or publisher, and writes no file. The daemon summarizes
new complete windows at its minute and final samples. An episode crossing a
sample is picked up on the next read. A session ending before the window is
complete has no result for it. Wired USB projection served by the preloaded
receiver uses the same probes. A stock-only process has no observer.
See the [daemon row fields](../daemon/README.md#driver-input-row).

After the SAVE LOGS confirmation and before CMU TUNE collection, the trial
pins both published monitor files in private RAM before copying either.
Direct trial menu 3 does this before startup diagnostics. The exporter checks
the completed snapshot's boot ID and verifies each USB copy before archiving
it as `wireless/inputs` or `wireless/video`.
SAVE caps the two members at 11,560 and 4,095 bytes (15,655 combined). A valid longer live video line is omitted during capture and reads `missing` if a status row is written.
`inputs` contains completed input episodes. `video` contains frame counts,
sizes, timing and monitor state. Neither file contains pictures or control
values. Saving adds zero bytes per minute to the journal.

After staging the legacy diagnostics, the exporter reserves USB space for
all existing archive inputs and the wireless readback. If it cannot establish
that budget, or if the legacy archive and readback take the available space,
it omits both optional files and their status rows. With a budget,
`collection.txt` reports `wireless_snapshot.inputs` and `wireless_snapshot.video`
as `captured bytes=N`, `missing`, `withheld`, `no_space` or `copy_failed`.
The first captured member counts against the allowance for the second.
The full and base-only USB bundles both carry the snapshot script. The stick
running SAVE LOGS or menu 3 determines whether the monitor files are included.
The trial and exporter each check the script against the stick's `SHA256SUMS`
before loading it. A missing entry, unreadable file or checksum mismatch omits
the monitor files and their rows. SAVE continues with the ordinary archive
and its verification. The space check also omits the snapshots if accounting
for a path component fails to shorten the path.
The recovery helper copied to flash stays byte-identical to v1.6.9, so a
published v1.6.9 base-only stick can still verify it and save the wireless logs.
The snapshot script stays on USB.

## Decoder display drop (`vidmon.c`)

What it changes: one property of the stock decoder element, `framedrop` of `vpudec` (gst-fsl-plugins 3.0.5,
`usr/lib/gstreamer-0.10/libmfw_vpu.so`): stock TRUE, set FALSE. Why: on the first drive (2026-11-24) the display sink
got exactly 7 of every 8 arriving frames, every minute (`video` rows `frames=45815/40082`). The stock pipeline
(`libaap_vdplayer.so` `gst_media_video_player_init` 0x1f30: `appsrc ! queue ! capsfilter ! vpudec ! mfw_v4lsink`,
the decoder with `frame-plus=2 low-latency=TRUE`, the sink with `sync=FALSE`) never sets the two drop properties
(`framedrop` TRUE, `framedrop-level-mask` 0x3ff by the plugin's own defaults; the car's rootfs has no
`/usr/share/gst-fsl-plugins.conf` that the element's init would read them from). The decoder's upstream event handler
(0x3b28) takes the sink's QoS events: at 0x3b78 it reads `framedrop` (element +0x188) and, when FALSE, only passes the
event upstream and returns. When TRUE it turns the lateness (µs) into a policy at +0x21c: below -9,999 µs 0, up to
200,000 µs 7, above 0x200, above 2,000,000 µs 0x203; it masks the policy with `framedrop-level-mask` (+0x190, read
only there) and sets the VPU's skip mode from bits 0x100/0x200 (`VPU_DecConfig`, mode 1/2; the handler never produces
0x100, so mode 2, skip B pictures, above 200 ms). The output step of each decoded picture (0x3524) counts the pictures
(64 bits) and, when the policy's low byte is nonzero and `count & low byte` is 0, returns without `gst_pad_push`
(0x39bc): with 7 every 8th picture is never shown, with 3 (above 2 s) every 4th. A `sync=FALSE` sink in GStreamer
0.10 sends a QoS event with lateness 0 for every rendered buffer, so the policy is 7 from the first frame for the
whole pipeline, whatever the stream, the window or the transport (private research deep-20261124: the rootfs's
gst-launch under qemu, `gst_base_sink_send_qos ... diff 0` per buffer; the stock sink object reports `sync=0 qos=1`).

Why `framedrop` and not the mask's low byte: FALSE stops the handler at its first test, so neither the display drop
nor the VPU skip mode can be chosen, whatever lateness arrives; clearing the low byte (0x300) would stop the display
drop but leave the handler setting skip mode 2 above 200 ms (harmless for the Baseline stream the receiver asks for,
which has no B pictures, but a decoder reconfiguration from a lateness that `sync=FALSE` does not measure). The two
properties are plain option fields (gst-fsl's `gstsutils_options_set_option` stores the value at element+0x174+offset
and does nothing else; its get reads them back); nothing else in the decoder's code reads +0x188 or +0x190. The policy and skip mode start at 0 and
are reset to 0 by the element's state change (0x75f0), and set nowhere but in that handler, so the element made with
FALSE never drops a picture for QoS. Not changed: the separate frame-rate guard in the output step (0x3558, +0x210
against +0x180), which the QoS path does not set.

How: in the `gst_element_factory_make` hook, after the stock call, for the factory `vpudec` only: when the new
element's class has a writable, not construct-only, boolean `framedrop` (`g_object_class_find_property`), `g_object_set`
it FALSE and read it back; a missing property changes nothing. The element is new, not yet in a pipeline. The GObject
calls are resolved like the others (the next definition, else the loaded `libgobject-2.0.so.0`). Every video session
of the process gets it, a wired one included: a wireless start's aap_service also serves a USB session after a
takeover and makes a new pipeline per session through the same call; telling the two apart would need the transport
in the player, which the call does not have. In a wired session it removes the same drop.

Cost: one picture more in eight reaches the display: at the phone's 60 frames a second up to 60 instead of 52.5
decoded pictures a second go to `mfw_v4lsink` (V4L2 queue and IPU), at 30 instead of 26.25. The decode work is the
same (the dropped pictures were decoded too). Not measured on the i.MX6: the minute `cpu` row and `out` per second
will show it.

State: `vdrop=` on the video state line, per session (reset at the deinit like `probe`): `off` (set FALSE and read
back FALSE), `miss` (no such property: nothing done), `error` (a GObject call missing, or still TRUE after the
set), `-` (the session made no decoder yet). The daemon prints it on `video_first` and `video_session`. With it,
accounted outputs (admitted plus catch-up discards) should track picture inputs over a session. The input total also includes codec configuration. Before the decoder property change the ratio was 0.875.
Gates: `waa/tests/vpudec/run.sh` (the real plugin under qemu-user: the stock element drops every 8th picture at
lateness 0, every 4th above 2 s with skip mode 2, none when early; made through the preload: FALSE, every picture,
skip mode never set; `gate.py` and `fixture.c` say what is substituted: no VPU, no decode); the hook on the host:
`waa/tests/aacfix` case VH (only `vpudec`, the missing property, the state words).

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
267 ms (4: 133 ms). At steady cadence, eight credits can therefore cover about twice as much
time before a sender needs an ACK. Credits are still counted in frames and returned at the receiver's player
handoff, before decoding. The vwin gate checks Config field 2 and all eight frame ACKs with a 30 fps discovery.
The car's measured round-trip tail is 92.5 ms (a dozing phone, one beacon interval), which 4
frames at 60 fps do not cover. Extra bytes in flight: at most 4 more frames; the car's busiest second (6.9 Mbit/s at
about 25 fps) averages about 34 KB a frame, or about 140 KB for four average frames. The credit window limits frame count; actual bytes depend on their sizes. The bound 12 is the
highest value a public receiver uses for wireless video with a hardware decoder (headunit-revived: 12 wireless, 16
USB); open-android-auto's troubleshooting guide says >= 10 and openauto-prodigy sends 10; openauto/aasdk and
headunit (mikereidis) send 1. 8 doubles the stock cushion while staying under the values others run; it does not
change the frame rate. Whether Gearhead honours it (no public source shows a phone-side clamp; one author reports a
phone exceeding an announced 12) shows only on the car: the vidmon gap rows of a session with `vwin state=window=8`.

Fallback: for a patched wireless CONNECTED session with a numeric window request, a known Play and exactly zero frames, the daemon selects stock after
15 s connected, or on the second unexcused shorter miss in that daemon lifetime. Check `vwin` for `why`, `misses` and any `write=failed`. Gate: `waa/tests/vwin/run.sh` (stock aap_service under qemu-user,
fixture phone; cases in `gate.py`).

## Ping timeout (`ping.c`)

What it changes: how long the stock receiver waits for the phone's PingResponses before it ends the session (status
detail 0x10f, the daemon's `detail=0x10f`). Stock: 3000 ms; patched: 10000 ms. And the Wi-Fi socket's receive timeout
(detail 0x118): stock 5000 ms, patched 14000 ms (below). The receiver's ping thread
(CoreController::run 0x361bc) sends a PingRequest every 700 ms and ends the session when timeout/700+1 requests are
unanswered (stock 5, about 3.5 s; patched 15, about 10.5 s); an answer resets that count, and
CoreController::ping_resp_from_md (0x36998) ends the session when an answer is older than the timeout. Why: the first
drive with wireless AA (2026-11-24) lost two sessions to this check while the phone was alive (its answers arrived
right after the stop): over Wi-Fi the check crosses a radio leg that stalled for about 4 s. A phone that really left
is noticed about 7 s later than stock.

Where: the timeout (64 bits at the CoreController +0x1f8) is stored once per session in
ControllerCallbacks::serviceDiscoveryRequestCallback (0x3c664, A32 code), only when the controller's stop flag (+0x2bc,
set by cc_stop_session, cleared by the constructor) is 0: `ldr r2,[pc,#300]` at 0x3c6b4 loads 3000 from the literal at
0x3c7e8, `mov r3,#0; str r2,[r5,#504]; str r3,[r5,#508]`. No other instruction loads that literal (every PC-relative
load within reach of it was checked). The fingerprint is the 8 words at 0x3c6a4 (file 0x346a4)
`e5945008 e5d532bc e3530000 1a00000a e59f212c e3a03000 e58521f8 e58531fc` and the literal 0x00000bb8 at 0x3c7e8. The
word at 0x3c6b4 becomes `e3022710` (`movw r2,#10000`); the literal stays. The page (0x3c000) is neither chswap's,
vwin's nor oem-aa-mod's (0x173000, 0x1f7000).

How: the constructor, as vwin's, with no mode file: not `/usr/bin/aap_service` -> nothing, no state; the pinned
mapping (chswap.c `waa_pinned_text`) and the fingerprint must match -> else nothing; then `waa_patch` (one word).
Every session of the process uses it, a wired one included: a wireless start's aap_service also serves a USB session
after a takeover, and the value is stored per session from one load, so telling the two apart would need a hook in
the receiver's code. In a wired session the longer wait changes only how late a phone that stops answering while its
connection stays up is noticed.

Receive timeout (the same constructor, independently of the ping site): the Wi-Fi transport has a second liveness
rule. WiFiAccessory::prepare_device (0x32608) sets the session socket's receive timeout (SO_RCVTIMEO, through
ales_osal_socket_set_receive_timeout 0x5d2e4, whose only caller it is) to 5000 ms, and any failed read, that timeout
included, ends the session (detail 0x118). So a link that stalled completely ended the session after 5 s even with the
ping patch. The patch raises it to 14000 ms, a backstop behind the ping check: a silent link ends by the ping check
about 10.5 s after its first unanswered request, about 11.2 s after its last message; at worst (the gate allows the
ping end up to 11.5 s after the first unanswered request, and that request can follow the last message by up to
0.7 s) about 12.2 s, still 1.8 s before the 14 s. With 12 s that worst case ended by this timeout instead (0x118, which
the recovery after an unexpected end does not latch). Where:
`ldr r1,[pc,#68]` at 0x32614 loads 5000 from the literal at 0x32660 (no other instruction loads it; every PC-relative
load within reach was checked). Fingerprint: the 8 words at 0x32608 (file 0x2a608) `e52de004 e5900064 e24dd00c
e59f1044 eb00ab31 e3500000 03a00c05 1a000002` and the literal 0x00001388 at 0x32660; the word at 0x32614 becomes
`e30316b0` (`movw r1,#14000`). The page (0x32000) is no other patch's. The use site, not an interposed `setsockopt`:
`setsockopt` is called from seven places in the receiver's socket layer, and a filter on the value 5 s would also
catch any other socket given 5 s. The wired (USB) transport does not use this function or value: its reads poll
libusb with 500 ms and keep their own 5000 ms budget for I/O errors (USBAccessory::read_from_transport), so a wired
session is unchanged by this patch. A phone that left without closing its connection is noticed by the ping check as
before; only a link that delivers nothing at all for 5..10.5 s now survives.

State: `/tmp/waa-aac/ping`, one line, the ping site then the receive site:
`<timeout=10000 | mismatch at=0x3c6b4 | error why=<mprotect|restore>> recv=<14000 | mismatch | error-<mprotect|restore>>
pid=..`. The daemon prints it on the activation row (`ping=10000/14000`; else the state word and the `recv=` value,
`-` none). Gate: `waa/tests/ping/run.sh` (stock aap_service under qemu-user, fixture phone that holds its answers or
goes silent; cases in `gate.py`); the patch sequence on the host: `waa/tests/aacfix` case PH.
