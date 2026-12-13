#include "CustomSSGIViewExtension.h"
#include "ScreenPass.h"
#include "PostProcess/PostProcessMaterialInputs.h"

// 셰이더 바인딩용 핵심 헤더
#include "GlobalShader.h"
#include "ShaderParameterStruct.h"
#include "PixelShaderUtils.h"

// Inputs.SceneTextures(G-Buffer 등)를 읽기 위한 헤더
#include "SceneTextureParameters.h"

#include "SceneView.h"

// FViewInfo (PreExposure 접근용, Renderer Private 헤더)
#include "SceneRendering.h"

DECLARE_GPU_STAT_NAMED(Stat_CustomSSGI, TEXT("Custom_SSGI Total"));

// ================== 런타임 튜닝용 콘솔 변수 (r.CustomSSGI.*) ==================
static TAutoConsoleVariable<int32> CVarCustomSSGIEnable(
	TEXT("r.CustomSSGI.Enable"), 1,
	TEXT("Enable the custom SSGI pipeline. 0: off, 1: on"),
	ECVF_RenderThreadSafe);

static TAutoConsoleVariable<float> CVarCustomSSGIMaxRayLength(
	TEXT("r.CustomSSGI.MaxRayLength"), 2000.0f,
	TEXT("Maximum screen-space trace distance in world units (cm). Default 2000 (20 m)."),
	ECVF_RenderThreadSafe);

static TAutoConsoleVariable<int32> CVarCustomSSGIMaxSteps(
	TEXT("r.CustomSSGI.MaxSteps"), 40,
	TEXT("Number of ray marching steps per pixel. Default 40."),
	ECVF_RenderThreadSafe);

static TAutoConsoleVariable<float> CVarCustomSSGIDiffuseAlpha(
	TEXT("r.CustomSSGI.Temporal.DiffuseAlpha"), 0.02f,
	TEXT("Temporal blend weight for diffuse GI (0..1). Lower accumulates longer but reacts slower to lighting changes. ")
	TEXT("With r.CustomSSGI.Temporal.Adaptive=1 this is the floor of the adaptive 1/N weight; ")
	TEXT("otherwise it is used as a fixed weight. Default 0.02 (~50 frame window, half-life ~35 frames). ")
	TEXT("Before the SVGF filter this had to be 0.0025 to hide 1spp noise; the variance-guided ")
	TEXT("spatial filter now absorbs the extra noise of a shorter window."),
	ECVF_RenderThreadSafe);

static TAutoConsoleVariable<int32> CVarCustomSSGIAdaptiveTemporal(
	TEXT("r.CustomSSGI.Temporal.Adaptive"), 1,
	TEXT("Per-pixel history length based temporal weight.\n")
	TEXT(" 0: fixed weight (legacy) - freshly reset pixels keep first-frame noise for hundreds of frames\n")
	TEXT(" 1: weight = max(1/N, floor), N = accumulated frames - running average until the floor is reached (default)"),
	ECVF_RenderThreadSafe);

static TAutoConsoleVariable<int32> CVarCustomSSGIAtrousIterations(
	TEXT("r.CustomSSGI.Atrous.Iterations"), 4,
	TEXT("Number of a-trous wavelet iterations (step 1, 2, 4, ...). 4 covers 33x33 trace pixels ")
	TEXT("(66x66 screen pixels at half resolution; 5 iterations reached 130x130 and over-blurred). ")
	TEXT("0 disables spatial filtering (temporal accumulation only). Default 4."),
	ECVF_RenderThreadSafe);

static TAutoConsoleVariable<float> CVarCustomSSGIPhiLuminance(
	TEXT("r.CustomSSGI.Atrous.PhiLuminance"), 4.0f,
	TEXT("Luminance edge-stopping strength in standard deviations. Higher blurs more across lighting ")
	TEXT("differences; lower keeps more detail but leaves more noise. Default 4 (SVGF paper)."),
	ECVF_RenderThreadSafe);

static TAutoConsoleVariable<float> CVarCustomSSGIMultiBounce(
	TEXT("r.CustomSSGI.MultiBounce"), 1.0f,
	TEXT("Weight of extra bounces (0..1). At each ray hit, adds the GI that the hit surface received last frame ")
	TEXT("(reprojected from the history, times the hit albedo) to the current frame's scene color. ")
	TEXT("Bounces accumulate one per frame through the history. 0: single bounce. Default 1."),
	ECVF_RenderThreadSafe);

