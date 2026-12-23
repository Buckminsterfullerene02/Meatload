// Add a new asset action on cooked skeletal meshes to rebuild them from render data into a new, uncooked, editable skeletal mesh
// UE5 goes through a mesh description, UE4 through skeletal mesh import data (which can also carry the morph targets)

#include "Visual/VisualAssetCopy.h"
#include "MeatloadCompat.h"

#include "Engine/SkeletalMesh.h"
#include "Engine/SkeletalMeshSocket.h"
#include "Rendering/SkeletalMeshModel.h"
#include "Rendering/SkeletalMeshRenderData.h"
#include "Rendering/SkeletalMeshLODModel.h"
#include "Rendering/SkeletalMeshLODRenderData.h"
#if MEATLOAD_UE5
#include "DynamicMesh/DynamicMesh3.h"
#include "DynamicMeshToMeshDescription.h"
#include "SkeletalMeshAttributes.h"
#include "SkeletalMeshLODRenderDataToDynamicMesh.h"
#else
#include "Animation/MorphTarget.h"
#include "Rendering/SkeletalMeshLODImporterData.h"
#endif

#include "ContentBrowserMenuContexts.h"
#include "ToolMenus.h"
#include "AssetRegistry/AssetData.h"
#include "AssetRegistry/AssetRegistryModule.h"
#include "AssetToolsModule.h"
#include "IAssetTools.h"
#include "Dialogs/DlgPickAssetPath.h"
#include "Subsystems/AssetEditorSubsystem.h"
#include "Editor.h"
#include "RenderingThread.h"
#include "Misc/App.h"
#include "Misc/DelayedAutoRegister.h"
#include "Misc/MessageDialog.h"
#include "Misc/PackageName.h"
#include "Modules/ModuleManager.h"
#include "UObject/Package.h"

#define LOCTEXT_NAMESPACE "MeatloadSkeletalMeshCopy"

DEFINE_LOG_CATEGORY_STATIC(LogMeatloadSkeletalMesh, Log, All);

namespace CookedSkeletalMeshCopyAction
{
	static bool IsCookedSkeletalMeshAsset(const FAssetData& AssetData)
	{
		return AssetData.IsValid()
			&& UE::MeatloadCompat::IsCookedPackageFlags(AssetData.PackageFlags)
			&& UE::MeatloadCompat::IsAssetClass(AssetData, USkeletalMesh::StaticClass());
	}

	// Streams in every LOD the cooked mesh has on disk, so lower LODs have render data to copy
	static void StreamInAllLODs(USkeletalMesh* Mesh)
	{
#if !MEATLOAD_UE5
		// Without rendering (commandlets) the render resources never initialize and the wait would not end
		if (!FApp::CanEverRender())
		{
			return;
		}
#endif
		Mesh->WaitForPendingInitOrStreaming();
#if MEATLOAD_UE5
		const FStreamableRenderResourceState State = Mesh->GetStreamableResourceState();
		if (State.bSupportsStreaming && State.NumResidentLODs < State.MaxNumLODs)
		{
			Mesh->StreamIn(State.MaxNumLODs, /*bHighPrio=*/true);
			Mesh->WaitForPendingInitOrStreaming();
		}
#endif
		// The UE4 editor loads every cooked LOD up front (streaming one in would look for it in the DDC)
	}

	static bool HasCopyableGeometry(FSkeletalMeshLODRenderData& LODData)
	{
#if !MEATLOAD_UE5
		if (LODData.bIsCookedOut || !LODData.SkinWeightVertexBuffer.GetNeedsCPUAccess())
		{
			return false;
		}
#endif
		return LODData.StaticVertexBuffers.PositionVertexBuffer.GetNumVertices() > 0
			&& LODData.StaticVertexBuffers.StaticMeshVertexBuffer.GetAllowCPUAccess()
			&& LODData.MultiSizeIndexContainer.IsIndexBufferValid();
	}

