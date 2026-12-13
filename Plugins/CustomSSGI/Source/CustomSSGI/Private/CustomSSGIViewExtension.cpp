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
	TEXT("r.CustomSSGI.Temporal.DiffuseAlpha"), 0.0025f,
	TEXT("Temporal blend weight for diffuse GI (0..1). Lower accumulates longer. ")
	TEXT("With r.CustomSSGI.Temporal.Adaptive=1 this is the floor of the adaptive 1/N weight; ")
	TEXT("otherwise it is used as a fixed weight. Default 0.0025 (~400 frames), viable because ")
	TEXT("depth-based history rejection keeps stale history from ghosting."),
	ECVF_RenderThreadSafe);

static TAutoConsoleVariable<int32> CVarCustomSSGIAdaptiveTemporal(
	TEXT("r.CustomSSGI.Temporal.Adaptive"), 1,
	TEXT("Per-pixel history length based temporal weight.\n")
	TEXT(" 0: fixed weight (legacy) - freshly reset pixels keep first-frame noise for hundreds of frames\n")
	TEXT(" 1: weight = max(1/N, floor), N = accumulated frames - running average until the floor is reached (default)"),
	ECVF_RenderThreadSafe);

static TAutoConsoleVariable<float> CVarCustomSSGIClampGamma(
	TEXT("r.CustomSSGI.Temporal.ClampGamma"), 99.0f,
	TEXT("Std-dev multiplier for temporal variance clipping of history. ")
	TEXT("With sparse 1spp GI a tight bound couples history to kernel-scale noise ")
	TEXT("splotches, so the default is intentionally very loose: history is only ")
	TEXT("reset where the neighborhood variance is ~zero (e.g. consistently no hits). ")
	TEXT("Lower to 1-2 for scenes with dynamic lighting to suppress radiance-change ")
	TEXT("ghosting that depth-based rejection cannot detect. <= 0 disables. Default 99."),
	ECVF_RenderThreadSafe);

static TAutoConsoleVariable<int32> CVarCustomSSGIDebugView(
	TEXT("r.CustomSSGI.DebugView"), 0,
	TEXT("Debug visualization of the SSGI pipeline (output only, history keeps updating).\n")
	TEXT(" 0: off\n")
	TEXT(" 1: raw ray march output (1spp, before denoising, albedo applied)\n")
	TEXT(" 2: denoised + accumulated GI only (no scene color, albedo applied)\n")
	TEXT(" 3: history length (red: just reset -> green: 256+ frames)\n")
	TEXT(" 4: history rejection mask (red: depth mismatch, blue: off-screen, dark green: valid)\n")
	TEXT(" 5: ray hit mask (white: hit, black: miss)\n")
	TEXT(" 6: accumulated lighting before albedo modulation (the signal the denoiser works on)"),
	ECVF_RenderThreadSafe);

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

		// 현재 렌더링 중인 씬 컬러 (히트 지점 radiance 샘플링용)
		SHADER_PARAMETER_RDG_TEXTURE(Texture2D, MySceneColor)
		SHADER_PARAMETER_SAMPLER(SamplerState, MySceneColorSampler)

		// CVar 기반 튜닝 파라미터
		SHADER_PARAMETER(float, MaxRayLength)
		SHADER_PARAMETER(int32, MaxSteps)

		RENDER_TARGET_BINDING_SLOTS()
	END_SHADER_PARAMETER_STRUCT()
};

IMPLEMENT_GLOBAL_SHADER(FCustomSSGIShaderPS, "/Plugin/CustomSSGI/CustomSSGI.usf", "MainPS", SF_Pixel);


// ================== Pass 2: 가로 블러 (DenoiseX_PS) ==================
class FCustomSSGIDenoiseXPS : public FGlobalShader
{
	DECLARE_GLOBAL_SHADER(FCustomSSGIDenoiseXPS);
	SHADER_USE_PARAMETER_STRUCT(FCustomSSGIDenoiseXPS, FGlobalShader);

	BEGIN_SHADER_PARAMETER_STRUCT(FParameters, )
		SHADER_PARAMETER_STRUCT_REF(FViewUniformShaderParameters, View)
		SHADER_PARAMETER_STRUCT_INCLUDE(FSceneTextureShaderParameters, SceneTextures)

