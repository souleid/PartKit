#pragma once

#include "CoreMinimal.h"

class USkeletalMeshComponent;
class UProceduralMeshComponent;

namespace PartKit
{
	struct FDetachParams
	{
		FVector LinearVelocity = FVector::ZeroVector;
		FVector AngularVelocityDegrees = FVector::ZeroVector;

		/** Seconds before the piece is cleaned up. 0 keeps it for good. */
		float LifeSpan = 0.f;
	};

	/** The LOD being drawn right now, clamped to what the mesh has. INDEX_NONE without render data. */
	int32 GetDrawnLOD(const USkeletalMeshComponent* Mesh);

	/** What the owner pass found. Filled only when asked for - it is for diagnosing a part map. */
	struct FOwnerStats
	{
		int32 Vertices = 0;

		/**
		 * Vertices drawn by a different section than the one whose declared vertex range holds
		 * them. Non-zero means trusting the declared ranges would have read those vertices'
		 * skin weights through the wrong bone palette.
		 */
		int32 SectionRangeMismatches = 0;

		/** Per group: how many vertices it owns, and how much weight each mesh bone put into them. */
		TArray<int32> VerticesPerGroup;
		TArray<TMap<int32, uint64>> BoneWeightPerGroup;
	};

	/**
	 * For every vertex of a LOD, the group that carries the most total skin weight -
	 * INDEX_NONE where bones outside every group outweigh the rest. Empty when the LOD has no
	 * CPU copy of its skin weights.
	 *
	 * Weight is summed per group, not compared per bone. Take a shoulder vertex weighted
	 * clavicle 0.40, upperarm 0.35, upperarm_twist 0.25: the heaviest single bone is the
	 * clavicle, so a per-bone rule hands it to the body - yet 0.60 of it moves with the arm.
	 * Twist bones exist precisely to split a limb's weight like that, so a per-bone rule is
	 * wrong systematically, and wrong exactly at the joints where a cut lands.
	 *
	 * This is the one ownership rule in the plugin. Whatever marks a part on the surface and
	 * whatever cuts a part off both read its result, so the region that flashed and the piece
	 * that came off cannot be two different shapes.
	 */
	TArray<int32> GetVertexOwners(
		const USkeletalMeshComponent* Mesh,
		int32 LODIndex,
		const TArray<int32>& BoneToGroup,
		int32 NumGroups,
		FOwnerStats* OutStats = nullptr);

	/**
	 * Cut the marked vertices' triangles out of a skinned mesh's current pose and spawn them
	 * as a rigid, simulating piece.
	 *
	 * The engine has every ingredient for this - render data, skin weights, the skinning
	 * matrices for the pose on screen, a mesh component that takes arbitrary triangles - and
	 * no function that puts them together. This is that function.
	 *
	 * VertexInPiece is indexed by vertex of LODIndex. A triangle goes to the piece when at
	 * least two of its corners are marked; each corner is skinned exactly the way the GPU drew
	 * it this frame, so the piece leaves from where the part actually was, mid-swing or not.
	 *
	 * Returns null when there is nothing to cut - no marked triangles, or no CPU copy of the
	 * render data to read from. The caller decides what to do instead.
	 */
	UProceduralMeshComponent* SpawnDetachedPiece(
		USkeletalMeshComponent* Mesh,
		int32 LODIndex,
		const TArray<bool>& VertexInPiece,
		const FDetachParams& Params);
}
