# mazda-cmu-tune

Gen6 Mazda Connect 헤드유닛(CMU)을 순정 펌웨어 그대로 두고 가볍게 다듬는 도구입니다. 쓰지 않는 서비스를 끄고, 알려진 버그를 고치고, 부팅과 메모리를 측정합니다.

세 부분을 하나의 설치 USB(cmu suite)로 배포합니다. **[최신 정식 릴리즈](https://github.com/junoh-moon/mazda-cmu-tune/releases/latest)**에서 설치 ZIP, 포함된 구성요소 버전과 해당 판의 설치 안내를 확인하십시오. 소스의 버전은 [버전](#버전)에서 확인할 수 있습니다.

| 폴더 | 내용 |
|---|---|
| 루트 (`car/`, `tools/`, `meters/` 등) | CMU TUNE |
| [`aa-dr/`](aa-dr/) | mazda-aa-dr: Android Auto 터널 추측 항법과 지하 출구 방위 보정. [기능별 검증 상태](aa-dr/docs/STATUS_KO.md). 2026-11-05에 옮겨 온 별도 저장소 시절의 태그는 `aa-dr/vX.Y.Z`이며, [커밋 대응표](aa-dr/docs/MONOREPO_COMMIT_MAP.txt)에서 예전 해시로 새 해시를 찾을 수 있습니다. |
| [`waa/`](waa/) | 무선 Android Auto: 폰과 CMU를 Wi-Fi로 직접 잇는 구성요소(AP, 데몬, shim, 오디오 수정). 개요는 [`waa/README.md`](waa/README.md). |

- 대상: 2019 MX-5 ND2, Mazda Connect **NA 74.00.324A**. 다른 펌웨어에서는 설치기가 스스로 거부합니다.
- 상태: 이전 판들은 실차에서 설치·SAVE LOGS·부팅·주행 기록으로 확인했습니다. 판마다의 변경이 실차에서 확인됐는지는 각 릴리즈 노트에 적습니다.

## 안전 고지

- 차량 시스템을 수정하는 도구입니다. **사용에 따른 책임은 전적으로 사용자에게 있습니다.** 보증은 없습니다(LICENSE 참조).
- **주행 중에는 절대 조작하지 마십시오.** 모든 작업은 주차 상태에서 합니다.
- CMU TUNE은 자기가 바꾼 파일을 백업하고 메뉴 한 번으로 되돌립니다. 그 뒤 다른 도구가 바꾼 파일은 덮어쓰지 않습니다(syslog-ng.conf는 자기가 바꾼 줄만 되돌림). 통합 메뉴의 `REMOVE` 뒤에도 AA TOUCH와 DRIVE TOUCH는 남습니다.
- 설치 후에는 MMUI와 Opera가 같은 PID로 60초간 유지되고, 이번 부팅에서 그 Opera가 첫 화면 전환을 마쳤다는 순정 기록이 있어야 자동으로 화면을 확인합니다. 화면 확인 없이 두 번 부팅하면 세 번째 부팅에서 복원을 시도합니다. 복원한 파일은 그다음 부팅부터 적용되며, 서비스·선택 항목의 복원이 끝나지 않으면 다음 부팅에 다시 시도합니다. CMU TUNE이 적용한 시리얼 콘솔 설정이 남아 있으면 복구 기록에 `result=incomplete`와 `console=` 상태가 남고 다음 부팅에서 다시 시도합니다. 다른 도구가 변경한 콘솔 설정은 보존하고 복구를 마칩니다. USB나 터치 입력은 필요하지 않습니다.

## 무엇을 하나

| 항목 | 내용 |
|---|---|
| 서비스 비활성화 | TV/DVD, CD, DAB, SiriusXM, Pandora, Stitcher, Aha 관련 서비스와 벤치마크 수집기 `kapture`까지 14개 서비스를 끕니다. 의존 관계는 검증된 방식으로 정리합니다(`profiles/phase1.json`, `tools/sm_optimize.py`). |
| Websockets.js 수정 | `_isStack`/`_delStack` 호출이 매번 TypeError를 내는 두 줄 버그를 고칩니다(`patches/`). |
| 커맨더 노브 | 홈 메뉴와 공용 목록에서 끝을 지나 한 칸 더 돌리면 반대쪽 끝으로 이동합니다. 누른 채로 자동 스크롤할 때는 끝에서 멈춥니다([적용 범위](patches/README.md)). |
| 시리얼 콘솔 로그 | syslog-ng의 시리얼 출력 대상을 `/dev/null`로 돌립니다. |
| 측정 도구 | 부팅 단계별 시각과 메모리 스냅샷을 기록합니다(`car/profiler.sh`). |
| 화면 전환 기록 (`uiprobe`) | 순정 화면이 바뀔 때 준비 시간과 애니메이션 콜백 간격을 한 줄로 기록합니다. |
| Android Auto에서 나오는 전환 (`aafade`) | 실차 기록에서 확인한 순정 화면 네 곳으로 나올 때 목적 화면을 즉시 페이드인합니다. |
| 계기판 (Meters) | `Applications`에 `Meters`를 더합니다. 데이터 데몬(`meters/daemon`)이 순정 SMDB를 잠금 없이 읽어 로컬 WebSocket으로 보내고, 화면 앱(`meters/gui`)이 캔버스로 그립니다. 근거와 설계는 [meters/README.md](meters/README.md). |

Meters가 포트 충돌을 감지하면 `meters.txt`의 `port … held:` 줄에 로컬 루프백 여부와 원격 포트 번호(16진수 네 자리)를 남깁니다. 상대 주소는 기록하지 않습니다.

Meters의 DRIVE 화면에서 배경 캔버스를 쓸 수 없으면 직접 그리기로 전환합니다. 이때 기존 `meters.txt`의 `page` 줄에 `"gfx":"direct/원인"`이 붙습니다.

목표는 [AGENTS.md](AGENTS.md)의 "Goals", 판마다의 상태는 GitHub 릴리즈 노트, 분석 기록은 각 폴더의 README([tools](tools/README.md), [patches](patches/README.md), [car](car/README.md), [vm](vm/README.md)), 차에서 쓰는 법과 복구는 [car/README.md](car/README.md)의 "통합 설치기"에 있습니다.

### 차에서 달라지는 것

옛 `INSTALL_KO.md`(마지막 판은 커밋 80e10ac2)에서 2026-12-07에 옮겼습니다.

- 엔터테인먼트 메뉴에서 Aha, Stitcher, Pandora, SiriusXM, DAB, CD, DVD, TV 항목이 사라집니다. FM/AM, 블루투스, USB, Android Auto, AUX는 그대로입니다.
- 시동 때의 경고 창(`Distraction may cause accidents...`)이 보이지 않습니다. 로고 화면이 이어지다가 바로 홈 화면으로 넘어갑니다(1.2.4부터. 그 전에는 경고 창이 잠깐 보였다가 넘어갔습니다). 그 순간 화면을 누르거나 노브를 돌려도 아무 일도 일어나지 않습니다.
- 지난번에 Android Auto로 듣다가 시동을 끈 경우, 다음 시동에서 폰이 늦게 붙어도 60초 뒤 FM이 켜지지 않습니다. "다시 연결 중" 창도 뜨지 않고, 폰이 붙을 때까지 조용히 기다립니다(1.2.4부터). 다음은 그대로입니다: 재생 중 케이블이 빠지면 바로 그 전 출처(보통 FM)로 넘어갑니다. 기다리는 중에 엔터테인먼트 버튼을 누르면 FM이 나옵니다. FM을 직접 고르고 시동을 끄면 다음 시동은 FM으로 시작합니다.
- 순정 음성 인식이 시동 뒤 약 40초 일찍 준비됩니다. SiriusXM을 끈 상태에서 위성 라디오용 음성 플러그인 두 개가 시작을 40초 붙잡던 것을, 두 파일의 이름을 바꿔 읽지 않게 했습니다(1.2.4부터, `REMOVE`하면 이름이 돌아옵니다).
- 설치하면 부팅 기록(시간, 메모리)이 계속 쌓입니다. 정상 부팅 확인과 자동 복구에 쓰입니다.
- DRIVE TOUCH는 주행 중 화면 제한을 풉니다(TouchTune: `Common.js` 한 줄과 속도 제한 설정 두 개). 주행 중 순정 메뉴도 열리고, Android Auto에도 주행 제한이 약하게 전달됩니다. 운전에 주의하십시오.
- AA TOUCH와 DRIVE TOUCH의 원본 저작권과 라이선스는 USB의 `third_party/` 폴더에 있습니다.

## 부팅 기록

부팅 약 60초에 기록기는 awk 한 번으로 프로세스별 누적 CPU tick을 읽습니다. `ticks_mid_at=`와 `ticks_mid_end=`는 앞뒤의 가동 시간(초)입니다. 두 값의 차이로 읽는 데 걸린 시간을 구하십시오. 사이에 `ticks_mid <pid> <comm> <utime> <stime>`을 PID 디렉터리의 글로브 순서대로 기록하며, 이름의 공백은 `_`로 적습니다. 약 180초 스냅숏의 CPU와 RSS도 각각 awk 한 번으로 읽습니다. CPU는 같은 PID 순서로, RSS는 내림차순으로 기록합니다. 두 섹션 모두 이름의 공백은 `_`로 적으며, CPU 섹션에서는 이름을 괄호로 감쌉니다. 도중에 사라진 프로세스는 건너뜁니다. 프로세스 목록은 PID와 이름, CPU와 RSS만 남깁니다. 무선 연결을 점검하는 명령의 인수는 저장하지 않습니다. SAVE LOGS의 `processes.txt`에는 PID, 이름, 사용자·시스템 CPU tick과 RSS 페이지 수를 기록합니다.

중간 읽기의 awk가 실패하면 `ticks_mid_end=` 앞에 `ticks_mid_failed=<status>`를 기록합니다. 스냅숏에서도 같은 방식으로 해당 섹션에 `rss_kb_failed=<status>` 또는 `cpu_ticks_failed=<status>`를 기록합니다. `<status>`는 셸이 받은 awk 종료 상태입니다. 실패한 섹션에는 중단 전까지 읽은 행이 남을 수 있습니다.

## Android Auto에서 순정 화면으로 나올 때

`INSTALL`은 `uiprobe`와 `aafade`를 각각 선택 항목으로 적용합니다. 레시피가 맞지 않는 항목은 경고를 남기고 건너뜁니다. `REMOVE`는 원본 세 파일을 복원합니다. `aafade`는 Android Auto에서 홈, 엔터테인먼트, 애플리케이션 또는 통화 화면으로 갈 때 순정 `Fadeover`를 선택합니다. 목적 화면이 처음부터 200 ms 동안 나타납니다. 이전 `FastCrossfade`에서는 처음 200 ms 동안 목적 화면이 투명했습니다. 이 시간은 화면을 준비한 뒤에 시작합니다. 종료 대기 화면으로 가는 전환은 순정 그대로입니다.

`SAVE LOGS`의 AA DR 묶음에서 순정 기록을 확인하십시오. `oem-logs/`에는 저장 시점의 제한된 기록이, 무선 기록 보관기가 동작했다면 `mx5dr-diagnostics-*/wireless/oem-*`에는 보관된 순정 압축 조각이 들어 있습니다. 다음은 가상 시계로 재현한 예입니다.

```text
uiprobe androidauto.AndroidAutoUI/NoCtrlTmplt>system.Entertainment/List2Tmplt FastCrossfade cold pre=90 anim=400 n=22 max=25 p95=25 first=12 tail=3 via=raf end=animationend
```

- 양 끝은 앱.문맥/템플릿입니다. 전환 이름 뒤의 `cold`와 `warm`은 목적지를 받았을 때 템플릿 코드가 등록되어 있었는지를 나타냅니다.
- 시간 단위는 ms입니다. `pre`는 목적지 문맥 수신부터 애니메이션 함수 호출까지입니다. 이미 표시했던 문맥으로 돌아갈 때는 새 포커스 스택 수신 시각을 씁니다. `anim`은 함수 호출부터 프레임워크 완료 콜백 직전까지입니다.
- `n`은 콜백 수입니다. `max`와 `p95`는 연속한 두 콜백 간격의 최댓값과 95백분위수입니다. `first`는 시작부터 첫 콜백까지, `tail`은 마지막 콜백부터 완료까지입니다. 측정할 양 끝점이 없으면 `-`를 기록합니다. 간격은 고정 크기 버퍼에 집계합니다. 128 ms 이상 간격이 32개를 넘고 백분위수가 이 구간에 있으면 `p95=>=128`로 표시합니다.
- `via=raf` 또는 `oRAF`는 브라우저의 애니메이션 콜백입니다. 순정 Opera 실행 파일의 DOM 이름에서 두 API를 찾지 못해 이 차에서는 `via=timer`가 예상됩니다. 이때는 16 ms 타이머로 이벤트 루프의 지연을 측정합니다. 실제 패널에 표시된 프레임은 별도 관찰이 필요합니다.
- `end`는 마지막 애니메이션 이벤트(`animationend`), 감시 타이머(`watchdog`), 즉시 전환(`snap`), 순정 미디어 패널 정리 타이머(`timer`), 다음 전환에 의한 교체(`replaced`) 중 하나입니다.
- 수집이 끝난 전환에는 한 줄을 쓰며 대기 중에는 추가 기록이 없습니다. 예시는 본문 172바이트입니다. 시험 장면은 149~175바이트이며 순정 로거가 시각과 출처를 더합니다. 보관 구간 3.07시간에 시작과 완료가 짝지어진 전환은 201회였습니다. 같은 사용량이면 시간당 약 66줄, 예시 길이로 본문 약 11 KiB입니다. 무선 AA 데몬의 보관기는 순정 로거의 압축 조각을 개당 최대 256 KiB, 총 32 MiB까지 복사합니다.

실차에서 확인할 항목은 화면 전환의 체감, Android Auto 영상 표면이 사라질 때 검은 화면이 잠시 보이는지, 그리고 실제 콜백 종류와 시간입니다. 휴대전화가 그리는 Android Auto 내부 화면에는 이 전환 표가 관여하지 않습니다.

## 설치 방식과 빌드

v0.4.0부터 설치기는 차량에서 레시피를 적용합니다.
- 편집기(`car/smedit.awk`, `car/textedit.awk`)는 `recipes/`에서 끌 서비스 이름과 바꿀 줄을 읽습니다.
- 편집기는 레시피가 정확히 들어맞을 때만 고치고, 조금이라도 다르면 아무것도 바꾸지 않습니다.
- 차의 `sm.conf`가 터치 모드나 다른 패치로 조금 다른 상태여도, 레시피가 들어맞으면 그대로 적용됩니다.

빌드할 때는 차량의 `/jci/sm` 폴더와 펌웨어 rootfs를 사용해 레시피와 호스트 패처(`tools/sm_optimize.py`, `patches/*.py`)의 결과가 바이트 단위로 일치하는지 검증합니다. 검증용 결과물은 `out/cmutune-oracle/`에 로컬로 보관하십시오.

```sh
python3 tools/build_package.py --car-sm <차량에서 받은 /jci/sm 폴더> --rootfs <펌웨어 rootfs> --out out/cmutune --arm-cc <m3 툴체인 gcc>
sh tests/recipe_test.sh <차량 /jci/sm 폴더> <펌웨어 rootfs>     # AWKS="awk|busybox awk|<차 BusyBox> awk"
sh tests/car_fixture_test.sh <차량 /jci/sm 폴더> <펌웨어 rootfs>
python3 -I tests/usbquiet_test.py <펌웨어 rootfs> <qemu-arm> <m3 툴체인 gcc>   # 항목 usbquiet: 순정과 수정본의 USB 관리자 코드
QEMU_ARM=<qemu-arm> MX5DR_PROOT=<proot> sh tests/btfast_stock_test.sh <펌웨어 rootfs> <m3 툴체인 gcc>   # 항목 btfast: 순정 설정 서비스에 실제로 쓰고 되돌리기 (build_package.py --arm-cc 뒤)
sh tests/touch_fixture_test.sh <차량 /jci/sm 폴더> <펌웨어 rootfs>
python3 tests/meters_daemon_test.py      # METERS_CFLAGS="-g -fsanitize=address,undefined" 로도
node tests/meters_gui_test.js
```

동시 SAVE LOGS 검사는 두 번째 메뉴가 끝날 때까지 첫 번째 저장 잠금을 유지합니다.
계기판 검사는 시작한 데몬의 첫 연결을 기다립니다. 페이지 보고를 보낸 뒤에는 같은 연결에서 뒤이어 보낸 Ping의 응답을 받은 다음 로그의 기록 및 생략 여부를 확인합니다.

연료 차단 검사는 데몬에 마지막 연료 변화 후 1,499 ms와 1,500 ms를 입력하고 다음 연료 변화에서 해제되는지 확인합니다. 소켓 검사는 데몬의 단조 시계를 진행하면서 4초 뒤의 페이지 연결, 10초의 페이지 연결 제한, 3초의 진단 연결 제한을 실제 소켓으로 확인합니다.
D-Bus 미연결 상태와 백그라운드 계기판의 CPU 사용량은 실제 관찰 시간을 기준으로 2초당 CPU 초로 환산합니다. 공유 작업자는 측정값을 출력하며 전용 작업자의 `MX5_PHYSICAL_LANE=1` 실행이 각각 0.5초와 0.3초 미만인지 판정합니다. 데몬이 정지했거나 측정된 실행 대기·제한 시간이 초과를 가릴 수 있으면 공통 판정 절차에 따라 다시 측정합니다. 별도 빌드를 지정하는 `METERS_EXE` 실행에서도 그 실행 파일의 소켓 종료와 종료 사유를 확인합니다. 정확한 기한은 현재 소스를 빌드한 호스트 데몬에서 확인합니다.

계기판 데몬은 ARM으로 빌드해야 합니다. `build_package.py`와 `make_release_zip.py`에 `--arm-cc <m3 툴체인 gcc>`를 줍니다([`aa-dr/docs/toolchain.md`](aa-dr/docs/toolchain.md)의 고정 툴체인, 받아 두면 `aa-dr/tools/m3-toolchain/`). 릴리즈 ZIP은 데몬 없이는 만들어지지 않습니다.
터치 설치기 전체 테스트에도 `--arm-cc`로 만든 Wi-Fi 진단 레시피가 필요합니다. 테스트는 이 입력이 없으면 시작 단계에서 빌드 명령을 안내합니다.
ARM 빌드에는 Wi-Fi 드라이버의 부팅 시 사용 여부를 결정하는 실행 파일도 포함됩니다. 설치기는 임시 파일의 MD5를 패키지 값과 대조하고 동기화한 뒤 `radio/pick-native`로 교체합니다. 파일이 없거나 실행할 수 없거나 시작 전 자체 검사에 실패하면 기존 셸이 선택을 수행합니다. 선택을 시작한 뒤 작업자가 중단되면 원래 부팅 스크립트가 커널 상태를 확인합니다. 초기화 기록이 남은 다음 부팅에서는 순정 드라이버를 사용합니다.
대화창과 재시작 감시가 로그를 닫은 뒤 결과를 읽습니다. 잠금 검사는 파일 잠금을 직접 잡고, 프로파일러 검사는 2초 대기 단계에 맞춰 기록을 발행합니다.

릴리즈는 USB ZIP 하나입니다(`tools/release_build.py`, v1.1.0부터). CMU TUNE, mazda-aa-dr, AA TOUCH(oem-aa-mod 0.10.0), DRIVE TOUCH(TouchTune 1.2.1)가 함께 들어 있습니다. 절차는 아래 "릴리즈 절차", 차에서 INSTALL이 도는 순서와 화면은 [car/README.md](car/README.md)에 있습니다.
- 외부 패키지는 빌드할 때 받고 sha256으로 고정합니다. 저장소에는 넣지 않습니다.
- mazda-aa-dr은 자체 검증을 거친 ZIP을 넣습니다. 그 ZIP이 이 저장소의 어느 커밋에서 빌드됐는지 확인하고, 그 뒤로 aa-dr의 제품 입력이 바뀌었으면 빌드를 멈춥니다.
- 차에서는 키보드를 쓰지 않습니다. USB를 꽂으면 첫 화면이 네 구성요소와 다섯째 `WIRELESS AA`의 상태를 보여 주고, `INSTALL` 한 번으로 필요한 것만 설치·업데이트한 뒤 한 번 재시작합니다. `SAVE LOGS`는 두 도구의 기록을 한 폴더에 모읍니다. 화면 동작과 문제가 생겼을 때의 복구는 [car/README.md](car/README.md) "통합 설치기"에 있습니다. 통합 설치기의 사용 안내서는 ZIP에 넣지 않습니다. 화면만 보고 쓸 수 있어야 합니다.

무선을 켠 차는 매 무선 시동에서 Android Auto에 60 fps 사본(`aac60`)을 먼저 쓰고, 쓸 수 없으면 30 fps 사본(`aac`), 둘 다 쓸 수 없으면 순정 설정(지원 배치에서는 60 fps)으로 시작합니다(`waa/shim/CONTROL.md`). 그래서 60 fps 제안만으로는 `aac60`이 선택됐는지 알 수 없고, 무선 내보내기의 shim 기록(`shim-log`)에서 `fps_trial used=`로 확인합니다. 그림 여러 장이 한꺼번에 늦게 도착하면 묵은 그림을 건너뛰는 따라잡기도 함께 들어 있습니다.

설치 제한으로, `INSTALL` 중 새 Android Auto 설정 파일을 쓴 직후 전원이 끊겨 이전 버전으로 부팅되면 설치를 다시 마칠 때까지 그 버전도 30 fps를 제안할 수 있습니다.

## mazda-aa-dr과 함께 쓰기

mazda-aa-dr([`aa-dr/`](aa-dr/))은 `sm.conf`의 해시를 고정해 둡니다. 그래서 `sm.conf`가 바뀌면 다시 등록해야 합니다.
- INSTALL은 `sm.conf`를 바꾸는 단계(AA TOUCH, CMU TUNE)를 모두 마친 뒤 mazda-aa-dr을 설치하거나 다시 등록합니다(`tools/rebaseline.sh`, `aa-dr/docs/INTEROP_KO.md` contract 1).
- 무선 AA 전환 도우미가 정상 형식으로 응답하면 터치 로그에 표준 출력과 결과를 기록합니다. 거절된 경우에는 검증된 사유 코드도 기록합니다.
- 등록에 실패하면 그 단계에서 멈추고 화면에 알립니다. 등록이 도중에 끝났다고 나오면 첫 화면에서 AA DR 상태를 확인하십시오. 새 설정을 확인한 뒤 정리만 실패한 경우에도 이 메시지가 나옵니다.
- 릴리즈 USB의 mazda-aa-dr은 진입 파일(`.up`) 하나만 빼고 `SHA256SUMS`까지 바이트 그대로 넣습니다.

통합 설치기(`car/touch.sh`)가 mazda-aa-dr에 기대는 것(약속 전체는 `aa-dr/docs/INTEROP_KO.md` contract 1):

| 항목 | 쓰는 곳 |
|---|---|
| USB 루트의 `trial` 메뉴 1(설치), 3(로그 저장), 4(제거). 설치 성공은 `installed.txt`가 바뀌었고 설치판이 USB 판과 같으며 `rebaseline.sh --check`가 `match`인 것으로 판단 | INSTALL, REINSTALL, SAVE LOGS, REMOVE |
| `trial` 메뉴 6(남긴 파일 모두 삭제, 확인으로 6을 한 번 더). 결과는 `/data_persist/mx5-aa-dr`와 `/data_persist/waa`가 모두 없어졌는지, 무선 파일을 지웠으면 이번 부팅의 새 완료 보고로 판단([INTEROP_KO.md](aa-dr/docs/INTEROP_KO.md) 계약) | REMOVE의 재시작 뒤 마무리(CMU TUNE 1.2.3부터) |
| 차의 `/data_persist/mx5-aa-dr/tools/rebaseline.sh` (`--check`, 등록) | sm 파일이 바뀐 뒤 다시 등록 |
| `/data_persist/mx5-aa-dr/installed.txt`의 `^version=`과 USB `bundle-version` | 설치할지 업데이트할지 |
| 공유 잠금 `/tmp/.mx5dr-mount.lock` (`flock -n`) | 두 도구가 동시에 파일을 바꾸지 않게 |
| ZIP 형식, 세 버전 표시 일치, `rebaseline.sh --version` = `contract=1` | 빌드가 검사 |

## 릴리즈 단계의 일상 검증

일반 사용자로 Linux 체크아웃에서 `./tests/release_daily.sh`를 실행하십시오. 한 묶음만 실행하려면
예를 들어 `./tests/release_daily.sh arm`을 사용하십시오. 필요한 도구와 비공개 입력 위치는
[릴리즈 설정](release.conf)과 `release.local.conf`를 따릅니다. 고정 ARM 툴체인, QEMU와
PRoot, 호스트 zlib 개발 헤더, 순정 파일, 차량 SM 내보내기, OEM 패키지와 프로필, 터널 DB를 미리 준비하십시오.
`CROSS_COMPILE`, `MX5DR_STOCK_ROOT`, `QEMU_ARM`, `MX5DR_PROOT` 등으로 작업자 경로를
지정할 수 있습니다. 전체 실행은 현재 소스에서 무선 ARM 빌드와 셸 시험용 번들을 임시로
하나씩 만들며, 검증 작업자가 준비한 `MX5DR_ARM_BUILD`와 `BUNDLE`도 사용할 수 있습니다.
`unified`는 이 체크아웃의 `out/cmutune`과 `out/cmutune-oracle`을 다시 만듭니다.

| 묶음 | 확인하는 내용 |
|---|---|
| `host` | PRoot 정리의 종료 코드와 파일 보존, 호스트 코어·센서·빌드 의존성 |
| `pack` | ARM 빌드 환경값을 지운 SAVE 용량 시험과 실제 ARM 해시 도구를 넣은 같은 대용량 USB 시험, 번들의 수집기·라이브러리 등 패키징 시험 |
| `arm` | 실제 G10 바이너리 두 개의 링크, 순정 ash에서 ARM 스트림 픽스처와 실제 AAC 자체 시험, 고정 툴체인의 ARM 시험 조각 `7/56` |
| `stock` | 순정 셸에서 G7 메뉴 전환과 복원, 순정 수신기의 비디오 창 시험 |
| `blm` | 정상 BLM L1 전체와 검증기 종료 뒤 순정 루트의 정리 |
| `replay` | 합성 터널 주행 한 건을 이전 릴리즈와 후보의 재생기로 실행하고 G11이 출력 바이트를 비교합니다. |
| `unified` | 릴리즈 스크립트 계약, syslog 규칙, USB 복구, 순정 펌웨어 목록, 호스트 셸의 라디오 선택, 순정 무선 터치 및 세 셸에서 OEM 입력을 사용한 AA 터치 |

빌드 없는 `pack`에서는 실제 ARM 해시 도구가 필요한 대용량 USB 사례만 건너뛸 수 있습니다.
빌드가 있는 묶음에서는 그 사례도 실행하며 건너뛴 시험이 있으면 실패합니다. G10 장시간
실행, 전체 ARM 시험과 전원 차단 지점, 실제 이전 버전과의 주행 재생, 완성된 ZIP의 검증과
업그레이드 시험(순정 차, 직전 릴리즈를 거친 차, AA TOUCH만 있고 주행 중 터치가 반만 설정된 차)은 릴리즈 단계에서 확인합니다.

## 릴리즈 절차

옛 `RELEASE_KO.md`(마지막 판은 커밋 a42976b1)에서 2026-12-07에 옮겼습니다. 스크립트가 대신하게 된 수동 절차(시험 목록, 빌드 명령, ZIP 확인)는 옮기지 않았습니다.

릴리즈 절차는 저장소 루트의 `release.sh`입니다. 입력 경로와 릴리즈별 게이트 설정은 `release.conf`에 있고, 이 기계에만 맞는 값은 `release.local.conf`(Git이 무시함)에 적습니다.

```sh
./release.sh check [X.Y.Z]                  # 입력·도구·버전·고정값·작업 트리 점검(무거운 일 없음)
REL_WIRELESS=1 ./release.sh aadr            # AA DR이 바뀌었을 때: HEAD의 AA DR 게이트
./release.sh pin                            # 게이트를 돌린 AA DR ZIP을 out/과 AA_DR_PUBLISHED에 넣고 커밋
./release.sh unified X.Y.Z                  # out/cmutune 재빌드, 릴리즈 ZIP, ZIP 검사, 통합 릴리즈 시험
./release.sh test X.Y.Z.N                   # 시험판: unified와 같은 빌드와 시험, 태그·릴리즈 없음(아래 "시험판")
./release.sh draft X.Y.Z --notes <노트 파일>  # master push, GitHub 초안 릴리즈, ntfy 알림(게시는 하지 않음)
```

- 순서는 `check` → (AA DR이 바뀌었으면 `aadr` → `pin`) → `unified` → `draft`입니다. pin 커밋이 aadr와 unified 사이에 있어야 하므로 전부를 한 번에 하는 명령은 없습니다.
- 결과: AA DR은 `out/aadr-gates/<커밋>-<n>/SUMMARY.txt`, 통합 릴리즈는 `out/release-vX.Y.Z/CI_SUMMARY.txt`이고 로그는 `out/release-vX.Y.Z/ci/`에 있습니다(빌드나 ZIP 만들기에서 실패하면 요약과 로그가 `out/release-vX.Y.Z.ci/`에 남습니다). 한 줄에 한 단계(결과, 걸린 시간, 메모)이고, 로그는 같은 폴더에 남습니다. 요약 파일은 처음부터 `result: incomplete`로 쓰고 단계가 끝날 때마다 한 줄씩 더합니다. 종료 코드는 0 통과, 1 실패, 3 통과했지만 단축 실행(`REL_SOAK=fast` 포함)입니다.
- `unified`는 SKIP이나 도구·입력이 없거나 root라서 건너뛴 검사를 실패로 봅니다. 셸 특성상 건너뛰는 검사는 실패가 아니고 그 줄에 `skips=N`으로 적습니다. meters_daemon도 다른 검사처럼 한 번 실행해 그 결과를 요약에 적습니다.
- e2e 시험(`tests/e2e_release_test.py`)은 순정 rootfs, 차량 export, qemu-arm, PRoot를 `release.conf`의 값(`E2E_ROOTFS`, `E2E_EXPORT`, `E2E_QEMU`, `E2E_PROOT` 환경 변수)으로 받습니다. 직접 돌릴 때 변수가 없으면 저장소 안의 기본 경로를 씁니다.
- `draft`는 CI_SUMMARY.txt가 그 ZIP(버전, 커밋, sha256)의 것이고 통과일 때만 실행됩니다(`--accept-summary`로 넘기면 그 사실을 `ci/draft-notes.md`에 덧붙인 노트로 올립니다). origin에 같은 태그가 다른 커밋을 가리키면 멈춥니다.
- 무거운 명령은 `nice -n 10`으로 돌고 `private/research/.heavy.lock`을 잡습니다. 다른 무거운 작업이 잠금을 쥐고 있으면 바로 멈추고, `RELEASE_WAIT=1`이면 기다립니다. `RELEASE_DRY_RUN=1`이면 실행하지 않고 명령만 출력합니다.
- `aadr`의 `stock` 단계는 무선 AA의 qemu 증명 셋(`waa/tests`의 aacfix·receiver·vwin·ping·vpudec·blm·e2e와 daemon ARM 시험)도 돌립니다(걸린 시간은 단계 기록에 남습니다). 이 게이트의 SKIP(입력·도구 없음)은 언제나 실패이고, `check`가 그 입력(oem-aa-mod 0.10.0의 `libpatch-aap_service.so`·`resources/`, Python cryptography, bash)을 점검합니다.
- `aadr`는 다른 단계보다 먼저 터널 DB를 그때의 최신 OSM으로 다시 만듭니다(`aa-dr/tools/refresh_tunnel_db.sh`, 설명은 [aa-dr/tools/README_MAP_AID.md](aa-dr/tools/README_MAP_AID.md)). AA DR 게이트 단계와 판정 규칙은 [aa-dr/tests/gates/README_KO.md](aa-dr/tests/gates/README_KO.md)에 있습니다. AA DR·무선 AA 구성요소의 호스트·ARM 시험(`make test` 등)은 `aadr`의 단계에서만 돕니다.
- `aadr`의 `host` 단계에서는 AA DR `make test`의 skip도 실패입니다(`aa-dr/tools/release/host-lib.sh`). 그 시험의 비공개 입력은 merge gate와 같습니다. `release.conf`의 `MX5DR_PYOSMIUM`(이 호스트의 python3용 pyosmium wheel), `MX5DR_MAP_AID_UPLOADS`(map-aid 회귀 시험에 쓰는 고정 업로드 목록), `MX5DR_MAP_AID_DB`, `MX5DR_ND_CAN_CSV`, `LIVI_RIG_DRIVER`가 그 입력이고, trip2·3·4·6은 `MX5DR_VEHICLE_EXPORT` 옆의 차량 업로드에서 풉니다(`aa-dr/tools/release/trips.py`). `check`가 이 입력들을 점검합니다.
- `aadr`는 `REL_WIRELESS=1 ./release.sh aadr`로 돌립니다. 그 값이 없으면 AA DR 묶음에 무선 AA가 빠지고, `pack` 단계의 무선 시험이 SKIP되어 게이트가 실패합니다(`REL_ALLOW_PACK_SKIP=1`이 아니면). 무선 AA가 든 묶음이면 `waa/`의 제품 입력이 바뀐 것도 AA DR을 다시 게이트할 이유가 됩니다(`unified`가 검사).
- `unified`는 항목 `radio`의 선택기를 `tests/radio_pick_test.sh`로 차의 BusyBox와 호스트 셸(`TEST_SHELL=sh`)에서 시험합니다. 차량 셸에서 기록 쓰기와 fsync, 해시, 모듈 삽입, 결과 보고 경계마다 장애를 주입합니다. 진단 초기화가 진행 중이지 않으면 순정 경로 결정이 18초 안에 끝나는지 확인합니다. 원래 셸의 시계를 앞뒤로 바꾸고, 1초부터 37초까지 매초 초기화가 완료되거나 실패하는 경우를 검사합니다. 연속한 두 관측 사이에 이름이 나타나거나 사라지는 순서도 검사합니다. 35초까지 회복하면 순정 설정이 한 번 실행되고, 그때까지 초기화 중이면 준비 표시가 생기지 않아야 합니다. 진단 삽입이 거절된 직후 선택기를 종료하거나 삽입 시점의 기록만 남긴 뒤 네 번의 모의 부팅에서 시도 한도를 확인합니다. 터치 설치 시험에서는 중단한 INSTALL을 재개하거나 REINSTALL이 실패해도 Wi-Fi 중단 기록이 유지되는지 검사합니다. 시스템 VM에서는 영구 저장소를 가린 상태에서 순정 도우미가 받은 바이트를 검사합니다. 이전 결함은 동일한 차량 셸 명령 앞에 `RADIO_HISTORY=<커밋>`을 붙여 재현합니다. 지원하는 커밋은 `c13c37bb`, `60c075c5`, `35710ceb`, `36cd2a12`입니다. `unified`는 Unicorn 시험 `tests/wl12xx_diag_test.py`·`tests/wl128x_fw_test.py`와 시스템 VM 시험 `tests/radio_vm_test.py`(순정 3.0.35 커널의 진단 사본 적재와 순정 대조 부팅, Docker 이미지 `cmutune-qemu:7.2.22`와 순정 커널 필요)도 이 서버에서 돌립니다.
- `unified`의 업그레이드 시험: `python3 tests/e2e_release_test.py <릴리즈 ZIP> stock|previous|partial`(MacBook pod에서 `stock`·`previous`는 각 6분쯤, `partial`은 1분 반쯤, 한 번에 하나씩: 메모리). `unified`는 세 경우를 모두 돌립니다. `stock`은 깨끗한 순정 차 → 새 릴리즈, `previous`는 깨끗한 순정 차 → 직전 공식 릴리즈 → 새 릴리즈입니다. `partial`은 짧은 확인입니다: AA TOUCH가 이미 있고 주행 중 터치는 진단 메뉴로 LVDS 속도 제한만 꺼 둔 차(Common.js 순정, BCM 키 없음: 첫 통합 릴리즈 전의 주인 차)에서 새 릴리즈의 INSTALL 한 번으로 진짜 TouchTune이 Common.js와 두 키를 마저 설정하는지 봅니다. 직전 공식 릴리즈는 시험이 스스로 찾습니다: GitHub에 게시된 릴리즈(초안·prerelease 제외) 가운데 새 릴리즈 번호(ZIP의 `build-info.txt`)보다 낮은 가장 높은 `vX.Y.Z`의 ZIP입니다(로컬 Git 태그는 보지 않음. 네 자리 시험 빌드 번호는 릴리즈가 아님. 받은 ZIP은 `.sha256`과 대조하고 ZIP 자신의 `build-info.txt`가 그 번호인지 확인해 `out/previous-release`에 둠). 손으로 관리하는 이전 릴리즈 목록은 없습니다. 새 릴리즈가 무엇을 올려야 하는지는 화면이 아니라 두 ZIP에서 읽습니다(각 ZIP이 싣는 CMU TUNE, AA DR, AA TOUCH 버전): 더 새로운 부분은 첫 화면에서 모두 UPDATE 줄이어야 하고 INSTALL 버튼이 있어야 하며, INSTALL과 재시작 뒤 차의 버전이 새 ZIP과 정확히 같아야 합니다. 세 경우 모두 INSTALL 뒤와 재시작 뒤에, 릴리즈가 차에 그대로 복사하는 파일(AA DR, 무선 AA, CMU TUNE, AA TOUCH: 시험의 `PLACES`) 전부가 새 ZIP의 파일과 같아야 합니다. 새 ZIP의 파일은 모두 `PLACES`에 있거나 USB에서만 쓰는 파일 목록(`USB_ONLY`)에 있어야 하므로, ZIP에 파일을 더하면 둘 중 한 곳에 적어야 시험이 통과합니다. 새로 싣는 것이 하나도 없을 때만(포장만 바뀐 릴리즈) 첫 화면에 INSTALL이 없어도 되고, 그때 `previous`는 차의 버전과 파일이 그대로이고 재시작 요청이 없는지를 확인하고 나머지 흐름을 이어 갑니다. 깨끗한 순정 차는 순정 rootfs 사본 그대로입니다(영구 파티션 비어 있음, NVRAM 공장값: AA DR·CMU TUNE·AA TOUCH·TouchTune 흔적 없음). 주인 차의 export에서 AA TOUCH의 sm 줄과 AA DR의 autostart 블록을 빼면 순정 rootfs의 파일과 같다는 것을 시험이 시작할 때 확인합니다. 차의 BusyBox 1.19·openssl(qemu-arm)과 진짜 aa-dr 스크립트로 (직전 릴리즈 설치 →) INSTALL → SAVE LOGS → REINSTALL → REMOVE → (재시작 뒤) 남은 파일 삭제 → INSTALL을 돌려 sm 파일·autostart·AA DR 상태·재시작 횟수를 대조합니다. 순정 차에서는 AA TOUCH 추가와 TouchTune의 진짜 설치기가 새 릴리즈에서 돌고, `previous`에서는 직전 릴리즈에서 돕니다. 필요한 비공개 입력(`private/`, `aa-dr/private-data/`)이 없으면 SKIP입니다. 대역(화면, SafeReboot, 시동을 흉내 내는 테스트용 guard, sha256 등)은 스크립트 머리말에 있습니다. 설치기가 무선 상태를 읽을 때는 차에 설치된 guard 파일(릴리즈의 ARM 실행 파일)을 바꾸지 않고 PRoot·qemu-arm으로 그대로 실행합니다.

### 버전

릴리즈 노트는 GitHub 릴리즈 본문에만 씁니다. 저장소 문서에는 노트를 쌓지 않습니다.

- 릴리즈 버전은 저장소 태그 `vX.Y.Z` 하나입니다. 시험판 번호는 아래 "시험판"을 따릅니다.
- 구성요소 버전은 따로 갑니다. 차는 구성요소 버전을 보고 설치할지 건너뛸지 정합니다.
  - CMU TUNE: [`tools/build_package.py`](tools/build_package.py)의 `VERSION`
  - AA DR: [`aa-dr/packaging/bundle-version`](aa-dr/packaging/bundle-version). 제품 입력(`aa-dr/src`, `aa-dr/packaging`, `aa-dr/Makefile`, `aa-dr/tools/analyze_logs.py`, 무선 AA가 든 묶음이면 `waa/`의 제품 입력도)이 바뀐 릴리즈에서만 올립니다. 같은 판은 다시 고정할 수 없습니다. 새 판을 고정하기 전에는 `check`를 버전 없이 돌립니다(버전을 주면 새 고정값까지 확인합니다).
- 외부 패키지 판과 sha256은 `tools/release_build.py`의 `THIRD_PARTY`에 고정돼 있습니다.

### 시험판

정식 릴리즈 전에 차에서 확인할 빌드입니다(2026-12-09 결정).

- **번호**: 시험판은 `<마지막 정식 번호>.<n>`입니다. CMU TUNE 1.2.16 뒤의 시험판은 1.2.16.1, 1.2.16.2이고, 차는 1.2.16 < 1.2.16.1 < 1.2.16.2 < 1.2.17 순서로 봅니다. 통합 릴리즈 번호와 AA DR도 같습니다.
- **정식 번호를 쓰지 않습니다**: 정식 릴리즈는 숫자 세 개를 유지하고 다음 번호를 씁니다. 시험판은 정식 번호를 차지하지 않습니다. 시험판 구성요소의 번호는 최신 정식 태그에 실린 **그 구성요소**의 번호 뒤에 `.<n>`을 붙입니다. v1.6.14에는 CMU TUNE 1.2.16과 AA DR 1.0.25가 실려 있으므로 시험판은 1.2.16.1, 1.0.25.1입니다. 1.2.17.1처럼 다음 정식 번호에 붙이면 안 됩니다. 그러면 그 시험판을 설치한 차가 실제 1.2.17이 담긴 USB를 더 오래된 것으로 봅니다. `<n>`은 1부터, 앞에 0 없이 씁니다(1.2.16.0은 차가 1.2.16과 같은 번호로 보고, `.01`은 차가 `.1`과 같은 번호로 봅니다). 시험판 `X.Y.Z.N`에서 최신 정식 태그 이후 제품 입력이 바뀐 구성요소는 `<그 구성요소의 정식 번호>.N`(통합 번호와 같은 `N`)이고, 바뀌지 않은 구성요소는 정식 번호 그대로 둡니다. 예: 1.6.14.1 뒤에 CMU TUNE을 다시 고친 1.6.14.2는 CMU TUNE 1.2.16.2입니다. 1.2.16.1을 다시 쓰면 1.6.14.1을 설치한 차가 같은 번호로 보고 CMU TUNE 갱신을 건너뜁니다. AA DR도 같아서, 1.6.14.1 이후 AA DR을 고치지 않았어도 v1.6.14 이후 바뀌어 있으면 1.6.14.2에는 1.0.25.2로 다시 게이트하고 고정합니다.
- **정식 번호는 건너뛰지 않습니다**: 통합 번호는 최신 정식 태그의 바로 다음 번호이고, 바뀐 구성요소는 그 태그에 실린 자기 번호의 바로 다음 번호, 바뀌지 않은 구성요소는 그 번호 그대로입니다. 다음 번호는 마지막 숫자에 1을 더한 번호이거나, 가운데 또는 첫 숫자에 1을 더하고 그 뒤 숫자를 0으로 한 번호입니다(1.6.14 다음은 1.6.15, 1.7.0, 2.0.0).
- **ZIP만 냅니다**: 시험판은 GitHub 릴리즈나 태그를 만들지 않고 ZIP을 링크로만 전달합니다.

`release.sh`가 이 규칙을 검사합니다. `test`는 숫자 네 개만 받고 태그·릴리즈·push를 하지 않으며, `unified`와 `draft`는 숫자 네 개를 거절합니다. `check X.Y.Z[.N]`은 위 규칙에 어긋나는 번호를 문제로 적습니다: 정식 릴리즈에 든 시험판 구성요소 번호, 건너뛴 정식 번호, 최신 정식 태그의 `.<n>`이 아닌 시험판 번호, 바뀐 구성요소가 `<정식 번호>.N`(같은 `N`)이 아니거나 바뀌지 않은 구성요소가 정식 번호가 아닌 시험판 구성요소 번호, `.0`과 `.01`처럼 앞에 0이 붙은 차수.

1. **작업 트리**: master에서 시험판 브랜치와 작업 트리를 만듭니다. 예: `git worktree add .worktrees/test-1.6.14.1 -b test-1.6.14.1 master`
2. **번호**: 바뀐 구성요소에만 시험판 번호를 씁니다. CMU TUNE은 `tools/build_package.py`의 `VERSION`(예: `1.2.16.1`), AA DR은 `aa-dr/packaging/bundle-version`(예: `1.0.25.1`)입니다. AA DR이 바뀌었으면 같은 커밋에서 `release.conf`의 AA DR 게이트 설정도 직전 고정 ZIP의 값으로 바꿉니다([aa-dr/tests/gates/README_KO.md](aa-dr/tests/gates/README_KO.md) "릴리즈에서 돌리는 순서"의 설정 단계). 1.0.25.1이면 직전 고정 ZIP은 1.0.25이고, `REL_PREVIOUS_TAG=v1.0.25`, `REL_PREVIOUS_SHA256=90d3612d56cd4fa20176ee6bc17bfbabb35ce6cabcf57830183d05ecb61de500`(`tools/release_build.py`의 `AA_DR_PUBLISHED`에 있는 1.0.25 값), `G11_BASE_COMMIT=738ba7bb30386972cb9fe1c67402468413d893a7`(그 ZIP을 빌드한 커밋)입니다. 버전 파일과 `release.conf`를 함께 커밋합니다(`pin`은 `tools/release_build.py`만 커밋하고, `test`는 작업 트리가 깨끗해야 시작합니다). `out/mazda-aa-dr-v1.0.25.zip`과 `.sha256`도 있어야 합니다. 그다음 버전 인수 없이 `./release.sh check`를 돌려 문제가 없는지 확인하고, `REL_WIRELESS=1 ./release.sh aadr`, `./release.sh pin` 순서로 돌립니다. `check`, `aadr`, `pin`은 AA DR 번호가 위 규칙(최신 정식 태그의 번호 그대로, 그 다음 번호, 또는 그 번호의 `.<n>`)에 맞지 않거나, 두 버전 파일이 모두 시험판 번호인데 `.<n>`이 서로 다르면 멈춥니다(`check`는 작업 파일, `aadr`는 빌드할 커밋, `pin`은 게이트가 빌드한 커밋의 두 번호를 봅니다).
3. **빌드와 시험**: `./release.sh test X.Y.Z.N`(예: `./release.sh test 1.6.14.1`). `unified`와 같은 시험을 모두 돌리고, ZIP은 `out/release-vX.Y.Z.N/mazda-cmu-tune-vX.Y.Z.N.zip`, 결과는 `out/release-vX.Y.Z.N/CI_SUMMARY.txt`에 남습니다. 차가 거친 순서대로 올리는 시험(`tests/e2e_release_test.py`)도 이 명령이 `release.conf`와 `release.local.conf`의 펌웨어·차량 내보내기·QEMU 경로와 함께 돌립니다. 그 시험을 따로 돌리지 말고 `./release.sh test X.Y.Z.N`으로 돌립니다(단독 실행은 그 경로를 받지 못해 건너뛰고도 성공을 반환합니다). 돌릴 명령은 `RELEASE_DRY_RUN=1 ./release.sh test X.Y.Z.N`으로 볼 수 있습니다.
4. **전달**: ZIP과 `.sha256`을 링크로 전달합니다. 태그, GitHub 릴리즈, ntfy 알림은 만들지 않습니다.

### 사람이 하는 단계

**게시 요청 전에 검증을 마칩니다.** 버전 변경까지 포함한 후보로 전체 시험을 돌립니다. `stock`·`previous`·`partial`이 차주의 현재 설치 상태를 포함하지 않으면 그 상태에서 시작하는 경로도 따로 확인합니다. 특히 예전 시험판과 정식판의 구성요소 버전(CMU TUNE·AA DR)이 같아도 파일은 다를 수 있습니다. 실제로 누를 수 있는 버튼부터 재시작 뒤 설치된 파일까지 대조하십시오.

게시 요청을 받으면 검증한 후보와 게시할 커밋의 트리가 같은지 `git diff --exit-code <검증한 커밋> <게시할 커밋>`으로 확인합니다. 같은 소스와 입력으로 끝낸 장시간 시험은 반복하지 않습니다. 최종 ZIP의 커밋과 해시, `draft`가 요구하는 검증 결과는 실제 게시할 파일과 일치해야 합니다.

1. **리뷰**: 직전 릴리즈 태그부터 `codex review --base <태그>`로 전체를 다시 보고, 독립 리뷰도 받습니다. 지적이 없을 때까지 고칩니다.
2. **버전 올리기**: 바뀐 구성요소의 버전을 올리고 커밋한 뒤 push합니다.
3. **초안**: `release.sh`를 `unified`까지 돌린 뒤, `release_build.py`가 만든 노트 초안에 게이트 결과(`CI_SUMMARY.txt`, AA DR `SUMMARY.txt`)를 채워 `./release.sh draft X.Y.Z --notes <노트 파일>`로 초안 릴리즈를 만듭니다. AA DR을 다시 게이트하지 않은 릴리즈는 노트에 고정된 AA DR ZIP(판, sha256)과 그 게이트 기록을 다시 썼다고 적습니다. 초안에는 ZIP과 `.sha256`이 이미 올라가 있습니다.
4. **게시**
   - 먼저 빌드한 커밋에 태그를 답니다. ZIP의 `cmutune/build-info.txt`에 있는 `commit=`과 같아야 합니다.
     ```sh
     c=$(unzip -p out/release-vX.Y.Z/<ZIP> cmutune/build-info.txt | sed -n 's/^commit=//p')
     [ "$c" = "$(git rev-parse HEAD)" ] && git tag -a vX.Y.Z -m vX.Y.Z "$c" && git push origin vX.Y.Z
     ```
     태그 없이 게시하면 GitHub가 초안의 대상 커밋에 태그를 만들지만, 태그를 먼저 달아 두어야 origin의 태그가 ZIP과 같은 커밋인지 확인한 뒤 게시할 수 있습니다. 다음 릴리즈의 버전 확인과 변경 노트가 그 태그에서 계산되므로 태그는 ZIP의 커밋이어야 합니다.
   - 게시 직전에 origin의 태그가 같은 커밋인지 확인합니다: `[ "$(git ls-remote origin 'refs/tags/vX.Y.Z^{}' | cut -f1)" = "$c" ]`.
   - `gh release edit vX.Y.Z -R junoh-moon/mazda-cmu-tune --draft=false --prerelease=false --verify-tag`로 초안을 게시합니다(`--verify-tag`: 태그가 origin에 없으면 멈춤). 2026-11-30 결정부터 릴리즈는 시험판 표시 없이 정식으로 게시합니다.
5. **재확인**: 올린 ZIP을 다시 받아 sha256을 대조합니다.

## 라이선스

[MIT](LICENSE). `aa-dr/` 포함 저장소 전체에 적용됩니다. 예외는 다음과 같습니다.
- `vm/qemu-7.2.22-cmu-gpio-readback.patch`는 QEMU를 수정하는 파일이므로 GPL-2.0-or-later입니다.
- `aa-dr/packaging/usb-entry/`의 `run.js`와 MP3 제목 형식은 라이선스가 없는 외부 저장소에서 온 것이라 MIT로 다시 허락하지 않습니다.
- AA DR에 든 OSM 터널 데이터베이스는 ODbL 1.0입니다([`aa-dr/packaging/MAP_DATA_NOTICE.md`](aa-dr/packaging/MAP_DATA_NOTICE.md)).

v0.7.7까지는 GPL-3.0이었습니다. 저작자가 한 사람이라 2026-11-05에 MIT로 바꿨습니다.

Mazda, Mazda Connect, MX-5는 각 소유자의 상표입니다. 이 프로젝트는 Mazda나 다른 어떤 업체와도 관계가 없습니다.
