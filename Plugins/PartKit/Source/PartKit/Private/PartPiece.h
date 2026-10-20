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

	/**
	 * Cut the triangles owned by the marked bones out of a skinned mesh's current pose and
	 * spawn them as a rigid, simulating piece.
	 *
	 * The engine has every ingredient for this - render data, skin weights, the skinning
	 * matrices for the pose on screen, a mesh component that takes arbitrary triangles - and
	 * no function that puts them together. This is that function.
	 *
	 * BoneInPiece is indexed by mesh bone. A triangle goes to the piece when at least two of
	 * its corners are owned, by heaviest weight, by marked bones; a corner is skinned exactly
	 * the way the GPU would have drawn it this frame, so the piece leaves from where the part
	 * actually was, mid-swing or not.
	 *
	 * Returns null when there is nothing to cut - no marked triangles, or no CPU copy of the
	 * render data to read from. The caller decides what to do instead.
	 */
	UProceduralMeshComponent* SpawnDetachedPiece(
		USkeletalMeshComponent* Mesh,
		const TArray<bool>& BoneInPiece,
		const FDetachParams& Params);

	/**
	 * The mesh bone that owns each vertex of a LOD, by heaviest weight - INDEX_NONE where a
	 * vertex has no weights. Empty when the LOD has no CPU copy of its skin weights.
	 *
	 * The same rule SpawnDetachedPiece cuts by. Anything that marks a part on the surface has
	 * to agree with it exactly, or the region that flashed and the piece that came off would
	 * be two different shapes.
	 */
	TArray<int32> GetVertexOwners(const USkeletalMeshComponent* Mesh, int32 LODIndex);
}
