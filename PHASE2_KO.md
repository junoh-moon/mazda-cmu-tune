# 2단계: 대시보드 뷰어 (Meters 대응) — 조사 기록

목표와 기준선: [GOALS_KO.md](GOALS_KO.md) 2단계(G2-1~G2-9). 이 문서는 구현 전 조사입니다. **아직 아무것도 구현하지 않았습니다.**

## 1. 데이터: 무엇을, 얼마나 자주 받을 수 있나

### 경로
차량 CAN → VIP(M16C 마이크로컨트롤러) → SPI → `vim_app` → `jciVBS`(`libjcimod_can.so`) → VDT/VDM → SMDB(공유 메모리 DB).
근거는 mazda-aa-dr의 정적 분석과 실차 기록입니다(`validation/VIP_CAN_MAP_2026-10-03.md`, `VIM_CHANNEL_CAPTURE_2026-10-10.md`, `VIP_0X079_GHIDRA_2026-10-12.md`, `ND_CAN_LOG_2026-10-03.md`).

### 빠른 신호의 실제 도착 주기 (실차, 10/25 주행 기록)
mazda-aa-dr의 VIM 측면 채널 기록(`chan_digest`, 20초마다 개수 집계)에서 계산했습니다.

| VIP→CMU 메시지 | 담긴 값 | 20초당 개수 | 주기 |
|---|---|---|---|
| `0x116` | yaw 합계·개수, 종가속도, 브레이크 압력 | 약 197 | **약 10 Hz** |
| `0x169` | 횡가속도 | 약 197 | **약 10 Hz** |
| `0x15B` | 차속, 엔진 회전수 | 약 193~197 (주행 중에도 같음) | **약 10 Hz** |
| `0x100` | 네 바퀴 속도(창 평균) | 수신 간격 중앙값 101.6 ms | **약 10 Hz** |

- 차량 CAN 원본은 더 빠릅니다. 차속·회전수(`0x202`)와 휠 속도(`0x215`)가 약 99 Hz, 가속도(`0x078`·`0x079`)가 약 49.5 Hz입니다(공개 ND 로그). **VIP가 약 100 ms 단위로 줄여서 보내므로 CMU 안에서는 10 Hz가 상한입니다.** Miatafy가 밝힌 약 10 Hz와 같습니다.
- 더 빠른 값을 얻으려면 VIP 재플래시나 외부 CAN 장치가 필요합니다. 둘 다 범위 밖입니다(P-5, 벽돌 위험).
- 횡가속도는 실제로 들어옵니다(실차 확인). 다만 구심가속도(속도×yaw)처럼 움직이므로 미끄러질 때는 실제 G와 다를 수 있습니다. Miatafy도 횡 G를 yaw×속도로 계산합니다.
- 가속도·브레이크 값은 yaw 창이 보내질 때의 최신 스냅숏입니다. 창 평균이 아닙니다.
- 평균 표본은 CMU 도착 시 이미 약 50 ms 지난 값입니다(추정).

### 느린 신호: SMDB 현재값 표
`/jci/smdb/vdm_vdt_current_data.xml`(VDT가 쓰는 "CVD" 표)에 다음 이름이 있습니다.
- 운동: `VehicleSpeed`, `EngineSpeed`, `AccelPedalPosition`, `LongitudinalAccelerometer`, `LateralAcceleration`, `YawRate`, `BrakePressure`(+Qf), `SteeringWheel`, `DR_Slope`
- 구동계: `TransmissionGearPosition`, `DR_NeutralSW`, `DR_ClutchSW`, `EngineLoad`
- 온도·연료: `EngClnt_Te_Actl`(냉각수), `DR_IntakeAirTemp`(흡기), `FuelGaugePosition`, `FuelPulse`
- 기타: `Battery_StateOfCharge`, 오일 열화 경고, 브레이크 패드 카운트 등

읽는 방법은 순정 `libjcismdb.so`(`SMDB_Open`, `SMDB_GetEntryIndexByName`, `SMDB_ReadIntData`)입니다. 순정 도구 `/jci/smdb/smdb-read`도 같은 라이브러리를 씁니다. 공유 메모리라 읽기는 싸고, 순정 프로세스에 아무것도 주입하지 않습니다.

**미확인**
- VDT가 이 표를 얼마나 자주 갱신하는지
- 어느 값이 이 차(ND2, 6MT, 멕시코 사양)에서 실제로 채워지는지
- 단위와 배율

