#include "PartPiece.h"

#include "Components/SkeletalMeshComponent.h"
#include "Engine/CollisionProfile.h"
#include "Engine/SkinnedAsset.h"
#include "Engine/SkinnedAssetCommon.h"
#include "Engine/World.h"
#include "GameFramework/Actor.h"
#include "Materials/MaterialInterface.h"
#include "ProceduralMeshComponent.h"
#include "Rendering/SkeletalMeshLODRenderData.h"
#include "Rendering/SkeletalMeshRenderData.h"
#include "Rendering/SkinWeightVertexBuffer.h"

namespace PartKit
{
namespace
{
	/** Roughly how many points the collision hull is cooked from. Enough to land on. */
	constexpr int32 HullPointBudget = 200;

	/** One material's worth of the piece. Becomes one procedural mesh section. */
	struct FPieceSection
	{
		int32 MaterialIndex = INDEX_NONE;
		TArray<FVector> Positions;
		TArray<FVector> Normals;
		TArray<FVector2D> UVs;
		TArray<FProcMeshTangent> Tangents;
		TArray<int32> Triangles;

		/** Source vertex -> index in this section, so shared corners stay shared. */
		TMap<uint32, int32> Remap;
	};

	/** Everything read from the mesh, gathered once so the loops below stay readable. */
	struct FSource
	{
		const FSkinWeightVertexBuffer* Weights = nullptr;
		const FRawStaticIndexBuffer16or32Interface* Indices = nullptr;
		const FPositionVertexBuffer* Positions = nullptr;
		const FStaticMeshVertexBuffer* Attributes = nullptr;
		TArray<FMatrix44f> RefToLocal;
		uint32 MaxInfluences = 0;
	};

	/** Heaviest-weighted bone of a vertex, as a mesh bone index. Ties go to the first found. */
	int32 DominantBone(const FSource& Source, const FSkelMeshRenderSection& Section, uint32 Vertex)
	{
		int32 Best = INDEX_NONE;
		uint16 BestWeight = 0;

		for (uint32 Influence = 0; Influence < Source.MaxInfluences; ++Influence)
		{
			const uint16 Weight = Source.Weights->GetBoneWeight(Vertex, Influence);
			if (Weight > BestWeight)
			{
				const uint32 LocalBone = Source.Weights->GetBoneIndex(Vertex, Influence);
				if (Section.BoneMap.IsValidIndex(LocalBone))
				{
					Best = Section.BoneMap[LocalBone];
					BestWeight = Weight;
				}
			}
		}
		return Best;
	}

