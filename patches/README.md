# 순정 파일 수정 항목 (CMU TUNE)

옛 `PHASE1_KO.md`(마지막 판은 커밋 a42976b1)에서 2026-12-07에 옮겼습니다. 서비스 끄기는 [tools/README.md](../tools/README.md), 측정은 [car/README.md](../car/README.md)에 있습니다.

## 목표별 상태

| ID | 목표 | 상태 | 결과물 |
|---|---|---|---|
| G1-1 | 한국에서 못 쓰는 서비스 중단 | **오프라인 구현과 정적 검증 완료**, 실차 미검증 | `profiles/phase1.json`, `tools/sm_optimize.py` |
| G1-2 | 없는 하드웨어 서비스 중단 | TV, DVD, **CD(소유자 확인: CD 플레이어 없음)** 포함. 오프라인 구현과 정적 검증 완료 | 같음 |
| G1-3 | 음성 명령 끄기 | 보류. natp → TTS → 문자/전화번호부 연쇄 의존 | - |
| G1-4 | 로그 감소 | **보류**(2026-11-01). 시리얼 콘솔은 1단계에서 끔. 나머지는 이득이 작고(syslog-ng 부팅 3분간 CPU 약 5 s) mazda-aa-dr 진단 로그를 줄이며, `-vvv` 제거는 설치된 sm.conf 이전 판 처리가 먼저 필요 | 아래 "로그" |
| G1-5 | 브라우저 캐시 확대 | **구현**(v0.3.0, 선택 항목): `[Cache] Figure` 8000→16000 KB, `Document` 1000→2000 KB. 실차 미검증 | `patches/opera_cache.py` |
| G1-1b | 꺼진 서비스의 메뉴 숨기기, 시동 경고 창 대기 없애기 | **구현**(v0.3.0, 선택 항목): `systemApp.js` `_buildEntertainmentDataList` 필터. 경고 창 타이머 3500→0 ms(재시도 3500→1000 ms, 0이면 재전송 루프). 1.2.4부터 경고 창 자리에 로고 화면을 띄움(아래 "시동 경고 화면"). 실차 미검증 | `patches/systemapp_hide_sources.py`, `tests/systemapp_hide_sources_test.js` |
| G1-1d | 폰을 기다리는 동안 라디오 자동 재생 끄기 | **구현**(1.2.4, 선택 항목 `noradio`): `libjciuiasystem.so`의 명령어 하나(1바이트)로 Android Auto를 60초 재연결 타이머 대상에서 뺌. 실차 미검증 | 아래 "라디오 자동 재생", `patches/uiasystem_no_radio.py`, `car/lib.sh` `bin_edit` |
| G1-9b | CarPlay 서비스의 빈 대기 줄이기 | **구현**(1.2.4, 선택 항목 `cpidle`): `blmjcicarplay.so`의 명령어 두 개(3바이트)로 1 ms마다 깨어나던 것을 약 10 ms마다로. CarPlay는 끄지 않음. 실차 미검증 | 아래 "CarPlay 서비스의 빈 대기", `patches/carplay_idle_wait.py` |
| G1-12 | 쓸모없는 오류 두 줄을 플래시 오류 기록에서 빼기 | **구현**(1.2.10, 선택 항목 `logquiet`): 순정 패턴 DB(`/etc/syslog-ng/rules/rules.xml`) 끝에 규칙 둘(`hub 2-0:1.0: hub_events state 7 …`, CarPlay `Invalid UTCtime`)을 더해 순정 `useless_errors` 태그로 플래시 오류 기록에서 뺌(2026-11-24 주행의 남은 오류 기록 1189줄 중 791줄, 약 66.5 %). RAM 기록에는 남음. 차의 syslog-ng 3.3.5를 qemu로 돌려 확인 | `patches/syslog_rules.py`, `tests/syslog_rules_test.py` |
| G1-13 | 정비 알림 사슬의 로그 줄이기 | **구현**(1.2.10, 차주 승인 2026-11-25, 선택 항목 `logquiet`와 `console`): GUI는 `Log.js`가 차에서도 앱별 수준을 보고 `logDefaults.js`의 `schedmaint`만 warn(다른 앱의 Info는 그대로); 네이티브는 패턴 DB 규칙이 사슬의 반복 Info 줄(VWM, VBS_BUS_VWM, MMUI_SCHEDMAINT, MMUI_COMMON StatusUpdateSchedMaint, MMUI_EMNAVI EndStateSbn_NextTurn, MMUI_SYSTEM 776의 같은 문맥 줄)에 `cmutune_quiet` 태그를 달고 RAM 기록 경로가 순정 사용자 필터 `f_user`로 그 줄을 뺌. Warn/Error, PASCD, AAPA 세션 상태, ACC ON은 남음(시험). 2026-11-24 순정 기록에서 줄 67.7 %, 바이트 64.2 % | `patches/gui_log_quiet.py`, `tests/gui_log_quiet_test.js`, `car/lib.sh` console |
| G1-14 | 빈 두 번째 USB 버스의 끝없는 복구 멈추기 | **구현**(1.2.10, 차주 결정 2026-11-25, 선택 항목 `usbquiet`): `svcjciusbmgr.so`의 `CUsbMgrUSBLogicalDeviceHubRoot::Ping` 안(280바이트, 46줄). 허브가 없는 버스 1 외의 루트 허브는 순정 복구를 세 번 받고, 네 번째에 한 줄을 남긴 뒤 허브가 생기거나 ACC가 꺼지거나 다음 부팅까지 그대로 둠. 버스 1은 셈하지 않음. 실차 미검증 | 아래 "빈 두 번째 USB 버스", `patches/usbmgr_bounded_recovery.py`, `tests/usbquiet_test.py` |
| G1-15 | 순정 화면 전환의 준비 시간과 콜백 간격 측정 | `uiprobe`를 기본 설치합니다. 측정 표식이 붙은 전환마다 GUI의 기존 Info 채널에 최대 한 줄을 남깁니다(시계를 읽지 못하거나 기록 호출이 실패하면 줄이 없습니다). 같은 항목이 Zoom 빠른 시작도 함께 적용합니다. 실차 수치는 다음 주행의 SAVE LOGS에서 확인합니다. | `patches/uiprobe.js`, `patches/ui_transitions.py`, `patches/zoom_hold.js`, `tests/ui_transitions_test.js`, `tests/zoom_hold_test.js` |
| G1-16 | Android Auto에서 순정 화면으로 나올 때 목적 화면을 빨리 표시 | `aafade`를 기본 설치합니다. 확인된 네 방향(엔터테인먼트, 애플리케이션, 홈, 통화)의 예외에 순정 Fadeover를 지정했습니다. 종료 대기 방향은 순정 그대로 둡니다. CSS 이벤트를 재현하면 완료까지 400→200 ms입니다. 체감과 영상 표면 전환은 실차 확인 대상입니다. | `patches/ui_transitions.py`, [루트 README](../README.md)의 화면 전환 설명 |
| G1-17 | 시동 뒤 휴대폰의 블루투스 연결을 기다리는 시간 줄이기 | **구현**(기본 꺼짐, 항목 `btfast`): 순정 설정값 `incomingConnTimeout`을 순정 설정 서비스로 5000→2000 ms로 바꿉니다. USB 최상위에 빈 파일 `CMUTUNE-BTFAST`가 있을 때만 켜집니다. 실차 미검증 | 아래 "휴대폰 연결 대기", `car/btfast-set.c`, `tests/btfast_stock_test.sh` |
| G1-6 | 메시지 순서 버그 | **오프라인 구현과 테스트 통과**, 실차 미검증 | `patches/websockets_isstack.py`, `tests/websockets_isstack_test.js` |
| G1-1c | SiriusXM을 끈 상태에서 음성 서비스 시작 지연 없애기 | **구현**(1.2.4, 선택 항목 `xmvoice`): 위성 라디오 음성 플러그인 두 개의 이름을 바꿔 로더가 읽지 않게 함. 실차 미검증 | 아래 "음성 서비스 시작 지연", `car/lib.sh` `hide_state` |
| G1-7 | 부팅 단축 | 부팅 기록기 구현. Zoom 빠른 시작을 `uiprobe` 항목에 포함(2026-12-28, 실차 미검증): 홈 우선 메시지 보류·지연 앱, 시동 영상 1초·평면 로고. 시각과 CPU 줄은 [car/README.md](../car/README.md)에 있습니다. | `car/profiler.sh`, `patches/zoom_hold.js`, `patches/zoom_video.py` |
| G1-8 | 메모리 여유 확대 | 기준선 1회분 확보(여유 약 176 MB) | [tools/README.md](../tools/README.md) |
| G1-9 후보 | CPU 코어 재배치 | 근거 확인([tools/README.md](../tools/README.md) "Service Manager 동작 규칙"). 부팅 3분간 CPU: Opera 21 s, ffxread01 11.5 s, VBS 9.2 s, **jciCARPLAY 9.0 s**, vim_app 8.1 s, natp 7.9 s. CarPlay 끄기는 소유자 판단으로 하지 않음(과함). 코어 이동만 후보 | - |
| G3-2 | 노브가 목록 끝에서 처음으로 돌아오기 | **구현**(2026-12-09, 1단계에 항상 켜짐, 메뉴 선택 없음): 커맨더 노브로 마지막 항목에서 한 칸 더 내려가면 첫 (고릴 수 있는) 항목으로, 첫 항목에서 한 칸 더 올라가면 마지막으로 돌아옵니다. 홈 메인 메뉴의 동전 5개와 공용 목록 컨트롤(`List2Ctrl.js`, 앱 약 30곳이 사용). 누른 채 기다리는 자동 스크롤과 메인 메뉴의 빠른 틸트는 끝에서 멈춥니다(순정대로). 실차 미검증 | 아래 "노브 랩", `patches/list2_wrap.py`, `patches/mainmenu_wrap.py`, `tests/list2_wrap_test.js`, `tests/mainmenu_wrap_test.js` |

