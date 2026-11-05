# mazda-cmu-tune

Gen6 Mazda Connect 헤드유닛(CMU)을 순정 펌웨어 그대로 두고 가볍게 다듬는 도구입니다. 쓰지 않는 서비스를 끄고, 알려진 버그를 고치고, 부팅과 메모리를 측정합니다.

이 저장소에는 두 프로젝트가 함께 있습니다. 릴리즈 USB 하나에 둘을 같이 담기 때문입니다.

| 폴더 | 내용 |
|---|---|
| 루트 (`car/`, `tools/`, `meters/` 등) | CMU TUNE |
| [`aa-dr/`](aa-dr/) | mazda-aa-dr: Android Auto 터널 추측 항법. 2026-11-05에 별도 저장소의 히스토리를 그대로 옮겨 왔습니다. 문서에 적힌 예전 커밋 해시는 [`aa-dr/docs/MONOREPO_COMMIT_MAP.txt`](aa-dr/docs/MONOREPO_COMMIT_MAP.txt)에서 새 해시를 찾을 수 있습니다. 태그는 `aa-dr/vX.Y.Z`입니다. |

- 대상: 2019 MX-5 ND2, Mazda Connect **NA 74.00.324A**. 다른 펌웨어에서는 설치기가 스스로 거부합니다.
- 상태: **실차 미검증.** 호스트 fixture 테스트와 원본 Service Manager를 띄운 QEMU 의존성 검증까지만 통과했습니다.

## 안전 고지

- 차량 시스템을 수정하는 도구입니다. **사용에 따른 책임은 전적으로 사용자에게 있습니다.** 보증은 없습니다(LICENSE 참조).
- **주행 중에는 절대 조작하지 마십시오.** 모든 작업은 주차 상태에서 합니다.
- 바꾸는 파일은 모두 백업하고, 메뉴 한 번으로 원래 바이트 그대로 되돌릴 수 있습니다.
- UI 확인이 없는 부팅이 두 번 이어지면 자동으로 순정으로 되돌립니다. 다만 이것이 모든 고장을 막아 주지는 않습니다.

## 무엇을 하나

| 항목 | 내용 |
|---|---|
| 서비스 비활성화 | TV/DVD, CD, DAB, SiriusXM, Pandora, Stitcher, Aha 관련 14개 서비스를 끕니다. 의존 관계는 검증된 방식으로 정리합니다(`profiles/phase1.json`, `tools/sm_optimize.py`). |
| Websockets.js 수정 | `_isStack`/`_delStack` 호출이 매번 TypeError를 내는 두 줄 버그를 고칩니다(`patches/`). |
| 시리얼 콘솔 로그 | syslog-ng의 시리얼 출력 대상을 `/dev/null`로 돌립니다. |
| 측정 도구 | 부팅 단계별 시각과 메모리 스냅샷을 기록합니다(`car/profiler.sh`). |
| 계기판 (Meters) | `Applications`에 `Meters`를 더합니다. 데이터 데몬(`meters/daemon`)이 순정 SMDB를 잠금 없이 읽어 로컬 WebSocket으로 보내고, 화면 앱(`meters/gui`)이 캔버스로 그립니다. 근거와 설계는 [PHASE2_KO.md](PHASE2_KO.md). |

목표와 진행 상황은 [GOALS_KO.md](GOALS_KO.md), 분석 기록은 [PHASE1_KO.md](PHASE1_KO.md), 실차 절차는 [FIELD_PHASE1_KO.md](FIELD_PHASE1_KO.md)에 있습니다.

## 순정 파일은 들어 있지 않습니다

이 저장소에는 Mazda 펌웨어 파일이나 그 디컴파일 결과가 없습니다.

v0.4.0부터 USB 묶음에도 순정 파일에서 만든 결과물이 들어가지 않습니다. 차가 **자기 파일을 직접 고칩니다.**
- 묶음에는 편집기(`car/smedit.awk`, `car/textedit.awk`)와 레시피(`recipes/`)만 들어 있습니다. 레시피는 끌 서비스 이름과, 고칠 줄과 바꿀 줄의 목록입니다.
- 편집기는 레시피가 정확히 들어맞을 때만 고치고, 조금이라도 다르면 아무것도 바꾸지 않습니다.
- 차의 `sm.conf`가 터치 모드나 다른 패치로 조금 다른 상태여도, 레시피가 들어맞으면 그대로 적용됩니다.

빌드할 때는 레시피가 기존 호스트 패처(`tools/sm_optimize.py`, `patches/*.py`)와 바이트 단위로 같은 결과를 내는지 검증합니다. 그래서 차량 `/jci/sm` 폴더와 펌웨어 rootfs가 여전히 필요합니다. 검증용 결과물은 `out/cmutune-oracle/`에 남는데, 순정에서 만든 것이므로 공유하지 마십시오.

