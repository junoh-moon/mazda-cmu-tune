# 통합 릴리즈 v1.1.0 설계

상태: 초안 (2026-11-05). 결정이 필요한 항목은 맨 끝 "결정 필요"에 모았습니다.

## 1. 목표

- 저장소 하나, 릴리즈 하나, USB 하나입니다. 릴리즈 노트에서는 구성요소별 변경을 따로 보여 줍니다.
- 차에서 **INSTALL 한 번**이면 필요한 만큼 설치, 업데이트, 재설치를 합니다.
  - cmu-tune과 aa-dr은 USB 판으로 맞춥니다. 이미 같은 판이면 건너뜁니다.
  - AA 터치(oem-aa-mod)와 주행 중 터치(TouchTune)는 없을 때만 넣습니다.
  - 재부팅은 마지막에 한 번만 합니다.
- **SAVE LOGS 한 번**이면 aa-dr과 cmu-tune 로그를 함께 내보냅니다.

## 2. 버전과 태그

- 릴리즈 버전은 `v1.1.0`부터 시작합니다. 태그는 저장소 태그 `v1.1.0` 하나입니다.
- 구성요소의 버전 표시도 같은 값으로 맞춥니다. 차 위의 기존 비교 로직은 그대로 둡니다.
  - cmu-tune: `tools/build_package.py` `VERSION = '1.1.0'` → 차 `/data_persist/cmu-tune/installed-version`
  - aa-dr: `aa-dr/packaging/bundle-version` `1.1.0` → 차 `installed.txt` `version=`
  - 0.7.7 → 1.1.0, 1.0.6 → 1.1.0 모두 기존 비교기(`car/touch.sh` `ver_lt`, aa-dr INTEROP)에서 올바르게 "더 새 판"으로 판정됩니다.
- 앞으로 `aa-dr/vX.Y.Z` 태그는 새로 만들지 않습니다. 이전 판을 찾을 때는 직전 `vX.Y.Z` 태그를 씁니다. 예전 태그는 기록으로 남깁니다.
- 버전 하나를 두 파일에 적게 되므로, 빌드는 두 값이 릴리즈 버전과 같은지 확인하고 다르면 멈춥니다.

## 3. 빌드 (`tools/release_build.py`, 신규)

같은 커밋에서 한 번에 만듭니다.

1. **사전 확인**
   - 작업 트리가 깨끗한지
   - 버전 표시가 일치하는지
   - 비공개 입력이 있는지: 차량 `/jci/sm`, 순정 rootfs(`private/firmware/...`), `aa-dr/tools/m3-toolchain`, `aa-dr/private-data/osm/tunnels-v1.bin`(md5 고정)
2. **aa-dr**: `build_arm.py`(고정 툴체인) → `make_usb_zip.py --default-mode BETA --tunnel-md5 <고정값>`. ZIP 이름 규칙(`mazda-aa-dr-v<ver>.zip`)과 계약 1은 유지합니다.
3. **cmu-tune**: `build_package.py`. Meters 데몬은 같은 툴체인으로 빌드합니다.
4. **외부 패키지**: 고정한 판과 sha256으로 받습니다. 다르면 멈춥니다.
   - TouchTune `v1.2.1` `TouchTune-1.2.1.zip` (sha256 `3397a541…dc68`)
   - oem-aa-mod: 판은 결정 필요. `oem-aa-mod-<v>.zip` 일반 패키지에서 DSO 3개와 `libpatch.conf` 템플릿만 씁니다.
5. **조립**: 아래 4절 구성으로 만들고, `.up`이 1개인지, 이름이 겹치지 않는지 확인합니다(기존 `make_release_zip.py` 검사 재사용).
6. **검증**: 7절의 게이트를 돌립니다.
7. **릴리즈 노트 초안**: 직전 태그부터의 `git log`를 경로별로 나눠 씁니다(cmu-tune: 루트, aa-dr: `aa-dr/`). 외부 패키지 판과 sha256, 실행한 게이트와 재사용한 게이트도 적습니다.

aa-dr 별도 파이프라인(`aa-dr/tools/release/*`)은 위 단계로 옮기고, standalone 전제(저장소 clone, `v*` 태그 push, `mazda-aa-dr` 저장소에 게시)는 버립니다. 게이트 스크립트(`tests/gates/*`)는 그대로 씁니다.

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

진입은 cmu-tune 터치 화면입니다. 첫 화면에 구성요소별 "현재 → USB" 상태를 보여 주고, 버튼은 `MORE | INSTALL` 하나로 갑니다. UPDATE, REINSTALL도 이 버튼이 맡습니다.

**`sm.conf`를 바꾸는 순서 규칙** (조사로 확인한 제약)
- cmu-tune을 적용한 뒤 다른 도구가 `sm.conf`를 바꾸면 cmu-tune이 그 파일을 foreign으로 보고 거부합니다.
- aa-dr은 등록한 순간의 `sm.conf`를 고정하므로, `sm.conf`를 바꾸는 단계가 모두 끝난 뒤에 등록해야 합니다.

