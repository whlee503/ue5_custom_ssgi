# UE5 SSGI (Beta) vs Custom SSGI: 소스 기반 설계 비교

> 대상 엔진: **UE 5.7.4** (설치본 `C:\Program Files\Epic Games\UE_5.7\Engine`)
> 목적: "UE에 SSGI가 있는데 왜 만들었나?"에 대해 **엔진 소스로 확인한 사실**을 근거로 설계 트레이드오프를 정리한다.
> 이 문서는 "내 구현이 더 낫다"를 주장하지 않는다. 엔진 경로는 `Engine/` 기준 상대 경로이고, 줄 번호는 5.7.4 기준이다.

---

## 0. 면접 답변 요지 (초안)

1. **삽입 지점이 다르면 알고리즘도 달라진다.** UE SSGI는 디퍼드 라이팅 단계 안, 직접광 **이전**에 합성된다. 히트 radiance는 **이전 프레임** 씬 컬러에서 가져오고 AO를 함께 출력해 스카이라이트를 가린다. 내 구현은 엔진을 수정하지 않는 플러그인(SceneViewExtension)이라 포스트프로세스(BeforeDOF)에 들어간다. 그래서 **현재 프레임의 완성된 조명**을 히트 radiance로 쓸 수 있지만, 이미 합성된 스카이라이트·반투명·포그 위에 GI를 *더하는* 구조라는 제약이 생긴다.
2. **레이 예산 전략이 정반대다.** UE는 하프 해상도에서 픽셀당 4~32개 레이 × 8~12스텝을 쏘고, SSD 디노이저로 짧은 이력(샘플 수 128 목표)을 쓴다. 내 구현은 풀해상도 1spp × 40스텝으로 쏘고, 아주 긴 시간 누적(α=0.0025)에 의존한다. 정적 씬에서는 싸고 깨끗하지만 조명 변화에는 반응이 느리다.
3. **"HZB 트레이싱"이라는 가설은 반만 맞다.** UE SSGI는 계층 순회를 하지 않는다. 고정 스텝으로 선형 전진하면서, 멀어질수록 FurthestHZB의 더 거친 mip을 샘플링한다(콘 트레이싱에 가까움). 진짜 계층 HZB 순회는 Lumen 스크린 트레이스에 있다. Epic은 CVar 설명에 "더 정확하지만 약 3배 느리다"고 직접 적어 두었다.
4. 그래서 이 프로젝트의 가치는 **"엔진 수정 없이 렌더러 내부에 GI 패스를 넣고, 그 삽입 지점이 만드는 제약을 측정·이해한 것"**이다. 개선도 그 제약에 맞춰 선택한다(4장).

---

## 1. 가설 검증 결과

| # | 가설 (작업 전) | 판정 | 근거 (소스) |
|---|---|---|---|
| H1 | UE SSGI는 라이팅 패스 안에서 합성된다 | ✅ 확인. 직접광 **이전**이다 | `Renderer/Private/DeferredShadingRenderer.cpp:3265` (SSGI 트레이스·합성) → `:3314` `RenderLights` → `:3339` 스카이라이트 |
| H2 | 히트 radiance는 이전 프레임 씬 컬러다 | ✅ 확인 | `ScreenSpaceRayTracing.cpp:745` `ReducePrevSceneColorMip`, 추출은 `DeferredShadingRenderer.cpp:3853` (`ScreenSpaceRayTracingInput`) |
| H3 | UE SSGI는 HZB 트레이싱이다 | ⚠️ 부분적. HZB **텍스처**는 쓰지만 **계층 순회는 아니다** | `Shaders/Private/SSRT/SSRTRayCast.ush:255` `CastScreenSpaceRay`: 고정 `NumSteps` 루프, `Level += (8/NumSteps)*Roughness` (`:408`, `:425`) |
| H4 | 레이 수가 내 것보다 많다 | ✅ 확인. 4/8/16/32 rays × 하프 해상도 | `SSRTDiffuseIndirect.usf:23-41`, `IndirectLightRendering.cpp:58` (`r.DiffuseIndirect.HalfRes`=1) |
| H5 | 전용 디노이저를 쓴다 | ✅ 확인. SSD (Reconstruction → Temporal → HistoryConvolution) | `ScreenSpaceDenoise.cpp:2942-2985` |
| H6 | 미스는 스카이로 폴백한다 | ❌ 다르다. 미스는 **radiance 0 + AO 비율**로 처리되고, 스카이라이트가 그 AO로 가려진다 | `SSRTDiffuseIndirect.usf:577` `AO = 1 - hitFraction`, `IndirectLightRendering.cpp:1263` (`SceneTextures.ScreenSpaceAO`) |

---

## 2. 축별 비교

### 2.1 파이프라인 삽입 위치

