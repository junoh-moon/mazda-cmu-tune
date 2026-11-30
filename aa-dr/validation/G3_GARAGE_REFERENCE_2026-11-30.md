# G3 park reference after wheel rejection, 2026-11-30

Replayed against local master `b34d2a00`. The existing WHEEL decision still
protects the BETA position and speed. The four approach fixes around
451.507–454.555 s reported 21–23 km/h with wheels at 10.37–14.60 km/h.
Their courses differed from the gyro projection by −3.82°, −3.57°,
−21.09° and −77.62°. G3 used the later accepted course at 461.565 s,
7.010 s after the last rejection. GPS read 29.00 km/h, the wheels 27.19 km/h,
the displacement difference was 1.70°, and the peak yaw in the preceding
fix interval was 0.041 rad/s. A current manual gear 2 notification supplied
the forward evidence. The initial budget was 14.15°. The gyro carried it
through 156.12 moving seconds and 1142.5° of absolute rotation to the stop.

## Choosing the limits

The following counts are eligibility before selection against the current
park budget. Each row changes one limit and keeps the other three at their
chosen values. Nine replayable boots supplied eligible fixes at the chosen
limits. These are sensitivity checks on the recorded drives.

| Limit | Tighter or lower | Chosen | Wider or higher |
|---|---:|---:|---:|
| Time since WHEEL | 8 s: 104 | 10 s: 139 | 12 s: 167 |
| Minimum speed of each source | 14 km/h: 139 | 15 km/h: 139 | 16 km/h: 137 |
| Speed difference | 3 km/h: 118 | 4 km/h: 139 | 5 km/h: 142 |
| Course to displacement | 7°: 137 | 8°: 139 | 9°: 141 |

- **10 s.** A 7 s interval misses the selected boot 78 fix by 0.010 s.
  A limit of 8 s keeps it and 9 s gives 121 eligible fixes. Ten seconds
  leaves about 3 s for receiver cadence variation and the clean pair and
  chord to form. Twelve seconds admits 28 more fixes farther from the
  rejection. Boot 78 already has a later near-boundary comparison at
  10.007 s. The 7 s control selected an earlier fix and stored
  100.92° ±57.60°. The 8, 9, 11 and 12 s controls matched the chosen
  values for boots 55, 78 and 87.
- **15 km/h.** This matches the existing BETA previous-fix speed floor.
  At 1 Hz it gives about 4.17 m of travel against the 3 m chord minimum.
  At 14 km/h the margin falls to 0.89 m and the speed-dependent part of
  the course budget grows. The 14 and 16 km/h controls retain the chosen
  boot 78 fix.
- **4 km/h.** This is BETA's existing instantaneous wheel/course agreement
  limit. A receiver-lag speed can pass the wider historical wheel band.
  A 5 km/h disagreement still fails park admission, even if BETA accepts
  the FIX. The 3 km/h limit removes 21 eligible fixes and retains the
  chosen boot 78 fix.
- **8°.** This is the existing base tolerance for corroborating GPS course
  change with yaw. Here it bounds disagreement with displacement directly
  and is charged to the reference budget. The 7° and 9° controls both keep
  the chosen boot 78 fix. The synthetic 9° case checks the refusal.
- **Quiet yaw.** Every closed window from the previous fix through the
  gyro frontier is within the existing 0.05 rad/s quiet limit. In boot 78,
  one earlier fix at 446.489 s had a quiet signed mean (0.018 rad/s) and
  a peak of 0.180 rad/s. The signed-mean test alone would admit that yaw.
- **Budget.** Use the slower of the two speeds in the existing BETA course
  error formula. Keep a 10° floor for a single receiver course. Add the
  measured course-to-displacement difference and the gyro turn from the
  fix to the closed yaw frontier. G3 then applies its existing time,
  rotation and rail terms.

## Chained replay

Replayed 85 boots in 48 groups, with 37 links between consecutive boots.
Each group used the captured or reconstructed initial store and the real
INSTALL standing predicate where applicable. Historical stock gear rows
were reconstructed from the recorded callback or getter, under one assumed
owner per attached recording. Boot 87 includes the observed SAVE LOGS
collector close. Replays supply their own tick and store schedule. GPS and
gyro yield proxies for the heading error.

