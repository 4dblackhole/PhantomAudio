# PhantomAudio

Windows용 C++20 오디오 엔진. 정적 라이브러리로 빌드하고 [PhantomCore](https://github.com/4dblackhole/PhantomCore)가 가져다 쓴다.

공개 API는 `System` 하나다([System](Docs/System.md)): 출력과 장치, 메모리의 PCM을 읽는 sound, voice, bus와 그 효과, clock. PhantomCore의 `Engine/Audio`에 있던 자체 믹서와 출력을 옮긴 것이고, PhantomCore는 아직 이 라이브러리를 쓰지 않는다.

## 빌드

Visual Studio 2022(MSVC v143)와 Windows SDK가 필요하다. 다른 SDK는 필요 없다.

```powershell
msbuild PhantomAudio.sln /m /p:Configuration=Release /p:Platform=x64
```

빌드하면 `package` 폴더가 생긴다. 가져다 쓰는 프로그램은 이 폴더만 본다.

```text
package/
├─ include/PhantomAudio.h
└─ lib/x64/<Debug|Release|QA>/PhantomAudio.lib
```

| 구성 | 런타임 | 쓰는 때 |
| --- | --- | --- |
| Debug | `/MDd` | 디버그 빌드 |
| Release | `/MT`, 전체 최적화(`/GL`) | 배포 |
| QA | Release와 같다 | PhantomCore의 QA가 링크한다 |

디버그 정보는 lib 안에 있다(`/Z7`). `/GL`로 만든 lib는 같은 컴파일러 판에서만 링크된다. 쓰는 프로그램은 `/LTCG`로 링크하고,
Visual Studio의 기본값인 `/LTCG:incremental`은 쓰지 않는다(이유와 설정 예: `Directory.Build.targets`).
다른 폴더에 만들려면 `/p:PhantomAudioPackageDir=<폴더>\`를 준다.

## 폴더

| 폴더 | 내용 |
| --- | --- |
| `include` | 공개 헤더 `PhantomAudio.h` 하나 |
| `Source` | 라이브러리. `Mixer`는 섞기(`Effects`는 bus의 효과), `Output`은 소리를 내는 쪽(WASAPI 공유·배제, 장치 없는 출력, stream 잇기), `Stream`은 프로그램이 조각으로 주는 긴 sound, `System`은 그것들을 소유하고 장치를 따라가는 쪽, `Api`는 공개 `System`의 구현, `Support`는 실패 보고와 핸들·COM RAII |
| `Tests/Cpu`, `Tests/Device` | 장치 없이 도는 시험, 소리 장치가 필요한 시험 |
| `Props` | 프로젝트가 함께 쓰는 빌드 설정 |
| `Scripts/Verify` | 검증 스크립트([Testing](Docs/Testing.md)) |
| `Docs` | [결정](Docs/Decisions.md), [검증](Docs/Testing.md), [System](Docs/System.md), [믹서](Docs/Mixer.md), [출력](Docs/Output.md) |
