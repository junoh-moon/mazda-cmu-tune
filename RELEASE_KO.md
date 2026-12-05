# 릴리즈 절차

## 다음 릴리스의 무선 Android Auto 변경 사항

INSTALL 또는 REINSTALL 뒤 첫 시동부터 순정 Wi-Fi 칩 펌웨어와 기존 채널 6 설정(OLD)을 사용합니다. 진행 중이거나 보류된 시험, 다음 시동에 예약된 N3·N4도 여기서 끝납니다. 설치기는 기존 시험 기록과 플래시의 시험 이미지를 지웁니다. USB에 남은 예전 레시피도 사용하지 않습니다. 시험 때문에 주행 중 다시 연결하는 일은 없습니다.

INSTALL 도중 CMU TUNE 설치를 마치고 AA DR을 교체하기 전에 전원이 끊기면, 터치 화면에서 INSTALL을 다시 실행하여 끝낼 때까지 이전 버전의 Wi-Fi 펌웨어 시험이 계속됩니다.

화면의 **Wi-Fi changes paused.**는 진단 드라이버의 초기화 완료를 확인할 수 없을 때 표시합니다. 폰 확인 없이 끝난 시도로는 더 이상 멈추지 않습니다. 순정 드라이버로 Wi-Fi를 시작합니다. 다시 시도하려면 화면의 안내에 따라 TOOLS에서 REINSTALL을 선택하십시오. 다른 도구가 Wi-Fi 시작 파일을 관리하면 중지 사실만 표시합니다. 시험 펌웨어 설정을 건너뛰었다는 안내는 사라집니다.

통화 상태가 포함된 링크 기록, 칩과 블루투스의 상태, 오디오와 영상의 끊김 기록은 계속 수집합니다. REMOVE는 기존 순정 Wi-Fi 파일을 복원합니다.

## 릴리즈 스크립트 `release.sh` (2026-11-15부터)

릴리즈 절차는 저장소 루트의 `release.sh`입니다. 이 문서의 나머지 수동 절차는 아직 지우지 않은 참고 기록입니다. 입력 경로와 릴리즈별 게이트 설정은 `release.conf`에 있고, 이 기계에만 맞는 값은 `release.local.conf`(Git이 무시함)에 적습니다.

```sh
./release.sh check [X.Y.Z]                  # 입력·도구·버전·고정값·작업 트리 점검(무거운 일 없음)
./release.sh aadr                           # AA DR이 바뀌었을 때: HEAD의 AA DR 게이트
./release.sh pin                            # 게이트를 돌린 AA DR ZIP을 out/과 AA_DR_PUBLISHED에 넣고 커밋
./release.sh unified X.Y.Z                  # out/cmutune 재빌드, 릴리즈 ZIP, ZIP 검사, 모든 릴리즈 시험
./release.sh draft X.Y.Z --notes <노트 파일>  # master push, GitHub 초안 릴리즈, ntfy 알림(게시는 하지 않음)
```

- 순서는 `check` → (AA DR이 바뀌었으면 `aadr` → `pin`) → `unified` → `draft`입니다. pin 커밋이 aadr와 unified 사이에 있어야 하므로 전부를 한 번에 하는 명령은 없습니다.
- 결과: AA DR은 `out/aadr-gates/<커밋>-<n>/SUMMARY.txt`, 통합 릴리즈는 `out/release-vX.Y.Z/CI_SUMMARY.txt`입니다. 한 줄에 한 단계(결과, 걸린 시간, 메모)이고, 로그는 같은 폴더에 남습니다. 요약 파일은 처음부터 `result: incomplete`로 쓰고 단계가 끝날 때마다 한 줄씩 더합니다. 종료 코드는 0 통과, 1 실패, 3 통과했지만 단축 실행(`REL_SOAK=fast` 포함)입니다.
- `unified`는 SKIP이나 도구·입력이 없거나 root라서 건너뛴 검사를 실패로 봅니다. 셸 특성상 건너뛰는 검사는 실패가 아니고 그 줄에 `skips=N`으로 적습니다. meters_daemon도 다른 검사처럼 한 번 실행해 그 결과를 요약에 적습니다.
- e2e 시험(`tests/e2e_release_test.py`)은 순정 rootfs, 차량 export, qemu-arm을 `release.conf`의 값(`E2E_ROOTFS`, `E2E_EXPORT`, `E2E_QEMU` 환경 변수)으로 받습니다. 직접 돌릴 때 변수가 없으면 저장소 안의 기본 경로를 씁니다.
- `draft`는 CI_SUMMARY.txt가 그 ZIP(버전, 커밋, sha256)의 것이고 통과일 때만 실행됩니다(`--accept-summary`로 넘기면 그 사실을 `ci/draft-notes.md`에 덧붙인 노트로 올립니다). origin에 같은 태그가 다른 커밋을 가리키면 멈춥니다.
- 무거운 명령은 `nice -n 10`으로 돌고 `private/research/.heavy.lock`을 잡습니다. 다른 무거운 작업이 잠금을 쥐고 있으면 바로 멈추고, `RELEASE_WAIT=1`이면 기다립니다. `RELEASE_DRY_RUN=1`이면 실행하지 않고 명령만 출력합니다.
- `aadr`의 `stock` 단계는 무선 AA의 qemu 증명 셋(`waa/tests`의 aacfix·receiver·vwin·ping·vpudec·blm·e2e와 daemon ARM 시험)도 돌립니다(걸린 시간은 단계 기록에 남습니다). 이 게이트의 SKIP(입력·도구 없음)은 언제나 실패이고, `check`가 그 입력(oem-aa-mod 0.10.0의 `libpatch-aap_service.so`·`resources/`, Python cryptography, bash)을 점검합니다.
- 리뷰(아래 3단계)와 게시·재다운로드 확인(7·8단계)은 아직 사람이 합니다.

