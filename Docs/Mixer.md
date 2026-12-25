# 믹서

섞는 일(`Source/Mixer/AudioMixer.h`)과, 섞는 쪽과 소리를 내는 쪽의 경계(`Source/Output/AudioOutput.h`)다.
믹서는 장치를 모른다. 출력이 블록을 달라고 부르므로 장치 없이 샘플 단위로 시험한다. 결정은 [AUD-03](Decisions.md)이다.

이 문서의 "Client 스레드"는 라이브러리를 부르는 프로그램의 스레드다.

## 출력이 믹서를 부른다

- 출력(`IAudioOutput`)은 장치를 열고(`Open`) 실제로 연 값(`AudioOutputStream`: sample rate, 블록 길이, 버퍼 길이, 장치 index,
  시계를 따르는지 `realTime`)을 돌려준다.
- 요청(`AudioOutputRequest`)에 sample rate가 있으면 그 rate의 stream을 열거나 이유와 함께 실패한다. 장치의 rate가 다르면 출력이 변환한다
  (WASAPI 공유: Windows의 변환). sample rate가 비면 장치의 rate로 연다.
- `Start(source)` 뒤에는 출력의 스레드가 블록마다 `IAudioOutputSource::Render(block)`을 부른다. 믹서(`AudioMixer`)가 그 source다.
- `Render`는 lock·할당·대기를 하지 않고 블록을 모두 채운다.
- `Open`·`Start`·`Update`·`Stop`·`Close`는 Client 스레드에서 부른다. `Stop`이 돌아온 뒤에는 `Render`가 불리지 않는다.
- `Update`는 장치 목록이 바뀐 것(`devicesChanged`)과 장치를 잃은 이유(`lost`)를 돌려준다. 잃으면 소유자가 닫고 다시 연다.

블록(`AudioOutputBlock`)마다 출력이 주는 값:

| 값 | 뜻 |
| --- | --- |
| `samples`, `frames` | 채울 stereo float 프레임(interleaved, `frames * 2`개) |
| `skippedFrames` | 앞 블록 뒤로 장치가 낼 소리 없이 지나간 프레임 수. 믹서가 그만큼 먼저 건너뛴다. `Start` 뒤 첫 블록은 0 |
| `performanceCounterTicks` | 이 블록을 요청한 QPC 시각 |
| `latencyFrames` | 이 블록을 요청한 때부터 첫 프레임이 스피커에서 나기까지의 프레임 수(장치 버퍼에 쌓인 것과 장치의 지연). NoSound는 자기 버퍼에 쌓인 길이, Offline은 0 |

## 믹서

- `Configure(sampleRate)`가 출력이 연 rate를 정한다. 시계가 0에서 다시 시작하고 voice와 fade point가 모두 사라진다. bus와 효과는 남고,
  효과는 그 전에 들은 소리(잔향)를 잊는다.
- Client 스레드의 호출(시작·정지·음량·bus·효과…)은 명령 큐로 가고 다음 블록의 시작에 적용된다.
- `Collect()`는 끝난 voice와 사라진 bus·효과의 자리를 돌려받는다. update마다 한 번 부른다.
- voice와 bus의 id는 slot과 generation이다. 자리가 다시 쓰이면 옛 id는 아무것도 가리키지 않는다. 다시 시작(`RestartVoice`)한 voice는
  같은 slot의 새 id를 받는다.
- 음원(`IMixerSource`)은 voice가 끝나고 `Collect`가 그것을 볼 때까지 빌린다. `Read`가 아직 없는 프레임을 덜 주면 그 자리는 무음이고 위치는 계속 간다.

| 한도(`AudioMixerLimits`) | 기본 | 넘으면 |
| --- | --- | --- |
| voice(울림·일시정지·시작 대기) | 256 | 새 시작을 이유와 함께 거절. 울리던 소리는 그대로 |
| bus(master 제외) | 64 | 새 bus를 거절 |
| 효과(모든 bus 합쳐) | 64 | 새 효과를 거절 |
| 두 블록 사이의 명령 | 4096 | 변경을 거절. 정지, bus 파괴, 효과 떼기는 자리가 날 때 보냄 |
| bus 하나의 fade point | 64 | 새 point를 거절 |

