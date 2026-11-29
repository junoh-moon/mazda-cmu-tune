# Garage departure bearing after first wheel movement

On the two recorded exits where v1.6.8 alternates between the carried heading and the stale stock bearing, the candidate removes five and seven changes of source. On exit 80 with a simulated 180° rotation of the parked car, it also sends 139 more wrong bearings and carries the error 392.7 m farther. Acceptance of that tradeoff belongs to the owner.

## Selection and handoff

Before the first moving wheel, v1.6.8 packet selection applies, including the 120° stock comparison above the cumulative 60° uncertainty limit, ordinary FIX handling, and stock selection after 900 s from window open. The initial wait consumes none of the departure allowance. A previous-boot garage record must pass the original admission checks. The first moving wheel can precede the session. In an admitted initial NO_FIX departure, a matched wheel-speed overlay carries the propagated bearing even when the stale stock value happens to be close.

The first classified FIX ends that hold. Reverse, an uncertain reverse latch, stale wheels, a moving yaw break, clock regression, session or source change, a cadence fence, an adapter or journal fault, or loss of tracker eligibility can end it earlier. Additional propagated uncertainty above 60° closes the hold. The worker also closes it at 1,000 m of wheel distance or 900 s from the first moving wheel, including later stops. The adapter expires the last bearing lease before the 900 s boundary. The distance gate uses the latest worker observation. A send already selected can finish. The normal wheel-speed and packet-pairing checks still apply.

The existing `g3_send` end records `fix/first_fix`, `cap/garage_1km` or `cap/garage_900s` in `reason/why`. The FIX end has `by=fix` when movement is already latched. If POSITION is processed first and the next MODEL tick delivers a moving wheel with an earlier or equal timestamp, that tick records `by=tick` and closes the window before publishing another bearing. A first FIX received while still parked keeps ordinary FIX handling. Both caps have `by=tick`. In `g3_store`, the existing departure-mark result (`mark=1`) gains `trigger` equal to `distance`, `turn` or `both`, and signed `turn_deg` since the parking reference rounded to 0.1°, or null if unavailable. The predicates use the unrounded values at the write request. The mark still invalidates the stored heading. The analyzer lists every successful mark under its boot in `departure_marks`, with sequence, monotonic time, boot distance and the diagnostic fields when present. A later S write updates `last_write` and keeps this history. In replay, 150 marks remained 150. The maximum mark grew from 257 to 295 bytes including newline. The largest send-window row occupied 209 bytes.

At the handoff boundary, the MacBook regression places the wheel at 40.358 s and the first classified FIX at 40.370 s. Before the fix, 15 later packets carried a bearing, including four FIX packets and subsequent NO_FIX packets. After the fix, zero did. With the wheel at 40.378 s the candidate matches the parked control on every packet. Tag v1.6.9 itself sends all four later FIX bearings and resumes on NO_FIX in the same experiment. Its documented first-FIX rule restores the cumulative uncertainty limit. While inside that limit it can carry until course trust, conflict or another end. In the seeded archive replay three garage windows began with NO_FIX and wheel movement before FIX. On boot 74 reverse had already closed the window. Boots 78 and 80 hit the cumulative limit on FIX. None of the three exhibited the boundary symptom. Boot 81 took its first FIX 24.6 s before first wheel movement and subsequently had 12 ordinary FIX overlays.

## Recorded exits

Offline replay restores the actual incoming record when retained, or reconstructs it from the restore journal including its previous-boot token. Both versions receive the same inputs. All 49,567 outgoing payloads from v1.6.8 and v1.6.9 agreed for this corpus. Entries below are v1.6.8 → candidate. Counts cover paired wheel-speed packets before the first FIX. A flip counts a change of source after the first carry, including a return to stock. Distances use the runtime wheel integral since first movement.

The underground reference is an estimate. Back-propagate three successive outdoor courses with moving yaw at gyro zero 2048. Each course requires forward travel at 15 km/h or more, speed agreement with wheels within 10%, 0.3–2.1 s between fixes, and at most 5° of turn and course spread. Use the earliest qualifying group in the compact fixes or collector polls. Error is the absolute shortest angular difference from estimated travel direction, including the reverse correction. A **wrong carried send** in these tables has error greater than 45°. This reporting threshold has no effect on the product. A dash indicates no applicable send or no usable reference.

