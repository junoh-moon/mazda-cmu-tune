# 1단계(내부 최적화) 분석과 진행 기록

- 갱신: 2026-10-31
- 상위 문서: [GOALS_KO.md](GOALS_KO.md)
- 근거 자료 (모두 로컬, 저장소에 넣지 않음)
  - 차량 실물 설정: mazda-aa-dr `private-data/vehicle-logs/cmu-20261025/logs/` (`sm.conf`, `autostart`, 진단 스냅샷, OEM 로그)
  - 순정 rootfs: `private/firmware/na-74.00.324A/rootfs` (`.gitignore`, 커밋하지 않음) (NA 74.00.324A, 버전 문자열 확인)
  - SM 바이너리 디컴파일: Ghidra 12.1.4 headless. 결과는 로컬에만 두고, 여기에는 함수 이름과 동작만 적습니다.

---

## 1. 이 차에 대해 확정된 사실

| 항목 | 값 | 근거 |
|---|---|---|
| 펌웨어 | `MAZ_CMU-150_74.00.324`, flavor `cmu150_NA`, patch `A` | 차량 `/jci/version.ini` |
| SM 설정 | **일반 모드 `sm.conf`** 사용 (WCP 아님). 따라서 GPS는 u-blox가 아닌 쪽 | 차량 `autostart`, 트라이얼 설정에 `GPS=UBLOX` 없음 |
| 차량 `sm.conf` | 순정 + LD_PRELOAD 3줄 (oem-aa-mod: `libpatch-aap_service.so`, `libpatch-blmjciaapa.so`, `libpatch-svcjcinavi.so`) | 순정 rootfs와 diff |
| AA 터치 수정 설정 | `touch=true`, `hud=true`, `hud_transport=svcnavi` | 차량 `libpatch.conf` |
| 런타임 메모리 (부팅 약 211초 후) | 전체 764,068 kB, 여유 약 176 MB, 부하 평균 약 8 | 차량 SM 리포트 (`free`, `top`) |
| 실행 중인 불필요 서비스 | TV, DVD, CD, DAB, SiriusXM(SXMS, XM, XMMGR), Aha, Pandora, Stitcher | 차량 `top` |
| 메시지 순서 버그 | 차량 오류 로그에 `TypeError: 'this._isStack' is not a function` (Websockets.js 297행) 23건 | 차량 OEM 오류 로그 |

## 2. Service Manager 동작 규칙 (SM 바이너리 분석)

- 서비스의 기본값: `autorun="yes"`, `affinity_mask="0x01"`. 즉 **별도 지정이 없으면 모든 서비스가 CPU 0에 묶입니다.** SM 자체는 `taskset 0x02`로 CPU 1에서 돕니다. Miatafy가 말한 "첫 번째 코어에 몰림"의 직접 원인입니다.
- `SM_CheckNodeDependencies`의 동작:
  - 서비스 의존은 대상 서비스의 내부 상태가 "실행 중"(값 3)일 때만 풀립니다.
  - 파일 의존은 파일을 열 수 있을 때 풀립니다.
- **결론**: `autorun="no"`로 끈 서비스를 기다리는 서비스는 영원히 시작되지 않습니다. 서비스를 끌 때는 그 서비스를 기다리는 간선을 지우거나 다른 대상으로 돌려야 합니다.
- `reset_board="yes"`인 서비스가 종료되면 보드가 재부팅됩니다. 처음부터 시작하지 않은 서비스는 해당이 없습니다.

## 3. 목표별 상태

| ID | 목표 | 상태 | 결과물 |
|---|---|---|---|
| G1-1 | 한국에서 못 쓰는 서비스 중단 | **오프라인 구현과 정적 검증 완료**, 실차 미검증 | `profiles/phase1.json`, `tools/sm_optimize.py` |
| G1-2 | 없는 하드웨어 서비스 중단 | TV, DVD, **CD(소유자 확인: CD 플레이어 없음)** 포함. 오프라인 구현과 정적 검증 완료 | 같음 |
| G1-3 | 음성 명령 끄기 | 보류. natp → TTS → 문자/전화번호부 연쇄 의존 | - |
| G1-4 | 로그 감소 | **보류**(2026-11-01). 시리얼 콘솔은 1단계에서 끔. 나머지는 이득이 작고(syslog-ng 부팅 3분간 CPU 약 5 s) mazda-aa-dr 진단 로그를 줄이며, `-vvv` 제거는 설치된 sm.conf 이전 판 처리가 먼저 필요 | §5 |
| G1-5 | 브라우저 캐시 확대 | **구현**(v0.3.0, 선택 항목): `[Cache] Figure` 8000→16000 KB, `Document` 1000→2000 KB. 실차 미검증 | `patches/opera_cache.py` |
| G1-1b | 꺼진 서비스의 메뉴 숨기기, 시동 경고 창 대기 없애기 | **구현**(v0.3.0, 선택 항목): `systemApp.js` `_buildEntertainmentDataList` 필터. 경고 창 타이머 3500→0 ms(재시도 3500→1000 ms, 0이면 재전송 루프). 1.2.4부터 경고 창 자리에 로고 화면을 띄움(아래 "시동 경고 화면"). 실차 미검증 | `patches/systemapp_hide_sources.py`, `tests/systemapp_hide_sources_test.js` |
| G1-1d | 폰을 기다리는 동안 라디오 자동 재생 끄기 | **구현**(1.2.4, 선택 항목 `noradio`): `libjciuiasystem.so`의 명령어 하나(1바이트)로 Android Auto를 60초 재연결 타이머 대상에서 뺌. 실차 미검증 | §4 "라디오 자동 재생", `patches/uiasystem_no_radio.py`, `car/lib.sh` `bin_edit` |
| G1-9b | CarPlay 서비스의 빈 대기 줄이기 | **구현**(1.2.4, 선택 항목 `cpidle`): `blmjcicarplay.so`의 명령어 두 개(3바이트)로 1 ms마다 깨어나던 것을 약 10 ms마다로. CarPlay는 끄지 않음. 실차 미검증 | §4 "CarPlay 서비스의 빈 대기", `patches/carplay_idle_wait.py` |
| G1-12 | 쓸모없는 오류 두 줄을 플래시 오류 기록에서 빼기 | **구현**(1.2.10, 선택 항목 `logquiet`): 순정 패턴 DB(`/etc/syslog-ng/rules/rules.xml`) 끝에 규칙 둘(`hub 2-0:1.0: hub_events state 7 …`, CarPlay `Invalid UTCtime`)을 더해 순정 `useless_errors` 태그로 플래시 오류 기록에서 뺌(2026-11-24 주행의 남은 오류 기록 1189줄 중 791줄, 약 66.5 %). RAM 기록에는 남음. 차의 syslog-ng 3.3.5를 qemu로 돌려 확인 | `patches/syslog_rules.py`, `tests/syslog_rules_test.py` |
| G1-13 | 정비 알림 사슬의 로그 줄이기 | **구현**(1.2.10, 차주 승인 2026-11-25, 선택 항목 `logquiet`와 `console`): GUI는 `Log.js`가 차에서도 앱별 수준을 보고 `logDefaults.js`의 `schedmaint`만 warn(다른 앱의 Info는 그대로); 네이티브는 패턴 DB 규칙이 사슬의 반복 Info 줄(VWM, VBS_BUS_VWM, MMUI_SCHEDMAINT, MMUI_COMMON StatusUpdateSchedMaint, MMUI_EMNAVI EndStateSbn_NextTurn, MMUI_SYSTEM 776의 같은 문맥 줄)에 `cmutune_quiet` 태그를 달고 RAM 기록 경로가 순정 사용자 필터 `f_user`로 그 줄을 뺌. Warn/Error, PASCD, AAPA 세션 상태, ACC ON은 남음(시험). 2026-11-24 순정 기록에서 줄 67.7 %, 바이트 64.2 % | `patches/gui_log_quiet.py`, `tests/gui_log_quiet_test.js`, `car/lib.sh` console |
| G1-14 | 빈 두 번째 USB 버스의 끝없는 복구 멈추기 | **구현**(1.2.10, 차주 결정 2026-11-25, 선택 항목 `usbquiet`): `svcjciusbmgr.so`의 `CUsbMgrUSBLogicalDeviceHubRoot::Ping` 안(280바이트, 46줄). 허브가 없는 버스 1 외의 루트 허브는 순정 복구를 세 번 받고, 네 번째에 한 줄을 남긴 뒤 허브가 생기거나 ACC가 꺼지거나 다음 부팅까지 그대로 둠. 버스 1은 셈하지 않음. 실차 미검증 | §4 "빈 두 번째 USB 버스", `patches/usbmgr_bounded_recovery.py`, `tests/usbquiet_test.py` |
| G1-15 | 순정 화면 전환의 준비 시간과 콜백 간격 측정 | `uiprobe`를 기본 설치합니다. 측정 표식이 붙은 전환마다 GUI의 기존 Info 채널에 최대 한 줄을 남깁니다(시계를 읽지 못하거나 기록 호출이 실패하면 줄이 없습니다). 실차 수치는 다음 주행의 SAVE LOGS에서 확인합니다. | `patches/uiprobe.js`, `tests/ui_transitions_test.js` |
| G1-16 | Android Auto에서 순정 화면으로 나올 때 목적 화면을 빨리 표시 | `aafade`를 기본 설치합니다. 확인된 네 방향(엔터테인먼트, 애플리케이션, 홈, 통화)의 예외에 순정 Fadeover를 지정했습니다. 종료 대기 방향은 순정 그대로 둡니다. CSS 이벤트를 재현하면 완료까지 400→200 ms입니다. 체감과 영상 표면 전환은 실차 확인 대상입니다. | `patches/ui_transitions.py`, README의 화면 전환 설명 |
| G1-6 | 메시지 순서 버그 | **오프라인 구현과 테스트 통과**, 실차 미검증 | `patches/websockets_isstack.py`, `tests/websockets_isstack_test.js` |
| G1-1c | SiriusXM을 끈 상태에서 음성 서비스 시작 지연 없애기 | **구현**(1.2.4, 선택 항목 `xmvoice`): 위성 라디오 음성 플러그인 두 개의 이름을 바꿔 로더가 읽지 않게 함. 실차 미검증 | §4 "음성 서비스 시작 지연", `car/lib.sh` `hide_state` |
| G1-7 | 부팅 단축 | 부팅 기록기 구현. 시각과 CPU 줄은 §7에 있습니다. | `car/profiler.sh` |
| G1-8 | 메모리 여유 확대 | 기준선 1회분 확보(여유 약 176 MB) | §1 |
| G1-9 후보 | CPU 코어 재배치 | 근거 확인(§2). 부팅 3분간 CPU: Opera 21 s, ffxread01 11.5 s, VBS 9.2 s, **jciCARPLAY 9.0 s**, vim_app 8.1 s, natp 7.9 s. CarPlay 끄기는 소유자 판단으로 하지 않음(과함). 코어 이동만 후보 | - |