**순서**
1. 사전 확인: 펌웨어, 잠금, 공간, 각 구성요소의 현재 상태와 할 일 계산. 할 일이 없으면 "이미 최신"을 띄우고 끝냅니다.
2. **AA 터치**가 필요하면(`sm.conf`에 libpatch `LD_PRELOAD` 줄이 없을 때):
   1. cmu-tune이 켜져 있으면 먼저 원래 파일로 되돌립니다(기존 `to_original`).
   2. oem-aa-mod 파일을 `/data_persist/oem-aa-mod/`에 넣고, `sm.conf`와 `sm_WCP.conf`의 3개 서비스에 `LD_PRELOAD`를 넣습니다. 백업하고, 실패하면 원래대로 되돌립니다.
3. **cmu-tune**: 꺼져 있거나 판이 다르면 적용합니다(기존 menu 1/3 경로).
4. **aa-dr**
   - 미설치이거나 판이 낮으면: trial 1(설치). 지금 `sm.conf`로 등록까지 됩니다.
   - 같은 판이면: `rebaseline.sh --check`가 mismatch일 때만 `rebaseline.sh`를 돌립니다.
5. **주행 중 터치**가 필요하면(`Common.js`가 TouchTune 적용값이 아니거나 NVRAM 두 키가 `disable`이 아닐 때): `third_party/touchtune/install-patches.sh touch-while-driving`. TouchTune이 마지막에 SafeReboot를 하므로 이것이 유일한 재부팅이 됩니다.
6. 5단계를 건너뛰었으면 우리가 SafeReboot합니다(기존 `safe_reboot`).

**실패하면**
- 그 단계에서 멈추고, 그 단계가 바꾼 것만 되돌립니다. 앞 단계에서 끝난 것은 그대로 둡니다.
- 2~4단계를 거치는 중에는 cmu-tune과 aa-dr이 서로 어긋나지 않게 합니다. 기존 `to_original`과 `ensure_registered` 안전망을 씁니다.
- 실패한 내용은 화면과 USB 로그에 남기고, 재부팅은 하지 않습니다.

**REMOVE**(MORE 안): cmu-tune과 aa-dr만 원래대로 되돌립니다. AA 터치와 주행 중 터치는 남깁니다(결정 필요).

## 6. SAVE LOGS

- 버튼 하나로 cmu-tune(menu 5)과 aa-dr(trial 3)을 차례로 실행합니다. USB에는 `logs-<날짜시각>/` 아래 `cmu-tune/`, `aa-dr/`로 모읍니다.
- 각자의 "검증한 뒤에만 지우기" 규칙은 그대로 둡니다.
- aa-dr 내보내기는 이번 부팅의 제품을 멈춥니다. 그래서 끝나면 RESTART를 물어봅니다(지금 aa-dr 동작과 같음).

## 7. 검증 게이트

**항상 실행**
- cmu-tune 호스트 테스트 전체(레시피, fixture, 터치 fixture, Meters, 릴리즈 ZIP)
- aa-dr 호스트 `make -k test`(G2)
- G1(고정 툴체인 빌드), G5/G6(ELF·ZIP)
- 새 통합 설치기 fixture 테스트: 상태 조합별 계획과 순서, 실패 되돌리기
- 조립한 ZIP 검사

**aa-dr이 바뀌었을 때만** (직전 릴리즈 태그 대비 aa-dr 제품 입력이 다르거나 툴체인이 다를 때)
- G3/G4(QEMU ARM, AA 설치 프로브), G7(복제 환경 설치·메뉴·터치), G8(직전 판에서 업그레이드), G16(롤백)
- 오래 걸리는 G9(전원 차단, 3~5시간), G10(soak, 약 5시간), G11(비공개 리플레이): 결정 필요

**바뀌지 않았을 때**: 직전 릴리즈 기록에 남은 게이트 결과를 재사용한다고 노트에 적습니다. 재사용 근거는 산출물 6개의 해시 동일입니다.

**게이트 기록**: Git의 `validation/RELEASE_V<버전>_<날짜>.md`(aa-dr 방식)에 게이트별 결과와 재사용 근거를 남깁니다.

## 8. 결정 필요

1. **aa-dr master의 미발행 기능을 v1.1.0에 넣을지**
   - 터널 지도 보정(BETA 기본 ON), G3 변경, 버튼 한 번 삭제 등 제품 파일 23개입니다.
   - 넣으면 aa-dr이 바뀐 것이 되어 무거운 게이트를 돌려야 합니다.
2. **무거운 게이트 범위**: G9, G10, G11까지 모두 돌릴지(하루 가까이), 아니면 G3/G4/G7/G8/G16만 돌리고 나머지는 노트에 "미실행"으로 적을지. v1.0.4~v1.0.6은 미실행으로 발행했습니다.
3. **AA 터치를 새로 넣을 때 oem-aa-mod 판**: 0.9.1(차의 `libpatch.conf`와 같은 템플릿, G7 기준판)과 0.10.0(최신, G4에서 함께 검증) 중 어느 것인지.
4. **REMOVE 범위**: cmu-tune과 aa-dr만 되돌릴지, AA 터치와 주행 중 터치까지 되돌릴지.
5. **릴리즈 ZIP 공개 여부**: cmu-tune ZIP은 레시피에 순정 코드 한두 줄이 들어 있어 지금까지 비공개 저장소에만 올렸습니다. 저장소를 Public으로 바꾸면 Release ZIP도 공개됩니다.
