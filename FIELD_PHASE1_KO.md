# CMU TUNE 설치 안내 (USB 하나, 화면 버튼만)

대상: 2019 MX-5 ND2, Mazda Connect NA 74.00.324A.
CMU TUNE은 쓰지 않는 서비스(CD, DVD, TV, DAB, Sirius, Pandora, Stitcher, Aha)를 꺼서 화면과 Android Auto를 더 빨리 뜨게 합니다. 그 서비스들의 메뉴 항목도 숨기고, 화면 엔진의 캐시를 조금 늘립니다. v0.5.0부터 `Applications`에 계기판 `Meters`를 더합니다.

## 준비 (PC)

1. 릴리즈의 `cmutune-v*.zip`을 받아 `.sha256`과 대조하십시오.
2. ZIP 안의 **파일 전부**를 빈 FAT32 USB **최상위**에 복사하십시오. 폴더째 넣지 마십시오.
   - USB 최상위에 `cmutune` 폴더, `CMUTUNE.ID`, `$(`로 시작하는 긴 이름의 `.up` 파일이 바로 보여야 합니다.
   - mazda-aa-dr도 이 ZIP에 들어 있습니다. mazda-aa-dr용 USB를 따로 만들 필요가 없습니다.
   - Mac에서 복사하면 `._`로 시작하는 파일이 생깁니다. 두어도 됩니다.
3. 이 ZIP에는 순정 펌웨어에서 만든 파일이 들어 있습니다. 다른 사람과 공유하지 마십시오.

## 설치

주차하고 엔진을 켠 상태에서 하십시오. 끝날 때까지 시동 버튼은 누르지 마십시오.

1. USB를 꽂으십시오. 30초 안에 `CMU TUNE is not installed.` 창이 뜹니다.
2. 오른쪽 `INSTALL`을 누르십시오.
3. `Install CMU TUNE?` 창에서 오른쪽 `INSTALL`을 누르십시오.
   - 차의 mazda-aa-dr이 오래된 버전이면 이 창에 `MX5 AA DR is updated to … too.`가 함께 나옵니다. 같은 버튼으로 함께 업데이트됩니다.
4. `Installing CMU TUNE...`이 1분쯤 뜬 뒤 CMU가 스스로 재시작합니다. 묻지 않습니다.
5. 화면이 돌아오면 끝입니다. 1분쯤 화면을 그대로 두십시오.
   - 이것으로 정상 부팅이 확인됩니다.
   - USB가 꽂혀 있으면 `CMU TUNE … is installed.` 창이 다시 뜹니다. 그대로 두거나 아무 버튼이나 누르면 됩니다.
6. USB를 빼고 무선 AA 동글을 꽂아 Android Auto, 터치, Naver Map과 HUD를 확인하십시오.

## 업데이트와 다시 설치

이미 설치된 차에 USB를 꽂으면 첫 창에 설치된 버전이 나옵니다.
- **USB가 더 새 버전일 때**: `CMU TUNE 0.2.0 is installed. This USB has 0.3.0.` 창이 뜹니다.
  - 오른쪽 `UPDATE` → 확인 창 `UPDATE`를 누르면 업데이트하고 스스로 재시작합니다.
  - v0.1.x로 설치한 차는 `CMU TUNE (an earlier version) is installed.`로 나옵니다. 같은 방법으로 업데이트하면 됩니다.
- **같은 버전일 때**: 오른쪽 `REINSTALL`이 나옵니다. 무언가 이상할 때 다시 적용하는 용도입니다.
- **USB가 더 오래된 버전일 때**: 경고 문구와 함께 `REMOVE`만 나옵니다.

설치 직후처럼, 업데이트한 뒤 첫 부팅에서도 화면을 1분 그대로 두십시오.

## 제거

1. USB를 꽂으면 `CMU TUNE … is installed.` 창이 뜹니다.
2. `REMOVE`(가운데, USB가 오래된 버전이면 오른쪽)를 누르고, `Remove CMU TUNE?` 창에서 다시 `REMOVE`를 누르십시오.
3. `Removing CMU TUNE...` 뒤 CMU가 스스로 재시작합니다. 원래 파일로 돌아갑니다.

## MORE