## 4. G1-1, G1-2: 서비스 비활성화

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

### 음성 서비스 시작 지연 (2026-11-14, 항목 `xmvoice`)

- **증상**: 1단계에서 SiriusXM 서비스를 끄면 음성 서비스 jciVUI의 시작이 약 40초 늦어집니다. 플러그인 `vui_plugin_satradio.so`와 `vui_plugin_xmaudio.so`가 각각 XM 관리자를 1초 간격으로 20번 찾기 때문입니다(잠자는 시간이라 CPU는 쓰지 않습니다).
- **위험**: jciVUI는 `reset_board="yes" retry_count="0"`이고 시작 제한은 `<services>`의 기본값 45초입니다. SM 디컴파일로 읽은 경로는 "45초 안에 STARTED를 못 받으면 종료시키고, 워치독 핑을 멈춰 기기를 재시작"입니다(실행해 보지는 않음).
- **이 차의 수치**: 1단계 부팅 기록 38건 모두 41.5~44.1초(중앙값 42.0초)였고 가장 적게 남은 여유가 0.95초입니다. 부팅 1~50에서 SM이 일으킨 재시작은 0건입니다. Miatafy는 같은 조건에서 "약 2분 뒤 재시작, 네 번에 한 번"을 고쳤다고 적었습니다(ScreenTune 1.1.3).
- **고친 방법**: 두 파일을 같은 폴더 안에서 `vui_plugin_satradio.cmutune-off`, `vui_plugin_xmaudio.cmutune-off`로 이름만 바꿉니다. 로더는 이름에 `vui_plugin_`과 `.so`가 모두 들어 있는 파일을 읽으므로 새 이름에는 `.so`가 없어야 합니다(`.so_off`, `.so.off`는 여전히 읽힙니다). `Plugin_Enabled=False`는 읽는 코드가 없어 효과가 없습니다.
- **확인한 것**: 로더를 qemu-user로 따로 돌리면 로딩이 40.56초에서 0.28초가 되고 나머지 23개 플러그인은 그대로 등록됩니다(2026-11-10 조사). 차에서는 돌려 보지 않았습니다.
- **차에서 볼 것**: 부팅 기록의 jciVUI START→STARTED가 약 3초로 줄어드는지.

### 시동 경고 화면 (2026-11-14, 항목 `menus`)

- **1.2.3까지**: 타이머만 0 ms로 줄여서, 경고 글과 `AGREE` 버튼이 약 0.3~1.2초(추정) 보였다가 넘어갔습니다.
- **1.2.4부터**: `systemApp.js`의 `Disclaimer` 화면 정의에서 템플릿 한 줄(`Dialog3Tmplt`)을 같은 파일의 순정 `IntroAnimation`(로고 화면) 정의 7줄(`NoCtrlTmplt`, 로고 표면, 상태 바 없음)로 바꿉니다. 경고 글이 그려지지 않고 로고가 이어집니다.
- **그대로 둔 것**: 화면의 세 훅(표시됨, 사라짐, 화면 나감)과 그 안의 신호(`DisposeIntroVideo`, `Timeout`, `NotifyDisclaimerEnd`)의 순서, 0 ms와 1000 ms 타이머. MMUI가 넘어가지 않으면 1초마다 `Timeout`을 다시 보냅니다. `AGREE` 버튼은 없어집니다.
- **확인한 것(순정 코드)**: `Disclaimer`의 템플릿이나 컨트롤을 만지는 코드는 그 화면 정의 밖에 없습니다. 훅은 템플릿이 아니라 화면 이름으로 불립니다. 로고에서 들어오는 전환은 600 ms 크로스페이드에서 즉시 전환이 되고, 홈으로 나가는 전환은 이전과 같은 크로스페이드입니다.
- **차에서만 알 수 있는 것**: `DisposeIntroVideo` 뒤에 로고 표면이 내려가면 그 순간 검은 화면이나 멈춘 로고가 보일 수 있습니다. 전환이 약 0.6초 빨라진 데 대한 MMUI의 반응도 미확인입니다.
- **차의 레시피**: 로고 정의의 7줄은 레시피에 글자로 들어 있고, 차의 파일에 그 7줄이 각각 한 번씩 있는지 먼저 확인한 뒤 복사합니다(`tools/make_recipes.py`).
- MiatOff(GPL)의 같은 목적 수정은 참고하지 않았고, `NotifyDisclaimerEnd`를 앞당겨 보내는 방식도 쓰지 않았습니다.

### 라디오 자동 재생 (2026-11-14, 항목 `noradio`)

- **순정 동작**: 마지막 출처(예: 유선 Android Auto)가 시동 때 아직 없으면 MMUI의 시스템 UIA(`/jci/mmui/uia/libjciuiasystem.so`)가 출처 묶음별 타이머를 겁니다(USB A/B, CarPlay, Android Auto 60초 / AUX, CD 등 30초 / 블루투스 60~90초). "다시 연결 중" 창을 띄우고, 시간이 다 되면 그 전 출처나 마지막 방송(보통 FM)을 뒤에서 켭니다. 이 차 기록에서도 타이머 시작 60.1초 뒤 FM이 켜졌습니다.
- **수정**: `waitForReconnect`의 `tst r0, #0xcc000`(파일 오프셋 0x3bff0, `33 09 10 e3`)을 `tst r0, #0x4c000`(`13 09 10 e3`)으로 바꿉니다. 1바이트입니다. Android Auto(출처 번호 19)만 60초 묶음에서 빠져, 그 함수에 원래 있는 "타이머 없음" 반환(순정에서 AM/FM/DAB/위성 라디오가 타는 경로)을 탑니다. 타이머도 "다시 연결 중" 창도 없고, Android Auto가 기다리는 출처로 남아 있다가 나타나면 순정 코드가 활성화합니다.
- **범위를 Android Auto만으로 잡은 이유**: CarPlay(18)에는 타이머가 도는지에 따라 달라지는 가용성 처리(`uiaSystem_UpdateAvailableStatusWCP`)가 따로 있고 이 차에서는 쓰지도 시험하지도 못합니다. USB A/B는 순정대로 둡니다(마지막 출처가 USB 스틱이고 스틱이 없으면 60초 뒤 FM).
- **막지 못하는 것(순정 그대로)**: 재생 중 케이블이 빠지는 경우("No Resume")는 타이머 없이 바로 그 전 출처로 넘어갑니다. 기다리는 중에 엔터테인먼트 버튼을 누르면 쓸 수 있는 첫 출처(보통 FM)가 나옵니다. FM을 손으로 고르고 시동을 끄면 마지막 출처가 FM으로 저장돼 다음 시동에 FM이 나옵니다.
- **검증**: Codex와 별도 에이전트가 각각 순정 파일에서 수정 위치·인코딩·출처 번호·같은 상수의 다른 사용처(없음)를 다시 확인했습니다. qemu-user로 실제 라이브러리의 함수들을 순정과 수정본으로 돌려 8개 장면(마지막 출처가 Android Auto인 채 시작, 늦게 연결, 기다리는 중 FM 선택, 케이블 불안정 3회, 다른 자동 재생 출처 시작, 시동 끄기 저장 등)을 비교했고, 차이는 타이머·안내창·FM 전환이 없는 것뿐이었습니다. UIA 상태 기계와 GUI 전체는 돌리지 못했습니다(조사: `private/research/no-radio-autoplay-20261114`, `no-radio-autoplay-verify-20261114`).
- **차에서만 알 수 있는 것**: 기다리는 중에 폰이 붙었을 때 Android Auto 음악이 스스로 이어지는지(순정의 60초 창 안과 같은 경로이지만 재생 시작은 폰에 달려 있음), 기다리는 동안 전화·길 안내 소리, 엔터테인먼트 화면의 표시.
- **설치기**: 매니페스트 종류 `bin`. 레시피는 위치마다 `오프셋 원래바이트 새바이트`를 한 줄에 쓰며 마지막 줄은 `md5 원본md5 결과md5`입니다. 원본이 고정된 md5일 때만 `/tmp`의 사본에 바이트를 쓰고, 결과 md5가 맞을 때만 기존 경로(백업, 기록, 스테이징 후 rename, 재확인)로 교체합니다. 실행 중인 MMUI는 옛 파일을 계속 쓰고 다음 시동부터 적용됩니다. 그 사이 루트 파일시스템이 읽기 전용으로 돌아가지 못할 수 있습니다(삭제됐지만 사용 중인 파일). 설치 뒤에는 어차피 재시작하므로 터치 화면은 로그에만 남깁니다.
- **알려진 한계(이 차에는 해당 없음)**: DRIVE TOUCH가 없는 차에 처음 설치하면 같은 `INSTALL`에서 TouchTune이 마지막에 돕니다. 이때 루트가 읽기 전용으로 돌아가지 못한 상태라 TouchTune이 "최종 상태를 확인하지 못했다"는 창을 띄우고, 우리 화면이 45초를 기다린 뒤 재시작합니다. 설치는 끝난 상태입니다.
- **기록 없이 수정만 남은 경우**: 이 항목을 모르는 옛 USB(1.2.3 이하)로 `REMOVE`를 하면 기록과 백업은 지워지고 라이브러리는 수정된 채 남습니다. 새 USB는 파일이 정확히 우리 수정 결과일 때 역방향 수정으로 원본을 다시 만들어 백업·기록으로 삼습니다(`bin_adopt`). 그래서 다음 `INSTALL`이나 `REMOVE`가 정상적으로 다룹니다.
- **잘못됐을 때**: `mmui_config.xml`이 이 라이브러리를 `failaction="continue"`로 불러오므로, 파일이 깨지면 MMUI는 시스템 UIA 없이 뜨고 부팅 확인도 통과합니다. 그래서 md5 고정과 원자적 교체가 유일한 방어입니다. 이 항목만 끄는 메뉴나 표시 파일은 두지 않았습니다. 소리 동작이 마음에 들지 않으면 이 항목을 뺀 판을 내거나 `REMOVE`로 CMU TUNE 전체를 되돌립니다.
- **Miatafy와의 차이**: ScreenTune의 같은 기능은 USB와 CarPlay까지 포함하는 것으로 읽힙니다. 방식은 공개되지 않았습니다.

