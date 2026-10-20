using UnrealBuildTool;

// Editor half of the anim node. UncookedOnly, because the AnimGraph node is authoring
// data: it exists so the node can be placed and wired in the editor, and a cooked build
// only ever runs FAnimNode_PartHitReact. Keeping it here keeps AnimGraph and
// BlueprintGraph out of shipping entirely.
public class PartKitEditor : ModuleRules
{
	public PartKitEditor(ReadOnlyTargetRules Target) : base(Target)
	{
		PCHUsage = PCHUsageMode.UseExplicitOrSharedPCHs;

		PublicDependencyModuleNames.AddRange(new string[]
		{
			"Core",
			"CoreUObject",
			"Engine",
			"AnimGraph",
			"BlueprintGraph",
			"PartKit"
		});

		if (Target.bBuildEditor)
		{
			PrivateDependencyModuleNames.Add("UnrealEd");
		}
	}
}
