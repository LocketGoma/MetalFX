#include "MetalFXTemporalUpscalerCore.h"

#include "MetalFXShaders.h"
#include "RenderGraphBuilder.h"
#include "RenderGraphUtils.h"
#include "SceneView.h"
#include "SystemTextures.h"

FRDGTextureRef FMetalFXTemporalUpscalerCore::PrepareExposureTexture(FRDGBuilder& GraphBuilder, const FSceneView& View, FRDGTextureRef EyeAdaptationTexture, float PreExposure)
{
	using MetalFXShaders::FMetalFXExposureCS;

	// UE exposes RGBA32F eye-adaptation data; MetalFX requires a 1x1 R16Float texture.
	const FRDGTextureDesc Desc = FRDGTextureDesc::Create2D(FIntPoint(1, 1), PF_R16F, FClearValueBinding::None, TexCreate_ShaderResource | TexCreate_UAV);
	FRDGTextureRef ExposureTexture = GraphBuilder.CreateTexture(Desc, TEXT("MetalFX.Exposure"));

	auto* PassParameters = GraphBuilder.AllocParameters<FMetalFXExposureCS::FParameters>();
	PassParameters->EyeAdaptationTexture = EyeAdaptationTexture ? EyeAdaptationTexture : GSystemTextures.GetBlackDummy(GraphBuilder);
	PassParameters->bHasEyeAdaptation = EyeAdaptationTexture ? 1u : 0u;
	// With no valid eye adaptation, use a neutral multiplier on pre-exposed input.
	PassParameters->FallbackExposure = FMath::IsFinite(PreExposure) && PreExposure > 0.0f ? PreExposure : 1.0f;
	PassParameters->OutputExposureTexture = GraphBuilder.CreateUAV(ExposureTexture);

	TShaderMapRef<FMetalFXExposureCS> ComputeShader(GetGlobalShaderMap(View.GetFeatureLevel()));
	FComputeShaderUtils::AddPass(GraphBuilder, RDG_EVENT_NAME("MetalFX Prepare Exposure"), ComputeShader, PassParameters, FIntVector(1, 1, 1));
	return ExposureTexture;
}