### CarPlay 서비스의 빈 대기 (2026-11-15, 항목 `cpidle`)

- **현상**: 아이폰을 한 번도 연결하지 않는 이 차에서 jciCARPLAY가 항상 한 코어의 약 5.8 %를 씁니다(부팅 기록 39건의 3분 시점 중앙값 9.2초, 그중 70 %가 커널 시간). `blmjcicarplay.so`의 `IntervalThread::run()`(0xcd5f4)이 다음 기한까지 `usleep(1000)`과 `clock_gettime`으로 기다리는데, 이런 스레드 넷이 서비스와 함께 뜹니다(오디오 관리 확인 1 ms, 기기 관리 확인 10 ms, SM 핑 1000 ms, GPS 문장 가져오기 1000 ms). 초당 약 4000번 깨어나는 것이 원인이라는 것은 추정이고(차의 스레드 기록에 정확히 4개가 `hrtimer_nanosleep`에 있음), 다음 부팅 기록의 CPU 시간이 확인해 줍니다.
- **끄지 않는 이유**: jciCARPLAY를 끄면 블루투스 911 지원 서비스(jcibteca)가 빈 응답을 확인 없이 읽다가 죽고(디스어셈블리로 읽은 것), 일곱 번째에 기기가 재시작합니다. 얻는 것도 Android Auto가 쓸 수 있게 되는 시각에는 약 0초입니다(조사: `private/research/tuning-carplay-20261114`).
- **수정**: 0xcd79c `mov r0,#1000` → `mov r0,#10240`(usleep 인자), 0x698e8 `mov r1,#1` → `mov r1,#10`(오디오 관리 확인 간격). 3바이트입니다.
- **달라지는 것**: 깨어나는 횟수가 스레드당 초당 약 1000번에서 약 96번이 됩니다(qemu-user로 실제 `run()`을 돌려 잰 값). 오디오 관리 확인 주기는 1 ms에서 10 ms로 바뀌고, 나머지 주기적인 일은 기존 주기와 밀린 기한을 하나씩 따라잡는 동작을 유지합니다. 시간 제한(1.5초, 6초, 세션 중 3초·5초)은 시계를 읽어 판정하므로 길이는 그대로이고 최대 약 14 ms 늦게 발동합니다. 스레드를 멈출 때 최대 약 10 ms가 걸립니다(이전 약 1 ms). SM 핑은 88.9초 여유 중 약 10 ms를 더 씁니다. 소리·영상·터치 경로는 이 스레드를 쓰지 않습니다.
- **검증**: Codex와 별도 에이전트가 각각 순정 파일에서 두 위치와 인코딩, `run()`의 논리, `begin()` 호출 아홉 곳과 각 시간 제한을 다시 확인했습니다. CarPlay를 실제로 연결한 동작은 시험하지 못했습니다.
- **기대(추정)**: 한 코어의 5.8 % → 약 0.6 %. 3분 시점의 jciCARPLAY CPU가 9.2초에서 약 1.5~2초로 줄면 맞은 것이고, 5초 넘게 남으면 원인 추정이 틀린 것입니다.
- **설치기**: `bin` 레시피가 한 파일의 여러 곳을 고칩니다(곳마다 `오프셋 원래바이트 새바이트` 한 줄, 마지막에 `md5 원본 결과`). 모든 곳의 원래 바이트를 확인한 뒤에야 사본에 씁니다. 자동 확인은 MMUI와 Opera가 같은 PID로 60초 유지되고 Opera의 화면 완료 기록이 있어야 하며 기한은 부팅 후 300초입니다(터치로도 확인). 확인 없는 부팅이 두 번 이어지면 세 번째 부팅 시작에서 원래 파일로 되돌립니다(적용은 그다음 부팅). 따라서 부팅 초기에 UI가 계속 죽는 경우만 잡고, 나중에 생기는 이상은 `REMOVE`로 되돌립니다.

### 빈 두 번째 USB 버스의 끝없는 복구 (2026-11-25, 항목 `usbquiet`)

- **현상**: 순정 USB 관리자(`/jci/usbmgr/svcjciusbmgr.so`, 서비스 jciUSBMGR)는 핑(약 1.1초)마다 아래에 허브가 없는 루트 허브를 셉니다. 다섯 번째마다 그 루트 허브를 "복구"합니다(unbind, 세 주기 대기, bind). 그리고 처음부터 다시 셉니다, 끝없이. 이 차의 두 번째 버스(usb2)에는 아무것도 없으므로 5.5초마다 unbind·bind가 되풀이됩니다. 한 시간에 약 670번이고, 2026-11-24 주행에서 남은 커널 로그의 74 %, 플래시 오류 기록의 56 %가 이것이었습니다.
- **차주 결정**: 영구히 끄지 않습니다. "처음 몇 번 해 보고 멈춤". 장치를 바꾼 차(버스 2에 허브가 있는 차)는 그대로 정상 동작해야 하고, 부팅을 넘어 기억하는 것은 없어야 합니다.
- **수정**: 버스 1 외의 루트 허브가 허브 없이 카운트다운을 다 쓰면 순정 복구를 받되 시도 횟수를 하나 씁니다. 세 번을 다 쓴 뒤 네 번째로 카운트다운이 끝나면 USB 관리자가 한 줄을 쓰고 그 루트 허브를 그대로 둡니다. 순정의 `[%d] %s has inconsistent children, recovery is needed ...` 자리에 같은 태그(`CPP_USBMGR`)·출처 줄(`UsbMgrUSBDeviceHub.cpp`, `Ping 740`)로, Info 수준으로 씁니다.
  `{DeviceHubRoot} <0x02000001 <Freescale On-Chip EHCI Host Controller>> still has no hub after 3 tries, recovery stopped ...`
  상태는 루트 허브 객체가 이미 가진 두 카운터뿐입니다(파일·새 저장소 없음). 새 코드는 `patches/usbmgr_bounded_recovery.S`이고 함수가 쓰던 자리에 들어갑니다.
- **왜 세 번**: 순정 허브가 이미 가진 재시도 상수가 3입니다(루트 허브마다 있는 두 번째 카운터. 순정은 채우기만 하고 읽지 않음). 설계안 넷(hy4, fable, opus, codex)이 모두 3을 골랐습니다. 처음 세 번은 순정과 같으므로, 버스 2에 허브가 늦게 붙는 장치도 순정이 주던 기회를 그대로 받습니다.
- **스스로 되돌아오는 경우**: 그 버스에 허브가 나타나면(정상 핑) 두 카운터가 다시 차고 순정 동작으로 돌아갑니다. 허브가 다시 사라지면 다시 세 번입니다. ACC를 끄면(PingStop) 다시 차고, 다음 부팅은 처음부터입니다. 복구 모드가 꺼져 있는 동안(`USBSetRcvrMode`)은 순정도 아무것도 하지 않으므로 세지 않습니다. 버스 1(USB 단자)은 세지 않고 순정대로 끝없이 복구합니다.
- **로그에서 보이는 것**: 부팅마다(ACC 켤 때마다) 커널의 usb2 unbind·bind 묶음이 세 번 나오고, 그 뒤 USB 관리자의 위 한 줄이 한 번 나옵니다. 그 뒤로는 usb2 줄이 없습니다. 이 줄은 순정 로거(`libjcicommon.so`의 `COMMON_Log_Write`)가 syslog로 보냅니다. 시험에서 순정 로거가 그린 모양은 `[…], CPP_USBMGR, <pid>, <프로세스>, <tid>, Info, UsbMgrUSBDeviceHub.cpp, Ping 740, {DeviceHubRoot} <0x02000001 …> still has no hub after 3 tries, recovery stopped ...`입니다. Info 줄이므로 RAM 기록(`running_log`)에 남고 플래시 오류 기록에는 가지 않습니다(순정 `f_errors`는 오류 수준만 받음).
- **검증**(`tests/usbquiet_test.py`, qemu-user): 순정과 수정본의 실제 코드를 나란히 돌립니다. 장치 트리 핑, 루트 허브의 Ping·PingStop, 연결 상태 관리자(`AddRecoveryCycle`, `DoRecoveryCycle`, `SetRecoveryMode`), unbind 전략입니다. 29개 장면(이 차처럼 70핑 동안 빈 버스 2, 늦게 붙는 허브, 나중에 망가지는 허브, ACC 끄기, 복구 모드 끄기, 디버그 파일, 버스 1 실패, 버스 체계 0·1, 무작위 12개)에서 매 핑이 순정·수정 상태 기계 모형과 같고, 버스 1은 두 사본이 같고, 수정본은 제 두 줄 외에 아무 활동도 더하지 않습니다. 이 차의 장면에서 순정은 70핑에 13번 unbind, 수정본은 3번 뒤 한 줄, 그 뒤 50핑 동안 버스 2에 아무 일도 없습니다. 수정본은 SM처럼 `dlopen`(RTLD_NOW, 순정 라이브러리들)으로 올라오고, 레시피는 `.S`를 m3 도구로 조립한 결과와 바이트까지 같습니다.
- **확인하지 못한 것**: 실제 USB 하드웨어와 커널의 unbind/bind(시험에서는 기록만 함), D-Bus 쪽 알림(`OnErrorStatusNotify` 등은 기록만), 실차의 한 시간 동안의 감소량. 다음 주행 기록에서 usb2 줄이 부팅마다 세 묶음 뒤 멈추고 위 한 줄이 한 번 보이면 맞은 것입니다.
- **잘못됐을 때**: jciUSBMGR는 `reset_board="yes"`이므로 이 서비스가 죽으면 기기가 재시작합니다. 그래서 이 항목은 다른 선택 항목처럼 `car/boot.sh`의 자동 복구 목록에 있습니다. 확인 없이 두 번 부팅하면 세 번째 부팅이 이 라이브러리도 순정으로 되돌립니다. `REMOVE`도 되돌리고, 기록 없이 수정만 남은 파일은 46줄을 거꾸로 적용해 원본을 다시 만듭니다(`bin_adopt`).
- **설치기**: 다른 `bin` 항목과 같습니다. 원본 md5, 46줄의 원래 바이트(바뀌는 280바이트만), 결과 md5가 모두 맞을 때만 사본을 만들어 교체합니다. 기본 설치에서 켜집니다(메뉴 선택 없음). 1.2.10 이하에서 올리는 차는 다음 `INSTALL`에서 켜지고, 실행 중인 USB 관리자는 다음 부팅부터 새 파일을 씁니다.