| Boot | Paired | Carried | Median / worst inside window (°) | Median / worst over all paired packets (°) | Flips | Last wrong carry (m) |
|---|---:|---|---|---|---|---|
| 73 | 165 | 0 → 0 | — | 83.3 / 178.7 both | 0 → 0 | — |
| 74 | 223 | 29 → 29 | 36.1 / 36.1 both | 45.2 / 179.6 both | 1 → 1 | — |
| 76 | 465 | 0 → 0 | — | 86.8 / 180.0 both | 0 → 0 | — |
| 78 | 183 | 90 → 151 | 27.3 / 141.4 → 27.3 / 27.5 | 27.3 / 141.4 → 27.3 / 50.6 | 5 → 0 | — |
| 79 | 57 | 0 → 0 | — | — | 0 → 0 | — |
| 80 | 193 | 131 → 193 | 15.9 / 135.1 → 15.8 / 16.1 | 15.9 / 135.1 → 15.8 / 16.1 | 7 → 0 | — |
| 81 | 0 | 0 → 0 | — | — | 0 → 0 | — |
| 82 / 83 / 84 | 30 / 219 / 33 | 0 on each | — | — | 0 on each | — |
| 85 | 172 | 0 → 0 | — | 101.7 / 174.2 both | 0 → 0 | — |

Boot 73 loaded boot 68’s S record with `prev=none`. The installer used at that upgrade cleared the previous-boot token. Boot 74 ended on reverse at 113.5 m. Boot 76's stored 81.5° exceeded the 60° admission limit. Boots 78 and 80 handed off at the classified FIX at 423.6 and 650.1 m. Boot 81 already had FIX at its first LOCATION. Boots 79, 82 and 83 loaded an S record and waited for a forward latch throughout. Each replay measured 0 m against the 20 m unknown-latch fallback. Boot 84 also waited in replay. On the car its stored uncertainty was already 59.9° and the worker rejected it at 100.2 s on `unc_grew`, before the departure mark at 142.6 s. Boot 85 rejected that M record. Its journal counted 173 actual stock-bearing wheel overlays. The replay generated 172. The table uses replay counts throughout.

Both versions sent the same 25 parked carries on boot 78 and 13 on boot 80. A ten-second duplicate of boot 80's recorded standstill preserved all 24 parked carries. On that delayed replay the window error was 15.9 / 135.1° → 15.8 / 16.1°, carries 142 → 204, flips 7 → 0 and zero wrong carries. The zero-delay control reproduced original packets and send decisions. On the two recorded drives the hold improved 52 packets and worsened 9 on boot 78, and improved 60 and worsened 2 on boot 80. Using three qualifying *paired LOCATION* courses as an independent reference gives 52 better and 9 worse on boot 78, and 60 better and 2 worse on boot 80. The original calculation exhausted its three-sample iterator in the sine sum. The corrected circular mean uses the same three angles for both sums in `atan2(sum(sin θ), sum(cos θ))`. An independent outdoor GPS displacement anchor at gyro zero 2048 gives 53 / 8 and 60 / 2. Seven losses on boot 78 persist with every reference, including each qualifying displacement window at zeros 2047–2049. At 247.25 m one packet adds at least 9.11° of error across that sweep. On boot 80 the poorer packets depend on the reference. These are estimates of underground heading.

A second way to count harm is to ask whether stock was closer on the same packet, even when the carried error was small. On boot 74 that happened on 9 carries in both versions, last at 113.5 m. On boot 78 it rose from 3 to 12, last at 7.2 → 250.7 m. On boot 80 it rose from 1 to 3, last at 6.1 → 246.3 m.

## Why parked records were invalidated

Across the archived exports through boot 85, 95 AA DR trace boot IDs, 15 additional collector IDs and one further CMU-only ID could be distinguished. Reading numbered trace rotations oldest first recovered 236 successful departure marks on 19 boots. This includes ten marks in the clipped tail of boot 44. Its final S matches the sequence, heading and uncertainty that boot 45 restored from boot 44. A missing trace cannot establish whether a mark was written. Fourteen marks invalidated an S restored from an earlier boot. The other 222 invalidated a park written within the same boot.

