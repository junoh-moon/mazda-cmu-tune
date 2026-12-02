# 통합 릴리즈 v1.1.0 설계

상태: 설계 확정 (2026-11-05). 결정한 내용은 맨 끝 "결정"에 모았습니다.

## 1. 목표

- 저장소 하나, 릴리즈 하나, USB 하나입니다. 릴리즈 노트에서는 구성요소별 변경을 따로 보여 줍니다.
- 차에서 **INSTALL 한 번**이면 필요한 만큼 설치, 업데이트, 재설치를 합니다.
  - cmu-tune과 aa-dr은 USB 판으로 맞춥니다. 이미 같은 판이면 건너뜁니다.
  - AA 터치(oem-aa-mod)와 주행 중 터치(TouchTune)는 없을 때만 넣습니다.
  - 재부팅은 마지막에 한 번만 합니다.
- **SAVE LOGS 한 번**이면 aa-dr과 cmu-tune 로그를 함께 내보냅니다.

## 2. 버전과 태그

- 릴리즈 버전은 `v1.1.0`부터 시작합니다. 태그는 저장소 태그 `v1.1.0` 하나입니다.
- 구성요소 버전은 각자 따로 갑니다. 차는 구성요소 버전을 보고 설치할지 건너뛸지 정하므로, 내용이 그대로인 구성요소의 버전을 올리면 같은 내용을 다시 설치하게 됩니다.
  - cmu-tune: `tools/build_package.py` `VERSION` → 차 `/data_persist/cmu-tune/installed-version`. v1.1.0에서는 `1.1.0`.
  - aa-dr: `aa-dr/packaging/bundle-version` → 차 `installed.txt` `version=`. v1.1.0에서는 내용이 공개 v1.0.6과 같으므로 `1.0.6` 그대로.
  - 내용이 바뀐 구성요소만 버전을 올립니다. 빌드는 "직전 릴리즈 대비 제품 입력이 바뀌었는데 버전이 같다"를 오류로 막습니다.
- 앞으로 `aa-dr/vX.Y.Z` 태그는 새로 만들지 않습니다. 직전 판은 저장소 태그 `vX.Y.Z`와 그 릴리즈의 구성요소 버전 기록으로 찾습니다. 예전 태그는 기록으로 남깁니다.

## 3. 빌드 (`tools/release_build.py`)

```sh
python3 tools/release_build.py --version 1.1.0 \
  --car-sm aa-dr/private-data/vehicle-logs/cmu-20261025/logs/jci/sm \
  --rootfs private/firmware/na-74.00.324A/rootfs \
  --arm-cc aa-dr/tools/m3-toolchain/bin/arm-cortexa9_neon-linux-gnueabi-gcc \
  --mx5dr-zip out/mazda-aa-dr-v1.0.6.zip --out out/release-v1.1.0   # out/ is ignored: the tree stays clean
```
결과: `mazda-cmu-tune-v<버전>.zip`, `.sha256`, `RELEASE_NOTES.md` 초안. 게시는 하지 않습니다.
통합 조립기는 검증해 고정한 AA DR ZIP을 읽습니다. AA DR이 바뀌면 저장소 루트의 release.sh aadr가 해당 구성요소를 빌드·검증하고 pin 단계가 새 ZIP을 등록합니다.

같은 커밋에서 한 번에 만듭니다.

1. **사전 확인**
   - 작업 트리가 깨끗한지
   - 버전 표시가 일치하는지
   - 비공개 입력이 있는지: 차량 `/jci/sm`, 순정 rootfs(`private/firmware/...`), `aa-dr/tools/m3-toolchain`. 터널 DB(`aa-dr/private-data/osm/tunnels-v1.*`)는 md5 고정이 아니라 릴리즈 때마다 최신 OSM extract로 다시 만듭니다(아래 2번).