### Wi-Fi 드라이버 선택기 (2026-11-25, 항목 `radio`)

- **왜**: 차의 Wi-Fi 펌웨어는 블루투스 공존 상태에서 폰 몫의 프레임을 쥔 채 비콘의 트래픽 표시를 비워 보낼 수 있습니다(순정 펌웨어를 실행해 확인). 도로에서 실제로 그러는지는 그 상태 값이 펌웨어 메모리에만 있어 아직 모릅니다. 다음 주행에서 보려면 무선 데몬이 드라이버를 통해 펌웨어 값 몇 개를 읽어야 하고, 그러려면 부팅 때 순정 드라이버 대신 진단 사본을 올려야 합니다. 이 항목은 그 선택과, 스스로 순정으로 돌아오는 안전장치입니다.
- **선택 지점**: CMU TUNE의 부팅 훅(`stage_1.sh` → `boot.sh`)은 뒤에서 돌아 무선 드라이버 적재 순서를 정할 수 없습니다. 순정 `/jci/scripts/start_wifi.sh`에서 `wl12xx.ko`를 넣는 줄을 교체합니다(`patches/radio_select.py`, 레시피 `startwifi.txt`). 순정 스크립트가 먼저 `compat`·`cfg80211`·`mac80211`을 적재합니다. `wl12xx`가 `live`이면 이어서 기존 `wl12xx_sdio` 적재와 `ifconfig wlan0 up`을 실행합니다.
  - **R1. 진단 초기화가 커널에서 진행 중이지 않으면 순정 Wi-Fi 시작 결정의 상한은 18초입니다.** 첫 세 모듈 뒤부터 원래 셸이 `/proc/uptime`으로 시간을 잽니다. 17.5초부터 결과를 거절하고, 시계가 뒤로 가거나 읽히지 않아도 순정을 선택합니다. 커널 상태를 읽는 작업은 최대 0.2초 기다립니다. sysfs 읽기가 멈추면 진단 사본을 거절하고 순정 경로에서 `/proc/modules`의 상태도 확인합니다. 두 곳에서 상태를 확인할 수 없고 이름이 남아 있으면 회복 기한까지 기다립니다. 이미 종료된 작업만 회수합니다. 순정 삽입 자체에 걸리는 시간은 순정 부팅에도 필요합니다.
  - **R3. 같은 부팅에서 회복할 기한은 첫 세 모듈 적재 뒤 35초입니다.** 모듈 이름이 비어 있으면 원래 셸이 순정 `insmod`를 실행합니다. 커널이 이름을 차지하고 초기화 중이면 같은 셸이 남은 시간 동안 1초 간격으로 확인합니다. 시계가 같은 값을 되풀이해도 대기 시간을 늘리지 않습니다. 늦게 `live`가 되면 이미 올라간 모듈을 유지하고 SDIO와 인터페이스 설정을 한 번 실행하며 `reason=late`, `fw=unknown`으로 비교에서 제외합니다. 두 번의 확인 사이에 이름이 풀리면 순정 모듈을 넣습니다. 그사이 다른 삽입이 이름을 차지해 순정 삽입이 실패하면 상태를 다시 확인하여 같은 부팅에서 회복합니다. 35초에도 이름이 묶여 있으면 SDIO와 준비 표시 전에 끝냅니다. 순정 서비스 제한까지 약 10초를 남기는 값이며, 무선 데몬의 별도 60초 제한도 고려했습니다.
  - **차량에서 남는 경우**. 커널에서 돌아오지 않는 초기화는 그 부팅의 Wi-Fi와 무선 Android Auto를 사용할 수 없게 합니다. 유선 USB Android Auto는 이 경로를 사용하지 않습니다. 35초가 지난 뒤 완료되는 초기화도 그 부팅에서는 같은 결과입니다. 진단 사본의 모듈 초기화 코드는 순정과 같으며 이 단계에서는 추가한 진단 코드가 실행되지 않습니다. 시스템 VM은 순정 커널이 사본을 실제로 적재하는지 확인합니다. 미완료 초기화를 기록하면 다음 부팅부터 순정을 사용합니다. 소유자가 TOOLS의 REINSTALL을 선택하면 다시 시도합니다.
  - **R4. 설치기 잠금**. 선택기와 플래시 작업은 설치기 잠금 서술자를 보유하지 않습니다.
- **준비 표시를 기다리는 서비스**. 차량의 순정 `sm.conf`에서 프로세스의 시작 제한은 45초이며, `start_wifi`의 재시도 횟수는 0입니다. 네트워크 서비스 `NMS_svc`는 `start_wifi`에 의존합니다. 순정 스크립트는 SDIO 적재와 `ifconfig wlan0 up` 뒤에 명령의 성공 여부와 관계없이 `/var/run/start_wifi_ready`를 만듭니다. 따라서 이 표시는 스크립트가 거기까지 진행했다는 뜻입니다. 무선 데몬은 선택 결과와 준비 표시를 감시하며 감시를 시작한 직후에도 다시 확인합니다. 자신의 시작 시각에서 60초가 지나면 대기를 끝내고 확인하지 못한 이미지를 비교에서 제외합니다(`waa/daemon/main.c`, `waa/daemon/arm.c`).
- **보정 부팅**: 순정 `check-config.sh`의 보정 분기는 `wl12xx`를 스스로 올립니다. 그 앞에 한 줄(레시피 `checkconfig.txt`)이 이 부팅의 **첫** 확인 때 보정 파일이 있었는지를 `/tmp/cmutune-radio-cfg`에 남기고, 선택기는 첫 확인에서 파일이 없던 부팅을 끝까지 순정으로 둡니다. 이 펌웨어의 스크립트·`sm.conf`·차 로그에서 `check-config.sh`를 부르는 곳을 찾지 못했으므로, 흔적이 없는 부팅은 선택기가 보정 파일(`/config-mfg/wl1271-nvs.bin`)을 직접 확인합니다(Codex 설계는 흔적이 없으면 무조건 순정이었는데, 그러면 이 기능이 영영 꺼질 수 있어 바꿨습니다).
- **입장 기록**(`/data_persist/cmu-tune/radio/state`, 버전 2는 9줄, 마지막 줄이 앞 8줄의 md5): 마지막 시도의 부팅 ID, 확인되지 않은 시도 수, 은퇴 여부, 순정 모듈과 사본의 md5, 직전 시도의 이미지와 한 번 미확인으로 끝난 이미지입니다. 이전 7줄 기록에는 이미지 이력이 없습니다. 새 시도는 같은 형식의 `prepared`에 준비합니다. 삽입 전 준비 쓰기가 중단되면 시도 횟수는 그대로입니다. 삽입을 맡은 자식 프로세스가 `prepared`를 `initializing`으로 옮기고 디렉터리를 fsync한 뒤 `insmod`를 호출합니다. 호출 전에 선택기가 종료된 것을 확인하면 중단 기록을 지웁니다. 호출이 성공하거나 거절되어 결과를 기록할 수 있으면 `initializing`을 `state`로 옮겨 한 번을 셉니다. 호출 직후 선택기가 종료되어도 `initializing`이 남아 다음 부팅은 순정입니다. 인계 기록을 남긴 직후 커널 호출 전에 기기 전원이 끊기면 호출 여부를 확인할 수 없으므로 이때도 순정을 사용합니다. 무선 데몬이 AP가 켜지고, 모듈의 정체 확인 값이 맞고, 폰과 양방향으로 데이터가 오간 것을 본 그 부팅에 `radio/confirm`(`boot=<부팅 ID>`)을 쓰면 이후 입장 기록을 읽는 선택기가 확인된 시도의 빚을 메모리에서 지우고 다음 시도 기록에 반영합니다. 확인 없는 시도가 두 번이면 그 뒤로 계속 순정(`retired=two-unconfirmed`)입니다. TOOLS의 REINSTALL이 성공하면 시도 횟수와 실패 이미지 이력을 초기화하며 REMOVE는 기록을 지웁니다. 기록을 읽을 수 없거나 md5가 다르거나 무선 Android Auto가 꺼져 있거나 잠금이 잡히면 진단 사본을 새로 넣지 않습니다. 이미 올라간 모듈은 그대로 두며 같은 부팅의 재실행은 기존 진단 모듈과 보고를 보존할 수 있습니다. 이 경우 새 시도를 세지 않습니다. 사본 삽입에 실패하거나 폰 없이 끝난 부팅도 시도로 셉니다. 새 시도의 입장 기록에는 삽입 전에 `fw=stock`을 쓰며, 삽입이 거절되어도 시도 수를 유지합니다. 선택기의 결과 보고에서는 순정 펌웨어를 확인할 수 없으면 `fw=unknown`을 씁니다. 기존 모듈의 보고가 없거나 다른 도구의 펌웨어가 검색 경로에 있으면 `fw=unknown`으로 보고합니다.
- **설치와 제거**: INSTALL은 순정 Wi-Fi 스크립트 두 개에 선택기를 연결하고 진단 사본을 준비합니다.
  이전 판의 펌웨어 요청, 시험 기록과 CMU TUNE 소유 검색 경로를 정리합니다.
  AA TOUCH 추가를 위해 CMU TUNE을 잠시 끄는 동안에도 진단 드라이버의 입장 기록은 보관합니다.
  REINSTALL은 진단 사본의 새 시도 두 번을 허용합니다. REMOVE와 자동 복구는 먼저 입장을 차단하고
  CMU TUNE 소유 스크립트를 복원합니다. 다른 도구의 파일과 마운트는 보존합니다. 이전 바인드를
  해제할 수 없으면 정리 기록을 보관하고, 그 바인드가 노출하는 우리 펌웨어는 검색 경로에서 치웁니다.
