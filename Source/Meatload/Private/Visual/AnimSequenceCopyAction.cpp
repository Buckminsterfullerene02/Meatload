// Add a new asset action on cooked animation sequences to bake their compressed data into a new, uncooked, editable sequence
// UE5 writes the baked keys through the animation data model, UE4 straight into the sequence's raw tracks and curves

#include "Visual/VisualAssetCopy.h"
#include "MeatloadCompat.h"

#include "Animation/AnimSequence.h"
#include "Animation/AnimationAsset.h"
#if MEATLOAD_UE5
#include "Animation/AnimData/IAnimationDataController.h"
#include "Animation/AnimData/IAnimationDataModel.h"
#include "Animation/AnimData/CurveIdentifier.h"
#else
#include "Animation/AnimBoneCompressionCodec.h"
#include "Animation/AnimCurveCompressionCodec.h"
#endif
#include "Animation/Skeleton.h"
#include "BoneIndices.h"
#include "Curves/RichCurve.h"
#include "EditorFramework/AssetImportData.h"

#include "ContentBrowserMenuContexts.h"
#include "ToolMenus.h"
#include "AssetRegistry/AssetData.h"
#include "AssetRegistry/AssetRegistryModule.h"
#include "AssetToolsModule.h"
#include "IAssetTools.h"
#include "Dialogs/DlgPickAssetPath.h"
#include "Subsystems/AssetEditorSubsystem.h"
#include "Editor.h"
#include "Misc/DelayedAutoRegister.h"
#include "Misc/MessageDialog.h"
#include "Misc/PackageName.h"
#include "Misc/ScopedSlowTask.h"
#include "Modules/ModuleManager.h"
#include "Serialization/ArchiveReplaceObjectRef.h"
#include "UObject/Package.h"
#include "UObject/UObjectHash.h"
#include "UObject/UnrealType.h"

#define LOCTEXT_NAMESPACE "MeatloadAnimSequenceCopy"

DEFINE_LOG_CATEGORY_STATIC(LogMeatloadAnimSequence, Log, All);

namespace CompiledAnimSequenceCopyAction
{
	static bool IsCookedAnimSequenceAsset(const FAssetData& AssetData)
	{
		if (!AssetData.IsValid() || !UE::MeatloadCompat::IsCookedPackageFlags(AssetData.PackageFlags))
		{
			return false;
		}
		const UClass* AssetClass = AssetData.GetClass();
		return AssetClass && AssetClass->IsChildOf(UAnimSequence::StaticClass());
	}