2. **aa-dr**: `build_arm.py`(고정 툴체인) → `make_usb_zip.py --default-mode BETA`. ZIP 이름 규칙(`mazda-aa-dr-v<ver>.zip`)과 계약 1은 유지합니다. 터널 DB의 md5 고정은 없습니다: ZIP은 이번 릴리즈가 빌드한 그 데이터베이스만 싣고, `make_bundle.sh`가 빌드 때 그 파일에서 `tunnels-v1.bin.sha256`을 만들고 `make_usb_zip.py`가 그것을 검사하므로 상수 핀은 필요 없습니다("이 ZIP은 정확히 이 DB를 싣는다").
3. **cmu-tune**: `build_package.py`. Meters 데몬은 같은 툴체인으로 빌드합니다.
4. **외부 패키지**: 고정한 판과 sha256으로 받습니다. 다르면 멈춥니다.
   - TouchTune `v1.2.1` `TouchTune-1.2.1.zip` (sha256 `3397a541…dc68`)
   - oem-aa-mod: 이 판은 0.10.0으로 고정합니다. `oem-aa-mod-<v>.zip` 일반 패키지에서 DSO 3개와 `libpatch.conf` 템플릿만 씁니다.
5. **조립**: 아래 4절 구성으로 만들고, `.up`이 1개인지, 이름이 겹치지 않는지 확인합니다(기존 `make_release_zip.py` 검사 재사용).
6. **검증**: 7절의 게이트를 돌립니다.
7. **릴리즈 노트 초안**: 직전 태그부터의 `git log`를 경로별로 나눠 씁니다(cmu-tune: 루트, aa-dr: `aa-dr/`). 외부 패키지 판과 sha256, 실행한 게이트와 재사용한 게이트도 적습니다.

aa-dr 별도 파이프라인(`aa-dr/tools/release/*`)은 위 단계로 옮기고, standalone 전제(저장소 clone, `v*` 태그 push, `mazda-aa-dr` 저장소에 게시)는 버립니다. 게이트 스크립트(`tests/gates/*`)는 그대로 씁니다.

### 3.1 터널 DB 재생성 (2026-12-02)

소유자 규칙 "릴리즈 때마다 그 시점의 최신 OSM을 쓴다"에 따라 `./release.sh aadr`는 `preflight` 다음, 다른 무엇이 `TUNNEL_DB_DIR`을 읽기 전에 `aa-dr/tools/refresh_tunnel_db.sh "$TUNNEL_DB_DIR"`를 실행합니다. 이 스크립트는 Geofabrik `south-korea-latest.osm.pbf`(실제 주소는 `https://download.geofabrik.de/asia/south-korea/…`로 넘어감)와 그 옆의 `.md5` 파일을 받아 검증하고, `tools/osm_tunnels.py`를 오늘의 매니페스트와 같은 매개변수(기본 도로 등급, simplify 2 m, 최대 체인 30 km, .bin은 500 m부터)로 다시 돌립니다. 새 `tunnels-v1.json.gz`/`.bin`/`.manifest.json`은 임시 이름으로 빌드되고 완성되면 한꺼번에 갈아끼우므로 실패한 실행은 기존 DB를 그대로 둡니다. 받기·체크섬·빌드 중 하나라도 실패하면 릴리즈는 원인을 적고 멈춥니다(기존 DB로 조용히 진행하지 않습니다). 같은 날 `aadr`을 여러 번 불러도 다시 빌드하지 않습니다: 세 파일이 있고 매니페스트의 `source.md5`가 서버 체크섬과 같으면 "already current"만 출력합니다. Geofabrik의 매일 재발행을 넘기는 릴리즈는 한 번 더 빌드하므로 뒤쪽 게이트 ZIP이 고정된 ZIP보다 새 DB를 담습니다. 빌더는 `nice -n 10`으로 돕니다. DB가 아직 없는 호스트는 `preflight`가 그 파일을 요구하므로 갱신을 `preflight` 앞에서 먼저 합니다.

