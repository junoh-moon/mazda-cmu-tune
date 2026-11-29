# BETA 재생 하네스(T6) — 2026-10-05

[설계](ASSIST_BETA_DESIGN_2026-10-05.md)의 T6이다. `tools/replay_beta.cpp`(`make test-replay-beta`)는 차량 journal 형식의 디렉터리를 읽어
**제품 코드 경로**를 그대로 돌린다: `motion_batch` → `navigation::Pipeline`(MODEL+BETA 코어, `init_model(...,true,true,true)`+`enable_beta`),
50 ms 작업자 틱 → `Pipeline::drain` + `runtime::BetaController`(`map_model_publication`, `publish_snapshot`),
POSITION/LOCATION → `adapter::position_enter`/`send_vehicle_data`/`position_leave`. 런타임 접착부(`beta_provenance`, 송신 storage 카운터, hold 이벤트)는 `runtime.cpp`와 같은 inline 함수를 쓴다.

작성한(가짜) 부분: OEM send(항상 0 반환, 48바이트 기록), 시계, 1스레드 순서(관측은 다음 틱에 pop), ModelSession/ModelBus 울타리(항상 통과), LDS 연관(없음).
위치 입력은 어댑터 `position`/`send` 행이 있으면 그것을, 없으면 같은 boot의 collector `position_poll` 행을 쓴다(원본 48바이트는 poll 값으로 합성, 패딩은 고정 패턴).
`shadow_input_reset` 행은 런타임처럼 source epoch를 올려 파이프라인을 reset한다.

## 모드

- **의사 단절**: `--t0`/`--sweep FROM:TO:STEP`과 `--durations`(기본 10,20,30,45,60 s). T0부터 D초 동안 기록된 콜백을 막고 `--cadence-ms`(기본 1000) 간격으로 mode 0 콜백(마지막 fix 동결, 정확도 지움, 99/99)을 보낸다.
  각 창은 T0 시점의 재생 상태를 `fork()`로 복사해 독립 실행하므로 창끼리 상태가 섞이지 않고, 제품 경로의 크래시는 창 실패로 보고된다. 치환된 LOCATION을 같은 시각의 기록 GPS(수신 시각 보간, `--truth-lag-ms`로 이동)와 비교한다.
- **실제 단절**: 기록에 mode 0이 있으면 기록대로 재생한다(`--real-only`는 의사 창 없이 이것만).

출력(JSON `--report`, 송신별 CSV `--csv`, BetaController 행 `--journal`): 송신별 선택·사유, 위치 오차, 휠 속도 대비 속도 오차, GPS 코스 대비 방위 오차(GPS 15 km/h 이상), 보고 정확도 적중률, 최장 ENGAGED, 이탈 사유별 수, 미치환 창의 사유.
`--check`는 다음에서 실패한다: 분류별 허용 밖 변경(LOST 외 위치 치환 포함), 정확도 >40 m 또는 ≤0, 허용 필드(8–16, 20–23, 32, 36–40, 44–47) 밖 바이트 변경, (의사) GPS 복귀 뒤 치환, OEM send 계약(1회 호출·반환·선택) 위반, 창 크래시, 비교 GPS가 있는 치환의 적중률 <0.95.
`--self-test-corrupt payload|accuracy|mode`는 판정기 자체 시험용이다.

## 송신 시점 분류(shadow.5 반영)

[결정 갱신](BETA_DECISIONS_2026-10-05.md) 1절의 분류를 원본 mode와 utc_s로 송신마다 매긴다: LOST(mode 0), NO_FIX(mode 1/2, utc_s 0: 부팅 후 fix 없음, 저장값), FIX(mode 1/2, utc_s>0), OTHER.
판정기는 제품이 지금 구현한 것과 무관하게 분류별 허용 변경을 검사한다: LOST는 BETA 치환 필드, NO_FIX는 속도(32–39)만(예정된 속도 덮어쓰기; 휠 속도와 max(0.5 m/s, 5%) 이내), FIX와 OTHER는 변경 없음.
보고서는 기록 송신의 분류별 송신·속도만 변경·치환 수, NO_FIX 속도 오차, `beta_state` 전이 목록, 주행 중 후진 래치 유효 시간(`reverse_latch`)을 낸다.
`--position-source poll`은 AA 세션 밖(분리 뒤 첫 fix 등)도 collector poll로 재생하고, `--poll-hdop`은 HDOP가 없는 poll의 가정값(더 엄격한 앵커 게이트가 읽는다)을 명시한다. trace가 여러 boot를 담으면 기본은 trace.0의 boot이다.