static TAutoConsoleVariable<int32> CVarCustomSSGIHalfRes(
	TEXT("r.CustomSSGI.HalfRes"), 1,
	TEXT("Trace and denoise resolution.\n")
	TEXT(" 0: full resolution\n")
	TEXT(" 1: half resolution (1/4 of the pixels) with a joint bilateral upsample at composite (default).\n")
	TEXT("    Lighting is demodulated, so albedo/texture detail stays at full resolution."),
	ECVF_RenderThreadSafe);

static TAutoConsoleVariable<int32> CVarCustomSSGIDebugView(
	TEXT("r.CustomSSGI.DebugView"), 0,
	TEXT("Debug visualization of the SSGI pipeline (output only, history keeps updating).\n")
	TEXT(" 0: off\n")
	TEXT(" 1: raw ray march output (1spp, before denoising, albedo applied)\n")
	TEXT(" 2: denoised GI only (no scene color, albedo applied)\n")
	TEXT(" 3: history length (red: just reset -> green: 256+ frames)\n")
	TEXT(" 4: history rejection mask (red: depth mismatch, blue: off-screen, dark green: valid)\n")
	TEXT(" 5: ray hit mask (white: hit, black: miss)\n")
	TEXT(" 6: denoised lighting before albedo modulation (the signal the denoiser works on)\n")
	TEXT(" 7: relative standard deviation fed to the a-trous filter (white: treated as noise, blurred wide)"),
	ECVF_RenderThreadSafe);

// ================== 트레이스 해상도 파라미터 (모든 패스 공유) ==================
// 셰이더의 "Half" 텍스처/좌표는 트레이스 해상도다. r.CustomSSGI.HalfRes=0이면 DownsampleFactor=1로 풀 해상도와 같다.
BEGIN_SHADER_PARAMETER_STRUCT(FCustomSSGIResolutionParameters, )
	SHADER_PARAMETER(int32, DownsampleFactor)
	SHADER_PARAMETER(FIntPoint, HalfViewRectMin)
	SHADER_PARAMETER(FIntPoint, HalfViewRectMax)       // 양끝 포함
	SHADER_PARAMETER(FVector2f, FullToHalfUV)
	SHADER_PARAMETER(FVector4f, HalfBilinearUVMinMax)
END_SHADER_PARAMETER_STRUCT()

// ================== Pass 1: 레이 마칭 (MainPS) ==================
class FCustomSSGIShaderPS : public FGlobalShader
{
	DECLARE_GLOBAL_SHADER(FCustomSSGIShaderPS);
	SHADER_USE_PARAMETER_STRUCT(FCustomSSGIShaderPS, FGlobalShader);

	BEGIN_SHADER_PARAMETER_STRUCT(FParameters, )
		// 카메라(View) 유니폼 버퍼 (깊이/위치 재구성에 사용)
		SHADER_PARAMETER_STRUCT_REF(FViewUniformShaderParameters, View)

		// 엔진이 관리하는 씬 텍스처(G-Buffer) 묶음
		SHADER_PARAMETER_STRUCT_INCLUDE(FSceneTextureShaderParameters, SceneTextures)
		SHADER_PARAMETER_STRUCT_INCLUDE(FCustomSSGIResolutionParameters, Resolution)

		// 현재 렌더링 중인 씬 컬러 (히트 지점 radiance 샘플링용)
		SHADER_PARAMETER_RDG_TEXTURE(Texture2D, MySceneColor)
		SHADER_PARAMETER_SAMPLER(SamplerState, MySceneColorSampler)

		// 다중 바운스: 히트 지점의 지난 프레임 GI (재투영 + 깊이 검사)
		SHADER_PARAMETER_RDG_TEXTURE(Texture2D, HistoryDiffuseTexture)
		SHADER_PARAMETER_RDG_TEXTURE(Texture2D, HistoryMetaTexture)
		SHADER_PARAMETER_SAMPLER(SamplerState, CommonSampler)
		SHADER_PARAMETER(float, HistoryPreExposureCorrection)
		SHADER_PARAMETER(float, MultiBounceWeight)

		// CVar 기반 튜닝 파라미터
		SHADER_PARAMETER(float, MaxRayLength)
		SHADER_PARAMETER(int32, MaxSteps)