- **진단 사본**(`patches/wl12xx_diag.s`, `patches/wl12xx_diag.py`): 순정 `wl12xx.ko`는 싣지 않습니다. `INSTALL`이 차의 순정 모듈(md5 고정)에서 `car/lib.sh grow_edit`로 `radio/wl12xx-diag.ko`를 만듭니다. 레시피 `recipes/wl12xx-diag.grow`에는 오프셋·길이·md5와 작은 바이트 수정(원래 바이트 확인)만, `recipes/wl12xx-diag.ours`에는 우리 코드(고정 툴체인으로 어셈블)와 재배치 레코드만 있습니다. 사본 = 순정 파일 + 끝에 붙인 새 `.text`(순정 `.text` 뒤에 우리 코드)와 새 `.rel.text`(순정 레코드 하나를 뺀 것 + 우리 것), 섹션 헤더가 새 둘을 가리키고, 순정 명령어 여섯 곳이 우리 코드로 분기하며, `.devinit.text` 명령어 둘이 드라이버 내부 메모리를 3,392바이트 더 잡습니다. 더하는 것: (a) testmode 선택자 0xf0–0xf8이 펌웨어의 고정 칸 하나씩을 `CMD_READ_MEMORY`로 읽음(공존 게이트, 장치 시계, 마지막 해제, 무장, 비콘 실패 연속, 필터 전 입력, 로컬 요청, 코드 낱말 두 개). 호출자가 주소나 폭을 전달할 수 없으며 캐시된 이미지의 길이와 내용이 맞을 때만 읽습니다. 그 범위 밖의 ACX 요청은 순정 함수에 전달합니다. (b) 호스트가 잰 프레임 체류 시간, 가장 오래 기다리는 프레임의 나이, 완료 결과별 개수, (c) 절전 비트맵과 상태 일련번호·시각 — (b)(c)는 읽기 전용 debugfs `ieee80211/<phy>/wl12xx/txdiag_v2`(열 때 1,672바이트 이상을 요청하면 이력 포함 1,672바이트, 132~1,671바이트를 요청하면 앞 132바이트), 캐시된 펌웨어 확인 값(0x103은 순정 또는 psi, 0x203은 tim)을 포함합니다. 드라이버 뮤텍스를 잡은 상태에서 현재 구간을 스냅숏으로 저장하고 다음 구간을 시작합니다. 사용자 공간 복사 중에 들어온 완료는 새 구간에 누적하며, 복사가 실패하면 기존 스냅숏을 다음 읽기에 전달합니다. (d) add-peer 명령이 성공할 때마다 폰이 협상한 값(HLID, AID, AC 네 바이트, 최대 SP, WME)을 커널 로그 한 줄로. 순정 경로의 상태·호출·버스 통신은 그대로입니다(`tests/wl12xx_diag_test.py`가 순정과 사본의 루틴을 ARM 에뮬레이터에서 같은 입력으로 나란히 실행). `tests/radio_vm_test.py`는 시스템 VM(순정 3.0.35 커널, QEMU sabrelite)에서 레시피를 적용한 순정 `start_wifi.sh`가 선택기를 거쳐 사본을 올리는지(Live, 시도가 먼저 기록됨, 스크립트가 끝까지 감) 봅니다. 카드가 없어 장치 탐색·debugfs 노드·실제 버스 시간·드라이버 뮤텍스 점유 시간은 VM으로 확인할 수 없습니다.
- **펌웨어 확인**: 선택기의 `fw=stock` 또는 `fw=unknown` 보고와 칩의 두 코드 낱말을
  저널의 `radio_pick`에서 비교할 수 있습니다. 순정 펌웨어의 예상 값은
  `fwid=80caf080/d0582801`이며, 확인 근거는 `ident=`에 기록합니다. 나중에 기록되는
  `radio_identity` 행이 첫 `radio_pick`의 확인 결과를 보완할 수 있습니다.
  부팅에 쓰인 이미지의 확인 절차와 나머지 측정 행은 무선 데몬 안내서에 있습니다.
- **검증**에 사용하는 `tests/radio_pick_test.sh`는 차의 BusyBox 1.19.2에서 순정 스크립트의 편집 결과를 실행합니다. `tests/radio_fault_matrix.py`는 실제 선택기의 기록 쓰기, fsync, 해시, 삽입, 보고 경계에서 프로세스를 중단하고 풀어 줍니다. 각 경계의 앞뒤에서 순정 결정 시간, 준비 표시, 초기화 상태, 도우미의 이미지와 잠금을 확인합니다. 대부분은 단조 시계를 19초 전진시킵니다. 해시·fsync·삽입·결과 제출 시험에서는 실제 시간을 쓰고 도우미를 19초 넘게 정지시킵니다. SIGKILL이 보류된 동안에도 원래 셸이 진행하는지, 도우미를 풀고 2초 뒤에도 같은 이미지와 결과가 보이는지 검사합니다. `tests/car_fixture_test.sh`는 재설치와 제거, 자동 복구를 확인합니다. `tests/radio_vm_test.py`는 순정 커널과 펌웨어 도우미에서 적재와 바이트 전달을 확인합니다. eMMC가 실제로 멎는 상황과 SDIO 칩의 부팅은 차량 확인이 필요합니다.

### 무선 Android Auto 오디오

AAC 디코더는 디코딩한 PCM을 순정 플레이어에 직접 전달합니다. `agap`은 미디어 입력 간격과 해당 구간의 길이 합계(`ms`)를 기록합니다. 스피커에서 실제로 소리가 난 시간은 이 값으로 알 수 없습니다.

### Miatafy 기준선과 비교
- Miatafy가 밝힌 절감량은 테스트 장비 기준입니다.
  - SiriusXM 46.0 MB, Aha 6.9 MB, Pandora 6.3 MB, Stitcher 5.8 MB, DAB 5.5 MB
  - 공용 보조 프로세스 최대 12.7 MB
  - 런타임 분석 문서 기준: 레거시 스트리밍 합계 약 39 MB, 위성라디오 약 47 MB
- TV, DVD 절감량은 공개되지 않았습니다.
- 이 차의 실제 절감량은 실차에서 측정해야 합니다(§7). 이 차의 진단 스냅샷은 서비스별 RSS가 아닌 VSZ만 담고 있습니다.

## 5. G1-4: 로그 (대상만 확인)

- 순정 로그 경로는 다음과 같습니다.
  - 각 프로세스 → syslog-ng
  - syslog-ng의 출력 대상: RAM 로그(`/var/log/running_log`, 512 KB 회전), 오류 로그(`/data_persist/log/error_logs`, 2 MB 회전), **시리얼 콘솔 `/dev/console`**
- 전역 로그 레벨은 `/config/common/log/settings.txt`의 `COMMON_LOG_LEVEL=Info`입니다. `jci-log.sh level`과 `jci-log.sh console disable` 명령이 있습니다.
- `audioMgr.lua`와 `audioAmp.lua`가 `-vvv`(최대 상세 로그)로 실행됩니다(sm.conf 인자).
- 이 차 오류 로그의 최다 발생원은 `VBS_BUS_VDT`(534/1087줄, "Received Invalid DID = 0")입니다. RAM 로그의 최다 발생원은 `GUI_SCHEDMAINT`, `VWM`입니다.
- 나머지 후보 조치와 구현 상태:
  - 레벨을 Warn으로 낮추기
  - 시리얼 콘솔 출력 끄기는 `console` 항목으로 구현했습니다(§3).
  - audio Lua의 `-vvv` 제거
- 효과는 실차에서 측정해야 합니다(syslog-ng CPU 사용률, 메모리).

## 6. G1-5: Opera 캐시 (대상만 확인)

- 설정 파일: `/jci/opera/opera_home/opera.ini`
- 순정 값:
  - `[Cache] Figure=8000`, `Document=1000` (KB)
  - `[Disk Cache] Enabled=0`
  - `[User Prefs] Video RAM Limit=98304`
- Miatafy가 말한 "캐시 확대"는 `[Cache]` 값을 올리는 것으로 추정됩니다. 이 프로젝트의 `cache` 항목을 적용하면 Figure=16000, Document=2000 KB입니다(§3).

## 7. 측정과 실차 적용 (v0.1.2 실차 설치 확인, 2026-11-01)

실차 절차: [FIELD_PHASE1_KO.md](FIELD_PHASE1_KO.md). 차에서는 USB를 꽂고 화면 버튼만 씁니다(`car/touch.sh`).
- 호스트 fixture: 메뉴 엔진 100/100(busybox 99, 동시 수정 시험 1건은 sync 내장이라 생략), 터치 75/75(busybox 74, sleep 대역 시험 1건 생략), 화면 JS 패치 15/15, 릴리즈 빌드 21/21.
- **첫 실차 실행 (v0.1.2, 2026-11-01)**: 설치, mazda-aa-dr 재설치, 재시작, 화면 확인까지 모두 성공했습니다.
  - 다음 부팅에서 SM이 mazda-aa-dr의 trial 설정으로 떴고, 수집기도 실행됐습니다.
  - 부팅 1회씩 비교(참고용, SM 이벤트 기준): MMUI STARTED 25.0 → 23.0 s, aap_service 시작 40.9 → 38.5 s, 3분 시점 MemFree 145 → 246 MB, 태스크 1550 → 1334, 1분 부하 10.1 → 6.8.
  - 정정(2026-11-02): 처음 적었던 "aap_service 59.5 → 47.8 s"는 프로파일러 milestone 값이었습니다. 프로파일러의 `ps` 폴링이 부하 때문에 약 22초부터 25초가량 멈춰서, MMUI 이후 milestone이 한 시점(47.7~48.0 s, 순정 59.4~59.7 s)에 몰려 찍혔습니다. 실제 시작 시각은 `/tmp/smevents.txt`(SM 이벤트)를 봐야 합니다. §10 참고.
  - UI가 내부 용어를 드러내고 단계가 많아 쓰기 어려웠습니다. 그래서 v0.2.0에서 화면을 `INSTALL`/`REMOVE` 한 번으로 바꿨습니다. 측정 켜기, mazda-aa-dr 업데이트와 재등록, 재시작이 모두 그 버튼 뒤에서 처리됩니다.

- **실패 복구(v0.1.1)**:
  - 핵심 파일은 전부 적용되거나 전부 원본으로 남도록 설계했습니다. 변경 전에 payload, 백업, syslog 형태를 모두 검사합니다. 전원이 끊기거나 되돌리기가 실패하면 mixed로 남을 수 있습니다(아래 FIX). 선택 항목은 따로 적용되며 실패 항목은 경고와 함께 이전 상태로 남습니다.
  - 중간에 실패하면 바꾼 파일을 백업으로 되돌립니다. 결과는 파일 해시를 다시 읽어 판단합니다.
  - 중단된 상태(mixed)는 터치 화면의 `FIX`로 복구합니다(v0.1.x는 `RESTORE`).