| Boot | Master | Candidate | Pre-FIX heading sends | INSTALL |
|---:|---|---|---:|---|
| 78 | 114.24° ±90.17° | 100.70° ±57.58° | 151 → 151 | — |
| 79 | 114.24° ±90.17° | 100.70° ±57.58° | 0 → 0 | Keep |
| 80 | 38.66° ±13.63° | 38.66° ±13.63° | 0 → 193 | — |
| 87 | 282.81° ±70.34° | 282.81° ±70.34° | 0 → 0 | — |

Exactly 193 of 51,243 LOCATION packets changed, all on boot 80 and all
at byte offsets 44–47. With historically seeded individual replays, all
51,243 were identical. That comparison supplies boot 80 with the historical
incoming park record and answers the same-input question.

The independent outdoor proxy uses the first post-FIX GPS displacement chord
of at least 60 m with a proxy budget at most 15° before inverse gyro transport.
The three-course comparison uses three clean outdoor courses. At boot 80 the
193 affected packets had a median error of 16.09° against the chord and
16.01° against the three courses. The stock medians were 126.36° and
126.27°. The two projections back to the park were 116.80° and 116.72°,
with proxy allowances of 59.85° and 53.92°. The candidate park error was
16.10° against the former, within its 57.58° budget. The same projection
gives master a 2.56° error for the park orientation. Its 90.17° stored
budget prevents those bearings from being sent at all.

| Park boot | Master proxy error | Candidate proxy error | Candidate budget |
|---:|---:|---:|---:|
| 55 | 12.45° | 23.21° | 57.20° |
| 78 | 12.96° | 0.58° | 57.58° |

Twelve newly written headings had a usable park-side proxy. Zero
exceeded their budgets. Boot 55's later
reference improved the stored budget by 1.76° because the gyro transport
fell from 202.8 s and 1251.4° absolute rotation to 134.03 s and 1026.9°.
The initial budget grew from 7.2° to 19.0°. The resulting heading moved
10.76° farther from the 284.29° park-side proxy. This is a worse measured
heading, within the budget. Boot 56 has no recorded departure to grade.
Boot 79 inherits boot 78's record, so the boot 78 grade applies to both.

Boot 87 kept the original gear-confirmed reference at 2882.242 s.
Its initial 5.4° budget grew through 259.59 moving seconds and 1537.2°
of absolute rotation. The final 70.34° remains 10.34° above the startup
limit. There is no captured next departure for that record.

## Replay identity and synthetic refusal cases

`--garage-reference off` reproduced all master LOCATION bytes, send decisions,
anchors, G3 rows, final stores and tokens when both binaries used the same
fixed clock for store timing. The direct comparison used all 85 individually
seeded boots and the 11-boot recent sequence. The 48 chained groups also
matched with the switch off for packets, send decisions, records and tokens.
Normal replay measures store timing with the host clock.

The synthetic chain uses 16 WHEEL rejections, a later accepted course, a park,
a standing INSTALL, and a no-FIX departure. It exercises the same recorded
gear codes, wheel cadence and GPS admission as the private replay. The recovery
has controls for no forward notification, a cached reply alone, a later
neutral gear, 5 km/h instantaneous disagreement, a 9° displacement
disagreement, nonquiet yaw, a wheel gap and a gyro hole. On the next boot it
checks rejection of an M record, the wrong previous-boot token, an ended
observation and a 60.01° budget.

## Single-guard mutations

Each mutation ran in a separate build of the MacBook pod snapshot. The
production build passed the assertions below.