| | UE SSGI | Custom SSGI |
|---|---|---|
| 위치 | `RenderDiffuseIndirectAndAmbientOcclusion` (디퍼드 라이팅 시작부, 직접광 전) | `SubscribeToPostProcessingPass(BeforeDOF)` (`PostProcessing.cpp:810`, TSR/TAA `:928` **이전**) |
| 합성 식 | `SceneColor * AO + DiffuseIndirect * DiffuseColor * AO_multibounce` (`DiffuseIndirectComposite.usf:604`, `:634-637`) | `SceneColor + Diffuse + Specular` (`CustomSSGI.usf:728`) |
| AO 출력 | 있음. 이후 스카이라이트/반사 환경에 재사용 (`IndirectLightRendering.cpp:1263`, `:1760`) | 없음 |
| 엔진 수정 | 엔진 내장 | 없음 (플러그인 + Renderer Private include) |

**삽입 위치가 만드는 결과**
- 내 쪽 입력 SceneColor에는 이미 **직접광 + 스카이라이트(SSAO 적용) + 반사 + 포그 + 반투명**이 들어 있다. 그 결과:
  - 장점: 현재 프레임 조명을 지연이나 재투영 오차 없이 히트 radiance로 쓴다.
  - 단점 ①: 스카이라이트가 이미 가려지지 않은 채로 더해져 있어서, 히트한 방향만큼 앰비언트를 **빼 줄 방법이 없다**. 히트 GI가 스카이 앰비언트 위에 겹친다(이중 계산). UE는 AO로 반구를 나눠 이 문제를 피한다.
  - 단점 ②: GBuffer는 불투명 표면 기준이라 반투명 픽셀 위에도 그 뒤 불투명 표면의 GI가 더해진다. 포그 뒤 표면의 GI는 포그 감쇠 없이 더해진다.
  - 단점 ③: TSR 이전이라 출력이 TSR의 시간 누적을 한 번 더 거친다. 노이즈는 줄지만 TSR 이력 거부와 내 이력 거부가 서로 간섭할 수 있다.
- **대안이 엔진에 있다:** `EDynamicGlobalIlluminationMethod::Plugin` + `FGlobalIlluminationPluginDelegates::RenderDiffuseIndirectLight` (`DeferredShadingRenderer.h:273`, 호출부 `IndirectLightRendering.cpp:1146-1158`). SSGI와 **같은 지점**(직접광 전)에서 플러그인이 SceneColor/GBuffer에 직접 쓸 수 있다. 다만 이 지점에서는 현재 프레임 직접광이 아직 없으므로 히트 radiance는 UE처럼 이전 프레임에서 가져와야 한다. 즉 **삽입 위치와 radiance 출처는 함께 결정되는 트레이드오프**다.

### 2.2 히트 radiance 출처

| | UE SSGI | Custom SSGI |
|---|---|---|
| 소스 | 이전 프레임 최종 SceneColor (반투명 후, SSGI 포함) | 현재 프레임 BeforeDOF SceneColor (내 GI 미포함) |
| 재투영 | 카메라 행렬 + **속도 버퍼**(`SSRTPrevFrameReduction.usf:152`) | 불필요 (현재 프레임) |
| 누수 방지 | 이전 깊이로 월드 위치를 복원하고 거리 가중 (`:181`, `r.SSGI.LeakFreeReprojection`=1) | 해당 없음 |
| 바운스 | 이전 프레임에 SSGI가 포함되어 있어 **프레임 피드백으로 다중 바운스** | 단일 바운스 |
| 스카이 | 히트 컬러에서 제외 (`:195` "Ignore sky contribution because in skylight") | 깊이 테스트 구조상 스카이에는 히트하지 않음 |
| 노출 | `PrevSceneColorPreExposureCorrection` 보정 | 같은 프레임이라 불필요 |
| 프리필터 | 하프 해상도 5단계 mip 체인. 히트 시 트레이스 mip `Level`로 샘플링해 콘 필터링 효과 (`SSRTDiffuseIndirect.usf:488`) | 풀해상도 point 1탭 |
| 파이어플라이 | Karis 가중 `1/(1+L)` (`:493`) | 없음 |

### 2.3 트레이싱 방식

| | UE SSGI | Lumen Screen Trace | Custom SSGI |
|---|---|---|---|
| 알고리즘 | 고정 스텝 선형 전진, FurthestHZB mip이 거리에 따라 증가 | **계층 HZB 순회** (ClosestHZB, 스킵하면 mip 상승, 아니면 하강: `HZBTracing.ush:122`, `:186`) | 고정 스텝 2.5D DDA, 풀해상도 DeviceZ |
| 스텝 수 | 8 (Q1~3), 12 (Q4) | 반복 상한 CVar | 40 (`r.CustomSSGI.MaxSteps`) |
| 레이 길이 | 화면 경계까지 연장 (`SSRTRayCast.ush:158`) | 월드 거리 | 월드 20 m 고정 → 근평면 클리핑 |
| 히트 판정 | 스텝 기울기 기반 `CompareTolerance` | 상대 깊이 두께 + 확실성 검사 | 선형 깊이 차이 1~200 cm 고정 |
| 시작 지터 | IGN (8프레임 주기) | IGN | Halton 기반 랜덤 |