	// Copies the cooked asset's properties and its instanced subobjects (notifies, metadata, user data) onto the new sequence
	static void CopyPropertiesAndSubobjects(UAnimSequence* Source, UAnimSequence* Target)
	{
		for (TFieldIterator<FProperty> PropIt(Source->GetClass()); PropIt; ++PropIt)
		{
			const FProperty* Property = *PropIt;
			if (Property->HasAnyPropertyFlags(CPF_Transient | CPF_DuplicateTransient | CPF_EditorOnly))
			{
				continue;
			}
			Property->CopyCompleteValue_InContainer(Target, Source);
		}

		TArray<UObject*> Subobjects;
		GetObjectsWithOuter(Source, Subobjects, /*bIncludeNestedObjects=*/false);

		TMap<UObject*, UObject*> ReplacementMap;
		ReplacementMap.Add(Source, Target);
		for (UObject* Subobject : Subobjects)
		{
			if (Subobject->IsA<UAssetImportData>())
			{
				continue;
			}
#if MEATLOAD_UE5
			if (Subobject->GetClass()->ImplementsInterface(UAnimationDataModel::StaticClass()))
			{
				continue;
			}
#endif
			ReplacementMap.Add(Subobject, DuplicateObject<UObject>(Subobject, Target, Subobject->GetFName()));
		}

#if MEATLOAD_UE5
		FArchiveReplaceObjectRef<UObject> ReplaceAr(Target, ReplacementMap, EArchiveReplaceObjectFlags::IgnoreOuterRef | EArchiveReplaceObjectFlags::IgnoreArchetypeRef);
#else
		FArchiveReplaceObjectRef<UObject> ReplaceAr(Target, ReplacementMap, /*bNullPrivateRefs=*/false, /*bIgnoreOuterRef=*/true, /*bIgnoreArchetypeRef=*/true);
#endif

		// Notify tracks are editor-only and stripped at cook; recreate one per track index the notifies use
		int32 NumTracks = 1;
		for (const FAnimNotifyEvent& Notify : Target->Notifies)
		{
			NumTracks = FMath::Max(NumTracks, FMath::Clamp(Notify.TrackIndex, 0, 20) + 1);
		}
		Target->AnimNotifyTracks.Reset();
		for (int32 TrackIndex = 0; TrackIndex < NumTracks; ++TrackIndex)
		{
			Target->AnimNotifyTracks.Add(FAnimNotifyTrack(*FString::FromInt(TrackIndex + 1), FLinearColor::White));
		}
		Target->RefreshCacheData();
	}

#if MEATLOAD_UE5
	// Samples the cooked compressed bone tracks and curves once per key and writes them into the new sequence's data model
	static bool BakeCompressedData(UAnimSequence* Source, UAnimSequence* Target, FText& OutError)
	{
		USkeleton* Skeleton = Source->GetSkeleton();
		const FReferenceSkeleton& RefSkeleton = Skeleton->GetReferenceSkeleton();
		const FFrameRate FrameRate = Source->GetSamplingFrameRate();
		const double PlayLength = static_cast<double>(Source->GetPlayLength());

		TArray<int32> SkeletonBoneIndices;
		TArray<FName> CurveNames;
		int32 NumKeys = 0;
		{
			const UAnimSequence::FScopedCompressedAnimSequence CompressedData = Source->GetCompressedData();
			if (!CompressedData.Get().IsValid(Source))
			{
				OutError = LOCTEXT("NoCompressedData", "This animation has no valid compressed data to bake.");
				return false;
			}
			for (const FTrackToSkeletonMap& TrackMap : CompressedData.Get().CompressedTrackToSkeletonMapTable)
			{
				SkeletonBoneIndices.Add(TrackMap.BoneTreeIndex);
			}
			for (const FAnimCompressedCurveIndexedName& IndexedName : CompressedData.Get().IndexedCurveNames)
			{
				CurveNames.Add(IndexedName.CurveName);
			}
			NumKeys = CompressedData.Get().CompressedDataStructure
				? CompressedData.Get().CompressedDataStructure->CompressedNumberOfKeys
				: FrameRate.AsFrameTime(PlayLength).RoundToFrame().Value + 1;
		}

		const int32 NumFrames = FMath::Max(NumKeys - 1, 1);
		const int32 NumSampledKeys = NumFrames + 1;

		FScopedSlowTask SlowTask(static_cast<float>(SkeletonBoneIndices.Num() + CurveNames.Num()), LOCTEXT("Baking", "Baking cooked animation"));
		SlowTask.MakeDialog();

		IAnimationDataController& Controller = Target->GetController();
		Controller.InitializeModel();
		Controller.OpenBracket(LOCTEXT("BakeBracket", "Bake cooked animation"), /*bShouldTransact=*/false);
		Controller.SetFrameRate(FrameRate, false);
		Controller.SetNumberOfFrames(FFrameNumber(NumFrames), false);

		auto KeyTime = [&](int32 KeyIndex)
		{
			return FMath::Min(FrameRate.AsSeconds(FFrameNumber(FMath::Min(KeyIndex, NumKeys - 1))), PlayLength);
		};

		for (const int32 BoneIndex : SkeletonBoneIndices)
		{
			SlowTask.EnterProgressFrame();
			if (!RefSkeleton.IsValidIndex(BoneIndex))
			{
				continue;
			}

			TArray<FVector3f> PositionKeys;
			TArray<FQuat4f> RotationKeys;
			TArray<FVector3f> ScaleKeys;
			PositionKeys.Reserve(NumSampledKeys);
			RotationKeys.Reserve(NumSampledKeys);
			ScaleKeys.Reserve(NumSampledKeys);

			for (int32 KeyIndex = 0; KeyIndex < NumSampledKeys; ++KeyIndex)
			{
				const FAnimExtractContext Context(KeyTime(KeyIndex));
				FTransform BoneTransform = RefSkeleton.GetRefBonePose()[BoneIndex];
				Source->GetBoneTransform(BoneTransform, FSkeletonPoseBoneIndex(BoneIndex), Context, /*bUseRawData=*/false);
				PositionKeys.Add(FVector3f(BoneTransform.GetTranslation()));
				RotationKeys.Add(FQuat4f(BoneTransform.GetRotation().GetNormalized()));
				ScaleKeys.Add(FVector3f(BoneTransform.GetScale3D()));
			}

			const FName BoneName = RefSkeleton.GetBoneName(BoneIndex);
			Controller.AddBoneCurve(BoneName, false);
			Controller.SetBoneTrackKeys(BoneName, PositionKeys, RotationKeys, ScaleKeys, false);
		}

		for (const FName CurveName : CurveNames)
		{
			SlowTask.EnterProgressFrame();

			TArray<FRichCurveKey> CurveKeys;
			CurveKeys.Reserve(NumSampledKeys);
			for (int32 KeyIndex = 0; KeyIndex < NumSampledKeys; ++KeyIndex)
			{
				const double Time = KeyTime(KeyIndex);
				FRichCurveKey& Key = CurveKeys.Emplace_GetRef(static_cast<float>(Time), Source->EvaluateCurveData(CurveName, FAnimExtractContext(Time)));
				Key.InterpMode = RCIM_Linear;
			}

			const FAnimationCurveIdentifier CurveId(CurveName, ERawCurveTrackTypes::RCT_Float);
			Controller.AddCurve(CurveId, AACF_DefaultCurve, false);
			Controller.SetCurveKeys(CurveId, CurveKeys, false);
		}

		Controller.NotifyPopulated();
		Controller.CloseBracket(false);
		return true;
	}
#else
	// Samples the cooked compressed bone tracks and curves once per key and writes them into the new sequence's raw data
	static bool BakeCompressedData(UAnimSequence* Source, UAnimSequence* Target, FText& OutError)
	{
		const FReferenceSkeleton& RefSkeleton = Source->GetSkeleton()->GetReferenceSkeleton();
		const FCompressedAnimSequence& Compressed = Source->CompressedData;
		const TArray<FTrackToSkeletonMap>& TrackMap = Compressed.CompressedTrackToSkeletonMapTable;
		const TArray<FSmartName>& CurveNames = Compressed.CompressedCurveNames;

		const bool bCanReadBones = Compressed.BoneCompressionCodec && Compressed.CompressedDataStructure.IsValid();
		const bool bCanReadCurves = Compressed.CurveCompressionCodec != nullptr;
		if ((TrackMap.Num() == 0 && CurveNames.Num() == 0) || (TrackMap.Num() > 0 && !bCanReadBones) || (CurveNames.Num() > 0 && !bCanReadCurves))
		{
			OutError = LOCTEXT("NoCompressedData", "This animation has no valid compressed data to bake.");
			return false;
		}

		// The original key count survives cooking, even when frame stripping dropped keys from the compressed data
		const int32 NumKeys = FMath::Max(Source->GetRawNumberOfFrames(), 1);
		const float KeyInterval = NumKeys > 1 ? Source->SequenceLength / (NumKeys - 1) : 0.0f;
		auto KeyTime = [&](int32 KeyIndex)
		{
			return FMath::Min(KeyIndex * KeyInterval, Source->SequenceLength);
		};

		FScopedSlowTask SlowTask(static_cast<float>(TrackMap.Num() + CurveNames.Num()), LOCTEXT("Baking", "Baking cooked animation"));
		SlowTask.MakeDialog();

		// Drops the raw track map copied from the cooked asset, whose tracks were stripped
		Target->CleanAnimSequenceForImport();
		Target->SetRawNumberOfFrame(NumKeys);

		for (int32 TrackIndex = 0; TrackIndex < TrackMap.Num(); ++TrackIndex)
		{
			SlowTask.EnterProgressFrame();
			// Virtual bones come after the raw bones, and compressing the copy generates their tracks again
			const int32 BoneIndex = TrackMap[TrackIndex].BoneTreeIndex;
			if (BoneIndex < 0 || BoneIndex >= RefSkeleton.GetRawBoneNum())
			{
				continue;
			}

			FRawAnimSequenceTrack Track;
			Track.PosKeys.Reserve(NumKeys);
			Track.RotKeys.Reserve(NumKeys);
			Track.ScaleKeys.Reserve(NumKeys);
			for (int32 KeyIndex = 0; KeyIndex < NumKeys; ++KeyIndex)
			{
				FTransform BoneTransform = RefSkeleton.GetRefBonePose()[BoneIndex];
				Source->GetBoneTransform(BoneTransform, TrackIndex, KeyTime(KeyIndex), /*bUseRawData=*/false);
				Track.PosKeys.Add(BoneTransform.GetTranslation());
				Track.RotKeys.Add(BoneTransform.GetRotation().GetNormalized());
				Track.ScaleKeys.Add(BoneTransform.GetScale3D());
			}
			Target->AddNewRawTrack(RefSkeleton.GetBoneName(BoneIndex), &Track);
		}

		Target->RawCurveData.FloatCurves.Reset();
		for (const FSmartName& CurveName : CurveNames)
		{
			SlowTask.EnterProgressFrame();

			TArray<FRichCurveKey> CurveKeys;
			CurveKeys.Reserve(NumKeys);
			for (int32 KeyIndex = 0; KeyIndex < NumKeys; ++KeyIndex)
			{
				const float Time = KeyTime(KeyIndex);
				FRichCurveKey& Key = CurveKeys.Emplace_GetRef(Time, Compressed.CurveCompressionCodec->DecompressCurve(Compressed, CurveName.UID, Time));
				Key.InterpMode = RCIM_Linear;
			}

			FFloatCurve Curve(CurveName, AACF_DefaultCurve);
			Curve.FloatCurve.SetKeys(CurveKeys);
			Target->RawCurveData.FloatCurves.Add(Curve);
		}

		if (Source->RetargetSourceAssetReferencePose.Num() > 0)
		{
			UE_LOG(LogMeatloadAnimSequence, Warning, TEXT("%s: the retarget source mesh is stripped at cook, set Retarget Source Asset on the copy if it needs retargeting"), *Source->GetName());
		}

		Target->PostProcessSequence();
		return true;
	}
#endif