| 동작 | 규칙 |
| --- | --- |
| 시작 | 시작 clock의 프레임부터, 시작 frame에서. clock이 없거나 지났으면 다음 블록부터 |
| 끝 | 끝 clock의 프레임은 내지 않음. 음원이 끝나면 끝 |
| 음량·mute | 64 프레임(`MixerRampFrames`)의 직선 ramp. 시작할 때의 음량은 ramp 없이 |
| 다시 시작 | 같은 음원의 다른 위치에서. 울리던 소리는 ramp 없이 끊기고 새 소리가 그 slot에서 시작. voice가 방금 스스로 끝났어도(`Collect`가 보기 전) 받아들인 다시 시작은 소리가 남. `Collect`가 끝을 본 뒤에는 거절(새 voice를 시작) |
| 정지 | 64 프레임으로 줄인 뒤 끝남 |
| 일시정지 | 64 프레임으로 줄인 뒤 멈춤. 다시 재생하면 일시정지를 받은 위치에서 64 프레임으로 돌아옴(줄어드는 동안 나간 프레임이 다시 나오므로 일시정지로 위치가 밀리지 않음) |
| 한 번도 소리 나지 않은 voice | 일시정지·재개·정지가 ramp 없이 바로 |
| pitch | voice의 pitch × 위 bus들의 pitch. 속도와 음높이가 함께 바뀜 |
| bus 파괴 | 그 아래의 voice와 bus는 master 아래에서 계속. bus의 효과는 함께 끝남 |
| fade point | bus 음량에 곱하는 envelope. 첫 point 앞은 1, 두 point 사이는 직선, 마지막 뒤는 그 값. `ramp`면 64 프레임 앞의 값도 point가 됨 |
| 건너뜀(`skippedFrames`) | 그 블록 전부터 울리던 voice는 그만큼 앞으로. 시작 clock이 그 사이인 voice는 지난 만큼 들어간 위치에서(일시정지했다가 시작 clock을 주고 재개한 voice도 같음). clock 없이 시작하거나 재개한 voice는 건너뛴 뒤에 시작. 일시정지된 voice는 그대로. 전체 mix는 256 프레임(`MixerSkipFadeFrames`)으로 돌아옴 |

## 효과

bus에 다는 소리 처리다(`Source/Mixer/Effects`). 결정은 [AUD-07](Decisions.md)이다.

| 효과 | 파라미터(범위) | 처음 값 | 하는 일 |
| --- | --- | --- | --- |
| `LowPass` | `CutoffHz`(10~22000) | 22000 | cutoff 위를 옥타브마다 24 dB씩 줄임. cutoff에서 −3 dB(4차 Butterworth) |
| `HighPass` | `CutoffHz`(10~22000) | 10 | cutoff 아래를 옥타브마다 12 dB씩 줄임. cutoff에서 0 dB, 바로 위에서 약 +1.2 dB(2차, Q 1) |
| `Reverb` | `WetDecibels`(−80~20) | −80(무음) | 원래 소리는 그대로 두고 잔향을 더함. 좌우를 합쳐 넣고 서로 다른 좌우로 돌아옴. 첫 반사 20 ms, 꼬리는 1.5초에 60 dB(5 kHz에서는 0.75초). 0 dB에서 잔향의 에너지는 원래 소리보다 약 2 dB 큼 |

| 동작 | 규칙 |
| --- | --- |
| 자리 | bus의 음량·mute·fade point 뒤. mute하거나 소리가 끝나도 잔향은 이어 울림. 한 bus에서는 단 순서대로 |
| 달기·떼기·bypass | 효과를 거친 소리와 거치지 않은 소리를 64 프레임(`MixerRampFrames`)으로 섞어 바꿈 |
| bypass | 소리를 샘플까지 그대로 둠. 들은 것을 잊어서, 다시 켤 때 앞의 잔향이 나오지 않음. 계산하지 않음 |
| 파라미터 변경 | 64 프레임에 걸쳐(cutoff는 같은 비율로). 아직 들리지 않는 효과는 바로 |
| 범위 밖의 값 | 가까운 끝 값. cutoff는 sample rate의 0.49배도 넘지 않음. 유한하지 않은 값과 그 효과에 없는 파라미터는 거절 |
| 건너뜀(`skippedFrames`) | 효과는 건너뛰지 않음. 전체 mix가 돌아오는 ramp가 이음매를 덮음 |
| 유한하지 않은 샘플 | 효과가 들은 것을 잊고 이어 감. 필터와 잔향 안에 남아 bus가 계속 무음이 되는 일이 없음 |

효과의 메모리는 달 때 Client 스레드에서 잡고, 믹서 스레드가 놓은 것을 `Collect`가 본 뒤 지운다. 다는 동안 다른 소리가 기다리지 않는다.

## 채널과 리샘플

채널: mono는 양쪽에 0.707배로, stereo는 그대로 낸다. 5.1은 앞 좌우에 center와 같은 쪽 surround를 0.707배로 더하고 LFE는 뺀다.

리샘플: 음원 rate × pitch가 믹서 rate와 같으면 프레임을 그대로 옮긴다. 다르면 Kaiser 창 sinc(한쪽 12 프레임)로 읽는다.
한 출력 프레임에 음원 프레임을 하나보다 많이 읽으면(pitch를 올리거나 rate가 높은 음원) kernel을 넓혀 출력이 담지 못하는 대역을 거른다(4배까지).
