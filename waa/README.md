# 무선 Android Auto (waa)

동글 없이 CMU 자신이 무선 Android Auto 헤드유닛 역할을 하게 합니다. 폰은 블루투스로 Wi-Fi 정보를 받아 CMU의 AP에 붙고, TCP로 순정 수신기(`aap_service`)에 연결합니다. 순정 jciAAPA는 유선 세션과 같은 상태 기계로 그 연결을 처리합니다. 대상은 NA 74.00.324A이며, AA DR 묶음의 무선 후보 설정(`aa-dr/packaging/common.sh`)으로 설치되고 통합 USB의 `WIRELESS AA` 항목에서 켜고 끕니다.

현재 릴리즈는 [v1.6.14](https://github.com/junoh-moon/mazda-cmu-tune/releases/tag/v1.6.14)입니다. 무선 AA는 켜 두면 매 시동 시작하며, 매 무선 시동에서 60 fps 사본(`aac60`)을 먼저 쓰고, 안 되면 30 fps 사본(`aac`), 둘 다 안 되면 순정 설정으로 시작합니다([CONTROL.md](shim/CONTROL.md)). 판마다 실차에서 확인한 것과 남은 것은 GitHub 릴리즈 노트에 적습니다.

## 구성요소

| 폴더 | 하는 일 | 문서 |
|---|---|---|
| [`wpp/`](wpp/) | 블루투스 RFCOMM 위의 WPP 핸드셰이크(헤드유닛 쪽). 폰에 AP의 Wi-Fi 정보를 알려 줍니다 | [README](wpp/README.md) |
| [`ap/`](ap/) | 순정 Wi-Fi 스택으로 AP를 올리고 내립니다 | [README](ap/README.md) |
| [`daemon/`](daemon/) | `waa-daemon`: 세션 조정자. AP·WPP·수신기 연결을 한 poll 루프로 묶고 기록을 남깁니다 | [README](daemon/README.md) |
| [`shim/`](shim/) | `libwaa-jciaapa.so`: jciAAPA 프리로드. TCP로 온 폰을 유선 세션처럼 처리하게 합니다 | [README](shim/README.md), [데몬 계약](shim/CONTROL.md) |
| [`aacfix/`](aacfix/) | `libwaa-aacfix.so`: `aap_service` 프리로드. AAC 미디어와 영상 전달을 순정 수신기에 맞춥니다 | [README](aacfix/README.md) |
| [`tools/`](tools/) | 데몬 기록 행을 읽는 보조 도구 | |
| [`tests/`](tests/) | 호스트·ARM(qemu)·BLM·e2e 게이트 | [시험 작성 안내](tests/README.md) |

## 시험

- `make test`: 호스트 시험. WPP(단위, 퍼즈, 벡터 대조, sanitizer, PTY e2e)와 데몬 계열(데몬, AP 가드, DHCP, 저장소, 오디오·영상 등, `daemon/Makefile.inc`).
- `make test-arm`: 고정 m3 툴체인으로 만든 ARM 바이너리를 순정 rootfs 위 qemu-arm에서 돌립니다.
- 릴리즈에서는 `./release.sh aadr`의 `stock` 단계가 `waa/tests`의 qemu 증명 셋을 함께 돌립니다([RELEASE_KO.md](../RELEASE_KO.md)).

## 관련 문서

- 통합 설치와 `WIRELESS AA` 항목: [UNIFIED_RELEASE_KO.md](../UNIFIED_RELEASE_KO.md), 사용 안내 [FIELD_PHASE1_KO.md](../FIELD_PHASE1_KO.md)
- AA DR과의 경계: [aa-dr/docs/INTEROP_KO.md](../aa-dr/docs/INTEROP_KO.md)
- 설계 근거와 역분석 기록은 공개 저장소에 없는 `private/research/` 아래에 있습니다.
