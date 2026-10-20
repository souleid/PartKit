#pragma once

#include "CoreMinimal.h"
#include "Animation/AnimNodeBase.h"
#include "PartTypes.h"
#include "AnimNode_PartHitReact.generated.h"

/**
 * Recoils the bones a UPartDamageComponent reports as hit, on a damped spring that settles
 * back to the input pose.
 *
 * Threading is the whole shape of this node. Update and Evaluate run on an animation worker
 * thread, where touching a UObject is not allowed - so the only place it reads the
 * component is PreUpdate, which the engine runs on the game thread first. There it copies
 * the new hits out as plain numbers and never looks at the component again that frame.
 *
 * With nothing hit, every spring has settled and been dropped, and the node is a pass-through.
 */
USTRUCT(BlueprintInternalUseOnly)
struct PARTKIT_API FAnimNode_PartHitReact : public FAnimNode_Base
{
	GENERATED_BODY()

	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Links")
	FPoseLink Source;

	/** Blend the reaction out entirely - during a death animation, say. */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Reaction", meta = (PinShownByDefault, ClampMin = "0.0", ClampMax = "1.0"))
	float Alpha = 1.f;

	/** How hard the spring pulls back. Higher snaps back faster. */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Reaction", meta = (PinHiddenByDefault, ClampMin = "1.0"))
	float Stiffness = 180.f;

	/**
	 * How much the swing dies each cycle. At 2 * sqrt(Stiffness) it returns without
	 * overshooting at all; below that it wobbles, which reads as heavier.
	 */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Reaction", meta = (PinHiddenByDefault, ClampMin = "0.0"))
	float Damping = 14.f;

	/** Angular speed, in radians per second, given per unit of a part's Reaction Strength. */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Reaction", meta = (PinHiddenByDefault, ClampMin = "0.0"))
	float ImpulseScale = 6.f;

	/** How many bones up from the one that was hit also take some of the recoil. */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Reaction", meta = (PinHiddenByDefault, ClampMin = "1", ClampMax = "8"))
	int32 ChainLength = 3;

	/** Share of the recoil each step up the chain keeps. */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Reaction", meta = (PinHiddenByDefault, ClampMin = "0.0", ClampMax = "1.0"))
	float ChainFalloff = 0.5f;

	/** Hard cap on how far any bone is thrown, so a burst of hits cannot fold a limb back on itself. */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Reaction", meta = (PinHiddenByDefault, ClampMin = "0.0", ClampMax = "90.0"))
	float MaxAngleDegrees = 25.f;

	// FAnimNode_Base
	virtual void Initialize_AnyThread(const FAnimationInitializeContext& Context) override;
	virtual void CacheBones_AnyThread(const FAnimationCacheBonesContext& Context) override;
	virtual void Update_AnyThread(const FAnimationUpdateContext& Context) override;
	virtual void Evaluate_AnyThread(FPoseContext& Output) override;
	virtual void GatherDebugData(FNodeDebugData& DebugData) override;
	virtual bool HasPreUpdate() const override { return true; }
	virtual void PreUpdate(const UAnimInstance* InAnimInstance) override;

private:
	/** Rotation offset as axis * angle, in the bone's parent space. */
	struct FBoneSpring
	{
		int32 BoneIndex = INDEX_NONE;
		FVector Offset = FVector::ZeroVector;
		FVector Velocity = FVector::ZeroVector;
	};

	struct FPendingImpulse
	{
		int32 BoneIndex = INDEX_NONE;
		FVector AngularVelocity = FVector::ZeroVector;
	};

	TArray<FBoneSpring> Springs;

	/** Filled by PreUpdate on the game thread, consumed by Update on the worker. */
	TArray<FPendingImpulse> PendingImpulses;

	TArray<FPartReaction> Scratch;

	/** Last hit already turned into an impulse. Survives re-initialisation on purpose. */
	int32 LastSerial = 0;
};