v1.1.0부터 릴리즈는 저장소 하나에서 나오는 USB ZIP 하나(`mazda-cmu-tune-vX.Y.Z.zip`)입니다. 이 ZIP에 CMU TUNE, mazda-aa-dr(`aa-dr/`), AA TOUCH(oem-aa-mod), DRIVE TOUCH(TouchTune)가 함께 들어 있습니다. 설계는 [UNIFIED_RELEASE_KO.md](UNIFIED_RELEASE_KO.md)에 있습니다.
ZIP에 포함된 외부 파일의 출처와 라이선스는 [NOTICE.md](NOTICE.md)에서 확인하십시오.

## 버전

**v1.6.10에 포함된 변경**

- 무선 Android Auto를 켜고 AAC 설정으로 시작하면 지도 애니메이션에 최대 60 fps 대신 30 fps를 제안합니다. 그 부팅의 유선 연결에도 적용되며, 순정 설정으로 시작하면 60 fps를 유지합니다. 확인한 Android Auto 앱의 기본값에서는 800×480 영상의 인코더 목표 비트레이트가 약 5.1 Mbit/s에서 2.6 Mbit/s로 내려가므로, 움직이는 지도가 덜 선명해 보일 수 있습니다.
- AA DR: 지하 차고에서 출발해 움직이기 시작하면 첫 GPS 고정, 1 km, 900초 또는 안전 종료 조건 중 먼저 오는 때까지 바퀴와 자이로로 추정한 방위를 계속 보냅니다(나선 경사로에서 순정 방위로 되돌아가지 않습니다). 정차 중 오래 이어진 NO_FIX 구간에서는 두 방위가 120° 넘게 다를 때만 추정 방위를 보냅니다.

**다음 릴리즈 노트**

- 휴대전화가 초당 60장 안팎을 보낼 때 화면 표시가 밀렸습니다. 핸즈프리 통화 중에는 휴대전화의 2.4 GHz 전파 사용 시간을 Wi-Fi와 Bluetooth 음성 연결이 나눠 씁니다.
- 휴대전화가 30 fps 제안을 따르는지, 지도 반응과 애니메이션, 통화 음질이 어떻게 달라지는지는 실차에서 확인해야 합니다.

**v1.6.5 릴리즈 노트**

무선 Android Auto는 v1.6.4처럼 디코딩한 오디오를 순정 PCM 플레이어에 직접 전달합니다. Wi-Fi 비교용 재생 시간과 수신 공백은 계속 기록합니다.

- 릴리즈 버전은 저장소 태그 `vX.Y.Z` 하나입니다.
- 구성요소 버전은 따로 갑니다. 차는 구성요소 버전을 보고 설치할지 건너뛸지 정합니다.
  - CMU TUNE: `tools/build_package.py`의 `VERSION`
  - AA DR: `aa-dr/packaging/bundle-version`. 제품 입력(`aa-dr/src`, `aa-dr/packaging`, `aa-dr/Makefile`, `aa-dr/tools/analyze_logs.py`)이 바뀐 릴리즈에서만 올립니다.
- 외부 패키지 판과 sha256은 `tools/release_build.py`의 `THIRD_PARTY`에 고정돼 있습니다.

## CMU TUNE이 mazda-aa-dr에 기대는 것 (차 위에서)

두 제품 사이의 약속은 `aa-dr/docs/INTEROP_KO.md`(contract 1)입니다. 통합 설치기(`car/touch.sh`)가 쓰는 부분:

