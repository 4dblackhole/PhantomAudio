# System

프로그램이 쓰는 전부다. 공개 헤더 `include/PhantomAudio.h`의 `System`이 출력·믹서·sound·voice·bus·효과를 소유하고, 밖에는 값과 id만 나간다.
안쪽(`Source/System`)의 `SystemCore`가 일을 하고 `System`(`Source/Api`)은 표준 라이브러리 타입을 평범한 값으로 바꾸는 얇은 층이다.
섞는 일은 [믹서](Mixer.md), 장치로 내는 일은 [출력](Output.md)에 있다. 결정은 [AUD-06](Decisions.md)이다.

## 경계

| 무엇 | 넘어가는 모양 |
| --- | --- |
| 실패 | `Result{failure}`, `Made<Id>{id, failure}`. `failure`가 null이면 성공이고, 글은 같은 `System`의 다음 호출까지 산다 |
| sound·voice·bus·효과 | `SoundId`·`VoiceId`·`BusId`·`EffectId`(slot과 generation). 대상이 사라진 id는 아무것도 가리키지 않는다. 기본값 `BusId`는 master bus다 |
| 장치 이름 | `DeviceInfo::name`(UTF-8). 다음 `Update`나 출력을 바꾸는 호출까지 산다 |
| 없을 수 있는 값 | `NoDevice`(-1), `DeviceRate`(0), `DeviceBlock`(0), `NoClock` |
| 블록마다 알림 | `BlockObserver` 함수 포인터. 출력 스레드에서 불리므로 lock·할당·대기를 하지 않는다 |
| 기록 | `TakeRecords`가 `RecordSink` 함수에 한 줄씩 준다 |

- `System`을 만들고 부르고 없애는 스레드는 하나다. `BlockObserver`만 다른 스레드에서 불린다.
- `System`은 만들어진 스레드에서 COM apartment(STA)에 들어간다. 이미 다른 모델이면 그대로 둔다.
- 시험은 `SystemCore`를 직접 만들어 출력 factory(`AudioOutputFactory`)로 조종하는 출력을 넣는다. 라이브러리의 것(`CreateAudioOutput`)은
  WASAPI 공유·WASAPI 배제·NoSound·Offline이다.

## 시계