		RENDER_TARGET_BINDING_SLOTS()
	END_SHADER_PARAMETER_STRUCT()
};
IMPLEMENT_GLOBAL_SHADER(FCustomSSGIShaderPS, "/Plugin/CustomSSGI/CustomSSGI.usf", "MainPS", SF_Pixel);


// ================== Pass 2: 시간 누적 (TemporalPS) ==================
class FCustomSSGITemporalPS : public FGlobalShader
{
	DECLARE_GLOBAL_SHADER(FCustomSSGITemporalPS);
	SHADER_USE_PARAMETER_STRUCT(FCustomSSGITemporalPS, FGlobalShader);

	BEGIN_SHADER_PARAMETER_STRUCT(FParameters, )
		SHADER_PARAMETER_STRUCT_REF(FViewUniformShaderParameters, View)
		SHADER_PARAMETER_STRUCT_INCLUDE(FSceneTextureShaderParameters, SceneTextures)
		SHADER_PARAMETER_STRUCT_INCLUDE(FCustomSSGIResolutionParameters, Resolution)

		SHADER_PARAMETER_RDG_TEXTURE(Texture2D, HalfDepthTexture)
		SHADER_PARAMETER_RDG_TEXTURE(Texture2D, NoisyDiffuseTexture)
		SHADER_PARAMETER_RDG_TEXTURE(Texture2D, HistoryDiffuseTexture)
		SHADER_PARAMETER_RDG_TEXTURE(Texture2D, HistoryMetaTexture)
		SHADER_PARAMETER_SAMPLER(SamplerState, CommonSampler)

		SHADER_PARAMETER(float, DiffuseTemporalAlpha)
		SHADER_PARAMETER(int32, AdaptiveTemporal)
		SHADER_PARAMETER(float, HistoryPreExposureCorrection)

		RENDER_TARGET_BINDING_SLOTS()
	END_SHADER_PARAMETER_STRUCT()
};
IMPLEMENT_GLOBAL_SHADER(FCustomSSGITemporalPS, "/Plugin/CustomSSGI/CustomSSGI.usf", "TemporalPS", SF_Pixel);


// ================== Pass 3: 분산 추정 (VariancePS) ==================
class FCustomSSGIVariancePS : public FGlobalShader
{
	DECLARE_GLOBAL_SHADER(FCustomSSGIVariancePS);
	SHADER_USE_PARAMETER_STRUCT(FCustomSSGIVariancePS, FGlobalShader);

	BEGIN_SHADER_PARAMETER_STRUCT(FParameters, )
		SHADER_PARAMETER_STRUCT_REF(FViewUniformShaderParameters, View)
		SHADER_PARAMETER_STRUCT_INCLUDE(FSceneTextureShaderParameters, SceneTextures)
		SHADER_PARAMETER_STRUCT_INCLUDE(FCustomSSGIResolutionParameters, Resolution)

		SHADER_PARAMETER_RDG_TEXTURE(Texture2D, HalfDepthTexture)
		SHADER_PARAMETER_RDG_TEXTURE(Texture2D, IntegratedTexture)
		SHADER_PARAMETER_RDG_TEXTURE(Texture2D, CurrentMetaTexture)
		SHADER_PARAMETER_RDG_TEXTURE(Texture2D, PackedNormalTexture)

		RENDER_TARGET_BINDING_SLOTS()
	END_SHADER_PARAMETER_STRUCT()
};
IMPLEMENT_GLOBAL_SHADER(FCustomSSGIVariancePS, "/Plugin/CustomSSGI/CustomSSGI.usf", "VariancePS", SF_Pixel);


// ================== Pass 4: à-trous 웨이블릿 필터 (AtrousPS, 반복) ==================
class FCustomSSGIAtrousPS : public FGlobalShader
{
	DECLARE_GLOBAL_SHADER(FCustomSSGIAtrousPS);
	SHADER_USE_PARAMETER_STRUCT(FCustomSSGIAtrousPS, FGlobalShader);

	BEGIN_SHADER_PARAMETER_STRUCT(FParameters, )
		SHADER_PARAMETER_STRUCT_REF(FViewUniformShaderParameters, View)
		SHADER_PARAMETER_STRUCT_INCLUDE(FSceneTextureShaderParameters, SceneTextures)
		SHADER_PARAMETER_STRUCT_INCLUDE(FCustomSSGIResolutionParameters, Resolution)

