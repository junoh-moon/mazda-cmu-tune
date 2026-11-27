# aacfix: AAC media for the stock receiver (stream mode `aac`)

`libwaa-aacfix.so` is preloaded into the stock `aap_service` only by the wireless candidate configuration
(`aa-dr/packaging/common.sh stage_waa_candidate`: first in aap_service's `LD_PRELOAD`, in front of
oem-aa-mod's `libpatch-aap_service.so` on the owner's car). A start with wireless off never loads it.
Its six state files (`/tmp/waa-aac/state`, `video`, `chswap`, `vwin`, `ping`, `gaps`) have one writer, `state.c`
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
- The newest audio: the decoded PCM goes into the playout cushion (below), whose cap keeps the newest second (units
  dropped there are in `own_skip`): the decoder still decodes every unit in order and catches up, and no refusal sleep
  throttles it. Nothing is handed to the rescue player before its activation; after a late activation at most about
  1 s of old audio plays. Only when the cushion falls back for a Start (`cu_fb`) does the PCM go straight to the rescue
  player as before the cushion: decoded PCM discarded while more than 47 units wait undecoded and the decoder
  delivers faster than twice real time, and at most 50 buffers handed per Start while the rescue player is not
  activated (the stock push keeps everything it accepts before the activation on a session's first Start: 192 kB/s).
  Feed-side bound: a unit that would leave more than 141 units fed and not decoded is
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
Playout cushion (`aacfix.c` "the playout cushion"; own path only, PCM into the AAC sink is pushed as before):
- Why: the first drive (2026-11-24) had 758 media arrival gaps of 200 ms or more (longest 1748 ms); the phone sends
  late and then its backlog, complete. A gap is heard for the part that exceeds the sound queued at that moment.
  Before the cushion each decoded unit went straight into the stock PCM player (`appsrc ! queue ! ... ! alsasink`:
  appsrc `block=false max-bytes=200000` and a 1 s queue keep everything, the alsasink ring is 200 ms), so what was
  queued was whatever the start and the earlier silences had left there: the gate measured 242 ms after a start in
  real time (a 300 ms gap: 58 ms of silence), and the backlog after a silence raises it by that silence, without a
  bound. The cushion holds that reserve itself, from the start, bounded, and keeps the stock chain short.
- Place: a FIFO of whole decoded units (1024 frames, 21.33 ms at 48 kHz, 4096 bytes) between the own pipeline's
  appsink and the rescue player, preallocated for 47 units (1.003 s, 188 KiB), and one feeder thread
  (`SCHED_OTHER`, every signal blocked, started at the first AAC Start of an AAC offer). It takes the same
  online-CPU affinity as the decoder. When the stock reserve has room for a complete unit, the decoder can
  try the feeder's lock on that callback and refill to the usual downstream target. After two missed
  ticks it can move more of the FIFO into stock while the clock advances. Stock frames above the normal downstream
  reserve then count against space in the FIFO. With a stopped clock the decoder uses the priming limit until
  fallback takes over. One stock push can still delay a Stop. If both threads are unavailable at once,
  only sound already in stock and the hardware can play.
- Clock: the `snd_pcm_writei` hook adds every frame the media device accepted (zero or not, short writes as
  accepted, -EPIPE nothing; `xrun` as before) to an atomic count; nothing else happens on the device thread. The
  stock sink writes silence periods of its own while its ring is empty (GStreamer 0.10 ring buffer; gate: zero
  writes at the device through every gap), so the count runs at the device's rate whether there is sound or not.
  The feeder adds frames from successful stock pushes and subtracts frames the device took, clamped at zero.
  Frames taken when there is no downstream data count as silence. A refusal goes into a separate estimate of
  the stock retry list. Only the newest 50 buffers survive and a successful push transfers their frames to the
  accepted count. It hands a unit whenever the estimate is at most 5
  units, so the stock chain holds 5..6 units (`CU_D0`, 128 ms) and the reserve waits in the FIFO. The stock sink
  starts writing only once its 200 ms ring is full (gate: 6 units handed and no write for 1.5 s), so until the device
  took its first frame of the Start up to 12 units (256 ms) are handed (`CU_PRIME`); the gate's device then starts
  about 190 ms after the first hand-off.
- Modes: every Start begins in TIGHT, which normally targets 12 units in the FIFO (256 ms) plus 5..6 units in the stock chain. The
  car's dmix can add up to 128 ms. The feeder allows 4 s after activation for the stock ring to settle. It
  can then trim once per 2 s above the target. During WIDE recovery, reserve already moved into stock counts
  toward the target and the trim window. Reaching the target or less restarts the trim window. In TIGHT it
  also needs a lasting net surplus measured at AAC ingress. When WIDE closes, TIGHT starts a fresh balance.
  Only clock-drift trims debit that balance. A balanced decoder catch-up can use the space above the target
  without a trim. A late device or decoder can also leave standing delay at nominal ingress. A one-off burst of genuinely extra units can qualify for a TIGHT trim. The owner may hear a brief skip of one 21.33 ms unit every two seconds,
  blended across the 256-frame splice, until the excess clears.
  An AAC ingress gap of at least 200 ms during clocked playback, a dry device, or an ALSA `-EPIPE` enters WIDE. The 47-unit
  ceiling applies in both modes. The arrival-gap histogram and the mode use the same AAC ingress timing.
  WIDE keeps the backlog from later gaps within the ceiling. After 120 s clean, the same window rule reduces
  the reserve. Removing 35 units takes at least 70 s. At 12 or below, with live AAC ingress and the normal downstream reserve, the mode returns to TIGHT. A gap while
  shrinking returns to WIDE and restarts the clean time.
  A Start with audio waiting for activation can skip its first few hundred ms. With a clean link, the real-time
  burst models measured mean delay of about 300..371 ms on the gate device and 364..376 ms on dmix, with zero lost units
  or silence. After a bad stretch the extra reserve can hold up to about a second in the FIFO. While it shrinks,
  each trim skips 21.33 ms with a 256-frame crossfade.
  In detail: the units that waited for the activation above TIGHT's 12 are dropped and faded in (`cu_sdrop`; before:
  played, 0.4..0.8 s late); the first gap longer than TIGHT's reserve is heard once (host case CU: a 500 ms gap after
  TIGHT, 138..183 ms of silence), the later ones within the rebuilt reserve are not.
