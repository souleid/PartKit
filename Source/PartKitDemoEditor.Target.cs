using UnrealBuildTool;
using System.Collections.Generic;

public class PartKitDemoEditorTarget : TargetRules
{
	public PartKitDemoEditorTarget(TargetInfo Target) : base(Target)
	{
		Type = TargetType.Editor;
		DefaultBuildSettings = BuildSettingsVersion.V5;
		IncludeOrderVersion = EngineIncludeOrderVersion.Latest;
		ExtraModuleNames.Add("PartKitDemo");
	}
}
