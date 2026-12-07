/*
 * MetalFX version of DLSS-style AddVelocityCombinePass.
 *
 * Unreal's scene velocity input may be a 1x1 black fallback texture, so this
 * pass prepares a MetalFX-compatible velocity texture before upscaling.
 *
 * Do not copy proprietary DLSS implementation code into this file.
 */
#include "MetalFXTemporalUpscalerCore.h"
#include "MetalFXShaders.h"
#include "RenderGraphBuilder.h"
#include "RenderGraphUtils.h"
#include "SceneView.h"
#include "SystemTextures.h"

namespace
{
static bool HasUsableSceneVelocity(FRDGTextureRef VelocityTexture, FIntRect InputViewRect)
{
	if (!VelocityTexture || VelocityTexture->Desc.Extent == FIntPoint(1, 1))
	{
		return false;
	}

	const bool bMinimumValid = InputViewRect.Min.X >= 0 && InputViewRect.Min.Y >= 0;
	const bool bMaximumValid = InputViewRect.Max.X <= VelocityTexture->Desc.Extent.X && InputViewRect.Max.Y <= VelocityTexture->Desc.Extent.Y;
	return bMinimumValid && bMaximumValid;
}
} // namespace

FRDGTextureRef FMetalFXTemporalUpscalerCore::PrepareVelocityTexture(FRDGBuilder& GraphBuilder, const FSceneView& View, FRDGTextureRef InSceneColorTexture, FRDGTextureRef InSceneDepthTexture, FRDGTextureRef InVelocityTexture, FIntRect InputViewRect, bool bResetHistory)
{
	if (!InSceneColorTexture || InputViewRect.IsEmpty())
	{
		return nullptr;
	}

	//히스토리 리셋하는 조건에서는 DepthTex가 필요하진 않음.
	if (bResetHistory)
	{
		return AddBlackVelocityTexturePass(GraphBuilder, InSceneColorTexture->Desc.Extent);
	}
	
	if (!InSceneDepthTexture)
	{
		return nullptr;
	}

	return GenerateVelocityTexturePass(GraphBuilder, View, InSceneDepthTexture, InVelocityTexture, InSceneColorTexture->Desc.Extent, InputViewRect);
}

FRDGTextureRef FMetalFXTemporalUpscalerCore::GenerateVelocityTexturePass(FRDGBuilder& GraphBuilder, const FSceneView& View, FRDGTextureRef InSceneDepthTexture, FRDGTextureRef InVelocityTexture, FIntPoint InputTextureExtent, FIntRect InputViewRect)
{
	using MetalFXShaders::FMetalFXVelocityCS;

	const bool bHasSceneVelocity = HasUsableSceneVelocity(InVelocityTexture, InputViewRect);
	FRDGTextureRef VelocityTexture = bHasSceneVelocity ? InVelocityTexture : GSystemTextures.GetBlackDummy(GraphBuilder);

	FRDGTextureDesc Desc = FRDGTextureDesc::Create2D(InputTextureExtent, PF_G16R16F, FClearValueBinding::Black, TexCreate_ShaderResource | TexCreate_UAV);

	FRDGTextureRef OutputTexture = GraphBuilder.CreateTexture(Desc, TEXT("MetalFX.Velocity"));
	AddClearUAVPass(GraphBuilder, GraphBuilder.CreateUAV(OutputTexture), FVector4f::Zero());

	FMetalFXVelocityCS::FParameters* PassParameters = GraphBuilder.AllocParameters<FMetalFXVelocityCS::FParameters>();
	PassParameters->View = View.ViewUniformBuffer;
	PassParameters->InputViewMin = InputViewRect.Min;
	PassParameters->InputViewSize = InputViewRect.Size();
	PassParameters->bHasSceneVelocity = bHasSceneVelocity ? 1u : 0u;
	PassParameters->DepthTexture = InSceneDepthTexture;
	PassParameters->VelocityTexture = VelocityTexture;
	PassParameters->OutputVelocityTexture = GraphBuilder.CreateUAV(OutputTexture);

	TShaderMapRef<FMetalFXVelocityCS> ComputeShader(GetGlobalShaderMap(View.GetFeatureLevel()));
	FComputeShaderUtils::AddPass(GraphBuilder, RDG_EVENT_NAME("MetalFX Prepare Velocity"), ComputeShader, PassParameters, FComputeShaderUtils::GetGroupCount(InputViewRect.Size(), FMetalFXVelocityCS::ThreadGroupSize));

	return OutputTexture;
}

FRDGTextureRef FMetalFXTemporalUpscalerCore::AddBlackVelocityTexturePass(FRDGBuilder& GraphBuilder, FIntPoint OutputExtent)
{
	FRDGTextureDesc Desc = FRDGTextureDesc::Create2D(OutputExtent, PF_G16R16F, FClearValueBinding::Black, TexCreate_ShaderResource | TexCreate_UAV);

	FRDGTextureRef OutputTexture = GraphBuilder.CreateTexture(Desc, TEXT("MetalFX.ResetVelocity"));
	AddClearUAVPass(GraphBuilder, GraphBuilder.CreateUAV(OutputTexture), FVector4f::Zero());
	return OutputTexture;
}