- Start: the units of a Start collect (before the activation the newest 47 are kept). Feeding begins when the rescue
  player's activation byte is set and 6 units wait, or 150 ms after the activation was seen (`cu_pre`: the
  activation to the first hand-off; `cu_lvl`: the FIFO's level at it, 6 or more when the count began the feeding,
  fewer when the 150 ms did). Of the units queued when activation is first seen, the newest 12 are kept
  (`cu_sdrop` the oldest dropped), and the first kept fades in over 256 frames. PCM enqueue records the activation
  even if the feeder has not begun to run. Drift repeats start only after a measured rate window. The first drive (2026-11-24, v1.6.4, three media Starts) had the phone's units
  flowing from the play on and the activation 342..723 ms later (the first sound 405..785 ms after the first push,
  62..139 ms after the activation): about 16..34 units waited at the activation, now 4..22 of them are dropped (gate
  W44). A paced Start hands one unit per tick while priming. Consecutive feeder and decoder calls share that
  pace. A larger activation backlog primes immediately. When stock has already refused a push, a decoder
  callback after two missed ticks can finish the bounded prime. The 12-unit target applies after priming. A slow device start can leave extra delay until
  the WIDE trim window. The 47-unit ceiling drops the oldest whole units
  (`cu_drop`, also in `own_skip`). While the device plays, the next hand-off is crossfaded over 256 frames from
  the tail of the last unit handed to the player.