	// Cooked meshes lose ImportedMaterialSlotName (editor-only), which the build uses to match polygon groups to slots
	static TArray<FSkeletalMaterial> MakeMaterialsWithSlotNames(const TArray<FSkeletalMaterial>& SourceMaterials)
	{
		TArray<FSkeletalMaterial> Materials = SourceMaterials;
		for (int32 Index = 0; Index < Materials.Num(); ++Index)
		{
			FSkeletalMaterial& Material = Materials[Index];
			if (Material.MaterialSlotName.IsNone())
			{
				Material.MaterialSlotName = *FString::Printf(TEXT("Slot_%d"), Index);
			}
			if (Material.ImportedMaterialSlotName.IsNone())
			{
				Material.ImportedMaterialSlotName = Material.MaterialSlotName;
			}
		}
#if !MEATLOAD_UE5
		// The UE4 build finds a face's slot by the first matching imported name, so duplicates would merge slots
		TSet<FName> ImportedNames;
		for (int32 Index = 0; Index < Materials.Num(); ++Index)
		{
			FName& ImportedName = Materials[Index].ImportedMaterialSlotName;
			while (ImportedNames.Contains(ImportedName))
			{
				ImportedName = *FString::Printf(TEXT("%s_%d"), *ImportedName.ToString(), Index);
			}
			ImportedNames.Add(ImportedName);
		}
#endif
		return Materials;
	}

	static void CopyAssetSettings(USkeletalMesh* Source, USkeletalMesh* Target)
	{
		Target->SetSkeleton(Source->GetSkeleton());
		Target->SetRefSkeleton(Source->GetRefSkeleton());
		Target->CalculateInvRefMatrices();
		Target->SetMaterials(MakeMaterialsWithSlotNames(Source->GetMaterials()));
		Target->SetPhysicsAsset(Source->GetPhysicsAsset());
		Target->SetShadowPhysicsAsset(Source->GetShadowPhysicsAsset());
		Target->SetPostProcessAnimBlueprint(Source->GetPostProcessAnimBlueprint());
		Target->SetLODSettings(Source->GetLODSettings());
		Target->SetDefaultAnimatingRig(Source->GetDefaultAnimatingRig());
		Target->SetPositiveBoundsExtension(Source->GetPositiveBoundsExtension());
		Target->SetNegativeBoundsExtension(Source->GetNegativeBoundsExtension());
#if MEATLOAD_UE5
		Target->NaniteSettings = Source->NaniteSettings;
#else
		Target->SetImportedBounds(Source->GetImportedBounds());
#endif

		for (const USkeletalMeshSocket* Socket : Source->GetMeshOnlySocketList())
		{
			if (Socket)
			{
#if MEATLOAD_UE5
				Target->AddSocket(DuplicateObject<USkeletalMeshSocket>(Socket, Target), /*bAddToSkeleton=*/false);
#else
				Target->GetMeshOnlySocketList().Add(DuplicateObject<USkeletalMeshSocket>(Socket, Target));
#endif
			}
		}
	}