모두 실차에서 재야 합니다(5절 실험 D1).

**SMDB에 없는 Meters 항목**: 전압, 외기온, 흡기 압력(MAP), 경고등. 다른 경로(VBS D-Bus 신호 등)를 따로 찾아야 합니다. 후순위입니다.

### 순정 D-Bus 신호 (서비스 버스 `/tmp/dbus_service_socket`)
jciVBS의 모듈들이 같은 값을 D-Bus 신호로도 내보냅니다. 각 모듈 바이너리 안의 인터페이스 정의(introspection XML)에서 뽑았습니다.
- `com.jci.vbs.vdt`: 차속 `Veh_V_ActlEng`, 회전수 `EngAout_N_Actl`, 가속 페달 `ApedPos_Pc_ActlArb`(+Qf), 조향각 추정 `SteWhlComp_An_Est`, 종가속도 `VehLong_A_Actl`, 횡가속도 `Lateral_Acceleration`
- `com.jci.vbs.vwm`: 냉각수 `EngClnt_Te_Actl_2`, 외기온 `AirAmb_Te_Actl_2`, 대기압 `AirAmb_P_Actl_2`, `BoostPressure`, 단수 표시 `SilGearPos_D_Dsply`, 조향 토크 `SteeringColumnTorque`, 브레이크 페달 이동 `BpedMove_D_Actl`, 유압·TPMS·DSC·저전압 경고 등
- `com.jci.vbs.bcm`: 네 바퀴 속도 `WheelSpeedNotification`, 단수 `GearPosNotification`, 브레이크 스위치 `BrakePedalDepressedStatus`, `BatteryVoltageFlag`(전압값이 아니라 플래그)

정의에 `always_broadcast` 표시가 없어 기본(버스 전체 방송)으로 보입니다. 버스 정책도 모든 사용자의 신호 수신을 허용합니다. 순정 `dbus-monitor`가 차에 있습니다. **실제로 나오는지, 얼마나 자주인지는 미확인**입니다(실험 D1).

### 실제로 얻을 수 있다는 근거
- 커뮤니티 MZD-AIO의 속도계와 `mzdmeter` 앱이 `smdb-read -n vdm_vdt_current_data`로 `VehicleSpeed`·`EngineSpeed`를 50 ms마다 읽었습니다. 냉각수, 흡기, 단수, 엔진 부하, 배터리, 연료도 같은 방식으로 읽었습니다. 여러 차에서 배포된 코드입니다(GitHub `Trevelopment/MZD-AIO`).
- 그 대시보드들이 느렸던 것은 값을 읽을 때마다 셸이 `smdb-read` 프로세스를 새로 띄웠기 때문으로 보입니다. 데이터가 느려서가 아닙니다(추정).
- 경로 위 쓰는 쪽도 확인했습니다. jciVBS 안의 VDT 모듈(`libjcimod_vdt.so`)이 VDM 라이브러리(`libjcivdm.so`)를 통해 `VDM_UpdateCVD_VehicleSpeed` 등으로 SMDB를 갱신합니다. VDT 모듈에는 100 ms 타이머도 있습니다.

### 위험: SMDB 잠금
**mazda-aa-dr의 10/04 실차 시험에서 CMU가 스스로 재부팅됐습니다.**
- 원인 후보는 SMDB 접근이었습니다. 수집기가 `smdb-read`를 띄웠다가 시간이 넘으면 SIGKILL로 죽였습니다. `libjcismdb`는 SMDB를 이름 붙은 POSIX 세마포어로 보호합니다(`sem_open`/`sem_wait`/`sem_post`, 소유자 없음).
- 잡고 있던 프로세스가 죽으면 세마포어가 영영 풀리지 않습니다. 그러면 VDT가 멈추고, SM 하트비트가 끊겨 재부팅됩니다.
- 그 뒤 mazda-aa-dr은 SMDB를 아예 읽지 않습니다(`tests/packaging/test_collector_no_smdb.py`).

**설계 규칙**
- `smdb-read`를 쓰지 않습니다.
- `libjcismdb`의 읽기 함수도 쓰지 않습니다. 세마포어를 잡기 때문입니다.
- 세마포어를 열지도 않습니다.

