# 셸 숫자 메뉴 참고

차주가 쓰는 길은 통합 USB의 터치 화면입니다([설치기 설명](../../car/README.md)). 이 문서는 터치 대화창이 뜨지 않을 때 쓰는 셸 경로, 곧 USB 최상위의 `trial` 숫자 메뉴의 참고서입니다. 설치 절차 자체는 단독 ZIP에 든 한 장짜리 안내([USB_START_KO.md](../packaging/USB_START_KO.md), ZIP 안의 `SHELL_INSTALL_KO.md`)에 있습니다. `packaging/SHELL_START_KO.md`는 셸 전용 SHADOW 묶음의 안내이므로 BETA에는 쓰지 않습니다. 단독 AA DR USB의 터치 버튼은 이 메뉴를 그대로 부릅니다(`CHECK` = `2`, `SAVE LOGS` = `3`, `REMOVE` = `4`, `DELETE FILES` = `6`, `6`). 통합 USB의 `REMOVE`는 CMU TUNE도 되돌린 뒤 메뉴 4를 부르므로, 셸의 `4` → `5` → `2`는 AA DR과 함께 든 무선 AA만 끄고 CMU TUNE은 그대로 둡니다.

모든 조작은 주차 중에 합니다. 메뉴를 여는 줄은 `sh /tmp/mnt/sda1/trial`이고, USB가 `sdb1`로 잡히는 차에서는 `sda1`의 `a`만 `b`로 바꿉니다. 확실하지 않으면 AA DR을 **순정으로 되돌리기**(`4` → `5` → `2`가 `STOCK`)가 언제나 안전한 답입니다.

## 메뉴 2 — 점검

화면은 바뀌지 않고 USB에 `startup-result.txt`가 저장됩니다. 아무것도 바꾸지 않으므로 몇 번 눌러도 됩니다. `---- GO / NO-GO ----` 아래 줄은 `ok`(충족), `NO`(불충족), `wait`(아직 시작 중)로 시작하고, 판단은 마지막 줄로 합니다.

| 마지막 줄 | 뜻 | 할 일 |
| --- | --- | --- |
| `GO` | 제품이 이 부팅에서 켜져 정상입니다 | 없음. `0`으로 나갑니다 |
| `WAIT 60 s, then run 2 again` | 아직 시작 중입니다 | 60초 뒤 `2`를 다시 |
| `NO-GO` | `NO` 줄이 있습니다 | 아래 표에서 `NO` 줄을 찾습니다 |
| `NO-GO: tripped, stock runs, BETA off.` (다음 줄 `Find the cause, then run menu 1 again.`) | 자동 차단으로 매 부팅 순정만 실행합니다 | 아래 "자동 차단" |
| `WAIT choose 5, then run 2 again` + `reboot pending` | 제거(`4`) 직후, 이번 부팅에는 제품이 아직 메모리에 있습니다(새 교체는 이미 멈춤) | `5` 뒤 다시 `2` |
| `STOCK` | 제거된 상태입니다 | 제거 뒤라면 정상. 다시 켜려면 `1` → `5` → `2` |

| `NO` 줄 | 뜻 | 할 일 |
| --- | --- | --- |
| `NO   BOOT  installed; choose 5` | 설치는 됐고 아직 재부팅 전입니다 | `5` |
| `NO   BOOT  stock this boot (...)` | 가드가 이 부팅은 순정을 골랐습니다. 괄호가 이유입니다 | 다음 시동에도 같으면 `1` → `5` → `2` |
| `NO   MODE  ...` | 설치된 모드가 BETA가 아닙니다 | `1` → `5` → `2` |
| `NO   STOP  ...` | 제품이 스스로 꺼짐 표식을 남겼습니다 | `3`으로 로그를 저장한 뒤 `1` → `5` → `2` |

**BETA 줄(주행 기록).** 마지막 줄 위에 `BETA:` 또는 `BETA so far`로 시작하는 줄이 있습니다. 주행 결과는 이 줄로만 읽습니다. 이 줄은 CMU에 남은 기록 중 마지막 부팅 하나만 세므로, 여러 부팅에 걸친 주행 전체는 메뉴 3이 USB에 저장한 기록으로 확인합니다. **주행 뒤의 `GO`는 이번 부팅에 제품이 시작됐다는 뜻일 뿐 주행 결과가 아닙니다.**

