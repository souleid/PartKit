using UnrealBuildTool;

public class PartKit : ModuleRules
{
	public PartKit(ReadOnlyTargetRules Target) : base(Target)
	{
		PCHUsage = PCHUsageMode.UseExplicitOrSharedPCHs;

		PublicDependencyModuleNames.AddRange(new string[]
		{
			"Core",
			"CoreUObject",
			"Engine"
		});

		PrivateDependencyModuleNames.AddRange(new string[]
		{
			"NetCore",
			"RenderCore",
			"ProceduralMeshComponent"
		});
	}
}