- Epic의 직접 평가 (`Lumen/LumenScreenProbeTracing.cpp:31-33`, `r.Lumen.ScreenProbeGather.ScreenTraces.HZBTraversal`): "HZB tracing is much more accurate, in particular not missing thin features, but is about ~3x slower."
- 참고: `r.SSGI.RejectUncertainRays`는 파라미터로 바인딩되지만 5.7 `SSRTDiffuseIndirect.usf`에서는 선언(`:114`)만 있고 **쓰이지 않는다**. `bUncertain`도 계산만 하고 결과에 반영되지 않는다(`:471`). UE SSGI가 아직 Beta인 정황 중 하나다.

### 2.4 레이 수 / 해상도

| 설정 | 트레이싱 해상도 | 레이 / 트레이싱 픽셀 | 스텝 | **풀해상도 픽셀당 환산 레이** |
|---|---|---|---|---|
| UE `r.SSGI.Quality=1` (Medium) | 1/2 × 1/2 | 4 | 8 | **1** |
| UE `=2` (High) | 1/2 × 1/2 | 8 | 8 | 2 |
| UE `=3` (**Epic, 에디터 기본**) | 1/2 × 1/2 | 16 | 8 | 4 |
| UE `=4` (Cinematic) | 1/2 × 1/2 | 32 | 12 | 8 |
| Custom | 풀 | 1 (확률적 로브 선택: 디퓨즈 **또는** 스펙큘러) | 40 | 1 |

(`BaseScalability.ini` EffectsQuality@0~Cine: `r.SSGI.Quality` 0/1/2/3/4)

→ README의 "UE5 Screen-Space GI 5.34 ms" 측정이 에디터 기본 Epic 스케일러빌리티에서 이뤄졌다면 UE는 **픽셀당 4배 레이**를 쓴 것이다. 공정하게 비교하려면 레이 예산을 맞춘 `r.SSGI.Quality=1`과도 비교해야 한다(5장).

### 2.5 디노이저

| | UE SSGI (SSD) | Custom SSGI |
|---|---|---|
| 공간 | Reconstruction **1패스**: 희소 Stackowiak 패턴 8탭, 하프 해상도, bilateral (위치 + 노멀) | 분리형 11탭 bilateral × 2패스 (접평면 거리 + 노멀^16 + 가우시안), 풀해상도 |
| 시간 | 속도 기반 재투영 (`SSDTemporalAccumulation.usf:524-540`), 2×2 확률적 이력 커널, **분산 경계 거부** (3×3+), 목표 샘플 수 128 (`SSDCommon.ush`) | 카메라 행렬 재투영, 깊이 기반 디스오클루전 거부, 분산 클리핑 γ=99 (사실상 off), EMA α=0.0025 (~400프레임) |
| 후처리 | 시간 누적 후 공간 필터 **없음** (HistoryConvolution은 샘플 수 1이라 건너뜀). 합성 단계에서 하프 → 풀 2×2 bilateral 업샘플 | 없음 |
| 스펙큘러 | SSGI는 디퓨즈 전용 (스펙큘러는 SSR 담당) | 별도 버퍼·이력, 거칠기 기반 α |

트레이드오프: UE는 **프레임당 샘플을 많이 쓰고 이력은 짧게** 가져가 조명 변화에 빠르게 반응한다. 나는 **프레임당 샘플을 최소로 쓰고 이력을 길게** 가져가 정적 씬에서 싸게 수렴한다. 대신 동적 조명이나 움직이는 물체에서 잔상과 지연이 남는다.

#### 2.5.1 공간 필터 상세 (소스 확인)

**UE SSGI의 공간 필터 = SSD Reconstruction 1패스.**
- 설정: `ScreenSpaceDenoise.cpp:2966` `ReconstructionSamples = 8`. SSGI 셰이더 설정(`SSDSpatialAccumulation.usf:363-390`)에는 `STAGE_RECONSTRUCTION`만 정의되어 있고, 다른 스테이지는 `#error`다.
- 샘플 패턴: `SAMPLE_SET_STACKOWIAK_4_SETS` (`SSDSpatialKernel.ush:1536`, 56샘플 × 4트랙의 미리 계산된 표). 2×2 쿼드의 픽셀 4개가 **서로 다른 트랙**을 써서, 픽셀당 8탭이지만 쿼드 전체로는 32개 위치를 덮는다. 앞쪽 8샘플의 오프셋은 약 ±3.5 텍셀(하프 해상도)이므로 풀해상도로는 대략 ±7 px다.
- 탭 수: 샘플 수 정책이 꺼져 있어 `clamp(1024/4, 1, MaxSampleCount=8)` = 픽셀당 **8탭**이다 (`SSDSpatialAccumulation.usf:728-741`, `:914`).
- 가중치: `BILATERAL_PRESET_DIFFUSE` (월드 위치 + 노멀). SSGI는 히트 거리를 쓰지 않으므로 "커널 크기만큼 흐려도 된다"는 주석과 함께 `CONFIG_BILATERAL_DISTANCE_MULTIPLIER 3.0`.
- 메타데이터 압축: 이웃의 깊이와 노멀을 GBuffer에서 매번 디코딩하지 않고, `SSD CompressMetadata` 패스가 미리 압축한 `DepthAndViewNormal` 버퍼를 읽는다 (`ScreenSpaceDenoise.cpp:286-290`).
- 시간 누적 뒤의 공간 패스는 SSGI에서 꺼져 있다. `HistoryConvolutionSampleCount` 기본값이 1이라 `MaxPostFilterSampleCount > 1` 조건(`:2137`)에 걸리고, RejectionPreConvolution은 AO 전용이다(`:259-265`).