- 의도적으로 기존 DB로 릴리즈하려면 `REL_TUNNEL_REFRESH=keep ./release.sh aadr …` — 게이트 요약 파일에 대문자로 "NOT REFRESHED"와 그 DB의 `osm_timestamp`를 적습니다.
- extract(약 290 MB)는 저장소 밖 캐시(`${XDG_CACHE_HOME:-$HOME/.cache}/mazda-aa-dr-osm/`)에 두고, 서버 체크섬이 바뀌지 않았으면 재사용합니다. extract를 재배포하거나 저장소에 두지는 않습니다.
- 재생성은 빌드 단계이지 검증이 아닙니다(소유자 규칙: 검증은 릴리즈 전에 끝난다). 갱신된 DB를 읽는 검증 단계는 따로 없고, 검증 쪽 입력은 고정된 사본 `aa-dr/private-data/osm/tunnels-v1-2026-10-13.json.gz`를 씁니다(`aa-dr/tools/README_MAP_AID.md`).
- 이 릴리즈가 실은 데이터가 어느 extract인지는 ZIP 안 `tunnels-v1.manifest.json`의 `source.osm_timestamp`가 알려 줍니다. pyosmium(`pip install --user osmium`)은 갱신이 실제로 빌드하는 호스트에만 필요합니다(데이터베이스가 이미 최신이면 없어도 "already current"로 끝나고, `./release.sh check`는 없어도 문제로 세지 않고 안내만 하며, `unified`와 `REL_TUNNEL_REFRESH=keep`은 필요 없습니다). 다운로드는 curl이나 wget, 둘 다 없으면 python3 urllib로 합니다.

## 4. USB 구성

```
$(...).up, CMUTUNE.ID, jci-autoupdate   진입 1개 (cmu-tune 것)
cmutune/                                통합 설치기 + cmu-tune 런타임
<aa-dr 묶음 파일>                        지금처럼 루트에 (trial이 루트를 기대함). aa-dr .up은 뺌
third_party/touchtune/                  TouchTune 1.2.1 그대로 (.up과 jci-autoupdate만 뺌), LICENSE·NOTICE·SOURCE.txt 포함
third_party/oem-aa-mod/                 libpatch-*.so 3개, libpatch.conf, AGPL-3.0 전문과 소스 위치 (원 자산에 LICENSE 없음)
START_KO.md                             사용 안내
```

## 5. 차에서 INSTALL

진입은 cmu-tune 터치 화면입니다. 각 구성요소의 현재 상태와 할 일을 보여 줍니다. v1.6.10 USB에서는 `MORE | WIRELESS AA | INSTALL`이며, 할 일이 없으면 오른쪽은 `SAVE LOGS`입니다.

**`sm.conf`를 바꾸는 순서 규칙** (조사로 확인한 제약)
- cmu-tune을 적용한 뒤 다른 도구가 `sm.conf`를 바꾸면 cmu-tune이 그 파일을 foreign으로 보고 거부합니다.
- aa-dr은 등록한 순간의 `sm.conf`를 고정하므로, `sm.conf`를 바꾸는 단계가 모두 끝난 뒤에 등록해야 합니다.

**순서**
1. 펌웨어와 현재 상태로 할 일을 계산합니다. 필요할 때 각 설치 단계가 잠금과 공간을 확인합니다. 첫 계획이 비어 있으면 SAVE LOGS를 제시하고, INSTALL을 누른 뒤 다시 읽은 계획이 비어 있으면 아무 단계도 실행하지 않습니다.
2. **AA 터치**가 필요하면(`sm.conf`에 libpatch `LD_PRELOAD` 줄이 없을 때):
   1. cmu-tune이 켜져 있으면 먼저 원래 파일로 되돌립니다(기존 `to_original`).
   2. oem-aa-mod 설치기(`run.sh`, 0.9.1과 0.10.0이 같음)가 하는 일과 같게 합니다(코드는 가져오지 않고 동작만 따름).
      - DSO와 `libpatch.conf`를 `/data_persist/oem-aa-mod/`에 넣습니다. `aap_service`용 DSO는 `use_protocol_v1_6`이 켜져 있을 때만 넣습니다.
      - `sm.conf`와 `sm_WCP.conf`에서 `jciAAPA`, `jcinavi`(그리고 v1.6이면 `aap_service`) 여는 줄 바로 다음에 `LD_PRELOAD` 줄을 넣습니다.
      - `/etc/aap_system_attributes.xml`과 `_UCP.xml`을 패키지 것으로 바꿉니다.
      - 바꾸는 파일은 모두 백업하고, 실패하면 원래대로 되돌립니다.
