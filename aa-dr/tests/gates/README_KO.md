# 릴리즈 게이트 시험 (tests/gates)

v1.0.0 안정판의 사전 등록 게이트(`validation/V1_STABLE_DECISIONS_2026-10-18.md`, 감사 4절의 G5~G11, G16) 중 저장소 밖 임시 스크립트로만 돌던 시험을 추적되는 스크립트로 옮긴 것입니다. 실행 기록과 첫 결과는 `validation/V1_C_GATES_2026-10-18.md`에 있습니다. 릴리즈에서 부르는 순서는 아래 "릴리즈에서 돌리는 순서"와 `tools/release/`를 보십시오.

`make test`에는 들어가지 않습니다. 비공개 입력(순정 펌웨어 트리, 차량 내보내기, 비공개 부팅 목록), PRoot, qemu-arm, 고정 ARM 도구체인이 필요하기 때문입니다. 입력이 없으면 각 스크립트는 이유를 적고 종료 코드 77(SKIP)로 끝납니다. **SKIP은 통과가 아닙니다.** 릴리즈 순정 단계에서 게이트가 종료 77을 반환하면 단계 전체가 실패합니다.

## 릴리즈에서 돌리는 순서 (`./release.sh aadr`)

옛 `docs/RELEASING_KO.md`(마지막 판은 커밋 a42976b1의 `aa-dr/docs/RELEASING_KO.md`)에서 2026-12-07에 옮겼습니다. 그 문서의 단독 저장소 게시 절차(`setup.sh`, `all.sh`, 노트, `draft.sh`·`publish.sh`·`verify.sh`)는 모노레포에서 쓰지 않아 옮기지 않았습니다. 통합 릴리즈 전체 순서는 루트 [README](../../../README.md)의 "릴리즈 절차"에 있습니다.

AA DR 제품 입력이 직전 릴리즈 뒤로 바뀌었으면 `./release.sh aadr`가 HEAD를 `out/aadr-gates/<커밋>-<n>/`에 새로 복제해 아래 단계를 차례로 돌리고, `./release.sh pin`이 그 ZIP을 통합 릴리즈에 고정합니다.

- 입력 경로와 게이트 설정(직전 태그와 sha256, `G11_BASE_COMMIT`, `G11_BASE_ARGS`, `G11_CAND_ARGS`, `REL_GATE_FLAGS`, `REL_SOAK`, `REL_G9_STRIDE`)은 저장소 루트의 `release.conf`에 있습니다. 새 판을 게이트하기 전에 직전 판의 값으로 바꾸십시오. 맞지 않으면 `check`가 알려 줍니다.
- 결과는 `SUMMARY.txt` 한 파일입니다(단계별 결과·시간·메모, 커밋, ZIP 해시, 실패한 검사 줄). 단계 로그는 `jobs/`, 증거는 `evidence/`에 남습니다. 있는 실행 폴더는 다시 쓰지 않습니다. `--stages "host pack"`(build와 zip은 항상 실행)이나 설정보다 큰 `--g9-stride N`은 단축 실행으로 요약에 남고 종료 코드 3을 냅니다.
- ARM 단계는 추적된 `tests/run_arm_all.sh`를 그대로 씁니다. 게스트 zlib은 `MX5DR_ARM_GUEST_LIBDIR`(순정 루트의 `libz.so.1.2.5` 사본)로 넣습니다.
- 호스트와 ARM의 `worker-beta-test`는 수신 큐를 채운 뒤 같은 모션 데이터그램이 한 번만 전달되는지 검사합니다. BETA와 세션 시험의 입력 생성기는 일시적인 송신 실패 후 최대 100 ms 동안 같은 순번과 수신 시각으로 재시도하고 재시도 횟수를 출력합니다. 제품 송신기는 비차단 방식으로 동작하며 다음 입력으로 진행합니다.
- 알려진 실패 목록은 없습니다. 게이트가 하나라도 실패하면 `aadr`는 FAILED이고, 그 상태로는 릴리즈하지 않습니다. 제품을 바꿔 게이트가 깨지면 같은 변경에서 제품이나 기대값을 고쳐 통과시킵니다.
- G11은 보고서 JSON에서 후보에만 있는 키를 비교에서 빼고 그 이름을 출력합니다(보고서에는 릴리즈마다 진단 필드가 늘어납니다). 빠진 키, 달라진 값, 다른 파일의 차이는 실패입니다. 각 부트는 양쪽 모두 종료 코드 0이거나 "no position rows" 메시지의 2여야 하며, 양쪽이 똑같이 실패하는 것은 통과가 아닙니다. 출력된 키 이름은 릴리즈 기록에 적으십시오.
- `REL_SOAK=fast`는 G10의 스모크 검사이며 정식 게이트(4시간, 100회 부팅)가 아닙니다. 그래서 단축 실행으로 요약에 남고 종료 코드 3을 냅니다.
- `pin`은 그 실행의 build와 zip 단계가 통과했을 때만 동작하고, 나머지 결과 줄은 화면에 출력합니다. 커밋 메시지에는 전체 결과, 커밋, sha256, `SUMMARY.txt` 경로만 적습니다.

### 묶음이 지켜야 할 것