```sh
python3 tools/build_package.py --car-sm <차량에서 받은 /jci/sm 폴더> --rootfs <펌웨어 rootfs> --out out/cmutune
sh tests/recipe_test.sh <차량 /jci/sm 폴더> <펌웨어 rootfs>     # AWKS="awk|busybox awk|<차 BusyBox> awk"
sh tests/car_fixture_test.sh <차량 /jci/sm 폴더> <펌웨어 rootfs>
sh tests/touch_fixture_test.sh <차량 /jci/sm 폴더> <펌웨어 rootfs>
python3 tests/meters_daemon_test.py      # METERS_CFLAGS="-g -fsanitize=address,undefined" 로도
node tests/meters_gui_test.js
```

계기판 데몬은 ARM으로 빌드해야 합니다. `build_package.py`와 `make_release_zip.py`에 `--arm-cc <m3 툴체인 gcc>`를 줍니다([`aa-dr/docs/toolchain.md`](aa-dr/docs/toolchain.md)의 고정 툴체인, 받아 두면 `aa-dr/tools/m3-toolchain/`). 릴리즈 ZIP은 데몬 없이는 만들어지지 않습니다.

USB에 풀기만 하면 되는 ZIP은 `tools/make_release_zip.py`로 만듭니다(같은 인자에 `--mx5dr-zip <mazda-aa-dr 릴리즈 ZIP>`, `--out cmutune-vX.Y.Z.zip`).
- mazda-aa-dr ZIP은 aa-dr 자체 릴리즈 절차(고정 툴체인 빌드, QEMU·리플레이 게이트)로 만든 것을 씁니다.
- 그 ZIP이 이 저장소의 어느 커밋에서 빌드됐는지 확인하고, 그 뒤로 aa-dr의 제품 입력(`aa-dr/src`, `aa-dr/packaging`, `aa-dr/Makefile`, `aa-dr/tools/analyze_logs.py`)이 바뀌었으면 빌드를 멈춥니다. 알고 묶을 때만 `--mx5dr-drift-ok`를 주고, 릴리즈 노트에 적습니다.
- 차에서는 키보드를 쓰지 않습니다. USB를 꽂으면 뜨는 화면 버튼(`car/touch.sh`)에서 `INSTALL` 또는 `REMOVE`를 누르면 됩니다. 창을 그냥 닫는 `CLOSE`는 `MORE` 안에, 로그 저장과 mazda-aa-dr 화면은 `MORE` → `TOOLS` 안에 있습니다.
- v0.4.0부터 ZIP의 `cmutune/`에는 순정 파일이 들어 있지 않습니다. 다만 레시피에 순정 코드의 짧은 줄(고칠 줄)이 들어 있으므로, 공개 여부는 따로 판단합니다. 지금은 비공개 레포의 릴리즈에만 올립니다.

## mazda-aa-dr과 함께 쓰기

mazda-aa-dr([`aa-dr/`](aa-dr/))은 `sm.conf`의 해시를 고정해 둡니다. 그래서 CMU TUNE을 설치하거나 제거하면 mazda-aa-dr도 새 `sm.conf`로 다시 등록해야 합니다.
- `INSTALL`/`REMOVE`가 차에 설치된 mazda-aa-dr의 `tools/rebaseline.sh`로 다시 등록까지 이어서 처리합니다. 재설치가 아니므로 버전과 실험 기능 설정은 그대로입니다.
- 차의 mazda-aa-dr이 이 스크립트가 없는 구버전이면, 같은 버튼으로 USB에 든 mazda-aa-dr로 먼저 업데이트합니다.
- 다시 등록에 실패하면 설치를 되돌립니다.
- 릴리즈 USB에는 mazda-aa-dr v1.0.4 이후의 ZIP을 넣습니다. mazda-aa-dr의 진입 파일(`.up`) 하나만 빼고, 나머지는 `SHA256SUMS`까지 바이트 그대로 넣습니다.
- 릴리즈 절차와 두 제품 사이의 약속은 [RELEASE_KO.md](RELEASE_KO.md)에 있습니다.

## 라이선스

[MIT](LICENSE). `aa-dr/` 포함 저장소 전체에 적용됩니다. 예외는 [NOTICE.md](NOTICE.md)에 있습니다.
- `vm/qemu-7.2.22-cmu-gpio-readback.patch`는 QEMU를 수정하는 파일이므로 GPL-2.0-or-later입니다.
- `aa-dr/packaging/usb-entry/`의 `run.js`는 라이선스가 없는 외부 저장소에서 온 것이라 MIT로 다시 허락하지 않습니다.
- OSM 터널 데이터는 ODbL 1.0입니다.

v0.7.7까지는 GPL-3.0이었습니다. 저작자가 한 사람이라 2026-11-05에 MIT로 바꿨습니다.

Mazda, Mazda Connect, MX-5는 각 소유자의 상표입니다. 이 프로젝트는 Mazda나 다른 어떤 업체와도 관계가 없습니다.
