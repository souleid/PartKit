#include "AnimGraphNode_PartHitReact.h"

#define LOCTEXT_NAMESPACE "PartKitEditor"

FText UAnimGraphNode_PartHitReact::GetNodeTitle(ENodeTitleType::Type TitleType) const
{
	return LOCTEXT("NodeTitle", "Part Hit React");
}

FText UAnimGraphNode_PartHitReact::GetTooltipText() const
{
	return LOCTEXT("NodeTooltip",
		"Recoils the bones a Part Damage Component reports as hit, on a damped spring that "
		"settles back to the input pose. Costs nothing once every spring has settled.");
}

FString UAnimGraphNode_PartHitReact::GetNodeCategory() const
{
	return TEXT("PartKit");
}

FLinearColor UAnimGraphNode_PartHitReact::GetNodeTitleColor() const
{
	return FLinearColor(0.75f, 0.35f, 0.1f);
}

#undef LOCTEXT_NAMESPACE