- 공개 묶음은 **BETA, 상시 실행(persistent)** 입니다: `tools/make_usb_zip.py --default-mode BETA`, build-info `default_mode=BETA`, `install_policy=persistent`, `bundle-default-mode`·설치 안내·릴리즈 노트가 모두 BETA로 일치해야 합니다. live ASSIST(검증 도메인)는 코드에서 차단된 채로 둡니다. 릴리즈 과정에서 설정이나 차단 조건을 바꾸지 않습니다. OBSERVE·SHADOW 묶음은 소유자가 명시적으로 요청할 때만 만들고 같은 일치 규칙을 적용합니다.
- **설치 ZIP은 그 자체로 완결적이어야 합니다(2026-10-04, 소유자 지시).** 새 공개 묶음에는 `mp3/`(4개)와 `js/run.js`의 셸 진입 파일과 `USB_ENTRY_NOTICE.md`를 **항상 포함합니다**(`make_usb_zip.py`를 `--shell-only` 없이 실행). 진입 파일이 빠진 셸 전용 ZIP(`v0.3.11-shadow.2`, `v0.3.12-shadow.1`·`.2`)은 이 기준을 충족하지 못했습니다. `--shell-only`는 소유자가 명시적으로 요청할 때만 씁니다. 진입 파일의 출처와 라이선스 상태는 `USB_ENTRY_NOTICE.md`에 있는 그대로 보존합니다. `tests/gates/g5g6_zipcheck.py`가 이를 검사합니다.
- **버전 표시(연동 계약, [INTEROP_KO.md](../../docs/INTEROP_KO.md))**: AA DR 판은 통합 릴리즈 태그와 따로 갑니다(예: v1.6.14에 AA DR 1.0.25). 제품 입력이 바뀌었으면 `packaging/bundle-version`을 올려 커밋하고, `aadr`가 그 값으로 내부 태그(`v<bundle-version>`)와 묶음 이름을 정합니다. `zip.sh`가 `g5g6_zipcheck.py --version`으로 묶음의 `bundle-version`·build-info `version`·태그가 같은지 검사합니다. ZIP 이름 `mazda-aa-dr-v<버전>.zip`도 다른 도구가 기대므로 바꾸지 않습니다.
- 빌드·호스트·QEMU 성공을 실제 차량 복구, 위치 정확도, 폰/지도 앱 수용 검증으로 표현하지 않습니다.

### 단계와 게이트

| 단계 스크립트 | 게이트 | 하는 일 · 실패 조건 |
|---|---|---|
| `build.sh` | G1 | 고정 도구체인(커밋 `61ec0343de84f6fc7c46840056df1d600d44be8a`, GCC 4.9.1, ARMv7 Cortex-A9 NEON **softfp**)으로 `tools/build_arm.py`; 새 빌드 디렉터리만, 여섯 산출물 해시와 `arm-build.json` |
| `zip.sh` | G5, G6 | `make_usb_zip.py --default-mode BETA`(`--shell-only` 없음), `unzip -t`, `SHA256SUMS`, `g5g6_zipcheck.py`, `elf.txt` |
| `host.sh` | G2 | `make -k test`(순정 루트·릴리즈 묶음 지정, 비공개 입력은 `host-lib.sh`); 종료 0, unittest 합계·`WORKER_BETA_TIMING_RETRY` 기록, AA DR SKIP이 하나라도 있으면 단계 실패. 이어서 무선 AA 호스트 시험(`make -k -C waa test`, `waa/ap/tests/run.sh`)을 `host-waa-tests.txt`에 남기며 실패·SKIP이면 단계 실패 |
| `pack.sh` | G2(패키징) | `tests/packaging` 전체; 실패·SKIP 없음(`REL_ALLOW_PACK_SKIP=1`이 아니면), 원본 `bds` 파싱 두 줄 |
| `arm.sh` | G3, G4 | `tests/run_arm_all.sh`(LDS 순정·AA 순정·libpatch 0.10.0) + AA 설치 프로브 libpatch 0.9.1; 종료 0, `ARM_TIMING_FAILED=0`, SKIP이 하나라도 있으면 단계 실패(호스트 단계와 같은 `host-lib.sh`의 셈) |
| `stock.sh` | G7, G8, G9, G16 | 순정 BusyBox 하네스(`g7_cmu_emulation`, `g7_multiboot`, `g7_menus`, `g7_touch` A/B, 메뉴 6 복제), 업그레이드(`g8_upgrade`, `release.conf`의 직전 고정 AA DR ZIP. `out/`에 미리 있어야 하고 `check`가 sha256을 확인), 롤백(`g16_rollback`), 전원 차단(`g9_powerloss`, 차단점 간격 `REL_G9_STRIDE`는 `release.conf` 값(지금 8), `--g9-stride 1`이면 모든 차단점), 무선 부팅 중 ACC 차단(`waa-boot-powercut`, `REL_WIRELESS=1`이면 후보 묶음으로), 무선 AA의 순정 `aap_service` 메모리 변경 증명 셋(`waa-aacfix`: 어댑터·슬롯 수리·영상 측정, `waa-receiver`: 가짜 휴대폰과 순정 수신기·AAC 우선·두 싱크·oem-aa-mod 동시, `waa-vwin`: 영상 창, `waa-ping`: ping·수신 시간 제한, `waa-vpudec`: 디코더의 8장마다 1장 표시 누락과 그 해제). waa 게이트는 qemu-user로 이 커밋의 `waa/` 소스를 빌드해 돌리며(`REL_WIRELESS`와 무관), 도구체인·oem-aa-mod 0.10.0(`MX5DR_LIBPATCH` 폴더)·Python cryptography가 없으면 실패합니다. 4코어 서버에서 한 번씩 측정(2026-11-23, nice 10, heavy lock): `waa-aacfix` 4 m 18 s(일부 다른 시험과 겹침), `waa-receiver` 1 m 45 s, `waa-vwin` 9 s, 합계 약 6분; `waa-ping` 72 s(2026-11-25, 수신 시간 제한 케이스 포함); `waa-vpudec` 약 2 s(2026-11-25). 2026-11-25부터 같은 단계에 shim·결합·ARM 데몬 게이트도 있습니다(그 전에는 어느 릴리즈 단계에도 없어서 BLM 게이트의 L4h 실패가 세 릴리즈 동안 보이지 않았습니다): `waa-blm`(`waa/tests/blm/run.sh`, 실제 BLM 안의 shim L0–L5, 두 프리로드 순서; 536–616 s), `waa-e2e`(`waa/tests/e2e/run.sh`, 데몬·BLM·수신기 결합, stock과 car 프로필; 665–770 s), `waa-daemon-arm`(`waa/tests/daemon/run_arm.sh`, 제품 ARM 데몬을 qemu-user로 test_daemon·test_evidence·test_tune; 629 s). blm과 e2e는 무선 페이로드가 든 aa-dr ARM 빌드가 필요해(e2e는 그 `libwaa-aacfix.so`를 프리로드) 이 단계가 같은 소스와 도구체인으로 `$WORK/gates/waa-arm`에 직접 만듭니다(약 32 s, `stock-waa-arm-build.txt`). 셋 모두 다른 게이트가 대신하지 않습니다: 호스트 `make test`는 같은 데몬 시험을 호스트 빌드로 돌릴 뿐 ARM 실행 파일과 glibc 상한을 보지 않고, unified의 e2e는 설치 ZIP의 e2e(`tests/e2e_release_test.py`)라 이 결합 게이트와 다릅니다. 이 셋으로 stock 단계가 약 32분 늘어납니다 |
| `soak.sh` | G10 | `g10_soak.sh`: QEMU-ARM 4 h 터널 교체 반복 + 100 짧은 부팅(`REL_SOAK=fast`는 연기 시험일 뿐 게이트가 아님) |
| `replay.sh` | G11 | `g11_replay.sh`: 비공개 전 부팅, 실험 끔, 직전 릴리즈와 바이트 동일(`G11: X/N`) |