**엔진 셰이더 전체에 à-trous 구현은 없다** (`Engine/Shaders/Private`에서 atrous 검색 0건). Lumen은 픽셀 단위가 아니라 1/16 해상도 **스크린 프로브 공간**에서 필터링한다(`r.Lumen.ScreenProbeGather.SpatialFilterProbes`, `SpatialFilterNumPasses`). 해상도가 낮아서 넓은 범위를 싸게 덮는다.

**비교**

| | UE SSGI | Custom |
|---|---|---|
| 필터가 받는 입력 | 하프 해상도 픽셀당 16~32레이의 평균 (이미 노이즈가 많이 줄어든 상태) | 1spp 그대로 (확률적 로브 선택 때문에 디퓨즈 버퍼는 일부 픽셀이 0) |
| 픽셀당 탭 / 커버 범위 | 8탭 (하프 해상도라 풀해상도 기준 연산량은 ~1/4), 약 ±7 px 희소 원형 | 22탭 (11+11), ±5 px 십자형 분리 |
| 이웃 지오메트리 읽기 | 압축 메타데이터 1회 fetch | 탭마다 `GetScreenSpaceData` + DeviceZ + 월드 위치 재구성 (컴파일러가 쓰지 않는 GBuffer fetch를 제거하는지는 Nsight로 확인 필요) |
| 필터 위치 | 공간 → 시간 | 공간 → 시간 (같음) |

**해석**
- UE에 à-trous가 없는 이유는 **레이 예산** 때문이다. 필터 전에 이미 픽셀당 수십 레이를 평균했으니 8탭 1패스로 충분하다.
- 1spp 설계인 내 구현은 공간 필터에 훨씬 큰 부담을 준다. 1spp 입력을 위한 문헌의 표준 해법이 **SVGF** (시간 누적 → 분산 추정 → 분산 기반 edge-stopping à-trous 5회)다. 5×5 커널을 간격 1/2/4/8/16으로 5번 반복하면 픽셀당 125탭으로 약 ±32 px를 덮는다.
- 내 분리형 bilateral은 엄밀히는 분리 가능하지 않다 (bilateral 가중치가 축마다 달라서). 경계 근처에서 가로/세로 줄무늬가 생길 수 있는 근사이며, 이건 원래 알고 있던 한계다.

### 2.5.2 레이가 4배인데 비용이 비슷한 이유 (비용 구조)

**전제 확인.** README 측정(Graphics Queue, No GI 대비)은 UE SSGI +0.78 ms, Custom +0.47 ms로, UE가 더 **느렸다**. 다만 두 가지를 감안해야 한다.
- UE SSGI는 **SSAO를 대체**한다 (`IndirectLightRendering.cpp`: SSGI면 `AmbientOcclusionMethod = SSGI`, SSAO는 `== SSAO`일 때만 실행: `DeferredShadingRenderer.cpp:2610`). No GI 기준선에는 SSAO 비용이 들어 있으므로, UE의 실제 SSGI 비용은 +0.78 ms + SSAO 비용이다. 반면 Custom은 SSAO 위에 더해진다.
- 에디터 기본(Epic)이면 Quality 3으로, 풀해상도 픽셀당 **4레이**다.

그래도 "레이 4배에 비용 1.7배 수준"인 이유는 다음과 같다. 비용을 정하는 건 레이 수가 아니라 **깊이 fetch 수와 fetch 한 번의 비용**이다.