The two predicates use distance and signed turn **since the S reference**. The legacy row gives only boot distance rounded to 0.1 m. Subtracting the preceding S distance (zero at boot for an inherited S) identifies 15 turn-only marks below the distance threshold and 156 marks that met distance and could also have met turn. The other 65 differences round to exactly 0.5 m. Among the 14 inherited records the counts are 6, 4 and 4. A seeded replay produced 134 distance-only, 13 turn-only and 3 both out of 150 marks. Matching the departure increment within 0.1 m, the mark time within 1 s and the S reference time within 2 s identifies 130 comparable requests. Their replay triggers were 119 distance, 9 turn and 2 both. Forty of the 65 rounded car rows match a distance-only replay. The replay cannot identify the exact trigger for every historical request.

Elapsed time below runs from the recorded S write or restore to the M write. Standstill seconds count covered all-zero wheel intervals in that span. Coverage combines raw wheels at gaps up to 250 ms with zero-speed digest intervals. Missing coverage and time before the S reference are excluded. Multiple standstill values follow the turn-only marks in time order.

| Boot | Marks | Turn only | Distance met | Rounded 0.5 m | Elapsed range (s) | Observed standstill before turn-only marks (s) |
|---|---:|---:|---:|---:|---:|---:|
| 31 | 16 | 0 | 13 | 3 | 6.0–50.7 | — |
| 44 | 10 | 1 | 8 | 1 | 5.0–50.0 | 11.9 |
| 45 | 4 | 0 | 4 | 0 | 4.9–92.2 | — |
| 46 | 43 | 2 | 27 | 14 | 5.0–128.8 | 115.1, unknown |
| 48 | 5 | 1 | 2 | 2 | 21.3–43.0 | 38.9 |
| 50 | 11 | 0 | 9 | 2 | 5.0–47.2 | — |
| 52 | 10 | 1 | 7 | 2 | 5.0–46.7 | 5.5 |
| 54 | 1 | 0 | 1 | 0 | 130.4 | — |
| 55 | 11 | 0 | 6 | 5 | 10.6–47.1 | — |
| 65 | 39 | 2 | 27 | 10 | 4.9–178.0 | 33.6, 176.9 |
| 68 | 3 | 0 | 3 | 0 | 41.7–383.3 | — |
| 73 | 20 | 1 | 9 | 10 | 5.0–52.2 | 48.9 |
| 74 | 13 | 2 | 7 | 4 | 5.0–53.4 | 8.0, 17.8 |
| 76 | 9 | 1 | 6 | 2 | 5.0–50.5 | 13.9 |
| 78 | 3 | 1 | 1 | 1 | 9.1–80.8 | 79.2 |
| 80 | 16 | 1 | 13 | 2 | 5.0–40.7 | 38.3 |
| 81 | 12 | 1 | 6 | 5 | 5.0–52.4 | 51.6 |
| 84 | 1 | 1 | 0 | 0 | 98.8 | 86.0 |
| 85 | 9 | 0 | 7 | 2 | 4.9–57.5 | — |

G3 accumulates signed yaw only when the latest drained wheel sample has at least one wheel above exact zero. Raw gyro zero error at exact wheel standstill contributes 0° to the product turn. A small nonzero wheel value enables integration. For the nine time- and distance-matched turn-only requests the replay reports signed turn past ±2°. Fourteen of the 15 historical turn-only marks had another S later in that boot, after a further 1.4 m or more. A mark invalidates the record on disk. The heading already carried in memory has its own end conditions.

On INSTALL boot 84 the S restore was at 43.825 s and the M write at 142.576 s, 98.75 s later. At least 86.0 s of that interval has observed zero wheel speed. Short nonzero wheel signals occurred earlier as well. The retained raw stream ends at 129.946 s. Through that endpoint the signed raw turn estimate is +0.05° in moving windows. Integrating the excluded standstill windows would add about +1.03°. Whole one-second moving-yaw digest bins before the mark bin also give about +0.05°. In the bin starting at 141.61 s the moving-yaw sum is 3,440 counts above nominal over 50 samples, about −2.57° at 50.45 samples/s. That bin straddles the mark. The following bin adds about −6.95°. The ten-second digest peaked at 1.92 km/h and 7.78°/s and averaged 0.201 km/h (about 0.56 m over the whole interval). At the mark, `m_b=0.1` proves turn alone fired. The signed delta at the request and the physical cause of the short wheel and gyro signals cannot be recovered.