G13(열린 CONFIRMED 결함 0), G14(독립 검토 2라운드), G15(문서)는 사람이 판단하는 게이트이므로 스크립트가 없습니다.

단계가 쓰는 비공개 입력(경로는 환경 변수로만 전달하며 저장소·공개 기록에 넣지 않습니다. `release.sh`는 `release.conf`의 값으로 채웁니다):

| 변수 | 내용 | 쓰는 단계 |
|---|---|---|
| `MX5DR_STOCK_ROOT` | 순정 펌웨어 트리(`packaging/firmware.sha256`의 파일, `jci/version.ini`, `jci/sm/sm.conf`, `jci/sm/sm_WCP.conf`, `usr/bin/autostart`, 원본 runtime). **읽기 전용** | arm, host, pack, stock |
| `MX5DR_LDS_STOCK`, `MX5DR_AA_STOCK` | 원본 LDS runtime, AA 프로브용 순정 루트 | arm (기본: `MX5DR_STOCK_ROOT`) |
| `MX5DR_LIBPATCH`, `MX5DR_LIBPATCH_091` | 공개된 `libpatch-blmjciaapa.so` 0.10.0과 0.9.1(차량 버전) | arm (G4) |
| `MX5DR_LIBPATCH_DIR` | 공개된 oem-aa-mod 폴더(0.9.1) | stock |
| `MX5DR_VEHICLE_EXPORT` | 소유자 차량 내보내기 트리 | stock (터치, 메뉴 6 복제) |
| `MX5DR_REPLAY_CHAIN` | 비공개 부팅 목록 | replay (G11) |
| `MX5DR_PROOT`, `QEMU_ARM` | PRoot, qemu-arm | arm, pack, stock, soak (기본: PATH) |
| `MX5_TOOLCHAIN` | 이미 받은 고정 도구체인(복사해서 씀) | build (`release.sh`가 미리 확인하므로 `tools/fetch_m3_toolchain.py`로 먼저 받아 둡니다) |
| `HOST_DBUS_FLAGS`, `HOST_DBUS_LIBS` | 호스트 D-Bus 헤더·라이브러리 | host (기본: pkg-config) |
| `REL_PREVIOUS_TAG`, `REL_PREVIOUS_SHA256` | 직전 공개 ZIP(G8, G16) | stock |
| `G11_BASE_COMMIT` | 직전 고정 AA DR ZIP이 빌드된 커밋(그 ZIP의 `build-info.json`, 단독 저장소 해시면 모노레포 커밋으로 옮긴 값; `check`가 대조) | replay |
| `REL_MAX_LOAD`(4), `REL_NICE`(10) | 무거운 단계는 1분 부하가 이 값 미만일 때 시작, nice 값 | 전부 |

### SKIP과 재시도 규칙

- 어느 게이트든 SKIP(종료 77)은 통과가 아닙니다. 순정 단계에서 게이트가 하나라도 종료 77을 반환하면 단계 전체를 실패로 판정합니다. 종료 0이어도 안에서 검사를 건너뛴 줄(`SKIP-CHECK`, `CHECK SKIP:`)이 있으면 마찬가지로 실패입니다.
- `make test` 종료 코드만으로 판정하지 않습니다. fixture 누락에 따른 packaging skip과 소켓 금지 환경의 exit 77은 전체 명령에서 성공처럼 보일 수 있습니다. 실제 PASS/FAIL/SKIP과 이유를 기록합니다. 릴리즈 호스트·ARM·순정 단계는 `tools/release/host-lib.sh`의 한 셈으로 이런 줄(줄 중간의 `; SKIP ...` 포함)을 세며, 하나라도 있으면 실패합니다.
- **ARM 시간 시험 재시도 기록**. [Paced drives](../PACED_DRIVES_KO.md)에 정리한 기존 시간 의존 시험만 `tests/run_arm_timing.sh`로 최대 3회 실행합니다. 변환을 마친 케이스는 한 차례 실행하며 실패를 그대로 보고합니다. 로그 끝의 `== ARM legacy timing retry report`에서 `ARM_TIMING_RETRIES=n`과 `ARM_TIMING_FAILED=n`을 확인하십시오. 릴리즈 노트에는 재시도 횟수를 기록하고, 1회 이상이면 시험 이름과 첫 실패 단언 및 시작 부하를 적으십시오. 호스트의 `g3_garage`, `g3_cancel`, `g3_move`는 기존 `tests/runtime/run_worker_beta_timing.sh`를 사용합니다.
- `g3_move`는 합성 yaw 이벤트의 송신 간격이 250 ms를 넘은 뒤 `MISSING_SENSOR` 리셋과
  이른 시동 끔 저장이 이어지면 종료 77로 재시도합니다. 이른 저장은 60초 정차 쓰기의
  훅 감시 전에 시작하며 `g3_store`의 `event=written,off=1,sync=1` 행으로 확인합니다.
  첫 시도는 간격, 훅 시각, 모델 리셋과 저장 행을 남깁니다. 통과하려면 한 시도에서
  정차 쓰기가 2,900 ms 이상 진행된 뒤 `wheels_moving`으로 rename에서 취소되어야
  합니다. `writer_busy` 취소는 이 호스트 재시도 조건에 해당하지 않습니다.