| 요인 | UE SSGI | Custom | 근거 |
|---|---|---|---|
| ① 풀해상도 픽셀당 깊이 fetch (미스 기준 최대) | Q1: 4×8/4 = **8**, Q3: 16×8/4 = **32**, Q4: 32×12/4 = **96** | 1×40 = **40** | 하프 해상도이므로 /4 |
| ② fetch 대상 텍스처 크기 | FurthestHZB **mip 1부터** 시작하고, 2샘플마다 `Level += 8/NumSteps` (8스텝이면 샘플 mip이 1,1,2,2,3,3,4,4). HZB mip 0 자체가 pow2(뷰포트)/2 | 풀해상도 DeviceZ | `SSRTDiffuseIndirect.usf:455` (StartMipLevel=1), `SSRTRayCast.ush:408`, `SceneTextureReductions.cpp:137-145` |
| ③ 캐시 적중 | 먼 샘플일수록 작은 mip을 읽어서, 방향이 제각각인 레이들도 같은 텍셀에 모인다 | 레이마다 방향이 랜덤인 채로 풀해상도를 끝까지 읽는다 (비일관 접근) | ②에서 도출 |
| ④ 지연 숨기기 | 루프 1회에 **독립 fetch 4개**를 먼저 발행한 뒤 비교 | 루프 1회에 fetch 1개 → 의존 비교·분기 | `SSRTRayCast.ush:6` `SSRT_SAMPLE_BATCH_SIZE 4` |
| ⑤ 레이당 셋업 | GBuffer(노멀·깊이)를 픽셀당 1번 읽어 LDS에 두고 16~32레이가 공유. 결과도 LDS에서 합산 | 레이(=픽셀)마다 GBuffer 디코드, Fresnel, cosine/GGX 방향 둘 다 계산, Halton 3회(정수 div/mod 루프), sin 해시 3회 | `SSRTDiffuseIndirect.usf:253-309` (LDS 적재), `:536-586` (LDS 합산) |
| ⑥ 중간 버퍼 대역폭 | 하프 해상도. 출력 RGBA16F + AO R16F, 이력 **R11G11B10** | 풀해상도 SceneColor 포맷(FP16 RGBA) RT 7개 (Noisy/Interm/Pure × 디퓨즈·스펙큘러 + Final) + 이력 2개 읽기 | `ScreenSpaceDenoise.cpp:1507-1515`, `CustomSSGIViewExtension.cpp` |
| ⑦ 디노이저 | 하프 해상도 8탭 1패스 + 압축 메타데이터 | 풀해상도 11탭 × 2패스, 탭마다 GBuffer·깊이 2회 읽기 | 2.5.1 |
| ⑧ 최종 합성 | 원래 실행되는 `DiffuseIndirectComposite` 패스에 업샘플과 합성이 **얹혀서** 추가 패스가 없다 | 새 풀해상도 Final RT를 쓰고 반환해야 한다 (포스트프로세스 콜백 구조상 불가피) | `IndirectLightRendering.cpp:1276-` |
| UE 쪽 추가 비용 | PrevFrameReduction(하프 해상도 + mip 5단계), CompressMetadata, Temporal 패스 | 없음 (현재 프레임이라 재투영 불필요) | `ScreenSpaceRayTracing.cpp:745` |

**해석**
- "샘플이 많다"는 레이 수 기준일 뿐이다. 풀해상도 픽셀당 **깊이 fetch는 Q3에서 오히려 내 쪽보다 적고**, 그 fetch도 훨씬 작은 텍스처에서 일어난다. UE는 정밀도(풀해상도 깊이, 촘촘한 스텝)를 **방향 수(레이 수)**와 맞바꾼 것이다. 디퓨즈 GI는 저주파라서 이 교환이 유리하다.
- 그 대가: 거친 mip과 8스텝 때문에 얇은 물체를 놓치고 접촉 부근이 부정확하다. 그래서 Lumen은 계층 순회를 별도로 쓴다(~3배 비용).
- 내 쪽 비용의 상당 부분은 트레이스가 아니라 **풀해상도 다중 RT와 디노이즈 패스**일 가능성이 높다 (README의 Nsight 결과에서도 블러가 병목 중 하나였다). 패스별 비중은 Nsight로 다시 확인해야 한다.
- 개선 시사점: 하프 해상도 트레이스 + bilateral 업샘플, HZB mip 상승 샘플링(후보 C의 저비용 버전), 루프 배치 fetch, 이력 포맷 R11G11B10, 깊이·노멀 패킹. 스펙큘러를 분리하면 버퍼 수도 절반이 된다.

### 2.6 미스 처리

| | UE SSGI | Custom SSGI |
|---|---|---|
| 미스 레이 | radiance 0, AO 기여 0 | radiance 0 |
| 반구 분할 | `GI = Σhit / N`, `AO = 1 - hit/N` → 스카이라이트 × AO가 미스 방향을 채운다 | 분할 없음. 히트 GI가 이미 합성된 (가려지지 않은) 스카이 앰비언트 위에 더해진다 |
| 화면 밖 | 화면 경계까지 트레이스하고 비네트로 감쇠 | 화면 밖이면 루프 종료, 결과 0 |

→ UE의 미스 처리는 사실 "폴백 radiance"가 아니라 **"반구를 히트(SSGI) / 미스(스카이라이트 × AO)로 나누는 것"**이다. 이것이 가능한 이유는 스카이라이트가 SSGI **이후**에 합성되기 때문이다. 포스트프로세스에 들어가는 내 구현에서는 같은 방식을 그대로 쓸 수 없다. 이 점이 4장 후보 B의 핵심 난점이다.

---

## 3. 리뷰 중 발견한 내 구현의 사실관계