3. **cmu-tune**: 꺼져 있거나 설치판을 알 수 없거나 USB 판보다 낮으면 적용합니다. 차의 설치판이 더 높으면 그대로 둡니다.
4. **aa-dr**
   - 미설치이거나 판이 낮으면: trial 1(설치). 지금 `sm.conf`로 등록까지 됩니다.
   - 같은 판이면 처음에 불일치했거나 INSTALL 중 앞 단계가 SM 파일을 바꿨을 때 다시 등록합니다. REINSTALL은 같은 판도 다시 설치합니다.
5. **주행 중 터치**: 알려진 순정 Common.js이거나 TouchTune 파일에서 NVRAM 두 키 중 하나라도 `disable`이 아니면 적용합니다. 다른 Common.js는 CHECK로 남깁니다. 적용 뒤 TouchTune의 재시작 요청이 확인되지 않으면 45초 뒤 설치기가 다시 요청합니다.
6. 5단계를 건너뛰었으면 우리가 SafeReboot합니다(기존 `safe_reboot`).

**실패하면**
- DRIVE TOUCH 이외 단계가 실패하면 앞에서 적용한 CMU TUNE과 새로 추가한 AA TOUCH도 가능한 범위에서 시작 상태로 되돌립니다. DRIVE TOUCH 실패 때는 현재 상태를 다시 읽습니다.
- 2~4단계를 거치는 중에는 cmu-tune과 aa-dr이 서로 어긋나지 않게 합니다. 기존 `to_original`과 `ensure_registered` 안전망을 씁니다.
- 실패 화면(`Stopped: … Not restarted.`)은 멈춘 단계, 이유, 시작 때와 달라진 항목을 보여 주고 USB 로그에도 남기며, 그 화면 자체는 재시작하지 않습니다. 그 뒤 SAVE LOGS 결과의 `RESTART`, 파일이 섞였을 때의 `FIX`, 또는 `One last step did not finish.`의 `RESTART`를 고르면 재시작합니다.