- `worker-session-test destroy`가 경계 이전 READY 또는 holdout BEGIN 단언에 실패하면, 첫 시도의 `worker_session_pre_boundary_begin`과 `worker_session_pre_boundary_end` 사이를 확인하십시오. 합성 입력과 워커의 JSONL 행을 경계 탐색 구간 끝까지 기록합니다. 재시도가 통과해도 첫 시도의 행은 ARM 로그에 남습니다.
- G10 soak의 짧은 부팅에서 종료 77(시간 단언 불확정)은 실패로 셉니다. 부하가 높았던 실행은 부하 기록과 함께 다시 실행합니다.

### 단계별 확인 사항

- **ARM 입력 고정**: ARM 로그 처음과 끝의 `ARM_TEST_INPUTS`에서 `release_verified=true`, 여섯 artifact 해시, 도구체인과 sysroot를 확인합니다. 릴리즈 검사는 `MX5DR_ARM_BUILD`가 필수입니다. 개발용 `make arm`이나 `MX5DR_ARM_LIBRARY` 검사는 릴리즈 검증으로 표시하지 않습니다. ARM runner는 명시한 compiler/sysroot/preload만 사용합니다.
- **ARM 분할 실행**: 포드마다 별도의 WORK를 사용하고 `MX5DR_ARM_SHARD=1/4`부터 `4/4`까지 `sh tools/release/arm.sh WORK`에 넘기십시오. `sh tools/release/arm.sh --list-cases`는 같은 선택으로 실행할 목록을 출력합니다. libpatch 0.9.1 프로브는 첫 분할에서 실행합니다. 분할마다 `ARM_TIMING_RETRIES`와 `ARM_TIMING_FAILED`를 확인하십시오.
- **ELF**: ELF32 little-endian ARM, softfp, TEXTREL 없음, GLIBC_2.4만, 동적 libstdc++ 없음. D-Bus는 collector에만 필요하며 AA preload로 돌아가면 안 됩니다. 과거 `elf.txt`를 새 바이너리의 결과로 재사용하지 않습니다.
- **AA 설치 프로브(G4)**: 실제 BLM에 제품 preload와 서드파티 `libpatch`를 차량과 같은 순서로 올려 (1) 패치 없음: 설치 ok와 세션 관측, (2) 알려진 경로의 패치: 위치 후킹 설치와 세션 관측만 생략, (3) 알려지지 않은 경로: 안전 실패를 확인합니다. 0.10.0과 0.9.1 두 버전 모두 4/4여야 합니다. 순정 런처 대신 프로브를 쓰므로 차량 검증이 아닙니다.
- **원본 `bds` 파싱 검사(휴대폰 IMU 채널)**: `pack.sh`가 돌리는 `tests/packaging/test_bds_parse_qemu.py`의 시험(무선 AA 서비스 16 검사 포함)이 모두 실행·통과해야 하며 SKIP은 통과가 아닙니다. `bds parse check: radio_open count=8 ids=5,8,9,10,11,12,14,15; exit 1`과 `bds parse check (wcp): …` 줄을 릴리즈 기록에 옮깁니다. 라디오·SDP·RFCOMM·페어링은 이 검사로 확인되지 않습니다. 근거: [휴대폰 IMU 채널 기록](../../validation/PHONE_IMU_CHANNEL_2026-10-14.md).
- **순정 BusyBox 하네스의 한계**: 순정 BusyBox를 사용했다는 사실만으로 파일시스템·mount·전체 기동까지 실제라고 판단하지 않습니다. `/proc/mounts -> self/mounts`처럼 실제 파일 형태를 보존하고, 실 Linux procfs의 직접 확인과 작성한 모델의 결과를 구분합니다(v0.3.9-shadow.1은 이 전제를 놓쳐 실차 회수가 실패했습니다). 메뉴 2의 런타임 증거 줄은 복제에서 'wait'일 수밖에 없으므로 게이트는 "NO 줄 없음"을 봅니다.
- G8은 현재 릴리스 설정인 `REL_GATE_FLAGS='--trace-cleanup no'`로 업그레이드 후에도 기존 trace가 보존되는지 확인합니다.
- 원본 펌웨어, 개인 경로, 실차 위치 로그를 공개하지 않습니다. 실행 로그는 비공개 WORK에 두고, 공개 검증 요약에는 실행 환경·커밋·생략·미검증만 적습니다. `replay.sh`는 개수와 파일 이름만 evidence로 옮깁니다.
- SHA-256은 손상/동일성 검사이며 서명이 아닙니다. ZIP에 원본 펌웨어, 위치 로그, 개인 공유 링크가 없음을 확인합니다(진입 파일은 의도적으로 포함). 표준 빌드에서 ZIP의 `INSTALL_KO.md`는 `packaging/TOUCH_START_KO.md`, `SHELL_INSTALL_KO.md`는 `packaging/USB_START_KO.md`와 일치해야 합니다. 묶음 내 파일을 고치면 다시 빌드합니다.