**경로 선택**
- 1순위: D-Bus 신호를 듣기만 합니다. 우리 프로세스가 죽어도 다른 누구도 기다리지 않습니다.
- 2순위: D-Bus에 없는 값(흡기 온도, 엔진 부하 등)은 SMDB 공유 메모리를 읽기 전용으로 `mmap`해 잠금 없이 32비트 정수만 읽습니다. ARM에서 정렬된 32비트 읽기는 찢어지지 않습니다.
  - 배치(항목별 오프셋)는 라이브러리 분석이나 실차 사본으로 정해야 합니다(미확인).
  - 쓰는 쪽은 잠금을 쓰고 우리는 안 쓰므로, 여러 값을 한 시점의 값으로 묶어 읽을 수는 없습니다. 계기판에는 문제없습니다.

### 확정 조사 (2026-11-02, 이 차 기록 + 펌웨어 + VM)

**이 차에서 실측으로 확인됨**
| 값 | 근거 | 주기·신선도 |
|---|---|---|
| 차속, 엔진 회전수 | VIM `0x15B` 도착 20초당 약 197개, 회전수 값 변화 20초당 약 185회(주행 1,827구간). 공회전 raw 355 ≈ 710 rpm(raw×2) | 약 10 Hz |
| 차속(SMDB `VehicleSpeed`, raw/100 = km/h) | mazda-aa-dr 수집기가 1초마다 읽은 값이 네 바퀴 평균과 비율 1.000. 약 100 ms 어긋낸 시점에서 오차 중앙값 0.1 km/h(trip2), 0.3 km/h(trip3) | SMDB도 약 0.1초마다 갱신됨. 1초 갱신이라면 가감속 중 오차가 수 km/h여야 함 |
| 네 바퀴 속도, yaw | VIM `0x100`·`0x116`, 수신 간격 중앙값 101.6 ms | 약 10 Hz |
| 종·횡 G, 브레이크 압력 | VIM `0x116`·`0x169`. 브레이크 raw는 놓았을 때 약 150, 주행 중 최대 367 | 약 10 Hz |
| 배터리 전압 | 순정 UI가 받는 설정값 `Voltage` 52~56. 0.25 V 단위면 13.0~14.0 V(배율은 추정) | 약 1초, 변할 때 |
| 단수 | SMDB `TransmissionGearPosition`은 이 차(6MT)에서 **항상 0**(3,700여 회 조회). 쓸 수 없음 | 회전수÷차속 비로 계산(클러치 연결 때 정확) |

**펌웨어로 경로 확인, 이 차 로그로는 관찰 불가**

순정 로그는 이 값들을 디버그 수준으로만 찍어 남지 않습니다.

`libjcimod_can.so`의 공개 CAN 처리표(VIM ID → 처리기)를 복원했습니다.
- `0x107`(PID 0xD915): 바이트 +7 냉각수, +8 주행거리 카운트, +9 연료 펄스, +10 대기압을 한 번에 넘김.
  - 같은 메시지의 연료 펄스로 계산되는 순정 연비 그래프(VDM `curr_fuel_amt`)가 이 차 주행 중 증가함(674 → 857 → 1015).
  - 같은 메시지 안의 냉각수 바이트도 함께 들어옵니다. 다만 그 값이 SMDB에 쓰이는 경로는 아래 `0x14B`입니다.
- `0x14B`(PID 0xDE96): 경고 관리자(VWM)용 12바이트 묶음. 이 경로에서 SMDB `EngClnt_Te_Actl`이 쓰임(`VBS_VDT_Update_VWM_POWERTRAINDATA_GRP` → `VDM_UpdateCVD_EngClnt_Te_Actl`).
- `0x158`: 냉각수(`ENG_CLNT`), 외기온(`AIR_AMB_ACTL`), 공회전·과회전 상태.
- `0x11C`: 가속 페달(`ApedPos_Pc_ActlArb`), 회전수, 속도 제한 플래그. 이 처리기의 속도 제한 분기는 이 차에서 96번 기록됨. 가속 페달 분기 자체는 관찰되지 않음.
- `0x11A`: 엔진 부하, 클러치·중립 스위치. `0x106`/`0x157`: 부스트 압력, 변속 표시.

같은 차종·같은 펌웨어(74.00.324)에서 Miatafy Meters가 냉각수, 흡기, 외기온, 흡기 압력, 가속 페달, 전압, 엔진 부하를 단위가 붙은 값으로 표시합니다. 이 플랫폼에서 값이 실제로 나온다는 외부 실증입니다.