	static FSkeletalMeshLODInfo MakeLODInfo(const FSkeletalMeshLODInfo* SourceInfo, int32 NewLODIndex)
	{
		FSkeletalMeshLODInfo Info;
		if (SourceInfo)
		{
			Info.ScreenSize = SourceInfo->ScreenSize;
			Info.LODHysteresis = SourceInfo->LODHysteresis;
#if MEATLOAD_UE5
			// On UE4 CopyLOD applies the map to the faces, since rebuilding can reorder the sections it is indexed by
			Info.LODMaterialMap = SourceInfo->LODMaterialMap;
#endif
			Info.bAllowCPUAccess = SourceInfo->bAllowCPUAccess;
			Info.bSupportUniformlyDistributedSampling = SourceInfo->bSupportUniformlyDistributedSampling;
			Info.SkinCacheUsage = SourceInfo->SkinCacheUsage;
		}

		// The geometry comes from render data, so keep it as is: no reduction, no recomputed normals or tangents
		Info.bHasBeenSimplified = false;
		Info.ReductionSettings.BaseLOD = NewLODIndex;
		Info.ReductionSettings.NumOfTrianglesPercentage = 1.0f;
		Info.ReductionSettings.NumOfVertPercentage = 1.0f;
		Info.ReductionSettings.MaxNumOfTriangles = MAX_int32;
		Info.ReductionSettings.MaxNumOfVerts = MAX_int32;
		Info.BuildSettings.bRecomputeNormals = false;
		Info.BuildSettings.bRecomputeTangents = false;
		return Info;
	}

#if MEATLOAD_UE5
	static bool CopyLOD(USkeletalMesh* Source, int32 SourceLODIndex, const FSkeletalMeshLODRenderData& LODData, USkeletalMesh* Target, int32 NewLODIndex)
	{
		using namespace UE::Geometry;

		FDynamicMesh3 DynamicMesh;
		FSkeletalMeshLODRenderDataToDynamicMesh::ConversionOptions ConversionOptions;
		if (!FSkeletalMeshLODRenderDataToDynamicMesh::Convert(&LODData, Source->GetRefSkeleton(), ConversionOptions, DynamicMesh))
		{
			return false;
		}

		Target->GetImportedModel()->LODModels.Add(new FSkeletalMeshLODModel);
		FMeshDescription* MeshDescription = Target->CreateMeshDescription(NewLODIndex);
		if (!MeshDescription)
		{
			return false;
		}

		FSkeletalMeshAttributes Attributes(*MeshDescription);
		Attributes.Register();

		FDynamicMeshToMeshDescription Converter;
		Converter.Convert(&DynamicMesh, *MeshDescription, /*bCopyTangents=*/true);

		// Polygon group N holds the triangles of material index N
		const TArray<FSkeletalMaterial>& Materials = Target->GetMaterials();
		TPolygonGroupAttributesRef<FName> SlotNames = Attributes.GetPolygonGroupMaterialSlotNames();
		for (const FPolygonGroupID GroupID : MeshDescription->PolygonGroups().GetElementIDs())
		{
			if (Materials.IsValidIndex(GroupID.GetValue()))
			{
				SlotNames.Set(GroupID, Materials[GroupID.GetValue()].ImportedMaterialSlotName);
			}
		}

		return Target->CommitMeshDescription(NewLODIndex);
	}
#else
	// Converts one LOD's render buffers into import data. Points match render vertices one to one, so morph deltas keep their indices
	static bool MakeImportData(const USkeletalMesh* Source, int32 SourceLODIndex, const FSkeletalMeshLODRenderData& LODData, const TArray<FSkeletalMaterial>& Materials, FSkeletalMeshImportData& Out)
	{
		const FPositionVertexBuffer& Positions = LODData.StaticVertexBuffers.PositionVertexBuffer;
		const FStaticMeshVertexBuffer& Vertices = LODData.StaticVertexBuffers.StaticMeshVertexBuffer;
		const FColorVertexBuffer& Colors = LODData.StaticVertexBuffers.ColorVertexBuffer;
		const FSkinWeightVertexBuffer& SkinWeights = LODData.SkinWeightVertexBuffer;
		const FReferenceSkeleton& RefSkeleton = Source->GetRefSkeleton();
		const uint32 NumVertices = Positions.GetNumVertices();
		const uint32 NumTexCoords = FMath::Min<uint32>(Vertices.GetNumTexCoords(), MAX_TEXCOORDS);
		if (Vertices.GetNumVertices() != NumVertices || SkinWeights.GetNumVertices() != NumVertices)
		{
			return false;
		}

		TArray<uint32> Indices;
		LODData.MultiSizeIndexContainer.GetIndexBuffer(Indices);

		Out.NumTexCoords = NumTexCoords;
		Out.bHasNormals = true;
		Out.bHasTangents = true;
		Out.bHasVertexColors = Colors.GetNumVertices() == NumVertices;

		for (const FSkeletalMaterial& Material : Materials)
		{
			SkeletalMeshImportData::FMaterial& ImportedMaterial = Out.Materials.AddDefaulted_GetRef();
			ImportedMaterial.Material = Material.MaterialInterface;
			ImportedMaterial.MaterialImportName = Material.ImportedMaterialSlotName.ToString();
		}

		for (int32 BoneIndex = 0; BoneIndex < RefSkeleton.GetRawBoneNum(); ++BoneIndex)
		{
			const FMeshBoneInfo& BoneInfo = RefSkeleton.GetRawRefBoneInfo()[BoneIndex];
			SkeletalMeshImportData::FBone& Bone = Out.RefBonesBinary.AddZeroed_GetRef();
			Bone.Name = BoneInfo.Name.ToString();
			Bone.ParentIndex = BoneInfo.ParentIndex;
			Bone.BonePos.Transform = RefSkeleton.GetRawRefBonePose()[BoneIndex];
			if (Out.RefBonesBinary.IsValidIndex(BoneInfo.ParentIndex))
			{
				++Out.RefBonesBinary[BoneInfo.ParentIndex].NumChildren;
			}
		}

		Out.Points.Reserve(NumVertices);
		Out.PointToRawMap.Reserve(NumVertices);
		for (uint32 VertexIndex = 0; VertexIndex < NumVertices; ++VertexIndex)
		{
			Out.Points.Add(Positions.VertexPosition(VertexIndex));
			Out.PointToRawMap.Add(VertexIndex);
		}

		const FSkeletalMeshLODInfo* LODInfo = Source->GetLODInfo(SourceLODIndex);
		Out.Wedges.Reserve(Indices.Num());
		Out.Faces.Reserve(Indices.Num() / 3);
		for (int32 SectionIndex = 0; SectionIndex < LODData.RenderSections.Num(); ++SectionIndex)
		{
			const FSkelMeshRenderSection& Section = LODData.RenderSections[SectionIndex];
			if (uint64(Section.BaseIndex) + uint64(Section.NumTriangles) * 3 > uint64(Indices.Num())
				|| uint64(Section.BaseVertexIndex) + Section.NumVertices > NumVertices)
			{
				return false;
			}

			int32 MaterialIndex = Section.MaterialIndex;
			if (LODInfo && LODInfo->LODMaterialMap.IsValidIndex(SectionIndex) && Materials.IsValidIndex(LODInfo->LODMaterialMap[SectionIndex]))
			{
				MaterialIndex = LODInfo->LODMaterialMap[SectionIndex];
			}
			Out.MaxMaterialIndex = FMath::Max<uint32>(Out.MaxMaterialIndex, MaterialIndex);

			for (uint32 VertexIndex = Section.BaseVertexIndex; VertexIndex < Section.BaseVertexIndex + Section.NumVertices; ++VertexIndex)
			{
				for (uint32 InfluenceIndex = 0; InfluenceIndex < SkinWeights.GetMaxBoneInfluences(); ++InfluenceIndex)
				{
					const uint8 Weight = SkinWeights.GetBoneWeight(VertexIndex, InfluenceIndex);
					if (Weight == 0)
					{
						continue;
					}
					const int32 SectionBoneIndex = SkinWeights.GetBoneIndex(VertexIndex, InfluenceIndex);
					if (!Section.BoneMap.IsValidIndex(SectionBoneIndex))
					{
						return false;
					}
					SkeletalMeshImportData::FRawBoneInfluence& Influence = Out.Influences.AddDefaulted_GetRef();
					Influence.Weight = Weight / 255.0f;
					Influence.VertexIndex = VertexIndex;
					Influence.BoneIndex = Section.BoneMap[SectionBoneIndex];
				}
			}

			for (uint32 TriangleIndex = 0; TriangleIndex < Section.NumTriangles; ++TriangleIndex)
			{
				SkeletalMeshImportData::FTriangle& Face = Out.Faces.AddZeroed_GetRef();
				Face.MatIndex = MaterialIndex;
				Face.SmoothingGroups = 1;
				for (int32 Corner = 0; Corner < 3; ++Corner)
				{
					const uint32 VertexIndex = Indices[Section.BaseIndex + TriangleIndex * 3 + Corner];
					if (VertexIndex >= NumVertices)
					{
						return false;
					}
					SkeletalMeshImportData::FVertex Wedge;
					Wedge.VertexIndex = VertexIndex;
					Wedge.MatIndex = MaterialIndex;
					Wedge.Color = Out.bHasVertexColors ? Colors.VertexColor(VertexIndex) : FColor::White;
					for (uint32 UVIndex = 0; UVIndex < NumTexCoords; ++UVIndex)
					{
						Wedge.UVs[UVIndex] = Vertices.GetVertexUV(VertexIndex, UVIndex);
					}
					Face.WedgeIndex[Corner] = Out.Wedges.Add(Wedge);
					Face.TangentX[Corner] = Vertices.VertexTangentX(VertexIndex);
					Face.TangentY[Corner] = Vertices.VertexTangentY(VertexIndex);
					Face.TangentZ[Corner] = Vertices.VertexTangentZ(VertexIndex);
				}
			}
		}

		// The build walks influences vertex by vertex, strongest first
		Out.Influences.Sort([](const SkeletalMeshImportData::FRawBoneInfluence& A, const SkeletalMeshImportData::FRawBoneInfluence& B)
		{
			return A.VertexIndex != B.VertexIndex ? A.VertexIndex < B.VertexIndex : A.Weight != B.Weight ? A.Weight > B.Weight : A.BoneIndex < B.BoneIndex;
		});

		// Shapes only store their moved points, in the order of the modified point set
		for (UMorphTarget* MorphTarget : Source->GetMorphTargets())
		{
			if (!MorphTarget || !MorphTarget->MorphLODModels.IsValidIndex(SourceLODIndex) || MorphTarget->MorphLODModels[SourceLODIndex].Vertices.Num() == 0)
			{
				continue;
			}
			FSkeletalMeshImportData Shape;
			TSet<uint32> ModifiedPoints;
			for (const FMorphTargetDelta& Delta : MorphTarget->MorphLODModels[SourceLODIndex].Vertices)
			{
				if (Out.Points.IsValidIndex(Delta.SourceIdx) && !ModifiedPoints.Contains(Delta.SourceIdx))
				{
					ModifiedPoints.Add(Delta.SourceIdx);
					Shape.Points.Add(Out.Points[Delta.SourceIdx] + Delta.PositionDelta);
				}
			}
			Out.MorphTargets.Add(MoveTemp(Shape));
			Out.MorphTargetModifiedPoints.Add(MoveTemp(ModifiedPoints));
			Out.MorphTargetNames.Add(MorphTarget->GetName());
		}
		return Out.Faces.Num() > 0;
	}

