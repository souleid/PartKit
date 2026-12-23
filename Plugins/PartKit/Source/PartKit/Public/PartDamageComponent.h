#pragma once

#include "CoreMinimal.h"
#include "Components/ActorComponent.h"
#include "Engine/NetSerialization.h"
#include "PartTypes.h"
#include "PartDamageComponent.generated.h"

class UMaterialInstanceDynamic;
class UMaterialInterface;
class USkeletalMeshComponent;

namespace PartKit { struct FOwnerStats; }

DECLARE_DYNAMIC_MULTICAST_DELEGATE_FourParams(FOnPartDamaged, FName, PartName, float, Damage, float, RemainingHealth, FVector, HitLocation);
DECLARE_DYNAMIC_MULTICAST_DELEGATE_ThreeParams(FOnPartBroken, FName, PartName, FName, RootBone, FVector, Location);

USTRUCT()
struct FPartState
{
	GENERATED_BODY()

	UPROPERTY()
	float Health = 0.f;

	UPROPERTY()
	bool bBroken = false;
};

/**
 * Turns "a bullet hit bone X" into "the left arm took 40 and came off".
 *
 * The engine already has every piece of this - the hit bone on FHitResult, a physics body
 * per bone, HideBoneByName, BreakConstraint - but no notion of a part tying them together.
 * This component is that notion, driven by one UPartMapAsset.
 *
 * Damage is server-side. Breaks are state and replicate, so a client that joins after the
 * arm came off still sees it gone. Recoils are presentation and go out unreliable: a
 * dropped one is invisible, a dropped break would not be.
 */
UCLASS(ClassGroup = (PartKit), meta = (BlueprintSpawnableComponent))
class PARTKIT_API UPartDamageComponent : public UActorComponent
{
	GENERATED_BODY()

public:
	UPartDamageComponent();

	UPROPERTY(EditAnywhere, BlueprintReadOnly, Category = "Parts")
	TObjectPtr<UPartMapAsset> PartMap;

	/**
	 * Seconds a detached piece stays in the world. 0 keeps it for good.
	 *
	 * Pieces are local and cosmetic: each machine cuts its own from the replicated break,
	 * so they land in slightly different places on each. Anything a player can pick up
	 * needs to be a replicated actor of its own, spawned from OnPartBroken.
	 */
	UPROPERTY(EditAnywhere, BlueprintReadOnly, Category = "Parts", meta = (ClampMin = "0.0"))
	float DetachedPieceLifeSpan = 30.f;

	/**
	 * Overlay material that flashes the part that was hit, and only that part. Optional.
	 *
	 * At BeginPlay the component writes each vertex's part into its vertex colour, once:
	 * R = part index + 1 (0 for none), G = the part's damage multiplier / 4, so weak points
	 * can flash harder. On a hit it updates one number - that part's hit time - in the
	 * vector parameters HitTimesA (parts 0-3) and HitTimesB (parts 4-7). Fading is the
	 * material's job, against Time, so a flash costs no CPU after the hit lands.
	 *
	 * The mesh's own materials are left alone; this draws as an extra layer over them.
	 */
	UPROPERTY(EditAnywhere, BlueprintReadOnly, Category = "Parts|Hit Flash")
	TObjectPtr<UMaterialInterface> HitFlashMaterial;

	/**
	 * Log how the mesh's vertices were divided between parts at BeginPlay: vertex count per
	 * part, and which bones carry the weight inside each. The quickest way to tell whether a
	 * surprising part boundary comes from the rig or from the plugin.
	 */
	UPROPERTY(EditAnywhere, Category = "Parts|Debug")
	bool bLogPartMap = false;

	UPROPERTY(BlueprintAssignable, Category = "Parts")
	FOnPartDamaged OnPartDamaged;

	/**
	 * Fires for the part that broke and for every part nested inside it.
	 *
	 * Location is the part's root bone at the moment it broke, taken before the bones are
	 * hidden. Nearly everything that listens here is a burst, a piece of debris or a sound,
	 * and the one thing all of those need is where - so the event carries it, rather than
	 * making every listener walk back from a name to a bone to a socket.
	 */
	UPROPERTY(BlueprintAssignable, Category = "Parts")
	FOnPartBroken OnPartBroken;