첫 창의 왼쪽 `MORE`를 누르면 `BACK`, `CLOSE`, `TOOLS`가 나옵니다.
- `BACK`: 첫 창으로 돌아갑니다.
- `CLOSE`: 아무것도 하지 않고 창을 닫습니다. USB를 꽂아 둔 채 창만 없앨 때 씁니다.
- `TOOLS`: 아래 두 기능과 `BACK`(More로 돌아감)이 나옵니다.
  - `SAVE LOGS`: 기록을 USB의 `cmutune-logs` 폴더에 저장합니다. 부팅 후 3분 안에 누르면 이번 부팅의 기록이 완성될 때까지 남은 시간을 보여 주며 기다립니다.
  - `MX5 AA DR`: mazda-aa-dr 자체 화면(CHECK, SAVE LOGS, MORE)을 엽니다. 사용법은 USB의 `INSTALL_KO.md`를 보십시오. USB의 mazda-aa-dr이 차에 설치된 것보다 오래된 버전이면 먼저 경고합니다.

## 문제가 생겼을 때

- **화면이 아예 안 뜨거나, 떴다가 꺼지거나, 재시작이 반복될 때**: 손대지 마십시오.
  - 정상 부팅이 두 번 이어서 확인되지 않으면, 세 번째 부팅에서 원래 파일로 자동 복구됩니다.
  - 그 뒤 USB를 꽂으면 `CMU TUNE was removed automatically` 창이 한 번 뜹니다. 로그 저장과 mazda-aa-dr 재등록은 그 전에 이미 끝나 있습니다.
- **`The last install or removal did not finish.` 창이 뜰 때**: 오른쪽 `FIX`를 누르십시오. 원래 파일로 되돌리고 재시작합니다.
- **`Install did not finish. Nothing was changed.` 창이 뜰 때**: 아무것도 바뀌지 않은 상태입니다. `cmutune-touch-log.txt`를 보내 주십시오.
- **mazda-aa-dr 때문에 설치를 거부할 때**: 예를 들어 `MX5 AA DR stopped itself earlier.` 창입니다.
  - 오른쪽 `MX5 AA DR`을 눌러 mazda-aa-dr 화면에서 `MORE` → `REINSTALL`을 하십시오.
  - 그다음 CMU TUNE을 설치하십시오.
- **`Another tool changed the files CMU TUNE needs.` 창이 뜰 때**: 다른 도구가 같은 파일을 바꾼 상태라 아무것도 하지 않습니다. 터치 모드나 km/L 패치를 다시 설치한 경우입니다. 알려 주십시오.

## 계기판 (Meters, v0.5.0부터)

설치하면 `Applications` 목록 맨 아래에 `Meters`가 생깁니다. Android Auto나 Fuel Economy Monitor처럼 열면 됩니다.
- 화면은 4장입니다. 커맨더를 돌리면 넘어갑니다.
  - `DRIVE`: G 원(쏠리는 방향, 1.5초 꼬리, 방향별 최대값), 가속·브레이크 막대, 횡·종 G, 속도, 단수
  - `ENGINE`: 회전수 막대(7,000부터 주황, 7,500부터 빨강), 큰 단수, 가속 %, 브레이크 bar, 외기·흡기·냉각수 온도, 속도
  - `VITALS`: 냉각수 온도와 예열 단계(COLD, WARMING, OK, HOT), 흡기·외기 온도, 단수, 배터리 전압(12.0 V 미만 주황, 11.8 V 이하 빨강)
  - `QUIET`: 거의 검은 화면에 위쪽 회전수 띠와 작은 단수. 7,200 rpm부터 띠가 깜빡입니다.
- 커맨더를 누르면 `DRIVE`의 최대값을 지웁니다. `BACK`으로 나갑니다.
- 터치: 화면을 왼쪽·오른쪽으로 밀면 다음·이전 페이지, 아래 점을 누르면 그 페이지, 왼쪽 아래 `‹ BACK`을 누르면 나갑니다.
- 변속 알림: 회전수가 설정값을 넘으면 순정 터치음과 같은 "삑"이 한 번 납니다(음악을 끊지 않음). 설정값보다 300 rpm 아래로 내려가야 다시 울립니다. 순정 설정 Sound → Beep이 꺼져 있으면 울리지 않습니다.
  - ENGINE 회전수 막대의 ▼를 끌어 옮깁니다(2,000~7,500 rpm, 100 단위). ▼를 탭하거나 막대를 1초 누르면 설정 창(−/+, 노브로도 조정, BEEP, ALERT 켜기·끄기)이 뜹니다.
  - 노브를 1초 길게 누르면 어느 페이지에서든 beep이 켜지고 꺼집니다. 설정 창이 열려 있을 때 BACK은 창만 닫습니다. ▼가 속이 빈 모양이면 beep이 꺼진 상태입니다.
  - QUIET 화면의 깜빡임도 같은 값을 씁니다. 설정은 차에 저장됩니다.