### 후방 카메라 주의 문구 (G3-6, `camwarn`, 1.2.21)

기본값은 순정 표시입니다. **차주가 주의 문구를 숨기기로 선택한 경우에만** USB 최상위에
빈 파일 `CMUTUNE-HIDE-CAMERA-WARNING`을 만들고 CMU TUNE을 설치·업데이트하거나
같은 버전을 재설치하십시오. 재시작 후 적용됩니다. `camwarn : on`은 문구를 숨긴 상태입니다.
파일을 지우고 재설치하거나 1단계를 끄거나 REMOVE를 실행한 뒤 재시작하면 복원됩니다.
USB 파일만 바꿔서는 차에 반영되지 않습니다. 이후 업데이트에도 숨기려면 표시 파일을 유지하십시오.

- NA 74.00.324A `/jci/nativegui/svcjcinativegui.so`(107007바이트)의 MD5는
  `324262edf3c8c6d6e4f2531af4032690`, 적용 후 `c475542039598b5c0b9c598414577fe4`입니다.
  `bin` 레시피로 한 바이트만 바꿉니다. 기존 원본 백업, 권한 유지, 임시 파일 검증 후 교체와
  부팅 실패 시 원복 절차를 사용합니다. 부팅 확인은 카메라의 정상 작동을 판정하지 않습니다.
