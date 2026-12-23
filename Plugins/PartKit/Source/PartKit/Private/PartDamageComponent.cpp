#include "PartDamageComponent.h"

#include "Components/SkeletalMeshComponent.h"
#include "Engine/SkinnedAsset.h"
#include "GameFramework/Actor.h"
#include "Materials/MaterialInstanceDynamic.h"
#include "Net/UnrealNetwork.h"
#include "Rendering/SkeletalMeshRenderData.h"
#include "PartKit.h"
#include "PartPiece.h"

UPartDamageComponent::UPartDamageComponent()
{
	PrimaryComponentTick.bCanEverTick = false;
	SetIsReplicatedByDefault(true);
}

void UPartDamageComponent::GetLifetimeReplicatedProps(TArray<FLifetimeProperty>& OutLifetimeProps) const
{
	Super::GetLifetimeReplicatedProps(OutLifetimeProps);
	DOREPLIFETIME(UPartDamageComponent, PartStates);
}

void UPartDamageComponent::BeginPlay()
{
	Super::BeginPlay();

	AActor* Owner = GetOwner();
	Mesh = Owner ? Owner->FindComponentByClass<USkeletalMeshComponent>() : nullptr;

	if (!PartMap)
	{
		UE_LOG(LogPartKit, Warning, TEXT("%s has no Part Map. Hits on it will be ignored."), *GetNameSafe(Owner));
		return;
	}
	if (!Mesh)
	{
		UE_LOG(LogPartKit, Warning, TEXT("%s has no skeletal mesh for its parts to live on."), *GetNameSafe(Owner));
		return;
	}

	BuildBoneTable();

	const int32 NumParts = PartMap->Parts.Num();
	BreakVisualsApplied.Init(false, NumParts);

	Reactions.Reset();
	Reactions.SetNum(ReactionBufferSize);

	BuildVertexOwners();
	SetupHitFlash();

	if (Owner->HasAuthority())
	{
		PartStates.SetNum(NumParts);
		for (int32 Index = 0; Index < NumParts; ++Index)
		{
			PartStates[Index].Health = PartMap->Parts[Index].MaxHealth;
			PartStates[Index].bBroken = false;
		}
	}
	else
	{
		// Replicated state can land before BeginPlay has built the tables, in which case the
		// OnRep that came with it bailed out. Catch up now that there is something to apply.
		OnRep_PartStates();
	}
}

void UPartDamageComponent::BuildBoneTable()
{
	BonePart.Reset();
	PartRootBone.Reset();
	ParentPart.Reset();
	PartsByDepth.Reset();

	const USkinnedAsset* Asset = Mesh ? Mesh->GetSkinnedAsset() : nullptr;
	if (!PartMap || !Asset)
	{
		return;
	}

	const FReferenceSkeleton& RefSkeleton = Asset->GetRefSkeleton();
	const TArray<FPartDefinition>& Parts = PartMap->Parts;
	const int32 NumBones = RefSkeleton.GetNum();
	const int32 NumParts = Parts.Num();

	TArray<int32> PartStartingAt;
	PartStartingAt.Init(INDEX_NONE, NumBones);
	PartRootBone.Init(INDEX_NONE, NumParts);

	for (int32 PartIndex = 0; PartIndex < NumParts; ++PartIndex)
	{
		const int32 Bone = RefSkeleton.FindBoneIndex(Parts[PartIndex].RootBone);
		if (Bone == INDEX_NONE)
		{
			UE_LOG(LogPartKit, Warning,
				TEXT("Part '%s' roots at bone '%s', which mesh '%s' does not have. Hits there will land on the enclosing part."),
				*Parts[PartIndex].PartName.ToString(), *Parts[PartIndex].RootBone.ToString(), *GetNameSafe(Asset));
			continue;
		}

		PartStartingAt[Bone] = PartIndex;
		PartRootBone[PartIndex] = Bone;
	}

	// The reference skeleton stores every parent before its children, so one forward pass
	// settles every bone: it either starts a part or inherits its parent's. Doing this once
	// here is what turns resolving a hit into an array lookup instead of a walk up the
	// hierarchy on every bullet - and bullets land on fingers, not on upperarm_l.
	BonePart.Init(INDEX_NONE, NumBones);
	for (int32 Bone = 0; Bone < NumBones; ++Bone)
	{
		if (PartStartingAt[Bone] != INDEX_NONE)
		{
			BonePart[Bone] = PartStartingAt[Bone];
		}
		else
		{
			const int32 Parent = RefSkeleton.GetParentIndex(Bone);
			BonePart[Bone] = (Parent != INDEX_NONE) ? BonePart[Parent] : INDEX_NONE;
		}
	}

	// A part sits inside whichever part owns the bone just above its root.
	ParentPart.Init(INDEX_NONE, NumParts);
	for (int32 PartIndex = 0; PartIndex < NumParts; ++PartIndex)
	{
		const int32 Root = PartRootBone[PartIndex];
		const int32 AboveRoot = (Root != INDEX_NONE) ? RefSkeleton.GetParentIndex(Root) : INDEX_NONE;
		ParentPart[PartIndex] = (AboveRoot != INDEX_NONE) ? BonePart[AboveRoot] : INDEX_NONE;
	}

	TArray<int32> Depth;
	Depth.Init(0, NumParts);
	for (int32 PartIndex = 0; PartIndex < NumParts; ++PartIndex)
	{
		for (int32 Up = ParentPart[PartIndex]; Up != INDEX_NONE && Depth[PartIndex] <= NumParts; Up = ParentPart[Up])
		{
			++Depth[PartIndex];
		}
	}

	PartsByDepth.Reserve(NumParts);
	for (int32 PartIndex = 0; PartIndex < NumParts; ++PartIndex)
	{
		PartsByDepth.Add(PartIndex);
	}
	PartsByDepth.StableSort([&Depth](int32 A, int32 B) { return Depth[A] < Depth[B]; });
}