| 항목 | 쓰는 곳 |
|---|---|
| USB 루트의 `trial` 메뉴 1(설치), 3(로그 저장), 4(제거)와 `^Installation finished` 줄 | INSTALL, REINSTALL, SAVE LOGS, REMOVE |
| `trial` 메뉴 6(남긴 파일 모두 삭제, 확인으로 6을 한 번 더). 결과는 `/data_persist/mx5-aa-dr`가 없어졌는지로 판단 | REMOVE의 재시작 뒤 마무리(CMU TUNE 1.2.3부터) |
| 차의 `/data_persist/mx5-aa-dr/tools/rebaseline.sh` (`--check`, 등록) | sm 파일이 바뀐 뒤 다시 등록 |
| `/data_persist/mx5-aa-dr/installed.txt`의 `^version=`과 USB `bundle-version` | 설치할지 업데이트할지 |
| 공유 잠금 `/tmp/.mx5dr-mount.lock` (`flock -n`) | 두 도구가 동시에 파일을 바꾸지 않게 |
| ZIP 형식, 세 버전 표시 일치, `rebaseline.sh --version` = `contract=1` | 빌드가 검사 |

## 순서

1. **AA DR 확인**
   - 직전 릴리즈 뒤로 AA DR 제품 입력이 바뀌었는지 봅니다. 빌드가 같은 검사를 합니다.
   - 바뀌지 않았으면 직전에 검증된 AA DR ZIP을 그대로 씁니다(v1.1.0은 공개 mazda-aa-dr v1.0.6 ZIP).
   - 바뀌었으면 AA DR을 먼저 자기 게이트로 릴리즈해야 합니다. 이 경로를 통합 빌드 안에서 하는 것은 아직 구현하지 않았습니다(`UNIFIED_RELEASE_KO.md` 3절, 7절).
2. **테스트**: 모두 통과해야 합니다. 일반 sh와 busybox sh 양쪽에서 돌립니다.
   - `python3 -I tests/release_zip_test.py`, `python3 -I tests/release_build_test.py`
   - `AWKS="awk|busybox awk|<차 BusyBox 1.19.2> awk" sh tests/recipe_test.sh <차량 /jci/sm 폴더> <펌웨어 rootfs>`: 차의 awk는 펌웨어의 `/bin/busybox`를 qemu-arm으로 돌립니다(`qemu-arm-static -L <rootfs> <rootfs>/bin/busybox`)
   - `sh tests/car_fixture_test.sh <차량 /jci/sm 폴더> <펌웨어 rootfs>`
   - `python3 -I tests/usbquiet_test.py <펌웨어 rootfs> <qemu-arm> <m3 툴체인 gcc>`: 항목 `usbquiet`의 순정·수정 USB 관리자를 qemu-user로 나란히 돌림(`release.sh unified`의 `usbquiet`)
   - `sh tests/touch_fixture_test.sh <같은 인자>`
   - 항목 `radio`는 소유자의 MacBook 포드에서 시험합니다. ARM 패키지를 먼저 빌드한 뒤 `sh tests/radio_pick_test.sh <펌웨어 rootfs>`를 차의 BusyBox로 실행하고, `TEST_SHELL=sh`로 호스트 셸에서도 확인합니다. 차량 셸에서 기록 쓰기와 fsync, 해시, 모듈 삽입, 결과 보고 경계마다 장애를 주입합니다. 진단 초기화가 진행 중이지 않으면 순정 경로 결정이 18초 안에 끝나는지 확인합니다. 원래 셸의 시계를 앞뒤로 바꾸고, 1초부터 37초까지 매초 초기화가 완료되거나 실패하는 경우를 검사합니다. 연속한 두 관측 사이에 이름이 나타나거나 사라지는 순서도 검사합니다. 35초까지 회복하면 순정 설정이 한 번 실행되고, 그때까지 초기화 중이면 준비 표시가 생기지 않아야 합니다. 진단 삽입이 거절된 직후 선택기를 종료하거나 삽입 시점의 기록만 남긴 뒤 네 번의 모의 부팅에서 시도 한도를 확인합니다. 터치 설치 시험에서는 중단한 INSTALL을 재개하거나 REINSTALL이 실패해도 Wi-Fi 중단 기록이 유지되는지 검사합니다. 시스템 VM에서는 영구 저장소를 가린 상태에서 순정 도우미가 받은 바이트를 검사합니다. 이전 결함은 동일한 차량 셸 명령 앞에 `RADIO_HISTORY=<커밋>`을 붙여 재현합니다. 지원하는 커밋은 `c13c37bb`, `60c075c5`, `35710ceb`, `36cd2a12`입니다. Unicorn의 `tests/wl12xx_diag_test.py`와 `tests/wl128x_fw_test.py`는 quick-arm64 이미지에서 돌립니다. `QUICK_VM=1`로 시작한 quick 포드에서 `python3 tests/radio_vm_test.py <펌웨어 rootfs> <새 출력 폴더>`를 실행하면 순정 3.0.35 커널의 진단 사본 적재와 순정 대조 부팅을 확인할 수 있습니다.
   - `sh tests/aatouch_test.sh <같은 인자> <third_party/oem-aa-mod 폴더>`
   - `python3 tests/meters_daemon_test.py`, `node tests/meters_gui_test.js`
   - `aa-dr/`에서 `make test`