## 시험 판정 작성 원칙

1. 기능 시험은 입력 뒤에 특정한 출력이나 수신 확인을 기다리십시오. 응답이 영영 오지 않을 때의 감시 시간은 별도로 두십시오.
2. 기한과 자원 예산은 기준 시계나 작업 단위를 명시하십시오. 입력을 재현할 수 있게 주고 경계 양쪽을 검사하십시오.
3. 실제 시간 시험은 자극이 계획대로 전달됐는지 기록하고 모든 시도를 보존하십시오. 측정 불가 원인을 확인한 경우에만 정해진 횟수 안에서 다시 시도하고, 모든 시도에 시험명, 시도 번호와 측정값을 남기십시오. 측정 불가이면 `INCONCLUSIVE`와 원인을 기록하십시오. 최초 시도와 재시도 두 번이 모두 측정 불가이면 시험명을 적고 실패 처리하십시오. 입력이 제때 전달된 시도에서 제품 기한을 넘기면 즉시 실패 처리하십시오.

예를 들어 AA DR 워커의 `g3_move`에서는 보낸 요 각속도 센서 입력의 최대 간격을 기록합니다. 간격이 250 ms를 넘고 센서 누락으로 조기 시동 종료 저장이 일어나 출발 자극을 주지 못했다면, 저장 결과까지 확인한 뒤 종료 코드 77을 반환합니다. `tests/runtime/run_worker_beta_timing.sh`는 이 경우에만 해당 시험을 두 번까지 재시도합니다. 새 시험에서는 측정 불가 행에 `INCONCLUSIVE`를 명시하십시오.


가드 편집기 시험은 두 보드에서 `timeout -t 15 -s KILL` 요청을 확인합니다. 멈추도록 만든 가드가 호출을 알리면 시그널을 전달하고 SM이 받은 설정 경로를 검사합니다. 설치 시험도 AAC 프로브가 시작된 뒤에만 감시 대기를 끝내고, 두 번의 17초 요청과 순정 모드, 복구 파일을 확인합니다. 순정 도구의 실제 만료 시간은 각각 G7과 `test_waa_selftest_timeout_qemu.py`에서 측정합니다.

무선 Android Auto 물리 판정에는 `MX5_PHYSICAL_LANE`을 사용하십시오.
공유 실행에서는 각 물리 수치를 한 번 측정하고 `PHYSICAL ok` 또는
`PHYSICAL not-judged`를 기록하십시오. 예약 장비에서는
`MX5_PHYSICAL_LANE=1`로 한 작업씩 실행하고 측정값에 한계를 적용하십시오.
한계를 넘겼고 장비 간섭을 측정한 경우에만 전체 사례를 두 번까지
재시도하십시오. 작업 횟수, 기록 내용, 순서와 구동 시계는 두 모드에서
검사하십시오. 자세한 절차는 [WAA 시험 안내](../../../waa/tests/README.md)를 보십시오.
## 비차단 데이터그램 시험 입력

입력 전달이 필요한 시험에서는 `tests/runtime/motion_sender_fixture.h` 또는 같은 정책을 쓰는 LDS·VIM 헬퍼를 사용하십시오.
같은 데이터그램의 순번과 수신 시각을 유지하고, 일시적 오류에 한해 최대 100 ms 동안 재시도하며 첫 성공에서 멈추십시오.
기한이 지나면 채널, `errno`, 경과 시간(`elapsed_ns`)을 `fixture_<channel>_retry_failed` 행에 기록하고 즉시 출력한 뒤 송신의 `errno`를 복원합니다.
큐 포화와 송신 손실을 검증하는 대조군에서는 제품의 단발 송신을 직접 호출하십시오.


## 공통 환경 변수

| 변수 | 뜻 | 기본값 |
|---|---|---|
| `MX5DR_STOCK_ROOT` | 순정 펌웨어 트리(읽기 전용, 저장소 밖) | 없음(필수) |
| `MX5DR_PROOT` | PRoot 실행 파일 | PATH의 `proot` |
| `QEMU_ARM` | qemu-arm 사용자 모드 에뮬레이터 | PATH의 `qemu-arm`, 그다음 `qemu-arm-static` |
| `MX5DR_GATE_WORK` | 복제 루트·화면 기록을 둘 작업 디렉터리 | 새 `mktemp -d` |
| `MX5DR_GATE_NICE` | 게스트 명령의 nice 값 | 19 |
| `MX5DR_LIBPATCH_DIR` | 공개된 oem-aa-mod 폴더(libpatch DSO 3개) | 없음(없으면 oem-aa-mod 없이 복제) |
| `MX5DR_VEHICLE_EXPORT` | 소유자 차량 내보내기 트리(비공개) | 없음(터치·메뉴 6 시험은 SKIP) |
| `MX5DR_REPLAY_CHAIN` | 비공개 부팅 목록(`<logs 디렉터리> <boot id>` 한 줄씩, 주행 순서) | 없음(G11은 SKIP) |
| `MX5_TOOLCHAIN`, `CROSS_COMPILE`, `QEMU_SYSROOT` | 고정 GCC 4.9.1 도구체인 | `저장소/tools/m3-toolchain` |

순정 트리는 읽기만 합니다. 복제 루트는 `cmu_emulation.make_root`가 순정 BusyBox 1.19.2·libc·펌웨어 해시 대상 파일을 작업 디렉터리로 **복사**해서 만듭니다. 비공개 자료는 경로로만 참조하며 저장소나 요약 출력에 복사하지 않습니다.