**REMOVE**(`MORE` → `TOOLS` → `REMOVE`): cmu-tune과 이 USB로 제거할 수 있는 aa-dr을 원래대로 되돌리고, 내보낸 뒤 남은 파일을 지웁니다. AA 터치와 주행 중 터치는 남깁니다.
  - 2026-11-14(CMU TUNE 1.2.3, 차주 결정: "삭제는 처음부터 없었던 상태"): v1.4.0까지는 원래 파일만 되돌리고 `/data_persist/cmu-tune`과 `/data_persist/mx5-aa-dr`의 내용은 남겼습니다.
  - 두 번에 나눠 합니다. 쓰이고 있는 파일은 확실히 지울 수 없기 때문입니다.
    1. `REMOVE`를 누른 부팅: 원래 파일을 되돌리고 제거할 수 있는 aa-dr을 제거하고(`trial` 4), USB에 표식(`cmutune-remove-pending.txt`, 그 부팅의 boot id)을 남긴 뒤 재시작합니다. 무선 AA를 쓴 흔적이 있으면 `LATER | RESTART`로 묻습니다. 이미 제거되고 파일만 남았으면 재시작 없이 바로 2단계로 마무리합니다.
    2. 재시작 뒤(USB가 꽂혀 있어 화면이 다시 뜸): 표식이 다른 부팅의 것이면 남은 것을 지웁니다. 지우기 직전에 그 도구의 기록을 USB의 `logs-*` 폴더에 저장하고(cmu-tune 메뉴 5, aa-dr `trial` 3), 저장이 안 된 쪽은 아무것도 지우지 않습니다. 이때는 기록을 쓰는 프로그램이 없어 마지막 기록까지 담깁니다. 삭제는 cmu-tune 메뉴 8(`/data_persist/cmu-tune` 전체), aa-dr `trial` 6(자기 `purge.sh`, 확인으로 6을 한 번 더)입니다. 재시작은 하지 않고 결과를 한 번 보여 줍니다.
  - 둘 다 자기 것이 설치돼 있거나, 쓰이고 있거나, 아직 돌고 있으면 거절하고 아무것도 지우지 않습니다. 그때는 화면이 "지우지 못했다"고 알리고, 재시작 뒤 `TOOLS` → `REMOVE`를 다시 누르면(설치된 것이 없으면 재시작 없이) 기록을 저장하고 남은 것을 지웁니다. v1.4.0까지의 `REMOVE`가 남긴 파일도 이 경로로 지웁니다.
  - 리뷰(2026-11-14, Codex와 별도 에이전트 공통 지적): 처음 구현은 누른 부팅에서만 기록을 저장해, 이미 제거된 뒤 남은 파일만 지우는 경로에서는 저장 없이 지웠습니다. 그래서 저장을 삭제 직전으로 옮겼습니다. 2차 리뷰(Codex) 지적 두 건도 반영했습니다: 화면에 한 번 보여 준 뒤 `logs/seen`으로 옮겨 둔 자동 복구 기록도 저장 폴더(`cmu-tune/seen`)에 복사하고, cmu-tune의 그 부팅 프로세스(boot.sh, 기록기, Meters 데몬)가 아직 돌면 저장도 삭제도 하지 않고 재시작 뒤로 미룹니다(`ours_running`, `car/lib.sh`). 3차 리뷰는 지적 0건입니다.
  - 그 사이 다시 설치된 쪽의 파일은 지우지 않습니다. AA DR이 차에 남는 경우(USB의 AA DR이 차보다 오래됨 등)에는 cmu-tune 쪽만 지웁니다.
  - AA 터치는 남으므로, 통합 설치기가 만든 AA 터치 백업(`/data_persist/cmu-tune/aatouch-backup`)은 지우기 전에 USB의 `aatouch-backup-N`으로 복사합니다.

## 5a. 화면 (2026-11-05 확정)

순정 `jci-dialog`만 씁니다. 화면 글자는 ASCII(영어)이고, 2버튼 창은 왼쪽이 안전한 쪽입니다.

