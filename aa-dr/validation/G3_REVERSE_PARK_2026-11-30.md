# G3 reverse parking, 2026-11-30

The same historical inputs and incoming store were replayed with master
`e6007dd7` and the candidate. Both used the real motion/session fences, the
same tunnel map and the recorded or reconstructed incoming record. The only
extra input was the timestamped stock manual-gear callback or cached getter
where the boot had one. Historical OEM callbacks are a reconstruction under
one assumed service-owner generation. The old journal did not record D-Bus
owner boundaries. Boots without callbacks cannot certify a forward gear.

All 85 replayable boots produced identical 48-byte LOCATION payloads at every
timestamp (including byte presence, choice and count). Of 112 catalogued
identities, 15 lacked a trace and 12 lacked position input. The earlier census
counted 113 identities. This comparison covers the 112 in the replay manifest.

| Packets | Moving wheel estimate | Zero wheel estimate | Unknown | Changed |
|---:|---:|---:|---:|---:|
| 51,243 | 30,090 | 21,153 | 0 | 0 |

Boot 85 stored 170.24° ±26.25° on both binaries. The archived car record
rounds to 170.3° ±26.3°. Boot 87 wrote a heading-only S at the first stop,
then M after moving, then its final heading-only S. The extra M accounts for
the sequence difference. Its final 70.34° budget exceeds the 60° startup
limit. There is no captured departure after boot 87.

The boot 87 reference was taken at 2882.242 s. Gear 4 was last confirmed at
2871.499 s. The reference was 158.0° ±5.4°. Through the last stop the integral
covered 259.59 moving seconds, +1204.8° net rotation, 1537.2° absolute rotation,
0° saturation allowance and 0 gaps. The last wheel sample was at 3168.996 s.

The synthetic two-boot reverse park produced 82 pre-FIX heading sends. Each
of the following produced 0: a moved record, a wrong token, a 60.01° budget,
cached forward alone, a missing gyro interval during a turn, an owner change
during the turn, and an observation-ended token. A physical turn with every
observer powered off leaves the same replay inputs as a stationary park.

At first admission, boot 85 measured 70.8 m and −272.6° before the session;
boot 87 measured 121.3 m and −32.1°. Both had 0 incomplete moving gyro
intervals in the supplied stream. These measurements did not move the start
position. In the reviewed build boot 87 used 192 LOCATION decision rows
(9,768 uncompressed bytes). Ending the rows with the send decision leaves
one row (51 bytes), 139 reconstructed gear rows (9,398 bytes) and two
first-sensor rows (156 bytes).

## SAVE LOGS and journal budget

Boot 87's collector ended at 3221.94 s, before the capture stop at 3222.63 s.
Replaying that loss at its observed time replaced S784 with heading-free
S785 on the original branch. The corrected worker keeps S784 with the same
heading and budget. The synthetic two-boot case keeps all 82 pre-FIX sends
after a collector close at the park. Capture stop accepts the wheel watch in
either order. A wheel gap during motion still invalidates the proof.

Across the same 85 boots, incremental uncompressed bytes for new rows and
fields were as follows. Each new row includes its newline. A field inside
a new row is counted once. Percentiles use linear interpolation.

| Build | Min | P25 | Median | P75 | P95 | Max |
|---|---:|---:|---:|---:|---:|---:|
| Before the fix | 0 | 0 | 3,718 | 11,515 | 32,786 | 102,100 |
| After the fix | 0 | 0 | 227 | 2,463 | 12,193 | 20,435 |

Boot 46 supplied the original maximum. Its 1,879 LOCATION rows took
101,865 bytes. The two raw rows, one admission row and extra start field
took the remaining 235 bytes. It now logs 31 LOCATION rows and adds
1,652 bytes in total. The new maximum is boot 80. Boot 87 went from
20,188 to 10,471 bytes. These replays reconstruct gear observations and
do not include the optional live attach timestamp.

The gyro rail allowance remains 12°/s of moving rail time (1.2° per
100 ms), with clipping at about −77.2°/s and +77.3°/s. Of 61 raw rail
windows, 18 had a fresh moving wheel. None fell within the 79 recorded
reverse intervals (reverse lamp on or gear 14, 39 of 85 boots). This is
limited to recorded direction evidence. In a synthetic reverse turn a rail
sample substituted for a true 16°/s rate gave a 6.15° heading error.
The existing allowance does not cover that increment. A single-sample
allowance of at least 6.15° would cover this example. It is not a measured
bound for a genuine clipped turn.

## Consecutive boots

The initial seed was supplied once at boot 77. The private store, token and
worker marker then passed through all eleven replays. The tool ran the
product standing-upgrade predicate at the end of boots 77, 79, 82, 84 and
86. INSTALL timing and motion outside the recordings remain unknown.
All outgoing LOCATION bytes also match in this series. Sequence numbers can
differ from individually seeded runs.