3. **리뷰**: 직전 릴리즈 태그부터 `codex review --base <태그>`로 전체를 다시 보고, 독립 리뷰도 받습니다. 지적이 없을 때까지 고칩니다.
4. **버전 올리기**: 바뀐 구성요소의 버전을 올리고 커밋한 뒤 push합니다.
5. **빌드**: 깨끗한 작업 트리에서
   ```sh
   python3 tools/release_build.py --version X.Y.Z --car-sm <…> --rootfs <…> \
     --arm-cc aa-dr/tools/m3-toolchain/bin/arm-cortexa9_neon-linux-gnueabi-gcc \
     --mx5dr-zip out/<AA DR ZIP> --out out/release-vX.Y.Z   # 받은 ZIP은 out/ 아래에(무시 경로): 작업 트리가 깨끗해야 함
   ```
   결과: ZIP, `.sha256`, `RELEASE_NOTES.md` 초안(구성요소 버전, 외부 패키지 고정값, 구성요소별 변경).
6. **확인**
   - ZIP을 빈 폴더에 풉니다. `.up`이 루트에 1개만 있는지 확인합니다. TouchTune의 진입 파일은 `third_party/touchtune/LAUNCHER.bin`으로 들어 있고, 차에서 `car/drivetouch.sh`가 `/tmp` 사본에 원래 이름으로 되살려 실행합니다(이름이 253자라 USB 깊은 경로에 두면 Windows에서 복사되지 않음).
   - ZIP의 `cmutune/`에는 빌드한 패키지 파일과 `release.txt`, `build-info.txt`가 들어 있는지 확인합니다.
   - mazda-aa-dr의 `verify_bundle_manifest`가 일반 sh와 busybox sh에서 통과하는지 확인합니다.
   - `third_party/touchtune/`을 복사해 `LAUNCHER.bin`을 `LAUNCHER.NAME`의 이름으로 바꾼 뒤 TouchTune의 `mzd_verify_payload`가 통과하는지 확인합니다.
   - 실차 재현: `python3 tests/e2e_release_test.py <릴리즈 ZIP> <v0.7.7 ZIP>[,<그 뒤 릴리즈 ZIP>...]`(약 15분, 한 번에 하나씩: 메모리). 직전 릴리즈들은 차가 거친 순서대로 쉼표로 잇습니다(첫 번째는 v0.7.7: export의 AA DR이 1.0.4 이전이라 통합 릴리즈는 거절함). v0.7.7만 주면 TouchTune 경로, v0.7.7,v1.1.0이면 주인 차와 같은 경로입니다. 순정 rootfs 사본에 차의 export를 얹고, 차의 BusyBox 1.19·openssl(qemu-arm)과 진짜 aa-dr 스크립트로 직전 릴리즈 설치 → INSTALL → SAVE LOGS → REINSTALL → REMOVE → (재시작 뒤) 남은 파일 삭제 → INSTALL을 돌려 sm 파일·autostart·AA DR 상태·재시작 횟수를 대조합니다. 필요한 비공개 입력(`private/`, `aa-dr/private-data/`)이 없으면 SKIP입니다. 대역(화면, SafeReboot, 테스트용 guard, sha256, TouchTune)은 스크립트 머리말에 있습니다.
7. **릴리즈**
   - 먼저 빌드한 커밋에 태그를 답니다. ZIP의 `cmutune/build-info.txt`에 있는 `commit=`과 같아야 합니다.
     ```sh
     c=$(unzip -p out/release-vX.Y.Z/<ZIP> cmutune/build-info.txt | sed -n 's/^commit=//p')
     [ "$c" = "$(git rev-parse HEAD)" ] && git tag -a vX.Y.Z -m vX.Y.Z "$c" && git push origin vX.Y.Z
     ```
     태그 없이 `gh release create`를 실행하면 gh가 기본 브랜치 끝에 태그를 만들어, ZIP과 다른 커밋을 가리키게 됩니다. 다음 릴리즈의 버전 확인과 변경 노트도 그 태그에서 계산됩니다.
   - `gh release create vX.Y.Z -R junoh-moon/mazda-cmu-tune --verify-tag`로 ZIP과 `.sha256`을 올립니다(`--verify-tag`: 태그가 없으면 만들지 않고 멈춤). 2026-11-30 결정부터 릴리즈는 시험판 표시 없이 정식으로 게시합니다.
   - 노트는 5단계 초안에 게이트 결과를 채워 씁니다.
8. **재확인**: 올린 ZIP을 다시 받아 sha256을 대조합니다.