| Guard removed or loosened | Assertion that detected it |
|---|---|
| Prior WHEEL required | Guard 1 admitted a reference without a rejection |
| 10 s window | Guard 2 admitted an expired reference |
| 15 km/h floor | Guard 3 admitted a 14 km/h reference |
| Displacement required | Guard 4 admitted a reference without a chord |
| 4 km/h difference | Guard 5 admitted 5 km/h disagreement |
| Forward notification | Cached reply produced 82 sends |
| Forward gear value | Neutral produced 82 sends |
| Gear receipt before the fix | A notification after the fix created a reference |
| Fresh wheel at the fix | A stale G3 wheel sample created a reference |
| Quiet closed yaw windows | Oscillating yaw produced 82 sends |
| 8° displacement agreement | Guard 6 admitted 9° disagreement |
| Strictly smaller budget | Stored 201° instead of 200° |
| Overlapping bounds | Stored 260° instead of 200° |
| Wheel continuity | Wheel hole produced 82 sends |
| Yaw continuity | Gyro hole after reverse produced 82 sends |
| Compare with the selected reference | Stored 220° instead of 195° |
| Refuse M | Reported `no_heading`, expected `moving_at_end` |
| Previous-boot token | Wrong-token refusal failed |
| 60° stored budget | The over-budget switch-off chain produced 82 sends |

## Final store state and LOCATION comparison

S and M include inherited records where no new record landed. Angles and
budgets are degrees. U labels identify separate unnumbered captures.

