#pragma once

#include "GlobalShader.h"
#include "SceneView.h"
#include "ShaderParameterStruct.h"

namespace MetalFXShaders
{
class FRCASPixelShader : public FGlobalShader
{
public:
	DECLARE_EXPORTED_GLOBAL_SHADER(FRCASPixelShader, METALFXSHADERS_API);
	SHADER_USE_PARAMETER_STRUCT(FRCASPixelShader, FGlobalShader);

	BEGIN_SHADER_PARAMETER_STRUCT(FParameters, )
		SHADER_PARAMETER_RDG_TEXTURE(Texture2D, InputTexture)
		SHADER_PARAMETER(FIntPoint, InputViewMin)
		SHADER_PARAMETER(FIntPoint, InputViewMax)
		SHADER_PARAMETER(FIntPoint, OutputViewMin)
		SHADER_PARAMETER(float, Sharpness)
		RENDER_TARGET_BINDING_SLOTS()
	END_SHADER_PARAMETER_STRUCT()

	static bool ShouldCompilePermutation(const FGlobalShaderPermutationParameters& Parameters);
};

class FMetalFXExposureCS : public FGlobalShader
{
public:
	DECLARE_EXPORTED_GLOBAL_SHADER(FMetalFXExposureCS, METALFXSHADERS_API);
	SHADER_USE_PARAMETER_STRUCT(FMetalFXExposureCS, FGlobalShader);

	BEGIN_SHADER_PARAMETER_STRUCT(FParameters, )
		SHADER_PARAMETER_RDG_TEXTURE(Texture2D, EyeAdaptationTexture)
		SHADER_PARAMETER(uint32, bHasEyeAdaptation)
		SHADER_PARAMETER(float, FallbackExposure)
		SHADER_PARAMETER_RDG_TEXTURE_UAV(RWTexture2D<float>, OutputExposureTexture)
	END_SHADER_PARAMETER_STRUCT()

	static bool ShouldCompilePermutation(const FGlobalShaderPermutationParameters& Parameters);
};

class FMetalFXVelocityCS : public FGlobalShader
{
public:
	DECLARE_EXPORTED_GLOBAL_SHADER(FMetalFXVelocityCS, METALFXSHADERS_API);
	SHADER_USE_PARAMETER_STRUCT(FMetalFXVelocityCS, FGlobalShader);

	BEGIN_SHADER_PARAMETER_STRUCT(FParameters, )
		SHADER_PARAMETER_STRUCT_REF(FViewUniformShaderParameters, View)
		SHADER_PARAMETER(FIntPoint, InputViewMin)
		SHADER_PARAMETER(FIntPoint, InputViewSize)
		SHADER_PARAMETER(uint32, bHasSceneVelocity)
		SHADER_PARAMETER_RDG_TEXTURE(Texture2D, DepthTexture)
		SHADER_PARAMETER_RDG_TEXTURE(Texture2D, VelocityTexture)
		SHADER_PARAMETER_RDG_TEXTURE_UAV(RWTexture2D<float2>, OutputVelocityTexture)
	END_SHADER_PARAMETER_STRUCT()

	static constexpr int32 ThreadGroupSize = 8;
	static bool ShouldCompilePermutation(const FGlobalShaderPermutationParameters& Parameters);
	static void ModifyCompilationEnvironment(const FGlobalShaderPermutationParameters& Parameters, FShaderCompilerEnvironment& OutEnvironment);
};
} // namespace MetalFXShaders