		SHADER_PARAMETER_RDG_TEXTURE(Texture2D, NoisyDiffuseTexture)

		RENDER_TARGET_BINDING_SLOTS()
	END_SHADER_PARAMETER_STRUCT()
};
IMPLEMENT_GLOBAL_SHADER(FCustomSSGIDenoiseXPS, "/Plugin/CustomSSGI/CustomSSGI.usf", "DenoiseX_PS", SF_Pixel);


// ========== Pass 3: 세로 블러 + 시간적 누적 + 합성 (DenoiseY_PS) ==========
class FCustomSSGIDenoiseYPS : public FGlobalShader
{
	DECLARE_GLOBAL_SHADER(FCustomSSGIDenoiseYPS);
	SHADER_USE_PARAMETER_STRUCT(FCustomSSGIDenoiseYPS, FGlobalShader);

	BEGIN_SHADER_PARAMETER_STRUCT(FParameters, )
		SHADER_PARAMETER_STRUCT_REF(FViewUniformShaderParameters, View)
		// CalcSceneDepth 등을 쓰기 위해 필요
		SHADER_PARAMETER_STRUCT_INCLUDE(FSceneTextureShaderParameters, SceneTextures)

		// 원본 화면 (최종 합성용)
		SHADER_PARAMETER_RDG_TEXTURE(Texture2D, MySceneColor)
		SHADER_PARAMETER_SAMPLER(SamplerState, MySceneColorSampler)

		// Pass 1의 원시 출력 (디버그 뷰: 원시 L, 알파의 히트 플래그)
		SHADER_PARAMETER_RDG_TEXTURE(Texture2D, NoisyDiffuseTexture)

		// 이전 프레임 히스토리 (누적 L + 뷰 깊이, 히스토리 길이)
		SHADER_PARAMETER_RDG_TEXTURE(Texture2D, HistoryDiffuseTexture)
		SHADER_PARAMETER_RDG_TEXTURE(Texture2D, HistoryMetaTexture)

		// Pass 2(가로 블러)의 결과물
		SHADER_PARAMETER_RDG_TEXTURE(Texture2D, IntermediateDiffuseTexture)

		SHADER_PARAMETER_SAMPLER(SamplerState, CommonSampler)

		// CVar 기반 튜닝 파라미터
		SHADER_PARAMETER(float, DiffuseTemporalAlpha)
		SHADER_PARAMETER(int32, AdaptiveTemporal)
		SHADER_PARAMETER(float, TemporalClampGamma)
		SHADER_PARAMETER(int32, DebugView)
		SHADER_PARAMETER(float, HistoryPreExposureCorrection)