## 복제 루트가 하는 것과 하지 않는 것 (`emu.py`)

- 게스트 명령은 PRoot(가짜 UID 0)와 qemu-arm 아래에서 순정 ARM BusyBox로 실행합니다. 숫자 메뉴(`trial`)는 USB 위치(`/tmp/mnt/sda1`)에서 실제로 돌고, 설치된 ARM 가드는 설치된 `/usr/bin/autostart`의 소유 블록을 통해 실행됩니다(확인 대기 90 s를 3 s로, collector 경로만 바꿈).
- 부팅은 작성한 boot_id 변경과 `/tmp` 비우기, SM은 작성한 `/proc/266` 항목, SM 리셋은 작성한 `/data/*.out`입니다. **OEM PID 1, SM, AA, VBS, LDS, collector는 실행하지 않습니다.**
- 그래서 메뉴 2의 GO/NO-GO 블록에서 런타임 증거가 필요한 줄(POLL, HLTH, 서비스, BETA, HOOK, FENCE)은 이 복제에서 'wait'일 수밖에 없습니다. 게이트는 "NO 줄 없음, 판정이 GO 또는 WAIT"(`install_side_go`)를 봅니다. 실제 GO는 차량에서만 나옵니다.

## 게이트별 설명

### G5/G6 — `g5g6_zipcheck.py` (ZIP 수준 검사)
- 증명: `unzip -t`, 최상위 폴더 없음, `SHA256SUMS`가 검증되고 모든 파일을 나열, 진입 파일(`mp3/` 4개, `js/run.js`, `USB_ENTRY_NOTICE.md`), `INSTALL_KO.md`, build-info의 `default_mode`(기본 BETA)·`install_policy=persistent`·`source_modified=false`·고정 커밋·산출물 해시, `bundle-default-mode`, 바깥 `.sha256`. 여섯 ARM 산출물마다 ELF32 ARM EABI5, softfp(하드 플로트 플래그 없음, VFP 인수 전달 없음), TEXTREL 없음, 심볼 버전은 GLIBC_2.4만, 동적 libstdc++/libgcc_s 없음, `.sha256` 일치, `mx5dr-sha256`은 정적.
- 실행: `python3 tests/gates/g5g6_zipcheck.py --zip Z.zip --commit SHA40` 또는 `make gate-zip GATE_ZIP=Z.zip`. 수 초.
- 증명하지 않는 것: 바이너리 동작, 차량 로더 호환(G3/G4가 봄), 진입 파일의 출처·라이선스.

### G7 — 순정 BusyBox 하네스
- `g7_cmu_emulation.py`: 추적된 `tests/packaging/cmu_emulation.py`의 주 흐름을 UID 0 컨테이너 없이 PRoot로 실행합니다. 바꾸는 것은 게스트 실행 방법뿐입니다(D1 chroot→PRoot, 시간 제한 900 s; D2 `/dev/null` 자리 파일; D3 PRoot 가짜 루트; D4 아카이브 소유자 비교에서 호스트 사용자를 0으로; D5 collector 기록 파일은 있어야 하지만 권한을 내린 뒤의 소유자(uid 1001)는 확인하지 않음). PRoot는 setuid를 흉내만 내므로 게스트가 만든 파일은 모두 호스트 사용자 소유이고, 그 소유자 확인은 이 환경에서 관찰할 수 없어 뺐습니다. collector는 계정 조회나 setgroups·setgid·setuid가 실패하면 기록 파일을 열기 전에 77로 끝나므로, 기록 파일과 그 시작·정지 기록이 권한을 내리는 경로가 실행되었음을 보입니다. 소유자 자체는 실제 root(UID 0 컨테이너)에서 `cmu_emulation.py`로만 확인되며, 이를 돌리는 자동 게이트는 없습니다. 계정·소유권 회귀 모드는 실제 소유자 변경이 필요해 실행하지 않습니다. 약 10~20분.
- `g7_multiboot.py`: beta.17 릴리즈의 다중 부팅 시험(persist_sim)을 옮긴 것입니다. 설치·첫 부팅 차단, 확인된 제품 부팅, 같은 부팅 재선택 거부, 연속 SM 리셋 2회 차단, 메뉴 3 내보내기·메뉴 1 재활성화와 증거 보존, 수습 차단, 확인 없는 짧은 부팅 3회 차단, 다른 도구의 sm.conf 편집 표시와 순정 전환, 멈춘 가드의 15 s 상한, 메뉴 4의 바이트 단위 복원. 약 10분.
- `g7_menus.py`: 메뉴 7~12 토글(목록은 `--toggles`/`MX5DR_GATE_TOGGLES`, 기본은 beta.17 목록). 미설치 시 변화 없음, 다른 숫자 입력은 취소, 같은 숫자 두 번이면 표식이 뒤집히고 임시 파일이 남지 않음, 다시 하면 원래대로, 디렉터리 표식은 보고하고 그대로 둠. 표식의 뜻(어느 상태가 켬인지)은 여기서 보지 않습니다(G8이 설치기 규칙을 봄). 약 5분.
- `g7_touch.py --scenario A|B`: 터치 모드(libpatch) 호환 시험을 옮긴 것입니다. 차량의 sm.conf·sm_WCP.conf·autostart·version.ini와 oem-aa-mod로 복제를 만들고 서비스별 preload 사슬, 우리 토큰 3개를 빼면 차량 파일과 바이트 동일, 일반·WCP 분기, 터치 모드 편집 뒤 순정 전환과 메뉴 1 재채택, 차단, 메뉴 4 복원을 봅니다. `MX5DR_VEHICLE_EXPORT`와 `MX5DR_LIBPATCH_DIR`가 없으면 SKIP. 각 약 5분.
- 메뉴 6 복제(`tests/packaging/replica_clean_uninstall.py`)는 이미 추적되어 있어 `tools/release/stock.sh`가 그대로 부릅니다.
- 증명하지 않는 것: 실제 SM이 trial 설정을 받아들이는지, 실제 마운트·전원·플래시 동작, 실제 기동 순서.

