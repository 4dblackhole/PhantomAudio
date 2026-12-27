# 검증

## 시험

| 실행 파일(`bin/x64/<구성>/`) | 필요한 것 | 도는 곳 |
| --- | --- | --- |
| `PhantomAudio.Cpu.Tests.exe` | 없음 | 검증 스크립트, [CPU CI](../.github/workflows/cpu-tests.yml) |
| `PhantomAudio.Device.Tests.exe` | 기본 재생 장치 | 검증 스크립트 |

- 인자 없이 부르면 모두 돌고, 이름을 주면 그것만 돈다. `--list`는 이름을 보여 준다.
- 시험은 main 파일의 표에 한 줄로 더한다. 검증 스크립트가 `--list`로 목록을 얻으므로 따로 적을 곳이 없다.
- 공개 헤더와 lib는 `package`에서 가져간다. 내부 시험은 `Source`의 헤더도 include한다.

| 시험 | 보는 것 |
| --- | --- |
| Cpu `contract-failure` | 자식 프로세스가 전제를 어기면 무엇·어디·함수가 담긴 보고 뒤에 종료 코드 3, 정한 함수가 보고를 받음, 긴 보고는 잘림 |
| Cpu `device-sample-writer` | WASAPI 출력의 장치 소리 형식: 1·2·4·6채널, float·16·24·32비트, 반올림·넘침·NaN |
| Cpu `effects` | bus 효과를 믹서를 거쳐: 필터의 주파수별 크기(3개 rate), 잔향의 첫 반사·크기·길이·좌우, cutoff를 튀게 바꾸고 달고 떼고 bypass해도 클릭 없음, bypass와 뗀 뒤가 원본과 같은 샘플, 앞의 잔향을 잊음, 다른 bus에 번지지 않음, 한도·큐가 찼을 때, bus와 함께 끝남, rate가 바뀐 뒤, NaN 뒤 회복, 아무 순서로 2만 번, 두 스레드로 1초. 효과의 계산 시간을 출력 |
| Cpu `exclusive-output` | WASAPI 배제의 계산, 장치 없이: 형식을 묻는 순서, 여는 주기(기본·가장 짧은 것·정렬 뒤), 1~4096프레임의 주기가 6개 rate에서 같은 프레임 수로 돌아옴, 가짜 장치 5가지에서 멈춤 2,000번씩이 실제로 답 없이 지나간 주기와 같음, 버린 블록, 지연 |
| Cpu `mixer` | 믹서가 섞는 것을 샘플 단위로: clock으로 시작·끝, ramp, 일시정지, bus, fade point, pitch와 리샘플, 건너뛴 장치 시간. 한도(voice·bus·명령·fade point)를 넘으면 거절. 렌더링이 heap을 쓰지 않고, Client 스레드가 어디서 멈춰 있어도 기다리지 않음 |
| Cpu `mixer-stress` | voice를 모두 쓰고, 명령 큐를 채우고, 한 소리를 되도록 빨리 다시 시작. 블록 하나에 걸린 시간을 출력 |
| Cpu `clock-pace` | 장치 시계 맞추기, 장치 없이: `ClockPaceLoop`의 한도, 시계가 ±13·±100·±200 ppm 다른 장치 10분에서 끊김 없이 자리에 머묾(맞추지 않는 stream은 60 ms 벗어남), 고르지 않은 블록(2 ms까지 늦음), 맞추는 중에 덜 가져간 장치는 한 번 끊어 맞추고 배운 속도가 남음, 지연이 13.7 ms씩 60번 오가도(0·±100·±950 ppm, 켬·끔) 섞는 시각과 속도가 그대로, 한도를 넘는 시계(1100 ppm: 처음에 몇 번 끊고 그 뒤 자리가 따라감, 4000 ppm: 몇 번 뒤 그대로 둠)와 한도 바로 안의 시계(990 ppm: 맞춤), 제자리로 맞추기: ±1000 ppm까지 켜고 꺼도 블록마다 같음, ±1100·±1500·±3000 ppm에서 켜면 0.6 ms 안에 머물고 끄면 벌어짐, 옮기는 간격과 크기, 재생 중에 켜고 끄기, 장치 바꾸기, ±1500 ppm에서 지연이 1~13.7 ms씩 60번 오감, `PacedSource`(pace 1에서 그대로, 그 밖에서는 자리대로 읽음, 음높이별 크기, 건너뛴 frame을 한 번만 알림, 자리를 앞뒤로 옮겨도 튀지 않음, 할당 0), `SystemCore`를 ±100 ppm 가짜 장치에 10분: clock으로 예약한 소리가 처음 1분 0.45 ms 안, 그 뒤 0.05 ms 안에서 들림, 장치 시계가 없는 stream은 pace 1이고 sample이 그대로 |
| Cpu `outputs` | 장치 없는 출력: `AudioOutputPacer`, stream이 바뀌어도 같은 섞는 시각(`AudioStreamHandover`: 섞지 못한 만큼 건너뜀, 버퍼를 처음 채우는 만큼 덜 건너뛰거나 기다림, 장치의 지연은 셈하지 않음, 첫 블록의 건너뜀과 상쇄, 첫 블록의 어림을 0.25초 뒤 다시 맞춤, 작은 어긋남이 쌓이지 않음. 재생 중: 지연만 바뀌면 그대로, 섞지 못한 만큼만 건너뜀, 둘이 함께 40번 오가도 제자리, 주기만 바뀜, 늦게 깬 스레드와 성긴 타이머(블록 64·256·480, 40 ms 멈춤, 이어지는 stream 20개가 한 프레임 안)와 한 블록만 튄 것은 무시, 느린 어긋남(13·500 ppm)은 따라가고 맞추지 않음, 고르지 않은 장치는 그대로 두되 실제로 옮겨 가면 맞춤, 1초에 두 번 오가는 장치는 4번 뒤 그대로 둠, 1초에 두 번 오가는 지연은 맞추지 않음), Offline, NoSound, 출력 스레드가 믹서를 부름 |
| Cpu `pcm-window` | stream의 창: 원본과 같은 sample, 자리 따라가기, 끊긴 앞 소리, 모자란 구간 세기, 두 스레드가 부딪는 읽기 2초, 창 밖으로 건너뛴 뒤 채움 스레드의 차례 한 번이면 소리가 돌아옴(PC가 바빠도 같은 결과가 나오게 시간이 아니라 차례로 판단한다. 채움 스레드가 얼마나 자주 보는지만 8번의 중앙값 100 ms로 본다), 읽기의 heap 사용 0 |
| Cpu `public-header` | 공개 헤더가 혼자 컴파일되고 `Windows.h`를 끌어오지 않음, lib와 링크됨 |
| Cpu `shared-buffer-timeline` | WASAPI 공유 버퍼의 빈 길이와 지연: 가짜 오디오 엔진 6가지에서 멈춤 2,000번씩(대기·`Render`·쓰기 직전)이 실제 무음과 같음, 재생 중 주기 바뀜 |
| Cpu `streams` | 공개 헤더만으로, 흉내 낸 디코더로: 가장 빨리 섞어도 모든 sample이 원본과 같음, 2배속, 아무 자리로 다시 시작 300번, 기다리는 동안 바꾼 값, 두 번째 voice, 거절된 `Play`·`Restart`(이유 8가지, 재생 중·기다리는 중)가 아무것도 바꾸지 않음, 곡 밖의 frame을 묻지 않음, 실패(기다리는 중 포함), 여러 상태에서 놓기 200번(`release` 한 번, 부른 스레드에서), 실시간으로 자리 옮기기와 디코더가 멈출 때 |
| Cpu `system` | 공개 헤더만으로 Offline에서: stream 정보, 출력의 기본 블록(`DeviceBlock`)과 그대로 열리는 길이, 고른 장치 놓기(`NoDevice`), clock과 `ClockEpoch`, 메모리 PCM의 재생·시작 clock·다시 시작·끝, `release`가 마지막 voice 뒤 한 번, 거절(잘못된 PCM, voice 한도, 놓은 sound, 멈춘 System), bus의 mute·volume, 효과 달기·bypass·떼기, 블록 길이를 바꿔도 이어지는 clock, rate가 바뀔 때만 0으로 돌아가는 clock(voice는 끝나고 sound와 bus는 남음), 블록을 섞는 길(`Update`, 변경 명령 포함)이 힙에 아무것도 요청하지 않음 |
| Cpu `support` | 핸들의 이동과 닫힘, 2만 번 뒤 남은 핸들 없음, COM apartment의 짝 |
| Device `default-device` | COM과 기본 재생 장치가 있음. 소리는 나지 않음 |
| Device `device-clock` | 기본 장치에서 12초(소리 없음): 장치의 stream이 `ownClock`, pace가 한도 안, 1초마다 본 섞는 시각이 처음에서 1 ms 안. 장치 시계의 차이(ppm)와 맞추지 않았을 때 벌어졌을 길이를 출력. `device-clock <초>`로 더 길게 잰다(검증에는 들어가지 않는다) |
| Device `system` | 공개 헤더만으로 기본 장치에서(소리 없음): `Automatic`이 WASAPI로 열림, 장치 목록과 이름, clock과 지연, 기록의 `playing on` 줄 |
| Device `system-devices` | `SystemCore`를 조종하는 가짜 장치로(`PeriodicOutput`: 공유 장치처럼 한 주기마다 깨우고 가져간 만큼만 청함), 섞는 시각은 모두 1 ms 안: 기본 장치 따라가기, 고른 장치와 놓기, 출력의 기본 블록, NoSound가 대신함과 다시 열기, 실패한 변경의 되돌림, 혼자 쥔 장치, rate 유지, 빠른 연속 변경 240번, 느린 장치·늦은 첫 블록·재생 중 바뀐 지연과 덜 가져간 frame에도 같은 섞는 시각, 기다린 뒤 `ClockEpoch`. 이어서 기본 장치에서 작은 사인파로 블록 길이·장치·NoSound 변경과 다른 프로그램의 128프레임 stream: 섞는 시각이 1 ms 안(약 1분) 배제(가짜 장치): 쥐고 놓고 다시 쥠, 쥐지 못하면 공유가 대신하고 스스로 다시 쥐지 않음, 잃은 뒤 요청할 때까지 공유, NoSound까지 가는 사슬, 놓고 쥐기 60번. 고른 장치로 시작(공유·배제): 그 장치만 한 번 열림, 쥐지 못하면 그 장치에서 공유, 목록에 없는 자리와 열리지 않는 장치의 거절, 시작 40번 |
| Device `wasapi-output` | `WasapiSharedOutput`을 기본 장치에서(작은 사인파 소리가 남): 장치 목록, 버퍼 둘과 44.1 kHz 변환마다 스레드를 170 ms씩 8번 멈춰(스레드 정지·`Render` 안) `skippedFrames`가 멈춘 길이에서 버퍼를 뺀 값, 멈춘 뒤 소리가 나는 시각이 source의 clock과 1.5 ms 안(재는 동안 다른 프로그램이 Windows의 오디오 주기를 바꾸면 처음부터 다시 잼, 5번까지), 지연, 스레드의 MMCSS 등록, `Render` 길의 할당 0(Debug), `Stop` 뒤 `Render` 없음, 없는 장치의 이유, 다시 시작 20번, 열고 닫기 100번에 핸들 수 |

