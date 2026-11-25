# 다음 차량 기록이 답할 줄 (2026-11-25)

근거: `private/research/data-survey-20261124/NOTES.md` "Rows still missing (union)"의 AA DR 부분. 상태: 호스트 단위 시험, 차의 BusyBox 1.19.2(qemu)와 GCC 4.9.1 ARM 확인. 차량에서는 아직 돌지 않았습니다. 줄에는 AA DR 비공개 기록이 이미 가진 것 밖의 위치, 자격 정보, MAC, SSID가 없습니다.

| 줄 | 어디에 | 무엇을 정하려고 | 비용 |
|---|---|---|---|
| 가드 시간 | `guard/timing` (`startup_diagnostics.sh`의 `guard.timing.line_N`, 내보내기에 그대로) | 가드가 부팅 몇 초에 돌았고 서비스 관리자 앞에서 단계마다 얼마를 썼나(잠금, 무선 요청 확인, 입력 해시, 선택) | 부팅마다 `select` 한 번: 시각 읽기 5번(syscall), 임시 파일 + rename 하나, fsync 없음(약 1 ms) |
| G3 `m_pre` at t30 | `g3_first` t30 행의 `m_pre` | 30 s 행에서도 세션 전 바퀴 거리(세션·버스 승인 전 원시 거리, 승인 때 고정)를 보아 `moved_before_session` 거부를 판정 | 부팅마다 한 행에 약 14 바이트 |
| 프로세스 메모리 | `health` 행의 `"mem":[rss_kb,data_kb]`, 60 s마다(첫 행은 늘) (`src/runtime/proc_mem.h`) | jciAAPA의 RSS 증가(2026-11-24: 9.0 → 12.9 MB)가 계속되는지. `/proc/self/statm`은 jciAAPA 프로세스 전체이며 AA DR만의 값이 아님. `mallinfo`는 모든 arena 잠금을 잡으므로 쓰지 않음 | 60 s마다 40바이트 파일 하나 open/read/close, 할당 없음; 그 행에 약 20바이트(0.33 B/s) |
| 순정 음원·재개 줄 | SAVE LOGS: 내보내기의 `stock-resume.txt`; INSTALL: INSTALL 출력(터치 화면이 스틱에 남김) (`common.sh stock_resume_rows`) | 우리가 멈춘 때 순정이 가진 마지막 음원(`Current Audio Source is`, `Application name:`, `setLastModeStack`)과 AA 재개 정보(`FindConnectedDeviceSettings … lastVideo/lastAudio`, `SaveResumeInfo`, `No Resume`). 다음 시동이 FM으로 시작하는 보고의 판정용. 읽기만 함 | 멈출 때 한 번: 살아 있는 running log 마지막 1 MiB에 awk 한 번, 무선 정지 뒤 1 s 대기, 마지막 12줄; serial ID와 MAC은 지움 |
| 설치 기록 | `logs/install.log`(최대 4 KiB, 오래된 줄부터 지움; 내보내기에 그대로) | INSTALL 시동은 180 s 프로파일러 기록 전에 재시작함: 시작·끝 가동 시간, 번들 버전, 모드, 정책, 이전 버전, 무선 준비, G3 사슬 유지 여부, 휴대폰 블루투스 준비 | INSTALL마다 두 줄 |
| 손실마다 GPS−바퀴 속도·course−gyro | **넣지 않음** | — | 이 줄이 실릴 곳(`beta_controller.h`, `drive_record_log.h`, `log_profile.h`의 손실 첫 LOCATION)은 속도 덮어쓰기 작업(`wt-165s`, `validation/STALE_SPEED_2026-11-25.md`)이 바꾸는 파일이고 그 작업이 손실 첫 LOCATION 행(`loss_first`, `sc`)을 이미 남깁니다. 그 작업이 합쳐진 뒤 정합니다 |

CMU 쪽(Meters 첫 프레임·Back, 프로파일러 poll 간격, FuelPulse 시각)은 CMU 가지의 몫이라 여기서 하지 않았습니다.

## 기록 예산

저널(`trace.N.jsonl`)에 더해지는 것은 `health` 행의 `mem`(60 s마다 약 20바이트 = 0.33 B/s)과 t30 행의 `m_pre`(부팅마다 한 번)뿐입니다. 나머지는 저널 밖의 작은 파일입니다. `tests/journal/test_log_profile.py`의 조건(조용한 프로파일 `bytes_per_s − drive < 2048 × 0.97 = 1986.6 B/s`, 전체 `< 2048 + 166.7 B/s`)에 대한 측정값은 아래 "시험 결과"에 있습니다.

측정(`build/log_rate`, 이 변경 포함, 2026-11-25, `tests/journal/test_log_profile.py` 23건 통과): 기록 행(drive rows)을 뺀 조용한 프로파일 1시간 `drive` 1981.5 B/s, `stopgo` 2001.9 B/s, `long` 1808.9 B/s(시험 조건은 `drive`의 `bytes_per_s − drive < 1986.6`; 여유 5.1 B/s). 1시간 기록에 `mem`이 든 health 행 61개 × 약 20바이트 = 약 1.2 KB = 0.34 B/s. 기록 행 포함 `drive` 2071.7 B/s, 상한 2048 + 166.7 = 2214.7. `log_rate`의 health 행 `mem`은 하니스 프로세스 자신의 메모리라 같은 두 실행에서도 달라지므로, 이 시험의 바이트 비교는 그 필드를 빼고 비교합니다.

속도 덮어쓰기 작업(`STALE_SPEED_2026-11-25.md`)과 합친 1.6.5 통합 가지(2026-11-25, 같은 시험 23건 통과): 기록 행을 뺀 조용한 프로파일 `drive` 1985.1 B/s(한도 1986.6, 여유 1.5 B/s), `stopgo` 2005.5 B/s(한도 2048), `long` 1812.7 B/s(한도 1986.6); 기록 행 포함 `drive` 2085.8 B/s(상한 2214.7). 두 작업 각각의 측정(1981.5, 1982.5)보다 커졌지만 한도 안이라 줄인 필드는 없습니다(`mem` 주기, `sc`·`speed_check` 조건은 그대로).

## 시험 결과

- 가드 시간: `test_guard` 37, `test_guard_persistent` 45, `test_guard_bt` 10, `test_guard_waa` 52, `test_startup_diagnostics` 23 통과(f3b591c).
- G3 t30: `test_g3` 2069 검사 통과(19cda0f).
- 설치 기록·순정 재개 줄: 패키징 묶음과 `test_waa_install` 57건 통과(2363be8). 앞 단위의 커밋이 뒤처지게 한 `test_waa_install` 목록은 044e6b9에서 고침.
- 프로세스 메모리: `test_proc_mem`(호스트, ARM qemu), `test_journal`(health 행에 `mem`), `test_log_profile` 23건 통과.
