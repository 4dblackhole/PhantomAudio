# PhantomAudio 작업 규칙

이 저장소 전체에 적용한다. 절차(브랜치·PR·병합 요청)는 [YOUMU](https://github.com/4dblackhole/YOUMU)의
`Docs/Contributing/Workflow.md`, 코드 원칙의 원본은 그 저장소의 `Docs/Design/Principles.md`("코드 구조 원칙")다.
지시가 불명확하다고 느끼면 짐작해서 진행하지 말고 바로 묻는다(해석이 둘 이상이면 나란히 보인다). 작업 세션은 지휘 세션에 묻는다.

## 읽는 순서

| 언제 | 문서 |
| --- | --- |
| 항상 | 이 파일, `README.md`(폴더와 가져다 쓰는 법) |
| 설계를 바꿀 때 | `Docs/Decisions.md` |
| 검증할 때 | `Docs/Testing.md` |

## 경계

- 이 저장소는 Windows용 오디오 엔진 하나다: 섞기, 출력 장치, 들리는 시각. 게임과 게임 엔진의 규칙을 넣지 않는다.
- **PhantomCore에 기대지 않는다.** PhantomCore가 이 라이브러리를 쓴다. 엔진의 헤더·도우미·매크로를 include하거나 베낀 이름공간을 쓰지 않고,
  필요한 작은 도우미는 `Source/Support`에 자기 것을 둔다. `Source/Support`에는 실제로 쓰는 것만 둔다.
- 공개하는 것은 `include/PhantomAudio.h` 하나다. 손으로 쓴다.
  - 경계를 넘는 것은 숫자, 값만 담은 구조체, 함수 포인터다. 표준 라이브러리의 소유 타입(`std::string`, `std::vector` 등)과
    `Windows.h`의 타입을 넣지 않는다. 라이브러리와 쓰는 쪽의 컴파일 옵션이 달라도 맞아야 한다.
  - 내부 타입을 시험 때문에 공개하지 않는다. 내부 시험은 `Source`의 헤더를 include한다.
- 쓰는 쪽은 빌드 결과 폴더 `package`(`include`, `lib/x64/<구성>`)만 본다. 그 모양을 바꾸면 PhantomCore도 고쳐야 한다.
- 이름공간은 `PhantomAudio`다. `Source` 안의 include 경로는 `Source` 기준이다(`#include "Support/UniqueHandle.h"`).
- **공개 저장소다.** SDK(ASIO SDK 등)의 파일, import library, 런타임 DLL을 커밋하지 않는다. 각자 `ThirdParty/`에 두고, 그 폴더는
  커밋되지 않는다. 라이선스가 허락하는 서드파티 소스를 넣을 때는 `Vendor/`에 라이선스와 함께 둔다. 넣기 전에 이름·출처·크기를
  사용자에게 말하고 허락을 받는다.
- 비밀, 개인 경로, 사용자 자료를 커밋하지 않는다.

## 코드

C++20, Visual Studio 2022, Win32. 원칙의 요약:

- 소유권은 Rust처럼: 소유자 하나(값 멤버·`std::unique_ptr`), 빌린 것은 소유자보다 짧게, 소유 이전은 `std::move`,
  기본 `const`, 없을 수 있는 값은 `std::optional`. 공동 소유(COM 참조 계수 포함)는 이유를 선언 옆에 적는다.
- RAII와 `Microsoft::WRL::ComPtr`를 쓴다. raw pointer는 비소유다.
- 싱글턴·전역 가변 상태 금지. 예외는 프로세스에 하나인 실패 보고(`Source/Support/ContractFailure.cpp`)뿐이다.
- 참조는 트리 모양, 필요 없는 동적 할당 금지, enum으로 동작이 갈리면 인터페이스로 나눈다.
- 예상할 수 있는 실패는 반환값으로 알리고 예외를 던지지 않는다. 쓰는 쪽의 버그(전제 위반)는 `FailContract`로 끝낸다.
- 소리를 섞는 스레드에서 부르는 길에는 lock·할당·대기가 없다.
- `if`/`while` 조건 하나에 `&&`/`||`는 두 개까지다. 숫자는 이름 있는 상수로 둔다.
- 기능 단위 실제 폴더를 유지하고 `.h`와 `.cpp`를 함께 둔다. `.vcxproj.filters` 경로를 실제 경로와 맞춘다.
- 주석과 식별자는 영어, 문서는 한국어 "~한다"체다. 문서에는 지금의 동작과 이유만 적고, 경위는 PR 설명에 둔다.

## 검증

명령과 단계는 `Docs/Testing.md`다.

- PR 전: 바꾼 범위의 시험, `python Scripts/Verify/check_style.py --changed`, `git diff --check`.
- 병합 전: `Scripts/Verify/VerifyAudio.ps1`. 새 진단은 실패다.
- 기능을 만들거나 바꾸면 시험을 같은 PR에 더한다. 장치가 필요 없는 계산은 CPU 시험으로 볼 수 있게 나눈다.
- 시험은 앱 음량 10%로 돌린다. Windows의 음량과 기본 장치 설정을 바꾸지 않는다. 장치를 혼자 쥐는 시험(WASAPI 배제, ASIO)은
  사용자가 때를 정한 뒤에만 돌린다.
- `Scripts/Verify`의 `check_style.py`, `VerifyLock.ps1`, `BuildRetry.ps1`, `TestAudioVolume.ps1`은 PhantomCore와 같은 파일이다.
  한쪽을 고치면 다른 쪽도 고친다. 공유 잠금은 파일 이름과 순서가 같아야 서로를 막는다.
- 자동 검사와 사람이 한 청음 확인을 구분해 보고한다.

## Git

- 최신 `origin/main`에서 만든 작업 브랜치(`<세션>/<주제>`)와 자기 워크트리에서 일한다. main에 직접 커밋·push하지 않는다.
- 검증한 뒤 브랜치를 push하고 PR을 열어 지휘 세션에 병합 요청을 보낸다. 자기 PR을 병합하지 않는다.
- PR 설명의 끝에 세 줄을 둔다: 왜 바꿨는지 / 무엇을 대안으로 버렸는지 / 남은 위험.
- 병합 순서는 PhantomAudio → PhantomCore(서브모듈 커밋 올림) → YOUMU(서브모듈 커밋 올림)다.
- 검사·보호 규칙·충돌을 우회하지 않는다.