	/**
	 * Server only. Returns the damage actually dealt after the part's multiplier - 0 when the
	 * bone belongs to no part, or to one that has already broken.
	 */
	UFUNCTION(BlueprintCallable, BlueprintAuthorityOnly, Category = "Parts")
	float ApplyHit(FName HitBone, float BaseDamage, FVector HitLocation, FVector HitDirection);

	/** Convenience for trace results. Direction is taken from the trace itself. */
	UFUNCTION(BlueprintCallable, BlueprintAuthorityOnly, Category = "Parts")
	float ApplyHitResult(const FHitResult& Hit, float BaseDamage);

	UFUNCTION(BlueprintPure, Category = "Parts")
	FName ResolvePart(FName Bone) const;

	UFUNCTION(BlueprintPure, Category = "Parts")
	float GetPartHealth(FName PartName) const;

	UFUNCTION(BlueprintPure, Category = "Parts")
	bool IsPartBroken(FName PartName) const;

	/** Hits recorded after Serial. Read by the Part Hit React anim node, on the game thread. */
	void GetReactionsSince(int32 Serial, TArray<FPartReaction>& Out) const;

protected:
	virtual void BeginPlay() override;
	virtual void GetLifetimeReplicatedProps(TArray<FLifetimeProperty>& OutLifetimeProps) const override;

private:
	void BuildBoneTable();
	int32 ResolvePartIndex(int32 BoneIndex) const;
	bool IsNestedIn(int32 PartIndex, int32 AncestorPartIndex) const;
	FVector GetPartRootLocation(int32 PartIndex) const;

	/** Part index paired with where its root was when it went. */
	void BroadcastBroken(const TArray<TPair<int32, FVector>>& Broken);

	void BreakPart(int32 PartIndex, const FVector& HitLocation, const FVector& HitDirection);
	void ApplyBreakVisuals(int32 PartIndex, const FVector& HitLocation, const FVector& HitDirection);
	bool DetachPart(int32 PartIndex, const TArray<bool>& AlreadyGone, const FVector& HitDirection);

	void BuildVertexOwners();
	void LogPartMap(const PartKit::FOwnerStats& Stats) const;
	void SetupHitFlash();
	void FlashPart(int32 PartIndex);
	void RecordReaction(int32 BoneIndex, const FVector& Location, const FVector& Direction, float Strength);

	UFUNCTION()
	void OnRep_PartStates();

	UFUNCTION(NetMulticast, Unreliable)
	void MulticastReaction(int32 BoneIndex, FVector_NetQuantize Location, FVector_NetQuantizeNormal Direction, float Strength);

	UPROPERTY(ReplicatedUsing = OnRep_PartStates)
	TArray<FPartState> PartStates;

	UPROPERTY(Transient)
	TObjectPtr<USkeletalMeshComponent> Mesh;

	/** Mesh bone index -> index of the part that owns it. Built once so a hit is a lookup, not a walk. */
	TArray<int32> BonePart;

	/** Part index -> mesh bone index of its root. */
	TArray<int32> PartRootBone;

	/** Part index -> index of the part it sits inside, or INDEX_NONE. */
	TArray<int32> ParentPart;

	/** Outermost parts first, so an arm always claims its hand before the hand is looked at. */
	TArray<int32> PartsByDepth;

	/** Local only. Whether this machine has already made the part disappear. */
	TArray<bool> BreakVisualsApplied;

	/**
	 * Per LOD, the part that owns each vertex - the one carrying the most total skin weight.
	 * Computed once at BeginPlay and read by everything that needs to know where a part is on
	 * the surface: the hit flash colours from it, Detach cuts from it. One table, so the two
	 * can never disagree about where a part ends.
	 */
	TArray<TArray<int32>> VertexOwnerByLOD;

	UPROPERTY(Transient)
	TObjectPtr<UMaterialInstanceDynamic> HitFlashInstance;

	/** World time of each part's last hit, as handed to the overlay. */
	TArray<float> PartHitTimes;

	/** Two vector parameters, four parts each. Parts past this still work - they just do not flash. */
	static constexpr int32 MaxFlashParts = 8;

	static constexpr int32 ReactionBufferSize = 16;
	TArray<FPartReaction> Reactions;
	int32 NextReactionSerial = 1;
};