Two subsequent restores explicitly refused M. Boot 50 inherited a mark from boot 48 after a measured 0.6 m since the last S. Boot 85 inherited boot 84's turn-only mark. In a counterfactual replay, keeping the exact prior S and observed previous-boot token let boot 85 restore it. The wheel watch then rejected it at 2.1 m on `moved_before_session`. The car's first-session row separately reports 70.8 m before admission. All 3,164 replay payloads were identical and zero additional garage starts were recovered. This archive provides no demonstrated loss of a garage start from integrated standstill yaw. Keep the 2° predicate for slow motion. A turntable that spins the body with all wheel readings at zero is already outside the detector’s coverage.

## Parked-heading rotation

Only the saved heading and its checksum change. Every run uses the original wheels, gyro, stock packets and reference. Every carried send in this table exceeded 45°. The restored pre-movement policy accounts for the 13 extra candidate carries on boot 80 compared with the previous review's 180. On each rotation 180 candidate carries occurred after first movement.

| Boot | Rotation | Wrong carries | Window median / worst (°) | Carried-only median / worst (°) | Flips | Last wrong carry (m) |
|---|---:|---|---|---|---|---|
| 74 | +90° | 29 → 29 | 53.9 / 57.2 both | 53.9 / 57.2 both | 1 → 1 | 113.5 → 113.5 |
| 74 | −90° | 29 → 29 | 126.1 / 126.1 both | 126.1 / 126.1 both | 1 → 1 | 113.5 → 113.5 |
| 74 | 180° | 29 → 29 | 143.9 / 147.2 both | 143.9 / 147.2 both | 1 → 1 | 113.5 → 113.5 |
| 78 | +90° | 85 → 151 | 62.7 / 170.8 → 62.7 / 67.2 | 62.7 / 67.2 both | 6 → 0 | 419.7 → 419.7 |
| 78 | −90° | 68 → 151 | 117.3 / 175.0 → 117.3 / 117.5 | 117.3 / 117.5 both | 5 → 0 | 274.2 → 419.7 |
| 78 | 180° | 72 → 151 | 152.7 / 175.0 → 152.7 / 157.2 | 152.7 / 154.0 → 152.7 / 157.2 | 6 → 0 | 419.7 → 419.7 |
| 80 | +90° | 78 → 193 | 75.0 / 178.5 → 74.2 / 79.0 | 74.2 / 79.0 both | 8 → 0 | 642.7 → 642.7 |
| 80 | −90° | 55 → 193 | 118.5 / 178.5 → 105.8 / 106.1 | 105.8 / 106.0 → 105.8 / 106.1 | 5 → 0 | 276.7 → 642.7 |
| 80 | 180° | 54 → 193 | 164.2 / 178.5 → 164.2 / 169.0 | 164.2 / 167.5 → 164.2 / 169.0 | 5 → 0 | 250.0 → 642.7 |

## Can stock identify a wrong hold sooner?

All 63 replayed initial NO_FIX spans with a present stock bearing kept one value until FIX or the end of the recording. The collector's stale course also stayed constant on the three admitted exits. Its first valid poll came 0.143 s after classified FIX on boot 74, 0.196 s before on boot 78, and 0.175 s before on boot 80. On boot 85 it led by 0.520 s. The first valid poll reported 0, 2, 24 and 0 km/h on boots 74, 78, 80 and 85 respectively. The corresponding wheels indicated 0, 13.0, 26.7 and 0 km/h. Boot 81's poll led its first LOCATION by 34.842 s, but the replay already had FIX at the first send. It supplied no NO_FIX window to shorten.

Across 233 boot-tagged stock keeper archives, the retained pre-fix RMC sentences on boots 74, 78, 80 and 85 were void. The VTG sentences on those starts reported 0.0° at 0.0 knots with mode N. None of those boots retained either sentence in the last ten seconds before FIX. Boot 81 did retain active RMC samples at 0.1–0.2 knots. Those samples do not measure a moving departure. Earlier raw course logging is sparse. No observed input identified the rotated heading early. Wheels and yaw only measure motion since power-on, and the product has no independent garage direction at that point.