int32 UPartDamageComponent::ResolvePartIndex(int32 BoneIndex) const
{
	if (BonePart.IsValidIndex(BoneIndex) && BonePart[BoneIndex] != INDEX_NONE)
	{
		return BonePart[BoneIndex];
	}

	return PartMap ? PartMap->FindPartIndex(PartMap->FallbackPart) : INDEX_NONE;
}

bool UPartDamageComponent::IsNestedIn(int32 PartIndex, int32 AncestorPartIndex) const
{
	if (!ParentPart.IsValidIndex(PartIndex))
	{
		return false;
	}

	for (int32 Up = ParentPart[PartIndex], Guard = 0; Up != INDEX_NONE && Guard < ParentPart.Num(); Up = ParentPart[Up], ++Guard)
	{
		if (Up == AncestorPartIndex)
		{
			return true;
		}
	}
	return false;
}

float UPartDamageComponent::ApplyHit(FName HitBone, float BaseDamage, FVector HitLocation, FVector HitDirection)
{
	const AActor* Owner = GetOwner();
	if (!Owner || !Owner->HasAuthority() || !PartMap || PartStates.Num() != PartMap->Parts.Num())
	{
		return 0.f;
	}

	const int32 HitBoneIndex = Mesh ? Mesh->GetBoneIndex(HitBone) : INDEX_NONE;
	const int32 PartIndex = ResolvePartIndex(HitBoneIndex);
	if (PartIndex == INDEX_NONE)
	{
		return 0.f;
	}

	FPartState& State = PartStates[PartIndex];
	if (State.bBroken)
	{
		// A limb hanging from a broken constraint still has bodies to hit. As far as the
		// fight is concerned it is already gone.
		return 0.f;
	}

	const FPartDefinition& Def = PartMap->Parts[PartIndex];
	const float Damage = FMath::Max(BaseDamage, 0.f) * Def.DamageMultiplier;
	State.Health = FMath::Max(State.Health - Damage, 0.f);

	// Hits resolved through the fallback part may carry no bone at all; recoil its root instead.
	const int32 ReactionBone = (HitBoneIndex != INDEX_NONE) ? HitBoneIndex : PartRootBone[PartIndex];
	const FVector Direction = HitDirection.GetSafeNormal();
	MulticastReaction(ReactionBone, HitLocation, Direction, Def.ReactionStrength);

	OnPartDamaged.Broadcast(Def.PartName, Damage, State.Health, HitLocation);

	if (State.Health <= 0.f && Def.BreakMode != EPartBreakMode::None)
	{
		BreakPart(PartIndex, HitLocation, Direction);
	}

	return Damage;
}