- **데모 GI 설정:** `Config/DefaultEngine.ini`는 `r.DynamicGlobalIlluminationMethod=1`(Lumen), `r.ReflectionMethod=1`(Lumen)이다. `Content/NewMap1.umap` 바이너리 문자열에는 `bUnbound`, `bOverride_DynamicGlobalIlluminationMethod`, `EDynamicGlobalIlluminationMethod::None`, `EReflectionMethod::None`이 보인다. 따라서 **맵의 Unbound PPV가 None/None으로 덮어쓰고 있을 가능성이 높다**(에디터에서 확인 필요). 그래도 PPV가 꺼지거나 다른 맵·뷰포트로 가면 Lumen GI와 내 GI가 겹친다. 이 경우 내 히트 radiance에 Lumen GI가 섞이고, 스펙큘러 로브도 Lumen 반사와 겹친다.
- 스펙큘러 로브는 UE에서는 SSR/Lumen Reflections가 맡는 영역이다. 반사 방식이 None이 아니면 이중 계산이 된다.
- 두께 판정 1~200 cm 고정값은 거리와 무관하다. 원거리에서는 오탐, 근거리에서는 얇은 물체 미스가 늘어난다. UE는 스텝 기울기 기반 허용치를 쓴다.
- 분산 클리핑 γ=99는 사실상 꺼진 상태다. README에 근거가 있다(1spp 노이즈와 결합한 블록 아티팩트). 다만 동적 조명에서 잔상 방어선은 깊이 거부 하나뿐이다.

---

## 4. 2단계 개선 후보 평가

| 후보 | 기대 효과 (현재 데모 = 정적 씬) | 비용 / 난이도 | 면접 설명 포인트 | 주의 |
|---|---|---|---|---|
| **A. 다중 바운스 (이전 프레임 radiance 재사용)** | 코너·실내 간접광이 밝아져 Lumen에 근접 | 낮음. 히트 UV에서 내 **GI 이력**(PureDiffuse)을 재투영 샘플링해 현재 SceneColor에 더함 | UE는 "이전 프레임 전체를 쓰면 바운스가 공짜"라는 설계다. 나는 "현재 프레임 직접광 + 이전 프레임 GI"의 **하이브리드**로 지연 없는 직접광과 다중 바운스를 함께 얻는다 | 에너지 피드백 폭주를 막는 상한 필요. 재투영 실패 시 0 |
| **B. 미스 처리 (반구 분할)** | 코너 접촉 음영 + 스카이 이중 계산 감소. 정적 씬에서 **가장 눈에 띄는 변화** | 중간. AO(미스 비율)를 출력하고, `View.SkyIrradianceEnvironmentMap`(SH)로 스카이 디퓨즈를 추정해 `(1-AO)`만큼 감산 | UE가 왜 라이팅 단계에 들어가는지, 포스트프로세스에서는 무엇을 근사해야 하는지 직접 설명할 수 있다 | 스카이에 이미 적용된 SSAO/DFAO와 중복되므로 근사임을 명시해야 함 |
| **C. HZB 기반 트레이싱** | 얇은 물체 미스 감소, 같은 비용으로 더 긴 레이 | 중~높음. `FViewInfo::HZB` 접근(Private 캐스팅) 후 ① UE식 mip 상승 선형 전진 또는 ② Lumen식 계층 순회 | Epic 자체 평가("~3x slower, 더 정확")를 내 데이터로 재현하는 실험 | 데모 씬에 얇은 지오메트리가 적으면 시각 차이가 작을 수 있음 |
| **D. 모션 벡터 재투영** | 정적 데모에서는 **차이 없음** (움직이는 물체를 추가해야 보임) | 낮음. `GBufferVelocity`의 `x>0`이면 속도 사용 (UE 패턴 그대로) | README Limitations 항목 해소 | 효과를 보여 줄 데모 추가 필요 |
| **E. 공간 필터 교체 (SVGF식 à-trous)** | 1spp 노이즈를 더 넓은 범위에서 정리 → 긴 EMA(α=0.0025) 의존이 줄어 **조명 변화 반응성** 개선. 분리형 필터의 줄무늬 제거 | 중간. 순서를 시간 → 공간으로 바꾸고, 휘도 1·2차 모멘트로 분산을 추정한 뒤 edge-stopping à-trous를 N회 실행. 깊이·노멀 패킹 버퍼로 탭 비용 절감 | UE는 레이를 늘려 필터 부담을 줄였고, 나는 1spp를 유지하는 대신 필터를 강화한다. 같은 문제를 **반대 축으로 푼** 선택을 설명할 수 있다 | 패스가 늘어남(반복당 1패스). 이력이 짧아지면 노이즈 수준과 비용의 균형을 측정해야 함 |

**추천: B + A (+ 여유가 있으면 C).**
- B와 A는 둘 다 **"삽입 위치 차이"라는 이 문서의 핵심 논지**에서 바로 나온다. 정적 데모에서도 차이가 보인다.
- C는 성능/품질 데이터를 하나 더 만드는 실험이다. D는 데모 씬 확장과 함께 할 때 의미가 있다.

---

## 5. 재측정 프로토콜 (품질 조건 맞추기)