- 순정 `NatG_GetImageDetails`는 108바이트를 0으로 채운 뒤 그림 번호를 비교합니다.
  `0x4bf0`의 조건 분기(`02 00 00 0a` → `a0 00 00 0a`)는 `0x4e`일 때만
  `0x4c00`의 `imageDetailsCautionBanner` 복사를 건너뛰고 `0x4e78`로 갑니다.
  이 표에는 `SafetyText_*.png` 경로 47개와 빈 항목 하나가 있습니다.
  `NatG_Redraw_Widget_Handler`는 경로 첫 바이트가 0이면 그림을 그리지 않고 다음 항목으로 갑니다.
  `0x50` 분기와 주차 센서 표는 그대로입니다.
- `tests/camwarn_test.py`는 원본·결과와 잘못된 입력 거부를 검사합니다. `tests/camwarn_arm.c`는
  QEMU에서 두 라이브러리의 그림 조회 함수를 실행해 반환값을 비교합니다. 언어 조회와 로그는
  시험용 함수로 대체합니다. 실제 화면 합성이나 카메라 신호는 시험하지 않습니다.
- **실차 확인:** 안전하게 정차하고 브레이크를 밟은 상태에서 시동 직후와 화면 준비 후 각각
  후진으로 전환하십시오. 문구만 사라지고 영상이 지연·정지 없이 나오며 안내선과 장착된 주차 센서의
  표시·경고음이 유지되는지 확인하십시오. 후진 해제 시 기존 화면으로 복귀하는지, 반복 전환 및
  Android Auto 사용 중에도 정상인지 확인하십시오. 신호 없음 표시는 안전한 정비 환경에서 별도로
  확인하십시오. 원복·재시작 후 문구가 다시 보이는지도 확인하십시오.

