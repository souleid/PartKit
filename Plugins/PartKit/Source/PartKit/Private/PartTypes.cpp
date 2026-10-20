#include "PartTypes.h"

#include "Engine/SkeletalMesh.h"

#if WITH_EDITOR
#include "Misc/DataValidation.h"
#endif

#define LOCTEXT_NAMESPACE "PartKit"

int32 UPartMapAsset::FindPartIndex(FName PartName) const
{
	if (PartName.IsNone())
	{
		return INDEX_NONE;
	}

	return Parts.IndexOfByPredicate([PartName](const FPartDefinition& Part)
	{
		return Part.PartName == PartName;
	});
}

#if WITH_EDITOR
EDataValidationResult UPartMapAsset::IsDataValid(FDataValidationContext& Context) const
{
	bool bValid = Super::IsDataValid(Context) != EDataValidationResult::Invalid;

	const USkeletalMesh* Mesh = PreviewMesh.LoadSynchronous();

	TSet<FName> SeenNames;
	TSet<FName> SeenRoots;

	for (int32 Index = 0; Index < Parts.Num(); ++Index)
	{
		const FPartDefinition& Part = Parts[Index];
		const FText Label = Part.PartName.IsNone()
			? FText::Format(LOCTEXT("UnnamedPart", "Part {0}"), FText::AsNumber(Index))
			: FText::FromName(Part.PartName);

		if (Part.PartName.IsNone())
		{
			Context.AddError(FText::Format(LOCTEXT("NoName", "{0} has no name."), Label));
			bValid = false;
		}
		else if (SeenNames.Contains(Part.PartName))
		{
			Context.AddError(FText::Format(LOCTEXT("DuplicateName", "{0} is defined twice."), Label));
			bValid = false;
		}
		SeenNames.Add(Part.PartName);

		if (Part.RootBone.IsNone())
		{
			Context.AddError(FText::Format(LOCTEXT("NoRoot", "{0} has no root bone."), Label));
			bValid = false;
			continue;
		}

		// Two parts on one bone would leave a hit there to pick between them arbitrarily.
		if (SeenRoots.Contains(Part.RootBone))
		{
			Context.AddError(FText::Format(
				LOCTEXT("SharedRoot", "{0} roots at {1}, which another part already claims."),
				Label, FText::FromName(Part.RootBone)));
			bValid = false;
		}
		SeenRoots.Add(Part.RootBone);

		if (Mesh && Mesh->GetRefSkeleton().FindBoneIndex(Part.RootBone) == INDEX_NONE)
		{
			Context.AddError(FText::Format(
				LOCTEXT("MissingBone", "{0} roots at {1}, which {2} does not have."),
				Label, FText::FromName(Part.RootBone), FText::FromString(Mesh->GetName())));
			bValid = false;
		}
	}

	if (!FallbackPart.IsNone() && FindPartIndex(FallbackPart) == INDEX_NONE)
	{
		Context.AddError(FText::Format(
			LOCTEXT("BadFallback", "Fallback part {0} is not one of the parts."),
			FText::FromName(FallbackPart)));
		bValid = false;
	}

	return bValid ? EDataValidationResult::Valid : EDataValidationResult::Invalid;
}
#endif // WITH_EDITOR

#undef LOCTEXT_NAMESPACE