		SHADER_PARAMETER_RDG_TEXTURE(Texture2D, HalfDepthTexture)
		SHADER_PARAMETER_RDG_TEXTURE(Texture2D, AtrousInputTexture)
		SHADER_PARAMETER_RDG_TEXTURE(Texture2D, PackedNormalTexture)

		SHADER_PARAMETER(int32, AtrousStepSize)
		SHADER_PARAMETER(float, PhiLuminance)

		RENDER_TARGET_BINDING_SLOTS()
	END_SHADER_PARAMETER_STRUCT()
};
IMPLEMENT_GLOBAL_SHADER(FCustomSSGIAtrousPS, "/Plugin/CustomSSGI/CustomSSGI.usf", "AtrousPS", SF_Pixel);


// ================== Pass 5: 합성 + 디버그 뷰 (CompositePS) ==================
class FCustomSSGICompositePS : public FGlobalShader
{
	DECLARE_GLOBAL_SHADER(FCustomSSGICompositePS);
	SHADER_USE_PARAMETER_STRUCT(FCustomSSGICompositePS, FGlobalShader);

	BEGIN_SHADER_PARAMETER_STRUCT(FParameters, )
		SHADER_PARAMETER_STRUCT_REF(FViewUniformShaderParameters, View)
		SHADER_PARAMETER_STRUCT_INCLUDE(FSceneTextureShaderParameters, SceneTextures)
		SHADER_PARAMETER_STRUCT_INCLUDE(FCustomSSGIResolutionParameters, Resolution)

		// 원본 화면 (최종 합성용)
		SHADER_PARAMETER_RDG_TEXTURE(Texture2D, MySceneColor)
		SHADER_PARAMETER_SAMPLER(SamplerState, MySceneColorSampler)

		// 하프 해상도 결과 + 업샘플용 하프 해상도 기하
		SHADER_PARAMETER_RDG_TEXTURE(Texture2D, FilteredTexture)
		SHADER_PARAMETER_RDG_TEXTURE(Texture2D, HalfDepthTexture)
		SHADER_PARAMETER_RDG_TEXTURE(Texture2D, PackedNormalTexture)

		// 디버그 뷰 전용 입력
		SHADER_PARAMETER_RDG_TEXTURE(Texture2D, NoisyDiffuseTexture)
		SHADER_PARAMETER_RDG_TEXTURE(Texture2D, CurrentMetaTexture)
		SHADER_PARAMETER_RDG_TEXTURE(Texture2D, HistoryMetaTexture)
		SHADER_PARAMETER_RDG_TEXTURE(Texture2D, VarianceTexture)
		SHADER_PARAMETER_SAMPLER(SamplerState, CommonSampler)

		SHADER_PARAMETER(int32, DebugView)

		RENDER_TARGET_BINDING_SLOTS()
	END_SHADER_PARAMETER_STRUCT()
};
IMPLEMENT_GLOBAL_SHADER(FCustomSSGICompositePS, "/Plugin/CustomSSGI/CustomSSGI.usf", "CompositePS", SF_Pixel);


// 생성자 (부모 클래스에 AutoRegister를 넘겨줘야 엔진에 정상 등록됨)
FCustomSSGIViewExtension::FCustomSSGIViewExtension(const FAutoRegister& AutoRegister)
	: FSceneViewExtensionBase(AutoRegister)
{
}