### 노브 랩 (2026-12-09, G3-2, 1단계에 묶음)

- **순정 동작**: 목록 컨트롤은 마지막 항목에서 노브를 한 칸 더 내리면 포커스가 제자리에 머무릅니다(`_showFocus`의 `min(lastFocussedIndex+1, itemCount-1)`). 홈 메인 메뉴의 다섯 동전도 `_offsetFocus`가 0..4로 눌러 닫습니다.
- **수정**: `List2Ctrl.js`는 `_showFocus`에 `autoScroll` 인자를 더하고, 'down'·'up' 갈래에서 "마지막/처음을 벗어나려는" 한 걸음에 첫/마지막 (장애 항목을 건너뛴) 항목으로 포커스를 옮기고 목록도 함께 점프합니다(`_scrollTo`로 맨 위/맨 아래 줄로). `_handleMCDown`/`_handleMCUp`이 그 인자를 받아 노브 갈래 두 곳에 전달합니다. `MainMenuCtrl.js`는 눌림 값을 바꿉니다: `index < 0`이면 0 대신 4, `index > 4`이면 4 대신 0.
- **그대로 둔 것**: 누른 채 기다리는 자동 스크롤(목록)과 빠른 틸트(메인 메뉴)는 그 첫 걸음과 반복 걸음에 `autoScroll=true`를 넘겨 끝에서 멈춥니다. 즉 한 번 눌러 잡으면 끝으로 가서 멈춥니다. 회전(ccw/cw) 갈래와 보조 핸들러는 인자를 주지 않아(기본값) 랩합니다. 글자 색인 모드와 목록 순서 바꾸기 모드는 순정 그대로입니다. 항목 0개·1개 목록은 변화가 없습니다. 장애 항목으로는 포커스가 가지 않고, 전부 장애 항목이면 아무것도 움직이지 않습니다(순정 "못 찾음" 경로).
- **설치기**: 두 파일 모두 매니페스트 종류 `text`의 1단계 대상입니다(`list2wrap.txt`, `mainmenuwrap.txt`). 항목 `wrap`은 따로 없고 1단계에 묶여 항상 켜집니다. 백업·한 번에 원복·부팅 롤백은 1단계 경로를 그대로 씁니다.
- **검증**: `tests/list2_wrap_test.js`(42 검사), `tests/mainmenu_wrap_test.js`(19 검사)가 순정 파일과 수정본의 실제 코드를 읽어 장면별로 비교합니다(마지막→첫, 첫→마지막, 랩 뒤 스크롤 위치, 누른 채 자동 스크롤이 끝에서 멈춤, 장애 항목, 1항목, 보통 이동). `tests/recipe_test.sh`가 차 쪽 편집기(awk)가 호스트 패처 결과와 바이트까지 같은지 확인하고, `tests/ui_es5_test.js`가 두 결과 파일을 ES5 문법으로 해석합니다. 설치기 시험(`tests/car_fixture_test.sh`)에 두 대상이 들어갔습니다.
- **차에서만 알 수 있는 것**: 스크롤 점프의 애니메이션이(`_scrollTo`가 동기로 `_setTopListItem`을 부릅니다) 랩 순간에 튀어 보이는지, 약 30개 앱의 목록에서 예상 밖의 목록(글자 색인·순서 바꾸기를 쓰는 앱)이 있는지.