## Compatibility and archive coverage

The runtime enables the candidate policy with garage bearing carry. The replay switch `--garage-exit-hold off` restores v1.6.9 packet selection, FIX handling and mark-row format. In G11 the candidate uses that switch and both builds use `--g3-garage on`. Direct comparison to v1.6.9 and the comparison configured in release.conf each yielded 214/214 identical files on the chained fixture (28 replayed boots, nine without position rows).

Separate seeded replay covered 95 distinct trace boots, including the November 29 upload. OFF matched v1.6.9 on every output for the 83 replayable boots and on the 12 no-position outcomes. Only the three asynchronous store timing fields were normalized. The 49,567 payloads matched byte for byte. ON changed 61 packets on boot 78 and 62 on boot 80, only in the bearing fields. All 14,075 pre-movement packets matched byte for byte.

Of 32 starts with paired initial NO_FIX wheel-speed packets, only boots 74, 78 and 80 sent a carried bearing. On the other 29 starts both versions had zero carries, zero flips and no wrong-carry distance. Seventeen of the 32 had a usable outdoor course reference. The older gradable starts below all sent stock throughout. Each cell gives the paired packet count and the estimated median / worst absolute error in degrees for both builds. The other 15 starts lack an error reference. Collector-only boots have no paired packet measurement.

| Older start | Paired | Median / worst (°) |
|---|---:|---|
| 1 | 654 | 105.5 / 180.0 |
| 2 | 88 | 117.0 / 174.9 |
| 3 | 88 | 100.3 / 179.9 |
| 4 | 88 | 63.9 / 151.1 |
| 5 | 88 | 7.7 / 178.4 |
| 6 | 88 | 50.8 / 141.4 |
| 7 | 209 | 98.9 / 178.3 |
| 8 | 88 | 174.7 / 178.9 |
| 9 | 88 | 167.8 / 178.7 |
| 10 | 46 | 88.7 / 178.7 |
| 11 | 88 | 26.5 / 128.4 |

## MacBook verification

On implementation commit `4881b418`, the amd64 runtime and replay shards returned 0 in 1,699 s and 85 s. The arm64 shard returned 0 in 1,475 s with zero timing retries. Each shard ran once. The runtime logged 2,095 G3 checks passed. The standard replay shard lacked two private case inputs and the trip sweep. Separate pods ran both private cases successfully and measured 0.973 coverage at the shipped 25 m cap and 0.990 at the 40 m ceiling.

On fix commit `cc29bda0`, the amd64 replay shard passed all 68 tests in the standard set with the private inputs supplied. The shard took 156 s. The 25 m and 40 m sweep coverages were 0.973 and 0.990. Configured G11 again reported 214/214 identical files. Direct OFF replay checked 905 files including 49,567 identical packets. The only raw differences were asynchronous timing fields on 406 store-write rows and 35 token rows. The analyzer read all 150 generated marks under each policy, including all 63 negative signed turns under ON. The focused G3, garage replay and analyzer runs passed 2,095 checks, 15 replay cases and 16 analyzer cases respectively.

Each committed shard ran once. ARM returned 0 in 1,560 s with `ARM_TIMING_RETRIES=1` and `ARM_TIMING_FAILED=0`. The first `g3_fault` attempt aborted with `motion send failed at 68900 errno=11`. This test sets `g3-garage-off`. Its second attempt passed. The amd64 runtime shard returned 2 in 1,264 s. Its `g3_send_abort` fixture aborted on the same nonblocking motion datagram assertion at 3,180 ms, 180 ms after fault injection. The shard stopped before the remaining runtime cases. These failures occurred at the test sender in `tests/runtime/test_worker_beta.cpp`, before it evaluated the end condition. In a separate control on v1.6.9, a 300 ms pause in the synthetic producer at fault injection caused its fixed schedule to catch up in a burst. With a ten-datagram queue it reproduced `motion send failed at 3200 errno=11` and exit 134. The original runs did not capture scheduler timing, so the same underlying pause cannot be established for them.

A focused amd64 pod then ran the failed case and the remainder of the same runtime recipe. It exited 0. The gate closed 20.0 ms after the injected fault. The send identity case reported 29 calls, 15 changed in the bearing bytes only. The committed runtime shard remains recorded as failed.
