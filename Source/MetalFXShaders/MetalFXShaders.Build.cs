using UnrealBuildTool;

public class MetalFXShaders : ModuleRules
{
	public MetalFXShaders(ReadOnlyTargetRules Target) : base(Target)
	{
		PCHUsage = PCHUsageMode.UseExplicitOrSharedPCHs;

		PublicDependencyModuleNames.AddRange(new[] { "Core", "Engine", "RenderCore", "RHI" });
		PrivateDependencyModuleNames.Add("Projects");
	}
}
