# 서비스 끄기: SM 분석과 생성기 (CMU TUNE)

옛 `PHASE1_KO.md`(마지막 판은 커밋 a42976b1)에서 2026-12-07에 옮겼습니다. 다른 부분은 [patches](../patches/README.md)(항목별 상태, 바이너리·스크립트 수정), [car](../car/README.md)(측정, 부팅 경로), [car/radio](../car/radio/README.md), [vm](../vm/README.md)에 있습니다.

근거 자료(모두 로컬, 저장소에 넣지 않음):
  - 차량 실물 설정: mazda-aa-dr `private-data/vehicle-logs/cmu-20261025/logs/` (`sm.conf`, `autostart`, 진단 스냅샷, OEM 로그)
  - 순정 rootfs: `private/firmware/na-74.00.324A/rootfs` (`.gitignore`, 커밋하지 않음) (NA 74.00.324A, 버전 문자열 확인)
  - SM 바이너리 디컴파일: Ghidra 12.1.4 headless. 결과는 로컬에만 두고, 여기에는 함수 이름과 동작만 적습니다.

## 목표와 기준선 (2026-10-31에 세운 계획, 옛 GOALS_KO.md에서 옮김)

Miatafy(ScreenTune)가 같은 하드웨어와 펌웨어에서 밝힌 수준이 기준선입니다. 수치는 그쪽 주장이므로 이 차에서 다시 잽니다. 지금의 상태는 [patches/README.md](../patches/README.md)의 "목표별 상태"에 있습니다.

| ID | 목표 | Miatafy 기준선 | 완료 조건 |
|---|---|---|---|
| G1-1 | 한국에서 쓸 수 없는 내장 서비스를 시작하지 않게 합니다: SiriusXM, Aha, Pandora, Stitcher, DAB | 테스트 장비 기준 메모리 사용량: SiriusXM 46.0MB, Aha 6.9MB, Pandora 6.3MB, Stitcher 5.8MB, DAB 5.5MB. Aha/Pandora와 Stitcher를 함께 끄면 공용 보조 프로세스(최대 5.3MB, 7.4MB)도 멈춥니다. 서비스를 삭제하지 않고 시작만 막습니다. | 대상 프로세스가 뜨지 않음. 확보된 메모리를 측정. 라디오, 블루투스, AA 정상 동작 |
| G1-2 | 차량에 없는 하드웨어 관련 서비스를 시작하지 않게 합니다: TV 튜너, DVD, CD | 기준선 수치는 공개되지 않았습니다. 확실하지 않은 하드웨어는 켜 두는 원칙입니다. | 이 차의 실제 장착 하드웨어를 확정한 뒤 해당 서비스 중단 |
| G1-3 | Mazda 음성 명령 서비스를 끕니다 (선택) | 8.0MB | Google Assistant 정상 동작 |
| G1-4 | 백그라운드 엔지니어링 로그를 줄입니다. | "상세 로그가 상시 돌아가고, 줄이면 메모리가 확보된다"고만 설명합니다. 수치는 없습니다. | 로그 프로세스와 로그 레벨 변경. 메모리와 I/O 감소량 측정 |
| G1-5 | UI 브라우저 엔진의 캐시를 늘립니다. | "이미 그린 화면의 재로딩이 줄어든다"고만 설명합니다. 수치는 없습니다. | 화면 재진입 시간 감소를 측정. 메모리 부족이 생기지 않음 |
| G1-6 | 순정 메시지 순서 버그를 고칩니다. | 화면 전환 누락, 포커스 잔류가 없어진다고 합니다. 분석 문서 "Message-Ordering Fix"가 공개되어 있습니다. | 원인을 펌웨어에서 확인하고 수정. 재현 시나리오에서 증상 없음 |
| G1-7 | 부팅을 단축합니다 (G1-1~G1-5의 결과) | 콜드 스타트에서 터치 가능까지 **48초 → 32초 (−16초)**. 약 60회 부팅의 대표값입니다. | 우리 차의 현재 기준선을 측정한 뒤, 같은 정도로 단축 |
| G1-8 | 메모리 부족으로 인한 멈춤을 줄입니다 (G1-1~G1-5의 결과) | "메모리가 모자라면 시스템이 멈추고 메모리를 비운다. 안 쓰는 기능을 내리면 메뉴, 폰 연결, 내비가 덜 기다린다." 시작 시점 메모리 620MB → 484MB 예시가 있습니다. 서로 다른 시점의 기록이라고 밝혀 두었습니다. | 운용 중 여유 메모리 증가와 멈춤 빈도 감소를 측정 |

