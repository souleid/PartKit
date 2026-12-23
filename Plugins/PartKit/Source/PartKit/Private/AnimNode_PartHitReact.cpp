#include "AnimNode_PartHitReact.h"

#include "Animation/AnimInstance.h"
#include "Components/SkeletalMeshComponent.h"
#include "Engine/SkinnedAsset.h"
#include "GameFramework/Actor.h"
#include "PartDamageComponent.h"
#include "ProfilingDebugging/CpuProfilerTrace.h"

namespace
{
	/** Longest integration step. Keeps a stiff spring stable when the frame rate drops. */
	constexpr float MaxSubStep = 1.f / 120.f;

	/** Below these a spring is considered at rest and dropped. */
	constexpr float SettledAngle = 1e-4f;
	constexpr float SettledSpeed = 1e-3f;
}

void FAnimNode_PartHitReact::Initialize_AnyThread(const FAnimationInitializeContext& Context)
{
	FAnimNode_Base::Initialize_AnyThread(Context);
	Source.Initialize(Context);

	Springs.Reset();
	PendingImpulses.Reset();

	// LastSerial is deliberately kept. Re-initialisation happens on LOD and anim-class
	// changes; resetting it would replay the last few hits a second time.
}

void FAnimNode_PartHitReact::CacheBones_AnyThread(const FAnimationCacheBonesContext& Context)
{
	Source.CacheBones(Context);
}

void FAnimNode_PartHitReact::PreUpdate(const UAnimInstance* InAnimInstance)
{
	// Should show up on the game thread lane only.
	TRACE_CPUPROFILER_EVENT_SCOPE(PartKit_HitReact_PreUpdate);

	// Game thread. The one place this node may touch a UObject: read the hits the component
	// recorded, turn each into plain numbers, and leave. Everything after this runs on a
	// worker thread and sees nothing but those numbers.
	const USkeletalMeshComponent* MeshComp = InAnimInstance ? InAnimInstance->GetSkelMeshComponent() : nullptr;
	const AActor* Owner = MeshComp ? MeshComp->GetOwner() : nullptr;
	const UPartDamageComponent* Parts = Owner ? Owner->FindComponentByClass<UPartDamageComponent>() : nullptr;
	const USkinnedAsset* Asset = MeshComp ? MeshComp->GetSkinnedAsset() : nullptr;
	if (!Parts || !Asset)
	{
		return;
	}

	Scratch.Reset();
	Parts->GetReactionsSince(LastSerial, Scratch);
	if (Scratch.IsEmpty())
	{
		return;
	}

	const FReferenceSkeleton& RefSkeleton = Asset->GetRefSkeleton();
	const int32 NumBones = RefSkeleton.GetNum();
	const FQuat ComponentRotation = MeshComp->GetComponentQuat();

	for (const FPartReaction& Hit : Scratch)
	{
		LastSerial = FMath::Max(LastSerial, Hit.Serial);

		int32 Bone = Hit.BoneIndex;
		float Weight = 1.f;

		for (int32 Link = 0; Link < ChainLength && Bone >= 0 && Bone < NumBones; ++Link)
		{
			// A force F applied at offset r from a joint turns it about r x F. Taking the real
			// torque axis, instead of a fixed "tip backwards", is what makes a shot to the outer
			// edge of a shoulder twist it rather than just nod it - and a shot straight down the
			// length of a limb, where r and F line up, barely move it at all.
			const FVector Lever = Hit.Location - MeshComp->GetBoneTransform(Bone).GetLocation();
			const FVector AxisWorld = FVector::CrossProduct(Lever, Hit.Direction);
			const float AxisLength = AxisWorld.Size();

			if (AxisLength > KINDA_SMALL_NUMBER)
			{
				// Springs live in each bone's parent space - the frame the local pose is already
				// expressed in - so Evaluate can apply one as a plain pre-multiply on the local
				// rotation, with no component-space round trip on the worker thread.
				const int32 Parent = RefSkeleton.GetParentIndex(Bone);
				const FQuat ParentWorld = (Parent != INDEX_NONE)
					? MeshComp->GetBoneTransform(Parent).GetRotation()
					: ComponentRotation;
				const FVector AxisInParent = ParentWorld.UnrotateVector(AxisWorld / AxisLength);

				FPendingImpulse& Impulse = PendingImpulses.AddDefaulted_GetRef();
				Impulse.BoneIndex = Bone;
				Impulse.AngularVelocity = AxisInParent * (Hit.Strength * ImpulseScale * Weight);
			}

			Weight *= ChainFalloff;
			Bone = RefSkeleton.GetParentIndex(Bone);
		}
	}
}