| Boot | Master | Candidate | LOCATION | Changed |
|---:|---|---|---:|---:|
| 2 | S254 162.44 ±69.37 | S254 162.44 ±69.37 | 54 | 0 |
| 7 | S254 162.44 ±69.37 | S254 162.44 ±69.37 | 2,033 | 0 |
| 11 | S1 — | S1 — | 342 | 0 |
| 13 | S31 51.05 ±180.00 | S31 51.05 ±180.00 | 206 | 0 |
| 14 | S31 51.05 ±180.00 | S31 51.05 ±180.00 | 199 | 0 |
| 15 | S31 51.05 ±180.00 | S31 51.05 ±180.00 | 67 | 0 |
| 16 | S36 — | S36 — | 447 | 0 |
| 17 | S37 — | S37 — | 1,269 | 0 |
| 18 | S38 — | S38 — | 86 | 0 |
| 19 | S40 — | S40 — | 84 | 0 |
| 20 | S41 — | S41 — | 86 | 0 |
| 22 | S78 233.10 ±12.40 | S78 233.10 ±12.40 | 354 | 0 |
| 23 | S80 — | S80 — | 86 | 0 |
| 24 | S81 — | S81 — | 142 | 0 |
| 25 | S85 — | S85 — | 1,099 | 0 |
| 26 | S85 — | S85 — | 278 | 0 |
| 27 | S85 — | S85 — | 332 | 0 |
| 29 | S119 277.79 ±113.89 | S119 277.79 ±113.89 | 521 | 0 |
| 30 | S122 — | S122 — | 214 | 0 |
| 31 | S126 — | S126 — | 1,856 | 0 |
| 45 | S244 — | S244 — | 86 | 0 |
| 46 | S247 — | S247 — | 1,879 | 0 |
| 48 | M361 — | M361 — | 90 | 0 |
| 50 | S377 — | S377 — | 327 | 0 |
| 51 | S377 — | S377 — | 261 | 0 |
| 52 | S378 — | S378 — | 280 | 0 |
| 53 | S378 — | S378 — | 334 | 0 |
| 54 | S380 — | S380 — | 51 | 0 |
| 55 | S407 271.84 ±58.96 | S407 261.08 ±57.20 | 1,900 | 0 |
| 58 | S456 271.84 ±58.96 | S456 271.84 ±58.96 | 470 | 0 |
| 61 | S456 271.84 ±58.96 | S456 271.84 ±58.96 | 1,009 | 0 |
| 64 | S456 271.84 ±58.96 | S456 271.84 ±58.96 | 204 | 0 |
| 65 | S544 257.12 ±41.09 | S544 257.12 ±41.09 | 5,176 | 0 |
| 67 | S545 256.84 ±41.08 | S545 256.84 ±41.08 | 295 | 0 |
| 68 | S553 257.42 ±37.26 | S553 257.42 ±37.26 | 646 | 0 |
| 70 | S553 257.42 ±37.26 | S553 257.42 ±37.26 | 225 | 0 |
| 71 | S553 257.42 ±37.26 | S553 257.42 ±37.26 | 331 | 0 |
| 72 | S553 257.42 ±37.26 | S553 257.42 ±37.26 | 67 | 0 |
| 73 | S598 78.12 ±40.81 | S598 78.12 ±40.81 | 3,636 | 0 |
| 74 | S629 43.42 ±81.54 | S629 43.42 ±81.54 | 1,398 | 0 |
| 76 | S661 84.27 ±51.80 | S661 84.27 ±51.80 | 1,555 | 0 |
| 77 | S661 84.27 ±51.80 | S661 84.27 ±51.80 | 199 | 0 |
| 78 | S666 114.24 ±90.17 | S666 100.70 ±57.58 | 611 | 0 |
| 79 | S666 114.24 ±90.17 | S666 100.70 ±57.58 | 59 | 0 |
| 80 | S703 38.66 ±13.63 | S703 38.66 ±13.63 | 2,206 | 193 |
| 81 | S730 250.03 ±59.94 | S730 250.03 ±59.94 | 2,024 | 0 |
| 82 | S730 250.03 ±59.94 | S730 250.03 ±59.94 | 32 | 0 |
| 83 | S730 250.03 ±59.94 | S730 250.03 ±59.94 | 221 | 0 |
| 84 | S730 250.03 ±59.94 | S730 250.03 ±59.94 | 35 | 0 |
| 85 | S758 170.24 ±26.25 | S758 170.24 ±26.25 | 3,164 | 0 |
| 86 | M759 — | M759 — | 38 | 0 |
| 87 | S782 282.81 ±70.34 | S782 282.81 ±70.34 | 3,146 | 0 |
| U1 | S553 257.42 ±37.26 | S553 257.42 ±37.26 | 72 | 0 |
| U2 | M10 — | M10 — | 1,028 | 0 |
| U3 | S127 — | S127 — | 435 | 0 |
| U4 | S2 — | S2 — | 31 | 0 |
| U5 | S456 271.84 ±58.96 | S456 271.84 ±58.96 | 132 | 0 |
| U6 | - | - | 30 | 0 |
| U7 | S456 271.84 ±58.96 | S456 271.84 ±58.96 | 134 | 0 |
| U8 | S545 256.84 ±41.08 | S545 256.84 ±41.08 | 193 | 0 |
| U9 | S2 — | S2 — | 321 | 0 |
| U10 | S14 202.72 ±9.72 | S14 202.72 ±9.72 | 168 | 0 |
| U11 | S456 271.84 ±58.96 | S456 271.84 ±58.96 | 84 | 0 |
| U12 | S154 0.32 ±25.95 | S154 0.32 ±25.95 | 578 | 0 |
| U13 | S629 43.40 ±81.50 | S629 43.40 ±81.50 | 119 | 0 |
| U14 | S147 158.40 ±11.30 | S147 158.40 ±11.30 | 474 | 0 |
| U15 | S5 — | S5 — | 646 | 0 |
| U16 | S1 — | S1 — | 332 | 0 |
| U17 | S119 277.79 ±113.89 | S119 277.79 ±113.89 | 106 | 0 |
| U18 | S162 357.21 ±61.86 | S162 357.21 ±61.86 | 464 | 0 |
| U19 | - | - | 71 | 0 |
| U20 | S10 209.46 ±30.24 | S10 209.46 ±30.24 | 348 | 0 |
| U21 | - | - | 523 | 0 |
| U22 | S202 — | S202 — | 769 | 0 |
| U23 | S112 5.48 ±24.92 | S112 5.48 ±24.92 | 588 | 0 |
| U24 | M104 — | M104 — | 356 | 0 |
| U25 | S456 271.84 ±58.96 | S456 271.84 ±58.96 | 117 | 0 |
| U26 | S456 271.84 ±58.96 | S456 271.84 ±58.96 | 125 | 0 |
| U27 | S78 233.10 ±12.40 | S78 233.10 ±12.40 | 73 | 0 |
| U28 | S2 — | S2 — | 228 | 0 |
| U29 | S456 271.84 ±58.96 | S456 271.84 ±58.96 | 79 | 0 |
| U30 | - | - | 79 | 0 |
| U31 | M101 — | M101 — | 307 | 0 |
| U32 | S165 — | S165 — | 449 | 0 |
| U33 | S360 337.60 ±12.70 | S360 337.60 ±12.70 | 74 | 0 |
