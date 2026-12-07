# 차에서 도는 부분: 설치, 측정, 부팅 경로 (CMU TUNE)

옛 `PHASE1_KO.md`(마지막 판은 커밋 a42976b1)에서 2026-12-07에 옮겼습니다. 항목별 수정은 [patches/README.md](../patches/README.md), Wi-Fi 선택기는 [radio/README.md](radio/README.md)에 있습니다.

## 측정과 실차 적용 (v0.1.2 실차 설치 확인, 2026-11-01)

실차 절차: [INSTALL_KO.md](../INSTALL_KO.md). 차에서는 USB를 꽂고 화면 버튼만 씁니다(`car/touch.sh`).
- 호스트 fixture: 메뉴 엔진 100/100(busybox 99, 동시 수정 시험 1건은 sync 내장이라 생략), 터치 75/75(busybox 74, sleep 대역 시험 1건 생략), 화면 JS 패치 15/15, 릴리즈 빌드 21/21.
- **첫 실차 실행 (v0.1.2, 2026-11-01)**: 설치, mazda-aa-dr 재설치, 재시작, 화면 확인까지 모두 성공했습니다.
  - 다음 부팅에서 SM이 mazda-aa-dr의 trial 설정으로 떴고, 수집기도 실행됐습니다.
  - 부팅 1회씩 비교(참고용, SM 이벤트 기준): MMUI STARTED 25.0 → 23.0 s, aap_service 시작 40.9 → 38.5 s, 3분 시점 MemFree 145 → 246 MB, 태스크 1550 → 1334, 1분 부하 10.1 → 6.8.
  - 정정(2026-11-02): 처음 적었던 "aap_service 59.5 → 47.8 s"는 프로파일러 milestone 값이었습니다. 프로파일러의 `ps` 폴링이 부하 때문에 약 22초부터 25초가량 멈춰서, MMUI 이후 milestone이 한 시점(47.7~48.0 s, 순정 59.4~59.7 s)에 몰려 찍혔습니다. 실제 시작 시각은 `/tmp/smevents.txt`(SM 이벤트)를 봐야 합니다. 아래 "부팅 핵심 경로" 참고.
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
- **쓰임**: Android Auto 연결에서 차와 동글 중 어느 쪽이 병목인지(아래 "부팅 핵심 경로"의 블루투스 사슬 건, `private/research/tuning-bt-chain-20261114`), 플러그인 목록 스캔이 Android Auto 시작과 겹치는지(`private/research/tuning-gst-registry-20261114`), 코어 배치를 부팅마다 판단합니다. 두 건 모두 이번에는 변경을 넣지 않았습니다(저장된 1단계 부팅에서 기대 이득이 평균 1초 미만).
- **차에서 볼 것**: `self_cpu` 실제 값, running 로그 읽기의 비용(추정 0.5~1초), `clock_minus_uptime`이 약 0인지.

### 우리 프로그램의 코어와 우선순위 (2026-11-25, 1.6.5)

- **이전**: `stage_1.sh`가 코어 0에 묶인 순정 서비스 안에서 `nice -n 19`로 `boot.sh`를 띄우고, `boot.sh`가 Meters 데몬을 `nice -n 5`로 띄웠습니다. BusyBox `nice`는 더하므로 데몬도 19(최대)였고(차의 BusyBox 1.19.2를 qemu로 돌려 확인: 19 + 5 → 19, 코어 0), 기록기와 함께 부팅 내내 거의 꽉 찬 코어 0(11~67초 1.5 % 유휴; 코어 1은 38 % 유휴 + 11 % iowait, 2026-11-24 73번 시동)에 있었습니다.
- **이제**: `boot.sh`가 확인·복구 뒤 자기 자신을 `taskset -p 0x02`로 코어 1에 옮깁니다(데몬과 기록기가 물려받음; 실패하면 그대로). 기록기는 nice 19 그대로, 데몬은 시작할 때 스스로 우선순위를 보통(0)으로 되돌립니다(차에서는 root). `stage_1.sh`(설치 레시피)는 바꾸지 않았습니다: 이미 설치된 차는 프로파일러 항목이 켜져 있으면 업데이트 때 그 레시피를 다시 쓰지 않으므로, 바꾸면 새 설치에만 닿습니다. `boot.sh`와 데몬은 설치·업데이트마다 복사됩니다.
- **새 줄**: 데몬의 `start …` 줄 끝 `nice= cpu= cpus=`(우선순위, 마지막으로 돈 코어, 허용 코어). 부팅 기록의 `profiler_sched nice= cpu= cpus=`. 60초 읽기의 `ticks_mid_at=`와 `ticks_mid <pid> <comm> <utime> <stime>`(프로세스마다 그때까지의 CPU: 부팅 중 코어 0을 누가 썼는지), 스냅숏의 `--- interrupts`(`/proc/interrupts`, 코어별 열)와 `--- smp_affinity irq mask`.
- **터치 화면**(`car/touch.sh`): 순정 업데이트 스캐너가 코어 0에서 띄우므로 시작할 때 두 코어(`taskset -p 0x03`)로 넓힙니다(코어 1만이 아니라 둘: 화면을 그리는 브라우저와 Android Auto가 코어 1에 있고, 사람이 기다리는 일이라 비는 코어로 커널이 옮기게 둠). 터치 기록의 `touch: env … cpus=`.
- **차에서 볼 것**: `start` 줄의 `nice=0 cpu=1 cpus=1`, `profiler_sched … cpus=1`, 첫 Meters 열기(`first_frame ms=`)와 기록기 폴링 간격.

