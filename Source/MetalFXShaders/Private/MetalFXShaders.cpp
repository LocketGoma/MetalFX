#include "MetalFXShaders.h"

#include "DataDrivenShaderPlatformInfo.h"
#include "Interfaces/IPluginManager.h"
#include "Misc/Paths.h"
#include "Modules/ModuleManager.h"
#include "ShaderCore.h"

namespace MetalFXShaders
{
IMPLEMENT_GLOBAL_SHADER(FRCASPixelShader, "/Plugin/MetalFX/Private/MetalFXRCAS.usf", "MainPS", SF_Pixel);
IMPLEMENT_GLOBAL_SHADER(FMetalFXExposureCS, "/Plugin/MetalFX/Private/MetalFXExposure.usf", "MainCS", SF_Compute);
IMPLEMENT_GLOBAL_SHADER(FMetalFXVelocityCS, "/Plugin/MetalFX/Private/MetalFXVelocity.usf", "MainCS", SF_Compute);

bool FRCASPixelShader::ShouldCompilePermutation(const FGlobalShaderPermutationParameters& Parameters)
{
	return IsMetalPlatform(Parameters.Platform);
}

bool FMetalFXExposureCS::ShouldCompilePermutation(const FGlobalShaderPermutationParameters& Parameters)
{
	return IsMetalPlatform(Parameters.Platform);
}

bool FMetalFXVelocityCS::ShouldCompilePermutation(const FGlobalShaderPermutationParameters& Parameters)
{
	return IsMetalPlatform(Parameters.Platform);
}

void FMetalFXVelocityCS::ModifyCompilationEnvironment(const FGlobalShaderPermutationParameters& Parameters, FShaderCompilerEnvironment& OutEnvironment)
{
	FGlobalShader::ModifyCompilationEnvironment(Parameters, OutEnvironment);
	OutEnvironment.SetDefine(TEXT("THREADGROUP_SIZE"), ThreadGroupSize);
}
} // namespace MetalFXShaders

class FMetalFXShadersModule final : public IModuleInterface
{
public:
	void StartupModule() override
	{
		const TSharedPtr<IPlugin> Plugin = IPluginManager::Get().FindPlugin(TEXT("MetalFX"));
		if (Plugin)
		{
			AddShaderSourceDirectoryMapping(TEXT("/Plugin/MetalFX"), FPaths::Combine(Plugin->GetBaseDir(), TEXT("Shaders")));
		}
	}
};

IMPLEMENT_MODULE(FMetalFXShadersModule, MetalFXShaders)