- `Clock`은 `System`이 시작한 뒤 섞은 프레임 수다. stream이 바뀌어도 이어진다([들리는 시각의 규칙](Output.md#stream이-바뀔-때)).
- `OutputLatencyFrames`는 가장 새 블록이 섞인 때부터 들릴 때까지의 프레임이다. 장치의 stream에서는 장치가 알린 지연에
  pace대로 읽느라 미리 읽은 길이(12~13 frame)를 더한 값이다([장치 시계 맞추기](Output.md#장치-시계-맞추기)).
- 장치의 stream에서 clock은 시스템 시계의 속도로 간다. 블록 하나에서 clock이 움직이는 길이는 블록의 frame 수와 한 frame까지 다를 수 있다.
- `ClockEpoch`는 시계와 시스템 시계의 관계가 새로 시작할 때 올라간다: stream이 시작할 때, 시계가 제 시각을 기다리느라 멈췄을 때.
  블록 기록으로 시계를 추정하는 쪽은 그때 기록을 버린다. 멈춘 것을 모르는 기록은 추정을 멈춘 만큼 앞에 둔다.
- `BlockInfo::clockMoved`는 그 블록에서 시계가 움직였는지다. 기다리는 동안의 블록은 무음이고 false다.

## sound

- `CreateSound(PcmMemory)`는 프로그램 메모리의 PCM을 복사하지 않고 읽는다(`MemorySource`).
- `System`은 프로그램이 id를 쥐고 있거나 voice가 재생하는 동안 sound를 붙잡는다. `ReleaseSound`는 그 sound의 voice를 멈추고,
  마지막 voice가 끝난 것을 `Update`가 본 뒤에 `PcmMemory::release`를 한 번 부른다. `Shutdown`은 남은 sound를 모두 놓는다.
- 거절한 `PcmMemory`는 놓지 않는다(프로그램의 것으로 남는다).

| 거절하는 PCM | 이유 |
| --- | --- |
| 프레임이 0이거나 포인터가 null | 재생할 것이 없다 |
| 채널이 0이거나 32보다 많음 | 믹서의 한도(`IMixerSource::MaxChannels`) |
| sample rate가 0 | 리샘플할 수 없다 |

## 조각으로 받는 sound

긴 곡을 통째로 메모리에 두지 않으려고, `CreateStream(PcmStream)`은 프로그램이 조각조각 주는 sample을 재생한다.

```text
프로그램의 prepare·read(lock을 써도 됨) → PcmSupply(채움 스레드, stream마다 하나) → PcmWindow(약 2초, lock 없음) → 믹서 스레드
```

| 함수 | 부르는 때 | 하는 일 |
| --- | --- | --- |
| `prepare(frame)` | 채움 스레드가 약 10 ms마다, 시작·이동 때는 바로 | 지금 재생하는 자리나 다음에 시작할 자리를 알린다. 거기서 시작할 만큼 있으면 `Ready`, 아니면 `Waiting`, 더 줄 수 없으면 `Failed` |
| `read(frame, …)` | 창에 빈 곳이 있을 때 | 지금 있는 만큼 복사하고 그 수를 돌려준다. `prepare`의 자리보다 앞뒤를 묻는다 |
| `release` | `ReleaseSound`나 `Shutdown` 안에서 한 번 | 앞의 둘이 더는 불리지 않는다. 줄여 끝내는 소리는 창에 남은 것으로 낸다 |

- 한 stream의 voice는 하나다. 믹서가 새 `Play`를 받은 뒤에 앞의 voice를 끝낸다. `Restart`는 voice 자리를 그대로 쓴다.
- 거절된 `Play`·`Restart`(곡 밖의 자리, 잘못된 값, 가득 찬 명령 큐, voice 한도)는 아무것도 바꾸지 않는다. 재생 중이거나 자리를 기다리는
  voice가 그대로 간다. 모든 시작을 일시정지로 믹서에 넣고, 믹서가 받은 뒤에만 창을 옮기기 때문이다.
- 프로그램의 함수는 stream 밖의 frame으로 불리지 않는다.
- `Play`와 `Restart`는 그 자리의 첫 조각들(약 0.3초)이 창에 담길 때까지 소리 없이 기다린다. 그동안 `VoiceReadiness`가 `Waiting`이고,
  음량·pitch·시작 clock·일시정지는 바꿀 수 있다. 준비된 것은 `Update`가 보고 시작시킨다. 방금 만든 stream을 처음부터 재생하면 대개 바로 시작한다.
- 믹서 스레드는 프로그램을 기다리지 않는다. 제때 오지 않은 sample은 무음이고 위치는 계속 간다. 무음이 이어진 구간 수를 sound를 놓을 때 기록에 남긴다.
- 건너뛴 프레임이 창 안이면 무음 없이 이어진다. 창 밖이면 채움 스레드가 다음에 볼 때까지 무음이고, 프로그램이 그 자리를 이미 갖고 있으면 수십 ms다.
- `Failed`인 stream의 voice는 창에 남은 것 뒤로 무음으로 가다 곡의 끝에서 끝나고, `VoiceReadiness`가 `Failed`다. 자리를 기다리던 시작도 풀려서
  그 자리부터 똑같이 간다. 기다리는 채로 남지 않는다.
- `Offline`은 실시간보다 빨리 섞으므로, `Update`가 블록을 섞기 전에 창이 0.5초 앞까지 찰 때까지 기다린다.

## 출력과 장치

| 요청 | 여는 출력 |
| --- | --- |
| `Automatic` | 있는 장치 출력 가운데 가장 좋은 것. 지금은 WASAPI 공유. 배제는 고르지 않는다 |
| `WasapiExclusive` | 장치를 혼자 쥐는 [WASAPI 배제](Output.md#wasapi-배제-출력). 쥐지 못하면 WASAPI 공유가 대신 재생한다(아래) |
| `Wasapi`, `NoSound`, `Offline` | 그 출력 |
| factory가 만들지 않는 종류(`Asio`) | 이유와 함께 거절 |

장치는 이름으로 구분한다(프로그램이 보는 목록과 같다).

| 경우 | 동작 |
| --- | --- |
| 프로그램이 고르지 않음 | 시스템 기본 장치에서 재생하고, 기본 장치가 바뀌면 따라간다 |
| 프로그램이 고름(`Config::device`, `SetDevice`) | 그 장치가 있는 동안 거기서 재생한다. 기본 장치가 바뀌어도 그대로다. 목록에서 자리가 바뀌면 `Stream().device`가 따라간다 |
| 시작할 때 고름(`Config::device`) | 목록을 먼저 읽고 그 자리의 장치를 처음부터 연다. 기본 장치는 열지 않는다(혼자 쥐면 거기서 나던 다른 프로그램의 소리가 끊긴다). 그 자리에 장치가 없으면 기본 장치를 연 뒤 이유와 함께 거절하고, 장치가 열리지 않으면 그 이유로 거절한다. 거절하면 시작하지 않은 상태다 |
| 재생 중인 장치를 고름 | 다시 열지 않고 고른 것으로만 적는다 |
| 고른 것을 놓음(`SetDevice(NoDevice)`) | 기본 장치에서 재생하고 다시 따라간다. 고른 장치가 기본 장치였으면 다시 열지 않는다. 기본 장치가 열리지 않으면 이유를 돌려주고 고른 장치가 그대로 고른 것으로 남는다 |
| 고른 장치가 사라짐 | 고른 것을 잊고 기본 장치로 간다. 그 뒤로는 기본 장치를 따라간다 |
| 장치를 잃음 | 남은 장치로 다시 연다 |
| 아무것도 열리지 않음 | NoSound가 대신 재생한다(`Stream().kind`는 `NoSound`, `RequestedOutput`은 그대로). 소리는 들리지 않고 timeline은 이어진다 |
| NoSound가 대신하는 동안 | 장치 출력은 닫힌 채 목록과 알림을 위해 남는다. 장치 목록이 바뀔 때, 대신한 뒤 0.5·1.5·4초에, 프로그램이 출력·장치·rate·블록 길이를 정할 때 다시 연다 |
| 고르기·블록 길이 변경이 실패 | 이유를 돌려주고 재생하던 stream을 다시 연다. 고른 것은 바뀌지 않는다 |

장치를 혼자 쥐는 요청(`WasapiExclusive`, [AUD-06.7](Decisions.md)). `RequestedOutput`은 그대로이고 `Stream().kind`가 지금 재생하는 것이다.

| 경우 | 동작 |
| --- | --- |
| 쥐지 못함(시작, 출력·장치·rate·블록 길이 변경) | WASAPI 공유가 요청한 장치·rate·블록 길이로 대신 재생한다. 실패가 아니고 이유를 기록한다 |
| 공유가 대신하는 동안 | 스스로 다시 쥐지 않는다(기본 장치가 바뀌면 공유인 채로 따라간다). 프로그램이 출력·장치·rate·블록 길이를 정하거나 `SetExclusiveHeld(true)`를 부를 때 다시 쥐어 본다 |
| 쥔 채 기본 장치가 바뀜(고른 장치 없음) | 새 기본 장치를 쥔다. 쥐지 못하면 공유가 그 장치에서 대신한다 |
| `SetExclusiveHeld(false)` | 장치를 놓고 공유로 재생한다. 그동안의 변경은 공유 stream의 것이다. `true`로 다시 쥔다 |
| 쥔 장치를 잃음 | 남은 장치에서 공유로 이어 낸다. 프로그램이 출력·장치를 정하거나 `SetExclusiveHeld(true)`를 부를 때까지 다시 쥐지 않는다 |
| 공유도 열리지 않음 | NoSound가 대신하고 위의 다시 열기를 한다. 다시 열 때는 쥘 수 있으면 쥐고, 아니면 공유다 |
| 놓거나 쥘 때마다 | 장치를 다시 연다(소리가 잠깐 끊긴다). clock과 voice는 이어진다 |

블록 길이(`Config::blockFrames`, `SetBlockFrames`)는 요청이다. `DeviceBlock`은 장치의 기본 블록을 연다. `Stream()`이 연 길이
(`blockFrames`)와, 이 장치·rate에서 `DeviceBlock`이 여는 길이(`deviceBlockFrames`), 요청한 대로 열리는 길이
(`leastBlockFrames`부터 `blockStepFrames`씩 `mostBlockFrames`까지)를 알려 준다([버퍼와 주파수](Output.md#버퍼와-주파수)).

바꾸는 순서:

| 무엇을 바꾸나 | 순서 | 실패하면 |
| --- | --- | --- |
| 쓰는 출력의 장치·블록 길이·rate | 멈춤 → 닫음 → 새로 엶 → 시작 | 재생하던 stream을 다시 연다. 그것도 안 되면 NoSound가 대신한다 |
| 다른 종류의 출력 | 새 출력을 엶 → 쓰던 출력을 멈춤 → 새 출력 시작 → 쓰던 출력을 닫음 | 쓰던 출력이 그대로 재생한다 |

- 닫고 여는 순서는 장치를 혼자 쥐는 출력(WASAPI 배제, ASIO)이 같은 장치를 다시 열 수 있는 유일한 순서다.

## sample rate

| 무엇 | 규칙 |
| --- | --- |
| voice가 살아 있을 때 | 새 stream에 믹서의 rate를 요청한다. voice와 시계가 그대로 이어지고, 장치의 rate가 다르면 출력이 변환한다 |
| voice가 없을 때 | 프로그램이 요청한 rate(없으면 장치의 rate)로 연다. rate가 바뀌면 믹서가 처음부터 시작한다(시계 0, fade point가 사라짐. sound·bus·효과는 그대로) |
| `SetSampleRate` | voice가 살아 있어도 믹서를 처음부터 시작한다(믹서가 이미 그 rate면 stream만 다시 열고 시계는 이어진다). 무엇이 시계에 기대는지는 프로그램만 알므로, 부를 때를 프로그램이 정한다 |
| 요청과 다른 rate로 열린 출력 | 쓰지 않고 이유를 돌려준다. 쓰던 출력이 그대로 남는다 |

- 작은 버퍼로 재생하다 rate가 다른 장치로 옮기면 Windows가 변환하고 기본 버퍼가 된다(지연이 늘어난다). `System`은 작은 버퍼로
  돌아가려고 스스로 믹서를 다시 시작하지 않는다. voice가 없을 때 다시 열리면(장치·블록 길이 변경) 장치의 rate로 돌아간다.

## 기록

| 줄 | 언제 |
| --- | --- |
| `audio: playing on <장치> at … Hz, blocks of … frames, a buffer of … frames` | 장치 출력이 열릴 때마다. 장치의 rate가 다르면 `(the device runs at … Hz; the output converts)`가 붙는다 |
| `audio: the output device <장치> was lost (<이유>)` | 장치를 잃음 |
| `audio: the chosen output device <장치> is gone; …` | 고른 장치가 사라짐 |
| `audio: the output devices changed, N devices; still playing on <장치>` | 목록만 바뀜 |
| `audio: no output opened (<이유>); the sound is mixed unheard until one does` | NoSound가 대신함 |
| `audio: the output had nothing to play N times; M frames were skipped on the timeline` | 출력이 `skippedFrames`를 알림. 1초에 한 줄까지 |
| `audio: … frames passed while the output changed; the timeline moved on by them` | 출력이 바뀌는 동안 섞지 못한 만큼 건너뜀 |
| `audio: the new output was … frames early; it played silence while the timeline waited` | 새 stream이 일러 기다림. 기다림이 끝난 뒤 한 줄 |
| `audio: the output took … frames too few while it played; the timeline skipped them (N shifts on this stream)` | 재생 중에 장치가 흐른 시간보다 덜 가져가 건너뜀. N은 이 stream에서 맞춘 횟수 |
| `audio: the output took … frames too many while it played; it played silence while the timeline waited (N shifts on this stream)` | 재생 중에 장치가 흐른 시간보다 더 가져가 기다림 |
| `audio: the device's latency changed N times, by … frames in all; everything is heard that much later (earlier when negative)` | 재생 중에 장치의 지연이 바뀜. 맞추지 않는다. 처음 한 번, 그 뒤 10초에 한 줄까지 |
