#pragma once

#include "CoreMinimal.h"
#include "Engine/DataAsset.h"
#include "PartTypes.generated.h"

class USkeletalMesh;

UENUM(BlueprintType)
enum class EPartBreakMode : uint8
{
	/** Takes damage and recoils, never comes off. Usually the core of a body. */
	None			UMETA(DisplayName = "Never Breaks"),

	/**
	 * Hide the part's bones and terminate their physics bodies. Works on any mesh,
	 * because it asks nothing of the asset beyond the bones themselves.
	 */
	HideBones		UMETA(DisplayName = "Hide Bones"),

	/**
	 * Break the physics constraint at the part's root so the limb falls away under
	 * simulation. Needs a body at that bone in the physics asset; without one the
	 * component falls back to Hide Bones and says so in the log.
	 *
	 * Only use this on a mesh authored to come apart. On one continuous skin, the
	 * vertices around the joint are weighted to both sides of the cut, and when the
	 * limb drops they stretch between the body and the arm like taffy. The engine's
	 * BreakConstraint assumes a gore-ready mesh - the limb's skin weighted to the limb
	 * alone at the cut, with cap geometry to cover it. Most meshes are not.
	 */
	BreakConstraint	UMETA(DisplayName = "Break Constraint"),

	/**
	 * Cut the part's triangles out of the pose being shown right now into a separate rigid
	 * piece that falls away, and hide the part on the body.
	 *
	 * This is the one that works on an ordinary mesh. Nothing stretches, because the piece
	 * has no bones left to stretch between - it is a snapshot. It also does not animate
	 * after it comes off, which is what a part knocked off a machine should do anyway.
	 *
	 * Reads the mesh's render data on the CPU. Always there in the editor; a cooked build
	 * needs Allow CPU Access on the mesh's LOD settings, and without it the component falls
	 * back to Hide Bones and says so in the log.
	 */
	Detach			UMETA(DisplayName = "Detach (Rigid Piece)")
};

/**
 * One named region of a skeleton: which bones it covers, how much punishment it takes,
 * and what happens when it has taken enough.
 *
 * Every consumer reads this and nothing else - the damage query, the hit recoil and the
 * break. If each carried its own idea of where "the left arm" starts, a shot could damage
 * one part, shake another and break a third.
 */
USTRUCT(BlueprintType)
struct PARTKIT_API FPartDefinition
{
	GENERATED_BODY()

	UPROPERTY(EditAnywhere, BlueprintReadOnly, Category = "Part")
	FName PartName;

	/**
	 * The part is this bone and everything under it, down to wherever another part begins.
	 *
	 * Nesting is allowed and resolves to the most specific part: define an arm at
	 * upperarm_l and a hand at hand_l, and a shot to a finger lands on the hand.
	 */
	UPROPERTY(EditAnywhere, BlueprintReadOnly, Category = "Part")
	FName RootBone;

	UPROPERTY(EditAnywhere, BlueprintReadOnly, Category = "Part", meta = (ClampMin = "0.0"))
	float MaxHealth = 100.f;

	/** Above 1 is a weak point, below 1 is armour. Applied before health is touched. */
	UPROPERTY(EditAnywhere, BlueprintReadOnly, Category = "Part", meta = (ClampMin = "0.0"))
	float DamageMultiplier = 1.f;

	/** How hard the part recoils when hit. Read by the Part Hit React anim node. */
	UPROPERTY(EditAnywhere, BlueprintReadOnly, Category = "Part", meta = (ClampMin = "0.0"))
	float ReactionStrength = 1.f;

	UPROPERTY(EditAnywhere, BlueprintReadOnly, Category = "Part")
	EPartBreakMode BreakMode = EPartBreakMode::HideBones;

	/** Impulse given to the limb as its constraint breaks. */
	UPROPERTY(EditAnywhere, BlueprintReadOnly, Category = "Part",
		meta = (ClampMin = "0.0", EditCondition = "BreakMode == EPartBreakMode::BreakConstraint", EditConditionHides))
	float BreakImpulse = 3000.f;

	/**
	 * How fast the detached piece leaves, in cm/s, along the shot that broke it with some
	 * lift added. A velocity rather than an impulse, so a heavy piece and a light one
	 * leave the same way and the number does not need retuning per part.
	 */
	UPROPERTY(EditAnywhere, BlueprintReadOnly, Category = "Part",
		meta = (ClampMin = "0.0", EditCondition = "BreakMode == EPartBreakMode::Detach", EditConditionHides))
	float DetachSpeed = 400.f;
};

/** The parts of one skeleton. Shared by every mesh on that skeleton. */
UCLASS(BlueprintType)
class PARTKIT_API UPartMapAsset : public UDataAsset
{
	GENERATED_BODY()

public:
	UPROPERTY(EditAnywhere, BlueprintReadOnly, Category = "Parts", meta = (TitleProperty = "PartName"))
	TArray<FPartDefinition> Parts;

	/**
	 * Part that bones outside every other part resolve to - pelvis, spine, root.
	 * Leave it empty and hits there are ignored, which is rarely what anyone wants.
	 */
	UPROPERTY(EditAnywhere, BlueprintReadOnly, Category = "Parts")
	FName FallbackPart;

#if WITH_EDITORONLY_DATA
	/** Used only to check bone names in the editor. The map works on any mesh with these bones. */
	UPROPERTY(EditAnywhere, Category = "Validation")
	TSoftObjectPtr<USkeletalMesh> PreviewMesh;
#endif

	int32 FindPartIndex(FName PartName) const;

#if WITH_EDITOR
	/**
	 * Catches the mistakes that would otherwise only show up as a shot that does nothing:
	 * a root bone that does not exist, two parts claiming the same bone, a fallback that
	 * names no part. Runs on save and from Data Validation.
	 */
	virtual EDataValidationResult IsDataValid(class FDataValidationContext& Context) const override;
#endif
};

/**
 * A hit as the animation side sees it. Plain data on purpose: it is copied out of the
 * component on the game thread and read later on an animation worker thread, where
 * touching a UObject is not allowed.
 */
struct FPartReaction
{
	int32 Serial = 0;

	/** Mesh bone index that was hit. */
	int32 BoneIndex = INDEX_NONE;

	/** World space. */
	FVector Location = FVector::ZeroVector;

	/** World space, unit length: the way the projectile was travelling. */
	FVector Direction = FVector::ZeroVector;

	float Strength = 0.f;
};