- **화면 확인(v0.1.1)**: 아래 둘 중 하나를 만족해야 자동 복구 대기를 해제합니다.
  - 자동 확인은 부팅 후 300초 안에 두 조건을 모두 확인합니다. MMUI와 Opera가 각각 같은 PID로 60초 연속 유지되고, 해당 Opera가 첫 화면 전환을 마치고 화면을 표시한 뒤 남기는 `InitializeGuiComplete` 줄이 있어야 합니다. Opera가 다시 시작하면 새 PID의 기록이 필요합니다.
  - 프로파일러는 이번 부팅의 RAM 로그(`/var/log/running_log/log`)와 512 KiB마다 회전하는 압축 파일을 읽습니다. 설치 버전과 UI 항목 유무에 관계없이 순정 GUI가 남기는 줄이므로 기존 설치의 확인 대기 횟수도 이어받습니다. 기한 내에 확인하지 못하면 부팅 기록의 `unconfirmed` 줄에 `missing=pids`(PID 유지 시간 부족), `missing=gui`(화면 완료 기록 없음), 또는 `missing=pids+gui`를 남깁니다.
  - 1단계로 부팅한 뒤 사용자가 터치 창의 오른쪽 또는 가운데 버튼을 누르거나, 왼쪽 버튼을 2초 이상 떠 있던 창에서 누릅니다(v0.2.0).
  - 자동 복구가 이미 시작됐으면(probation 3 이상) 화면 확인으로는 해제하지 않습니다. 복구가 끝나야 해제되므로, 끝나지 못한 복구는 매 부팅 다시 시도합니다(v0.1.2).

- **측정 도구**: Miatafy 방식과 같은 경량 프로파일러를 만듭니다.
  - 부팅 기록에는 SM 서비스 사건과 순정 로그에서 찾은 AA 연결 시각이 들어갑니다. 설치 확인 중에는 Opera의 첫 전환 완료를 관측합니다. 터치가 가능해진 순간 자체는 기록하지 않습니다.
  - 부팅 약 3분 뒤 메모리, 프로세스, 부하 스냅샷을 남깁니다.
  - 순정 상태 N회, 최적화 상태 N회를 같은 차에서 측정해 비교합니다.
- **차에서 편집 (v0.4.0)**: 완성본 파일을 바꿔 넣는 대신, 차가 자기 파일에 레시피를 적용합니다.
  - 편집기: `car/smedit.awk`(서비스 레시피), `car/textedit.awk`(정확한 줄 편집). 차와 같은 BusyBox 1.19.2 awk(qemu-arm)로도 시험합니다.
  - 빌드는 레시피가 기존 호스트 패처와 바이트 단위로 같은 결과를 내는지 검증합니다(`tests/recipe_test.sh`).
  - 차에는 대상마다 원본 백업과 기록(`/data_persist/cmu-tune/applied/*.rec`: 원본 해시, 쓴 해시, 레시피 해시)을 남깁니다. 업데이트는 원본에 새 레시피를 다시 적용합니다.
  - 0.1.x~0.3.0 설치본은 `car/legacy.txt`와 그 릴리즈가 남긴 런타임 manifest로 알아보고 이어받습니다.
- **적용 방식**: mazda-aa-dr 설치 프로그램과 같은 규칙을 따릅니다.
  - 펌웨어를 확인한 뒤에만 수정합니다.
  - 해시와 함께 백업합니다.
  - 동시 수정을 검사합니다.
  - 되돌리기 메뉴를 둡니다.
- **mazda-aa-dr과의 순서**:
  - mazda-aa-dr guard는 순정 `sm.conf`의 해시를 고정해 둡니다(`normal.source.sha256`). 그래서 `sm.conf`를 바꾸면 다음 부팅에 `baseline_edited`로 판단해 스스로 꺼집니다(fail-closed).
  - 통합 INSTALL이 최적화를 적용한 뒤 AA DR을 자동으로 맞춥니다. 기준선만 달라졌으면 다시 등록하고, 새 설치·업데이트·복구가 필요하면 AA DR 메뉴 1을 내부에서 실행합니다.
  - AA DR 제거는 무선 수집을 멈추고 자체 활성 설정·시작 항목·프리로드 표시를 정리합니다. CMU TUNE의 최적화는 보존하고 AA DR 기록·백업은 별도 삭제 전까지 남깁니다.
  - mazda-aa-dr의 펌웨어 고정 목록(`firmware.sha256`)은 AA와 LDS 바이너리 10개뿐입니다. `Websockets.js`, `opera.ini`, 로그 설정과 겹치지 않습니다.

### 부팅 기록기를 가볍게 (2026-11-15, 1.2.4)

- **이전**: 매 부팅 150초까지(확인 중인 부팅은 300초까지) 1초마다 `ps` 한 번과 `echo|tr` 약 14번을 돌려 `milestone` 줄을 남겼습니다. 이 값은 부하 때문에 0.6~47초 늦게 찍혀 쓸 수 없었고(중앙값 약 5초), 정확한 시작 시각은 같은 기록의 SM 이벤트에 이미 있습니다. `ps` 결과가 실제로 필요한 곳은 설치 직후의 UI 확인뿐입니다.
- **이제**: 확인할 것이 없는 부팅(probation 없음)에서는 감시를 하지 않고 60초(코어별 CPU 읽기)와 180초(스냅숏)까지 잡니다. 확인 중인 부팅에서는 1초마다 UI 프로세스를 확인하고, Opera의 화면 완료 줄을 찾은 뒤에는 같은 PID의 로그를 다시 읽지 않습니다. 확인되거나 300초가 되면 감시를 멈춥니다. `milestone` 줄은 없어지고 `milestones=smevents` 한 줄이 대신 들어갑니다.
- **호스트 픽스처에서 잰 값**: 평소 부팅에서 실행한 명령 4673 → 208개, `ps` 140 → 1번.
- **부팅 기록 줄**(시각은 가동 시간 초): start는 시작, mid는 약 60초, snapshot은 약 180초 또는 이른 SAVE LOGS 요청 시점입니다. after_snapshot과 end는 각각 스냅숏 뒤와 뒷정리 뒤입니다.
  - `cpu_stat start|mid|snapshot <t> cpu0 …` / `cpu1 …`: `/proc/stat`의 코어별 누적값(1/100초). 두 번 읽은 차이로 코어별 사용률을 냅니다.
  - `self_cpu before_snapshot|after_snapshot|end <t> utime= stime= cutime= cstime=`: 기록기 자신과 그것이 실행한 명령의 CPU. 차이로 스냅숏과 뒷정리의 비용을 봅니다.
  - `oem_scan=<n> archives … clock_minus_uptime=<s>`: 읽은 순정 running 로그 묶음 수와, 시스템 시계에서 가동 시간을 뺀 값(차에서는 약 0이라 아래 `oem_*` 시각이 곧 가동 시간).
  - `oem_acc_on`, `oem_aa_connecting`(+`_count`), `oem_aa_connected`(+`_count`), `oem_starting_link`, `oem_phone_version`: 시동, Android Auto 세션 연결 시도·완료, 수신 라이브러리의 링크 시작, 폰 버전 보고의 첫 시각. 없으면 `not_found`.
  - `usb_hub_up`, `usb_dev <t> found <vid>:<pid>|disconnect`(처음 12건), `usb_dev_events`: 허브가 켜진 시각과 앞 포트(1-1.1) 기기가 붙고 떨어진 시각. 제조사·제품 번호만 적습니다.
  - `root_home`, `gst_registry=size= mtime=`는 UID 0 홈과 레지스트리 메타데이터입니다(시계가 1970에서 시작하므로 mtime이 곧 가동 시간). `gst_child_cpu <carplayd|aap_service> cutime= cstime=`는 각 부모가 회수한 자식 전체의 CPU 누계(스캐너만의 값이 아님)이며, `oem_gst_scanner_lines`는 일치한 로그 줄 수입니다.
  - 자료가 없어도 계속합니다. 예를 들어 UID 0의 홈을 읽지 못하면 `root_home=unknown`, `gst_registry=not_checked`이고, 확인한 경로에 파일이 없으면 `gst_registry=not_found`입니다. 기기 이름, 주소, 일련번호는 적지 않습니다(픽스처에 가짜 값을 심어 확인).
- **쓰임**: Android Auto 연결에서 차와 동글 중 어느 쪽이 병목인지(§10의 블루투스 사슬 건, `private/research/tuning-bt-chain-20261114`), 플러그인 목록 스캔이 Android Auto 시작과 겹치는지(`private/research/tuning-gst-registry-20261114`), 코어 배치를 부팅마다 판단합니다. 두 건 모두 이번에는 변경을 넣지 않았습니다(저장된 1단계 부팅에서 기대 이득이 평균 1초 미만).
- **차에서 볼 것**: `self_cpu` 실제 값, running 로그 읽기의 비용(추정 0.5~1초), `clock_minus_uptime`이 약 0인지.

### 우리 프로그램의 코어와 우선순위 (2026-11-25, 1.6.5)

- **이전**: `stage_1.sh`가 코어 0에 묶인 순정 서비스 안에서 `nice -n 19`로 `boot.sh`를 띄우고, `boot.sh`가 Meters 데몬을 `nice -n 5`로 띄웠습니다. BusyBox `nice`는 더하므로 데몬도 19(최대)였고(차의 BusyBox 1.19.2를 qemu로 돌려 확인: 19 + 5 → 19, 코어 0), 기록기와 함께 부팅 내내 거의 꽉 찬 코어 0(11~67초 1.5 % 유휴; 코어 1은 38 % 유휴 + 11 % iowait, 2026-11-24 73번 시동)에 있었습니다.
- **이제**: `boot.sh`가 확인·복구 뒤 자기 자신을 `taskset -p 0x02`로 코어 1에 옮깁니다(데몬과 기록기가 물려받음; 실패하면 그대로). 기록기는 nice 19 그대로, 데몬은 시작할 때 스스로 우선순위를 보통(0)으로 되돌립니다(차에서는 root). `stage_1.sh`(설치 레시피)는 바꾸지 않았습니다: 이미 설치된 차는 프로파일러 항목이 켜져 있으면 업데이트 때 그 레시피를 다시 쓰지 않으므로, 바꾸면 새 설치에만 닿습니다. `boot.sh`와 데몬은 설치·업데이트마다 복사됩니다.
- **새 줄**: 데몬의 `start …` 줄 끝 `nice= cpu= cpus=`(우선순위, 마지막으로 돈 코어, 허용 코어). 부팅 기록의 `profiler_sched nice= cpu= cpus=`. 60초 읽기의 `ticks_mid_at=`와 `ticks_mid <pid> <comm> <utime> <stime>`(프로세스마다 그때까지의 CPU: 부팅 중 코어 0을 누가 썼는지), 스냅숏의 `--- interrupts`(`/proc/interrupts`, 코어별 열)와 `--- smp_affinity irq mask`.
- **터치 화면**(`car/touch.sh`): 순정 업데이트 스캐너가 코어 0에서 띄우므로 시작할 때 두 코어(`taskset -p 0x03`)로 넓힙니다(코어 1만이 아니라 둘: 화면을 그리는 브라우저와 Android Auto가 코어 1에 있고, 사람이 기다리는 일이라 비는 코어로 커널이 옮기게 둠). 터치 기록의 `touch: env … cpus=`.
- **차에서 볼 것**: `start` 줄의 `nice=0 cpu=1 cpus=1`, `profiler_sched … cpus=1`, 첫 Meters 열기(`first_frame ms=`)와 기록기 폴링 간격.