### G8 — `g8_upgrade.py` (직전 공개 ZIP → 후보)
- 증명: 직전 ZIP(기본 beta.17, sha256 확인)으로 메뉴 1·5·제품 부팅·메뉴 2, 직전 ZIP 자신의 메뉴로 표식 설정, 작성한 직전 부팅 토큰·워커 부팅 파일·40 MiB 시절의 옛 trace(17 MiB × 3과 trace.3) 위에 후보 ZIP 메뉴 1 → 메뉴 5 → 제품 부팅(일반·WCP) → 메뉴 2. 설치 rc 0, pending 없음, 설치 파일이 후보, `--cleared` 표식 해제, 토큰 제거(`--token-cleared`), trace 정리(`--trace-cleanup`), 순정 파일 바이트 동일(autostart는 소유 블록 제거 후), 수습 상태, 세 preload를 가진 trial, 확인, NO 줄 없음.
- 직전 ZIP의 메뉴가 만든 표식은 `--cleared`로 확인합니다. 메뉴 11이 있던 판에서 업그레이드할 때는 `bt-off`도 확인합니다. 직전 ZIP에 메뉴가 없는 표식은 그 업그레이드에서 생길 수 없으므로 확인 목록에서 빠지며 SKIP으로 남지 않습니다(1.0.25에는 메뉴 11이 없습니다. 메뉴 1이 옛 `bt-off`를 지우는 것은 `tests/packaging/test_phone_imu_install.py`가 봅니다). 릴리스 설정 `--trace-cleanup no`는 예전 trace의 보존을 확인합니다. `--token-cleared`의 기본값은 `yes`이며, 토큰을 보존하던 beta.17을 후보로 시험할 때는 `no`를 지정하십시오.
- 실행: `make gate-g8 GATE_CANDIDATE=후보.zip GATE_G8_FLAGS='...'`. 약 5~8분.
- 증명하지 않는 것: 직전 버전이 실제 차량에서 남긴 상태 전부(실제 trace 내용, collector 상태), 런타임의 첫 부팅 동작.

### G9 — `g9_powerloss.py` (전원 차단)
- 방법: 게스트 PATH 맨 앞의 `/test-bin`에 변경 명령(mv cp rm ln mkdir rmdir chmod chown touch sync mktemp dd tar) 감싸개를 둡니다. 끊지 않는 기준 실행으로 단계에 번호를 매기고, 차단점 k마다 k번째 명령 직전에 `/powercut`를 쓰고 멈춘 뒤 드라이버가 게스트 프로세스 그룹 전체(PRoot, qemu, 모든 셸)를 SIGKILL합니다. 그다음 새 부팅(`/tmp` 비움, 새 boot ID, 설치된 블록과 실제 ARM 가드)을 합니다.
- 차단점마다 증명: SM이 순정 설정 또는 세 preload를 모두 가진 trial을 받음(빠지거나 반쯤 된 설정 없음), autostart가 순정 BusyBox `sh -n` 통과, 순정 파일 바이트 동일, 숫자만으로 복구(메뉴 4 rc 0 → 순정 autostart(끝 개행만 허용)와 순정 부팅, `--recover-every`마다 메뉴 1 → 5 → 완전한 제품). 단계: 메뉴 1(설치)과 실행 중 제품의 메뉴 4(제거).
- 실행: `python3 tests/gates/g9_powerloss.py --candidate Z --stride 1`(전체, 차단점당 약 1분, 설치·제거 합계 수 시간) 또는 `--stride 10`(빠른 확인). `make gate-g9 GATE_G9_STRIDE=1`.
- 증명하지 않는 것: 한 명령 **안**에서의 차단(셸 리디렉션이 쓰던 파일이 반쯤 남는 경우, ARM 가드·해시 도구 내부), fsync 없이 최근 쓰기를 잃는 저장 장치, C 워커의 토큰·S 저장 쓰기(단위 시험 `test_g3`, `test_worker_beta g3_*`가 봄), 메뉴 6 중 차단.

### G10 — `g10_soak.sh` + `soak_worker.cpp` (soak)
- 방법: (1) 하나의 오래 사는 ARM(qemu-arm) 프로세스에서 실제 BETA 런타임 워커 스레드·저널 기록 스레드·모션 소켓·어댑터 POSITION/SEND를 제품 옵션(모드 5, persistent 로그 프로파일, 세션 관측 거절)으로 벽시계에 맞춰 돌립니다. `tests/runtime/test_worker_beta.cpp`의 작성된 OEM 끝점과 요청 판독기를 포함으로 재사용합니다. 36 km/h 직진, 12 s GPS fix(앵커는 10 s 필요) 뒤 5~29 s GPS 상실(BETA가 교체)과 복귀를 반복하고, 작은 trace 고리(256 KiB × 3)로 회전을 계속 일으킵니다. (2) 짧은 부팅 N회: 정확한 ARM `worker-beta-test` 시나리오(main budget nofix silence contradict fault no_anchor withdrawn_class cadence_gap nofix_rearm disable)를 각각 새 프로세스로.
- 증명: 첫 앵커 뒤 모든 터널에서 교체 송신(저널 지연 가드는 2026-12-06에 제거되어 더 보지 않습니다), trace 파일 3개 이하·각 파일 상한 이하, 힙 사용량(mallinfo)이 실행 25 % 시점 대비 끝에서 1 MiB 이하 증가, 단언 실패(중단) 없음, 짧은 부팅 모두 종료 0(77은 시간 단언 불확정으로 실패에 셈).
- 매일 `aa-dr/`에서 `make gate-soak-build`를 실행하면 고정 ARM 컴파일러로 `soak-worker`와 `worker-beta-test`를 릴리스와 같은 명령으로 링크합니다. 성공하면 `G10 build: linked soak-worker and worker-beta-test`를 출력하고 종료합니다.
- 실행: `sh tests/gates/g10_soak.sh --fast`(긴 실행 7분 + 12부팅, 약 10분: 연기 시험이지 게이트가 아님) 또는 기본(4 h + 100부팅, 약 5 h). `SOAK_SECONDS`, `SOAK_BOOTS`로 조정. `SOAK_HOST=1`은 개발용 네이티브 빌드이며 게이트 증거가 아닙니다.
- 증명하지 않는 것: 실제 CMU의 CPU·메모리·플래시 속도, 실제 AA/VBS 입력 시점, collector와 LDS, 차량 재부팅 사이의 trace 이어 쓰기(그 규칙은 `test_journal`이 봄). qemu RSS는 에뮬레이터 자신을 포함하므로 보고만 합니다.