Miatafy 부팅 개선의 큰 부분인 "무선 CarPlay 시작 작업을 두 번째 CPU 코어로 이동"은 CarPlay를 쓰지 않으므로 해당이 없습니다.

다만 "시동 시 작업이 첫 번째 코어에 몰리고 두 번째 코어는 여유가 있다"는 관찰은 응용할 수 있습니다. 예를 들어 AA 시작 경로에도 같은 방식을 적용할 수 있습니다. 이것은 **G1-9 후보(AA 연결 가속)**로 따로 검토합니다.

---
## 이 차에 대해 확정된 사실

| 항목 | 값 | 근거 |
|---|---|---|
| 펌웨어 | `MAZ_CMU-150_74.00.324`, flavor `cmu150_NA`, patch `A` | 차량 `/jci/version.ini` |
| SM 설정 | **일반 모드 `sm.conf`** 사용 (WCP 아님). 따라서 GPS는 u-blox가 아닌 쪽 | 차량 `autostart`, 트라이얼 설정에 `GPS=UBLOX` 없음 |
| 차량 `sm.conf` | 순정 + LD_PRELOAD 3줄 (oem-aa-mod: `libpatch-aap_service.so`, `libpatch-blmjciaapa.so`, `libpatch-svcjcinavi.so`) | 순정 rootfs와 diff |
| AA 터치 수정 설정 | `touch=true`, `hud=true`, `hud_transport=svcnavi` | 차량 `libpatch.conf` |
| 런타임 메모리 (부팅 약 211초 후) | 전체 764,068 kB, 여유 약 176 MB, 부하 평균 약 8 | 차량 SM 리포트 (`free`, `top`) |
| 실행 중인 불필요 서비스 | TV, DVD, CD, DAB, SiriusXM(SXMS, XM, XMMGR), Aha, Pandora, Stitcher | 차량 `top` |
| 메시지 순서 버그 | 차량 오류 로그에 `TypeError: 'this._isStack' is not a function` (Websockets.js 297행) 23건 | 차량 OEM 오류 로그 |

## Service Manager 동작 규칙 (SM 바이너리 분석)

- 서비스의 기본값: `autorun="yes"`, `affinity_mask="0x01"`. 즉 **별도 지정이 없으면 모든 서비스가 CPU 0에 묶입니다.** SM 자체는 `taskset 0x02`로 CPU 1에서 돕니다. Miatafy가 말한 "첫 번째 코어에 몰림"의 직접 원인입니다.
- `SM_CheckNodeDependencies`의 동작:
  - 서비스 의존은 대상 서비스의 내부 상태가 "실행 중"(값 3)일 때만 풀립니다.
  - 파일 의존은 파일을 열 수 있을 때 풀립니다.
- **결론**: `autorun="no"`로 끈 서비스를 기다리는 서비스는 영원히 시작되지 않습니다. 서비스를 끌 때는 그 서비스를 기다리는 간선을 지우거나 다른 대상으로 돌려야 합니다.
- `reset_board="yes"`인 서비스가 종료되면 보드가 재부팅됩니다. 처음부터 시작하지 않은 서비스는 해당이 없습니다.


## G1-1, G1-2: 서비스 비활성화

### 의존 분석 (도구: `tools/sm_graph.py`, `tools/sm_revdeps.py`)

