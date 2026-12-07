# 펌웨어 VM 검증 (CMU TUNE)

옛 `PHASE1_KO.md`(마지막 판은 커밋 a42976b1)에서 2026-12-07에 옮겼습니다.

## 결과 (2026-11-01)

- 하네스: `vm/` (Docker 일회용 QEMU 7.2.22 sabrelite + CMU GPIO 패치, mazda-aa-dr `oem_system_emulation.py run`으로 원본 zImage 부팅)
- 원본 PID 1(`/sbin/init`) 부팅: 커널 모듈 적재 직후 하드웨어(`cmu_io` GPIO, LVDS, Vivante 컴포지터)를 기다리다 멈춤 → 전체 부팅 재현 불가
- 진단 PID 1 + 실제 서비스: `system_mazda_my14`(LVDS/오디오 필요)가 종료되어 그 뒤 그래프가 출발하지 못함 → 우리가 바꾼 부분까지 도달하지 못함
- **의존성 전용 fixture** (`vm/stubify.py`): 모든 서비스 실행 파일을 살아만 있는 스텁으로 바꾸고 이름·autorun·의존·affinity·retry·reset_board는 원본 유지. 외부 PID 서비스 5개는 가짜 PID로 채움. 원본 SM 바이너리로 그래프 해결만 검증.
  - 순정(차량) 설정: SM 시작 20초 안에 **RUNNING 109 / STOPPED 7**. STOPPED 7개는 원래 `autorun="no"`인 서비스(tranlogo, quicktranlogo, exitlogo, NNG, jcixm, jciXMDATA, jcixmad)와 정확히 일치 → fixture가 의도대로 동작
  - 1단계 설정: SM 시작 10초 안에 **RUNNING 95 / STOPPED 21**, 60초까지 유지. STOPPED 목록이 기대 목록(원래 autorun=no 7개 + 프로필의 14개)과 **정확히 일치**. 리디렉트·간선 제거로 영향받는 jciMMUI, stage_wifi, stage_vr, stage_gap2와 그 하위(jciEem, NMS_svc, natp, jciVUI) 모두 RUNNING.
  - t=40 스냅샷 1회는 `smctl` 조회가 8초 제한에 걸려 출력이 잘린 것으로, 앞뒤 스냅샷이 동일함.
  - **결론**: 1단계 설정에서 꺼진 서비스를 기다리다 멈추는 서비스는 없다는 정적 분석 결론을 원본 SM 바이너리로 확인함. 서비스 자체의 동작(하드웨어, D-Bus 상대 부재 시 행동)과 화면, 부팅 시간은 이 fixture의 판정 대상이 아님.