**SMDB 배치 (VM에서 순정 `smdb-write`로 확인)**
- 공유 메모리 `/dev/shm/smdb_vdm_vdt_current_data`(18,148바이트)와 세마포어 `/dev/shm/sem.smdb_vdm_vdt_current_data`.
- 머리 3워드: 전체 크기, 항목 수(279), 이름표 위치. 이어서 항목마다 16바이트 `{이름 위치, 크기, 형식, 값 위치}`.
- **스스로를 설명하는 구조**라 이름으로 위치를 찾아 잠금 없이 읽을 수 있습니다. 고정 오프셋을 박지 않습니다.
- 예: `VehicleSpeed` 9688, `EngineSpeed` 9692, `AccelPedalPosition` 9696, `LateralAcceleration` 9708, `EngineLoad` 9792, `EngClnt_Te_Actl` 9820, `DR_IntakeAirTemp` 9824.

### GPS
이 차(2019) 수신기는 약 2 Hz(STA8088)일 가능성이 높습니다. Mazda 내비가 쓰는 동안에는 1 Hz입니다(Miatafy 조사). 대시보드의 주 신호로는 쓰지 않습니다.

## 2. 화면 그리기의 제약

- 순정 HMI는 Opera Presto 2.12(Opera 12 계열, 2012)의 HTML/JS입니다. ES5만 되고 CSS는 `-o-` 접두사가 필요합니다.
- Opera는 1번 코어(affinity 0x02)에 묶여 aap_service, carplayd, JVMM과 함께 돕니다. 부팅 3분 CPU 21초로 가장 큰 사용자입니다(PHASE1 §10).
- Miatafy 문서에 따르면 Canvas 2D는 GPU 가속(Vega 백엔드)이고 일반 DOM은 가속이 아닙니다. **게이지는 Canvas로 그려야 합니다.** fps 수치는 어디에도 공개되지 않았습니다.
- 데이터를 브라우저로 보내려면 로컬 브리지가 필요합니다. 순정 GUI도 WebSocket으로 MMUI와 통신합니다(`Websockets.js`). Miatafy도 "로컬 루프백 서비스에만 접속"한다고 밝힙니다.
- 커뮤니티 SDK(CASDK)의 폴링은 약 1 Hz라 이 목적에 부족합니다(Miatafy 조사).
- 개발 환경: 펌웨어 VM은 GPU(Vivante)가 없어 Opera를 띄울 수 없습니다(PHASE1 §9). 같은 Presto 엔진인 데스크톱 Opera 12.16에서 배치와 호환성은 볼 수 있습니다. 성능은 실차에서만 잴 수 있습니다.
- 메뉴 등록: 우리는 이미 `systemApp.js`를 고쳐 메뉴 항목을 숨기고 있습니다. 같은 파일과 같은 차량 편집 방식(`car/textedit.awk`)으로 항목을 더할 수 있습니다(미확인, 설계 필요).

## 3. 사용성 조사

### Miatafy Meters (공개 문서, 2026-11-02 열람)
- 화면 구성: 큰 값 1개(기본 차속) + 보조 11칸 + 회전계. Full/Simple 전환. 기본 테마 10종.
- 데이터: 16개 묶음 80개 값. 원시 코드는 RAW 표시를 달고 단위를 지어내지 않음. 오래되거나 이상한 값은 `---`.
- 갱신 상한(빠른 값을 5, 2, 1회/초 등으로 낮추는 설정)은 있으나 Hz·fps·지연 수치는 공개하지 않음. G 표시는 10 Hz.
- 횡 G는 yaw×앞바퀴 속도로 계산(미끄러질 때 과대). 종 G에는 경사가 섞임.
- 노브: 보이는 값들 → 테마 목록 → 레이아웃 버튼 → 강조 없음 순으로 순환. 주행 중에도 노브는 동작. Back은 앱 종료.
- 사용자 빌더: 숫자, 막대, 호, 바늘, 단수·램프, 테이프, G 점, 경보. 경보는 켜짐/꺼짐 간격(히스테리시스)과 최소·최대 표시 시간.
- 렌더링: Opera Presto 2.12. DOM은 가속이 안 되고 Canvas 2D만 GPU 가속이라 게이지는 Canvas.
- 고친 문제(변경 기록): 후방 카메라 뒤 다시 열리지 않음, 탐색 중 메모리 증가, 설정 저장 실패.