| Boot | Branch outgoing record | Heading ° | Budget ° | Pre-FIX garage sends |
|---:|---|---:|---:|---:|
| 77 | S661 | 84.3 | 51.8 | 0 |
| 78 | S666 | 114.24 | 90.17 | 151 |
| 79 | S666 | 114.24 | 90.17 | 0 |
| 80 | S703 | 38.66 | 13.63 | 0 |
| 81 | S730 | 250.03 | 59.94 | 0 |
| 82 | S730 | 250.03 | 59.94 | 0 |
| 83 | S730 | 250.03 | 59.94 | 0 |
| 84 | S730 | 250.03 | 59.94 | 0 |
| 85 | S758 | 170.24 | 26.25 | 0 |
| 86 | M759 | — | — | 20 |
| 87 | S782 | 282.81 | 70.34 | 0 |

Boot 78 on the installed v1.6.5 wrote S668 at 100.75° ±54.89°. Q18s replayed
that version at 100.76° ±54.89° (one sequence lower). In master, the wheel
speed check rejects four GPS fixes between 451.507 and 454.555 s. The park
reference starts at ±47.53° and the final record is 114.24° ±90.17° on both
binaries here. Boot 80 consequently refuses the generated record. Passing
the car's archived S668 directly to 80 answers a different question.

## Per-boot comparison

S and M are the final disk state, including any inherited record when the
boot wrote nothing. Angles and budgets are degrees. A dash after a sequence
means no heading. U labels identify separate unnumbered captures.