| 화면 | 내용 | 버튼 |
|---|---|---|
| 첫 화면 A (할 일 있음) | 구성요소별 현재 상태와 할 일(ADD/UPDATE/REPAIR/CHECK/OK, 무선 OFF 포함). 무선 부품이 있는 v1.6.10 USB에서는 WIRELESS AA까지 다섯 줄 | `MORE` / `WIRELESS AA`(해당 시) / `INSTALL` |
| 첫 화면 B (할 일 없음) | 무선 행이 있으면 다섯 줄 표, 없으면 상태에 따라 “Everything is up to date.” 또는 무선 상태 안내 | `MORE` / `WIRELESS AA`(해당 시) / `SAVE LOGS` |
| 첫 화면 C (진행 불가) | `Cannot install. Nothing changed.` 다음에 이유 표시 | `MORE` / `SAVE LOGS` |
| 할 일 없음 (INSTALL을 누른 순간 다시 읽은 계획이 비어 있음) | `Nothing to install.` `Everything is up to date.` `Nothing was changed.` 단계도 재시작도 없음 | `CLOSE` / `OK` |
| 진행 | `Installing N of M. Keep the USB in.`와 완료·진행·대기 단계 표시 | 없음 |
| 성공 | `Done. Restarting...` 또는 읽기 전용 복구 실패 때 `Read-only restore failed.` 다음 줄에 `Restarting...` | 없음 (재부팅 요청) |
| 실패 | `Stopped: <단계>. Not restarted.`, `Why:`, 시작 때와 비교한 `Changed:` 항목 또는 `Nothing was changed.`와 해당 복구 안내 | `CLOSE` / `SAVE LOGS` |
| MORE | (v1.1.0 리뷰 6라운드에서 변경: 설치할 것이 남아 있어도 기록을 저장할 수 있게) | `CLOSE` / `SAVE LOGS` / `TOOLS` |
| TOOLS | REINSTALL은 확인 창(`CANCEL` / `REINSTALL`, AA DR 옵션이 기본값으로 돌아간다는 안내)을 거칩니다 | `BACK` / `REINSTALL` / `REMOVE` |
| REMOVE 확인 | 기록을 USB에 저장하고 cmu-tune과 aa-dr의 파일을 차에서 모두 지우며, AA TOUCH와 DRIVE TOUCH는 남으며, 한 번 재시작하니 USB를 꽂아 두라는 안내 | `CANCEL` / `REMOVE` |
| REMOVE 마무리 (재시작 뒤 자동) | `Removal finished.`와 부분별 한 줄(`nothing left on the car` / `is installed: files stay`). 지우지 못한 부분이 있으면 `files NOT deleted`와 `Try TOOLS, REMOVE again after a restart.` USB에 기록을 쓸 수 없었으면 `kept, logs not saved`와 `It finishes when this USB is in again and can be written.`(USB의 표식이 남아 다음 진입에서 저절로 마침, 재시작 불필요). 다른 부분이 `files NOT deleted`여도 원인이 USB면 재시작을 권하지 않습니다. 저장 실패가 USB 탓으로 확인되지 않으면(AA DR 내보내기 실패 등) `Saving the logs failed; it tries again when this USB is in again.` AA DR 파일은 지웠지만 trial 6의 완료 보고가 없으면 `AA DR: deleted; the final report is missing. Checked next time.`을 보여 주고 USB 표식을 남겨 다음 진입에서 trial 6으로 다시 확인합니다. | `CLOSE` / `OK` |
| SAVE LOGS 결과 | 폴더와 부분별 결과를 표시합니다. 이번 부팅의 미완성 RAM 사본을 확인했으면 `CMU TUNE  partial`입니다. AA DR 정지 확인 여부를 구분하며, 무선 자료가 불완전하면 다시 저장하라고 안내합니다. | AA DR 실행 시 보통 `LATER` / `RESTART`, 건너뜀이나 무선 확인 실패는 결과 안내 |
| 자동 복구 알림 | `CMU TUNE removed itself (screen did not start twice); logs on the USB.` 기록을 USB에 옮기지 못했으면 `...; logs stay on car.`이고, 닫으면 첫 화면으로 이어짐(adv14 D05) | `CLOSE` / `OK` |
| 마지막 단계 미완료 (루트가 쓰기 가능으로 남음) | `One last step did not finish.` `Restart the CMU now to finish it?` (시동을 껐다 켜도 CMU는 재시작하지 않음) | `LATER` / `RESTART` |

- INSTALL 전에 따로 확인 창을 두지 않습니다. 첫 화면 A가 할 일을 이미 보여 줍니다.
- aa-dr 자체 메뉴(CHECK, 고급 스위치)로 가는 버튼은 두지 않습니다. 상태는 첫 화면이, 로그는 SAVE LOGS가 맡습니다.
- REINSTALL은 같은 판이어도 cmu-tune과 aa-dr을 다시 설치합니다.

## 6. SAVE LOGS

- 버튼 하나로 CMU TUNE(menu 5)과 설치되어 있고 USB에도 있는 AA DR(trial 3)을 차례로 저장합니다. USB의 `logs-b<부팅번호 4자리 이상>-<부팅 ID 앞 8자>[-N]/` 아래에 성공한 항목의 `cmu-tune/`, `aa-dr/`가 생깁니다.
- 각자의 "검증한 뒤에만 지우기" 규칙은 그대로 둡니다.
- AA DR 마무리 성공은 이번 부팅의 AA DR을 일시 정지하며 무선도 이 부팅 동안 멈춥니다. 정지 여부가 불확실하면 따로 알립니다. 완전한 무선 저장은 재시작을 물으며, 불완전하면 저장을 다시 요청합니다. AA DR을 건너뛰면 결과만 보여 줍니다.