### 양산차의 성능 화면 (웹 조사, 출처는 조사 기록)
- **Hyundai N**: 센터 화면에 한 값씩 크게, 현재 속도는 늘 옆에. 위젯 편집 가능.
- **GR86/BRZ**: 계기판에 Track 모드(선형 회전계, 큰 변속등), G 모니터(최대값 포함).
- **Civic Type R LogR**: G 원, 마찰원, 온도들. 폰 앱이 있어야만 동작해 번거로움.
- **Mustang Track Apps**: 0-100, 제동 시험처럼 과제형 화면과 결과 카드. G는 링 가장자리에 최대값.
- **Porsche**: 최대 G 화면과 초기화. 요철로 G가 부풀어 보인다는 소유자 불만.
- **GT-R(Polyphony)**: 고정 화면 여러 장. 정보 과다 비판.
- **BMW M**: 서킷 모드에서 센터 화면을 끔. 변속등은 HUD에만.
- **Tesla Track Mode**: 온도를 파랑→빨강 색으로, 위험하면 경고로 격상.
- **MINI**: 표시값이 현재값인지 최대값인지 리뷰마다 다르게 읽음 → MAX 표시는 반드시 명시.
- 인간공학 근거: 한 번 시선이 2초를 넘지 않아야 함(NHTSA). 숫자를 매 변화마다 바꾸면 깜빡임처럼 주의를 끌어, 양산 디지털 속도계는 약 0.5초마다 갱신(TomTom). 절대값은 숫자가, 변화 판단은 아날로그가 빠름.

## 4. 설계안 (시안, 미구현)

시안 화면: [design/meters_mockup.html](design/meters_mockup.html)

### 원칙
1. 계기판에 없는 것을 보여 줍니다. ND 계기판에는 회전계·속도계가 있고 냉각수 온도계는 없습니다(저온·과열 경고등만).
2. 한 화면에 주인공 하나, 보조 값 4개 이하.
3. 그리는 속도와 숫자 바뀌는 속도를 나눕니다. 막대·G 점은 매 프레임(시정수 약 70 ms로 따라감), 숫자는 초당 4번, 회전수는 50 단위.
4. 빨리 변하는 값은 모양, 천천히 변하는 값은 숫자.
5. 색은 상태(차가움·주의·위험)에만.
6. 오래된 값은 회색 `--`. 운동 신호 0.3초(10 Hz 3번 누락), 온도 5초.
7. 운전 중에는 노브만. 설정은 정차 중 터치.
8. 같은 값은 늘 같은 자리. 숫자는 고정폭.

### 화면 4장 (노브로 순환)
| 화면 | 주인공 | 보조 | 노브 누르기 |
|---|---|---|---|
| DRIVE | G 원(1.5초 꼬리, 방향별 MAX 윤곽) | 가속·브레이크 막대, 횡·종 G, 속도, 단수 | MAX 지우기 |
| ENGINE | 전체 폭 회전수 막대(7,000 주황, 7,500 빨강) + 큰 단수 | 가속 페달 %, 브레이크 %(상대값), 부하, 흡기·냉각수 온도, 속도 | 없음 |
| VITALS | 냉각수 온도와 예열 단계(COLD/WARMING/OK/HOT) | 흡기, 단수, 전압·외기온(경로 확보 후) | 없음 |
| QUIET | 위쪽 가장자리 회전수 띠, 작은 단수 | 없음 | 없음 |

- 경고(예: 냉각수 105 °C 켜짐, 102 °C 꺼짐)는 어느 화면이든 위쪽 띠로 덮습니다. 계기판 경고등을 보조할 뿐입니다.
- 엔진이 COLD/WARMING이면 다른 화면 구석에도 작은 파란 표시.
- 다시 열면 마지막 화면. 후방 카메라·AA에서 돌아와도 같은 화면(Miatafy v1.0.11에서 고친 문제를 처음부터 피함).
- 차 화면 문구는 영어, 내부 용어 없음(1단계 UI 원칙과 같음).
- **사용자 배치 편집은 하지 않습니다**(소유자 결정, 2026-11-02). 위치 고정이 사용성의 일부입니다.
- **데이터 주기는 약 10 Hz로 충분합니다**(소유자 결정, 2026-11-02). G2-2의 "가능하면 ≥20 Hz"는 내립니다.
- 횡 G는 차가 보내는 값이라 미끄러짐 중에는 부정확하다는 점을 설명서에 적습니다. 브레이크는 상대값이라 눈금 숫자를 달지 않습니다.