### Zoom 빠른 시작 (2026-12-28, 항목 `uiprobe`)

AutoX System Tools의 Zoom Zoom에서 아이디어를 가져와, 독점 코드·파일을 가져오지 않고
순정 파일로 직접 구현했습니다. 기존 `uiprobe` 항목이 `GuiFramework.js`를 이미 쓰므로
그 항목의 레시피에 함께 넣었습니다(별도 메뉴 항목은 만들지 않음).

- **홈 우선 표시**: `GuiFramework.js`의 `routeMmuiMsg`에서 `initGuiCalled` 뒤 HomeScreen이 안정될 때까지
  system/common 외 앱의 데이터 `msg`는 보류하고, HomeScreen이 뜨기 전 다른 앱의 비Idle `ctxtChg`와
  `focusStack`은 잠시 보관만 합니다. HomeScreen이 화면에 1초 안정되면 보류 메시지를 재생합니다.
  vdt·schedmaint·idm·ecoenergy의 데이터는 첫 실제 사용까지 보류합니다. **Android Auto와 CarPlay는
  일부러 지연 앱에서 뺐습니다** — 무선 AA 시작과 화면을 늦추지 않기 위해서입니다.
  실패 안전: 30초 안에 HomeScreen이 없거나 HomeScreen 뒤 12초 동안 표시되지 않으면 버린 항목까지
  원래 순서대로 재생하고, 내부 오류 시에는 즉시 모든 보류 메시지를 재생합니다.
- **시동 영상 1초**: 순정 `TranLogo.ivf`(5초, 24 fps 120장)의 앞 24장(193,480바이트)만 남깁니다.
  결과 md5는 순정 파일에서 계산한 `c42f3174…`입니다. `car/lib.sh`의 `trim_edit`(레시피 종류 `trim`)이
  차 안에서 stock 파일을 잘라 만들고 md5로 확인합니다.
- **평면 로고**: 순정 `newLoopLogo.ivf`(스피너 포함)를 순정 `LoopLogo.ivf`(151,428바이트)로 바꿉니다.
  `copy_edit`(레시피 종류 `copy`)가 차 안에서 복사하고 원본·소스 md5를 확인합니다. 두 파일 모두
  백업·기록·원자적 교체·`REMOVE`·부팅 롤백은 기존 대상 경로를 그대로 씁니다.
- **검증**: `tests/zoom_hold_test.js`가 홈 우선 보류/재생, 지연 앱 열기, 사용자 조작 시 즉시 해제,
  두 실패 안전, 중단 시 복구를 확인합니다. `tests/ui_transitions_test.js`·`tests/ui_es5_test.js`가
  기존 계측·전환 순서와 ES5 문법을 확인합니다. `tests/recipe_test.sh`·`tests/car_fixture_test.sh`가
  두 영상 변환과 백업·원복을 확인합니다.
- **차에서 볼 것**: 첫 화면이 더 빨리 뜨는지와 첫 10초 동안 다른 앱 데이터가 모두 도착하는지,
  Android Auto·CarPlay 연결이 홈 우선 표시 뒤 지연되지 않는지, 역방향·통화·알림 화면 전환이
  정상인지, 시동 영상 뒤 검은 화면이나 멈춘 로고가 없는지. 아직 실차 미검증입니다.

