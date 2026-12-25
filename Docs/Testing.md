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
| Cpu `mixer` | 믹서가 섞는 것을 샘플 단위로: clock으로 시작·끝, ramp, 일시정지, bus, fade point, pitch와 리샘플, 건너뛴 장치 시간. 한도(voice·bus·명령·fade point)를 넘으면 거절. 렌더링이 heap을 쓰지 않고, Client 스레드가 어디서 멈춰 있어도 기다리지 않음 |
| Cpu `mixer-stress` | voice를 모두 쓰고, 명령 큐를 채우고, 한 소리를 되도록 빨리 다시 시작. 블록 하나에 걸린 시간을 출력 |
| Cpu `public-header` | 공개 헤더가 혼자 컴파일되고 `Windows.h`를 끌어오지 않음, lib와 링크됨 |
| Cpu `support` | 핸들의 이동과 닫힘, 2만 번 뒤 남은 핸들 없음, COM apartment의 짝 |
| Device `default-device` | COM과 기본 재생 장치가 있음. 소리는 나지 않음 |

## 병합 전 검증

```powershell
powershell -NoProfile -ExecutionPolicy Bypass -File Scripts/Verify/VerifyAudio.ps1
```

| 단계 | 내용 |
| --- | --- |
| 빌드 | Debug·Release·QA를 Code Analysis와 함께 다시 빌드(`-Target Build`면 증분). 오류·경고 줄이 하나라도 있으면 실패 |
| 공개 헤더, 묶음 | `CheckPublicHeader.ps1`, 구성마다 lib와 pdb |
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