1. **GI 겹침 제거:** DefaultEngine.ini를 정리하고 PPV 설정을 확인해, 측정 모드마다 GI·반사 방식이 하나씩만 켜지게 한다.
2. **반사 조건 통일:** 내 스펙큘러 로브를 끄거나(`r.CustomSSGI.*` 토글 추가) 모든 모드에서 반사 방식을 동일하게 고정한다.
3. **레이 예산 매칭:** UE `r.SSGI.Quality=1` (풀해상도 픽셀당 1레이) vs Custom 1spp. 참고로 `=3`(에디터 기본)도 함께 측정한다.
4. **패스 단위 측정:** Graphics Queue 전체 시간 외에 `stat gpu`의 패스 단위 항목도 비교한다. UE는 SSGI 트레이스 + `DiffuseIndirectDenoiser`, 나는 `Custom_SSGI Total`. 가능하면 같은 카메라에서 Nsight 캡처한다.
5. **품질 비교 기준:** 같은 카메라에서 Lumen을 레퍼런스로 두고 스크린샷 차이(시각 비교, 가능하면 PSNR/SSIM)를 본다. 정적 수렴 후 1장, 카메라 이동 직후 1장.

---

## 6. 재측정 (v2 파이프라인, 2026-12)

5장 프로토콜을 측정 하네스로 적용했다. 현재 기본값(하프 해상도, à-trous 4회, 다중 바운스)으로 쟀다.

### 6.1 조건

- 같은 카메라: 입력 잠금, FOV 70. 박스 바깥이 보이면 빨간 파이어플라이가 늘어서 박스 안만 보이게 줌인했다.
- 1920x1080 창, TSR 렌더 해상도 1400x788, RTX 4070 Ti SUPER, VSync 끔. 워밍업 600프레임 뒤 ProfileGPU 9회 중앙값.
- 맵의 포스트 프로세스 볼륨이 GI 방식을 덮어써서(`bOverride_DynamicGlobalIlluminationMethod`) `r.DynamicGlobalIlluminationMethod`는 무시된다. 하네스가 볼륨 설정을 직접 바꾼다(`--gi`).
- 반사는 모든 모드에서 SSR(볼륨 설정).
- UE SSGI는 Epic 기본(`r.SSGI.Quality=3`: 하프 해상도 픽셀당 16레이)과 레이 예산을 맞춘 `Quality=1`(픽셀당 4레이 = 풀 해상도 픽셀당 1레이)을 둘 다 쟀다. Custom은 하프 해상도 픽셀당 1레이다.

### 6.2 비용 (GI 관련 패스, ms)

| 모드 | Graphics GI 패스 | Async compute | 대체되는 패스 | No GI 대비 |
|---|---:|---:|---|---:|
| No GI | - | - | (SSAO 0.10 + DFAO 0.19 실행) | - |
| Custom | 0.43 | - | 없음 | +0.43 |
| UE SSGI Q1 | 0.18 (SSGI 0.04, 디노이저 0.05, 합성 0.04, SceneColorReduction 0.03) | - | SSAO -0.10 | +0.08 |
| UE SSGI Q3 (Epic) | 0.45 (0.24~0.88, 트레이스가 흔들림) | - | SSAO -0.10 | +0.35 |
| Lumen | 0.25 (씬 업데이트, 프로브 합성, RT 씬) | +1.46 | SSAO -0.10, DFAO -0.17 | Graphics 약 0, Async +1.46 |

- 프레임 전체 시간은 같은 모드끼리도 실행마다 최대 1 ms 달라서(No GI 4.21 / 5.21 ms) 비교에 쓰지 않았다. GI 패스는 실행 간 약 0.01 ms 안에서 반복된다. 전체 시간 비교는 Nsight 캡처가 필요하다.
- Lumen 모드에서는 `Lights` 패스도 0.28 → 0.47 ms로 늘었다. 원인은 확인하지 않았다.

### 6.3 해석

- **비용은 UE SSGI Epic과 비슷하다.** 다만 레이당 효율은 UE가 압도적이다. UE 트레이스는 픽셀당 4레이에 0.04 ms, 내 레이 마칭은 1레이에 0.19 ms로 레이당 약 20배다.
  - UE: HZB mip을 타고 8스텝(`CONFIG_RAY_STEPS`, Q4는 12), 컴퓨트 셰이더(`SSRTDiffuseIndirect.usf`).
  - 나: 풀 해상도 깊이 버퍼에서 선형 40스텝, 픽셀 셰이더.
  - 4장에서 HZB 트레이싱(후보 C)을 "정확도 실험"으로 뒤로 미뤘는데, 측정해 보니 **성능상 가장 큰 개선 여지**다. 앞서 인용한 "약 3배 느리다"는 Lumen의 계층 HZB 순회를 고정 스텝 방식과 비교한 평가다. UE SSGI는 그 고정 스텝 쪽(8스텝 + 멀어질수록 거친 mip 샘플링)이라 빠르다. 내가 따라갈 1차 목표도 이쪽이다.
- **화질:**
  - 천장(간접광만 받는 면): Custom(sRGB 평균 125, 118, 129)이 Lumen(114, 107, 102)과 밝기·톤이 비슷하고 매끈하다. UE SSGI는 어둡고 파랗고(69, 64, 110), Q3에서도 입자 노이즈가 보인다.
  - 조각상: Custom과 UE SSGI는 옆벽의 초록/빨강 번짐이 보이고, Lumen은 무채색으로 밝힌다.
  - 바닥 그림자: UE SSGI는 파란 톤이 강하다.
