# mazda-aa-dr

> Android Auto dead reckoning for first-generation Mazda Connect (NA 74.00.324A, 2019 MX-5 ND2): while the stock GPS is lost in tunnels or garages, it sends position, speed and heading estimates from the car's wheel and yaw sensors to Android Auto when its replacement conditions are met; the effect on the phone's map is not yet proven on the road.
> AA DR ships in the [cmu suite release](https://github.com/junoh-moon/mazda-cmu-tune/releases/latest). See [feature verification](docs/STATUS_KO.md).
> The documentation is in Korean. License: MIT, with the exceptions in the root [README](../README.md#라이선스).

**AA = Android Auto, DR = Dead Reckoning(추측항법).** 2019 MX-5 ND2의 1세대 Mazda Connect **NA 74.00.324A**에서 순정이 GPS를 잃은 동안(터널·지하) 차량 센서로 계산한 위치·속도를 Android Auto에 보냅니다.

2026-11-05부터 이 프로젝트는 [mazda-cmu-tune](https://github.com/junoh-moon/mazda-cmu-tune) 저장소의 `aa-dr/` 폴더에 히스토리째 들어 있습니다. 별도 저장소 시절의 태그는 `aa-dr/vX.Y.Z`이며 예전 커밋의 새 해시는 [커밋 대응표](docs/MONOREPO_COMMIT_MAP.txt)에서 찾습니다.

## 지금의 제품

배포된 AA DR 버전은 [통합 릴리즈 노트](https://github.com/junoh-moon/mazda-cmu-tune/releases/latest), 이 소스의 버전은 [`packaging/bundle-version`](packaging/bundle-version)에 있습니다. **터널 길안내와 지하주차장 출구 방위 문제가 해결됐다는 증거는 아직 없습니다.**

- BETA는 순정이 GPS를 잃은 동안 조건이 맞으면 차량 센서로 계산한 위치·속도·방위를 보냅니다. GPS가 정상일 때도 수신 지연 동안 이동한 거리를 반영해 좌표를 보정하거나, 낡은 속도를 바퀴 속도로 바꾸거나, 첫 연결·지하 출구에서 방위를 바꿔 보낼 수 있습니다.
- GPS가 좋은 구간에서 바퀴로 잰 거리의 보정 배율을 학습해 GPS 단절 중 추정에 씁니다. AA 음악을 일시정지한 뒤 길안내 음성이 끝나면 FM으로 넘어가는 현상도 보정합니다. 두 기능의 실차 효과는 아직 확인하지 못했습니다.
- 터널의 25 m는 앱 수용을 위한 보고 상한이며 위치 정확도 주장이 아닙니다. 지하 출구 방위 이월(메뉴 12)은 기본 켜짐입니다. 폰 블루투스 채널(이전 메뉴 11)은 1.0.25에서 제거되었고, OBD 요 영점 보정은 포함하지 않습니다.
- 기능별 검증 상태(실차 확인 / 오프라인 검증 / 미검증)와 끄는 방법은 [현재 상태](docs/STATUS_KO.md)에 있습니다.

## 쓰는 법

- 차주의 길: 통합 USB의 터치 화면([설치기 설명](../car/README.md)).
- 단독 USB 안내의 기능 설명 중 정정할 부분: 폰 블루투스 채널(이전 메뉴 11)은 제거됐으며, GPS가 정상일 때도 위치를 보정할 수 있습니다. 지하 출구 방위 이월은 기본으로 켜지며 차량 송신까지 확인했습니다. 휴대폰 화면 효과는 미확인입니다.
- 단독 AA DR USB: [터치 안내](packaging/TOUCH_START_KO.md). `CHECK`는 첫 기록을 기다리는 중에도 판정을 표시합니다. `WAIT`이면 60초 뒤 다시 점검하고, `No verdict.`이면 USB의 `touch-log.txt`를 확인하십시오.
- 터치 대화창이 뜨지 않을 때의 셸 숫자 메뉴: [USB 셸 설치 안내](packaging/USB_START_KO.md)(ZIP 안의 `SHELL_INSTALL_KO.md`), 메뉴별 결과와 문제 해결은 [셸 숫자 메뉴 참고](docs/SHELL_MENU_KO.md). `packaging/SHELL_START_KO.md`는 셸 전용 SHADOW 묶음(`--shell-only`)의 안내입니다.
- 되돌리기: 주차 중 메뉴 `4` → `5` → `2`에서 `STOCK`.

SAVE LOGS와 메뉴 3은 시작 진단이 실패해도 이미 읽은 항목과 종료 코드를 보관하며, 외부 명령의 표준 오류는 복사하지 않습니다.

**저장 요약.** 수집을 멈출 때 작업자는 `capture_end` 직전에 `save_summary` 한 행(480바이트 이하, 보통 약 250바이트)을 씁니다. 이미 가진 계수만 복사하며 파일을 다시 읽지 않습니다. `trace`는 기록 큐의 첫·마지막 순번(`first`, `last`), 아직 파일에 쓰지 않은 행 수(`queued`), 큐가 가득 차서 버린 행 수(`dropped`)입니다. 이 순번은 큐의 번호이며 파일의 각 행에는 순번이 없습니다. `raw`는 RAW 블록의 첫·마지막 순번, 쓴 블록 수(`written`), 버린 블록·행 수(`dropped`, `dropped_rows`, `pool_dropped`), 멈출 때 메모리에 남은 블록 수(`left`), 기록한 행 수(`rows`), 파일 쓰기 상태(`io`, 0이면 정상)입니다. 기록 스레드가 없으면 `trace`가, RAW 스트림이 없으면 `raw`가 null입니다. 수집기 스트림에는 순번이 없어 이 행에 넣지 않았습니다. 수집기는 자신의 `collector_stop` 행에 표본 수를 남깁니다. SAVE LOGS의 `collection.txt`에는 `save_summary.<파일 이름>=bytes=<크기>` 줄로 trace(압축된 `trace.N.jsonl.gz` 포함), 수집기, RAW 파일의 크기(최대 64개)와 `save_summary.files=<개수>`가 들어갑니다. 파일이 64개를 넘으면 개수가 많은 압축 trace와 RAW 쪽이 잘리도록 평문 trace와 수집기 파일을 먼저 적습니다. PC 분석기는 저장마다 "Anything missing in this save?" 한 줄로 판정합니다. RAW 블록 순번 1..`last`는 그 요약 행이 들어 있던 저장본(보관 파일 하나 또는 로그 폴더 하나)의 RAW 파일하고만 대조합니다. 같은 부팅의 다른 사본이나 다른 저장본의 RAW 파일은 쓰지 않습니다. 저장본에 RAW 파일이 없으면 "확인하지 못함"으로 적고 누락으로 세지 않습니다. 횟수 제한이나 기록 관문 때문에 쓰지 않은 주행 기록 행(`rec_drop`)은 저장 누락이 아니므로 판정과 따로 적습니다. 이 판정은 작업자가 큐에 넣은 뒤의 손실만 다룹니다.

## 터널 출구 기록 읽기

GPS 상실 뒤 첫 FIX 또는 NATIVE_DR에서 `exit_jump`는 돌아온 위치와 직전에 송신용으로 선택한 LOCATION을 비교합니다(빈도 제한 있음). `sent_choice`가 3이면 BETA가 DR 위치를 선택한 것입니다. `dt_ms`는 그 위치의 경과 시간(ms), `jump_m`는 돌아온 위치까지의 거리입니다. `along_m`와 `cross_m`는 송신 방위를 기준으로 전방과 우측을 양수로 표시한 변위입니다.

마지막 DR 뒤에 다른 LOCATION이 이어지면 `stock_after`에 횟수를 기록합니다. 이때 선택 필드 `dr`는 마지막 DR의 경과 시간(ms), 돌아온 위치까지의 거리(m), 전방 변위(m), 우측 변위(m) 순서입니다. 거리는 미터 단위로 반올림하며 방위가 없으면 두 방향 성분은 null입니다. 이 기록으로 비교하는 대상은 송신용으로 선택한 위치와 복귀 위치입니다. 순정 송신 함수의 성공 여부, 휴대폰에 표시된 위치, 터널 안의 실제 경로는 별도 근거가 필요합니다.

이번 GPS 상실 동안 WITHDRAWN으로 전환하고 복귀 직전까지 그 상태이면 `wd`에 첫 LOST 관측부터 전환까지의 시간(ms)과 `beta_state`의 사유를 기록합니다. 공백 뒤 첫 관측에서 GPS가 복귀하거나 DR을 한 번도 선택하지 못한 경우에도 이 필드를 기록할 수 있습니다. 한 행의 930바이트 한도 안에서 `dr`를 먼저 싣고 이어서 `wd`를 싣습니다. 같은 출구 행을 사용하므로 행이 늘지 않으며, 주행 자료 기록량 상한은 터널 지도 확인 행(아래)을 포함해 시간당 832,000바이트 미만입니다.

PC 분석기는 출구 행에 있는 선택 필드만 JSON 출구 보고서에 표시합니다. `dr`은 네 값이어야 하고, 경과 시간과 직선 거리는 정수, 전방·우측 거리는 정수 또는 null(대체 위치에 방위가 없을 때)이어야 합니다. 그 밖의 형태는 형식 오류로 처리합니다. `wd`가 있으면 정수 하나와 알려진 철회 사유 하나가 순서대로 있어야 합니다.

**터널 지도 기록.** 부팅마다 `shadow_boot`의 `tunnel_map`이 지도 파일 상태를 한 번 기록합니다. `loaded`(이때 `tunnel_chains`는 터널 수, `tunnel_min_m`은 파일에 든 가장 짧은 터널 길이(m)입니다. 파일에 길이 하한 값이 따로 없어 이 값으로 대신합니다), `off`(`tunnelmap-off` 표시 파일), `missing`(파일을 열지 못함), `invalid`(파일을 쓸 수 없음), `no_beta`(BETA 위치가 동작하지 않음) 가운데 하나입니다. GPS 상실마다 지도 확인이 한 번 이루어지면 `tunnel_map` 행 하나가 그 확인에서 이미 계산한 값을 그대로 기록합니다. `ev`는 `lock`(적용) 또는 `skip`(적용 안 함), `out`은 부팅 안의 상실 번호, `at_ms`는 상실 시작 시각, `cand`는 후보 터널 수, `why`는 적용하지 않은 이유입니다: `side`(옆 거리 15 m 초과), `portal`(입구 기준 −60..150 m 밖), `heading`(방위 차 20° 초과), `speed`(5 km/h 미만), `age`(마지막 FIX가 2 s보다 오래됨), `ambiguous`(두 터널이 모두 맞음), `no_chain`(근처에 터널 없음), `no_fix`, `input`, `frame`, 적용했으면 `match`입니다. `len`(가장 가까운 후보의 길이(m)이며 소수부는 버립니다. 499.9 m는 499입니다. 300~499 m 터널인지는 이 값으로 봅니다), `side_m`, `s_m`(입구부터의 거리), `dh`(방위 차), `kmh`, `age_ms`는 그 확인이 쓴 값이며 없으면 null입니다. 적용한 상실이 처음 풀리면 `ev`가 `release`인 행 하나가 이유(`yaw` 방위 불일치, `rev` 후진, `end` 터널 끝)와 상실 시작부터의 시간(`rel_ms`)을 기록합니다. GPS가 돌아와 적용이 끝날 때는 `release` 행이 없으므로, `release` 행이 없다고 해서 끝까지 적용 중이었다는 뜻은 아닙니다. 지도 확인은 BETA가 넘겨받은 상실에서만 이루어지므로, 확인 행이 없다고 해서 GPS 상실이 없었다는 뜻도 아닙니다. 수집 정지 직전의 상실도 정지 때 한 번 더 읽어 기록합니다. 상실 하나에 최대 두 행(행당 240바이트 이하)이고 30 s당 1행(버스트 8)으로 제한합니다. 제한이나 기록 관문이 막은 행 수는 `rec_drop`의 `map_rate`와 `tunnel_map`에 있으며, 둘 다 0이면 이 두 필드는 생략됩니다. 이 행들은 기록만 하며 지도 적용 판단과 LOCATION 송신을 바꾸지 않습니다. PC 분석기는 "Tunnel map loaded?"와 상실별 "boot N outage M ...: engaged / NOT engaged: 이유" 줄로 보여줍니다.

## 후진 주차와 다음 지하 출발

**기준 방위.** 차고 운반을 켠 BETA에서 수집기는 서비스 버스 시작 때 BCM 기어 신호를 구독하고, 서비스 소유자마다 캐시된 기어를 한 번 요청합니다. 변경 통지는 캐시 응답보다 우선하며 다음 변경이나 소유자 상실까지 유효합니다. 늦게 연결한 작업자는 마지막 관측을 원래 단조 시각과 함께 받습니다. 수동 1~6단 통지는 신선한 휠 속도가 속도를 뒷받침하고 차체 추정이 진행방향과 맞을 때 받아들인 실외 GPS 진행방향을 확인할 수 있습니다. 캐시 응답만으로는, 중립이나 후진등으로는 이 기준을 세울 수 없습니다.

BETA는 20 km/h 이상에서 조건을 통과한 연속 GPS FIX 세 번으로 전진을 추정하고, 그 뒤 10 km/h 이상에서 BETA가 받아들인 진행방향과 차체 방위의 차이가 추정 오차와 20° 중 작은 값 이내일 때 기준을 저장합니다. 전진 기어를 넣고 세 번의 고속 관측 내내 후진하지 않는다고 가정합니다(코드가 그 경우를 걸러내지는 않습니다).

휠 속도와 모순되어 거절한 FIX 뒤 10초 안에, 기존 BETA 관문과 아래 조건을 통과한 이후 FIX의 진행방향으로 주차 기준을 다시 잡을 수 있습니다. 같은 전진 통지와 신선한 휠 관측이 필요하고, 두 속도 모두 15 km/h 이상이며 차이가 4 km/h 이하여야 합니다. 요 관측이 연속적이고 조용하며 GPS 변위 방향과 진행방향의 차이가 8° 이하여야 합니다. 두 범위가 겹치고 주차 오차 예산이 복구 기준의 초기 예산보다 더 많이 줄어들 때 바꿉니다. 그 예산은 진행방향, 변위, 자이로 정렬의 불확실성을 포함합니다. [휠 속도 거절 뒤 검증](validation/G3_GARAGE_REFERENCE_2026-11-30.md)

**후진과 주차.** 첫 명시적 후진에서 BETA는 전진 가정 위치를 철회합니다. G3는 독립적으로 확인한 차체 방위를 어느 기어에서든 부호 있는 자이로 회전과 기존 오차 증가로 계속 보관할 수 있습니다. 이동 중 바퀴 또는 요의 공백, 센서 재설정, 새 기어 소유자가 생기면 그 운반은 무효입니다. 네 바퀴가 같은 정차 구간에서 0을 유지한 뒤에는 기어 소유자 변경이나 수집기 종료(SAVE LOGS)에도 주차 방위가 남습니다. 바퀴 공백, 원시 이동, 저장 뒤 바퀴 감시는 계속 적용됩니다. 주차 기록은 방위만 담을 수 있으며, 다음 출발에는 출발 표식, 직전 부팅 토큰, 저장 오차 한도 60°가 그대로 적용됩니다.

**재생.** 각 부팅에는 앞 부팅이 실제로 쓴 기록을 입력으로 넣습니다. 이 폴더에서 `python3 -I tools/replay_garage_chain.py boots.json new-private-output`을 실행합니다. `boots.json`은 연속된 정수 `number`, 전체 `boot` UUID, `trip` 디렉터리를 가진 순서 있는 JSON 목록이며, 그 부팅 끝에 BETA 업그레이드를 관측했으면 `install`을 true로 둡니다. 재생은 SAVE LOGS의 `.jsonl.gz` 보관본을 포함한 번호 붙은 trace와 수집기 순환 파일을 직접 읽습니다. 부팅 머리행이 뒤 행을 식별할 수 있도록 이웃한 순환 파일을 함께 두십시오. 읽는 압축 파일이 손상되면 오류를 보고합니다. `--journal-gz off`는 `replay_beta`의 옵션으로, 1.0.21까지처럼 보관본을 건너뛰어 그런 기준과 G11 비교를 할 때 씁니다. `replay_garage_chain.py`에는 이 옵션이 없고 항상 보관본을 읽습니다. `--seed`는 첫 부팅이 받을 기록을 줍니다. `--garage-reference off`는 같은 입력으로 이전 주차 기준 선택을 재생하며, `replay_beta`와 G11 릴리스 식별 인자에도 적용됩니다. 출력에는 비공개 패킷 바이트가 들어 있습니다. [후진 주차 검증](validation/G3_REVERSE_PARK_2026-11-30.md)

**기록 필드.** 압축 journal은 단조 시각을 씁니다. 저장 결과와 다음 시작은 기록 순번과 부팅 토큰으로 잇습니다.

- `g3_store.ref`: FIX·기준 ms, 기어 관측 ms, 기어 출처, 기어 값, 세대, 초기 차체 각도, 초기 예산 각도, 이동 초, 부호 있는·절대 회전 각도, 포화 허용 각도, 불연속 횟수, 마지막 정지 바퀴 ms. 출처 2는 BCM 통지, 0은 별도 기어 증명 없는 일반 BETA 기준입니다.
- `g3_gear`: 세대 경계(0, BCM 소유자 변경 또는 수집기 연결 상실), 캐시 응답(1), 통지(2). `mono_ns`는 관측 시각이고, 작업자가 연결을 늦게 받았으면 `at_ns`도 있습니다. 재생은 `at_ns`로 전달하고 원래 시각으로 FIX와 비교합니다.
- `g3_raw.v`: 처음 네 바퀴 카운트 또는 첫 자이로 합과 개수. 시작과 첫 바퀴 수용의 `pre`는 관측 거리(m), 부호 있는 이동 회전(°), 불완전한 요 구간 수입니다. 이 값이 세션 이전의 이동을 허용하지는 않습니다.
- `g3_loc.d`: 차고 송신 창을 기다리거나 열린 동안만, 어댑터의 LOCATION 송신 관측 시각(ms), 호출 번호, 원래·송신 방위(0.1°, 없으면 −1), 어댑터 선택, 사유, 차고 방위 플래그, 송신 결과. 첫 바퀴 확인 진행방향, 창 종료·거부, 또는 작업자당 기록 시도 1,024회(최대 약 81 KiB JSONL)에서 멈춥니다. 진단 버퍼가 밀리면 행이 빠질 수 있습니다. 창 사유는 `g3_send`와 잇습니다.
- `g3_store`의 `observation_end`(수집 정지)에 있는 `watch`: 기록이 닫힌 뒤 이어지는 바퀴 감시에 무엇을 넘겼는지입니다. 순서대로 기다리는 것, 저장된 주차 기록 이후의 이동 거리(m)와 회전(°)입니다. `depart`는 방위와 주차 기록을 넘겼고 차가 그 자리를 떠나는지(0.5 m 또는 2°) 감시합니다. `stand`는 방위를 넘겼으나 주차 기록이 없어 다음 정차에서 저장합니다. `move`는 방위 없이 바퀴 이동만 감시합니다. `none`은 관측이 정지 시점에 끝나 넘긴 것이 없습니다. 이 필드는 48바이트 이하이며 넘긴 뒤 감시가 방위를 버렸는지는 담지 못합니다. 그 결과는 이후 부팅의 `g3_store` 복원 행에 있으며, PC 분석기는 입력에서 그 뒤 처음 나오는 복원 기록을 보여줍니다(사이의 부팅이 입력에 없을 수 있습니다). PC 분석기는 "G3 watch handed over after SAVE LOGS?" 줄로 보여줍니다.

추가 필드에는 좌표가 없습니다. PC 분석기는 네 차고 진단 종류를 세고 잘못된 필드를 표시하지만, 저장·방위 판정은 여전히 추적기 결정 행으로 합니다.

## 주차 뒤 순정 오디오 소스

SAVE LOGS는 `stock-resume.txt`를 쓰고, INSTALL도 같은 요약을 출력합니다. 요약에는 가동 시간과 마지막 순정 오디오 소스·Android Auto 재개 사건 12개가 순서대로 들어 있습니다. 사건 이름, 알아본 오디오 소스, 숫자 모드·포커스 값을 적고 모르는 필드는 `unknown`입니다. 순정 로거가 마지막으로 확정한 보관본(`count.bin`)과 현재 로그를 차례로 읽으므로 최근 정차는 한 번 순환해도 보입니다. 보관본 하나는 압축 128 KiB·풀어서 1 MiB까지, 현재 로그는 마지막 1 MiB까지 읽습니다. `stock_resume.status=read lines=0`은 맞는 행이 없었다는 뜻이고, `stock_resume.status=no_log`는 두 입력 모두 없었다는 뜻입니다. 시각은 순정의 소스 선택과 재개 결정이며, 스피커 출력과 다음 시동은 별도 근거가 필요합니다.

## USB 진단에 저장되는 것

- 프로세스 진단은 SM과 BDS 실행을 알려진 인자 목록으로 구분합니다. 선택한 프로세스 기록과 무선 `.argv` 항목에는 `sm=trial`, `bds=wireless`, `bds=imu`, `bds=unknown` 같은 분류만 저장하고, 다른 프로세스는 이름과 자원 정보만 남기고 명령줄은 남기지 않습니다.
- 무선 SAVE LOGS는 개행을 포함해 8191바이트까지의 완전한 영상 감시 게시본을 담고, 더 크면 없음으로 표시합니다.
- 무선 SAVE LOGS에서 전체 USB는 자체 내보내기 도구를 씁니다. 기본만 든 USB는 설치된 도구의 해시를 그 USB의 복구 목록과 맞춰 본 뒤 씁니다. 해시가 맞지 않으면 로그를 CMU에 남기고 맞는 무선 USB를 요청합니다.

## 문서 지도

| 질문 | 문서 |
| --- | --- |
| 무엇이 확인됐고 무엇이 남았나, 목표는 무엇인가 | [현재 상태와 인계](docs/STATUS_KO.md) |
| 셸 메뉴의 결과와 문제 해결 | [셸 숫자 메뉴 참고](docs/SHELL_MENU_KO.md) |
| CMU TUNE·무선 AA와의 경계 | [상호운용 계약](docs/INTEROP_KO.md) |
| 센서 입력의 의미와 시각 | [센서 원천 계약](docs/SENSOR_SOURCE_CONTRACT_KO.md), [SHADOW MODEL 계산 계약](docs/SHADOW_CALIBRATION_KO.md) |
| 시작 실패 뒤 복구 설계 | [복구 기록](docs/RECOVERY_2026-09-28.md) |
| 릴리스를 만들고 확인하는 법 | [릴리스 절차](../README.md#릴리즈-절차), [게이트 시험](tests/gates/README_KO.md), [고정 도구체인](docs/toolchain.md) |
| 코드 구조 | [core](src/core/README.md), [adapter](src/adapter/README.md), [navigation](src/navigation/README.md) |
| 시험이 호스트 부하와 무관한 이유 | [Paced drives](tests/PACED_DRIVES_KO.md) |
| QEMU의 CMU GPIO, OBD 요 점검, 지도 보조 도구 | [QEMU GPIO](docs/QEMU_CMU_GPIO_KO.md), [OBD 요 점검](docs/OBD_YAW_CHECK_KO.md), [지도 보조](tools/README_MAP_AID.md) |
| 출처와 가져온 증거의 한계 | [PROVENANCE](docs/PROVENANCE.md) |

날짜가 붙은 검증 기록은 [validation/](validation/)에 있습니다. v1.0 이전 설계·리뷰·실차 절차 문서는 2026-12-07에 지웠으며 `git show aa894e21:aa-dr/<경로>`로 볼 수 있습니다.

## 개발과 공개 범위

Linux 호스트에 C/C++ 컴파일러, make, Python 3, Git, pkg-config, D-Bus 개발 파일을 준비한 뒤 `make test`를 실행합니다. 원본 펌웨어가 필요한 설치 fixture는 따로 구해야 하며, 없으면 명시적으로 건너뜁니다. 건너뜀은 통과가 아닙니다. 자세한 조건은 [AGENTS.md](AGENTS.md)와 [도구체인](docs/toolchain.md)에 있습니다. 호스트 시험과 합성 ARM QEMU 시험은 CMU 복구나 폰·앱 수용을 입증하지 않습니다.

이 저장소에는 작성한 소스, 시험, 기술 해석, 검증 기록만 있습니다. OEM 펌웨어, 추출한 라이브러리·지도, 디스어셈블리 덤프, 개인 다운로드 링크, 차량 위치 로그, 도구체인, 미리 만든 설치 묶음은 빠져 있습니다. 대상을 식별할 수 있도록 펌웨어 해시와 좁은 호환 서명만 남깁니다. 가져온 원본의 신원은 `validation/source-import.json`에 있습니다.

라이선스: MIT. 저장소의 [LICENSE](../LICENSE)와 루트 [README](../README.md#라이선스)의 예외(제3자 USB 진입 `run.js`, ODbL 터널 데이터베이스)를 보십시오. 참조한 프로젝트와 가져온 증거의 한계는 [PROVENANCE](docs/PROVENANCE.md)에 있습니다.
