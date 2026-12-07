# mazda-cmu-tune

Gen6 Mazda Connect 헤드유닛(CMU)을 순정 펌웨어 그대로 두고 가볍게 다듬는 도구입니다. 쓰지 않는 서비스를 끄고, 알려진 버그를 고치고, 부팅과 메모리를 측정합니다.

이 저장소에는 세 부분이 함께 있습니다. 릴리즈 USB 하나(cmu suite)에 모두 같이 담기 때문입니다. 최신 릴리즈는 [v1.6.14](https://github.com/junoh-moon/mazda-cmu-tune/releases/tag/v1.6.14)(CMU TUNE 1.2.16, AA DR 1.0.25)입니다.

| 폴더 | 내용 |
|---|---|
| 루트 (`car/`, `tools/`, `meters/` 등) | CMU TUNE |
| [`aa-dr/`](aa-dr/) | mazda-aa-dr: Android Auto 터널 추측 항법. 2026-11-05에 별도 저장소의 히스토리를 그대로 옮겨 왔습니다. 문서에 적힌 예전 커밋 해시는 [`aa-dr/docs/MONOREPO_COMMIT_MAP.txt`](aa-dr/docs/MONOREPO_COMMIT_MAP.txt)에서 새 해시를 찾을 수 있습니다. 태그는 `aa-dr/vX.Y.Z`입니다. 현재 상태는 [`aa-dr/docs/STATUS_KO.md`](aa-dr/docs/STATUS_KO.md). |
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
| 시리얼 콘솔 로그 | syslog-ng의 시리얼 출력 대상을 `/dev/null`로 돌립니다. |
| 측정 도구 | 부팅 단계별 시각과 메모리 스냅샷을 기록합니다(`car/profiler.sh`). |
| 화면 전환 기록 (`uiprobe`) | 순정 화면이 바뀔 때 준비 시간과 애니메이션 콜백 간격을 한 줄로 기록합니다. |
| Android Auto에서 나오는 전환 (`aafade`) | 실차 기록에서 확인한 순정 화면 네 곳으로 나올 때 목적 화면을 즉시 페이드인합니다. |
| 계기판 (Meters) | `Applications`에 `Meters`를 더합니다. 데이터 데몬(`meters/daemon`)이 순정 SMDB를 잠금 없이 읽어 로컬 WebSocket으로 보내고, 화면 앱(`meters/gui`)이 캔버스로 그립니다. 근거와 설계는 [meters/README.md](meters/README.md). |

Meters가 포트 충돌을 감지하면 `meters.txt`의 `port … held:` 줄에 로컬 루프백 여부와 원격 포트 번호(16진수 네 자리)를 남깁니다. 상대 주소는 기록하지 않습니다.

Meters의 DRIVE 화면에서 배경 캔버스를 쓸 수 없으면 직접 그리기로 전환합니다. 이때 기존 `meters.txt`의 `page` 줄에 `"gfx":"direct/원인"`이 붙습니다.

목표는 [AGENTS.md](AGENTS.md)의 "Goals", 판마다의 상태는 GitHub 릴리즈 노트, 분석 기록은 각 폴더의 README([tools](tools/README.md), [patches](patches/README.md), [car](car/README.md), [vm](vm/README.md)), 실차 절차는 [INSTALL_KO.md](INSTALL_KO.md)에 있습니다.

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

릴리즈는 USB ZIP 하나입니다(`tools/release_build.py`, v1.1.0부터). CMU TUNE, mazda-aa-dr, AA TOUCH(oem-aa-mod 0.10.0), DRIVE TOUCH(TouchTune 1.2.1)가 함께 들어 있습니다. 절차는 [RELEASE_KO.md](RELEASE_KO.md), 설계는 [UNIFIED_RELEASE_KO.md](UNIFIED_RELEASE_KO.md)에 있습니다.
- 외부 패키지는 빌드할 때 받고 sha256으로 고정합니다. 저장소에는 넣지 않습니다.
- mazda-aa-dr은 자체 검증을 거친 ZIP을 넣습니다. 그 ZIP이 이 저장소의 어느 커밋에서 빌드됐는지 확인하고, 그 뒤로 aa-dr의 제품 입력이 바뀌었으면 빌드를 멈춥니다.
- 차에서는 키보드를 쓰지 않습니다. USB를 꽂으면 첫 화면이 네 구성요소와 다섯째 `WIRELESS AA`의 상태를 보여 주고, `INSTALL` 한 번으로 필요한 것만 설치·업데이트한 뒤 한 번 재시작합니다. `SAVE LOGS`는 두 도구의 기록을 한 폴더에 모읍니다. 화면 동작의 자세한 설명은 [INSTALL_KO.md](INSTALL_KO.md)에 있습니다(ZIP에는 넣지 않습니다. 화면만 보고 쓸 수 있어야 합니다).

무선을 켠 차는 매 무선 시동에서 Android Auto에 60 fps 사본(`aac60`)을 먼저 쓰고, 쓸 수 없으면 30 fps 사본(`aac`), 둘 다 쓸 수 없으면 순정 설정(지원 배치에서는 60 fps)으로 시작합니다(`waa/shim/CONTROL.md`). 그래서 60 fps 제안만으로는 `aac60`이 선택됐는지 알 수 없고, 무선 내보내기의 shim 기록(`shim-log`)에서 `fps_trial used=`로 확인합니다. 그림 여러 장이 한꺼번에 늦게 도착하면 묵은 그림을 건너뛰는 따라잡기도 함께 들어 있습니다.

설치 제한으로, `INSTALL` 중 새 Android Auto 설정 파일을 쓴 직후 전원이 끊겨 이전 버전으로 부팅되면 설치를 다시 마칠 때까지 그 버전도 30 fps를 제안할 수 있습니다.

## mazda-aa-dr과 함께 쓰기

mazda-aa-dr([`aa-dr/`](aa-dr/))은 `sm.conf`의 해시를 고정해 둡니다. 그래서 `sm.conf`가 바뀌면 다시 등록해야 합니다.
- INSTALL은 `sm.conf`를 바꾸는 단계(AA TOUCH, CMU TUNE)를 모두 마친 뒤 mazda-aa-dr을 설치하거나 다시 등록합니다(`tools/rebaseline.sh`, `aa-dr/docs/INTEROP_KO.md` contract 1).
- 무선 AA 전환 도우미가 정상 형식으로 응답하면 터치 로그에 표준 출력과 결과를 기록합니다. 거절된 경우에는 검증된 사유 코드도 기록합니다.
- 등록에 실패하면 그 단계에서 멈추고 화면에 알립니다. 등록이 도중에 끝났다고 나오면 첫 화면에서 AA DR 상태를 확인하십시오. 새 설정을 확인한 뒤 정리만 실패한 경우에도 이 메시지가 나옵니다.
- 릴리즈 USB의 mazda-aa-dr은 진입 파일(`.up`) 하나만 빼고 `SHA256SUMS`까지 바이트 그대로 넣습니다.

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
업그레이드 이력은 릴리즈 단계에서 확인합니다.

## 라이선스

[MIT](LICENSE). `aa-dr/` 포함 저장소 전체에 적용됩니다. 예외는 [NOTICE.md](NOTICE.md)에 있습니다.
- `vm/qemu-7.2.22-cmu-gpio-readback.patch`는 QEMU를 수정하는 파일이므로 GPL-2.0-or-later입니다.
- `aa-dr/packaging/usb-entry/`의 `run.js`는 라이선스가 없는 외부 저장소에서 온 것이라 MIT로 다시 허락하지 않습니다.
- AA DR에 든 OSM 터널 데이터베이스는 ODbL 1.0입니다([`aa-dr/packaging/MAP_DATA_NOTICE.md`](aa-dr/packaging/MAP_DATA_NOTICE.md)).

v0.7.7까지는 GPL-3.0이었습니다. 저작자가 한 사람이라 2026-11-05에 MIT로 바꿨습니다.

Mazda, Mazda Connect, MX-5는 각 소유자의 상표입니다. 이 프로젝트는 Mazda나 다른 어떤 업체와도 관계가 없습니다.