	/**
	 * Linear blend skinning, done on the CPU the way the GPU just did it: each influence
	 * moves the reference-pose vertex by its bone's ref-to-local matrix, and the results are
	 * averaged by weight. Normals and tangents ride along so lighting and normal maps on the
	 * piece match the body it came off.
	 */
	void SkinVertex(
		const FSource& Source,
		const FSkelMeshRenderSection& Section,
		uint32 Vertex,
		FVector& OutPosition,
		FVector& OutNormal,
		FProcMeshTangent& OutTangent)
	{
		const FVector3f RefPosition = Source.Positions->VertexPosition(Vertex);
		const FVector4f RefTangentZ = Source.Attributes->VertexTangentZ(Vertex);
		const FVector3f RefNormal(RefTangentZ);
		const FVector3f RefTangentX(Source.Attributes->VertexTangentX(Vertex));

		FVector3f Position(0.f);
		FVector3f Normal(0.f);
		FVector3f TangentX(0.f);
		float TotalWeight = 0.f;

		for (uint32 Influence = 0; Influence < Source.MaxInfluences; ++Influence)
		{
			const uint16 Weight = Source.Weights->GetBoneWeight(Vertex, Influence);
			if (Weight == 0)
			{
				continue;
			}

			const uint32 LocalBone = Source.Weights->GetBoneIndex(Vertex, Influence);
			if (!Section.BoneMap.IsValidIndex(LocalBone))
			{
				continue;
			}

			const int32 MeshBone = Section.BoneMap[LocalBone];
			if (!Source.RefToLocal.IsValidIndex(MeshBone))
			{
				continue;
			}

			const FMatrix44f& Skin = Source.RefToLocal[MeshBone];
			const float W = static_cast<float>(Weight);

			Position += FVector3f(Skin.TransformPosition(RefPosition)) * W;
			Normal += FVector3f(Skin.TransformVector(RefNormal)) * W;
			TangentX += FVector3f(Skin.TransformVector(RefTangentX)) * W;
			TotalWeight += W;
		}

		if (TotalWeight > 0.f)
		{
			Position /= TotalWeight;
		}
		else
		{
			// Unweighted vertex: leave it where the reference pose puts it.
			Position = RefPosition;
			Normal = RefNormal;
			TangentX = RefTangentX;
		}

		OutPosition = FVector(Position);
		OutNormal = FVector(Normal.GetSafeNormal());

		// TangentZ.W carries the bitangent sign; a negative one means the UVs are mirrored.
		OutTangent = FProcMeshTangent(FVector(TangentX.GetSafeNormal()), RefTangentZ.W < 0.f);
	}
}

UProceduralMeshComponent* SpawnDetachedPiece(
	USkeletalMeshComponent* Mesh,
	const TArray<bool>& BoneInPiece,
	const FDetachParams& Params)
{
	UWorld* World = Mesh ? Mesh->GetWorld() : nullptr;
	FSkeletalMeshRenderData* RenderData = Mesh ? Mesh->GetSkeletalMeshRenderData() : nullptr;
	if (!World || !RenderData || RenderData->LODRenderData.IsEmpty())
	{
		return nullptr;
	}

	// Cut from the LOD being drawn, so the piece is exactly what was on screen.
	const int32 LODIndex = FMath::Clamp(Mesh->GetPredictedLODLevel(), 0, RenderData->LODRenderData.Num() - 1);
	const FSkeletalMeshLODRenderData& LOD = RenderData->LODRenderData[LODIndex];

	FSource Source;
	Source.Weights = Mesh->GetSkinWeightBuffer(LODIndex);
	Source.Indices = LOD.MultiSizeIndexContainer.GetIndexBuffer();
	Source.Positions = &LOD.StaticVertexBuffers.PositionVertexBuffer;
	Source.Attributes = &LOD.StaticVertexBuffers.StaticMeshVertexBuffer;

	// All of this exists on the CPU only if the mesh keeps it there. In the editor it always
	// does; a cooked build drops it unless the mesh LOD has Allow CPU Access. Without it there
	// is nothing to cut, and the caller falls back to hiding the part.
	if (!Source.Weights
		|| !Source.Weights->GetDataVertexBuffer()->GetWeightData()
		|| !Source.Indices
		|| Source.Indices->Num() == 0
		|| !Source.Positions->GetVertexData()
		|| !Source.Attributes->GetTangentData()
		|| !Source.Attributes->GetTexCoordData())
	{
		return nullptr;
	}

	Source.MaxInfluences = Source.Weights->GetMaxBoneInfluences();

	// The skinning matrices for the pose on screen right now - taken before the caller hides
	// the bones, which would collapse them to a point.
	Mesh->CacheRefToLocalMatrices(Source.RefToLocal);

	auto IsOwned = [&BoneInPiece](int32 MeshBone)
	{
		return BoneInPiece.IsValidIndex(MeshBone) && BoneInPiece[MeshBone];
	};

	TArray<FPieceSection> Sections;

	for (const FSkelMeshRenderSection& Section : LOD.RenderSections)
	{
		if (Section.NumTriangles == 0 || Section.bDisabled)
		{
			continue;
		}

		FPieceSection* Out = nullptr;

		for (uint32 Triangle = 0; Triangle < Section.NumTriangles; ++Triangle)
		{
			const uint32 First = Section.BaseIndex + Triangle * 3;
			const uint32 Corners[3] =
			{
				Source.Indices->Get(First),
				Source.Indices->Get(First + 1),
				Source.Indices->Get(First + 2)
			};

			// Majority rule. A triangle straddling the cut goes with whichever side owns two
			// of its corners, which keeps the edge of the piece from being all slivers.
			int32 OwnedCorners = 0;
			for (const uint32 Corner : Corners)
			{
				OwnedCorners += IsOwned(DominantBone(Source, Section, Corner)) ? 1 : 0;
			}
			if (OwnedCorners < 2)
			{
				continue;
			}

			if (!Out)
			{
				Out = &Sections.AddDefaulted_GetRef();
				Out->MaterialIndex = Section.MaterialIndex;
			}

			for (const uint32 Corner : Corners)
			{
				int32* Existing = Out->Remap.Find(Corner);
				if (Existing)
				{
					Out->Triangles.Add(*Existing);
					continue;
				}

				FVector Position;
				FVector Normal;
				FProcMeshTangent Tangent;
				SkinVertex(Source, Section, Corner, Position, Normal, Tangent);

				const int32 NewIndex = Out->Positions.Add(Position);
				Out->Normals.Add(Normal);
				Out->Tangents.Add(Tangent);
				Out->UVs.Add(FVector2D(Source.Attributes->GetVertexUV(Corner, 0)));
				Out->Remap.Add(Corner, NewIndex);
				Out->Triangles.Add(NewIndex);
			}
		}
	}

	if (Sections.IsEmpty())
	{
		return nullptr;
	}

	FActorSpawnParameters SpawnParams;
	SpawnParams.ObjectFlags |= RF_Transient;
	SpawnParams.SpawnCollisionHandlingOverride = ESpawnActorCollisionHandlingMethod::AlwaysSpawn;

	AActor* PieceActor = World->SpawnActor<AActor>(AActor::StaticClass(), Mesh->GetComponentTransform(), SpawnParams);
	if (!PieceActor)
	{
		return nullptr;
	}

	UProceduralMeshComponent* Piece = NewObject<UProceduralMeshComponent>(PieceActor, TEXT("DetachedPiece"));
	Piece->bUseComplexAsSimpleCollision = false;
	PieceActor->SetRootComponent(Piece);
	Piece->RegisterComponent();

	// Vertices were skinned in the body's component space, so the piece takes the body's
	// component transform - scale included - and lines up without any per-vertex conversion.
	Piece->SetWorldTransform(Mesh->GetComponentTransform());

	const USkinnedAsset* Asset = Mesh->GetSkinnedAsset();
	const FSkeletalMeshLODInfo* LODInfo = Asset ? Asset->GetLODInfo(LODIndex) : nullptr;

	int32 TotalVertices = 0;
	for (const FPieceSection& Section : Sections)
	{
		TotalVertices += Section.Positions.Num();
	}

	const int32 HullStride = FMath::Max(1, TotalVertices / HullPointBudget);
	TArray<FVector> HullPoints;
	HullPoints.Reserve(HullPointBudget + Sections.Num());

	for (int32 SectionIndex = 0; SectionIndex < Sections.Num(); ++SectionIndex)
	{
		const FPieceSection& Section = Sections[SectionIndex];

		Piece->CreateMeshSection_LinearColor(
			SectionIndex,
			Section.Positions,
			Section.Triangles,
			Section.Normals,
			Section.UVs,
			TArray<FLinearColor>(),
			Section.Tangents,
			/*bCreateCollision=*/false);

		// Render sections index materials through the LOD's remap table when it has one.
		int32 MaterialIndex = Section.MaterialIndex;
		if (LODInfo && LODInfo->LODMaterialMap.IsValidIndex(MaterialIndex) && LODInfo->LODMaterialMap[MaterialIndex] != INDEX_NONE)
		{
			MaterialIndex = LODInfo->LODMaterialMap[MaterialIndex];
		}
		Piece->SetMaterial(SectionIndex, Mesh->GetMaterial(MaterialIndex));

		for (int32 Vertex = 0; Vertex < Section.Positions.Num(); Vertex += HullStride)
		{
			HullPoints.Add(Section.Positions[Vertex]);
		}
	}

	// One convex hull from a subsample of the piece. A concave arm becomes a fat capsule-ish
	// blob for collision, which is plenty for tumbling across a floor, and it cooks once.
	Piece->AddCollisionConvexMesh(HullPoints);

	Piece->SetCollisionProfileName(UCollisionProfile::PhysicsActor_ProfileName);

	// The piece starts out inside the body it came off. Letting the two collide would kick it
	// out at whatever speed the solver chose; it should only ever meet the world. And it
	// must not soak up shots aimed at whatever is behind it.
	Piece->SetCollisionResponseToChannel(ECC_PhysicsBody, ECR_Ignore);
	Piece->SetCollisionResponseToChannel(ECC_Pawn, ECR_Ignore);
	Piece->SetCollisionResponseToChannel(ECC_Visibility, ECR_Ignore);
	Piece->SetCollisionResponseToChannel(ECC_Camera, ECR_Ignore);

	Piece->SetSimulatePhysics(true);
	Piece->SetPhysicsLinearVelocity(Params.LinearVelocity);
	Piece->SetPhysicsAngularVelocityInDegrees(Params.AngularVelocityDegrees);

	if (Params.LifeSpan > 0.f)
	{
		PieceActor->SetLifeSpan(Params.LifeSpan);
	}

#if WITH_EDITOR
	PieceActor->SetActorLabel(FString::Printf(TEXT("DetachedPiece_%s"), *GetNameSafe(Mesh->GetOwner())));
#endif

	return Piece;
}

TArray<int32> GetVertexOwners(const USkeletalMeshComponent* Mesh, int32 LODIndex)
{
	TArray<int32> Owners;

	FSkeletalMeshRenderData* RenderData = Mesh ? Mesh->GetSkeletalMeshRenderData() : nullptr;
	if (!RenderData || !RenderData->LODRenderData.IsValidIndex(LODIndex))
	{
		return Owners;
	}

	const FSkeletalMeshLODRenderData& LOD = RenderData->LODRenderData[LODIndex];

	FSource Source;
	Source.Weights = Mesh->GetSkinWeightBuffer(LODIndex);
	if (!Source.Weights || !Source.Weights->GetDataVertexBuffer()->GetWeightData())
	{
		return Owners;
	}
	Source.MaxInfluences = Source.Weights->GetMaxBoneInfluences();

	Owners.Init(INDEX_NONE, LOD.StaticVertexBuffers.PositionVertexBuffer.GetNumVertices());

	for (const FSkelMeshRenderSection& Section : LOD.RenderSections)
	{
		// Each section maps its own small bone palette, so a vertex has to be read through
		// the section it belongs to.
		const uint32 End = Section.BaseVertexIndex + Section.NumVertices;
		for (uint32 Vertex = Section.BaseVertexIndex; Vertex < End; ++Vertex)
		{
			if (Owners.IsValidIndex(Vertex))
			{
				Owners[Vertex] = DominantBone(Source, Section, Vertex);
			}
		}
	}

	return Owners;
}
}