float UPartDamageComponent::ApplyHitResult(const FHitResult& Hit, float BaseDamage)
{
	const FVector Direction = (Hit.TraceEnd - Hit.TraceStart).GetSafeNormal();
	return ApplyHit(Hit.BoneName, BaseDamage, Hit.ImpactPoint, Direction);
}

void UPartDamageComponent::BreakPart(int32 PartIndex, const FVector& HitLocation, const FVector& HitDirection)
{
	// Everything nested inside goes with it. A hand that fell off with its arm is marked
	// broken too, so it stops taking damage - but it gets no break of its own; the arm's
	// already took it.
	TArray<TPair<int32, FVector>> NowBroken;
	for (const int32 Candidate : PartsByDepth)
	{
		if ((Candidate == PartIndex || IsNestedIn(Candidate, PartIndex)) && !PartStates[Candidate].bBroken)
		{
			PartStates[Candidate].bBroken = true;
			PartStates[Candidate].Health = 0.f;

			// Sampled here, before ApplyBreakVisuals hides the bones it is read from.
			NowBroken.Emplace(Candidate, GetPartRootLocation(Candidate));
		}
	}

	ApplyBreakVisuals(PartIndex, HitLocation, HitDirection);
	BroadcastBroken(NowBroken);
}

FVector UPartDamageComponent::GetPartRootLocation(int32 PartIndex) const
{
	if (Mesh && PartRootBone.IsValidIndex(PartIndex) && PartRootBone[PartIndex] != INDEX_NONE)
	{
		return Mesh->GetBoneTransform(PartRootBone[PartIndex]).GetLocation();
	}

	return GetOwner() ? GetOwner()->GetActorLocation() : FVector::ZeroVector;
}

void UPartDamageComponent::BroadcastBroken(const TArray<TPair<int32, FVector>>& Broken)
{
	for (const TPair<int32, FVector>& Entry : Broken)
	{
		const FPartDefinition& Def = PartMap->Parts[Entry.Key];
		OnPartBroken.Broadcast(Def.PartName, Def.RootBone, Entry.Value);
	}
}

void UPartDamageComponent::ApplyBreakVisuals(int32 PartIndex, const FVector& HitLocation, const FVector& HitDirection)
{
	// Parts that came off before this one. Their bones are already hidden - collapsed to a
	// point - and a detached piece must not pick them up as a fan of degenerate triangles.
	const TArray<bool> AlreadyGone = BreakVisualsApplied;

	for (int32 Index = 0; Index < BreakVisualsApplied.Num(); ++Index)
	{
		if (Index == PartIndex || IsNestedIn(Index, PartIndex))
		{
			BreakVisualsApplied[Index] = true;
		}
	}

	if (!Mesh || !PartRootBone.IsValidIndex(PartIndex) || PartRootBone[PartIndex] == INDEX_NONE)
	{
		return;
	}

	const FPartDefinition& Def = PartMap->Parts[PartIndex];

	switch (Def.BreakMode)
	{
	case EPartBreakMode::BreakConstraint:
		if (Mesh->GetBodyInstance(Def.RootBone) != nullptr)
		{
			Mesh->BreakConstraint(HitDirection * Def.BreakImpulse, HitLocation, Def.RootBone);
			return;
		}

		UE_LOG(LogPartKit, Warning,
			TEXT("Part '%s' is set to Break Constraint, but the physics asset has no body at '%s'. Hiding its bones instead."),
			*Def.PartName.ToString(), *Def.RootBone.ToString());
		break;

	case EPartBreakMode::Detach:
		if (!DetachPart(PartIndex, AlreadyGone, HitDirection))
		{
			UE_LOG(LogPartKit, Warning,
				TEXT("Part '%s' could not be cut into a piece - either '%s' has no CPU copy of its render data ")
				TEXT("(enable Allow CPU Access on its LOD for cooked builds), or no triangles belong to the part's bones. Hiding its bones instead."),
				*Def.PartName.ToString(), *GetNameSafe(Mesh->GetSkinnedAsset()));
		}
		// Either way the body loses the part; when it worked, the piece now stands in for it.
		break;

	default:
		break;
	}

	// PBO_Term rather than PBO_None: hiding the bones alone leaves their physics bodies in
	// place, and an invisible arm that still stops bullets is worse than no break at all.
	Mesh->HideBoneByName(Def.RootBone, PBO_Term);
}