| 등급 | 서비스 | 기다리는 서비스 | 처리 |
|---|---|---|---|
| A (기다리는 서비스 없음) | jcitv, jcidvd, jciDAB, jciXMMGR, jcitraffic, blm_ira_pandora, blm_ira_stitcher, kapture | 없음 | `autorun="no"` |
| A' (같은 그룹 안에서만 의존) | jciSXMS (XMMGR와 원래 꺼져 있는 2개), irs_server (Pandora), irsstitcher_server (Stitcher), offboard_service (Aha) | 같이 끄는 서비스뿐 | `autorun="no"` + 간선 제거 |
| B (출발 조건으로 쓰임) | blm_ira_aha | stage_wifi, stage_vr, stage_gap2 → 하위 22개 서비스 | `autorun="no"` + 세 간선을 **`stage_ir`로 리디렉트** (원본 주석 "start after IR stage"의 의도 유지) |
| C (핵심 경로) | jciCD | jciMMUI(메인 UI) → 하위 70개 | `autorun="no"` + MMUI의 간선 제거. 근거는 아래 |

### 생성기 `tools/sm_optimize.py`

하는 일은 두 가지뿐입니다.
- 대상 서비스 시작 태그의 `autorun` 값을 바꿉니다.
- 대상 서비스를 가리키는 의존 간선을 지우거나 리디렉트합니다.
- 주석이 붙은 줄은 주석을 남깁니다.

출력을 원본과 대조하는 검증 항목은 다음과 같습니다.
- 서비스 목록과 순서가 같음
- 대상 외 서비스의 autorun이 변하지 않음
- 켜진 서비스가 꺼진 서비스를 기다리는 새 간선이 없음
- 정의되지 않은 서비스로 가는 간선이 없음
- 허용된 리디렉트 외에 추가된 간선이 없음
- autorun 외 속성이 변하지 않음
- **LD_PRELOAD(environ_var)가 서비스별로 동일함** (oem-aa-mod 보존)
- mazda-aa-dr 토큰(`/data_persist/mx5-aa-dr/`)이 없음
- 주석 개수가 같음

**결과**: 차량 `sm.conf`와 `sm_WCP.conf` 모두 24개 수정, 검증 실패 0건.

### CD 서비스를 꺼도 되는 근거 (libjciuiacd.so 분석)
- MMUI는 `mmui_config.xml`에 따라 소스별 UI 모듈을 `block="true"`로 불러옵니다.
- CD 모듈의 `UIA_CD_Open`은 등록을 마친 뒤 `UIA_CD_dbusOpen`을 호출합니다. `UIA_CD_dbusOpen`이 하는 일은 세 가지입니다.
  - D-Bus 연결을 만들고 워커를 시작합니다.
  - `MMUI_SM_CLIENT_Connect`로 SM에 접속합니다. 최대 8초 `sem_timedwait`가 있는데, SM 접속에 대한 대기입니다.
  - `MMUI_SM_CLIENT_Subscribe`로 서비스 상태 알림을 구독합니다.
- `com.jci.CD`로 보내는 동기 호출은 열기 경로에 없습니다. CD 서비스의 연결은 콜백(`UIA_CD_sm_jciBlmCD_Connect_cb`)으로만 들어옵니다.
- DVD 모듈(`MMUI_SM_DVDCLIENT_Connect`, 같은 구조)은 순정에서도 MMUI보다 늦게 뜨는 서비스를 상대로 정상 동작합니다. 같은 구조의 CD 모듈도 서비스 부재에서 막히지 않는다고 판단합니다.
- 남은 위험: CD 소스 선택 화면 등 런타임 경로는 실차에서 확인해야 합니다. 차에 CD 장치가 없어서 원래 쓸 수 없는 경로입니다.

### Miatafy 기준선과 비교
- Miatafy가 밝힌 절감량은 테스트 장비 기준입니다.
  - SiriusXM 46.0 MB, Aha 6.9 MB, Pandora 6.3 MB, Stitcher 5.8 MB, DAB 5.5 MB
  - 공용 보조 프로세스 최대 12.7 MB
  - 런타임 분석 문서 기준: 레거시 스트리밍 합계 약 39 MB, 위성라디오 약 47 MB
- TV, DVD 절감량은 공개되지 않았습니다.
- 이 차의 실제 절감량은 실차에서 측정해야 합니다([car/README.md](../car/README.md)). 이 차의 진단 스냅샷은 서비스별 RSS가 아닌 VSZ만 담고 있습니다.