## 8. Miatafy 주장에 대한 독립 검증

- **G1-6**: Miatafy는 "대기 중인 전환이 이제 전달된다"고 설명합니다. 하지만 순정 코드의 `_isStack`은 대기열 항목의 메시지 본문 전체를 `"focusStack"`, `"transition"`이라는 문자열과 비교합니다. 그래서 프로토타입에 붙이더라도 일치하는 항목이 없습니다.
- Node 재현 테스트 결과:
  - 순정: TypeError 2건
  - 패치본: 0건
  - **전달된 메시지 순서는 동일**
- 따라서 두 줄 수정의 실제 효과는 다음과 같습니다.
  - 처리되지 않은 예외와 그에 따른 오류 로그를 제거합니다.
  - 동작 의미는 바꾸지 않습니다.
  - "누락된 전환 복구"는 기대하지 않습니다.
- 메시지 유형으로 비교하도록 고치는 "의도 복원" 수정은 동작을 바꾸므로 따로 검토합니다.
- 테스트의 가정: Opera Presto가 `Uint8Array(...).buffer`를 인덱스로 읽을 수 있다고 모델링했습니다. 근거는 실차 로그에서 해당 경로가 실제로 실행된다는 점입니다.

## 9. 펌웨어 VM 검증 (진행 중, 2026-11-01)

- 하네스: `vm/` (Docker 일회용 QEMU 7.2.22 sabrelite + CMU GPIO 패치, mazda-aa-dr `oem_system_emulation.py run`으로 원본 zImage 부팅)
- 원본 PID 1(`/sbin/init`) 부팅: 커널 모듈 적재 직후 하드웨어(`cmu_io` GPIO, LVDS, Vivante 컴포지터)를 기다리다 멈춤 → 전체 부팅 재현 불가
- 진단 PID 1 + 실제 서비스: `system_mazda_my14`(LVDS/오디오 필요)가 종료되어 그 뒤 그래프가 출발하지 못함 → 우리가 바꾼 부분까지 도달하지 못함
- **의존성 전용 fixture** (`vm/stubify.py`): 모든 서비스 실행 파일을 살아만 있는 스텁으로 바꾸고 이름·autorun·의존·affinity·retry·reset_board는 원본 유지. 외부 PID 서비스 5개는 가짜 PID로 채움. 원본 SM 바이너리로 그래프 해결만 검증.
  - 순정(차량) 설정: SM 시작 20초 안에 **RUNNING 109 / STOPPED 7**. STOPPED 7개는 원래 `autorun="no"`인 서비스(tranlogo, quicktranlogo, exitlogo, NNG, jcixm, jciXMDATA, jcixmad)와 정확히 일치 → fixture가 의도대로 동작
  - 1단계 설정: SM 시작 10초 안에 **RUNNING 95 / STOPPED 21**, 60초까지 유지. STOPPED 목록이 기대 목록(원래 autorun=no 7개 + 프로필의 14개)과 **정확히 일치**. 리디렉트·간선 제거로 영향받는 jciMMUI, stage_wifi, stage_vr, stage_gap2와 그 하위(jciEem, NMS_svc, natp, jciVUI) 모두 RUNNING.
  - t=40 스냅샷 1회는 `smctl` 조회가 8초 제한에 걸려 출력이 잘린 것으로, 앞뒤 스냅샷이 동일함.
  - **결론**: 1단계 설정에서 꺼진 서비스를 기다리다 멈추는 서비스는 없다는 정적 분석 결론을 원본 SM 바이너리로 확인함. 서비스 자체의 동작(하드웨어, D-Bus 상대 부재 시 행동)과 화면, 부팅 시간은 이 fixture의 판정 대상이 아님.

## 10. 부팅 핵심 경로 (2026-11-02, v0.1.2 실차 부팅 기록 2회)

자료: 순정 부팅 1회와 1단계 부팅 1회의 SM 이벤트(`/tmp/smevents.txt`, 각 부팅 기록의 `--- smevents`). 의존 관계는 `tools/sm_graph.py`.

### AA까지의 직렬 경로 (1단계 부팅, 초)

| 단계 | START → STARTED | 걸린 시간 | 순정 |
|---|---|---|---|
| jciRadio → dmserver → jciMMUI | 18.84 → 23.02 | MMUI 4.2 | 20.75 → 24.98 |
| stage_3 → **bds** | 23.05 → 31.01 | **8.0** | 25.03 → 33.47 (8.4) |
| jciPA → jciBCA | 31.02 → 34.17 | 3.2 | 33.49 → 36.84 |
| mfid → **devicemanager** | 34.21 → 38.21 | **4.0** | 36.89 → 40.84 |
| aap_service | 38.46 | - | 40.87 |
| jciAAPA | 38.46 → 42.50 | 4.0 | 40.88 → 46.94 |

- 의존 사슬: `aap_service` ← `devicemanager` ← `mfid` ← `jciBCA` ← (`bds`, `jciPA`, `stage_bt`) ← `bds` ← `stage_3` ← `jciMMUI`. 무선 AA 동글(USB)의 시작이 **블루투스 스택 전체**와 MFi 데몬(`mfid`, 곧 종료)을 기다립니다. `stage_wifi`/`stage_ir`도 `jciBCA` 뒤입니다.
- 1단계가 줄인 것은 경로 위 각 서비스의 대기(부하 감소)뿐입니다. 경로 자체는 같아서 aap_service가 2.4초만 당겨졌습니다.
- **bds의 8초는 CPU가 아닙니다.** 3분 동안 `BdsMainThread` CPU는 1.9초입니다. `ready_flag=/tmp/bds_ready_flag`가 생길 때까지 기다리는 시간이며, BT 칩(TI WL128x) 초기화로 추정합니다(미확인).
- devicemanager의 4초도 CPU가 거의 없습니다(3분 누적 1초 미만). 무엇을 기다리는지는 미확인입니다.

### 부팅 3분 CPU 상위 (1단계, utime+stime)
Opera 21.1 s, `ffxread01`(커널 스레드, 플래시 읽기로 추정) 11.5 s, VBS 9.2 s, jciCARPLAY 9.0 s, vim_app 8.1 s, natp 7.9 s, syslog-ng 5.6 s, MMUI 4.8 s.

### AA가 실제로 연결되는 시각 (trip2, 시동 부팅, mazda-aa-dr만 설치된 순정 sm.conf)

자료: mazda-aa-dr 진단 묶음의 순정 running 로그(`log_0000`부터)와 같은 부팅의 SM 이벤트. 개인 정보(BT 주소, 기기 이름, 시리얼)는 여기 옮기지 않습니다.

| 시각(초) | 사건 |
|---|---|
| 15.3 | ACC ON 확인 |
| 16.5 | 차량 USB 허브 연결 |
| 16.9 → 17.7 | 동글(SmartBox, `18d1:4ee1` "CarPlayBox")이 붙고, 차의 USB 관리자가 **Android 액세서리(AOA, `18d1:2d00`)로 전환** |
| 16.9 / 30.5 / 44.1 / 57.8 | 동글의 재연결(`4ee1`로 다시 붙음). **약 13.6초의 고정 주기**이며 허브 전원(16.5)에 위상이 묶여 있음. 차가 무엇을 하든 주기가 변하지 않음 |
| 22.8 / 40.2 / 54.5 | 동글이 스스로 끊음(AOA 전환 뒤 5.0 / 8.8 / 9.6초). 1·2번째는 차의 AA 서비스가 아직 없었음 |
| 38.5 | aap_service, jciAAPA, jciCARPLAY가 같은 순간에 실행(SM). 세 프로세스 모두 실행 → 첫 로그가 약 3.7~3.9초 |
| 42.2 → 42.3 | jciAAPA 초기화, STARTED |
| 42.6 → 47.5 | aap_service 세션 생성. 이 사이 46.1 → 47.3에 `gst-plugin-scanner` 두 개(aap_service와 carplayd)가 GStreamer 플러그인 레지스트리를 동시에 다시 만듦 |
| 45.2 | 44.9에 붙은 동글로 세션 시작 요청. 세션 생성이 끝난 47.5에야 처리 시작 |
| 46.1 → 47.9 | jciCARPLAY가 carplayd에 접속. carplayd가 화면, AirPlay 서버, V4L 비디오 플러그인을 초기화(이 차에서 쓰지 않는 CarPlay) |
| 47.7 → **48.0** | aap_service가 링크 시작(버전 요청), 세션 상태 CONNECTING. **CMU는 붙은 지 3.1초 만에 동글에 말을 걸었음** |
| 48.0 → 54.5 | **휴대폰 쪽 버전 응답이 끝내 오지 않음.** 동글이 끊음 |
| 57.8 → 59.2 → **59.3** | 다음 재연결: CMU가 59.2에 버전 요청, 0.055초 만에 휴대폰 버전 응답, **CONNECTED**(붙은 뒤 1.5초) |

- **두 번째 정정(같은 날): 앞에서 적은 "aap_service가 오디오 플레이어 시작에서 7초 멈춤"은 로그 버퍼링이 만든 착시였습니다.**
  - aap_service의 `Info` 줄(표준 출력)은 파이프로 버퍼링되어, 명시적 `fflush` 때 묶음으로 기록됩니다. 오디오 플레이어 라이브러리(`libaap_adplayer.so`)의 `gst_media_audio_player_start`가 끝에서 `fflush(stdout)`를 부르는 것을 디스어셈블로 확인했습니다.
  - 그래서 `Info` 시각은 사건 시각이 아니라 기록 시각입니다. 59초 세션의 USB 열기 줄(`OSAL_USB ... Number of Devices connected = 5`)은 그 세션이 끝난 83.2초에야 기록됐습니다.
  - 44.9초 세션의 같은 줄도 장치 수를 5(동글 포함)로 셉니다. 54.5초에 동글이 사라진 뒤라면 나올 수 없는 값이라, 전송은 그 전에 열렸습니다.
  - 시각을 믿을 수 있는 것은 `Error`로 찍히는 표준 오류(수신 라이브러리의 `Starting link`, `Phone reported version`)와 jciAAPA의 세션 상태 콜백입니다. 이것으로 보면 링크는 47.7~48.0초에 시작됐습니다.