| Boot | Master record | Candidate record | LOCATION | Changed |
|---:|---|---|---:|---:|
| 2 | S254 162.44 ±69.37 | S254 162.44 ±69.37 | 54 | 0 |
| 7 | S254 162.44 ±69.37 | S254 162.44 ±69.37 | 2033 | 0 |
| 11 | S1 — | S1 — | 342 | 0 |
| 13 | S31 51.05 ±180.00 | S31 51.05 ±180.00 | 206 | 0 |
| 14 | S31 51.05 ±180.00 | S31 51.05 ±180.00 | 199 | 0 |
| 15 | S31 51.05 ±180.00 | S31 51.05 ±180.00 | 67 | 0 |
| 16 | S34 — | S34 — | 447 | 0 |
| 17 | S34 — | S34 — | 1269 | 0 |
| 18 | S51 283.00 ±54.90 | S51 283.00 ±54.90 | 86 | 0 |
| 19 | S60 — | S60 — | 84 | 0 |
| 20 | S67 25.40 ±86.50 | S67 25.40 ±86.50 | 86 | 0 |
| 22 | S78 233.10 ±12.40 | S78 233.10 ±12.40 | 354 | 0 |
| 23 | S79 — | S79 — | 86 | 0 |
| 24 | S82 — | S82 — | 142 | 0 |
| 25 | S90 — | S90 — | 1099 | 0 |
| 26 | S119 277.79 ±113.89 | S119 277.79 ±113.89 | 278 | 0 |
| 27 | S119 277.79 ±113.89 | S119 277.79 ±113.89 | 332 | 0 |
| 29 | S119 277.79 ±113.89 | S119 277.79 ±113.89 | 521 | 0 |
| 30 | S121 — | S121 — | 214 | 0 |
| 31 | S124 — | S124 — | 1856 | 0 |
| 45 | S244 — | S244 — | 86 | 0 |
| 46 | S262 — | S262 — | 1879 | 0 |
| 48 | M361 — | M361 — | 90 | 0 |
| 50 | S377 — | S377 — | 327 | 0 |
| 51 | S400 99.93 ±53.70 | S400 99.93 ±53.70 | 261 | 0 |
| 52 | S402 — | S402 — | 280 | 0 |
| 53 | S426 147.40 ±30.00 | S426 147.40 ±30.00 | 334 | 0 |
| 54 | S429 — | S429 — | 51 | 0 |
| 55 | S456 271.84 ±58.96 | S456 271.84 ±58.96 | 1900 | 0 |
| 58 | S456 271.84 ±58.96 | S456 271.84 ±58.96 | 470 | 0 |
| 61 | S456 271.84 ±58.96 | S456 271.84 ±58.96 | 1009 | 0 |
| 64 | S456 271.84 ±58.96 | S456 271.84 ±58.96 | 204 | 0 |
| 65 | S544 257.12 ±41.09 | S544 257.12 ±41.09 | 5176 | 0 |
| 67 | S545 256.84 ±41.08 | S545 256.84 ±41.08 | 295 | 0 |
| 68 | S553 257.42 ±37.26 | S553 257.42 ±37.26 | 646 | 0 |
| 70 | S553 257.42 ±37.26 | S553 257.42 ±37.26 | 225 | 0 |
| 71 | S553 257.42 ±37.26 | S553 257.42 ±37.26 | 331 | 0 |
| 72 | S553 257.42 ±37.26 | S553 257.42 ±37.26 | 67 | 0 |
| 73 | S598 78.12 ±40.81 | S598 78.12 ±40.81 | 3636 | 0 |
| 74 | S629 43.42 ±81.54 | S629 43.42 ±81.54 | 1398 | 0 |
| 76 | S661 84.27 ±51.80 | S661 84.27 ±51.80 | 1555 | 0 |
| 77 | S661 84.30 ±51.80 | S661 84.30 ±51.80 | 199 | 0 |
| 78 | S666 114.24 ±90.17 | S666 114.24 ±90.17 | 611 | 0 |
| 79 | S668 100.75 ±54.89 | S668 100.75 ±54.89 | 59 | 0 |
| 80 | S705 38.66 ±13.63 | S705 38.66 ±13.63 | 2206 | 0 |
| 81 | S732 250.03 ±59.94 | S732 250.03 ±59.94 | 2024 | 0 |
| 82 | S732 250.04 ±59.93 | S732 250.04 ±59.93 | 32 | 0 |
| 83 | S732 250.04 ±59.93 | S732 250.04 ±59.93 | 221 | 0 |
| 84 | S732 250.04 ±59.93 | S732 250.04 ±59.93 | 35 | 0 |
| 85 | S760 170.24 ±26.25 | S760 170.24 ±26.25 | 3164 | 0 |
| 86 | M761 — | M761 — | 38 | 0 |
| 87 | S783 — | S784 282.81 ±70.34 | 3146 | 0 |
| U00 | S553 257.42 ±37.26 | S553 257.42 ±37.26 | 72 | 0 |
| U01 | M10 — | M10 — | 1028 | 0 |
| U02 | S125 113.00 ±16.00 | S125 113.00 ±16.00 | 435 | 0 |
| U03 | S2 — | S2 — | 31 | 0 |
| U04 | S456 271.84 ±58.96 | S456 271.84 ±58.96 | 132 | 0 |
| U05 | - | - | 30 | 0 |
| U06 | S456 271.84 ±58.96 | S456 271.84 ±58.96 | 134 | 0 |
| U07 | S545 256.84 ±41.08 | S545 256.84 ±41.08 | 193 | 0 |
| U08 | S2 — | S2 — | 321 | 0 |
| U09 | S13 202.72 ±10.99 | S13 202.72 ±10.99 | 168 | 0 |
| U10 | S456 271.84 ±58.96 | S456 271.84 ±58.96 | 84 | 0 |
| U11 | S151 357.50 ±62.09 | S151 357.50 ±62.09 | 578 | 0 |
| U12 | S629 43.40 ±81.50 | S629 43.40 ±81.50 | 119 | 0 |
| U13 | S147 158.40 ±11.30 | S147 158.40 ±11.30 | 474 | 0 |
| U14 | S2 — | S2 — | 646 | 0 |
| U15 | S1 — | S1 — | 332 | 0 |
| U16 | S119 277.79 ±113.89 | S119 277.79 ±113.89 | 106 | 0 |
| U17 | S162 357.21 ±61.86 | S162 357.21 ±61.86 | 464 | 0 |
| U18 | - | - | 71 | 0 |
| U19 | S10 209.46 ±30.24 | S10 209.46 ±30.24 | 348 | 0 |
| U20 | - | - | 523 | 0 |
| U21 | S199 — | S199 — | 769 | 0 |
| U22 | S109 5.47 ±55.73 | S109 5.47 ±55.73 | 588 | 0 |
| U23 | S102 309.61 ±86.57 | S102 309.61 ±86.57 | 356 | 0 |
| U24 | S456 271.84 ±58.96 | S456 271.84 ±58.96 | 117 | 0 |
| U25 | S456 271.84 ±58.96 | S456 271.84 ±58.96 | 125 | 0 |
| U26 | S78 233.10 ±12.40 | S78 233.10 ±12.40 | 73 | 0 |
| U27 | S2 — | S2 — | 228 | 0 |
| U28 | S456 271.84 ±58.96 | S456 271.84 ±58.96 | 79 | 0 |
| U29 | - | - | 79 | 0 |
| U30 | S100 249.80 ±10.80 | S100 249.80 ±10.80 | 307 | 0 |
| U31 | S164 — | S164 — | 449 | 0 |
| U32 | S360 337.60 ±12.70 | S360 337.60 ±12.70 | 74 | 0 |