void FAnimNode_PartHitReact::Update_AnyThread(const FAnimationUpdateContext& Context)
{
	GetEvaluateGraphExposedInputs().Execute(Context);
	Source.Update(Context);

	// Opened after Source.Update so the nodes feeding this one are not counted here. With
	// parallel animation update on, this should land on a worker thread lane, not the game thread.
	TRACE_CPUPROFILER_EVENT_SCOPE(PartKit_HitReact_Springs);

	// Written by PreUpdate on the game thread, which the engine completes before handing the
	// update to a worker. Reading it here needs no lock.
	for (const FPendingImpulse& Impulse : PendingImpulses)
	{
		FBoneSpring* Spring = Springs.FindByPredicate([&Impulse](const FBoneSpring& S)
		{
			return S.BoneIndex == Impulse.BoneIndex;
		});
		if (!Spring)
		{
			Spring = &Springs.AddDefaulted_GetRef();
			Spring->BoneIndex = Impulse.BoneIndex;
		}
		Spring->Velocity += Impulse.AngularVelocity;
	}
	PendingImpulses.Reset();

	const float DeltaTime = FMath::Min(Context.GetDeltaTime(), 0.1f);
	if (Springs.IsEmpty() || DeltaTime <= 0.f)
	{
		return;
	}

	// Semi-implicit Euler, sub-stepped: a handful of multiplies per bone per step, and stable
	// for any stiffness the pins allow at these step sizes.
	const int32 Steps = FMath::Clamp(FMath::CeilToInt(DeltaTime / MaxSubStep), 1, 8);
	const float Step = DeltaTime / Steps;
	const float MaxAngle = FMath::DegreesToRadians(MaxAngleDegrees);

	for (int32 Index = Springs.Num() - 1; Index >= 0; --Index)
	{
		FBoneSpring& Spring = Springs[Index];

		for (int32 Sub = 0; Sub < Steps; ++Sub)
		{
			const FVector Acceleration = -Stiffness * Spring.Offset - Damping * Spring.Velocity;
			Spring.Velocity += Acceleration * Step;
			Spring.Offset += Spring.Velocity * Step;
		}

		const float Angle = Spring.Offset.Size();
		if (Angle > MaxAngle)
		{
			Spring.Offset *= MaxAngle / Angle;
		}

		// A settled spring is dropped, so a machine nobody is shooting costs this node nothing
		// beyond passing its input pose through.
		if (Angle < SettledAngle && Spring.Velocity.Size() < SettledSpeed)
		{
			Springs.RemoveAtSwap(Index);
		}
	}
}

void FAnimNode_PartHitReact::Evaluate_AnyThread(FPoseContext& Output)
{
	Source.Evaluate(Output);

	if (Springs.IsEmpty() || Alpha <= 0.f)
	{
		return;
	}

	const FBoneContainer& Bones = Output.Pose.GetBoneContainer();

	for (const FBoneSpring& Spring : Springs)
	{
		// LOD can strip a bone from the pose. A spring on a stripped bone has nothing to move.
		const FCompactPoseBoneIndex Compact = Bones.MakeCompactPoseIndex(FMeshPoseBoneIndex(Spring.BoneIndex));
		if (!Compact.IsValid())
		{
			continue;
		}

		const float Angle = Spring.Offset.Size();
		if (Angle < SettledAngle)
		{
			continue;
		}

		// The offset is in the parent's frame, which is exactly the frame the local rotation
		// is relative to, so the new local rotation is just the offset applied on top.
		FTransform& Local = Output.Pose[Compact];
		const FQuat Offset(Spring.Offset / Angle, Angle * Alpha);
		Local.SetRotation((Offset * Local.GetRotation()).GetNormalized());
	}
}

void FAnimNode_PartHitReact::GatherDebugData(FNodeDebugData& DebugData)
{
	FString DebugLine = DebugData.GetNodeName(this);
	DebugLine += FString::Printf(TEXT("(Active springs: %d)"), Springs.Num());
	DebugData.AddDebugItem(DebugLine);

	Source.GatherDebugData(DebugData);
}