## 7. 검증 게이트

**항상 실행**
- cmu-tune 호스트 테스트 전체(레시피, fixture, 터치 fixture, Meters, 릴리즈 ZIP)
- aa-dr 호스트 `make -k test`(G2)
- G1(고정 툴체인 빌드), G5/G6(ELF·ZIP)
- 새 통합 설치기 fixture 테스트: 상태 조합별 계획과 순서, 실패 되돌리기
- 조립한 ZIP 검사

**aa-dr이 바뀌었을 때만** (직전 릴리즈 태그 대비 aa-dr 제품 입력이 다르거나 툴체인이 다를 때)
- G3/G4(QEMU ARM, AA 설치 프로브), G7(복제 환경 설치·메뉴·터치), G8(직전 판에서 업그레이드), G16(롤백)
- 오래 걸리는 G9(전원 차단), G10(soak), G11(비공개 리플레이)은 `release.conf`의 설정으로 돌립니다: G9 지점 간격 `REL_G9_STRIDE`(지금 8), G10 `REL_SOAK=fast`(연속 420초·짧은 부팅 12회; `full`은 4시간·100회), G11은 직전 릴리즈 커밋과 재생 비교.

**바뀌지 않았을 때**: 직전 릴리즈 기록에 남은 게이트 결과를 재사용한다고 노트에 적습니다. 재사용 근거는 산출물 6개의 해시 동일입니다.

**게이트 기록**: Git의 `validation/RELEASE_V<버전>_<날짜>.md`(aa-dr 방식)에 게이트별 결과와 재사용 근거를 남깁니다.

## 8. 결정 (2026-11-05)

1. **aa-dr은 공개 v1.0.6과 같은 내용으로 냅니다.** master에 있던 미발행 후보(터널 지도 보정, G3 방위 창, GPS 없는 주차장 출발 방위, 고급 메뉴 정리, 버튼 한 번 DELETE)와 그 뒤의 연구 기록은 `aa-dr-candidates` 브랜치에 보존합니다. 10/25 기록(`aa-dr-candidates`의 validation)에 따라 이 후보들은 기본 ON으로 낼 수 없다고 판단했던 것들입니다.
2. **무거운 게이트**: 제품 입력이 바뀐 릴리즈에서만 돌립니다. v1.1.0의 aa-dr은 v1.0.6과 제품 입력이 같고, 다시 빌드한 산출물 6개가 공개 v1.0.6 ZIP과 바이트 동일한지로 확인합니다.
3. **AA 터치를 새로 넣을 때**: oem-aa-mod 0.9.1(지금 차의 `libpatch.conf`와 같은 템플릿, aa-dr G7 기준판). 2026-11-08(v1.2.0): 0.10.0으로 올림(AA 시작·종료 음성 끊김 수정, 설정은 주석만 다름). 알려진 이전 릴리즈(0.7.0~0.9.1)가 깔린 차는 라이브러리 3개만 바꾸는 UPDATE.
4. **REMOVE**: cmu-tune과 aa-dr만 원래대로 되돌립니다. AA 터치와 주행 중 터치는 남깁니다. 2026-11-14(CMU TUNE 1.2.3)부터는 두 도구가 차에 남긴 파일도 모두 지웁니다(5절 REMOVE).
5. **주행 중 터치**: TouchTune 방식(LVDS, BCM 두 키와 `Common.js`)을 씁니다.
6. v1.1.0 설계 당시에는 릴리즈 ZIP 공개 여부를 보류했습니다. 현재 릴리즈 절차는 [RELEASE_KO.md](RELEASE_KO.md)에 있습니다.