	static bool CopyLOD(USkeletalMesh* Source, int32 SourceLODIndex, const FSkeletalMeshLODRenderData& LODData, USkeletalMesh* Target, int32 NewLODIndex)
	{
		FSkeletalMeshImportData ImportData;
		if (!MakeImportData(Source, SourceLODIndex, LODData, Target->GetMaterials(), ImportData))
		{
			return false;
		}

		FSkeletalMeshBuildSettings& BuildSettings = Target->GetLODInfo(NewLODIndex)->BuildSettings;
		BuildSettings.bRemoveDegenerates = false;
		BuildSettings.bBuildAdjacencyBuffer = LODData.AdjacencyMultiSizeIndexContainer.IsIndexBufferValid();
		BuildSettings.bUseFullPrecisionUVs = LODData.StaticVertexBuffers.StaticMeshVertexBuffer.GetUseFullPrecisionUVs();
		BuildSettings.bUseHighPrecisionTangentBasis = LODData.StaticVertexBuffers.StaticMeshVertexBuffer.GetUseHighPrecisionTangentBasis();

		FSkeletalMeshLODModel* LODModel = new FSkeletalMeshLODModel;
		LODModel->NumTexCoords = FMath::Max<uint32>(ImportData.NumTexCoords, 1);
		Target->GetImportedModel()->LODModels.Add(LODModel);
		Target->SaveLODImportedData(NewLODIndex, ImportData);
		Target->SetLODImportedDataVersions(NewLODIndex, ESkeletalMeshGeoImportVersions::LatestVersion, ESkeletalMeshSkinningImportVersions::LatestVersion);
		return true;
	}
#endif

