# Garage departure bearing after first wheel movement

On the two recorded exits where v1.6.8 alternates between the carried heading and the stale stock bearing, the candidate removes five and seven changes of source. On exit 80 with a simulated 180° rotation of the parked car, it also sends 139 more wrong bearings and carries the error 392.7 m farther. Acceptance of that tradeoff belongs to the owner.

## Selection and handoff

Before the first moving wheel, v1.6.8 packet selection applies, including the 120° stock comparison above the cumulative 60° uncertainty limit, ordinary FIX handling, and stock selection after 900 s from window open. The initial wait consumes none of the departure allowance. A previous-boot garage record must pass the original admission checks. The first moving wheel can precede the session. In an admitted initial NO_FIX departure, a matched wheel-speed overlay carries the propagated bearing even when the stale stock value happens to be close.

The first classified FIX ends that hold. Reverse, an uncertain reverse latch, stale wheels, a moving yaw break, clock regression, session or source change, a cadence fence, an adapter or journal fault, or loss of tracker eligibility can end it earlier. Additional propagated uncertainty above 60° closes the hold. The worker also closes it at 1,000 m of wheel distance or 900 s from the first moving wheel, including later stops. The adapter expires the last bearing lease before the 900 s boundary. The distance gate uses the latest worker observation. A send already selected can finish. The normal wheel-speed and packet-pairing checks still apply.

The existing `g3_send` end records `fix/first_fix`, `cap/garage_1km` or `cap/garage_900s` in `reason/why`. The FIX end has `by=fix` when movement is already latched. If POSITION is processed first and the next MODEL tick delivers an earlier moving wheel, that tick records `by=tick` and closes the window before publishing another bearing. A first FIX received while still parked keeps ordinary FIX handling. Both caps have `by=tick`. In `g3_store`, the existing departure-mark result (`mark=1`) gains `trigger` equal to `distance`, `turn` or `both`, and signed `turn_deg` since the parking reference rounded to 0.1°, or null if unavailable. The predicates use the unrounded values at the write request. The mark still invalidates the stored heading. The analyzer lists every successful mark under its boot in `departure_marks`, with sequence, monotonic time, boot distance and the diagnostic fields when present. A later S write updates `last_write` and keeps this history. In replay, 150 marks remained 150. The maximum mark grew from 257 to 295 bytes including newline. The largest send-window row occupied 209 bytes.

On INSTALL boot 84 the ten-second wheel digest averaged 0.201 km/h and peaked at 1.92 km/h, about 0.56 m over the full interval. The recorded mark fell inside that interval and reported `m_b=0.1`. The old row lacks the trigger and turn delta. The retained inputs do not reproduce that mark in replay. Boot 85's restore journal identifies the incoming M record. Reconstructing that record from the journal reproduced `moving_at_end` in both builds.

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

Boot 73 failed the previous-boot check. Boot 74 ended on reverse at 113.5 m. Boot 76's stored 81.5° exceeded the 60° admission limit. Boots 78 and 80 handed off at the classified FIX at 423.6 and 650.1 m. Boot 81 already had FIX at its first LOCATION. Boots 79, 82, 83 and 84 waited for the reverse latch in replay. Boot 85's journal counted 173 actual stock-bearing wheel overlays. The replay generated 172. The table uses replay counts throughout.

Both versions sent the same 25 parked carries on boot 78 and 13 on boot 80. A ten-second duplicate of boot 80's recorded standstill preserved all 24 parked carries. On that delayed replay the window error was 15.9 / 135.1° → 15.8 / 16.1°, carries 142 → 204, flips 7 → 0 and zero wrong carries. The zero-delay control reproduced original packets and send decisions. On the two recorded drives the hold improved 52 packets and worsened 9 on boot 78, and improved 60 and worsened 2 on boot 80. Using three qualifying *paired LOCATION* courses as an independent reference gives 55 better and 6 worse on boot 78, and 55 better and 7 worse on boot 80.

A second way to count harm is to ask whether stock was closer on the same packet, even when the carried error was small. On boot 74 that happened on 9 carries in both versions, last at 113.5 m. On boot 78 it rose from 3 to 12, last at 7.2 → 250.7 m. On boot 80 it rose from 1 to 3, last at 6.1 → 246.3 m.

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