		RENDER_TARGET_BINDING_SLOTS()
	END_SHADER_PARAMETER_STRUCT()
};
IMPLEMENT_GLOBAL_SHADER(FCustomSSGIDenoiseYPS, "/Plugin/CustomSSGI/CustomSSGI.usf", "DenoiseY_PS", SF_Pixel);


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

					// GI 텍스처 Desc. 씬 컬러 포맷에 기대지 않고 FP16 RGBA로 명시한다
					// (알파에 뷰 깊이를 저장하므로 알파 채널이 없는 R11G11B10이면 안 된다).
					const FRDGTextureDesc Desc = FRDGTextureDesc::Create2D(
						SceneColor.Texture->Desc.Extent, PF_FloatRGBA, FClearValueBinding::Black,
						TexCreate_RenderTargetable | TexCreate_ShaderResource);

					// 히스토리 길이 전용 Desc (R16F: 2048까지 정수를 정확히 표현)
					const FRDGTextureDesc MetaDesc = FRDGTextureDesc::Create2D(
						Desc.Extent, PF_R16F, FClearValueBinding::Black,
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
					FRDGTextureRef CurrentHistoryDiffuse = nullptr;
					if (!bResetHistory && History->Diffuse.IsValid() && History->Diffuse->GetDesc().Extent == Desc.Extent)
						CurrentHistoryDiffuse = GraphBuilder.RegisterExternalTexture(History->Diffuse);
					else
					{
						CurrentHistoryDiffuse = GraphBuilder.CreateTexture(Desc, TEXT("DummyHistoryDiffuse"));
						AddClearRenderTargetPass(GraphBuilder, CurrentHistoryDiffuse, FLinearColor::Black);
					}

					FRDGTextureRef CurrentHistoryMeta = nullptr;
					if (!bResetHistory && History->Meta.IsValid() && History->Meta->GetDesc().Extent == Desc.Extent)
						CurrentHistoryMeta = GraphBuilder.RegisterExternalTexture(History->Meta);
					else
					{
						CurrentHistoryMeta = GraphBuilder.CreateTexture(MetaDesc, TEXT("DummyHistoryMeta"));
						AddClearRenderTargetPass(GraphBuilder, CurrentHistoryMeta, FLinearColor::Black);
					}

					// 히스토리는 기록 당시 PreExposure 단위로 저장되어 있으므로 현재 단위로 환산할 비율을 구한다.
					// 포스트프로세스 콜백의 View는 렌더러 내부의 FViewInfo다.
					const float CurrentPreExposure = static_cast<const FViewInfo&>(View).PreExposure;
					const float HistoryPreExposureCorrection = (History->PreExposure > 0.0f)
						? CurrentPreExposure / History->PreExposure
						: 1.0f;

					// 세 패스가 공유하는 씬 텍스처 파라미터와 샘플러
					FSceneTextureShaderParameters SceneTextureParams = CreateSceneTextureShaderParameters(GraphBuilder, View, ESceneTextureSetupMode::All);
					FRHISamplerState* BilinearClampSampler = TStaticSamplerState<SF_Bilinear, AM_Clamp, AM_Clamp, AM_Clamp>::GetRHI();

					// ==========================================
					// Pass 1: 레이 마칭 (1spp 노이즈 L 생성, 디퓨즈 전용)
					// ==========================================
					FRDGTextureRef NoisyDiffuse = GraphBuilder.CreateTexture(Desc, TEXT("CustomSSGI_NoisyDiffuse"));

					FCustomSSGIShaderPS::FParameters* Pass1Params = GraphBuilder.AllocParameters<FCustomSSGIShaderPS::FParameters>();
					Pass1Params->RenderTargets[0] = FRenderTargetBinding(NoisyDiffuse, ERenderTargetLoadAction::ENoAction);
					Pass1Params->View = View.ViewUniformBuffer;
					Pass1Params->SceneTextures = SceneTextureParams;
					Pass1Params->MySceneColor = SceneColor.Texture;
					Pass1Params->MySceneColorSampler = BilinearClampSampler;
					Pass1Params->MaxRayLength = FMath::Max(CVarCustomSSGIMaxRayLength.GetValueOnRenderThread(), 1.0f);
					Pass1Params->MaxSteps = FMath::Clamp(CVarCustomSSGIMaxSteps.GetValueOnRenderThread(), 1, 256);

					TShaderMapRef<FCustomSSGIShaderPS> PixelShader1(GetGlobalShaderMap(View.GetFeatureLevel()));
					FPixelShaderUtils::AddFullscreenPass(
						GraphBuilder,
						GetGlobalShaderMap(View.GetFeatureLevel()),
						RDG_EVENT_NAME("CustomSSGI_Pass1_RayMarch"),
						PixelShader1, Pass1Params, SceneColor.ViewRect);

					// ==========================================
					// Pass 2: 가로 방향 바이래터럴 블러
					// ==========================================
					FRDGTextureRef IntermediateDiffuse = GraphBuilder.CreateTexture(Desc, TEXT("CustomSSGI_IntermDiffuse"));

					FCustomSSGIDenoiseXPS::FParameters* PassXParams = GraphBuilder.AllocParameters<FCustomSSGIDenoiseXPS::FParameters>();
					PassXParams->RenderTargets[0] = FRenderTargetBinding(IntermediateDiffuse, ERenderTargetLoadAction::ENoAction);
					PassXParams->View = View.ViewUniformBuffer;
					PassXParams->SceneTextures = SceneTextureParams;
					PassXParams->NoisyDiffuseTexture = NoisyDiffuse;

					TShaderMapRef<FCustomSSGIDenoiseXPS> PixelShaderX(GetGlobalShaderMap(View.GetFeatureLevel()));
					FPixelShaderUtils::AddFullscreenPass(
						GraphBuilder,
						GetGlobalShaderMap(View.GetFeatureLevel()),
						RDG_EVENT_NAME("CustomSSGI_Pass2_DenoiseX"),
						PixelShaderX, PassXParams, SceneColor.ViewRect);

					// ==========================================
					// Pass 3: 세로 블러 + 시간적 누적 + 최종 합성 (3-Way MRT)
					// ==========================================
					FRDGTextureRef FinalTexture = GraphBuilder.CreateTexture(Desc, TEXT("CustomSSGI_Final"));
					FRDGTextureRef PureDiffuse = GraphBuilder.CreateTexture(Desc, TEXT("CustomSSGI_PureDiffuse"));
					FRDGTextureRef HistoryMetaOut = GraphBuilder.CreateTexture(MetaDesc, TEXT("CustomSSGI_HistoryMeta"));

					FCustomSSGIDenoiseYPS::FParameters* PassYParams = GraphBuilder.AllocParameters<FCustomSSGIDenoiseYPS::FParameters>();
					PassYParams->RenderTargets[0] = FRenderTargetBinding(FinalTexture, ERenderTargetLoadAction::ENoAction);
					PassYParams->RenderTargets[1] = FRenderTargetBinding(PureDiffuse, ERenderTargetLoadAction::ENoAction);
					PassYParams->RenderTargets[2] = FRenderTargetBinding(HistoryMetaOut, ERenderTargetLoadAction::ENoAction);
					PassYParams->View = View.ViewUniformBuffer;
					PassYParams->SceneTextures = SceneTextureParams;

					PassYParams->IntermediateDiffuseTexture = IntermediateDiffuse;
					PassYParams->NoisyDiffuseTexture = NoisyDiffuse;

					PassYParams->HistoryDiffuseTexture = CurrentHistoryDiffuse;
					PassYParams->HistoryMetaTexture = CurrentHistoryMeta;

					PassYParams->CommonSampler = BilinearClampSampler;
					PassYParams->MySceneColor = SceneColor.Texture;
					PassYParams->MySceneColorSampler = BilinearClampSampler;
					PassYParams->DiffuseTemporalAlpha = FMath::Clamp(CVarCustomSSGIDiffuseAlpha.GetValueOnRenderThread(), 0.0f, 1.0f);
					PassYParams->AdaptiveTemporal = CVarCustomSSGIAdaptiveTemporal.GetValueOnRenderThread();
					PassYParams->TemporalClampGamma = CVarCustomSSGIClampGamma.GetValueOnRenderThread();
					PassYParams->DebugView = CVarCustomSSGIDebugView.GetValueOnRenderThread();
					PassYParams->HistoryPreExposureCorrection = HistoryPreExposureCorrection;

					TShaderMapRef<FCustomSSGIDenoiseYPS> PixelShaderY(GetGlobalShaderMap(View.GetFeatureLevel()));
					FPixelShaderUtils::AddFullscreenPass(
						GraphBuilder,
						GetGlobalShaderMap(View.GetFeatureLevel()),
						RDG_EVENT_NAME("CustomSSGI_Pass3_DenoiseY_Temporal"),
						PixelShaderY, PassYParams, SceneColor.ViewRect);

					// 다음 프레임에 쓸 히스토리 저장 (RDG 수명 밖으로 추출)
					// History는 힙(TUniquePtr)에 있으므로 그래프 실행 시점까지 포인터가 안전하다.
					GraphBuilder.QueueTextureExtraction(PureDiffuse, &History->Diffuse);
					GraphBuilder.QueueTextureExtraction(HistoryMetaOut, &History->Meta);
					History->PreExposure = CurrentPreExposure;

					// 디노이즈까지 완료된 최종 텍스처를 다음 포스트 프로세스 단계로 전달
					return FScreenPassTexture(FinalTexture, SceneColor.ViewRect);
				}
			)
		);
	}
}