- `engaged N times`: BETA가 `ENGAGED`로 들어간 횟수. 한 터널 안에서 멈췄다 다시 이어지면 두 번 셀 수 있으므로 지하·터널 진입 횟수와 대략 비슷하면 됩니다. 예산은 마지막으로 받아들인 기준점부터 흐르므로 느린 주차장 진입에서는 0이 나올 수 있습니다.
- `BETA so far`: 기록이 아직 도는 동안의 중간 수입니다. 기록이 끝났거나 이전 부팅이면 `BETA:`로 시작합니다.
- `replaced M sends (rc!=0: R)`: 위치까지 바꿔 보낸 LOCATION 수(GPS 끊김 구간, 1초에 대략 1건)와 그중 송신 반환값이 0이 아닌 수. R은 0이 기대값입니다.
- `speed overlay sends S (rc!=0: Z)`: fix가 없는 NO_FIX(utc 0) 구간에서 바퀴 속도를 덮어 보낸 수(choice 4, 지하 출구 방위가 함께 실릴 수 있음)와 그중 반환값이 0이 아닌 수. Z는 0이 기대값입니다. 낡은 속도 교정(choice 7), GPS 상실 직후 속도(choice 8)와 GPS 위치를 지금 차가 있는 곳으로 옮긴 송신(choice 9)은 이 줄에 들어가지 않습니다.
- `hold K`: 바꾼 송신이 실패해 BETA가 물러난 횟수. 0이 기대값입니다.
- `last state`: 마지막으로 기록된 상태와 이유. 지상에서 확인하면 보통 `ARMED (gps_returned)`이고, `NO_FIX`나 `SPEED_ENGAGED`이면 마지막 기록 때 fix가 없었던 것입니다.
- `scope previous_boot`: 앞의 숫자가 이미 끝난 부팅(시동을 껐거나 CMU가 재부팅됨)의 기록이라는 표지입니다.

기능 줄(판정 조건 아님): `EXP ON: 12 garage`는 지하 출구 방위 이월이 켜짐(기본값), `EXP none (12 off)`는 꺼짐(메뉴 8로 방위 기록을 끈 경우에도 12와 상관없이 이렇게 나옴), `CAP 25 m tunnel cap OFF (menu 10)`은 터널 25 m 상한을 끈 상태(이전 40 m 동작)입니다. 메뉴 `7`, `8`, `10`, `12`의 설정은 다음 부팅에 적용되지만, 메뉴 2의 표식은 디스크를 읽으므로 재시작 전에도 새 설정이 보일 수 있습니다.

## 메뉴 3 — 로그 저장, 그다음 5

`3`은 로그를 안전하게 닫으려고 **그 부팅 동안** 제품을 멈춥니다. 끝나면 메뉴를 다시 열고 `5`(CMU 재부팅)를 누르십시오. 제품은 다음 Linux 부팅에서 다시 켜지는데, 시동 OFF/ON은 Linux 재부팅을 보장하지 않습니다(2026-10-11 회수 뒤 지하주차장 운행이 순정으로만 동작한 사례). 그러니 `5` 뒤 메뉴 `2`에서 새 부팅의 `GO`를 확인하고 주행하십시오.

- 빈 공간 100 MB 이상인 같은 USB를 씁니다. MB당 약 9초 걸리며, 메뉴가 닫힐 때까지 USB를 빼지 않습니다.
- `Result saved:`는 `trial-result.txt`를 썼다는 뜻일 뿐 내보내기 성공이 아닙니다. 그 파일의 `export_exit=0`이 성공이고, `finish_exit=0`은 기록이 멈췄다는 뜻입니다. `export_exit`가 0이 아니면 USB 공간과 연결을 확인하고 `3`을 다시 합니다. 이때는 아무것도 지우지 않았으므로 로그는 CMU에 남아 있습니다.
- USB에는 `mx5dr-logs-<날짜시각>-<번호>.tar.gz`(압축을 못 쓰는 CMU에서는 `.tar`)와 결과 요약 `trial-result.txt`가 생깁니다. CMU 시계는 1970년 근처라 파일 이름의 날짜는 실제 날짜가 아닙니다.
- 저장한 기록은 CMU에서 지웁니다(v1.0.5부터). 이번 부팅의 기록이 멈췄고, USB 파일을 다시 읽은 해시가 맞고, 지울 파일마다 같은 크기로 묶음에 들어 있을 때만 지웁니다(`prune=done`). **지운 뒤에는 USB의 tar가 유일한 사본입니다.**
  - 기록 정지나 내보내기가 끝나지 않았으면 `prune=skipped`이고 기록은 CMU에 남습니다.
  - 조건이 하나라도 어긋나면 `prune_exit`가 0이 아니고 그 이유가 나오며 아무것도 지우지 않습니다(예: `Archive checksum does not match; nothing deleted`).
  - 지울 기록이 없으면 `prune=nothing_to_delete`입니다.
  - 지우던 중 실패하면 `Deleted N of M exported journals, then failed at ...; the rest stay`입니다. 이미 지운 N개는 USB 묶음에서 확인된 것이고 나머지는 CMU에 남습니다.