### G11 — `g11_replay.sh` (비공개 재생 바이트 동일)
- 방법: 비공개 부팅 목록(`MX5DR_REPLAY_CHAIN`)의 모든 부팅을, 하나의 G3 저장소를 이어 가며, 후보 체크아웃의 `replay_beta`와 직전 릴리즈 커밋(기본 beta.17 `2a154eeb…`을 `git archive`로 작업 디렉터리에 풀어 빌드)의 `replay_beta`로 실험 기능을 끈 채(`--g3-garage off`, 공통 `--real-only --g3 on --g3-send on`; 바꾸려면 `G11_*_ARGS`) 재생하고, 부팅마다 report·csv·journal·g3·sends·payload·stdout·stderr를 비교합니다. payload는 `--payload-out`이 적는, 폰으로 나간 LOCATION 48바이트 전부입니다(2026-12-11 검토에서 추가: 다른 파일에는 보낸 바이트가 전부 들어 있지 않아, 좌표 한 바이트가 달라도 통과할 수 있었습니다; 직전 판이 이 옵션을 알아야 하며 v1.5.0부터 압니다). GPS 위치 이동(GPS lag shift, validation/GPS_LAG_SHIFT_2026-12-11.md)을 넣은 판부터 후보는 `--position-shift off`로 재생합니다(직전 판에는 그 기능이 없으므로, 끈 상태가 직전 판과 바이트까지 같다는 것이 이 게이트의 증명입니다; `release.conf`의 `G11_CAND_ARGS`, `tests/release_sh_test.py`가 고정). G3 저장 스레드 시각 필드(`lat_ms`, `start_ns`, `end_ns`)만 정규화합니다.
- 출력: `G11: X/N files identical`과 다른 파일 이름. 20개 부팅(위치 행 없는 6개는 stdout/stderr만)이면 N = 124입니다(14 × 8 + 6 × 2). `G11_COMPARE_ONLY=1`은 빌드와 재생 없이 작업 디렉터리에 이미 있는 양쪽 출력만 비교합니다: 매일 도는 재생 작업(`tests/release_daily.sh replay`)이 통과 뒤 후보 payload의 좌표 한 바이트를 바꾸고 이 비교가 그 파일 하나를 `DIFF`로 잡아 실패하는지 확인합니다(실패 대조).
- 판정: 각 부팅은 양쪽 모두 종료 코드 0이거나 "no position rows" 메시지의 2여야 합니다(양쪽이 똑같이 실패하는 것은 통과가 아님). 보고서 `.json`에서 후보에만 있는 키는 이름을 출력하고 비교에서 뺍니다(진단 필드는 릴리즈마다 늘어남). 빠진 키, 달라진 값, 그 밖의 파일 차이는 실패입니다.
- 증명하지 않는 것: 실험 기능을 켰을 때 허용 바이트만 바뀐다는 것(감사 G11의 후반; 기존 `g3_send_identity.py`와 단위 시험이 봄), persistent 기록의 원시 창 밖 구간(재생에서 `wheel_stale`), 차량에서의 화면 효과.

### G16 — `g16_rollback.py` (롤백 증명)
- 증명: 후보 메뉴 1·5·제품 부팅 뒤 숫자만으로 메뉴 4 → 5 → 다음 부팅에서 SM이 순정 sm.conf/sm_WCP.conf를 받고, 메뉴 2가 'stock this boot', autostart가 설치 전과 바이트 동일(끝 개행 하나만 허용), 소유 블록·persist 없음, 나머지 순정 파일 동일. 이어 직전 ZIP을 그 위에 다시 설치(메뉴 1·5·제품 부팅)하고 다시 제거.
- 실행: `make gate-g16 GATE_CANDIDATE=후보.zip`. 약 5분.
- 증명하지 않는 것: 소유자 차량에서의 롤백(감사 G16의 "소유자의 다음 주차 때 1회"), 메뉴 6 완전 삭제(메뉴 6 복제 시험이 봄).

## 한꺼번에

- `make gates-stock GATE_CANDIDATE=후보.zip`: G7 → G8 → G16 → G9.
- 릴리즈에서는 `tools/release/stock.sh`, `soak.sh`, `replay.sh`가 같은 스크립트를 부르고 결과를 `WORK/evidence/`에 남깁니다.
- 무거운 시험은 1분 부하가 4 이상이면 기다립니다(`REL_MAX_LOAD`, `G11_MAX_LOAD`). 다른 작업과 함께 돌릴 때 시간 계열 단언이 흔들릴 수 있으니 부하를 기록하십시오.