- **결론: 이 부팅에서 44.9초 시도가 실패한 원인은 CMU가 아니라 동글/휴대폰 쪽일 가능성이 높습니다.** CMU는 3.1초 만에 말을 걸었고, 휴대폰은 6.5초 동안 답하지 않았습니다. 11초 뒤 같은 요청에는 0.055초 만에 답했습니다.
- 남은 두 가지 해석은 이 기록만으로 가를 수 없습니다.
  - (가) 휴대폰과 동글의 무선 연결(BT → Wi-Fi → 휴대폰 AA)이 55초 무렵에야 준비됐다. 이 경우 이 부팅의 AA 연결 시각은 휴대폰이 정했고, CMU를 아무리 당겨도 변하지 않습니다.
  - (나) 동글이 차의 첫 요청을 받은 뒤에야 휴대폰 연결을 시작한다. 이 경우 CMU가 더 이른 재연결(31.3초)에 답했다면 한 주기(약 13.6초) 일찍 연결됐을 수 있습니다.
- 같은 시각에 차의 BT가 휴대폰에 HFP/A2DP를 연결하고 있었습니다(45.4 → 49.2). 휴대폰과 동글의 BT 협상에 영향을 줬는지는 모릅니다.
- 1단계 부팅(11/01)의 aap_service 시작은 38.46초로 이 부팅(38.51초)과 같습니다. 1단계는 이 경로를 바꾸지 못했습니다.
- 사용자의 SmartBox는 이 차에서 **CarPlay가 아니라 Android Auto(AOA)로 붙습니다.** carplayd와 jciCARPLAY는 이 차에서 쓰이지 않습니다.
- 표본은 이 부팅 1회입니다.
  - 다른 진단 묶음(trip3, trip4, 10/17)의 running 로그는 긴 주행의 마지막 약 9분만 남아 있습니다. 모두 동글을 뽑고 USB를 꽂는 장면뿐이라 AA 연결 표본이 없습니다.
  - 순정 errors 로그의 이전 부팅 묶음(`log_0129` 등)은 gzip 형식이 아니라(해독하지 않음) 쓰지 못했습니다.

### 같은 부팅에서 본 다른 것
- **차의 BT 자동 연결 대기 10초**: jciBCA가 35.2초에 준비된 뒤 "휴대폰이 먼저 연결해 오기"를 5초씩 두 번 기다리고(부팅 재연결 상태, 이어서 일반 자동 연결 상태) 45.4초에야 휴대폰에 HFP 연결을 겁니다. 대기 시간은 `/jci/settings/configurations/blm_bca-system.xml`의 `incomingConnTimeout`(5000ms)입니다. 이 부팅은 "지난번에 HFP 미연결"로 기록돼 부팅 재연결을 건너뛰었습니다. AA와의 관계는 미확인입니다.
- **USB 관리자의 복구 반복**: 연결된 장치가 없는 두 번째 EHCI 컨트롤러(`usb2`)를 "상태를 못 읽음"으로 보고 약 5.5초마다 unbind/bind를 끝없이 반복합니다(두 부팅 모두). 동글은 1번 버스라 직접 영향은 없습니다.
- **jciCARPLAY**는 3분 동안 CPU 9초를 씁니다. 그 로그의 대부분은 GPS 문장 오류(1초마다)입니다. CPU의 쓰임새는 미확인입니다.

### 코어 배치
- SM 기본값이 `affinity_mask=0x01`이라 서비스 116개 중 98개가 0번 코어에 묶입니다. 1번 코어(0x02)에는 Opera, aap_service, carplayd, JVMM과 초기 서비스 몇 개뿐입니다.
- 3분 누적 CPU(1단계): 0번 코어 고정 jci 서비스 약 56초, 1번 코어 고정 약 26초(Opera 21초 포함). 비SM 프로세스와 커널 스레드는 따로입니다.
- AA 경로의 jciAAPA(0번 코어)는 jciCARPLAY(0번 코어, 3분 CPU 9초)와 같은 시각(38.46/38.47)에 시작합니다.

### 후보 (모두 미구현, 실차 검증 필요)
0. **먼저 가를 것: AA 연결이 휴대폰 쪽에 묶였는지, CMU 쪽에 묶였는지.** 아래 1~3번은 CMU가 휴대폰보다 늦을 때만 효과가 있습니다.
   - 설치 없이 할 수 있는 시험이 있습니다. **동글을 뽑은 채로 시동**을 걸고, 2분 뒤 동글을 꽂아 AA가 뜰 때까지 걸린 시간을 잽니다. 그날 첫 AA 연결이어야 합니다(휴대폰이 그 전에 AA에 붙지 않은 상태). 끝나면 mazda-aa-dr `SAVE LOGS`를 합니다.
   - 동글은 시동 때처럼 전원이 막 들어와 처음 부팅하고, 휴대폰도 그날 첫 연결입니다. 다른 점은 CMU가 이미 준비돼 있다는 것과 차의 BT가 휴대폰에 먼저 붙어 있다는 것입니다.
   - 꽂은 뒤 연결까지가 trip2의 "허브 전원 → 연결" 42.8초와 비슷하면 (가), 훨씬 짧으면(예: 15초 안팎) CMU 쪽 단축이 의미 있습니다. 다만 BT가 미리 붙어 있다는 차이 때문에 짧게 나와도 (나)가 확정되지는 않습니다. 시동 부팅 측정(5번)과 함께 봐야 합니다.
   - 동글을 잠깐 뽑았다 꽂는 시험은 휴대폰이 이미 AA를 한 번 거친 상태라 첫 연결과 같지 않습니다.
1. **CarPlay를 AA 경로와 겹치지 않게 늦추기**: jciCARPLAY(본체 2.7 MB, 직접 의존 라이브러리 10.8 MB)가 aap_service(3.2 + 8.1 MB), jciAAPA(1.5 + 8.5 MB)와 같은 순간에 실행됩니다. 셋 모두 실행 → 첫 로그가 3.7~3.9초인데, 플래시 읽기가 병목인 부팅에서는 이것이 AA 준비 시각을 미룹니다(추정). 이어서 jciCARPLAY가 carplayd를 깨워(46.1초) GStreamer와 비디오를 초기화합니다. 끄지 않고 순서만 늦추는 안입니다(소유자의 "CarPlay 완전 비활성화는 과함" 판단과 맞음). 방법 후보는 jciCARPLAY에 늦게 뜨는 서비스(예: jciMSG, 약 55초 시작)를 의존으로 더하는 것입니다. 지금의 차량 편집기(`car/smedit.awk`)는 끄기와 의존 바꾸기만 하므로 새 동작이 필요합니다.
2. **GStreamer 레지스트리 저장**: 루트 파일시스템이 읽기 전용(`/dev/ffx01p1 / relfs ro`)입니다. 매 부팅 처음 GStreamer를 쓰는 프로세스마다 레지스트리를 다시 만드는 것으로 보입니다(두 부팅 모두 scanner가 돎). 이 부팅에서는 세션 생성(42.6 → 47.5)을 늘려 첫 링크 시작을 2.3초 미뤘습니다. `aap_service`와 `carplayd`에 `GST_REGISTRY`를 쓰기 가능한 경로로 주는 안입니다. 터치 모드가 `LD_PRELOAD`를 넣는 것과 같은 `environ_var` 방식입니다. 레지스트리 기본 위치는 `$HOME/.gstreamer-0.10/registry.arm.bin`인데, HOME을 정하는 `/config-mfg/passwd`가 분석 이미지에 없어 미확인입니다. SM은 자기 환경(`__environ`)에 `environ_var`만 더해 서비스에 넘기므로, init이 받은 커널 기본값 `HOME=/`(읽기 전용 루트)일 가능성이 높습니다.
3. **AA 경로를 블루투스 사슬에서 떼기**: `mfid`의 `jciBCA` 의존을 빼는 안입니다. 그런데 devicemanager 안에 BCA와 통신하는 모듈(`BCACOMM`: 차량 BT 주소, 서비스 ID 조회, `/dev/btiap0`)이 있어, 의존이 설정상의 우연만은 아닙니다. BT가 늦을 때 devicemanager와 jciAAPA가 어떻게 동작하는지 모르는 채로 바꾸기에는 위험이 큽니다. 0번 시험에서 CMU 쪽이 병목으로 나올 때만 다시 검토합니다.
4. **bds 8초**: 프로세스 시작 → 첫 로그 3.3초, 저장된 기기 읽기 전 2.8초, UART/BlueGO 초기화 1.7초입니다(10/25 부팅). CPU는 2초 미만이고 펌웨어 전송은 3 Mbaud라 짧습니다. AA 경로의 다른 프로세스도 실행 → 첫 로그가 3~4초여서, 공통 원인은 플래시에서 큰 라이브러리를 읽는 시간으로 추정합니다(`ffxread01` 커널 스레드가 3분간 CPU 11.5초).
5. **측정**: 부팅 기록에 순정 running 로그에서 다음만 걸러 넣어야 부팅마다 "AA 연결 시각"과 "휴대폰 쪽인지 CMU 쪽인지"를 가를 수 있습니다. 기기 이름, 주소, 시리얼은 지웁니다. milestone은 SM 이벤트에서 뽑습니다.
   - 동글 연결/해제(커널 `hub_port_connect_change`, USB 관리자 `SEQUENCE START`)
   - jciAAPA 세션 상태(`SessionStatusCb`)
   - 수신 라이브러리의 `Starting link`, `Phone reported version`
   - `Std`의 `Info` 시각은 버퍼링 때문에 쓰지 않습니다.
6. **부팅이 시동 전에 시작되는 경우**: 10/25 부팅은 ACC OFF 상태로 깨어나 28초에 ACC ON이 됐습니다(문 열림 등으로 CMU가 먼저 켜짐). 이때 허브는 ACC ON 뒤에 켜집니다. 측정은 시동 부팅만 비교해야 합니다.