- **트레이드오프:** 1레이로 매끈한 이유는 SVGF와 긴 시간 누적(α 하한 0.02, 약 50프레임 창)이다. 대신 조명 변화에 대한 반응이 UE(레이를 늘리고 히스토리를 짧게)보다 느리다. 같은 문제를 반대 축으로 푼 선택이다(4장 후보 E 설명과 같다).
- **면접 답변 요지:** "UE에 SSGI가 있는데 왜?"
  - 플러그인이라 삽입 위치가 포스트프로세스다. 그 제약을 이번 프레임 직접광과 지난 프레임 GI의 하이브리드 다중 바운스로 활용했다.
  - 같은 비용(UE Epic과 비슷)에서 더 적은 레이로 더 매끈하고 Lumen에 가까운 결과를 낸다.
  - 레이당 효율은 UE가 앞선다. 원인(HZB, 스텝 수, CS)을 데이터로 알고 있고, 다음 개선 대상이다.

### 6.4 UE SSGI가 어둡고 파란 이유: Karis 가중 평균

영역별 이미지 오차(`Tools/compare_gi_images.py`, Lumen 기준)에서 UE SSGI는 간접광 영역이 어둡고 색이 치우쳤다. 천장 밝기는 Lumen의 0.59배이고 sRGB 평균은 (68, 62, 104)다. Lumen은 (117, 111, 107)이다. 레이 마칭 구조만 보면 Custom보다 정확해야 할 것 같은데, 원인은 레이가 아니라 **샘플을 평균 내는 방식**에 있는 것으로 보인다. 아래는 소스와 측정 데이터에서 추론한 것이고, 엔진 셰이더를 바꿔 확인한 실험은 아니다.

- **소스:** `SSRTDiffuseIndirect.usf`
  - 레이가 2개 이상이면(Quality 1~4 전부) `CONFIG_KARIS_WEIGHTING 1`이다(77행).
  - 각 hit 색을 `c / (1 + 휘도(c))`로 압축해서 더하고(492행), 레이 수로 나눈 평균을 `/(1 − 휘도)`로 되돌린다(569행).
- **효과 1, 어두워짐:** 압축한 공간에서 평균을 내므로 밝은 샘플일수록 덜 반영되고, 결과는 항상 실제 평균 이하다. 천장의 주 광원은 스포트라이트를 받은 흰 바닥으로, 휘도가 가장 커서 가장 많이 눌린다.
- **효과 2, 파래짐:** 휘도 가중치가 G 0.72, R 0.21, B 0.07이다. 초록과 흰색 샘플은 크게 눌리고 파란 샘플은 거의 그대로 남는다. 측정값도 UE SSGI의 간접광 영역에서 모두 B > R > G로, 가중치의 정반대 순서다.

| | 천장 (R, G, B) | 바닥 그림자 (R, G, B) |
|---|---|---|
| UE SSGI Q3 | 68, 62, **104** | 78, **33**, 129 |
| Lumen | 117, 111, 107 | 54, 53, 52 |

- **예시 계산** (측정값이 아니라 가정한 값): 천장 픽셀의 레이가 흰 바닥(4, 4, 4)에 30%, 파란 벽에 25%, 빨강·초록 벽에 각 20% 맞고, 5%는 빗나간다고 하자.
  - 실제 평균은 (1.51, 1.52, 1.71), Karis 평균은 (0.85, 0.72, 1.16)이다.
  - 밝기는 51%로 줄고, B/G 비율은 1.12에서 1.61로 올라간다. 측정 결과(밝기 0.59배, 파란 톤)와 방향이 같다.
- **배제한 것:**
  - SSGI의 AO가 GI를 다시 어둡게 하지는 않는다. 합성 단계에서 SSGI 경로는 `DiffuseOcclusion = 1`이다(`DiffuseIndirectComposite.usf` `GetShadingOcclusion`).
  - 미스를 0으로 처리하는 건 Custom과 같다.
  - 8스텝 HZB 마칭이 hit을 더 놓치면 어두워질 수는 있지만, 색을 치우치게 하지는 않는다.
- **왜 이렇게 설계했나:** UE는 픽셀당 4~16레이에 짧은 히스토리를 쓴다. 레이 하나가 밝은 바닥을 맞추면 파이어플라이가 되는데, Karis 가중은 이를 누르는 대신 편향(어두움, 색 치우침)을 받아들인다. Custom은 편향 없는 평균에 긴 시간 누적과 분산 기반 SVGF를 써서 정답 쪽으로 수렴한다. 그 대가가 조각상의 빨간 파이어플라이로, 바로 Karis 가중이 지우는 종류의 노이즈다.
- **면접 답변 요지:** "UE SSGI는 편향을 받아들이고 노이즈를 줄였고, 나는 편향 없는 평균을 택하고 노이즈를 필터와 누적으로 처리했다. 그 차이가 천장 오차(MAE 46.1 vs 18.9)와 파이어플라이로 나타난다."
- **확인 방법:** 엔진 셰이더에서 `CONFIG_KARIS_WEIGHTING`을 0으로 바꾸고 UE SSGI 두 모드만 다시 측정한다. 전역 셰이더를 다시 컴파일해야 한다.