### 음성 서비스 시작 지연 (2026-11-14, 항목 `xmvoice`)

- **증상**: 1단계에서 SiriusXM 서비스를 끄면 음성 서비스 jciVUI의 시작이 약 40초 늦어집니다. 플러그인 `vui_plugin_satradio.so`와 `vui_plugin_xmaudio.so`가 각각 XM 관리자를 1초 간격으로 20번 찾기 때문입니다(잠자는 시간이라 CPU는 쓰지 않습니다).
- **위험**: jciVUI는 `reset_board="yes" retry_count="0"`이고 시작 제한은 `<services>`의 기본값 45초입니다. SM 디컴파일로 읽은 경로는 "45초 안에 STARTED를 못 받으면 종료시키고, 워치독 핑을 멈춰 기기를 재시작"입니다(실행해 보지는 않음).
- **이 차의 수치**: 1단계 부팅 기록 38건 모두 41.5~44.1초(중앙값 42.0초)였고 가장 적게 남은 여유가 0.95초입니다. 부팅 1~50에서 SM이 일으킨 재시작은 0건입니다. Miatafy는 같은 조건에서 "약 2분 뒤 재시작, 네 번에 한 번"을 고쳤다고 적었습니다(ScreenTune 1.1.3).
- **고친 방법**: 두 파일을 같은 폴더 안에서 `vui_plugin_satradio.cmutune-off`, `vui_plugin_xmaudio.cmutune-off`로 이름만 바꿉니다. 로더는 이름에 `vui_plugin_`과 `.so`가 모두 들어 있는 파일을 읽으므로 새 이름에는 `.so`가 없어야 합니다(`.so_off`, `.so.off`는 여전히 읽힙니다). `Plugin_Enabled=False`는 읽는 코드가 없어 효과가 없습니다.
- **확인한 것**: 로더를 qemu-user로 따로 돌리면 로딩이 40.56초에서 0.28초가 되고 나머지 23개 플러그인은 그대로 등록됩니다(2026-11-10 조사). 차에서는 돌려 보지 않았습니다.
- **차에서 볼 것**: 부팅 기록의 jciVUI START→STARTED가 약 3초로 줄어드는지.

### HD Traffic 지도 항목 (2026-12-28, 항목 `menus`)

1단계는 `jcitraffic`을 이미 끕니다(`profiles/phase1.json`). NA 74.00.324A의
`libjciuiahdtrafficimage.so`는 이 서비스의 클라이언트입니다. 순정 `systemApp.js`에서
`hdtrafficimage`는 처음에는 숨겨져 있지만 `StatusMenuVisible`로 표시될 수 있습니다.
CMU TUNE 1.2.21부터 `_buildApplicationsDataList`가 화면에 보여 줄 목록을 만들 때만 이 항목을 건너뜁니다.
이미 숨겨져 있던 차에서는 화면이 달라지지 않습니다. 부팅 시간 단축 효과는 기대하지 않습니다.

MMUI 등록, 음성 플러그인, 마스터 목록과 차량 상태 인덱스는 유지합니다. `menus`의 기존 백업·원복 경로를 씁니다.
`tests/systemapp_hide_sources_test.js`는 순정과 수정본의 두 차량 구성에서 Meters 훅을 실행하고
모든 항목이 표시 가능할 때 나머지 순서와 선택 이벤트가 같은지 비교합니다.
실차에서는 Applications에서 Meters와 Android Auto를 열고 돌아왔을 때 선택 위치를 확인하십시오.

### 부팅·화면 변경 검토 (2026-12-28, NA 74.00.324A)