- Empty: the FIFO and the stock chain's estimate are zero. Feeding resumes with the first available unit
  and a 256-frame fade-in. `cu_sil` counts silence that ended with sound, and
  `cu_sil_ms` measures it in device frames.
- Drift is measured between AAC ingress and the device's accepted frames. Each two-second window
  records the least-late arrival phase. A quarter-unit movement marks one step. The first step sets
  the reference and earns no correction. Three steps in a direction qualify a rate difference.
  A repeat consumes one unit of the measured deficit. Corrections are spaced by at least three
  quarters of the measured time for one unit of drift, or seven eighths for intervals of at
  least 30 seconds. Slow differences can be corrected before
  the FIFO runs down to two units. A fast deficit also needs stock down to two units
  or a measured phase loss of at least 200 ms before it can repeat. Each correction is one 1,024-frame unit with a 256-frame crossfade.
  At 48 kHz, a steady difference of 20, 50 or 100 ppm amounts to 3.375, 8.4375 or 16.875
  units per hour. Whole-unit corrections leave up to one unit (21.33 ms) of relative phase.
  A gap resets the rate measurement. The device thread continues to count accepted frames.
- During a regular Start, the feeder observes the FIFO floor while the stock ring is running.
  WIDE recovery can use that lower floor plus one unit, up to the twelve-unit target. A sustained
  slow buildup in TIGHT uses the measured floor so that drift does not add a permanent unit. A Start with
  uneven arrival or decoder timing uses twelve. In TIGHT, the first device writes after the stock ring fills
  give a reference for a paced Start, including the observed sink startup and device buffering.
  After 120 seconds clean, the feeder measures the minimum combined FIFO and stock reserve
  over two seconds. It repays the excess once. A fresh gap starts another observation.
  Repayment interpolates at most 1,021 interior stereo frames per hand-off and removes at
  most 16 frames per 1,024. Both endpoints survive. A regular Start uses whole units of debt.
  WIDE can skip sound after
  a finite gap even when direct push has kept every unit.
- Stop, pause, focus loss, call, session end: the Stop and deinit hooks (and a retired session) empty the FIFO
  before calling stock Stop. They mark the cushion idle, discard the FIFO, then wait for the in-flight stock
  hand-off, including during fallback. Stock Stop discards its own queued sound. A Start flushes the old FIFO too.
- Fallback (`cu_fb`): 1 when the device took no frame within 1 s of the first hand-off or the activated player
  first decodes with more than 47 units waiting upstream. In the cold-backlog case the stock direct path keeps
  one catch-up sequence. Pacing resumes when the decoder catches up and the device has taken frames, or when
  accepted stock fills the combined reserve during another stall.
  3 when frames stopped
  for 1 s while units waited, or when stock refuses after previously running writes stall, and 2 when the feeder
  thread could not start. The queued units go to the rescue player in order and new units go directly. For
  `cu_fb=1` or `cu_fb=3`, both paths keep the accepted and retry estimates. Outside the cold-backlog case,
  the first successful hand-off that delivers pending retries starts pacing again and gives the clock another
  priming interval. An advancing clock also returns the same Start to pacing. For a mid-Start outage it returns in WIDE and the window rule shrinks after clean
  time. The Start retains its fallback diagnostic.
  An unclocked real-time Start plays in order after about a second (gate W43).