	// Loads the source's render data and returns the LODs that have geometry to copy
	static TArray<int32> FindCopyableLODs(USkeletalMesh* Source)
	{
		StreamInAllLODs(Source);
		FlushRenderingCommands();

		TArray<int32> SourceLODs;
		if (FSkeletalMeshRenderData* RenderData = Source->GetResourceForRendering())
		{
			for (int32 LODIndex = 0; LODIndex < RenderData->LODRenderData.Num(); ++LODIndex)
			{
				if (HasCopyableGeometry(RenderData->LODRenderData[LODIndex]))
				{
					SourceLODs.Add(LODIndex);
				}
			}
		}
		return SourceLODs;
	}

	static FText NoRenderDataError()
	{
		return LOCTEXT("NoRenderData", "This skeletal mesh has no loaded render data with CPU-readable geometry to copy.");
	}

	static void Execute(const FToolMenuContext& InContext)
	{
		const TArray<FAssetData> SelectedAssets = UE::MeatloadCompat::GetSelectedAssets(InContext);
		if (SelectedAssets.Num() != 1)
		{
			return;
		}

		const FAssetData& AssetData = SelectedAssets[0];
		USkeletalMesh* Source = Cast<USkeletalMesh>(AssetData.GetAsset());
		if (!Source)
		{
			FMessageDialog::Open(EAppMsgType::Ok, LOCTEXT("NotASkeletalMesh", "That asset is not a skeletal mesh."));
			return;
		}

		if (FindCopyableLODs(Source).Num() == 0)
		{
			FMessageDialog::Open(EAppMsgType::Ok, NoRenderDataError());
			return;
		}

		const FString SourcePackageName = AssetData.PackageName.ToString();
		const FString SourceFolder = FPackageName::GetLongPackagePath(SourcePackageName);
		const FString SourceAssetName = FPackageName::GetLongPackageAssetName(SourcePackageName);

		IAssetTools& AssetTools = FModuleManager::LoadModuleChecked<FAssetToolsModule>("AssetTools").Get();
		FString UniquePackageName;
		FString UniqueAssetName;
		AssetTools.CreateUniqueAssetName(SourceFolder / (SourceAssetName + TEXT("_Editable")), TEXT(""), UniquePackageName, UniqueAssetName);

		TSharedRef<SDlgPickAssetPath> PickAssetPathWidget = SNew(SDlgPickAssetPath)
			.Title(LOCTEXT("MakeUncookedCopyTitle", "Make Uncooked Skeletal Mesh Copy"))
			.DefaultAssetPath(FText::FromString(UniquePackageName));

		if (PickAssetPathWidget->ShowModal() != EAppReturnType::Ok)
		{
			return;
		}

		const FString UserPackageName = PickAssetPathWidget->GetFullAssetPath().ToString();
		const FName NewMeshName(*FPackageName::GetLongPackageAssetName(UserPackageName));
		if (NewMeshName == NAME_None)
		{
			return;
		}

		UPackage* Package = CreatePackage(*UserPackageName);
		if (!Package)
		{
			return;
		}

		FText Error;
		USkeletalMesh* NewMesh = UE::Meatload::CreateSkeletalMeshCopy(Source, Package, NewMeshName, Error);
		if (!NewMesh)
		{
			FMessageDialog::Open(EAppMsgType::Ok, Error);
			return;
		}

		if (GEditor)
		{
			GEditor->GetEditorSubsystem<UAssetEditorSubsystem>()->OpenEditorForAsset(NewMesh);
		}
	}