// 렌더 패스 구독: DOF 직전 단계에 SSGI 패스 체인을 삽입한다
void FCustomSSGIViewExtension::SubscribeToPostProcessingPass(EPostProcessingPass PassId, const FSceneView& InView, FPostProcessingPassDelegateArray& InOutPassCallbacks, bool bIsPassEnabled)
{
	if (PassId == EPostProcessingPass::BeforeDOF)
	{
		// r.CustomSSGI.Enable 0 이면 패스를 등록하지 않고, 히스토리도 비워서
		// 재활성화 시 이전 프레임 잔상이 남지 않게 한다.
		if (CVarCustomSSGIEnable.GetValueOnRenderThread() == 0)
		{
			ViewHistories.Empty();
			return;
		}

		InOutPassCallbacks.Add(
			FAfterPassCallbackDelegate::CreateLambda(
				[this](FRDGBuilder& GraphBuilder, const FSceneView& View, const FPostProcessMaterialInputs& Inputs)
				{
					// GPU 프로파일링: stat gpu 항목 + GPU Visualizer 이벤트 그룹
					RDG_GPU_STAT_SCOPE(GraphBuilder, Stat_CustomSSGI);
					RDG_EVENT_SCOPE(GraphBuilder, "Custom_SSGI Pipeline");

					FScreenPassTexture SceneColor = Inputs.ReturnUntouchedSceneColorForPostProcessing(GraphBuilder);
					const FIntRect ViewRect = SceneColor.ViewRect;
					FGlobalShaderMap* ShaderMap = GetGlobalShaderMap(View.GetFeatureLevel());

					// 트레이스 해상도: 레이 마칭부터 à-trous까지 하프 해상도(픽셀 1/4)로 돌리고 합성에서 업샘플한다.
					// 알베도를 분리해 두었으므로 저해상도로 다루는 건 부드러운 조명 L뿐이다.
					const int32 DownsampleFactor = CVarCustomSSGIHalfRes.GetValueOnRenderThread() != 0 ? 2 : 1;
					const FIntPoint FullExtent = SceneColor.Texture->Desc.Extent;
					const FIntPoint HalfExtent = FIntPoint::DivideAndRoundUp(FullExtent, DownsampleFactor);
					const FIntRect HalfViewRect(ViewRect.Min / DownsampleFactor, FIntPoint::DivideAndRoundUp(ViewRect.Max, DownsampleFactor));

					FCustomSSGIResolutionParameters ResolutionParams;
					ResolutionParams.DownsampleFactor = DownsampleFactor;
					ResolutionParams.HalfViewRectMin = HalfViewRect.Min;
					ResolutionParams.HalfViewRectMax = HalfViewRect.Max - FIntPoint(1, 1);
					// 풀 해상도 버퍼 UV -> 하프 해상도 버퍼 UV (버퍼 크기가 홀수면 1이 아니다)
					ResolutionParams.FullToHalfUV = FVector2f(
						float(FullExtent.X) / float(DownsampleFactor * HalfExtent.X),
						float(FullExtent.Y) / float(DownsampleFactor * HalfExtent.Y));
					ResolutionParams.HalfBilinearUVMinMax = FVector4f(
						(HalfViewRect.Min.X + 0.5f) / HalfExtent.X, (HalfViewRect.Min.Y + 0.5f) / HalfExtent.Y,
						(HalfViewRect.Max.X - 0.5f) / HalfExtent.X, (HalfViewRect.Max.Y - 0.5f) / HalfExtent.Y);

					// GI/중간 결과 텍스처 Desc (트레이스 해상도). 씬 컬러 포맷에 기대지 않고 FP16 RGBA로 명시한다
					// (알파에 분산/깊이 등을 저장하므로 알파 채널이 없는 R11G11B10이면 안 된다).
					const FRDGTextureDesc Desc = FRDGTextureDesc::Create2D(
						HalfExtent, PF_FloatRGBA, FClearValueBinding::Black,
						TexCreate_RenderTargetable | TexCreate_ShaderResource);

					// 패킹된 노멀 Desc (R10G10B10A2: 탭당 4바이트)
					const FRDGTextureDesc NormalDesc = FRDGTextureDesc::Create2D(
						HalfExtent, PF_A2B10G10R10, FClearValueBinding::Black,
						TexCreate_RenderTargetable | TexCreate_ShaderResource);

					// 대표 픽셀의 뷰 깊이 Desc (cm, FP32: 위치 복원 정밀도 유지)
					const FRDGTextureDesc DepthDesc = FRDGTextureDesc::Create2D(
						HalfExtent, PF_R32_FLOAT, FClearValueBinding::Black,
						TexCreate_RenderTargetable | TexCreate_ShaderResource);

					// 합성 결과 Desc (풀 해상도)
					const FRDGTextureDesc FullDesc = FRDGTextureDesc::Create2D(
						FullExtent, PF_FloatRGBA, FClearValueBinding::Black,
						TexCreate_RenderTargetable | TexCreate_ShaderResource);

					// 이 뷰의 히스토리 슬롯 (없으면 생성)
					const uint32 ViewKey = View.GetViewKey();
					TUniquePtr<FViewHistory>& HistorySlot = ViewHistories.FindOrAdd(ViewKey);
					if (!HistorySlot)
					{
						HistorySlot = MakeUnique<FViewHistory>();
					}
					FViewHistory* History = HistorySlot.Get();
					History->LastUsedFrame = GFrameCounterRenderThread;

					// 오래 사용되지 않은 뷰(닫힌 PIE 뷰포트 등)의 히스토리는 정리해서
					// GPU 메모리가 새지 않게 한다.
					for (auto It = ViewHistories.CreateIterator(); It; ++It)
					{
						if (It->Value->LastUsedFrame + 300 < GFrameCounterRenderThread)
						{
							It.RemoveCurrent();
						}
					}

					// 카메라 컷이면 이전 샷의 히스토리는 의미가 없으므로 버린다.
					// (깊이 검사를 우연히 통과한 픽셀에 이전 샷의 GI가 남는 것을 방지)
					const bool bResetHistory = View.bCameraCut;

					// 히스토리 버퍼 가져오기 (없거나, 해상도가 바뀌었거나, 컷이면 검은색 더미로 리셋)
					auto GetHistoryOrBlack = [&](const TRefCountPtr<IPooledRenderTarget>& Pooled, const TCHAR* DummyName)
					{
						if (!bResetHistory && Pooled.IsValid() && Pooled->GetDesc().Extent == Desc.Extent)
						{
							return GraphBuilder.RegisterExternalTexture(Pooled);
						}
						FRDGTextureRef Dummy = GraphBuilder.CreateTexture(Desc, DummyName);
						AddClearRenderTargetPass(GraphBuilder, Dummy, FLinearColor::Black);
						return Dummy;
					};
					FRDGTextureRef HistoryDiffuse = GetHistoryOrBlack(History->Diffuse, TEXT("DummyHistoryDiffuse"));
					FRDGTextureRef HistoryMeta = GetHistoryOrBlack(History->Meta, TEXT("DummyHistoryMeta"));

					// 히스토리는 기록 당시 PreExposure 단위로 저장되어 있으므로 현재 단위로 환산할 비율을 구한다.
					// 포스트프로세스 콜백의 View는 렌더러 내부의 FViewInfo다.
					const float CurrentPreExposure = static_cast<const FViewInfo&>(View).PreExposure;
					const float HistoryPreExposureCorrection = (History->PreExposure > 0.0f)
						? CurrentPreExposure / History->PreExposure
						: 1.0f;

					// 모든 패스가 공유하는 씬 텍스처 파라미터와 샘플러
					FSceneTextureShaderParameters SceneTextureParams = CreateSceneTextureShaderParameters(GraphBuilder, View, ESceneTextureSetupMode::All);
					FRHISamplerState* BilinearClampSampler = TStaticSamplerState<SF_Bilinear, AM_Clamp, AM_Clamp, AM_Clamp>::GetRHI();

					// ==========================================
					// Pass 1: 레이 마칭 (1spp 노이즈 L + 대표 픽셀의 패킹된 노멀/깊이)
					// ==========================================
					FRDGTextureRef NoisyDiffuse = GraphBuilder.CreateTexture(Desc, TEXT("CustomSSGI_NoisyDiffuse"));
					FRDGTextureRef PackedNormal = GraphBuilder.CreateTexture(NormalDesc, TEXT("CustomSSGI_PackedNormal"));
					FRDGTextureRef HalfDepth = GraphBuilder.CreateTexture(DepthDesc, TEXT("CustomSSGI_HalfDepth"));
					{
						FCustomSSGIShaderPS::FParameters* Params = GraphBuilder.AllocParameters<FCustomSSGIShaderPS::FParameters>();
						Params->RenderTargets[0] = FRenderTargetBinding(NoisyDiffuse, ERenderTargetLoadAction::ENoAction);
						Params->RenderTargets[1] = FRenderTargetBinding(PackedNormal, ERenderTargetLoadAction::ENoAction);
						Params->RenderTargets[2] = FRenderTargetBinding(HalfDepth, ERenderTargetLoadAction::ENoAction);
						Params->View = View.ViewUniformBuffer;
						Params->SceneTextures = SceneTextureParams;
						Params->Resolution = ResolutionParams;
						Params->MySceneColor = SceneColor.Texture;
						Params->MySceneColorSampler = BilinearClampSampler;
						Params->MaxRayLength = FMath::Max(CVarCustomSSGIMaxRayLength.GetValueOnRenderThread(), 1.0f);
						Params->MaxSteps = FMath::Clamp(CVarCustomSSGIMaxSteps.GetValueOnRenderThread(), 1, 256);
						Params->HistoryDiffuseTexture = HistoryDiffuse;
						Params->HistoryMetaTexture = HistoryMeta;
						Params->CommonSampler = BilinearClampSampler;
						Params->HistoryPreExposureCorrection = HistoryPreExposureCorrection;
						Params->MultiBounceWeight = FMath::Clamp(CVarCustomSSGIMultiBounce.GetValueOnRenderThread(), 0.0f, 1.0f);

						TShaderMapRef<FCustomSSGIShaderPS> PixelShader(ShaderMap);
						FPixelShaderUtils::AddFullscreenPass(GraphBuilder, ShaderMap,
							RDG_EVENT_NAME("CustomSSGI_RayMarch"), PixelShader, Params, HalfViewRect);
					}

					// ==========================================
					// Pass 2: 시간 누적 (누적 L + 분산, 메타)
					// ==========================================
					FRDGTextureRef Integrated = GraphBuilder.CreateTexture(Desc, TEXT("CustomSSGI_Integrated"));
					FRDGTextureRef CurrentMeta = GraphBuilder.CreateTexture(Desc, TEXT("CustomSSGI_Meta"));
					{
						FCustomSSGITemporalPS::FParameters* Params = GraphBuilder.AllocParameters<FCustomSSGITemporalPS::FParameters>();
						Params->RenderTargets[0] = FRenderTargetBinding(Integrated, ERenderTargetLoadAction::ENoAction);
						Params->RenderTargets[1] = FRenderTargetBinding(CurrentMeta, ERenderTargetLoadAction::ENoAction);
						Params->View = View.ViewUniformBuffer;
						Params->SceneTextures = SceneTextureParams;
						Params->Resolution = ResolutionParams;
						Params->HalfDepthTexture = HalfDepth;
						Params->NoisyDiffuseTexture = NoisyDiffuse;
						Params->HistoryDiffuseTexture = HistoryDiffuse;
						Params->HistoryMetaTexture = HistoryMeta;
						Params->CommonSampler = BilinearClampSampler;
						Params->DiffuseTemporalAlpha = FMath::Clamp(CVarCustomSSGIDiffuseAlpha.GetValueOnRenderThread(), 0.0f, 1.0f);
						Params->AdaptiveTemporal = CVarCustomSSGIAdaptiveTemporal.GetValueOnRenderThread();
						Params->HistoryPreExposureCorrection = HistoryPreExposureCorrection;

						TShaderMapRef<FCustomSSGITemporalPS> PixelShader(ShaderMap);
						FPixelShaderUtils::AddFullscreenPass(GraphBuilder, ShaderMap,
							RDG_EVENT_NAME("CustomSSGI_Temporal"), PixelShader, Params, HalfViewRect);
					}

					// ==========================================
					// Pass 3: 분산 추정 (히스토리가 짧은 픽셀은 공간적으로)
					// ==========================================
					FRDGTextureRef VarianceOut = GraphBuilder.CreateTexture(Desc, TEXT("CustomSSGI_Variance"));
					{
						FCustomSSGIVariancePS::FParameters* Params = GraphBuilder.AllocParameters<FCustomSSGIVariancePS::FParameters>();
						Params->RenderTargets[0] = FRenderTargetBinding(VarianceOut, ERenderTargetLoadAction::ENoAction);
						Params->View = View.ViewUniformBuffer;
						Params->SceneTextures = SceneTextureParams;
						Params->Resolution = ResolutionParams;
						Params->HalfDepthTexture = HalfDepth;
						Params->IntegratedTexture = Integrated;
						Params->CurrentMetaTexture = CurrentMeta;
						Params->PackedNormalTexture = PackedNormal;

						TShaderMapRef<FCustomSSGIVariancePS> PixelShader(ShaderMap);
						FPixelShaderUtils::AddFullscreenPass(GraphBuilder, ShaderMap,
							RDG_EVENT_NAME("CustomSSGI_Variance"), PixelShader, Params, HalfViewRect);
					}

					// ==========================================
					// Pass 4: à-trous 반복 (탭 간격 1, 2, 4, ...)
					// ==========================================
					// 1회차 출력을 다음 프레임 색 히스토리로 쓴다 (SVGF 논문 방식):
					// 살짝 걸러진 값을 누적해서 시간적으로 더 안정적이고, 넓게 퍼진 뒤쪽 반복은 히스토리에 섞지 않는다.
					const int32 Iterations = FMath::Clamp(CVarCustomSSGIAtrousIterations.GetValueOnRenderThread(), 0, 6);
					const float PhiLuminance = FMath::Max(CVarCustomSSGIPhiLuminance.GetValueOnRenderThread(), 0.01f);

					FRDGTextureRef Filtered = VarianceOut;
					FRDGTextureRef ColorHistoryOut = Integrated;
					for (int32 Iteration = 0; Iteration < Iterations; ++Iteration)
					{
						FRDGTextureRef AtrousOut = GraphBuilder.CreateTexture(Desc, TEXT("CustomSSGI_Atrous"));

						FCustomSSGIAtrousPS::FParameters* Params = GraphBuilder.AllocParameters<FCustomSSGIAtrousPS::FParameters>();
						Params->RenderTargets[0] = FRenderTargetBinding(AtrousOut, ERenderTargetLoadAction::ENoAction);
						Params->View = View.ViewUniformBuffer;
						Params->SceneTextures = SceneTextureParams;
						Params->Resolution = ResolutionParams;
						Params->HalfDepthTexture = HalfDepth;
						Params->AtrousInputTexture = Filtered;
						Params->PackedNormalTexture = PackedNormal;
						Params->AtrousStepSize = 1 << Iteration;
						Params->PhiLuminance = PhiLuminance;

						TShaderMapRef<FCustomSSGIAtrousPS> PixelShader(ShaderMap);
						FPixelShaderUtils::AddFullscreenPass(GraphBuilder, ShaderMap,
							RDG_EVENT_NAME("CustomSSGI_Atrous(Step %d)", 1 << Iteration), PixelShader, Params, HalfViewRect);

						if (Iteration == 0)
						{
							ColorHistoryOut = AtrousOut;
						}
						Filtered = AtrousOut;
					}

					// ==========================================
					// Pass 5: 합성 (joint bilateral 업샘플 + 알베도 재변조) + 디버그 뷰, 풀 해상도
					// ==========================================
					FRDGTextureRef FinalTexture = GraphBuilder.CreateTexture(FullDesc, TEXT("CustomSSGI_Final"));
					{
						FCustomSSGICompositePS::FParameters* Params = GraphBuilder.AllocParameters<FCustomSSGICompositePS::FParameters>();
						Params->RenderTargets[0] = FRenderTargetBinding(FinalTexture, ERenderTargetLoadAction::ENoAction);
						Params->View = View.ViewUniformBuffer;
						Params->SceneTextures = SceneTextureParams;
						Params->MySceneColor = SceneColor.Texture;
						Params->MySceneColorSampler = BilinearClampSampler;
						Params->Resolution = ResolutionParams;
						Params->FilteredTexture = Filtered;
						Params->HalfDepthTexture = HalfDepth;
						Params->PackedNormalTexture = PackedNormal;
						Params->NoisyDiffuseTexture = NoisyDiffuse;
						Params->CurrentMetaTexture = CurrentMeta;
						Params->HistoryMetaTexture = HistoryMeta;
						Params->VarianceTexture = VarianceOut;
						Params->CommonSampler = BilinearClampSampler;
						Params->DebugView = CVarCustomSSGIDebugView.GetValueOnRenderThread();

						TShaderMapRef<FCustomSSGICompositePS> PixelShader(ShaderMap);
						FPixelShaderUtils::AddFullscreenPass(GraphBuilder, ShaderMap,
							RDG_EVENT_NAME("CustomSSGI_Composite"), PixelShader, Params, ViewRect);
					}

					// 다음 프레임에 쓸 히스토리 저장 (RDG 수명 밖으로 추출)
					// History는 힙(TUniquePtr)에 있으므로 그래프 실행 시점까지 포인터가 안전하다.
					GraphBuilder.QueueTextureExtraction(ColorHistoryOut, &History->Diffuse);
					GraphBuilder.QueueTextureExtraction(CurrentMeta, &History->Meta);
					History->PreExposure = CurrentPreExposure;

					// 합성까지 완료된 최종 텍스처를 다음 포스트 프로세스 단계로 전달
					return FScreenPassTexture(FinalTexture, ViewRect);
				}
			)
		);
	}
}