- **홈 우선 표시:** `GuiFramework.js:445,2439`에서 MMUI, DBAPI, AppSDK 메시지를 한 큐에 넣고
  최대 35개씩 순서대로 처리합니다. MMUI만 따로 보관하면 다른 두 채널과의 순서가 바뀝니다.
  `uiprobe`는 큐에 넣기 전 도착 시각을 기록하고, Meters는 같은 라우터에서 `vdt` 화면과
  포커스를 변환합니다. `aafade`는 별도 `TransitionsGen.js`에서 Android Auto 이탈 전환을 정합니다.
  포커스를 버리거나 Android Auto 시작을 홈 뒤로 미루면 전화·후진·직전 화면 복귀를 놓칠 수 있습니다.
  먼저 시동 중 앱별 생성 비용과 첫 표시 시각을 측정하십시오. 실제 병목이 확인되면 메시지 순서는
  유지하고 비필수 화면의 렌더링만 늦추는 방안을 검토할 수 있습니다.
- **로고:** `TranLogo.ivf`는 초당 24장, 120장입니다. `sm.conf`의 `quicktranlogo`는
  `LoopLogo.ivf`를 지정합니다. `newLoopLogo.ivf`를 바꿔도 이 경로에는 영향이 없습니다.
  순정 영상만으로 길이를 줄일 수 있어도 마지막 프레임이 GUI 준비 완료를 뜻하지 않습니다.
  `DisposeIntroVideo`와 실제 표시 완료, 부팅 중 후진·통화 전환을 함께 검증하기 전에는 유지합니다.
- **글꼴:** `/etc/profile`은 `/jci/fonts/CHN`, `/jci/opera/run-Opera`는 `/jci/fonts`를 지정합니다.
  CHN의 Tipperary 기본·굵게·중간 굵기 세 파일은 문자표에 한글 완성형이 하나도 없습니다.
  `MYingHei_CP949-B_C`, `TC-SC-J-K`, `TC-SC-J-K_bold`에는 각각 11,172자가 있습니다.
  북미판에서도 연락처와 곡명에 한글이 올 수 있으므로 세 파일로 제한하지 않습니다.
- **후방 카메라:** `svcjcinativegui.so`의 `NatG_GetImageDetails`는 언어별 경고 그림을 고르고
  `NatG_Redraw_Widget_Handler`는 그림 경로가 비어 있으면 그리기를 건너뜁니다. 이 분기만으로
  후진 전환 시 영상·주차 센서·신호 없음 표시가 모두 정상인지 확인할 수 없습니다.
  `menus` 등 선택 항목도 1단계 설치 때 자동 적용되므로 안전 경고를 일괄 제거하지 않습니다.
- **복구:** `car/boot.sh`는 설치 후 두 번 연속 화면 확인에 실패하면 세 번째 부팅에서 원복하고
  미완료 시 다시 시도합니다. 강제 재시작은 하지 않습니다. 시계가 1970년으로 초기화될 수 있어
  설치 날짜별로 되돌리기보다는 부팅 번호별로 직전 실패 원인과 원복 결과를 함께 보여 주는 편이 유용합니다.
  전역 로그 축소는 이 진단과 화면 확인에 필요한 증거를 줄이므로 기존 G1-4 보류를 유지합니다.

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

### 휴대폰 연결 대기 (2026-12-28, 항목 `btfast`)