bool UPartDamageComponent::DetachPart(int32 PartIndex, const TArray<bool>& AlreadyGone, const FVector& HitDirection)
{
	const int32 LODIndex = PartKit::GetDrawnLOD(Mesh);
	if (!VertexOwnerByLOD.IsValidIndex(LODIndex) || VertexOwnerByLOD[LODIndex].IsEmpty())
	{
		return false;
	}

	// The part takes everything nested inside it, except what has already come off - those
	// bones are hidden, collapsed to a point, and would only add a fan of degenerate triangles.
	const int32 NumParts = PartMap->Parts.Num();
	TArray<bool> PartInPiece;
	PartInPiece.Init(false, NumParts);
	for (int32 Index = 0; Index < NumParts; ++Index)
	{
		const bool bGone = AlreadyGone.IsValidIndex(Index) && AlreadyGone[Index];
		PartInPiece[Index] = (Index == PartIndex || IsNestedIn(Index, PartIndex)) && !bGone;
	}

	// Cut by the same table the hit flash was coloured from, so what came off is exactly what
	// was lighting up a moment ago.
	const TArray<int32>& Owners = VertexOwnerByLOD[LODIndex];
	TArray<bool> VertexInPiece;
	VertexInPiece.Init(false, Owners.Num());
	for (int32 Vertex = 0; Vertex < Owners.Num(); ++Vertex)
	{
		VertexInPiece[Vertex] = PartInPiece.IsValidIndex(Owners[Vertex]) && PartInPiece[Owners[Vertex]];
	}

	// Away along the shot that broke it, with some lift so it clears the floor before landing.
	// A break that arrived by replication carries no shot; that one is pushed out from the body.
	FVector Away = HitDirection.GetSafeNormal();
	if (Away.IsNearlyZero() && GetOwner())
	{
		Away = (GetPartRootLocation(PartIndex) - GetOwner()->GetActorLocation()).GetSafeNormal2D();
	}

	const FPartDefinition& Def = PartMap->Parts[PartIndex];

	PartKit::FDetachParams Params;
	Params.LinearVelocity = (Away + FVector::UpVector * 0.5f) * Def.DetachSpeed;
	Params.AngularVelocityDegrees = FMath::VRand() * 180.f;
	Params.LifeSpan = DetachedPieceLifeSpan;

	return PartKit::SpawnDetachedPiece(Mesh, LODIndex, VertexInPiece, Params) != nullptr;
}

void UPartDamageComponent::LogPartMap(const PartKit::FOwnerStats& Stats) const
{
	const USkinnedAsset* Asset = Mesh ? Mesh->GetSkinnedAsset() : nullptr;
	if (!Asset || !PartMap)
	{
		return;
	}

	const FReferenceSkeleton& RefSkeleton = Asset->GetRefSkeleton();

	UE_LOG(LogPartKit, Display,
		TEXT("Part map for '%s', LOD 0: %d vertices, %d of them drawn by a different section than the vertex range that holds them."),
		*Asset->GetName(), Stats.Vertices, Stats.SectionRangeMismatches);

	for (int32 PartIndex = 0; PartIndex < PartMap->Parts.Num() && PartIndex < Stats.VerticesPerGroup.Num(); ++PartIndex)
	{
		TArray<TPair<int32, uint64>> Bones;
		uint64 Total = 0;
		for (const TPair<int32, uint64>& Entry : Stats.BoneWeightPerGroup[PartIndex])
		{
			Bones.Add(Entry);
			Total += Entry.Value;
		}
		Bones.Sort([](const TPair<int32, uint64>& A, const TPair<int32, uint64>& B) { return A.Value > B.Value; });

		// The bones that actually carry this part's surface. A bone here that is nowhere near the
		// part's root is the first thing to look at.
		FString Top;
		for (int32 Index = 0; Index < Bones.Num() && Index < 5; ++Index)
		{
			const FName BoneName = RefSkeleton.IsValidIndex(Bones[Index].Key) ? RefSkeleton.GetBoneName(Bones[Index].Key) : NAME_None;
			const double Share = Total > 0 ? 100.0 * static_cast<double>(Bones[Index].Value) / static_cast<double>(Total) : 0.0;
			Top += FString::Printf(TEXT("%s%s %.0f%%"), Index > 0 ? TEXT(", ") : TEXT(""), *BoneName.ToString(), Share);
		}

		UE_LOG(LogPartKit, Display, TEXT("  %-12s %6d vertices   %s"),
			*PartMap->Parts[PartIndex].PartName.ToString(), Stats.VerticesPerGroup[PartIndex], *Top);
	}
}