	static bool CanCopy(const UAnimSequence* Source, FText& OutError)
	{
		if (!Source->GetSkeleton())
		{
			OutError = LOCTEXT("NoSkeleton", "This animation has no skeleton, so its tracks can't be baked.");
			return false;
		}
		if (Source->IsValidAdditive())
		{
			OutError = LOCTEXT("Additive", "Additive animations store deltas against a base pose, so baking them isn't supported yet.");
			return false;
		}
		return true;
	}

	static void Execute(const FToolMenuContext& InContext)
	{
		const TArray<FAssetData> SelectedAssets = UE::MeatloadCompat::GetSelectedAssets(InContext);
		if (SelectedAssets.Num() != 1)
		{
			return;
		}

		const FAssetData& AssetData = SelectedAssets[0];
		UAnimSequence* Source = Cast<UAnimSequence>(AssetData.GetAsset());
		if (!Source)
		{
			FMessageDialog::Open(EAppMsgType::Ok, LOCTEXT("NotAnAnimSequence", "That asset is not an animation sequence."));
			return;
		}
		FText Error;
		if (!CanCopy(Source, Error))
		{
			FMessageDialog::Open(EAppMsgType::Ok, Error);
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
			.Title(LOCTEXT("MakeUncookedCopyTitle", "Make Uncooked Animation Copy"))
			.DefaultAssetPath(FText::FromString(UniquePackageName));

		if (PickAssetPathWidget->ShowModal() != EAppReturnType::Ok)
		{
			return;
		}

		const FString UserPackageName = PickAssetPathWidget->GetFullAssetPath().ToString();
		const FName NewAssetName(*FPackageName::GetLongPackageAssetName(UserPackageName));
		if (NewAssetName == NAME_None)
		{
			return;
		}

		UPackage* Package = CreatePackage(*UserPackageName);
		if (!Package)
		{
			return;
		}

		UAnimSequence* NewSequence = UE::Meatload::CreateAnimSequenceCopy(Source, Package, NewAssetName, Error);
		if (!NewSequence)
		{
			FMessageDialog::Open(EAppMsgType::Ok, Error);
			return;
		}

		if (GEditor)
		{
			GEditor->GetEditorSubsystem<UAssetEditorSubsystem>()->OpenEditorForAsset(NewSequence);
		}
	}

	static FDelayedAutoRegisterHelper DelayedAutoRegister(EDelayedRegisterRunPhase::EndOfEngineInit, []
	{
		UToolMenus::RegisterStartupCallback(FSimpleMulticastDelegate::FDelegate::CreateLambda([]()
		{
			FToolMenuOwnerScoped OwnerScoped(UE_MODULE_NAME);
			UToolMenu* Menu = UE::MeatloadCompat::ExtendAssetContextMenu(UAnimSequence::StaticClass());
			if (!Menu)
			{
				return;
			}

			FToolMenuSection& Section = Menu->FindOrAddSection("GetAssetActions");
			Section.AddDynamicEntry("MeatloadMakeUncookedAnimSequenceCopyDynamic", FNewToolMenuSectionDelegate::CreateLambda([](FToolMenuSection& InSection)
			{
				const TArray<FAssetData> SelectedAssets = UE::MeatloadCompat::GetSelectedAssets(InSection);
				if (SelectedAssets.Num() != 1 || !IsCookedAnimSequenceAsset(SelectedAssets[0]))
				{
					return;
				}

				FToolUIAction UIAction;
				UIAction.ExecuteAction = FToolMenuExecuteAction::CreateStatic(&Execute);

				InSection.AddMenuEntry(
					"MakeUncookedAnimSequenceCopy",
					LOCTEXT("MakeUncookedAnimSequenceCopy", "Make Uncooked Animation Copy"),
					LOCTEXT("MakeUncookedAnimSequenceCopyTooltip", "Create a new editable, uncooked animation sequence by sampling this cooked one's compressed bone tracks and curves once per key. The result matches what the game plays; precision lost to compression can't be recovered."),
					FSlateIcon(MEATLOAD_APP_STYLE_NAME, MEATLOAD_DUPLICATE_ICON),
					UIAction);
			}));
		}));
	});
}

UAnimSequence* UE::Meatload::CreateAnimSequenceCopy(UAnimSequence* Source, UPackage* Package, FName AssetName, FText& OutError)
{
	using namespace CompiledAnimSequenceCopyAction;

	if (!CanCopy(Source, OutError))
	{
		return nullptr;
	}

	UAnimSequence* NewSequence = NewObject<UAnimSequence>(Package, Source->GetClass(), AssetName, RF_Public | RF_Standalone | RF_Transactional);
	CopyPropertiesAndSubobjects(Source, NewSequence);
	NewSequence->SetSkeleton(Source->GetSkeleton());

	if (!BakeCompressedData(Source, NewSequence, OutError))
	{
		NewSequence->ClearFlags(RF_Public | RF_Standalone);
		UE::MeatloadCompat::MarkAsGarbage(NewSequence);
		return nullptr;
	}

	FAssetRegistryModule::AssetCreated(NewSequence);
	Package->MarkPackageDirty();
	return NewSequence;
}

#undef LOCTEXT_NAMESPACE