- **대상**: 순정 블루투스 관리자(`/jci/bca/svcjcibca.so`)는 시동 뒤 휴대폰이 먼저 연결해 오기를 `com/jci/blm/bca/incomingConnTimeout`(순정 5000 ms) 동안 기다린 뒤 직접 연결을 겁니다. 이 항목은 그 값을 2000 ms로 바꿉니다. 0은 끝없는 재시도가 될 수 있어 쓰지 않습니다.
- **켜고 끄기**: 기본은 꺼짐입니다. USB 최상위에 빈 파일 `CMUTUNE-BTFAST`를 두고 INSTALL(또는 REINSTALL)하면 켜집니다. 그 파일 없이 다시 설치하거나 REMOVE하면 5000으로 돌아갑니다. 관리자는 값을 시작할 때 한 번만 읽으므로 다음 부팅부터 적용됩니다.
- **바꾸는 방법**: 파일을 고치지 않습니다. 설정 저장소가 한번 만들어지면 XML은 읽히지 않고, 저장소 파일은 실행 중인 서비스가 덮어쓸 수 있기 때문입니다. `btfast-set`이 순정 C API로 값을 쓰고, 플래시에 저장(flush)하고, 다시 읽어 확인합니다.
- **manifest 표현**: 종류 `setting` 한 줄(`btfast <키> setting 5000:2000`)입니다. 백업 파일은 없습니다. 원래 값은 이 줄과, 값을 쓰기 전에 남기는 기록(`applied/*.rec`)에 있습니다.
- **상태**: 기록이 없으면 `off`(서비스에 묻지 않음), 기록이 있고 2000이면 `on`, 5000이면 `off`, 다른 값이면 `foreign`(손대지 않음), 서비스가 답하지 않으면 `mixed`(복원을 끝내지 않은 것으로 봄)입니다.
- **거절**: 펌웨어가 다르거나, `libjcisettings.so`·`svcjcibca.so`가 고정한 순정 md5와 다르거나, 값이 5000도 2000도 아니면 아무것도 바꾸지 않습니다. 되돌릴 때는 `libjcisettings.so`만 확인합니다.
- **자동 복원**: 설정 서비스는 `stage_1.sh` 뒤에 시작하므로 `boot.sh`가 이 항목만 마지막에 최대 약 90초 기다려 되돌립니다. 답이 없으면 `result=incomplete`로 남기고 다음 부팅에 다시 시도합니다.
- **주의**: 이 항목을 모르는 옛 USB로 REMOVE하면 값 2000이 남습니다. 새 USB로 먼저 끄십시오. 이미 그렇게 됐다면 새 USB로 한 번 켰다가 끄면 됩니다.
- **실차 확인**: `Incoming Connection Wait timer started with timeout 2000` 줄, 시동 뒤 HFP 연결 시각, Android Auto 연결 요청이 한 번뿐인지 봅니다.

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

## G1-4: 로그 (대상만 확인)

- 순정 로그 경로는 다음과 같습니다.
  - 각 프로세스 → syslog-ng
  - syslog-ng의 출력 대상: RAM 로그(`/var/log/running_log`, 512 KB 회전), 오류 로그(`/data_persist/log/error_logs`, 2 MB 회전), **시리얼 콘솔 `/dev/console`**
- 전역 로그 레벨은 `/config/common/log/settings.txt`의 `COMMON_LOG_LEVEL=Info`입니다. `jci-log.sh level`과 `jci-log.sh console disable` 명령이 있습니다.
- `audioMgr.lua`와 `audioAmp.lua`가 `-vvv`(최대 상세 로그)로 실행됩니다(sm.conf 인자).
- 이 차 오류 로그의 최다 발생원은 `VBS_BUS_VDT`(534/1087줄, "Received Invalid DID = 0")입니다. RAM 로그의 최다 발생원은 `GUI_SCHEDMAINT`, `VWM`입니다.
- 나머지 후보 조치와 구현 상태:
  - 레벨을 Warn으로 낮추기
  - 시리얼 콘솔 출력 끄기는 `console` 항목으로 구현했습니다(위 "목표별 상태").
  - audio Lua의 `-vvv` 제거
- 효과는 실차에서 측정해야 합니다(syslog-ng CPU 사용률, 메모리).

## G1-5: Opera 캐시 (대상만 확인)

- 설정 파일: `/jci/opera/opera_home/opera.ini`
- 순정 값:
  - `[Cache] Figure=8000`, `Document=1000` (KB)
  - `[Disk Cache] Enabled=0`
  - `[User Prefs] Video RAM Limit=98304`
- Miatafy가 말한 "캐시 확대"는 `[Cache]` 값을 올리는 것으로 추정됩니다. 이 프로젝트의 `cache` 항목을 적용하면 Figure=16000, Document=2000 KB입니다(위 "목표별 상태").

## Miatafy 주장에 대한 독립 검증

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