void UPartDamageComponent::BuildVertexOwners()
{
	VertexOwnerByLOD.Reset();

	FSkeletalMeshRenderData* RenderData = Mesh ? Mesh->GetSkeletalMeshRenderData() : nullptr;
	if (!RenderData || !PartMap || BonePart.IsEmpty())
	{
		return;
	}

	// Every bone mapped to the part its weight counts toward, fallback included - so a vertex
	// hanging mostly off the pelvis is weighed as the core rather than as nobody's.
	TArray<int32> BoneToPart;
	BoneToPart.SetNum(BonePart.Num());
	for (int32 Bone = 0; Bone < BonePart.Num(); ++Bone)
	{
		BoneToPart[Bone] = ResolvePartIndex(Bone);
	}

	VertexOwnerByLOD.SetNum(RenderData->LODRenderData.Num());
	for (int32 LODIndex = 0; LODIndex < VertexOwnerByLOD.Num(); ++LODIndex)
	{
		PartKit::FOwnerStats Stats;
		const bool bLogThisLOD = bLogPartMap && LODIndex == 0;

		VertexOwnerByLOD[LODIndex] = PartKit::GetVertexOwners(
			Mesh, LODIndex, BoneToPart, PartMap->Parts.Num(), bLogThisLOD ? &Stats : nullptr);

		if (bLogThisLOD && !VertexOwnerByLOD[LODIndex].IsEmpty())
		{
			LogPartMap(Stats);
		}

		if (VertexOwnerByLOD[LODIndex].IsEmpty())
		{
			UE_LOG(LogPartKit, Warning,
				TEXT("'%s' LOD %d has no CPU copy of its skin weights (enable Allow CPU Access for cooked builds). ")
				TEXT("Parts on that LOD will not flash, and Detach will fall back to hiding bones."),
				*GetNameSafe(Mesh->GetSkinnedAsset()), LODIndex);
		}
	}
}

void UPartDamageComponent::OnRep_PartStates()
{
	if (!PartMap || !Mesh || BonePart.IsEmpty() || BreakVisualsApplied.Num() != PartStates.Num())
	{
		return;
	}

	// Breaks are state: every client rebuilds the visuals from it, which is also why a player
	// joining late sees the arm already missing. Outermost first, so an arm claims its hand.
	TArray<TPair<int32, FVector>> NewlyShown;
	for (const int32 PartIndex : PartsByDepth)
	{
		if (!PartStates[PartIndex].bBroken || BreakVisualsApplied[PartIndex])
		{
			continue;
		}

		// Locations first, while the bones are still visible to read from.
		for (int32 Index = 0; Index < PartStates.Num(); ++Index)
		{
			if ((Index == PartIndex || IsNestedIn(Index, PartIndex)) && !BreakVisualsApplied[Index])
			{
				NewlyShown.Emplace(Index, GetPartRootLocation(Index));
			}
		}

		// The hit that caused this never reached us, only its outcome - so no direction to
		// throw it in. A detached piece gets pushed out from the body instead.
		ApplyBreakVisuals(PartIndex, GetPartRootLocation(PartIndex), FVector::ZeroVector);
	}

	BroadcastBroken(NewlyShown);
}

void UPartDamageComponent::MulticastReaction_Implementation(int32 BoneIndex, FVector_NetQuantize Location, FVector_NetQuantizeNormal Direction, float Strength)
{
	RecordReaction(BoneIndex, Location, Direction, Strength);
	FlashPart(ResolvePartIndex(BoneIndex));
}

