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

	/** Per-group weight totals for one vertex. Groups are parts, so a handful; the last slot is "nobody". */
	using FGroupTotals = TArray<uint32, TInlineAllocator<16>>;

	/**
	 * The group a vertex belongs to: total weight per group, largest wins, ties to the lower
	 * index. Bones mapped to no group pool into a "nobody" slot that can win as well, so a
	 * vertex hanging mostly off unclaimed bones stays unclaimed rather than going to whichever
	 * claimed bone happens to touch it.
	 */
	int32 OwningGroup(
		const FSource& Source,
		const FSkelMeshRenderSection& Section,
		uint32 Vertex,
		const TArray<int32>& BoneToGroup,
		FGroupTotals& Totals)
	{
		const int32 Nobody = Totals.Num() - 1;
		for (uint32& Total : Totals)
		{
			Total = 0;
		}

		for (uint32 Influence = 0; Influence < Source.MaxInfluences; ++Influence)
		{
			const uint16 Weight = Source.Weights->GetBoneWeight(Vertex, Influence);
			if (Weight == 0)
			{
				continue;
			}

			// Each section maps its own small bone palette, so read through the section.
			const uint32 LocalBone = Source.Weights->GetBoneIndex(Vertex, Influence);
			if (!Section.BoneMap.IsValidIndex(LocalBone))
			{
				continue;
			}

			const int32 MeshBone = Section.BoneMap[LocalBone];
			const int32 Group = BoneToGroup.IsValidIndex(MeshBone) ? BoneToGroup[MeshBone] : INDEX_NONE;
			Totals[(Group >= 0 && Group < Nobody) ? Group : Nobody] += Weight;
		}

		int32 Best = INDEX_NONE;
		uint32 BestTotal = 0;
		for (int32 Group = 0; Group < Totals.Num(); ++Group)
		{
			if (Totals[Group] > BestTotal)
			{
				BestTotal = Totals[Group];
				Best = Group;
			}
		}

		return (Best == Nobody) ? INDEX_NONE : Best;
	}

	/** Whether the LOD's skin weights are on the CPU to be read at all. */
	bool HasCPUSkinWeights(const FSkinWeightVertexBuffer* Weights)
	{
		return Weights && Weights->GetDataVertexBuffer()->GetWeightData() != nullptr;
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

int32 GetDrawnLOD(const USkeletalMeshComponent* Mesh)
{
	const FSkeletalMeshRenderData* RenderData = Mesh ? Mesh->GetSkeletalMeshRenderData() : nullptr;
	if (!RenderData || RenderData->LODRenderData.IsEmpty())
	{
		return INDEX_NONE;
	}
	return FMath::Clamp(Mesh->GetPredictedLODLevel(), 0, RenderData->LODRenderData.Num() - 1);
}

UProceduralMeshComponent* SpawnDetachedPiece(
	USkeletalMeshComponent* Mesh,
	int32 LODIndex,
	const TArray<bool>& VertexInPiece,
	const FDetachParams& Params)
{
	UWorld* World = Mesh ? Mesh->GetWorld() : nullptr;
	FSkeletalMeshRenderData* RenderData = Mesh ? Mesh->GetSkeletalMeshRenderData() : nullptr;
	if (!World || !RenderData || !RenderData->LODRenderData.IsValidIndex(LODIndex))
	{
		return nullptr;
	}

	const FSkeletalMeshLODRenderData& LOD = RenderData->LODRenderData[LODIndex];

	FSource Source;
	Source.Weights = Mesh->GetSkinWeightBuffer(LODIndex);
	Source.Indices = LOD.MultiSizeIndexContainer.GetIndexBuffer();
	Source.Positions = &LOD.StaticVertexBuffers.PositionVertexBuffer;
	Source.Attributes = &LOD.StaticVertexBuffers.StaticMeshVertexBuffer;

	// All of this exists on the CPU only if the mesh keeps it there. In the editor it always
	// does; a cooked build drops it unless the mesh LOD has Allow CPU Access. Without it there
	// is nothing to cut, and the caller falls back to hiding the part.
	if (!HasCPUSkinWeights(Source.Weights)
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

	auto IsOwned = [&VertexInPiece](uint32 Vertex)
	{
		return VertexInPiece.IsValidIndex(Vertex) && VertexInPiece[Vertex];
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
				OwnedCorners += IsOwned(Corner) ? 1 : 0;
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

TArray<int32> GetVertexOwners(
	const USkeletalMeshComponent* Mesh,
	int32 LODIndex,
	const TArray<int32>& BoneToGroup,
	int32 NumGroups,
	FOwnerStats* OutStats)
{
	TArray<int32> Owners;

	FSkeletalMeshRenderData* RenderData = Mesh ? Mesh->GetSkeletalMeshRenderData() : nullptr;
	if (!RenderData || !RenderData->LODRenderData.IsValidIndex(LODIndex) || NumGroups <= 0)
	{
		return Owners;
	}

	const FSkeletalMeshLODRenderData& LOD = RenderData->LODRenderData[LODIndex];

	FSource Source;
	Source.Weights = Mesh->GetSkinWeightBuffer(LODIndex);
	Source.Indices = LOD.MultiSizeIndexContainer.GetIndexBuffer();
	if (!HasCPUSkinWeights(Source.Weights) || !Source.Indices || Source.Indices->Num() == 0)
	{
		return Owners;
	}
	Source.MaxInfluences = Source.Weights->GetMaxBoneInfluences();

	const int32 NumVertices = LOD.StaticVertexBuffers.PositionVertexBuffer.GetNumVertices();

	// Which section draws each vertex - read from the index buffer, not from the vertex range a
	// section declares. A vertex's skin weights are indices into the bone palette of the section
	// that draws it, so that section is the only one that can translate them into real bones.
	// Read through any other palette, the same numbers name entirely different bones.
	TArray<int32> SectionOf;
	SectionOf.Init(INDEX_NONE, NumVertices);

	for (int32 SectionIndex = 0; SectionIndex < LOD.RenderSections.Num(); ++SectionIndex)
	{
		const FSkelMeshRenderSection& Section = LOD.RenderSections[SectionIndex];
		const uint32 End = Section.BaseIndex + Section.NumTriangles * 3;

		for (uint32 Index = Section.BaseIndex; Index < End; ++Index)
		{
			const uint32 Vertex = Source.Indices->Get(Index);
			if (SectionOf.IsValidIndex(Vertex) && SectionOf[Vertex] == INDEX_NONE)
			{
				SectionOf[Vertex] = SectionIndex;
			}
		}
	}

	if (OutStats)
	{
		*OutStats = FOwnerStats();
		OutStats->Vertices = NumVertices;
		OutStats->VerticesPerGroup.SetNumZeroed(NumGroups);
		OutStats->BoneWeightPerGroup.SetNum(NumGroups);

		for (int32 SectionIndex = 0; SectionIndex < LOD.RenderSections.Num(); ++SectionIndex)
		{
			const FSkelMeshRenderSection& Section = LOD.RenderSections[SectionIndex];
			const uint32 End = Section.BaseVertexIndex + Section.NumVertices;

			for (uint32 Vertex = Section.BaseVertexIndex; Vertex < End; ++Vertex)
			{
				if (SectionOf.IsValidIndex(Vertex) && SectionOf[Vertex] != INDEX_NONE && SectionOf[Vertex] != SectionIndex)
				{
					++OutStats->SectionRangeMismatches;
				}
			}
		}
	}

	Owners.Init(INDEX_NONE, NumVertices);

	// One slot per group plus "nobody", reused for every vertex.
	FGroupTotals Totals;
	Totals.SetNumZeroed(NumGroups + 1);

	for (int32 Vertex = 0; Vertex < NumVertices; ++Vertex)
	{
		// Never drawn, so never seen: nothing to own.
		if (SectionOf[Vertex] == INDEX_NONE)
		{
			continue;
		}

		const FSkelMeshRenderSection& Section = LOD.RenderSections[SectionOf[Vertex]];
		const int32 Owner = OwningGroup(Source, Section, Vertex, BoneToGroup, Totals);
		Owners[Vertex] = Owner;

		if (OutStats && Owner >= 0 && Owner < NumGroups)
		{
			++OutStats->VerticesPerGroup[Owner];

			for (uint32 Influence = 0; Influence < Source.MaxInfluences; ++Influence)
			{
				const uint16 Weight = Source.Weights->GetBoneWeight(Vertex, Influence);
				const uint32 LocalBone = Source.Weights->GetBoneIndex(Vertex, Influence);
				if (Weight > 0 && Section.BoneMap.IsValidIndex(LocalBone))
				{
					OutStats->BoneWeightPerGroup[Owner].FindOrAdd(Section.BoneMap[LocalBone]) += Weight;
				}
			}
		}
	}

	return Owners;
}
}
