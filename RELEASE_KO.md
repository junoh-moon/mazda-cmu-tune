# 릴리즈 절차

CMU TUNE 릴리즈는 USB에 풀기만 하면 되는 ZIP 하나입니다. 이 ZIP에는 mazda-aa-dr도 함께 들어 있습니다.
ZIP에는 순정 펌웨어에서 만든 파일이 들어 있으므로 **비공개 레포(junoh-moon/mazda-cmu-tune)의 릴리즈에만** 올립니다.

## 역할

- mazda-aa-dr은 CMU TUNE을 모릅니다. mazda-aa-dr이 책임지는 것은 공개 단독 ZIP과 두 제품 사이의 약속(아래)뿐입니다.
- 두 제품을 한 USB에 묶는 빌드와 차에서의 실행 순서는 CMU TUNE이 맡습니다.
- 두 제품 사이의 약속을 적은 문서는 mazda-aa-dr의 `docs/INTEROP_KO.md`(contract 1, v1.0.4부터)입니다. 아래 표는 그 가운데 CMU TUNE이 쓰는 부분입니다.

## CMU TUNE이 mazda-aa-dr에 기대는 것

| 항목 | 0.1.x | 0.2.0부터 |
|---|---|---|
| (a) ZIP 형식: 옆에 `.sha256`, 루트 `.up` 하나, 나머지 파일을 모두 나열한 `SHA256SUMS` | 사용 | 사용 |
| (b) USB 루트의 `touch.sh`(MX5 AA DR 버튼)와 `trial` | 사용 | 사용 |
| (c) `trial` 메뉴 1 설치, 3 상태 확인, 4 제거 | 1을 재등록에 사용 | 안내 문구에서만 가리킴. 직접 부르는 것은 구버전 업데이트 흐름의 메뉴 1뿐 |
| `trial` 메뉴 1의 출력 `^Installation finished` | 사용 | 쓰지 않음 |
| `trial` 메뉴 5(재부팅) | 사용 | 쓰지 않음(자체 `sync; /sbin/reboot`) |
| (d) 차에 설치된 `/data_persist/mx5-aa-dr/tools/rebaseline.sh` (`--check`, `--version`) | 없음 | 사용 |
| (e) `/data_persist/mx5-aa-dr/installed.txt` 존재와 `^version=` 줄 | 존재만 사용 | 둘 다 사용 |
| (f) 공유 잠금 `/tmp/.mx5dr-mount.lock` (`flock -n`) | 사용 | 사용 |
| (g) USB `bundle-version`(차에서 읽음)과 `build-info.json`의 `"version"`, ZIP 이름의 버전이 모두 같음 | 없음 | 사용(빌드가 검사) |
| (h) USB `rebaseline.sh --version`이 `contract=1` | 없음 | 사용(빌드가 실행해 검사) |

0.2.0부터 빌드는 (a)(b)(g)(h)를 검사하므로 mazda-aa-dr 1.0.4 미만은 묶을 수 없습니다. (d)(e)는 차에서만 확인할 수 있어 `tests/touch_fixture_test.sh`의 대역으로 시험합니다.

## 순서

1. **mazda-aa-dr 고르기**
   - `gh release list -R junoh-moon/mazda-aa-dr`로 최신 정식 릴리즈를 확인합니다.
   - ZIP과 `.sha256`을 빈 폴더에 받습니다. mazda-aa-dr 새 버전이 함께 나오는 경우에는 mazda-aa-dr 공개 릴리즈가 먼저 나와야 합니다.
   - 최신이 아닌 버전을 묶을 때는 이유를 릴리즈 노트에 적습니다. 빌드는 이때 `WARNING`을 띄우고 멈추지는 않습니다.
2. **테스트**: 모두 통과해야 합니다. 일반 sh와 busybox sh 양쪽에서 돌립니다.
   - `python3 -I tests/release_zip_test.py`
   - `AWKS="awk|busybox awk|<차 BusyBox 1.19.2> awk" sh tests/recipe_test.sh <차량 /jci/sm 폴더> <펌웨어 rootfs>`: 차의 awk는 펌웨어의 `/bin/busybox`를 qemu-arm으로 돌립니다(`qemu-arm-static -L <rootfs> <rootfs>/bin/busybox`)
   - `sh tests/car_fixture_test.sh <차량 /jci/sm 폴더> <펌웨어 rootfs>`
   - `sh tests/touch_fixture_test.sh <같은 인자>`
3. **Codex 리뷰**: 지난 릴리즈 태그부터 `codex review --base <태그>`로 전체를 다시 봅니다. 지적이 없을 때까지 고칩니다.
4. **버전 올리기**: `tools/build_package.py`의 `VERSION`을 올리고 커밋한 뒤 push합니다.
5. **빌드**
   - 명령: `python3 -I tools/make_release_zip.py --car-sm <…> --rootfs <…> --mx5dr-zip <mazda-aa-dr ZIP> --out cmutune-vX.Y.Z.zip`
   - 마지막에 나오는 `release notes: bundled mazda-aa-dr vX, … sha256 …` 줄을 저장합니다.
6. **확인**
   - ZIP을 빈 폴더에 풉니다.
   - `.up`이 1개인지 확인합니다.
   - `cmutune/`에 순정 파일이 없는지 확인합니다(`payload/`가 없고, 레시피와 스크립트만 있어야 함).
   - mazda-aa-dr의 `verify_bundle_manifest`가 일반 sh와 busybox sh에서 통과하는지 확인합니다.
   - `cmutune/`이 테스트한 빌드와 같은지 확인합니다.
7. **릴리즈**
   - `gh release create vX.Y.Z -R junoh-moon/mazda-cmu-tune --prerelease`로 ZIP과 `.sha256`을 올립니다. 실차에서 확인하기 전까지는 시험판으로 올립니다.
   - 릴리즈 노트에는 5단계에서 저장한 묶음 정보(mazda-aa-dr 버전, 고정 커밋, ZIP sha256)를 적습니다.
8. **재확인**
   - 올린 ZIP을 다시 받아 sha256을 대조합니다.
   - 이전 릴리즈 노트 맨 위에, 새 릴리즈를 쓰라는 안내를 넣습니다.