void UPartDamageComponent::SetupHitFlash()
{
	if (!HitFlashMaterial || !Mesh || !PartMap || VertexOwnerByLOD.IsEmpty())
	{
		return;
	}

	// Write each vertex's part into its vertex colour, once. From then on a hit only ever has
	// to say which part it was - never which vertices - and the overlay works out the rest
	// per pixel. The owners are the same table Detach cuts from, so the region that flashed is
	// exactly the region that comes off.
	for (int32 LODIndex = 0; LODIndex < VertexOwnerByLOD.Num(); ++LODIndex)
	{
		const TArray<int32>& Owners = VertexOwnerByLOD[LODIndex];
		if (Owners.IsEmpty())
		{
			continue;
		}

		TArray<FColor> Colors;
		Colors.Init(FColor(0, 0, 0, 255), Owners.Num());

		for (int32 Vertex = 0; Vertex < Owners.Num(); ++Vertex)
		{
			const int32 PartIndex = Owners[Vertex];
			if (!PartMap->Parts.IsValidIndex(PartIndex) || PartIndex >= 254)
			{
				continue;
			}

			// Whole bytes, not floats: the part index has to survive the trip to the GPU exactly.
			const float Multiplier = PartMap->Parts[PartIndex].DamageMultiplier;
			Colors[Vertex].R = static_cast<uint8>(PartIndex + 1);
			Colors[Vertex].G = static_cast<uint8>(FMath::Clamp(FMath::RoundToInt(Multiplier / 4.f * 255.f), 0, 255));
		}

		Mesh->SetVertexColorOverride(LODIndex, Colors);
	}

	HitFlashInstance = UMaterialInstanceDynamic::Create(HitFlashMaterial, this);
	Mesh->SetOverlayMaterial(HitFlashInstance);

	// Long ago, so nothing is mid-flash on the first frame.
	PartHitTimes.Init(-1000.f, PartMap->Parts.Num());
	FlashPart(INDEX_NONE);
}

void UPartDamageComponent::FlashPart(int32 PartIndex)
{
	if (!HitFlashInstance)
	{
		return;
	}

	if (PartHitTimes.IsValidIndex(PartIndex) && PartIndex < MaxFlashParts && GetWorld())
	{
		PartHitTimes[PartIndex] = GetWorld()->GetTimeSeconds();
	}

	auto TimeOf = [this](int32 Index)
	{
		return PartHitTimes.IsValidIndex(Index) ? PartHitTimes[Index] : -1000.f;
	};

	// The only thing the CPU does per hit: hand over when. The material fades it from there.
	HitFlashInstance->SetVectorParameterValue(TEXT("HitTimesA"), FLinearColor(TimeOf(0), TimeOf(1), TimeOf(2), TimeOf(3)));
	HitFlashInstance->SetVectorParameterValue(TEXT("HitTimesB"), FLinearColor(TimeOf(4), TimeOf(5), TimeOf(6), TimeOf(7)));
}

void UPartDamageComponent::RecordReaction(int32 BoneIndex, const FVector& Location, const FVector& Direction, float Strength)
{
	if (BoneIndex == INDEX_NONE || Reactions.IsEmpty())
	{
		return;
	}

	// Fixed ring with serial numbers rather than a queue that gets drained: the anim node
	// remembers the last serial it saw, so it never double-applies a hit and several nodes
	// can read the same buffer without stealing from each other.
	FPartReaction& Slot = Reactions[NextReactionSerial % ReactionBufferSize];
	Slot.Serial = NextReactionSerial++;
	Slot.BoneIndex = BoneIndex;
	Slot.Location = Location;
	Slot.Direction = Direction;
	Slot.Strength = Strength;
}

void UPartDamageComponent::GetReactionsSince(int32 Serial, TArray<FPartReaction>& Out) const
{
	for (const FPartReaction& Reaction : Reactions)
	{
		if (Reaction.Serial > Serial)
		{
			Out.Add(Reaction);
		}
	}
}

FName UPartDamageComponent::ResolvePart(FName Bone) const
{
	const int32 PartIndex = ResolvePartIndex(Mesh ? Mesh->GetBoneIndex(Bone) : INDEX_NONE);
	return (PartMap && PartMap->Parts.IsValidIndex(PartIndex)) ? PartMap->Parts[PartIndex].PartName : NAME_None;
}

float UPartDamageComponent::GetPartHealth(FName PartName) const
{
	const int32 PartIndex = PartMap ? PartMap->FindPartIndex(PartName) : INDEX_NONE;
	return PartStates.IsValidIndex(PartIndex) ? PartStates[PartIndex].Health : 0.f;
}

bool UPartDamageComponent::IsPartBroken(FName PartName) const
{
	const int32 PartIndex = PartMap ? PartMap->FindPartIndex(PartName) : INDEX_NONE;
	return PartStates.IsValidIndex(PartIndex) && PartStates[PartIndex].bBroken;
}