- 다시 열면 마지막에 보던 화면이 나옵니다.
- 냉각수가 105 °C 이상이면 어느 화면이든 위쪽에 `COOLANT HOT` 띠가 뜹니다(102 °C 이하에서 꺼짐). 계기판 경고등을 대신하지 않습니다.
- 값을 믿을 수 없으면(엔진 정지, 신호 끊김) `--`로 보입니다.
- 알아 둘 한계
  - 데이터는 차가 CMU로 보내는 그대로 약 10 Hz입니다.
  - 횡 G는 속도×회전 각속도로 계산한 값이라 미끄러질 때는 실제와 다를 수 있습니다. 종 G는 속도 변화로 계산합니다.
  - 브레이크는 마스터 실린더 압력(bar)입니다. 순정 펌웨어의 환산식을 씁니다. 막대는 130 bar에서 꽉 찹니다(정차 중 힘껏 밟으면 약 124 bar, 서킷 급제동 약 80 bar).
  - 흡기 온도는 이 차에서 들어오지 않아 `--`일 수 있습니다. 외기 온도는 시동 뒤 약 1 km를 달린 뒤부터 보입니다.
  - 단수는 회전수와 속도의 비로 계산합니다. 클러치를 밟거나 중립이면 `-`입니다.
  - 전압은 순정 시스템이 약 1초마다 받는 값(0.25 V 단위)입니다. 시동을 거는 순간에는 잠깐 낮게 보입니다.
- 계기판의 초당 그리기 횟수와 학습값은 `SAVE LOGS`(MORE → TOOLS)의 `meters.txt`에 남습니다.

## 알아 둘 점

- 엔터테인먼트 메뉴에서 Aha, Stitcher, Pandora, SiriusXM, DAB, CD, DVD, TV 항목이 사라집니다. FM/AM, 블루투스, USB, Android Auto, AUX는 그대로입니다.
- 시동 때의 경고 창(`Distraction may cause accidents...`)이 3.5초를 기다리지 않고 바로 넘어갑니다.
  - 차의 메뉴 화면 파일이 다른 도구로 바뀌어 있으면 숨기기만 건너뜁니다. 나머지는 그대로 설치됩니다. 화면 캐시 설정 파일도 마찬가지입니다.
- 설치하면 부팅 기록(시간, 메모리)이 계속 쌓입니다. 정상 부팅 확인과 자동 복구에 쓰입니다. 부하는 부팅 후 몇 분 동안 1초마다 프로세스 목록을 읽는 정도입니다.
- 터치 모드나 km/L 패치를 다시 설치해야 할 때는 **먼저 CMU TUNE을 제거하십시오.**
- 기록을 보내 주실 때는 USB의 `cmutune-logs/` 폴더 전체와 `cmutune-touch-log.txt`를 주십시오.

## Android Auto 터치 모드(oem-aa-mod)와의 관계

- 터치 모드는 `sm.conf`의 `aap_service`, `jciAAPA`, `jcinavi` 세 서비스에 `LD_PRELOAD` 줄을 넣습니다. CMU TUNE은 이 세 서비스를 끄지 않고, 이 줄도 건드리지 않습니다.
- v0.4.0부터 CMU TUNE은 차의 파일을 **차에서 직접** 고칩니다. 그래서 터치 모드나 km/L 패치 때문에 `sm.conf`가 조금 다른 상태여도, 끌 서비스와 고칠 줄이 정확히 들어맞으면 그대로 설치됩니다. 들어맞지 않으면 아무것도 바꾸지 않습니다.
- 설치한 **뒤에** 다른 도구가 같은 파일을 바꾸면, CMU TUNE은 그 파일을 덮어쓰지 않으려고 손대지 않습니다. 위의 "먼저 CMU TUNE을 제거" 규칙이 그래서 필요합니다.