## 부팅 핵심 경로 (2026-11-02, v0.1.2 실차 부팅 기록 2회)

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

## 통합 설치기 (`touch.sh`)

옛 `UNIFIED_RELEASE_KO.md`(마지막 판은 커밋 a42976b1) 5·5a·6절에서 2026-12-07에 옮겼습니다.

### 차에서 INSTALL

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

그 밖의 두 갈래(지금 `car/touch.sh` 기준):
- 이미 설치된 알려진 이전 판 AA 터치는 `LD_PRELOAD` 줄이 있어도 라이브러리만 바꾸는 UPDATE를 받습니다. 이 단계는 4단계(aa-dr) 뒤에 돌아, 앞 단계가 실패하면 되돌릴 것이 없습니다.
- USB에 무선 AA가 들어 있고 첫 화면의 `WIRELESS AA` 줄이 ADD면 INSTALL이 4단계에서 무선 AA를 켭니다(aa-dr 설치가 켜거나, aa-dr을 그대로 둘 때 TURN ON 한 번). CHECK면 터치 설치기가 따로 TURN ON을 하지 않습니다(같은 INSTALL에서 aa-dr이 갱신되며 무선 준비를 마치면 aa-dr 쪽에서 켜질 수 있습니다). 소유자가 꺼 둔 경우에는 끈 채로 둡니다.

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

### 화면 (2026-11-05 확정)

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
| REMOVE 마무리 (재시작 뒤 자동) | `Removal finished.`와 부분별 한 줄(`nothing left on the car` / `is installed: files stay`). 지우지 못한 부분이 있으면 `files NOT deleted`와 `Try TOOLS, REMOVE again after a restart.` USB에 기록을 쓸 수 없었으면 `kept, logs not saved`와 `It finishes when this USB is in again and can be written.`(USB의 표식이 남아 다음 진입에서 저절로 마침, 재시작 불필요. 표식 없이 남은 파일만 지우던 경우는 `TOOLS, REMOVE again finishes it once the USB can be written.`이고 다시 REMOVE를 눌러야 함). 다른 부분이 `files NOT deleted`여도 원인이 USB면 재시작을 권하지 않습니다. 저장 실패가 USB 탓으로 확인되지 않으면(AA DR 내보내기 실패 등) `Saving the logs failed; it tries again when this USB is in again.` AA DR 파일은 지웠지만 trial 6의 완료 보고가 없으면 `AA DR: deleted; the final report is missing. Checked next time.`을 보여 주고 USB 표식을 남겨 다음 진입에서 trial 6으로 다시 확인합니다. | `CLOSE` / `OK` |
| SAVE LOGS 결과 | 폴더와 부분별 결과를 표시합니다. 이번 부팅의 미완성 RAM 사본을 확인했으면 `CMU TUNE  partial`입니다. AA DR 정지 확인 여부를 구분하며, 무선 자료가 불완전하면 다시 저장하라고 안내합니다. | AA DR 실행 시 보통 `LATER` / `RESTART`, 건너뜀이나 무선 확인 실패는 결과 안내 |
| 자동 복구 알림 | `CMU TUNE removed itself (screen did not start twice); logs on the USB.` 기록을 USB에 옮기지 못했으면 `...; logs stay on car.`이고, 닫으면 첫 화면으로 이어짐(adv14 D05) | `CLOSE` / `OK` |
| 마지막 단계 미완료 (루트가 쓰기 가능으로 남음) | `One last step did not finish.` `Restart the CMU now to finish it?` (시동을 껐다 켜도 CMU는 재시작하지 않음) | `LATER` / `RESTART` |

- INSTALL 전에 따로 확인 창을 두지 않습니다. 첫 화면 A가 할 일을 이미 보여 줍니다.
- aa-dr 자체 메뉴(CHECK, 고급 스위치)로 가는 버튼은 두지 않습니다. 상태는 첫 화면이, 로그는 SAVE LOGS가 맡습니다.
- REINSTALL은 같은 판이어도 cmu-tune과 aa-dr을 다시 설치합니다.

### SAVE LOGS

- 버튼 하나로 CMU TUNE(menu 5)과 설치되어 있고 USB에도 있는 AA DR(trial 3)을 차례로 저장합니다. USB의 `logs-b<부팅번호 4자리 이상>-<부팅 ID 앞 8자>[-N]/` 아래에 성공한 항목의 `cmu-tune/`, `aa-dr/`가 생깁니다.
- 각자의 "검증한 뒤에만 지우기" 규칙은 그대로 둡니다.
- AA DR 마무리 성공은 이번 부팅의 AA DR을 일시 정지하며 무선도 이 부팅 동안 멈춥니다. 정지 여부가 불확실하면 따로 알립니다. 완전한 무선 저장은 재시작을 물으며, 불완전하면 저장을 다시 요청합니다. AA DR을 건너뛰면 결과만 보여 줍니다.