### 구조 (안)
- 데이터 데몬(네이티브, ARM): D-Bus 신호를 구독하고, 없는 값만 SMDB를 잠금 없이 읽습니다. 값마다 나이를 붙여 로컬 WebSocket으로 보냅니다. 순정 프로세스에 주입하지 않고, `smdb-read`와 SMDB 세마포어는 쓰지 않습니다.
- 화면: Opera 안의 앱(ES5 + Canvas). 메뉴 항목은 `systemApp.js`를 차량 편집으로 더합니다.
- 실험 R1에서 Canvas가 30 fps에 못 미치면 Wayland 네이티브 화면을 검토합니다.

## 4-1. 구현 (v0.5.0, 2026-11-02, 실차 미검증)

- 데이터 데몬 `meters/daemon/cmumetersd.c`
  - SMDB를 읽기 전용으로 매핑하고, 항목표에서 이름으로 찾습니다. 세마포어는 열지 않습니다.
  - 파일이 바뀌거나 줄면 다시 매핑합니다(SIGBUS 보호).
  - 50 ms마다 JSON을 `127.0.0.1:52764` WebSocket으로 보냅니다. 페이지가 없으면 잠듭니다.
  - 계산
    - 단수: 회전수/차속 비, ND2 6MT 기어비. 종감속·타이어 계수는 학습합니다.
    - 횡 G: 속도×yaw. 종 G: 속도 기울기.
    - 브레이크 %: 해제 기준값 위 카운트를 감속으로 학습한 계수로 환산합니다.
  - 공급이 멈추면 운동 값은 1.5초, 온도는 5초 뒤 null입니다.
  - 미검증·미구현은 코드에 표시했습니다. 가속 페달 배율 0.1 %/count는 미검증이고, 전압은 미구현입니다.
- 화면 `meters/gui/_cmumeters`
  - `cmumetersHook.js`: Applications 항목을 더하고, 순정 Drive Record(`vdt`) 이벤트로 MMUI 화면 전환을 받아 우리 앱으로 돌립니다(MZD-AIO와 같은 방식, 독립 구현).
  - `CmuMetersTmplt.js`: 시안의 4장 화면을 캔버스로 그립니다. 초당 그리기 횟수를 데몬 로그에 남깁니다.
  - 시안과 다른 점: ENGINE의 LOAD 자리는 OUTSIDE, VITALS의 VOLTAGE 자리는 ENGINE(rpm)입니다. 배율을 확인하지 못한 값(엔진 부하)이나 아직 없는 값(전압)을 보여 주지 않기 위해서입니다.
- 설치
  - `systemApp.js` 레시피(menus 항목)에 훅 로더 한 줄을 더했습니다.
  - 새 항목 `meters`: `/jci/gui/apps/_cmumeters` → `/data_persist/cmu-tune/meters/gui/_cmumeters` 심볼릭 링크(manifest 종류 `link`).
  - 설치·제거·자동 복구가 다른 선택 항목과 같이 다룹니다. 데몬은 `boot.sh`가 링크가 우리 것일 때만 띄웁니다.
- 실차에서 처음 확인할 것: Applications에 `Meters`가 보이는지, 열리는지(`vdt` 대리 전환), 초당 그리기 횟수(`meters.txt`), 가속 페달 최대 raw.

## 5. 실차 실험 (미구현)
- **D1 데이터 측정**: SMDB 잠금을 건드리지 않는 방법만 씁니다.
  - (가) 순정 `dbus-monitor`로 서비스 버스에서 `com.jci.vbs.vdt`/`vwm`/`bcm` 신호만 60초 기록합니다. 신호별 개수(=주기)와 값 범위를 봅니다. 듣기만 하므로 중간에 꺼져도 다른 프로세스에 영향이 없습니다.
  - (나) SMDB 공유 메모리 파일(`/dev/shm` 아래 `smdb_*`, 위치 미확인)을 두 시점에 읽기 전용으로 복사합니다. 배치와 갱신 여부를 확인합니다. 세마포어를 열지 않습니다.
  - 부팅 기록처럼 시동 뒤 정해진 시각에 자동으로 한 번 돌게 해, 주행 중 값도 잡히게 합니다. CMU TUNE `SAVE LOGS`로 가져옵니다.
  - 개인 정보: 이 세 인터페이스에는 위치·기기 정보가 없는 것으로 보입니다. 기록 전에 다시 확인합니다.
- **R1 그리기 측정**: 800×480 Canvas에 회전계 바늘, 숫자 6개, G 점을 그리는 시험 페이지를 띄우고 초당 프레임 수와 CPU를 잽니다. 정지 상태에서 30초, AA 재생 중이 아닌 순정 화면에서 잽니다.