- Keys (the latest Start, reset at its play; the finished one latched at its Stop as `ls_c*`): `cu_max cu_min` the
  FIFO's level while fed (`0`/`-1` not fed; the minimum includes the end of the Start's stream, where it drains),
  `cu_drop cu_rep cu_sil cu_sil_ms cu_pre cu_fb cu_lvl`, and last on the line (after `zr2000`, `ls_clvl`) the
  modes: `cu_mode` (0 TIGHT, 1 WIDE, 2 shrinking), `cu_wide` entries into WIDE, `cu_wide_ms` time in it (the open
  stretch included), `cu_sdrop` units dropped at the Start, `cu_kdrop` by shrinking, `cu_dly` the mean of the FIFO
  and the stock chain's estimate over the feeder's ticks while fed (ms: the audio delay the cushion makes; the car's
  dmix adds up to 128 ms). There is no per-minute value: the log budget has no minute row for it (below), so the
  Start's mean and its WIDE time are on the end row; the session's media arrival
  gaps `ag200 ag300 ag500 ag700 ag1000 ag2000` (200..299 ms, 300..499, 500..699, 700..999, 1000..1999, 2000 and
  more; between pushes to the same media player, as `gap200`) and the media device's runs of all-zero writes
  `zr200`..`zr2000` in the same classes (a run is classed when a write with sound ends it; one open at a Start is
  dropped). The daemon prints them on `stream-cush` (the early sample and the session's end) and, for each finished
  Start, on `stream_stop` (`cu=max/min/drop/rep/sil/sil_ms/pre/fb/lvl ag=... zr=...`, the histograms so far; there
  `pre` at most 7 digits and `lvl` 2, clamped by the daemon for the row's 383 bytes). The `stream-cush` row also
  carries `mode wide wide_s sdrop kdrop dly` (clamped to 1, 3, 8, 4, 4 and 4 digits). The writer reserves
  space for the minute's `agap` row (`waa/tests/daemon/test_storage.py`
  `test_car_session_fits_the_writer_budget` and `waa/daemon/README.md`). A drive cut by
  the power keeps the histograms up to its last pause.
- Cost: the feeder wakes once per unit (at most about 47 times a second) while units wait, and sleeps otherwise; per
  wake three short mutex sections, two thread-clock reads and one 4 KiB copy out of the FIFO (one in, on the decode
  thread); the stock push it makes is the one the decode thread made before. Its CPU is in `own_cpu_ms`.
- Gate: `waa/tests/aacfix` W37..W47 (a pink-noise fixture, so the device capture is matched sample for sample with a
  reference decode of the same units): W44 a TIGHT Start (34 units waiting: the oldest dropped, faded in, then every
  unit in order, at most 12 + 6 + 1 units late), W45 TIGHT to WIDE at a 600 ms gap (the backlog kept), W46 back to
  TIGHT with a build that shortens gap recovery and the trim interval to 8 s and 0.4 s (and a gap while
  shrinking). The standing-delay timer stays at 120 s. W37 tests WIDE with the
  cushion full after a 1.2 s gap covering gaps of 300 and 700 ms; W38 a 1.2 s gap in TIGHT (one silence of the gap
  minus TIGHT's reserve), W39 a 4 s gap (the newest second, drops counted exactly), W40 a start in real time against
  the direct push at a real-time Start, W41 a Stop (silent within 350 ms), W42 +/-1.5 % phone clock (no silence; drops and
  repeats counted across clip boundaries), W43 no device clock (the fallback),
  W47 76 s of clean audio matched through the final streamed unit in TIGHT. The qemu numbers of the earlier rule (24 units or 300 ms,
  cap 47) no longer apply and are in git history only (3fc35c3..133fc11). The cushion cases stop the
  test device's and the driver's clocks while the whole qemu process is paused (`WAA_PAUSE_MS=25`, reported as
  `TEST device pause`; the driver moves by the device's stopped time): such pauses of 47..152 ms caused every W42 silence measured (the test device caught up
  at once and took the stock chain's 5..6 units), and a real device does not catch up. W40 compares both arms
  on one simulated clock in the host model. The QEMU capture independently requires ordered, complete PCM,
  zero silence at the 300 ms gap and at most 375 ms at the 700 ms gap. It measures each arm once.
  W42 rejects a zeroed 480-frame stock write inside the recording.
  Host case CU (`host_cush.c`):
  the state machine itself on a simulated clock in front of models of the stock chain, gate device, and car dmix.
  The normal gate compares 256 single-fault and 256 overlapping schedules with direct push. It also checks the
  end of shrinking in the overlap replay and 16 earlier WIDE cases. Each seed also runs through a
  finite transport ramp and recovery with a persistent relative clock offset of up to 100 ppm.
  At 200 seconds after the final fault every remaining live endpoint must be within one unit of
  the matched clean Start and below the independent device ceiling. Each endpoint must also
  stay within one unit of a fixed reference derived from startup timing and the required FIFO
  and stock reserves. A persistent clock difference allows one further unit at that reference.
  The test counts played IDs,
  including cap and recovery losses when the direct arm plays every unit. The clocks test compares
  both oscillators at 20, 50 and 100 ppm over two hours and records splice spacing. Standalone `host_cush random COUNT FIRST_SEED`
  and `host_cush stress COUNT FIRST_SEED` expand those runs. The overlap test varies the stock refusal deadline
  independently of how often each arm pushes, and charges the refusal sleep to the caller. Some Starts delay both
  workers for seconds and keep stock unready after the workers resume. After a clock freeze, each path is also
  charged for waiting from the common device-ready time to its first resumed sound. Failures report the seed
  and timings.
  The feeder blackout reference starts before the last ordinary refills that could supply stock during the
  blackout. It replays those refills, then gives the decoder an instantaneous transfer at eligible callbacks
  during the blackout, using whole units and the stock limit for that phase. Stock retries transfer before the
  new unit. A device write larger than the available frames has an unavoidable shortage. The silence bound adds the positive differences between the two paths for a feeder pause
  and for a stock restart, in frames, plus one PCM unit. The proof
  applies from the same stock inventory and device write schedule. With neither worker available, the FIFO
  cannot help, and a later callback cannot replace zeros already written to dmix.
  The short comparison checks unit IDs before any WIDE trim. Both arms use the production discard decision
  during direct push. The cold-boot case reports each missing ID span. Each seed logs ceiling losses and
  catch-up discards for both paths, with a zero ceiling-loss budget for ordinary balanced input and a
  separate bound for scheduled stock refusals or cold catch-up. After a finite episode, every live endpoint from 200 seconds onward must remain
  in TIGHT, below the independent FIFO, stock and device ceiling and within two units of matched
  clean playback. The check measures silence on the direct schedule and accounts for opening skips,
  paced WIDE trims, bounded refusal or boot losses, and isolated edits due to relative clock drift.
  W42 has no silence in either model. The lowest reserve late in the slow part is
  about 143 ms (chain + FIFO; 79 ms in the chain) on the gate's device and 309 ms (235 ms in the chain) on dmix, so a stall of the
  pusher must be longer than that to be heard. A pause of the whole process is heard from about 120 ms on the dmix
  with the cushion and 105 ms with today's push (the dmix runs dry either way). The link-adaptive cases: a clean
  Start of 16..34 waiting units drops 5..23 of them and plays about 369 ms behind in both models; a start in real
  time gained 107 ms of reserve with continuous initial PCM in the zero-latency host fixture. When a single initial PCM unit is followed by
  a 200 ms pause, the clock starts with the same 313 ms of reserve as the direct push in the 100 ms sink-latency
  model. A 300 s run with every unit up to 150 ms late stays TIGHT without silence. A source
  at 0.9 x real time (no interval near 200 ms) runs the FIFO dry and enters WIDE through that underrun alone; WIDE
  shrinks back 120 s after its last gap, at most one unit per 2 s, and a gap while shrinking returns to WIDE.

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
loads it, so a wired session has no state line. Per write: the device name and the zero scan, as before; the lock
only for the one stamp. `dev_nz`: non-zero frames (reset at each AAC Start and at each play of the stock PCM media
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
| latest AAC Start (the cushion) | its play | `cu_max cu_min cu_drop cu_rep cu_sil cu_sil_ms cu_pre cu_fb`; the finished one `ls_c*` (at its Stop) |
| session (the cushion) | its first media player's construction | `ag200`..`ag2000`, `zr200`..`zr2000`; `own_skip` includes the units dropped at the cap |

`own_first_ms` is the session's first pipeline only; `win_units win_out` belong to the session in which the verdict
fell (later sessions of the process show 0 with the process's `verdict`); `sess` is the preload's count of sessions.
Gate: `waa/tests/aacfix` W0..W36, SC, SW; `waa/tests/receiver` media cases. Fault builds for the gates only: `make
OWN_CHAIN="<elements>"` (a chain that cannot be built, one that never outputs, a slow one, a bus error after 5, 100
or 1500 buffers), `make COLD_MS=<ms>` (the streaming thread stalls at its first buffer), `make STALL_AFTER=<n>`
(every pipeline gives no PCM after n buffers), `make FAIL_FIRST=<n>` (the first n pipelines give none), `make
REFUSE_AFTER=<n>` (the rescue push refuses from the n-th push of a Start on, sleeping 40 ms as the stock one does),
`make CU_TRACE=1` (the playout cushion appends each tick, hand-off and put to the file `$WAA_CU_TRACE`; the product
build has none of it). Investigation runs: `sh waa/tests/aacfix/run.sh --only W40,W42 --repeat <n> [--trace]` runs
only those cushion cases (W37..W47), prints each repetition's numbers (`CU ...`, the merged timeline around a
failure) and `SUMMARY <case> <passed>/<n>`.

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
own_rx ls_n ls_dur ls_act ls_stop ls_units ls_nz0 ls_nz ls_dev ls_wait cu_max cu_min cu_drop cu_rep cu_sil cu_sil_ms
cu_pre cu_fb ls_cmax ls_cmin ls_cdrop ls_crep ls_csil ls_csil_ms ls_cpre ls_cfb ag200 ag300 ag500 ag700 ag1000 ag2000 zr200
zr300 zr500 zr700 zr1000 zr2000 cu_lvl ls_clvl cu_mode cu_wide cu_wide_ms cu_sdrop cu_kdrop cu_dly`; at its widest (counts saturated at 7 digits,
64-bit values at 10) at most 2106 bytes, every value at most 22 characters, read whole by the daemon (4096, at most 4088 at the envelope; gate case
SW); `advert`: `aac` (AAC only), `pcm` (PCM only after a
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
at once, in the running session; a session whose stock log shows a guidance Setup and no media Setup
writes `stock why=no-media-setup` (daemon README, `stream_setup`). Nothing lifts `stock`: TURN ON and a rebaseline keep it until the next INSTALL.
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

### Every arrival gap (`gaps.c`, file `/tmp/waa-aac/gaps`)

Why: the first drive (2026-11-24) had 758 media arrival gaps of 200 ms or more in an hour, but only the longest one
was timed (`gap_max`/`gap_at`) and the daemon's TCP stall detector saw 0 of 1,000 stalls of 200-300 ms (private
research stall-20261125, SYNTHESIS.md 5 A1). With every gap timed, the gaps of one drive can be compared by minute,
by session, with the radio rows of the same moment and (later) by place: the score of every radio comparison.

- What: every interval of 100 ms or more between consecutive media pushes of one playing media player (the same
  pushes as `audio_ms`: AAC units, PCM media buffers), with its start, its end (CLOCK_MONOTONIC ms, the clock of the
  daemon's rows) and the Play generation (a count of the plays of media players in this process). The first push
  after a Play is not a gap. A Stop or the deinit closes the interval since the player's last push and ends its
  playing time: when that silence is 100 ms or more it is kept as a LOWER BOUND (flag `lb`; the phone's next unit
  never came), in the list but not in the counts; the pause between a Stop and the next Play is nothing. A new
  player (a new session) never completes the previous one's gap.
- Where: `arrival_locked` calls `gap_push` under `g_mx`, the lock it already holds: one subtraction, a store into a
  fixed ring of 1,024 events and two additions (the closing minute's playing time); no allocation, no I/O, no new
  lock on the audio path. Play bumps the generation; Stop and deinit call `gap_end`.
- Publication: a thread of the library (`gap_main`: started at the process's first media push, SCHED_OTHER, every
  signal blocked, 64 KiB stack) wakes once a second, copies the new events out under `g_mx` (a few events; a full
  ring is 24 KiB, never reached at 10 gaps a second) and folds them into records of one CLOCK_MONOTONIC minute each
  (a gap belongs to the minute it ENDED in). A record is finished 2.5 s after its minute, when a gap of a later
  minute arrives, or at the deinit, which publishes on its own thread (aap_service's session end; cancellation off)
  so the session's last record is in the file before the stock deinit returns. A playing minute without a gap is a
  record too (counts 0). The file holds the newest 8 finished records. The publisher replaces it in
  tmpfs when a record finishes, when a measured gap changes the open counts, and at media deinit.
- File: `gaps=1 pid=<pid> rseq=<newest> closed=<session> live=<n200>/<n1000>`. The live counts belong to the record following rseq. A positive `closed` names the deinitialized
  session within this PID after all media arrivals have ended. Other publications carry zero. The daemon
  matches this witness to the wireless session at SAVE LOGS. Each following line holds one record: `<rseq> <from> <to> <play_ms> <n100> <n200>
  <n1000> <list threshold> <ov> <g0> <crc32> <list|->`. `play_ms`: the intervals between pushes that closed in it
  (an interval longer than the minute counts whole in the minute it ended in; `-1` unknown when the publisher was
  more than a minute late); `n100/n200/n1000`: closed gaps of 100, 200, 1000 ms and more; `ov`: events lost (the
  ring overwritten before the copy, or more than 1,200 in a record); `g0`: the first listed gap's generation.
- List: per gap three values, each written as 5-bit groups least significant first, one character a group from
  `0-9A-Za-z-_`, every group but the last + 32: the onset (the first relative to `from`, zigzag, since a gap can
  start in the minute before; then from the previous onset), `(length - 100) * 2 + lb`, the generation (zigzag,
  from the previous). About 6 characters a gap. At most 900 characters (three daemon rows): when the gaps of 100 ms
  or more do not fit, the list keeps those of 200, then 500, 1000, 2000 or 5000 ms and more (the threshold is in
  the record; the counts are always whole). 150 gaps of 100-300 ms fit; 600 gaps of 100 ms (a phone that sends
  every 100 ms) keep only their counts. The research prototype kept all 600 in 1,210 bytes of binary; the daemon's
  log budget is the reason for the cap.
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
  copy of a few events, a minute's fold (sorting at most 1,200 events) and one tmpfs write of at most 9 KB a
  minute. Memory: 24 KiB ring, about 37 KiB of records.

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
  buffer passes untouched); for the factory `vpudec` only (the decoder) its `framedrop` property set FALSE ("Decoder
  display drop" below: the one change of this file); every other element is made untouched.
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
(the session's own sink); `vdrop` is the decoder's display drop of the session ("Decoder display drop"). The line holds the
session counts (`frames out bytes keys fails frame_max gap100 gap250 gap500 gap_max gap_at out_gap100 out_gap250
out_gap500 out_max out_at first_ms last_ms starts sid ended probe vdrop`), the per-second lists of the latest 64 seconds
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
`vidmon.c` on the host with the two hooks on two threads and a stalled state directory. Not covered here:
the real `vpudec` (its drop and the hook's setting on it: `waa/tests/vpudec`, "Decoder display drop") and `mfw_v4lsink` (whether the probe sits on the car's sink pad shows as `probe=1` and `out` > 0
in the car's rows), the phone's real messages (whether they start with an Annex B start code: `keys` > 0), and the
cost on the i.MX6.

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
`out`/`in` per minute (`frames=<in>/<out>`) should be about 1.0 (up to a second in flight); before it, 0.875.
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
