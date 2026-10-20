#pragma once

#include "CoreMinimal.h"
#include "AnimGraphNode_Base.h"
#include "AnimNode_PartHitReact.h"
#include "AnimGraphNode_PartHitReact.generated.h"

/** The Part Hit React node as it appears in an Animation Blueprint. */
UCLASS()
class PARTKITEDITOR_API UAnimGraphNode_PartHitReact : public UAnimGraphNode_Base
{
	GENERATED_BODY()

public:
	UPROPERTY(EditAnywhere, Category = "Settings")
	FAnimNode_PartHitReact Node;

	virtual FText GetNodeTitle(ENodeTitleType::Type TitleType) const override;
	virtual FText GetTooltipText() const override;
	virtual FString GetNodeCategory() const override;
	virtual FLinearColor GetNodeTitleColor() const override;
};