- CMU의 기록 한도: 평문 trace 16 MiB × 3, 압축 trace 40 MiB, 압축 GPS 4 MiB, RAW 64 MiB. 넘으면 오래된 것부터 지워집니다.
- tar에는 정밀한 위치 이력과 주행 시각이 들어 있습니다. 공개된 곳에 올리지 마십시오.

## 메뉴 4, 6 — 되돌리기와 완전 삭제

- **순정으로 되돌리기: `4` → `5` → `2`(`STOCK`).** `4`는 시작 스크립트에서 이 묶음의 블록 두 개를 빼고 매 부팅 켜기 설정과 메뉴 7~12의 표식을 지웁니다. 로그·백업·프로그램 파일은 남깁니다. `4`만 하고 `5`를 안 하면 그 부팅 동안은 제품이 아직 떠 있습니다.
- **흔적까지 지우기: `STOCK`을 확인한 뒤 `6`, 확인으로 `6`.** 무선 상태(`/data_persist/waa`)가 남아 있으면 같은 USB에 검증된 무선 로그 묶음이 있어야 지웁니다. 거부되면 먼저 `3`으로 로그를 저장하고(`trial-result.txt`의 `wireless_export=verified`) 다시 `6`, `6`을 합니다. USB에 남는 `purge-result.txt`의 `result=finished`가 끝났다는 표시입니다. `Package directory absent`만으로는 무선 부품·설치 잠금·다른 남은 파일까지 지워졌는지 알 수 없습니다. `Refused, nothing deleted: ... run 4, then 5, first`이면 아무것도 지워지지 않았으니 `4` → `5` 뒤 다시 합니다.
- **다시 켜기: `1` → `5` → `2`(`GO`).** 지하 출구 방위 이월(12)은 다시 켜짐으로 시작합니다.

## 문제가 생겼을 때

| 증상 | 할 일 |
| --- | --- |
| AA가 자꾸 끊기거나 지도가 멈추거나 터치·HUD·km/L가 이상함 | (로그가 필요하면 `3`) → `4` → `5` → `2`가 `STOCK` |
| CMU가 운행 중 스스로 재부팅됨 | 다음 주차 때 `2`. `NO-GO: tripped`면 이미 순정입니다 |
| `1`이 `Install lock present` 또는 `Incomplete transaction`으로 멈춤, 설치 중 전원이 꺼짐 | `4` → `1` → `5` → `2`. `4`가 `Removed an install lock left by an interrupted run.`을 보이면 정상 회수입니다 |
| `4` 끝에 `Recovered an interrupted run: choose 5, or 1 to install again.` | `5`(순정) 또는 `1` → `5` → `2`(다시 설치) |

**자동 차단(`NO-GO: tripped, stock runs, BETA off.`, 다음 줄 `Find the cause, then run menu 1 again.`).** 가드는 매 부팅 직전 부팅을 평가해, CMU 리셋으로 끝난 제품 부팅이 **두 번 연달아** 나오면(`PERSIST tripped (reset_reports)`) 다음 부팅부터 순정만 실행합니다. 리셋 없는 부팅이 사이에 있으면 0으로 돌아갑니다. 무선 AA로 시작한 부팅의 리셋(`failed_wireless`)은 세지도 0으로 되돌리지도 않으므로, 그런 부팅을 사이에 둔 두 리셋도 연달아로 칩니다. 무선 AA는 다음 부팅에도 켜집니다. 제품이 후크 복구에 실패해 다음 시작을 막는 표식을 남기면 리셋 횟수와 상관없이 `tripped (runtime_disabled)`가 됩니다. 이전 빌드가 남긴 차단(`tripped (probation)`, `(unconfirmed)`, `(reset_reports_repeated)`, `(boot_loop)`, `(runtime_disabled)`)도 `1`로 다시 켜면 풀립니다. 가드는 리셋 없이 생기는 이상(AA 끊김, 지도 멈춤)을 보지 못하므로 그런 증상은 직접 `4`를 하십시오.

## 하지 말 것

- 운전 중에 메뉴를 쓰지 않습니다.
- `mx5dr.conf` 같은 설정 파일을 손으로 고치지 않습니다(가드가 제품 전체를 거절합니다).
- 오래된 ZIP을 다시 쓰지 않습니다. beta.17 이하 ZIP의 `1`은 실험 기능을 저절로 켜고, v1.0.0~v1.0.7 ZIP의 `1`은 12를 꺼짐으로 만듭니다.