	static FDelayedAutoRegisterHelper DelayedAutoRegister(EDelayedRegisterRunPhase::EndOfEngineInit, []
	{
		UToolMenus::RegisterStartupCallback(FSimpleMulticastDelegate::FDelegate::CreateLambda([]()
		{
			FToolMenuOwnerScoped OwnerScoped(UE_MODULE_NAME);
			UToolMenu* Menu = UE::MeatloadCompat::ExtendAssetContextMenu(USkeletalMesh::StaticClass());
			if (!Menu)
			{
				return;
			}

			FToolMenuSection& Section = Menu->FindOrAddSection("GetAssetActions");
			Section.AddDynamicEntry("MeatloadMakeUncookedSkeletalMeshCopyDynamic", FNewToolMenuSectionDelegate::CreateLambda([](FToolMenuSection& InSection)
			{
				const TArray<FAssetData> SelectedAssets = UE::MeatloadCompat::GetSelectedAssets(InSection);
				if (SelectedAssets.Num() != 1 || !IsCookedSkeletalMeshAsset(SelectedAssets[0]))
				{
					return;
				}

				FToolUIAction UIAction;
				UIAction.ExecuteAction = FToolMenuExecuteAction::CreateStatic(&Execute);

				InSection.AddMenuEntry(
					"MakeUncookedSkeletalMeshCopy",
					LOCTEXT("MakeUncookedSkeletalMeshCopy", "Make Uncooked Skeletal Mesh Copy"),
#if MEATLOAD_UE5
					LOCTEXT("MakeUncookedSkeletalMeshCopyTooltip", "Create a new editable, uncooked skeletal mesh rebuilt from this cooked mesh's render data: geometry, skin weights, UVs, normals, tangents, vertex colors, materials, sockets, skeleton and physics asset. Morph targets and clothing are stripped at cook and are not copied. Vertices split at UV and normal seams stay split."),
#else
					LOCTEXT("MakeUncookedSkeletalMeshCopyTooltip", "Create a new editable, uncooked skeletal mesh rebuilt from this cooked mesh's render data: geometry, skin weights, UVs, normals, tangents, vertex colors, morph targets, materials, sockets, skeleton and physics asset. Clothing is not copied. Vertices split at UV and normal seams stay split."),
#endif
					FSlateIcon(MEATLOAD_APP_STYLE_NAME, MEATLOAD_DUPLICATE_ICON),
					UIAction);
			}));
		}));
	});
}