## CI 증거(합성 자료만)

`tests/replay/test_replay_beta.py`가 NO_FIX 시작(30초, 저장 fix)·직선·가감속·90° 곡선·25초 터널(감속, mode 0)·GPS 복귀를 프로그램으로 생성한다(개인 자료 없음). 5개 시험: 의사 단절 sweep `--check` 통과(적중률 ≥0.95, p90 오차 <10 m, 휠 대비 속도 오차 <0.6 m/s, 방위 p90 <3°, 첫 치환은 단절 1초 뒤),
실제 터널에서 치환 속도가 감속을 따르고 복귀 뒤 원본만 송신, GPS 3초 이동 시 적중률 실패 검출, 손상된 페이로드·정확도·mode 검출, 유효 GPS 없는 창 건너뜀.

## 비공개 주행 재생(선택)

합성 시험까지 실행하려면 `MX5DR_TRIP_DIR=<logs 디렉터리> make test-replay-beta`를
사용하십시오. 비공개 재생만 실행하려면 같은 환경 변수로 `make test-replay-trip`을
실행하십시오. `MX5DR_TRIP_SWEEP=FROM:TO:STEP`으로 단절 시작 구간을 지정하며
기본값은 전체 주행을 2초 간격으로 훑습니다.

같은 주행을 두 번 재생합니다. 의사 단절 중 치환한 위치에서 같은 수신
시각의 기록 GPS까지 거리가 비교 반경 이내인 비율을 적중률로 계산합니다.

- **25 m tunnel cap off, 40 m ceiling in force**는 25 m 터널 상한을
  끈 상태에서 실제 LOCATION에 기록하는 반경을 사용합니다. 40 m 상한과
  정차 규칙을 적용합니다. 이 적중률이 0.950 이상이어야 합니다. 반경에
  상한이 있으므로 위치 오차가 커지면 적중률이 떨어집니다.
- **Shipped (25 m tunnel cap)**은 배포판이 LOCATION에 기록하는 반경을
  사용합니다. 앱이 위치를 받아들이도록 반경을 25 m 이하로 줄이므로 같은
  위치 오차에서도 적중률이 낮아집니다. 이 적중률은 참고용입니다.
- **Estimator pre-cap budget**은 추정기가 LOCATION에 반경을 기록하기 전에
  계산한 오차 예산을 사용합니다. 반경의 최솟값, 중앙값, 최댓값을 함께
  표시합니다. 반경을 크게 잡기만 해도 적중률이 올라가므로 참고용입니다.

두 실행 모두 `--check`로 송신 페이로드를 검사하고 비교 GPS가 있는
위치 치환을 한 건 이상 요구합니다. 두 실행의 `--strict-journal` 옵션은
읽기 오류, 줄 끝이나 닫는 괄호가 빠진 JSONL 레코드, 손상되거나 잘린
RAW gzip 멤버를 발견하면 채점 전에 실패합니다. 일반 재생은 전원 차단으로
마지막 줄이 잘린 저널에서도 이전 기록을 읽을 수 있습니다.

2026-11-29에 v1.6.8 기반으로 Trip 2를 기본 구간에서 재생했습니다.
세 수치는 같은 치환 38,244건에서 각각 **0.992**, **0.905**, **1.000**이었습니다.
추정기 반경의 최솟값, 중앙값, 최댓값은 각각 **20.423 m**, **50.811 m**,
**636.462 m**였습니다.

배포판 결과는 `build/replay_beta_trip.json`과 `.csv`에 저장합니다.
40 m 상한 결과는 `build/replay_beta_trip_40m_ceiling.json`과 `.csv`에 저장합니다.
이 JSON의 `pre_cap_budget`에는 비교 건수, 적중률, 반경 통계가 들어갑니다.
보고서와 주행 자료는 비공개로 보관하십시오.

## 한계

GPS는 참값이 아니고 수신 시각은 fix 시각이 아니다. 작업자 스레드 경쟁, 큐 포화, journal 실패, 실제 OEM 송신 주기, 세션 훅, libpatch 공존, ARM 빌드는 재현하지 않는다.
합성·재생 통과는 차량·폰·DHU 증거가 아니며 live ASSIST나 차량 시험을 승인하지 않는다.