## 실제 장치를 혼자 쥐는 시험

```powershell
bin/x64/Release/PhantomAudio.Device.Tests.exe exclusive-device hold-the-device [장치 번호]
```

- 재생 장치를 WASAPI 배제로 연다(번호가 없으면 기본 장치, 번호는 출력하는 목록의 자리). **도는 동안 그 장치에서 다른 프로그램의 소리가 나지 않는다.** 사용자가 때를 정한 뒤에만 돌린다.
- 목록(`--list`)에 없고 인자 없이 돌릴 때도 돌지 않는다. `VerifyAudio.ps1`은 돌리지 않는다.
- 배제에서는 Windows의 프로그램 음량이 듣지 않으므로 소리를 스스로 작게 낸다(−40 dB의 440 Hz).
- 약 20초: 쥐기(장치의 기본 블록) → 가장 짧은 블록 → 놓기 → 다시 쥐기 → 10초 재생 → 공유로. 연 형식의 rate·블록·지연과 기록을 출력한다.
  쥐지 못하면 이유를 출력하고 끝난다.

## 병합 전 검증

```powershell
powershell -NoProfile -ExecutionPolicy Bypass -File Scripts/Verify/VerifyAudio.ps1
```

| 단계 | 내용 |
| --- | --- |
| 빌드 | Debug·Release·QA를 Code Analysis와 함께 다시 빌드(`-Target Build`면 증분). 오류·경고 줄이 하나라도 있으면 실패 |
| 공개 헤더, 묶음 | `CheckPublicHeader.ps1`, 구성마다 lib |
| CPU 시험 | 세 구성 |
| 장치 시험 | 세 구성, 시험마다 별도 프로세스 |
| 스타일 | `check_style.py --self-test`, `check_style.py` |

- **공유 잠금**: 처음부터 끝까지 Engine 잠금을 쥔다. PhantomCore와 게임의 검증 스크립트와 같은 잠금이라 장치 시험이 겹치지 않는다.
  잠금 폴더는 `PHANTOMCORE_VERIFY_LOCKS`, 없으면 저장소 주 체크아웃들을 담은 폴더의 `verify-locks`다.
- **음량**: 이 저장소 아래 exe의 앱별 볼륨만 10%로 줄인다.
- **CPU**: 논리 코어 절반, 낮은 우선순위. `-FullCpu`는 사용자가 PC를 비워 둔 때만 쓴다.
- **사용자 프로그램**: 바탕화면 `youmu-demo`나 EternalReturn이 떠 있으면 잠금 전과 장치 시험마다 끝날 때까지 기다린다.
- **빌드 재시도**: 손상된 중간 파일로 실패하면 그 구성의 중간 파일을 지우고 한 번만 다시 빌드한다.
- 시험이 stderr에 쓰거나 실패해도 끝까지 돌고, 결과 표(`build/verify/summary.txt`)에 적는다. 하나라도 실패하면 종료 코드 1이다.