USkeletalMesh* UE::Meatload::CreateSkeletalMeshCopy(USkeletalMesh* Source, UPackage* Package, FName AssetName, FText& OutError)
{
	using namespace CookedSkeletalMeshCopyAction;

	const TArray<int32> SourceLODs = FindCopyableLODs(Source);
	if (SourceLODs.Num() == 0)
	{
		OutError = NoRenderDataError();
		return nullptr;
	}
	const FSkeletalMeshRenderData* RenderData = Source->GetResourceForRendering();

	USkeletalMesh* NewMesh = NewObject<USkeletalMesh>(Package, AssetName, RF_Public | RF_Standalone | RF_Transactional);
	NewMesh->PreEditChange(nullptr);
	CopyAssetSettings(Source, NewMesh);

	int32 NumCopiedLODs = 0;
	for (const int32 SourceLOD : SourceLODs)
	{
		NewMesh->AddLODInfo(MakeLODInfo(Source->GetLODInfo(SourceLOD), NumCopiedLODs));
		if (!CopyLOD(Source, SourceLOD, RenderData->LODRenderData[SourceLOD], NewMesh, NumCopiedLODs))
		{
			UE_LOG(LogMeatloadSkeletalMesh, Warning, TEXT("%s: could not copy LOD %d, it and later LODs are skipped"), *Source->GetName(), SourceLOD);
			NewMesh->RemoveLODInfo(NumCopiedLODs);
			break;
		}
		++NumCopiedLODs;
	}

	if (NumCopiedLODs == 0)
	{
		NewMesh->ClearFlags(RF_Public | RF_Standalone);
		UE::MeatloadCompat::MarkAsGarbage(NewMesh);
		OutError = LOCTEXT("CopyFailed", "Could not rebuild any LOD of this skeletal mesh from its render data.");
		return nullptr;
	}

	NewMesh->SetHasVertexColors(Source->GetHasVertexColors());
	NewMesh->SetVertexColorGuid(Source->GetHasVertexColors() ? FGuid::NewGuid() : FGuid());
	NewMesh->PostEditChange();

	FAssetRegistryModule::AssetCreated(NewMesh);
	Package->MarkPackageDirty();

	UE_LOG(LogMeatloadSkeletalMesh, Log, TEXT("%s: copied %d of %d render LODs (first source LOD %d) to %s"),
		*Source->GetName(), NumCopiedLODs, RenderData->LODRenderData.Num(), SourceLODs[0], *NewMesh->GetPathName());
	return NewMesh;
}

#undef LOCTEXT_NAMESPACE
