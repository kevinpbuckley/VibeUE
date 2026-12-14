// Copyright Buckley Builds LLC 2026 All Rights Reserved.

#include "PythonAPI/UAnimSequenceService.h"
#include "Utils/VibeUEPIEGuard.h"
#include "Utils/VibeUEToolError.h"
#include "Utils/VibeUEAnimPreview.h"
#include "AnimPreviewInstance.h"
#include "PythonAPI/USkeletonService.h"

#include "Animation/AnimSequence.h"
#include "Animation/Skeleton.h"
#include "Animation/AnimNotifies/AnimNotify.h"
#include "Animation/AnimNotifies/AnimNotifyState.h"
#include "Animation/AnimCurveTypes.h"
#include "Animation/AnimTypes.h"
#include "Animation/AnimSequenceHelpers.h"
#include "Animation/AnimBoneCompressionSettings.h"
#include "Animation/AnimData/IAnimationDataController.h"
#include "Animation/AnimData/IAnimationDataModel.h"
#include "AssetToolsModule.h"
#include "EditorAssetLibrary.h"
#include "EditorFramework/AssetImportData.h"
#include "AssetRegistry/AssetRegistryModule.h"
#include "Editor.h"
#include "Subsystems/AssetEditorSubsystem.h"
#include "JsonObjectConverter.h"

// Animation pose capture includes
#include "Engine/SkeletalMesh.h"
#include "Components/SkeletalMeshComponent.h"
#include "Components/SceneCaptureComponent2D.h"
#include "Engine/TextureRenderTarget2D.h"
#include "PreviewScene.h"
#include "Components/DirectionalLightComponent.h"
#include "Misc/PackageName.h"
#include "UObject/SoftObjectPath.h"
#include "HAL/PlatformFileManager.h"
#include "Misc/FileHelper.h"
#include "IImageWrapper.h"
#include "IImageWrapperModule.h"
#include "Modules/ModuleManager.h"
#include "Utils/VibeUEPaths.h"
#include "ObjectTools.h"

// ============================================================================
// PRIVATE HELPERS
// ============================================================================

UObject* UAnimSequenceService::LoadAssetAnyState(const FString& AssetPath)
{
	// The shared PIE-safe resolver (#671), used by every asset service since #705.
	return VibeUE::LoadAssetAnyState(AssetPath);
}

UAnimSequence* UAnimSequenceService::LoadAnimSequence(const FString& AnimPath)
{
	if (AnimPath.IsEmpty())
	{
		UE_LOG(LogTemp, Warning, TEXT("UAnimSequenceService::LoadAnimSequence: Path is empty"));
		return nullptr;
	}

	// First, try direct load
	UE_LOG(LogTemp, Log, TEXT("UAnimSequenceService::LoadAnimSequence: Loading asset: %s"), *AnimPath);
	UObject* LoadedObject = LoadAssetAnyState(AnimPath);
	if (LoadedObject)
	{
		UAnimSequence* AnimSeq = Cast<UAnimSequence>(LoadedObject);
		if (AnimSeq)
		{
			return AnimSeq;
		}
		else
		{
			const bool bIsMontage = LoadedObject->GetClass()->GetName().Contains(TEXT("AnimMontage"));
			UE_LOG(LogTemp, Warning,
				TEXT("UAnimSequenceService::LoadAnimSequence: Not an AnimSequence: %s (got %s).%s"),
				*AnimPath,
				*LoadedObject->GetClass()->GetName(),
				bIsMontage
					? TEXT(" Montage assets must use unreal.AnimMontageService (for example, add_notify or add_notify_state).")
					: TEXT(""));
			return nullptr;
		}
	}

	// If direct load fails, the path might be a folder path (package_path) instead of asset path (package_name)
	// Try to find AnimSequence assets in this folder using the Asset Registry
	IAssetRegistry& AssetRegistry = FModuleManager::LoadModuleChecked<FAssetRegistryModule>("AssetRegistry").Get();
	
	FARFilter Filter;
	Filter.ClassPaths.Add(UAnimSequence::StaticClass()->GetClassPathName());
	Filter.PackagePaths.Add(FName(*AnimPath));
	Filter.bRecursivePaths = false;

	TArray<FAssetData> FoundAssets;
	AssetRegistry.GetAssets(Filter, FoundAssets);

	if (FoundAssets.Num() > 0)
	{
		// Found assets in the folder - provide helpful error message
		FString AssetNames;
		for (int32 i = 0; i < FMath::Min(5, FoundAssets.Num()); ++i)
		{
			if (i > 0) AssetNames += TEXT(", ");
			AssetNames += FoundAssets[i].PackageName.ToString();
		}
		if (FoundAssets.Num() > 5)
		{
			AssetNames += FString::Printf(TEXT("... and %d more"), FoundAssets.Num() - 5);
		}

		UE_LOG(LogTemp, Warning, TEXT("UAnimSequenceService::LoadAnimSequence: '%s' appears to be a folder, not an asset path. "
			"Use the full asset path (package_name from AssetData, not package_path). "
			"Found %d AnimSequences in this folder: [%s]"), 
			*AnimPath, FoundAssets.Num(), *AssetNames);
	}
	else
	{
		UE_LOG(LogTemp, Warning, TEXT("UAnimSequenceService::LoadAnimSequence: Failed to load: %s. "
			"Make sure to use the full asset path (e.g., '/Game/Folder/AssetName' not just '/Game/Folder')"), 
			*AnimPath);
	}

	return nullptr;
}

/**
 * AnimSeq->GetBoneTransform for a bone that may have no track. Raw evaluation returns IDENTITY for
 * an untracked bone, which reads (and, in the edit paths, writes back) the bone on its parent's
 * origin; the pose the engine plays for such a bone is its reference pose, so return that instead.
 */
static void VibeAnimSeqBoneTransformOrRefPose(UAnimSequence* AnimSeq, FTransform& OutTransform,
	FSkeletonPoseBoneIndex BoneIndex, const FAnimExtractContext& Context)
{
	if (const USkeleton* Skeleton = AnimSeq->GetSkeleton())
	{
		const FReferenceSkeleton& Ref = Skeleton->GetReferenceSkeleton();
		const IAnimationDataModel* Model = AnimSeq->GetDataModel();
		const int32 Index = BoneIndex.GetInt();
		if (Ref.IsValidIndex(Index) && (!Model || !Model->IsValidBoneTrackName(Ref.GetBoneName(Index))))
		{
			OutTransform = Ref.GetRefBonePose()[Index];
			return;
		}
	}
	AnimSeq->GetBoneTransform(OutTransform, BoneIndex, Context, true);
}

FString UAnimSequenceService::AdditiveTypeToString(int32 Type)
{
	switch (static_cast<EAdditiveAnimationType>(Type))
	{
		case EAdditiveAnimationType::AAT_None:
			return TEXT("None");
		case EAdditiveAnimationType::AAT_LocalSpaceBase:
			return TEXT("LocalSpace");
		case EAdditiveAnimationType::AAT_RotationOffsetMeshSpace:
			return TEXT("MeshSpace");
		default:
			return TEXT("None");
	}
}

FString UAnimSequenceService::InterpModeToString(int32 Mode)
{
	switch (static_cast<ERichCurveInterpMode>(Mode))
	{
		case ERichCurveInterpMode::RCIM_Linear:
			return TEXT("Linear");
		case ERichCurveInterpMode::RCIM_Constant:
			return TEXT("Constant");
		case ERichCurveInterpMode::RCIM_Cubic:
			return TEXT("Cubic");
		case ERichCurveInterpMode::RCIM_None:
			return TEXT("None");
		default:
			return TEXT("Linear");
	}
}

FString UAnimSequenceService::TangentModeToString(int32 Mode)
{
	switch (static_cast<ERichCurveTangentMode>(Mode))
	{
		case ERichCurveTangentMode::RCTM_Auto:
			return TEXT("Auto");
		case ERichCurveTangentMode::RCTM_User:
			return TEXT("User");
		case ERichCurveTangentMode::RCTM_Break:
			return TEXT("Break");
		case ERichCurveTangentMode::RCTM_None:
			return TEXT("None");
		case ERichCurveTangentMode::RCTM_SmartAuto:
			return TEXT("SmartAuto");
		default:
			return TEXT("Auto");
	}
}

void UAnimSequenceService::FillAnimSequenceInfo(UAnimSequence* AnimSeq, FAnimSequenceInfo& OutInfo)
{
	if (!AnimSeq)
	{
		return;
	}

	OutInfo.AnimPath = AnimSeq->GetPathName();
	OutInfo.AnimName = AnimSeq->GetName();

	if (USkeleton* Skeleton = AnimSeq->GetSkeleton())
	{
		OutInfo.SkeletonPath = Skeleton->GetPathName();
	}

	OutInfo.Duration = AnimSeq->GetPlayLength();
	OutInfo.FrameRate = AnimSeq->GetSamplingFrameRate().AsDecimal();
	OutInfo.FrameCount = AnimSeq->GetNumberOfSampledKeys();

	// Get bone track count from data model
	const IAnimationDataModel* DataModel = AnimSeq->GetDataModel();
	if (DataModel)
	{
		OutInfo.BoneTrackCount = DataModel->GetNumBoneTracks();
	}

	// Get curve count
	OutInfo.CurveCount = AnimSeq->GetCurveData().FloatCurves.Num();

	// Get notify count
	OutInfo.NotifyCount = AnimSeq->Notifies.Num();

	// Root motion
	OutInfo.bEnableRootMotion = AnimSeq->bEnableRootMotion;

	// Additive type
	OutInfo.AdditiveAnimType = AdditiveTypeToString(static_cast<int32>(AnimSeq->AdditiveAnimType));

	// Rate scale
	OutInfo.RateScale = AnimSeq->RateScale;

	// Compression info
	OutInfo.CompressedSize = AnimSeq->GetApproxCompressedSize();
	OutInfo.RawSize = AnimSeq->GetApproxRawSize();
}

// ============================================================================
// ANIMATION DISCOVERY
// ============================================================================

TArray<FAnimSequenceInfo> UAnimSequenceService::ListAnimSequences(
	const FString& SearchPath,
	const FString& SkeletonFilter)
{
	TArray<FAnimSequenceInfo> Results;

	FAssetRegistryModule& AssetRegistryModule = FModuleManager::LoadModuleChecked<FAssetRegistryModule>("AssetRegistry");
	IAssetRegistry& AssetRegistry = AssetRegistryModule.Get();

	FARFilter Filter;
	Filter.ClassPaths.Add(UAnimSequence::StaticClass()->GetClassPathName());
	Filter.PackagePaths.Add(*SearchPath);
	Filter.bRecursivePaths = true;

	TArray<FAssetData> AssetList;
	AssetRegistry.GetAssets(Filter, AssetList);

	// Limit results to prevent memory issues and crashes
	const int32 MaxResults = 100;
	int32 LoadedCount = 0;

	for (const FAssetData& Asset : AssetList)
	{
		if (LoadedCount >= MaxResults)
		{
			UE_LOG(LogTemp, Warning, TEXT("ListAnimSequences: Limiting results to %d animations (found %d total)"), MaxResults, AssetList.Num());
			break;
		}

		// Skip loading - just get basic info from AssetData
		FAnimSequenceInfo Info;
		Info.AnimPath = Asset.GetObjectPathString();
		Info.AnimName = Asset.AssetName.ToString();
		
		// Try to get skeleton path from asset tag (without loading the full asset)
		FAssetTagValueRef SkeletonTag = Asset.TagsAndValues.FindTag(FName(TEXT("Skeleton")));
		if (SkeletonTag.IsSet())
		{
			Info.SkeletonPath = SkeletonTag.AsString();
			
			// Apply skeleton filter if specified
			if (!SkeletonFilter.IsEmpty() && !Info.SkeletonPath.Contains(SkeletonFilter))
			{
				continue;
			}
		}
		else if (!SkeletonFilter.IsEmpty())
		{
			// If we need skeleton filter but don't have tag data, load the asset
			UE_LOG(LogTemp, Log, TEXT("ListAnimSequences: Loading asset for skeleton filter: %s"), *Asset.GetObjectPathString());
			UAnimSequence* AnimSeq = Cast<UAnimSequence>(Asset.GetAsset());
			if (!AnimSeq || !IsValid(AnimSeq))
			{
				FSoftObjectPath AssetPath(Asset.GetSoftObjectPath());
				UE_LOG(LogTemp, Log, TEXT("ListAnimSequences: TryLoad asset: %s"), *AssetPath.ToString());
				AnimSeq = Cast<UAnimSequence>(AssetPath.TryLoad());
				if (!AnimSeq || !IsValid(AnimSeq))
				{
					continue;
				}
			}
			USkeleton* Skeleton = AnimSeq->GetSkeleton();
			if (!Skeleton || !IsValid(Skeleton) || !Skeleton->GetPathName().Contains(SkeletonFilter))
			{
				continue;
			}
			// Fill full info since we loaded it anyway
			FillAnimSequenceInfo(AnimSeq, Info);
			Results.Add(Info);
			LoadedCount++;
			continue;
		}

		Results.Add(Info);
		LoadedCount++;
	}

	return Results;
}

bool UAnimSequenceService::GetAnimSequenceInfo(const FString& AnimPath, FAnimSequenceInfo& OutInfo)
{
	UAnimSequence* AnimSeq = LoadAnimSequence(AnimPath);
	if (!AnimSeq)
	{
		return false;
	}

	FillAnimSequenceInfo(AnimSeq, OutInfo);
	return true;
}

TArray<FAnimSequenceInfo> UAnimSequenceService::FindAnimationsForSkeleton(const FString& SkeletonPath)
{
	TArray<FAnimSequenceInfo> Results;

	if (SkeletonPath.IsEmpty())
	{
		UE_LOG(LogTemp, Warning, TEXT("UAnimSequenceService::FindAnimationsForSkeleton: Skeleton path is empty"));
		return Results;
	}

	FAssetRegistryModule& AssetRegistryModule = FModuleManager::LoadModuleChecked<FAssetRegistryModule>("AssetRegistry");
	IAssetRegistry& AssetRegistry = AssetRegistryModule.Get();

	FARFilter Filter;
	Filter.ClassPaths.Add(UAnimSequence::StaticClass()->GetClassPathName());
	Filter.bRecursivePaths = true;

	TArray<FAssetData> AssetList;
	AssetRegistry.GetAssets(Filter, AssetList);

	// Limit results to prevent memory issues
	const int32 MaxResults = 100;
	int32 MatchCount = 0;

	// Extract skeleton name from path for flexible matching
	// Path can be: "/Game/Path/SK_Name.SK_Name" or "/Game/Path/SK_Name"
	FString SkeletonName;
	{
		int32 LastSlash, LastDot;
		if (SkeletonPath.FindLastChar(TEXT('/'), LastSlash))
		{
			FString AfterSlash = SkeletonPath.RightChop(LastSlash + 1);
			if (AfterSlash.FindChar(TEXT('.'), LastDot))
			{
				SkeletonName = AfterSlash.Left(LastDot);
			}
			else
			{
				SkeletonName = AfterSlash;
			}
		}
		else
		{
			SkeletonName = SkeletonPath;
		}
	}

	// NO LOADING VERSION: Build info entirely from asset registry tags
	for (const FAssetData& Asset : AssetList)
	{
		if (MatchCount >= MaxResults)
		{
			UE_LOG(LogTemp, Warning, TEXT("FindAnimationsForSkeleton: Limiting results to %d animations"), MaxResults);
			break;
		}

		// Filter by skeleton using asset tag ONLY - no loading
		FAssetTagValueRef SkeletonTag = Asset.TagsAndValues.FindTag(FName(TEXT("Skeleton")));
		if (!SkeletonTag.IsSet())
		{
			continue;  // Skip assets without skeleton tags
		}

		FString TagSkeletonPath = SkeletonTag.AsString();
		
		// Flexible path matching
		bool bMatches = TagSkeletonPath.Equals(SkeletonPath) ||
		                TagSkeletonPath.Contains(SkeletonPath) ||
		                SkeletonPath.Contains(TagSkeletonPath) ||
		                TagSkeletonPath.Contains(SkeletonName);
		
		if (!bMatches)
		{
			continue;
		}

		// Build info from asset registry tags WITHOUT loading the asset
		FAnimSequenceInfo Info;
		Info.AnimPath = Asset.GetObjectPathString();
		Info.AnimName = Asset.AssetName.ToString();
		Info.SkeletonPath = TagSkeletonPath;

		// Try to get additional info from tags if available
		FAssetTagValueRef DurationTag = Asset.TagsAndValues.FindTag(FName(TEXT("SequenceLength")));
		if (DurationTag.IsSet())
		{
			Info.Duration = FCString::Atof(*DurationTag.AsString());
		}
		
		FAssetTagValueRef FrameRateTag = Asset.TagsAndValues.FindTag(FName(TEXT("SamplingFrameRate")));
		if (FrameRateTag.IsSet())
		{
			Info.FrameRate = FCString::Atof(*FrameRateTag.AsString());
		}
		else
		{
			Info.FrameRate = 30.0f;  // Default assumption
		}
		
		// Compute approximate frame count from duration and frame rate
		if (Info.Duration > 0 && Info.FrameRate > 0)
		{
			Info.FrameCount = FMath::CeilToInt(Info.Duration * Info.FrameRate);
		}

		// Try to get compressed size from tags
		FAssetTagValueRef CompressedSizeTag = Asset.TagsAndValues.FindTag(FName(TEXT("CompressedSize")));
		if (CompressedSizeTag.IsSet())
		{
			Info.CompressedSize = FCString::Atoi64(*CompressedSizeTag.AsString());
		}

		Results.Add(Info);
		MatchCount++;
	}

	return Results;
}

TArray<FAnimSequenceInfo> UAnimSequenceService::SearchAnimations(
	const FString& NamePattern,
	const FString& SearchPath)
{
	TArray<FAnimSequenceInfo> Results;

	FAssetRegistryModule& AssetRegistryModule = FModuleManager::LoadModuleChecked<FAssetRegistryModule>("AssetRegistry");
	IAssetRegistry& AssetRegistry = AssetRegistryModule.Get();

	FARFilter Filter;
	Filter.ClassPaths.Add(UAnimSequence::StaticClass()->GetClassPathName());
	Filter.PackagePaths.Add(*SearchPath);
	Filter.bRecursivePaths = true;

	TArray<FAssetData> AssetList;
	AssetRegistry.GetAssets(Filter, AssetList);

	for (const FAssetData& Asset : AssetList)
	{
		// Match name pattern. Empty = match all; a pattern with wildcard chars uses
		// wildcard matching; otherwise a case-insensitive SUBSTRING match (issue #448 —
		// MatchesWildcard alone required the whole name to match, i.e. exact-match-only).
		FString AssetName = Asset.AssetName.ToString();
		bool bNameMatches;
		if (NamePattern.IsEmpty())
		{
			bNameMatches = true;
		}
		else if (NamePattern.Contains(TEXT("*")) || NamePattern.Contains(TEXT("?")))
		{
			bNameMatches = AssetName.MatchesWildcard(NamePattern, ESearchCase::IgnoreCase);
		}
		else
		{
			bNameMatches = AssetName.Contains(NamePattern, ESearchCase::IgnoreCase);
		}
		if (bNameMatches)
		{
			// Use GetAsset first (if already loaded), then TryLoad as fallback
			UE_LOG(LogTemp, Log, TEXT("SearchAnimations: Loading asset for name match: %s"), *Asset.GetObjectPathString());
			UAnimSequence* AnimSeq = Cast<UAnimSequence>(Asset.GetAsset());
			if (!AnimSeq || !IsValid(AnimSeq))
			{
				FSoftObjectPath AssetPath(Asset.GetSoftObjectPath());
				UE_LOG(LogTemp, Log, TEXT("SearchAnimations: TryLoad asset: %s"), *AssetPath.ToString());
				AnimSeq = Cast<UAnimSequence>(AssetPath.TryLoad());
				if (!AnimSeq || !IsValid(AnimSeq))
				{
					continue;
				}
			}
			
			FAnimSequenceInfo Info;
			FillAnimSequenceInfo(AnimSeq, Info);
			Results.Add(Info);
		}
	}

	return Results;
}

// ============================================================================
// ANIMATION CREATION
// ============================================================================

FString UAnimSequenceService::CreateFromPose(
	const FString& SkeletonPath,
	const FString& AnimName,
	const FString& SavePath,
	float Duration)
{
	// Allowed during PIE on purpose (#671): it creates a new asset through the PIE-safe loader, so no
	// null-from-LoadAsset can make it overwrite anything; the #705 guard does not apply here.
	// Validate inputs
	if (SkeletonPath.IsEmpty())
	{
		UE_LOG(LogTemp, Error, TEXT("UAnimSequenceService::CreateFromPose: Skeleton path is empty"));
		return FString();
	}

	if (AnimName.IsEmpty())
	{
		UE_LOG(LogTemp, Error, TEXT("UAnimSequenceService::CreateFromPose: Animation name is empty"));
		return FString();
	}

	// Load skeleton
	USkeleton* Skeleton = Cast<USkeleton>(LoadAssetAnyState(SkeletonPath));
	if (!Skeleton)
	{
		UE_LOG(LogTemp, Error, TEXT("UAnimSequenceService::CreateFromPose: Failed to load skeleton: %s"), *SkeletonPath);
		return FString();
	}

	// Construct full asset path
	FString FullPath = SavePath;
	if (!FullPath.EndsWith(TEXT("/")))
	{
		FullPath += TEXT("/");
	}
	FullPath += AnimName;

	// Check if asset already exists (PIE-safe: never route through the editor asset library)
	if (LoadAssetAnyState(FullPath) != nullptr || FPackageName::DoesPackageExist(FullPath))
	{
		UE_LOG(LogTemp, Warning, TEXT("UAnimSequenceService::CreateFromPose: Asset already exists: %s"), *FullPath);
		return FString();
	}

	// Create the asset with NO factory: UAnimSequenceFactory populates the model while it
	// still carries the default 60000 fps rate, which fires resampling ensures the moment
	// a real frame rate is set. Mirror AnimationEditorUtils instead: create empty, set the
	// skeleton, initialize, and only notify populated once rate and length are real.
	IAssetTools& AssetTools = FModuleManager::LoadModuleChecked<FAssetToolsModule>("AssetTools").Get();
	UAnimSequence* NewAnimSeq = Cast<UAnimSequence>(
		AssetTools.CreateAsset(AnimName, SavePath, UAnimSequence::StaticClass(), nullptr)
	);

	if (!NewAnimSeq)
	{
		UE_LOG(LogTemp, Error, TEXT("UAnimSequenceService::CreateFromPose: Failed to create animation sequence"));
		return FString();
	}
	NewAnimSeq->SetSkeleton(Skeleton);

	// Set frame rate and duration
	FFrameRate FrameRate(30, 1); // 30 FPS

	// Get number of frames based on duration
	int32 NumFrames = FMath::Max(1, FMath::RoundToInt(Duration * FrameRate.AsDecimal()));

	// Get controller for animation data
	IAnimationDataController& Controller = NewAnimSeq->GetController();
	Controller.InitializeModel();

	// Open bracket for all modifications
	Controller.OpenBracket(NSLOCTEXT("AnimSequenceService", "CreateFromPose", "Create Animation from Pose"));

	// Set frame rate and number of frames (SetPlayLength is deprecated)
	Controller.SetFrameRate(FrameRate);
	Controller.SetNumberOfFrames(FFrameNumber(NumFrames));
	Controller.NotifyPopulated();

	// Close bracket to finalize all changes
	Controller.CloseBracket();

	// Mark as modified and save. SaveAsset refuses while PIE is active; the asset
	// still exists and stays dirty, so report success and let the caller save later.
	NewAnimSeq->MarkPackageDirty();
	if (!UEditorAssetLibrary::SaveAsset(FullPath))
	{
		UE_LOG(LogTemp, Warning, TEXT("UAnimSequenceService::CreateFromPose: Created %s but could not save it now "
			"(saves are blocked during PIE); save the asset once PIE ends"), *FullPath);
	}

	UE_LOG(LogTemp, Log, TEXT("UAnimSequenceService::CreateFromPose: Created animation: %s"), *FullPath);
	return FullPath;
}

FString UAnimSequenceService::CreateAnimSequence(
	const FString& SkeletonPath,
	const FString& AnimName,
	const FString& SavePath,
	float Duration,
	float FrameRate,
	const TArray<FBoneTrackData>& BoneTracks)
{
	// Allowed during PIE on purpose (#671): it creates a new asset through the PIE-safe loader, so no
	// null-from-LoadAsset can make it overwrite anything; the #705 guard does not apply here.
	// Validate inputs
	if (SkeletonPath.IsEmpty())
	{
		UE_LOG(LogTemp, Error, TEXT("UAnimSequenceService::CreateAnimSequence: Skeleton path is empty"));
		return FString();
	}

	if (AnimName.IsEmpty())
	{
		UE_LOG(LogTemp, Error, TEXT("UAnimSequenceService::CreateAnimSequence: Animation name is empty"));
		return FString();
	}

	if (Duration <= 0.0f)
	{
		UE_LOG(LogTemp, Error, TEXT("UAnimSequenceService::CreateAnimSequence: Duration must be positive"));
		return FString();
	}

	if (FrameRate <= 0.0f)
	{
		UE_LOG(LogTemp, Error, TEXT("UAnimSequenceService::CreateAnimSequence: Frame rate must be positive"));
		return FString();
	}

	// Load skeleton
	USkeleton* Skeleton = Cast<USkeleton>(LoadAssetAnyState(SkeletonPath));
	if (!Skeleton)
	{
		UE_LOG(LogTemp, Error, TEXT("UAnimSequenceService::CreateAnimSequence: Failed to load skeleton: %s"), *SkeletonPath);
		return FString();
	}

	// Construct full asset path
	FString FullPath = SavePath;
	if (!FullPath.EndsWith(TEXT("/")))
	{
		FullPath += TEXT("/");
	}
	FullPath += AnimName;

	// Check if asset already exists (PIE-safe: never route through the editor asset library)
	if (LoadAssetAnyState(FullPath) != nullptr || FPackageName::DoesPackageExist(FullPath))
	{
		UE_LOG(LogTemp, Warning, TEXT("UAnimSequenceService::CreateAnimSequence: Asset already exists: %s"), *FullPath);
		return FString();
	}

	// Create the asset with NO factory (see CreateFromPose: the factory populates the
	// model at the default 60000 fps rate and later rate changes fire resampling ensures)
	IAssetTools& AssetTools = FModuleManager::LoadModuleChecked<FAssetToolsModule>("AssetTools").Get();
	UAnimSequence* NewAnimSeq = Cast<UAnimSequence>(
		AssetTools.CreateAsset(AnimName, SavePath, UAnimSequence::StaticClass(), nullptr)
	);

	if (!NewAnimSeq)
	{
		UE_LOG(LogTemp, Error, TEXT("UAnimSequenceService::CreateAnimSequence: Failed to create animation sequence"));
		return FString();
	}
	NewAnimSeq->SetSkeleton(Skeleton);

	// Set frame rate and duration
	FFrameRate AnimFrameRate(FMath::RoundToInt(FrameRate), 1);

	// Get number of frames based on duration
	int32 NumFrames = FMath::Max(1, FMath::RoundToInt(Duration * FrameRate));

	// Get controller for animation data
	IAnimationDataController& Controller = NewAnimSeq->GetController();
	Controller.InitializeModel();

	// Open bracket for all modifications
	Controller.OpenBracket(NSLOCTEXT("AnimSequenceService", "CreateAnimSequence", "Create Animation Sequence"));

	// Set frame rate and number of frames (SetPlayLength is deprecated)
	Controller.SetFrameRate(AnimFrameRate);
	Controller.SetNumberOfFrames(FFrameNumber(NumFrames));

	// Get reference skeleton for bone validation
	const FReferenceSkeleton& RefSkeleton = Skeleton->GetReferenceSkeleton();

	// Process bone tracks
	int32 TracksAdded = 0;
	for (const FBoneTrackData& TrackData : BoneTracks)
	{
		if (TrackData.BoneName.IsEmpty())
		{
			UE_LOG(LogTemp, Warning, TEXT("UAnimSequenceService::CreateAnimSequence: Skipping track with empty bone name"));
			continue;
		}

		// Validate bone exists in skeleton
		FName BoneFName(*TrackData.BoneName);
		int32 BoneIndex = RefSkeleton.FindBoneIndex(BoneFName);
		if (BoneIndex == INDEX_NONE)
		{
			UE_LOG(LogTemp, Warning, TEXT("UAnimSequenceService::CreateAnimSequence: Bone '%s' not found in skeleton, skipping"), *TrackData.BoneName);
			continue;
		}

		if (TrackData.Keyframes.Num() == 0)
		{
			UE_LOG(LogTemp, Warning, TEXT("UAnimSequenceService::CreateAnimSequence: No keyframes for bone '%s', skipping"), *TrackData.BoneName);
			continue;
		}

		// Check if bone track already exists (factory may have created it from skeleton reference pose)
		const IAnimationDataModel* DataModel = NewAnimSeq->GetDataModel();
		bool bTrackExists = false;
		if (DataModel)
		{
			// Use GetBoneTrackNames to avoid deprecated GetBoneAnimationTracks
			TArray<FName> ExistingTrackNames;
			DataModel->GetBoneTrackNames(ExistingTrackNames);
			bTrackExists = ExistingTrackNames.Contains(BoneFName);
		}

		// Add bone track only if it doesn't exist
		if (!bTrackExists)
		{
			bool bAddedTrack = Controller.AddBoneCurve(BoneFName, false);
			if (!bAddedTrack)
			{
				UE_LOG(LogTemp, Warning, TEXT("UAnimSequenceService::CreateAnimSequence: Failed to add bone track for '%s'"), *TrackData.BoneName);
				continue;
			}
		}

		// Build key arrays from keyframe data
		// Keys need to be provided for every frame in the animation
		TArray<FVector3f> PositionalKeys;
		TArray<FQuat4f> RotationalKeys;
		TArray<FVector3f> ScalingKeys;

		// The data model wants one key per frame BOUNDARY: NumFrames + 1 keys (frame 0 .. NumFrames).
		// Handing it NumFrames keys made SetBoneTrackKeys reject every track, which left a saved
		// asset with a track and no keys — the caller got a path back and an animation that
		// reported no animated bones and a frame count of -1.
		const int32 NumKeys = NumFrames + 1;
		PositionalKeys.SetNum(NumKeys);
		RotationalKeys.SetNum(NumKeys);
		ScalingKeys.SetNum(NumKeys);

		// Sort keyframes by time
		TArray<FAnimKeyframe> SortedKeyframes = TrackData.Keyframes;
		SortedKeyframes.Sort([](const FAnimKeyframe& A, const FAnimKeyframe& B) { return A.Time < B.Time; });

		// Interpolate keyframes to fill every key
		for (int32 FrameIdx = 0; FrameIdx < NumKeys; ++FrameIdx)
		{
			float FrameTime = (float)FrameIdx / FrameRate;

			// Find surrounding keyframes for interpolation
			int32 KeyBefore = 0;
			int32 KeyAfter = 0;

			for (int32 KeyIdx = 0; KeyIdx < SortedKeyframes.Num(); ++KeyIdx)
			{
				if (SortedKeyframes[KeyIdx].Time <= FrameTime)
				{
					KeyBefore = KeyIdx;
				}
				if (SortedKeyframes[KeyIdx].Time >= FrameTime)
				{
					KeyAfter = KeyIdx;
					break;
				}
				KeyAfter = KeyIdx;
			}

			// Interpolate between keyframes
			const FAnimKeyframe& KfBefore = SortedKeyframes[KeyBefore];
			const FAnimKeyframe& KfAfter = SortedKeyframes[KeyAfter];

			float Alpha = 0.0f;
			if (KeyBefore != KeyAfter && (KfAfter.Time - KfBefore.Time) > KINDA_SMALL_NUMBER)
			{
				Alpha = (FrameTime - KfBefore.Time) / (KfAfter.Time - KfBefore.Time);
				Alpha = FMath::Clamp(Alpha, 0.0f, 1.0f);
			}

			// Interpolate position
			FVector InterpPosition = FMath::Lerp(KfBefore.Position, KfAfter.Position, Alpha);
			PositionalKeys[FrameIdx] = FVector3f(InterpPosition);

			// Interpolate rotation (spherical)
			FQuat InterpRotation = FQuat::Slerp(KfBefore.Rotation, KfAfter.Rotation, Alpha);
			RotationalKeys[FrameIdx] = FQuat4f(InterpRotation);

			// Interpolate scale
			FVector InterpScale = FMath::Lerp(KfBefore.Scale, KfAfter.Scale, Alpha);
			ScalingKeys[FrameIdx] = FVector3f(InterpScale);
		}

		// Set the bone track keys
		bool bSuccess = Controller.SetBoneTrackKeys(BoneFName, PositionalKeys, RotationalKeys, ScalingKeys, false);
		if (bSuccess)
		{
			TracksAdded++;
			UE_LOG(LogTemp, Log, TEXT("UAnimSequenceService::CreateAnimSequence: Added bone track '%s' with %d keyframes"), 
				*TrackData.BoneName, TrackData.Keyframes.Num());
		}
		else
		{
			UE_LOG(LogTemp, Warning, TEXT("UAnimSequenceService::CreateAnimSequence: Failed to set keys for bone '%s'"), *TrackData.BoneName);
		}
	}

	Controller.NotifyPopulated();

	// Close bracket to finalize all changes
	Controller.CloseBracket();

	// Tracks were requested but none took: do not leave an empty animation on disk behind a
	// success path. Delete the fresh (unreferenced) asset without any dialog and fail loudly.
	if (BoneTracks.Num() > 0 && TracksAdded == 0)
	{
		UE_LOG(LogTemp, Error, TEXT("UAnimSequenceService::CreateAnimSequence: no bone track accepted its keys (%d requested) - discarding %s"), BoneTracks.Num(), *FullPath);
		TArray<UObject*> Discard;
		Discard.Add(NewAnimSeq);
		ObjectTools::ForceDeleteObjects(Discard, /*bShowConfirmation*/ false);
		return FString();
	}

	// Mark as modified and save. SaveAsset refuses while PIE is active; the asset
	// still exists and stays dirty, so report success and let the caller save later.
	NewAnimSeq->MarkPackageDirty();
	if (!UEditorAssetLibrary::SaveAsset(FullPath))
	{
		UE_LOG(LogTemp, Warning, TEXT("UAnimSequenceService::CreateAnimSequence: Created %s but could not save it now "
			"(saves are blocked during PIE); save the asset once PIE ends"), *FullPath);
	}

	UE_LOG(LogTemp, Log, TEXT("UAnimSequenceService::CreateAnimSequence: Created animation: %s with %d bone tracks (%d keys each)"), *FullPath, TracksAdded, NumFrames + 1);
	return FullPath;
}

FAnimKeyframe UAnimSequenceService::GetReferencePoseKeyframe(
	const FString& SkeletonPath,
	const FString& BoneName,
	float Time)
{
	FAnimKeyframe Keyframe;
	Keyframe.Time = Time;
	Keyframe.Position = FVector::ZeroVector;
	Keyframe.Rotation = FQuat::Identity;
	Keyframe.Scale = FVector::OneVector;

	if (SkeletonPath.IsEmpty() || BoneName.IsEmpty())
	{
		UE_LOG(LogTemp, Warning, TEXT("UAnimSequenceService::GetReferencePoseKeyframe: Empty skeleton path or bone name"));
		return Keyframe;
	}

	// Load skeleton
	USkeleton* Skeleton = Cast<USkeleton>(LoadAssetAnyState(SkeletonPath));
	if (!Skeleton)
	{
		UE_LOG(LogTemp, Warning, TEXT("UAnimSequenceService::GetReferencePoseKeyframe: Failed to load skeleton: %s"), *SkeletonPath);
		return Keyframe;
	}

	// Find bone
	const FReferenceSkeleton& RefSkeleton = Skeleton->GetReferenceSkeleton();
	int32 BoneIndex = RefSkeleton.FindBoneIndex(FName(*BoneName));
	if (BoneIndex == INDEX_NONE)
	{
		UE_LOG(LogTemp, Warning, TEXT("UAnimSequenceService::GetReferencePoseKeyframe: Bone '%s' not found in skeleton"), *BoneName);
		return Keyframe;
	}

	// Get reference pose transform (local space)
	const TArray<FTransform>& RefPose = RefSkeleton.GetRefBonePose();
	if (BoneIndex < RefPose.Num())
	{
		const FTransform& BoneTransform = RefPose[BoneIndex];
		Keyframe.Position = BoneTransform.GetLocation();
		Keyframe.Rotation = BoneTransform.GetRotation();
		Keyframe.Scale = BoneTransform.GetScale3D();
	}

	return Keyframe;
}

void UAnimSequenceService::EulerToQuat(float Roll, float Pitch, float Yaw, FQuat& OutQuat)
{
	// FRotator expects Pitch, Yaw, Roll order
	FRotator Rotator(Pitch, Yaw, Roll);
	OutQuat = Rotator.Quaternion();
}

void UAnimSequenceService::MultiplyQuats(const FQuat& A, const FQuat& B, FQuat& OutResult)
{
	OutResult = A * B;
}

// ============================================================================
// ANIMATION PROPERTIES
// ============================================================================

float UAnimSequenceService::GetAnimationFrameRate(const FString& AnimPath)
{
	UAnimSequence* AnimSeq = LoadAnimSequence(AnimPath);
	if (!AnimSeq)
	{
		return -1.0f;
	}
	return AnimSeq->GetSamplingFrameRate().AsDecimal();
}

int32 UAnimSequenceService::GetAnimationFrameCount(const FString& AnimPath)
{
	UAnimSequence* AnimSeq = LoadAnimSequence(AnimPath);
	if (!AnimSeq)
	{
		return -1;
	}
	return AnimSeq->GetNumberOfSampledKeys();
}

bool UAnimSequenceService::SetAnimationFrameRate(const FString& AnimPath, float NewFrameRate)
{
	VIBEUE_REFUSE_ASSET_WRITE_DURING_PIE("AnimSequenceService.set_animation_frame_rate");
	UAnimSequence* AnimSeq = LoadAnimSequence(AnimPath);
	if (!AnimSeq)
	{
		return false;
	}

	if (NewFrameRate <= 0.0f)
	{
		UE_LOG(LogTemp, Warning, TEXT("UAnimSequenceService::SetAnimationFrameRate: Invalid frame rate: %f"), NewFrameRate);
		return false;
	}

	// Note: Changing frame rate typically requires reimport
	// This sets the target frame rate for the data model
	IAnimationDataController& Controller = AnimSeq->GetController();
	Controller.SetFrameRate(FFrameRate(FMath::RoundToInt32(NewFrameRate), 1));

	AnimSeq->MarkPackageDirty();
	return true;
}

// ============================================================================
// BONE TRACK DATA
// ============================================================================

TArray<FString> UAnimSequenceService::GetAnimatedBones(const FString& AnimPath)
{
	TArray<FString> Results;

	UAnimSequence* AnimSeq = LoadAnimSequence(AnimPath);
	if (!AnimSeq)
	{
		return Results;
	}

	const IAnimationDataModel* DataModel = AnimSeq->GetDataModel();
	if (!DataModel)
	{
		return Results;
	}

	// Use the new UE5 API: GetBoneTrackNames instead of deprecated GetBoneAnimationTracks
	TArray<FName> BoneTrackNames;
	DataModel->GetBoneTrackNames(BoneTrackNames);

	for (const FName& BoneName : BoneTrackNames)
	{
		Results.Add(BoneName.ToString());
	}

	return Results;
}

bool UAnimSequenceService::GetBoneTransformAtTime(
	const FString& AnimPath,
	const FString& BoneName,
	float Time,
	bool bGlobalSpace,
	FTransform& OutTransform)
{
	UAnimSequence* AnimSeq = LoadAnimSequence(AnimPath);
	if (!AnimSeq)
	{
		return false;
	}

	USkeleton* Skeleton = AnimSeq->GetSkeleton();
	if (!Skeleton)
	{
		return false;
	}

	int32 BoneIndex = Skeleton->GetReferenceSkeleton().FindBoneIndex(FName(*BoneName));
	if (BoneIndex == INDEX_NONE)
	{
		UE_LOG(LogTemp, Warning, TEXT("UAnimSequenceService::GetBoneTransformAtTime: Bone not found: %s"), *BoneName);
		return false;
	}

	// Clamp time to animation bounds
	Time = FMath::Clamp(Time, 0.0f, AnimSeq->GetPlayLength());

	// Get bone transform at time using FSkeletonPoseBoneIndex
	FSkeletonPoseBoneIndex SkeletonBoneIndex(BoneIndex);
	FAnimExtractContext ExtractionContext(static_cast<double>(Time));
	VibeAnimSeqBoneTransformOrRefPose(AnimSeq, OutTransform, SkeletonBoneIndex, ExtractionContext);

	if (bGlobalSpace)
	{
		// Build chain to root for global transform
		const FReferenceSkeleton& RefSkeleton = Skeleton->GetReferenceSkeleton();
		TArray<FTransform> ChainTransforms;
		int32 CurrentIndex = BoneIndex;

		while (CurrentIndex != INDEX_NONE)
		{
			FTransform BoneTransform;
			FSkeletonPoseBoneIndex CurrentSkeletonIndex(CurrentIndex);
			FAnimExtractContext ChainExtractionContext(static_cast<double>(Time));
			VibeAnimSeqBoneTransformOrRefPose(AnimSeq, BoneTransform, CurrentSkeletonIndex, ChainExtractionContext);
			ChainTransforms.Insert(BoneTransform, 0);
			CurrentIndex = RefSkeleton.GetParentIndex(CurrentIndex);
		}

		// Accumulate transforms
		FTransform GlobalTransform = FTransform::Identity;
		for (const FTransform& Transform : ChainTransforms)
		{
			GlobalTransform = Transform * GlobalTransform;
		}
		OutTransform = GlobalTransform;
	}

	return true;
}

bool UAnimSequenceService::GetBoneTransformAtFrame(
	const FString& AnimPath,
	const FString& BoneName,
	int32 Frame,
	bool bGlobalSpace,
	FTransform& OutTransform)
{
	UAnimSequence* AnimSeq = LoadAnimSequence(AnimPath);
	if (!AnimSeq)
	{
		return false;
	}

	float FrameRate = AnimSeq->GetSamplingFrameRate().AsDecimal();
	if (FrameRate <= 0.0f)
	{
		return false;
	}

	float Time = static_cast<float>(Frame) / FrameRate;
	return GetBoneTransformAtTime(AnimPath, BoneName, Time, bGlobalSpace, OutTransform);
}

// ============================================================================
// POSE EXTRACTION
// ============================================================================

TArray<FBonePose> UAnimSequenceService::GetPoseAtTime(
	const FString& AnimPath,
	float Time,
	bool bGlobalSpace)
{
	TArray<FBonePose> Results;

	UAnimSequence* AnimSeq = LoadAnimSequence(AnimPath);
	if (!AnimSeq)
	{
		return Results;
	}

	USkeleton* Skeleton = AnimSeq->GetSkeleton();
	if (!Skeleton)
	{
		return Results;
	}

	const FReferenceSkeleton& RefSkeleton = Skeleton->GetReferenceSkeleton();
	int32 NumBones = RefSkeleton.GetNum();

	// Clamp time
	Time = FMath::Clamp(Time, 0.0f, AnimSeq->GetPlayLength());

	// First pass: get all local transforms. A bone without a track evaluates to IDENTITY
	// through the raw path, which would collapse untracked joints onto the origin - fall
	// back to the reference pose for those (matters for clips authored from scratch).
	TArray<FTransform> LocalTransforms;
	LocalTransforms.SetNum(NumBones);
	FAnimExtractContext PoseExtractionContext(static_cast<double>(Time));
	const IAnimationDataModel* PoseModel = AnimSeq->GetDataModel();
	const TArray<FTransform>& RefBonePose = RefSkeleton.GetRefBonePose();

	for (int32 BoneIndex = 0; BoneIndex < NumBones; ++BoneIndex)
	{
		if (!PoseModel || !PoseModel->IsValidBoneTrackName(RefSkeleton.GetBoneName(BoneIndex)))
		{
			LocalTransforms[BoneIndex] = RefBonePose[BoneIndex];
			continue;
		}
		FSkeletonPoseBoneIndex SkeletonBoneIndex(BoneIndex);
		AnimSeq->GetBoneTransform(LocalTransforms[BoneIndex], SkeletonBoneIndex, PoseExtractionContext, true);
	}

	// Second pass: compute global transforms if needed and fill results
	TArray<FTransform> GlobalTransforms;
	if (bGlobalSpace)
	{
		GlobalTransforms.SetNum(NumBones);
		for (int32 BoneIndex = 0; BoneIndex < NumBones; ++BoneIndex)
		{
			int32 ParentIndex = RefSkeleton.GetParentIndex(BoneIndex);
			if (ParentIndex == INDEX_NONE)
			{
				GlobalTransforms[BoneIndex] = LocalTransforms[BoneIndex];
			}
			else
			{
				GlobalTransforms[BoneIndex] = LocalTransforms[BoneIndex] * GlobalTransforms[ParentIndex];
			}
		}
	}

	for (int32 BoneIndex = 0; BoneIndex < NumBones; ++BoneIndex)
	{
		FBonePose Pose;
		Pose.BoneName = RefSkeleton.GetBoneName(BoneIndex).ToString();
		Pose.BoneIndex = BoneIndex;
		Pose.Transform = bGlobalSpace ? GlobalTransforms[BoneIndex] : LocalTransforms[BoneIndex];
		Results.Add(Pose);
	}

	return Results;
}

TArray<FBonePose> UAnimSequenceService::GetPoseAtFrame(
	const FString& AnimPath,
	int32 Frame,
	bool bGlobalSpace)
{
	UAnimSequence* AnimSeq = LoadAnimSequence(AnimPath);
	if (!AnimSeq)
	{
		return TArray<FBonePose>();
	}

	float FrameRate = AnimSeq->GetSamplingFrameRate().AsDecimal();
	if (FrameRate <= 0.0f)
	{
		return TArray<FBonePose>();
	}

	float Time = static_cast<float>(Frame) / FrameRate;
	return GetPoseAtTime(AnimPath, Time, bGlobalSpace);
}

bool UAnimSequenceService::GetRootMotionAtTime(
	const FString& AnimPath,
	float Time,
	FTransform& OutTransform)
{
	UAnimSequence* AnimSeq = LoadAnimSequence(AnimPath);
	if (!AnimSeq)
	{
		return false;
	}

	Time = FMath::Clamp(Time, 0.0f, AnimSeq->GetPlayLength());

	// Use FAnimExtractContext to avoid deprecation warning
	FAnimExtractContext RootMotionContext(static_cast<double>(Time), true);
	OutTransform = AnimSeq->ExtractRootMotion(RootMotionContext);
	return true;
}

bool UAnimSequenceService::GetTotalRootMotion(
	const FString& AnimPath,
	FTransform& OutTransform)
{
	UAnimSequence* AnimSeq = LoadAnimSequence(AnimPath);
	if (!AnimSeq)
	{
		return false;
	}

	// Use FAnimExtractContext to avoid deprecation warning
	FAnimExtractContext TotalRootMotionContext(static_cast<double>(AnimSeq->GetPlayLength()), true);
	OutTransform = AnimSeq->ExtractRootMotion(TotalRootMotionContext);
	return true;
}

// ============================================================================
// CURVE DATA
// ============================================================================

TArray<FAnimCurveInfo> UAnimSequenceService::ListCurves(const FString& AnimPath)
{
	TArray<FAnimCurveInfo> Results;

	UAnimSequence* AnimSeq = LoadAnimSequence(AnimPath);
	if (!AnimSeq)
	{
		return Results;
	}

	const FRawCurveTracks& CurveData = AnimSeq->GetCurveData();

	for (const FFloatCurve& Curve : CurveData.FloatCurves)
	{
		FAnimCurveInfo Info;
		Info.CurveName = Curve.GetName().ToString();
		Info.CurveType = TEXT("Float");
		Info.KeyCount = Curve.FloatCurve.GetNumKeys();
		Info.DefaultValue = Curve.FloatCurve.GetDefaultValue();
		Info.bMorphTarget = false; // Deprecated flag check removed
		Info.bMaterial = false; // Deprecated flag check removed
		Results.Add(Info);
	}

	return Results;
}

bool UAnimSequenceService::GetCurveInfo(
	const FString& AnimPath,
	const FString& CurveName,
	FAnimCurveInfo& OutInfo)
{
	UAnimSequence* AnimSeq = LoadAnimSequence(AnimPath);
	if (!AnimSeq)
	{
		return false;
	}

	const FRawCurveTracks& CurveData = AnimSeq->GetCurveData();

	for (const FFloatCurve& Curve : CurveData.FloatCurves)
	{
		if (Curve.GetName().ToString().Equals(CurveName, ESearchCase::IgnoreCase))
		{
			OutInfo.CurveName = Curve.GetName().ToString();
			OutInfo.CurveType = TEXT("Float");
			OutInfo.KeyCount = Curve.FloatCurve.GetNumKeys();
			OutInfo.DefaultValue = Curve.FloatCurve.GetDefaultValue();
			OutInfo.bMorphTarget = false; // Deprecated flag check removed
			OutInfo.bMaterial = false; // Deprecated flag check removed
			return true;
		}
	}

	return false;
}

bool UAnimSequenceService::GetCurveValueAtTime(
	const FString& AnimPath,
	const FString& CurveName,
	float Time,
	float& OutValue)
{
	UAnimSequence* AnimSeq = LoadAnimSequence(AnimPath);
	if (!AnimSeq)
	{
		return false;
	}

	const FRawCurveTracks& CurveData = AnimSeq->GetCurveData();

	for (const FFloatCurve& Curve : CurveData.FloatCurves)
	{
		if (Curve.GetName().ToString().Equals(CurveName, ESearchCase::IgnoreCase))
		{
			OutValue = Curve.FloatCurve.Eval(Time);
			return true;
		}
	}

	return false;
}

TArray<FCurveKeyframe> UAnimSequenceService::GetCurveKeyframes(
	const FString& AnimPath,
	const FString& CurveName)
{
	TArray<FCurveKeyframe> Results;

	UAnimSequence* AnimSeq = LoadAnimSequence(AnimPath);
	if (!AnimSeq)
	{
		return Results;
	}

	const FRawCurveTracks& CurveData = AnimSeq->GetCurveData();

	for (const FFloatCurve& Curve : CurveData.FloatCurves)
	{
		if (Curve.GetName().ToString().Equals(CurveName, ESearchCase::IgnoreCase))
		{
			// Iterate through keys using the curve's iterator
			for (auto It = Curve.FloatCurve.GetKeyIterator(); It; ++It)
			{
				const FRichCurveKey& Key = *It;
				FCurveKeyframe Keyframe;
				Keyframe.Time = Key.Time;
				Keyframe.Value = Key.Value;
				Keyframe.InterpMode = InterpModeToString(static_cast<int32>(Key.InterpMode));
				Keyframe.TangentMode = TangentModeToString(static_cast<int32>(Key.TangentMode));
				Keyframe.ArriveTangent = Key.ArriveTangent;
				Keyframe.LeaveTangent = Key.LeaveTangent;
				Results.Add(Keyframe);
			}
			break;
		}
	}

	return Results;
}

bool UAnimSequenceService::AddCurve(
	const FString& AnimPath,
	const FString& CurveName,
	bool bIsMorphTarget)
{
	VIBEUE_REFUSE_ASSET_WRITE_DURING_PIE("AnimSequenceService.add_curve");
	UAnimSequence* AnimSeq = LoadAnimSequence(AnimPath);
	if (!AnimSeq)
	{
		return false;
	}

	FName CurveNameFN(*CurveName);

	// Add the curve through the data controller
	IAnimationDataController& Controller = AnimSeq->GetController();

	FAnimationCurveIdentifier CurveId(CurveNameFN, ERawCurveTrackTypes::RCT_Float);
	if (!Controller.AddCurve(CurveId))
	{
		UE_LOG(LogTemp, Warning, TEXT("UAnimSequenceService::AddCurve: Failed to add curve: %s"), *CurveName);
		return false;
	}

	AnimSeq->MarkPackageDirty();
	return true;
}

bool UAnimSequenceService::RemoveCurve(
	const FString& AnimPath,
	const FString& CurveName)
{
	VIBEUE_REFUSE_ASSET_WRITE_DURING_PIE("AnimSequenceService.remove_curve");
	UAnimSequence* AnimSeq = LoadAnimSequence(AnimPath);
	if (!AnimSeq)
	{
		return false;
	}

	IAnimationDataController& Controller = AnimSeq->GetController();

	FAnimationCurveIdentifier CurveId(FName(*CurveName), ERawCurveTrackTypes::RCT_Float);
	if (!Controller.RemoveCurve(CurveId))
	{
		UE_LOG(LogTemp, Warning, TEXT("UAnimSequenceService::RemoveCurve: Failed to remove curve: %s"), *CurveName);
		return false;
	}

	AnimSeq->MarkPackageDirty();
	return true;
}

bool UAnimSequenceService::SetCurveKeys(
	const FString& AnimPath,
	const FString& CurveName,
	const TArray<FCurveKeyframe>& Keys)
{
	VIBEUE_REFUSE_ASSET_WRITE_DURING_PIE("AnimSequenceService.set_curve_keys");
	UAnimSequence* AnimSeq = LoadAnimSequence(AnimPath);
	if (!AnimSeq)
	{
		return false;
	}

	IAnimationDataController& Controller = AnimSeq->GetController();
	FAnimationCurveIdentifier CurveId(FName(*CurveName), ERawCurveTrackTypes::RCT_Float);

	// Build rich curve keys. The modes take the names InterpModeToString / TangentModeToString
	// return, so keys read with get_curve_keyframes can be written back as they are; an empty
	// mode keeps the default (Cubic, Auto).
	TArray<FRichCurveKey> RichKeys;
	for (const FCurveKeyframe& Key : Keys)
	{
		FRichCurveKey RichKey;
		RichKey.Time = Key.Time;
		RichKey.Value = Key.Value;
		RichKey.ArriveTangent = Key.ArriveTangent;
		RichKey.LeaveTangent = Key.LeaveTangent;
		RichKey.InterpMode = ERichCurveInterpMode::RCIM_Cubic;
		RichKey.TangentMode = ERichCurveTangentMode::RCTM_Auto;

		if (!Key.InterpMode.IsEmpty())
		{
			if (Key.InterpMode.Equals(TEXT("Linear"), ESearchCase::IgnoreCase)) { RichKey.InterpMode = ERichCurveInterpMode::RCIM_Linear; }
			else if (Key.InterpMode.Equals(TEXT("Constant"), ESearchCase::IgnoreCase)) { RichKey.InterpMode = ERichCurveInterpMode::RCIM_Constant; }
			else if (Key.InterpMode.Equals(TEXT("Cubic"), ESearchCase::IgnoreCase)) { RichKey.InterpMode = ERichCurveInterpMode::RCIM_Cubic; }
			else if (Key.InterpMode.Equals(TEXT("None"), ESearchCase::IgnoreCase)) { RichKey.InterpMode = ERichCurveInterpMode::RCIM_None; }
			else
			{
				UE_LOG(LogTemp, Warning, TEXT("UAnimSequenceService::SetCurveKeys: Unknown interp mode '%s' (use Linear, Constant, Cubic or None)"), *Key.InterpMode);
				return false;
			}
		}
		if (!Key.TangentMode.IsEmpty())
		{
			if (Key.TangentMode.Equals(TEXT("Auto"), ESearchCase::IgnoreCase)) { RichKey.TangentMode = ERichCurveTangentMode::RCTM_Auto; }
			else if (Key.TangentMode.Equals(TEXT("User"), ESearchCase::IgnoreCase)) { RichKey.TangentMode = ERichCurveTangentMode::RCTM_User; }
			else if (Key.TangentMode.Equals(TEXT("Break"), ESearchCase::IgnoreCase)) { RichKey.TangentMode = ERichCurveTangentMode::RCTM_Break; }
			else if (Key.TangentMode.Equals(TEXT("None"), ESearchCase::IgnoreCase)) { RichKey.TangentMode = ERichCurveTangentMode::RCTM_None; }
			else if (Key.TangentMode.Equals(TEXT("SmartAuto"), ESearchCase::IgnoreCase)) { RichKey.TangentMode = ERichCurveTangentMode::RCTM_SmartAuto; }
			else
			{
				UE_LOG(LogTemp, Warning, TEXT("UAnimSequenceService::SetCurveKeys: Unknown tangent mode '%s' (use Auto, SmartAuto, User, Break or None)"), *Key.TangentMode);
				return false;
			}
		}
		RichKeys.Add(RichKey);
	}

	if (!Controller.SetCurveKeys(CurveId, RichKeys))
	{
		UE_LOG(LogTemp, Warning, TEXT("UAnimSequenceService::SetCurveKeys: Failed to set keys for curve: %s"), *CurveName);
		return false;
	}

	AnimSeq->MarkPackageDirty();
	return true;
}

bool UAnimSequenceService::AddCurveKey(
	const FString& AnimPath,
	const FString& CurveName,
	float Time,
	float Value)
{
	VIBEUE_REFUSE_ASSET_WRITE_DURING_PIE("AnimSequenceService.add_curve_key");
	UAnimSequence* AnimSeq = LoadAnimSequence(AnimPath);
	if (!AnimSeq)
	{
		return false;
	}

	// Get existing keys and add the new one
	const FRawCurveTracks& CurveData = AnimSeq->GetCurveData();
	TArray<FRichCurveKey> ExistingKeys;

	for (const FFloatCurve& Curve : CurveData.FloatCurves)
	{
		if (Curve.GetName().ToString().Equals(CurveName, ESearchCase::IgnoreCase))
		{
			for (auto It = Curve.FloatCurve.GetKeyIterator(); It; ++It)
			{
				ExistingKeys.Add(*It);
			}
			break;
		}
	}

	// Add the new key
	FRichCurveKey NewKey;
	NewKey.Time = Time;
	NewKey.Value = Value;
	NewKey.InterpMode = ERichCurveInterpMode::RCIM_Cubic;
	NewKey.TangentMode = ERichCurveTangentMode::RCTM_Auto;
	ExistingKeys.Add(NewKey);

	// Sort by time
	ExistingKeys.Sort([](const FRichCurveKey& A, const FRichCurveKey& B) { return A.Time < B.Time; });

	// Set all keys through the controller
	IAnimationDataController& Controller = AnimSeq->GetController();
	FAnimationCurveIdentifier CurveId(FName(*CurveName), ERawCurveTrackTypes::RCT_Float);

	if (!Controller.SetCurveKeys(CurveId, ExistingKeys))
	{
		UE_LOG(LogTemp, Warning, TEXT("UAnimSequenceService::AddCurveKey: Failed to add key to curve: %s"), *CurveName);
		return false;
	}

	AnimSeq->MarkPackageDirty();
	return true;
}

// ============================================================================
// ANIM NOTIFIES
// ============================================================================

TArray<FAnimNotifyInfo> UAnimSequenceService::ListNotifies(const FString& AnimPath)
{
	TArray<FAnimNotifyInfo> Results;

	UAnimSequence* AnimSeq = LoadAnimSequence(AnimPath);
	if (!AnimSeq)
	{
		return Results;
	}

	for (int32 i = 0; i < AnimSeq->Notifies.Num(); ++i)
	{
		const FAnimNotifyEvent& NotifyEvent = AnimSeq->Notifies[i];

		FAnimNotifyInfo Info;
		Info.NotifyIndex = i;
		Info.NotifyName = NotifyEvent.NotifyName.ToString();

		if (NotifyEvent.Notify)
		{
			Info.NotifyClass = NotifyEvent.Notify->GetClass()->GetName();
			Info.bIsState = false;
		}
		else if (NotifyEvent.NotifyStateClass)
		{
			Info.NotifyClass = NotifyEvent.NotifyStateClass->GetClass()->GetName();
			Info.bIsState = true;
		}

		Info.TriggerTime = NotifyEvent.GetTriggerTime();
		Info.Duration = NotifyEvent.GetDuration();
		Info.TrackIndex = NotifyEvent.TrackIndex;
		Info.NotifyColor = NotifyEvent.NotifyColor;

		// Additional properties
		Info.TriggerChance = NotifyEvent.NotifyTriggerChance;
		Info.bTriggerOnServer = NotifyEvent.bTriggerOnDedicatedServer;
		Info.bTriggerOnFollower = NotifyEvent.bTriggerOnFollower;
		Info.TriggerWeightThreshold = NotifyEvent.TriggerWeightThreshold;
		Info.NotifyFilterLOD = NotifyEvent.NotifyFilterLOD;

		// Convert filter type enum to string
		switch (NotifyEvent.NotifyFilterType)
		{
		case ENotifyFilterType::NoFiltering:
			Info.NotifyFilterType = TEXT("NoFiltering");
			break;
		case ENotifyFilterType::LOD:
			Info.NotifyFilterType = TEXT("LOD");
			break;
		default:
			Info.NotifyFilterType = TEXT("NoFiltering");
			break;
		}

		Results.Add(Info);
	}

	return Results;
}

bool UAnimSequenceService::GetNotifyInfo(
	const FString& AnimPath,
	int32 NotifyIndex,
	FAnimNotifyInfo& OutInfo)
{
	UAnimSequence* AnimSeq = LoadAnimSequence(AnimPath);
	if (!AnimSeq)
	{
		return false;
	}

	if (!AnimSeq->Notifies.IsValidIndex(NotifyIndex))
	{
		UE_LOG(LogTemp, Warning, TEXT("UAnimSequenceService::GetNotifyInfo: Invalid index: %d"), NotifyIndex);
		return false;
	}

	const FAnimNotifyEvent& NotifyEvent = AnimSeq->Notifies[NotifyIndex];

	OutInfo.NotifyIndex = NotifyIndex;
	OutInfo.NotifyName = NotifyEvent.NotifyName.ToString();

	if (NotifyEvent.Notify)
	{
		OutInfo.NotifyClass = NotifyEvent.Notify->GetClass()->GetName();
		OutInfo.bIsState = false;
	}
	else if (NotifyEvent.NotifyStateClass)
	{
		OutInfo.NotifyClass = NotifyEvent.NotifyStateClass->GetClass()->GetName();
		OutInfo.bIsState = true;
	}

	OutInfo.TriggerTime = NotifyEvent.GetTriggerTime();
	OutInfo.Duration = NotifyEvent.GetDuration();
	OutInfo.TrackIndex = NotifyEvent.TrackIndex;
	OutInfo.NotifyColor = NotifyEvent.NotifyColor;

	// Additional properties
	OutInfo.TriggerChance = NotifyEvent.NotifyTriggerChance;
	OutInfo.bTriggerOnServer = NotifyEvent.bTriggerOnDedicatedServer;
	OutInfo.bTriggerOnFollower = NotifyEvent.bTriggerOnFollower;
	OutInfo.TriggerWeightThreshold = NotifyEvent.TriggerWeightThreshold;
	OutInfo.NotifyFilterLOD = NotifyEvent.NotifyFilterLOD;

	// Convert filter type enum to string
	switch (NotifyEvent.NotifyFilterType)
	{
	case ENotifyFilterType::NoFiltering:
		OutInfo.NotifyFilterType = TEXT("NoFiltering");
		break;
	case ENotifyFilterType::LOD:
		OutInfo.NotifyFilterType = TEXT("LOD");
		break;
	default:
		OutInfo.NotifyFilterType = TEXT("NoFiltering");
		break;
	}

	return true;
}

int32 UAnimSequenceService::AddNotify(
	const FString& AnimPath,
	const FString& NotifyClass,
	float TriggerTime,
	const FString& NotifyName)
{
	VIBEUE_REFUSE_ASSET_WRITE_DURING_PIE("AnimSequenceService.add_notify");
	UAnimSequence* AnimSeq = LoadAnimSequence(AnimPath);
	if (!AnimSeq)
	{
		return -1;
	}

	// Find the notify class
	UClass* NotifyUClass = FindObject<UClass>(nullptr, *NotifyClass);
	if (!NotifyUClass)
	{
		// Try with full path
		NotifyUClass = LoadClass<UAnimNotify>(nullptr, *NotifyClass);
	}

	// Determine if we're using the base AnimNotify class with a custom name
	// In this case, we should create a "skeleton notify" (name only, no class object)
	// because UAnimNotify::GetNotifyName() returns the class display name by default
	// In UE5.7+, the base UAnimNotify is abstract and cannot be instantiated anyway
	const bool bIsBaseAnimNotify = NotifyUClass && NotifyUClass == UAnimNotify::StaticClass();
	const bool bHasCustomName = !NotifyName.IsEmpty();
	const bool bIsAbstract = NotifyUClass && NotifyUClass->HasAnyClassFlags(CLASS_Abstract);
	const bool bCreateSkeletonNotify = bIsBaseAnimNotify || bIsAbstract;

	if (!NotifyUClass && !bHasCustomName)
	{
		UE_LOG(LogTemp, Warning, TEXT("UAnimSequenceService::AddNotify: Could not find notify class: %s"), *NotifyClass);
		return -1;
	}

	// If abstract class and no custom name, warn the user
	if (bIsAbstract && !bHasCustomName)
	{
		UE_LOG(LogTemp, Warning, TEXT("UAnimSequenceService::AddNotify: Class '%s' is abstract. Creating skeleton notify with default name 'Notify'. Provide a custom name for better editor display."), *NotifyClass);
	}

	AnimSeq->Modify();

	// Create new notify event
	FAnimNotifyEvent& NewNotify = AnimSeq->Notifies.AddDefaulted_GetRef();
	
	// Determine the notify name - use provided name or fall back to class name
	FName FinalNotifyName;
	if (!NotifyName.IsEmpty())
	{
		FinalNotifyName = FName(*NotifyName);
	}
	else if (NotifyUClass)
	{
		// Use the class display name (e.g., "AnimNotify" from "UAnimNotify")
		FinalNotifyName = FName(*NotifyUClass->GetDisplayNameText().ToString());
	}
	else
	{
		FinalNotifyName = FName(TEXT("Notify"));
	}
	NewNotify.NotifyName = FinalNotifyName;
	
	NewNotify.Link(AnimSeq, TriggerTime);
	NewNotify.TriggerTimeOffset = GetTriggerTimeOffsetForType(AnimSeq->CalculateOffsetForNotify(TriggerTime));
	NewNotify.TrackIndex = 0;

	// Only create a notify object if:
	// 1. We have a non-base notify class (custom behavior), OR
	// 2. We're using base class without a custom name
	// For base AnimNotify with custom names, we create a "skeleton notify" (name only)
	// which displays the NotifyName in the editor instead of "AnimNotify"
	if (NotifyUClass && !bCreateSkeletonNotify)
	{
		NewNotify.Notify = NewObject<UAnimNotify>(AnimSeq, NotifyUClass, FinalNotifyName, RF_Transactional);
		
		// Warn if using a non-base class with custom name - the name won't display in editor
		if (bHasCustomName && !bIsBaseAnimNotify)
		{
			UE_LOG(LogTemp, Warning, TEXT("UAnimSequenceService::AddNotify: Custom name '%s' provided with non-base notify class '%s'. The editor will display the class name instead. Use /Script/Engine.AnimNotify for custom-named notifies."), *NotifyName, *NotifyClass);
		}
	}
	// else: skeleton notify - Notify stays null, displays NotifyName in editor

	AnimSeq->MarkPackageDirty();
	AnimSeq->RefreshCacheData();

	return AnimSeq->Notifies.Num() - 1;
}

int32 UAnimSequenceService::AddNotifyState(
	const FString& AnimPath,
	const FString& NotifyStateClass,
	float StartTime,
	float Duration,
	const FString& NotifyName)
{
	VIBEUE_REFUSE_ASSET_WRITE_DURING_PIE("AnimSequenceService.add_notify_state");
	UAnimSequence* AnimSeq = LoadAnimSequence(AnimPath);
	if (!AnimSeq)
	{
		return -1;
	}

	// Find the notify state class
	UClass* NotifyStateUClass = FindObject<UClass>(nullptr, *NotifyStateClass);
	if (!NotifyStateUClass)
	{
		NotifyStateUClass = LoadClass<UAnimNotifyState>(nullptr, *NotifyStateClass);
	}

	// Note: Unlike instant notifies, state notifies REQUIRE a NotifyStateClass object
	// to function correctly (for duration to work). We cannot create "skeleton state notifies".
	// The custom name is set on both NotifyName property and the object name, but the
	// editor will display the class name from GetNotifyName() for state notifies.

	if (!NotifyStateUClass)
	{
		UE_LOG(LogTemp, Warning, TEXT("UAnimSequenceService::AddNotifyState: Could not find notify state class: %s"), *NotifyStateClass);
		return -1;
	}

	// Check if the class is abstract - can't instantiate abstract classes
	const bool bIsAbstract = NotifyStateUClass->HasAnyClassFlags(CLASS_Abstract);
	if (bIsAbstract)
	{
		UE_LOG(LogTemp, Warning, TEXT("UAnimSequenceService::AddNotifyState: Cannot instantiate abstract class: %s. Use a concrete notify state class like AnimNotify_PlaySound or a custom subclass."), *NotifyStateClass);
		return -1;
	}

	AnimSeq->Modify();

	// Create new notify event
	FAnimNotifyEvent& NewNotify = AnimSeq->Notifies.AddDefaulted_GetRef();
	
	// Determine the notify name - use provided name or fall back to class name
	FName FinalNotifyName;
	if (!NotifyName.IsEmpty())
	{
		FinalNotifyName = FName(*NotifyName);
	}
	else if (NotifyStateUClass)
	{
		// Use the class display name (e.g., "AnimNotifyState Trail" from "UAnimNotifyState_Trail")
		FinalNotifyName = FName(*NotifyStateUClass->GetDisplayNameText().ToString());
	}
	else
	{
		FinalNotifyName = FName(TEXT("NotifyState"));
	}
	NewNotify.NotifyName = FinalNotifyName;
	
	NewNotify.Link(AnimSeq, StartTime);
	NewNotify.TriggerTimeOffset = GetTriggerTimeOffsetForType(AnimSeq->CalculateOffsetForNotify(StartTime));
	NewNotify.TrackIndex = 0;
	NewNotify.SetDuration(Duration);

	// Always create a notify state object - state notifies require it for duration to work
	// Unlike instant notifies, skeleton state notifies don't function correctly
	NewNotify.NotifyStateClass = NewObject<UAnimNotifyState>(AnimSeq, NotifyStateUClass, FinalNotifyName, RF_Transactional);

	AnimSeq->MarkPackageDirty();
	AnimSeq->RefreshCacheData();

	return AnimSeq->Notifies.Num() - 1;
}

bool UAnimSequenceService::RemoveNotify(const FString& AnimPath, int32 NotifyIndex)
{
	VIBEUE_REFUSE_ASSET_WRITE_DURING_PIE("AnimSequenceService.remove_notify");
	UAnimSequence* AnimSeq = LoadAnimSequence(AnimPath);
	if (!AnimSeq)
	{
		return false;
	}

	if (!AnimSeq->Notifies.IsValidIndex(NotifyIndex))
	{
		UE_LOG(LogTemp, Warning, TEXT("UAnimSequenceService::RemoveNotify: Invalid index: %d"), NotifyIndex);
		return false;
	}

	AnimSeq->Modify();
	AnimSeq->Notifies.RemoveAt(NotifyIndex);
	AnimSeq->MarkPackageDirty();
	AnimSeq->RefreshCacheData();

	return true;
}

bool UAnimSequenceService::SetNotifyTriggerTime(
	const FString& AnimPath,
	int32 NotifyIndex,
	float NewTime)
{
	VIBEUE_REFUSE_ASSET_WRITE_DURING_PIE("AnimSequenceService.set_notify_trigger_time");
	UAnimSequence* AnimSeq = LoadAnimSequence(AnimPath);
	if (!AnimSeq)
	{
		return false;
	}

	if (!AnimSeq->Notifies.IsValidIndex(NotifyIndex))
	{
		UE_LOG(LogTemp, Warning, TEXT("UAnimSequenceService::SetNotifyTriggerTime: Invalid index: %d"), NotifyIndex);
		return false;
	}

	AnimSeq->Modify();
	FAnimNotifyEvent& Notify = AnimSeq->Notifies[NotifyIndex];
	Notify.Link(AnimSeq, NewTime);
	Notify.TriggerTimeOffset = GetTriggerTimeOffsetForType(AnimSeq->CalculateOffsetForNotify(NewTime));
	AnimSeq->MarkPackageDirty();
	AnimSeq->RefreshCacheData();

	return true;
}

bool UAnimSequenceService::SetNotifyDuration(
	const FString& AnimPath,
	int32 NotifyIndex,
	float NewDuration)
{
	VIBEUE_REFUSE_ASSET_WRITE_DURING_PIE("AnimSequenceService.set_notify_duration");
	UAnimSequence* AnimSeq = LoadAnimSequence(AnimPath);
	if (!AnimSeq)
	{
		return false;
	}

	if (!AnimSeq->Notifies.IsValidIndex(NotifyIndex))
	{
		UE_LOG(LogTemp, Warning, TEXT("UAnimSequenceService::SetNotifyDuration: Invalid index: %d"), NotifyIndex);
		return false;
	}

	FAnimNotifyEvent& Notify = AnimSeq->Notifies[NotifyIndex];
	if (!Notify.NotifyStateClass)
	{
		UE_LOG(LogTemp, Warning, TEXT("UAnimSequenceService::SetNotifyDuration: Not a state notify at index: %d"), NotifyIndex);
		return false;
	}

	AnimSeq->Modify();
	Notify.SetDuration(NewDuration);
	AnimSeq->MarkPackageDirty();
	AnimSeq->RefreshCacheData();

	return true;
}

bool UAnimSequenceService::SetNotifyTrack(
	const FString& AnimPath,
	int32 NotifyIndex,
	int32 TrackIndex)
{
	VIBEUE_REFUSE_ASSET_WRITE_DURING_PIE("AnimSequenceService.set_notify_track");
	UAnimSequence* AnimSeq = LoadAnimSequence(AnimPath);
	if (!AnimSeq)
	{
		return false;
	}

	if (!AnimSeq->Notifies.IsValidIndex(NotifyIndex))
	{
		UE_LOG(LogTemp, Warning, TEXT("UAnimSequenceService::SetNotifyTrack: Invalid index: %d"), NotifyIndex);
		return false;
	}

	AnimSeq->Modify();
	AnimSeq->Notifies[NotifyIndex].TrackIndex = TrackIndex;
	AnimSeq->MarkPackageDirty();

	return true;
}

bool UAnimSequenceService::SetNotifyName(
	const FString& AnimPath,
	int32 NotifyIndex,
	const FString& NewName)
{
	VIBEUE_REFUSE_ASSET_WRITE_DURING_PIE("AnimSequenceService.set_notify_name");
	UAnimSequence* AnimSeq = LoadAnimSequence(AnimPath);
	if (!AnimSeq)
	{
		return false;
	}

	if (!AnimSeq->Notifies.IsValidIndex(NotifyIndex))
	{
		UE_LOG(LogTemp, Warning, TEXT("UAnimSequenceService::SetNotifyName: Invalid index: %d"), NotifyIndex);
		return false;
	}

	AnimSeq->Modify();
	
	FAnimNotifyEvent& NotifyEvent = AnimSeq->Notifies[NotifyIndex];
	NotifyEvent.NotifyName = FName(*NewName);
	
	// If this notify has a UAnimNotify object and it's the base AnimNotify class,
	// we need to convert it to a "skeleton notify" (no Notify object) so the editor
	// displays our custom NotifyName instead of calling GetNotifyName() on the object
	// which returns the class display name.
	if (NotifyEvent.Notify && NotifyEvent.Notify->GetClass() == UAnimNotify::StaticClass())
	{
		// Clear the notify object to convert to skeleton notify
		// This makes the editor display NotifyName instead of class name
		NotifyEvent.Notify = nullptr;
		UE_LOG(LogTemp, Log, TEXT("UAnimSequenceService::SetNotifyName: Converted base AnimNotify to skeleton notify for custom name display"));
	}
	
	AnimSeq->MarkPackageDirty();
	AnimSeq->RefreshCacheData();

	return true;
}

bool UAnimSequenceService::SetNotifyColor(
	const FString& AnimPath,
	int32 NotifyIndex,
	FLinearColor NewColor)
{
	VIBEUE_REFUSE_ASSET_WRITE_DURING_PIE("AnimSequenceService.set_notify_color");
	UAnimSequence* AnimSeq = LoadAnimSequence(AnimPath);
	if (!AnimSeq)
	{
		return false;
	}

	if (!AnimSeq->Notifies.IsValidIndex(NotifyIndex))
	{
		UE_LOG(LogTemp, Warning, TEXT("UAnimSequenceService::SetNotifyColor: Invalid index: %d"), NotifyIndex);
		return false;
	}

	AnimSeq->Modify();
	AnimSeq->Notifies[NotifyIndex].NotifyColor = NewColor.ToFColor(true);
	AnimSeq->MarkPackageDirty();

	return true;
}

bool UAnimSequenceService::SetNotifyTriggerChance(
	const FString& AnimPath,
	int32 NotifyIndex,
	float TriggerChance)
{
	VIBEUE_REFUSE_ASSET_WRITE_DURING_PIE("AnimSequenceService.set_notify_trigger_chance");
	UAnimSequence* AnimSeq = LoadAnimSequence(AnimPath);
	if (!AnimSeq)
	{
		return false;
	}

	if (!AnimSeq->Notifies.IsValidIndex(NotifyIndex))
	{
		UE_LOG(LogTemp, Warning, TEXT("UAnimSequenceService::SetNotifyTriggerChance: Invalid index: %d"), NotifyIndex);
		return false;
	}

	AnimSeq->Modify();
	AnimSeq->Notifies[NotifyIndex].NotifyTriggerChance = FMath::Clamp(TriggerChance, 0.0f, 1.0f);
	AnimSeq->MarkPackageDirty();

	return true;
}

bool UAnimSequenceService::SetNotifyTriggerOnServer(
	const FString& AnimPath,
	int32 NotifyIndex,
	bool bTriggerOnServer)
{
	VIBEUE_REFUSE_ASSET_WRITE_DURING_PIE("AnimSequenceService.set_notify_trigger_on_server");
	UAnimSequence* AnimSeq = LoadAnimSequence(AnimPath);
	if (!AnimSeq)
	{
		return false;
	}

	if (!AnimSeq->Notifies.IsValidIndex(NotifyIndex))
	{
		UE_LOG(LogTemp, Warning, TEXT("UAnimSequenceService::SetNotifyTriggerOnServer: Invalid index: %d"), NotifyIndex);
		return false;
	}

	AnimSeq->Modify();
	AnimSeq->Notifies[NotifyIndex].bTriggerOnDedicatedServer = bTriggerOnServer;
	AnimSeq->MarkPackageDirty();

	return true;
}

bool UAnimSequenceService::SetNotifyTriggerOnFollower(
	const FString& AnimPath,
	int32 NotifyIndex,
	bool bTriggerOnFollower)
{
	VIBEUE_REFUSE_ASSET_WRITE_DURING_PIE("AnimSequenceService.set_notify_trigger_on_follower");
	UAnimSequence* AnimSeq = LoadAnimSequence(AnimPath);
	if (!AnimSeq)
	{
		return false;
	}

	if (!AnimSeq->Notifies.IsValidIndex(NotifyIndex))
	{
		UE_LOG(LogTemp, Warning, TEXT("UAnimSequenceService::SetNotifyTriggerOnFollower: Invalid index: %d"), NotifyIndex);
		return false;
	}

	AnimSeq->Modify();
	AnimSeq->Notifies[NotifyIndex].bTriggerOnFollower = bTriggerOnFollower;
	AnimSeq->MarkPackageDirty();

	return true;
}

bool UAnimSequenceService::SetNotifyTriggerWeightThreshold(
	const FString& AnimPath,
	int32 NotifyIndex,
	float WeightThreshold)
{
	VIBEUE_REFUSE_ASSET_WRITE_DURING_PIE("AnimSequenceService.set_notify_trigger_weight_threshold");
	UAnimSequence* AnimSeq = LoadAnimSequence(AnimPath);
	if (!AnimSeq)
	{
		return false;
	}

	if (!AnimSeq->Notifies.IsValidIndex(NotifyIndex))
	{
		UE_LOG(LogTemp, Warning, TEXT("UAnimSequenceService::SetNotifyTriggerWeightThreshold: Invalid index: %d"), NotifyIndex);
		return false;
	}

	AnimSeq->Modify();
	AnimSeq->Notifies[NotifyIndex].TriggerWeightThreshold = FMath::Clamp(WeightThreshold, 0.0f, 1.0f);
	AnimSeq->MarkPackageDirty();

	return true;
}

bool UAnimSequenceService::SetNotifyLODFilter(
	const FString& AnimPath,
	int32 NotifyIndex,
	const FString& FilterType,
	int32 FilterLOD)
{
	VIBEUE_REFUSE_ASSET_WRITE_DURING_PIE("AnimSequenceService.set_notify_lod_filter");
	UAnimSequence* AnimSeq = LoadAnimSequence(AnimPath);
	if (!AnimSeq)
	{
		return false;
	}

	if (!AnimSeq->Notifies.IsValidIndex(NotifyIndex))
	{
		UE_LOG(LogTemp, Warning, TEXT("UAnimSequenceService::SetNotifyLODFilter: Invalid index: %d"), NotifyIndex);
		return false;
	}

	// Parse filter type string
	ENotifyFilterType::Type ParsedFilterType = ENotifyFilterType::NoFiltering;
	if (FilterType.Equals(TEXT("LOD"), ESearchCase::IgnoreCase))
	{
		ParsedFilterType = ENotifyFilterType::LOD;
	}
	// Note: ENotifyFilterType only has NoFiltering and LOD in UE5

	AnimSeq->Modify();
	AnimSeq->Notifies[NotifyIndex].NotifyFilterType = ParsedFilterType;
	AnimSeq->Notifies[NotifyIndex].NotifyFilterLOD = FMath::Max(0, FilterLOD);
	AnimSeq->MarkPackageDirty();

	return true;
}

// ============================================================================
// NOTIFY TRACKS
// ============================================================================

TArray<FString> UAnimSequenceService::ListNotifyTracks(const FString& AnimPath)
{
	TArray<FString> Results;

	UAnimSequence* AnimSeq = LoadAnimSequence(AnimPath);
	if (!AnimSeq)
	{
		return Results;
	}

	// Find the maximum track index used by notifies
	int32 MaxTrackIndex = -1;
	for (const FAnimNotifyEvent& Notify : AnimSeq->Notifies)
	{
		MaxTrackIndex = FMath::Max(MaxTrackIndex, Notify.TrackIndex);
	}

	// Generate track names (UE uses implicit track naming like "1", "2", etc.)
	for (int32 i = 0; i <= MaxTrackIndex; ++i)
	{
		Results.Add(FString::Printf(TEXT("Track %d"), i + 1));
	}

	return Results;
}

int32 UAnimSequenceService::GetNotifyTrackCount(const FString& AnimPath)
{
	UAnimSequence* AnimSeq = LoadAnimSequence(AnimPath);
	if (!AnimSeq)
	{
		return -1;
	}

	// Track count is the max track index + 1 (or 1 if no notifies exist, as there's always at least one implicit track)
	int32 MaxTrackIndex = 0;
	for (const FAnimNotifyEvent& Notify : AnimSeq->Notifies)
	{
		MaxTrackIndex = FMath::Max(MaxTrackIndex, Notify.TrackIndex);
	}

	return MaxTrackIndex + 1;
}

int32 UAnimSequenceService::AddNotifyTrack(
	const FString& AnimPath,
	const FString& TrackName)
{
	VIBEUE_REFUSE_ASSET_WRITE_DURING_PIE("AnimSequenceService.add_notify_track");
	UAnimSequence* AnimSeq = LoadAnimSequence(AnimPath);
	if (!AnimSeq)
	{
		return -1;
	}

	// In UE 5.7, notify tracks are implicit - they're created when you place a notify on a higher track index.
	// Find the current max track index and return the next one.
	// The track will become "active" when a notify is placed on it.
	int32 MaxTrackIndex = -1;
	for (const FAnimNotifyEvent& Notify : AnimSeq->Notifies)
	{
		MaxTrackIndex = FMath::Max(MaxTrackIndex, Notify.TrackIndex);
	}

	int32 NewTrackIndex = MaxTrackIndex + 1;
	
	UE_LOG(LogTemp, Log, TEXT("UAnimSequenceService::AddNotifyTrack: New track index %d available (name: '%s' is informational only - UE uses implicit tracks)"), 
		NewTrackIndex, *TrackName);

	// Note: The track doesn't truly exist until a notify is placed on it.
	// Return the next available track index.
	return NewTrackIndex;
}

bool UAnimSequenceService::RenameNotifyTrack(
	const FString& AnimPath,
	int32 TrackIndex,
	const FString& NewName)
{
	VIBEUE_REFUSE_ASSET_WRITE_DURING_PIE("AnimSequenceService.rename_notify_track");
	// In UE 5.7, notify tracks don't have editable names - they're just indexed.
	// This operation is not supported in the current engine version.
	UE_LOG(LogTemp, Warning, TEXT("UAnimSequenceService::RenameNotifyTrack: Notify tracks in UE 5.7 are implicitly named by index. Custom names are not supported."));
	return false;
}

bool UAnimSequenceService::RemoveNotifyTrack(
	const FString& AnimPath,
	int32 TrackIndex)
{
	VIBEUE_REFUSE_ASSET_WRITE_DURING_PIE("AnimSequenceService.remove_notify_track");
	UAnimSequence* AnimSeq = LoadAnimSequence(AnimPath);
	if (!AnimSeq)
	{
		return false;
	}

	if (TrackIndex < 0)
	{
		UE_LOG(LogTemp, Warning, TEXT("UAnimSequenceService::RemoveNotifyTrack: Invalid track index: %d"), TrackIndex);
		return false;
	}

	AnimSeq->Modify();

	bool bFoundNotifiesOnTrack = false;

	// Move any notifies on this track to track 0 (the first track)
	for (FAnimNotifyEvent& Notify : AnimSeq->Notifies)
	{
		if (Notify.TrackIndex == TrackIndex)
		{
			Notify.TrackIndex = 0;
			bFoundNotifiesOnTrack = true;
		}
		else if (Notify.TrackIndex > TrackIndex)
		{
			// Decrement track indices for notifies on higher tracks
			Notify.TrackIndex--;
		}
	}

	AnimSeq->MarkPackageDirty();

	UE_LOG(LogTemp, Log, TEXT("UAnimSequenceService::RemoveNotifyTrack: Removed track %d, moved %s notifies to track 0"), 
		TrackIndex, bFoundNotifiesOnTrack ? TEXT("some") : TEXT("no"));

	return true;
}

// ============================================================================
// SYNC MARKERS
// ============================================================================

TArray<FSyncMarkerInfo> UAnimSequenceService::ListSyncMarkers(const FString& AnimPath)
{
	TArray<FSyncMarkerInfo> Results;

	UAnimSequence* AnimSeq = LoadAnimSequence(AnimPath);
	if (!AnimSeq)
	{
		return Results;
	}

	for (const FAnimSyncMarker& Marker : AnimSeq->AuthoredSyncMarkers)
	{
		FSyncMarkerInfo Info;
		Info.MarkerName = Marker.MarkerName.ToString();
		Info.Time = Marker.Time;
		Info.TrackIndex = Marker.TrackIndex;
		Results.Add(Info);
	}

	return Results;
}

bool UAnimSequenceService::AddSyncMarker(
	const FString& AnimPath,
	const FString& MarkerName,
	float Time)
{
	VIBEUE_REFUSE_ASSET_WRITE_DURING_PIE("AnimSequenceService.add_sync_marker");
	UAnimSequence* AnimSeq = LoadAnimSequence(AnimPath);
	if (!AnimSeq)
	{
		return false;
	}

	AnimSeq->Modify();

	FAnimSyncMarker NewMarker;
	NewMarker.MarkerName = FName(*MarkerName);
	NewMarker.Time = Time;
	NewMarker.TrackIndex = 0;

	AnimSeq->AuthoredSyncMarkers.Add(NewMarker);

	// Sort markers by time
	AnimSeq->AuthoredSyncMarkers.Sort([](const FAnimSyncMarker& A, const FAnimSyncMarker& B)
	{
		return A.Time < B.Time;
	});

	AnimSeq->MarkPackageDirty();
	return true;
}

bool UAnimSequenceService::RemoveSyncMarker(
	const FString& AnimPath,
	const FString& MarkerName,
	float Time)
{
	VIBEUE_REFUSE_ASSET_WRITE_DURING_PIE("AnimSequenceService.remove_sync_marker");
	UAnimSequence* AnimSeq = LoadAnimSequence(AnimPath);
	if (!AnimSeq)
	{
		return false;
	}

	AnimSeq->Modify();

	int32 FoundIndex = INDEX_NONE;
	for (int32 i = 0; i < AnimSeq->AuthoredSyncMarkers.Num(); ++i)
	{
		const FAnimSyncMarker& Marker = AnimSeq->AuthoredSyncMarkers[i];
		if (Marker.MarkerName.ToString().Equals(MarkerName) && FMath::IsNearlyEqual(Marker.Time, Time, 0.001f))
		{
			FoundIndex = i;
			break;
		}
	}

	if (FoundIndex == INDEX_NONE)
	{
		UE_LOG(LogTemp, Warning, TEXT("UAnimSequenceService::RemoveSyncMarker: Marker not found: %s at %f"), *MarkerName, Time);
		return false;
	}

	AnimSeq->AuthoredSyncMarkers.RemoveAt(FoundIndex);
	AnimSeq->MarkPackageDirty();

	return true;
}

bool UAnimSequenceService::SetSyncMarkerTime(
	const FString& AnimPath,
	int32 MarkerIndex,
	float NewTime)
{
	VIBEUE_REFUSE_ASSET_WRITE_DURING_PIE("AnimSequenceService.set_sync_marker_time");
	UAnimSequence* AnimSeq = LoadAnimSequence(AnimPath);
	if (!AnimSeq)
	{
		return false;
	}

	if (!AnimSeq->AuthoredSyncMarkers.IsValidIndex(MarkerIndex))
	{
		UE_LOG(LogTemp, Warning, TEXT("UAnimSequenceService::SetSyncMarkerTime: Invalid index: %d"), MarkerIndex);
		return false;
	}

	AnimSeq->Modify();
	AnimSeq->AuthoredSyncMarkers[MarkerIndex].Time = NewTime;

	// Re-sort markers
	AnimSeq->AuthoredSyncMarkers.Sort([](const FAnimSyncMarker& A, const FAnimSyncMarker& B)
	{
		return A.Time < B.Time;
	});

	AnimSeq->MarkPackageDirty();
	return true;
}

bool UAnimSequenceService::SetSyncMarkerTimeByName(
	const FString& AnimPath,
	const FString& MarkerName,
	float CurrentTime,
	float NewTime)
{
	VIBEUE_REFUSE_ASSET_WRITE_DURING_PIE("AnimSequenceService.set_sync_marker_time_by_name");
	UAnimSequence* AnimSeq = LoadAnimSequence(AnimPath);
	if (!AnimSeq)
	{
		return false;
	}

	// Find the marker by name and current time
	int32 FoundIndex = INDEX_NONE;
	for (int32 i = 0; i < AnimSeq->AuthoredSyncMarkers.Num(); ++i)
	{
		const FAnimSyncMarker& Marker = AnimSeq->AuthoredSyncMarkers[i];
		if (Marker.MarkerName.ToString().Equals(MarkerName) && FMath::IsNearlyEqual(Marker.Time, CurrentTime, 0.001f))
		{
			FoundIndex = i;
			break;
		}
	}

	if (FoundIndex == INDEX_NONE)
	{
		UE_LOG(LogTemp, Warning, TEXT("UAnimSequenceService::SetSyncMarkerTimeByName: Marker not found: %s at %f"), *MarkerName, CurrentTime);
		return false;
	}

	AnimSeq->Modify();
	AnimSeq->AuthoredSyncMarkers[FoundIndex].Time = NewTime;

	// Re-sort markers
	AnimSeq->AuthoredSyncMarkers.Sort([](const FAnimSyncMarker& A, const FAnimSyncMarker& B)
	{
		return A.Time < B.Time;
	});

	AnimSeq->MarkPackageDirty();
	return true;
}

// ============================================================================
// COMPRESSION
// ============================================================================

bool UAnimSequenceService::GetCompressionInfo(
	const FString& AnimPath,
	FAnimCompressionInfo& OutInfo)
{
	UAnimSequence* AnimSeq = LoadAnimSequence(AnimPath);
	if (!AnimSeq)
	{
		return false;
	}

	OutInfo.RawSize = AnimSeq->GetApproxRawSize();
	OutInfo.CompressedSize = AnimSeq->GetApproxCompressedSize();

	if (OutInfo.RawSize > 0)
	{
		OutInfo.CompressionRatio = static_cast<float>(OutInfo.CompressedSize) / static_cast<float>(OutInfo.RawSize);
	}

	// Get compression scheme name from settings if available
	if (AnimSeq->BoneCompressionSettings)
	{
		OutInfo.CompressionScheme = AnimSeq->BoneCompressionSettings->GetName();
	}

	return true;
}

bool UAnimSequenceService::CompressAnimation(const FString& AnimPath)
{
	VIBEUE_REFUSE_ASSET_WRITE_DURING_PIE("AnimSequenceService.compress_animation");
	UAnimSequence* AnimSeq = LoadAnimSequence(AnimPath);
	if (!AnimSeq)
	{
		return false;
	}

	AnimSeq->Modify();
	// Request recompression through PostEditChange which triggers compression
	AnimSeq->PostEditChange();
	AnimSeq->MarkPackageDirty();

	return true;
}

// ============================================================================
// IMPORT/EXPORT
// ============================================================================

FString UAnimSequenceService::ExportAnimationToJson(const FString& AnimPath)
{
	UAnimSequence* AnimSeq = LoadAnimSequence(AnimPath);
	if (!AnimSeq)
	{
		return TEXT("{}");
	}

	TSharedPtr<FJsonObject> RootObject = MakeShareable(new FJsonObject());

	// Basic info
	RootObject->SetStringField(TEXT("name"), AnimSeq->GetName());
	RootObject->SetStringField(TEXT("path"), AnimSeq->GetPathName());
	RootObject->SetNumberField(TEXT("duration"), AnimSeq->GetPlayLength());
	RootObject->SetNumberField(TEXT("frameRate"), AnimSeq->GetSamplingFrameRate().AsDecimal());
	RootObject->SetNumberField(TEXT("frameCount"), AnimSeq->GetNumberOfSampledKeys());

	if (USkeleton* Skeleton = AnimSeq->GetSkeleton())
	{
		RootObject->SetStringField(TEXT("skeleton"), Skeleton->GetPathName());
	}

	// Animated bones list
	TArray<TSharedPtr<FJsonValue>> BoneNamesArray;
	TArray<FString> AnimatedBones = GetAnimatedBones(AnimPath);
	for (const FString& BoneName : AnimatedBones)
	{
		BoneNamesArray.Add(MakeShareable(new FJsonValueString(BoneName)));
	}
	RootObject->SetArrayField(TEXT("animatedBones"), BoneNamesArray);

	// Curves info
	TArray<TSharedPtr<FJsonValue>> CurvesArray;
	TArray<FAnimCurveInfo> Curves = ListCurves(AnimPath);
	for (const FAnimCurveInfo& Curve : Curves)
	{
		TSharedPtr<FJsonObject> CurveObj = MakeShareable(new FJsonObject());
		CurveObj->SetStringField(TEXT("name"), Curve.CurveName);
		CurveObj->SetStringField(TEXT("type"), Curve.CurveType);
		CurveObj->SetNumberField(TEXT("keyCount"), Curve.KeyCount);
		CurvesArray.Add(MakeShareable(new FJsonValueObject(CurveObj)));
	}
	RootObject->SetArrayField(TEXT("curves"), CurvesArray);

	// Notifies info
	TArray<TSharedPtr<FJsonValue>> NotifiesArray;
	TArray<FAnimNotifyInfo> Notifies = ListNotifies(AnimPath);
	for (const FAnimNotifyInfo& Notify : Notifies)
	{
		TSharedPtr<FJsonObject> NotifyObj = MakeShareable(new FJsonObject());
		NotifyObj->SetStringField(TEXT("name"), Notify.NotifyName);
		NotifyObj->SetStringField(TEXT("class"), Notify.NotifyClass);
		NotifyObj->SetNumberField(TEXT("time"), Notify.TriggerTime);
		NotifyObj->SetNumberField(TEXT("duration"), Notify.Duration);
		NotifyObj->SetBoolField(TEXT("isState"), Notify.bIsState);
		NotifiesArray.Add(MakeShareable(new FJsonValueObject(NotifyObj)));
	}
	RootObject->SetArrayField(TEXT("notifies"), NotifiesArray);

	// Convert to string
	FString OutputString;
	TSharedRef<TJsonWriter<>> Writer = TJsonWriterFactory<>::Create(&OutputString);
	FJsonSerializer::Serialize(RootObject.ToSharedRef(), Writer);

	return OutputString;
}

TArray<FString> UAnimSequenceService::GetSourceFiles(const FString& AnimPath)
{
	TArray<FString> Results;

	UAnimSequence* AnimSeq = LoadAnimSequence(AnimPath);
	if (!AnimSeq)
	{
		return Results;
	}

	// Get import data
	if (UAssetImportData* ImportData = AnimSeq->AssetImportData)
	{
		ImportData->ExtractFilenames(Results);
	}

	return Results;
}

// ============================================================================
// EDITOR NAVIGATION
// ============================================================================

bool UAnimSequenceService::SetPreviewTime(const FString& AnimPath, float Time)
{
	// Note: This would require access to the animation editor's viewport
	// Currently just validates the path and time
	UAnimSequence* AnimSeq = LoadAnimSequence(AnimPath);
	if (!AnimSeq)
	{
		return false;
	}

	if (Time < 0.0f || Time > AnimSeq->GetPlayLength())
	{
		UE_LOG(LogTemp, Warning, TEXT("UAnimSequenceService::SetPreviewTime: Time out of range: %f"), Time);
		return false;
	}

	FString Error;
	UAnimPreviewInstance* Preview = VibeUE::AnimPreview::FindPreviewInstance(AnimSeq, /*bOpenEditor=*/true, Error);
	if (!Preview)
	{
		UE_LOG(LogTemp, Warning, TEXT("UAnimSequenceService::SetPreviewTime: %s"), *Error);
		return false;
	}

	// Pause first so the pose stays at Time: a scrub, like dragging the editor's timeline.
	Preview->SetPlaying(false);
	Preview->SetPosition(Time, /*bFireNotifies=*/false);
	return true;
}

bool UAnimSequenceService::PlayPreview(const FString& AnimPath, bool bLoop)
{
	UAnimSequence* AnimSeq = LoadAnimSequence(AnimPath);
	if (!AnimSeq)
	{
		return false;
	}

	FString Error;
	UAnimPreviewInstance* Preview = VibeUE::AnimPreview::FindPreviewInstance(AnimSeq, /*bOpenEditor=*/true, Error);
	if (!Preview)
	{
		UE_LOG(LogTemp, Warning, TEXT("UAnimSequenceService::PlayPreview: %s"), *Error);
		return false;
	}

	Preview->SetLooping(bLoop);
	// A non-looping preview parked at its end would stop again on the next tick: start it over instead.
	if (!bLoop && Preview->GetCurrentTime() >= Preview->GetLength())
	{
		Preview->SetPosition(0.0f, /*bFireNotifies=*/false);
	}
	Preview->SetPlaying(true);
	return true;
}

bool UAnimSequenceService::StopPreview(const FString& AnimPath)
{
	UAnimSequence* AnimSeq = LoadAnimSequence(AnimPath);
	if (!AnimSeq)
	{
		return false;
	}

	// Stopping never opens an editor: with none showing the asset, nothing is playing it.
	FString Error;
	UAnimPreviewInstance* Preview = VibeUE::AnimPreview::FindPreviewInstance(AnimSeq, /*bOpenEditor=*/false, Error);
	if (!Preview)
	{
		UE_LOG(LogTemp, Log, TEXT("UAnimSequenceService::StopPreview: %s, so no preview of it is playing"), *Error);
		return true;
	}

	Preview->SetPlaying(false);
	return true;
}

// ============================================================================
// PREVIEW EDITING
// ============================================================================

// Static storage for preview state
struct FPreviewEditState
{
	TArray<FBoneDelta> PendingDeltas;
	int32 PreviewFrame = 0;
	FString Space;
	bool bIsActive = false;
};

static TMap<FString, FPreviewEditState> ActivePreviews;

// Learned/manual ranges describe absolute local rotations, not edit deltas.
// Match BakePreviewToKeyframes' Current * Delta order, then convert a clamped
// absolute target back to a delta before storing it in the preview.
static void ValidateAnimPreviewDelta(UAnimSequence* AnimSeq, const FString& BoneName,
	const FRotator& Delta, const FString& Space, int32 PreviewFrame, bool bLearned,
	FBoneValidationResult& OutValidation, FRotator& OutEffectiveDelta)
{
	const bool bLocal = Space.Equals(TEXT("local"), ESearchCase::IgnoreCase);
	FQuat CurrentRotation = FQuat::Identity;
	if (bLocal)
	{
		const int32 BoneIndex = AnimSeq->GetSkeleton()->GetReferenceSkeleton().FindBoneIndex(FName(*BoneName));
		const int32 Frame = FMath::Clamp(PreviewFrame, 0, FMath::Max(0, AnimSeq->GetNumberOfSampledKeys() - 1));
		const double Time = static_cast<double>(Frame) / AnimSeq->GetSamplingFrameRate().AsDecimal();
		FTransform CurrentTransform;
		FAnimExtractContext Context(Time);
		VibeAnimSeqBoneTransformOrRefPose(AnimSeq, CurrentTransform, FSkeletonPoseBoneIndex(BoneIndex), Context);
		CurrentRotation = CurrentTransform.GetRotation();
	}
	const FRotator Target = bLocal ? (CurrentRotation * Delta.Quaternion()).Rotator() : Delta;
	USkeletonService::ValidateBoneRotation(AnimSeq->GetSkeleton()->GetPathName(),
		BoneName, Target, bLearned, OutValidation);
	// Stored float keys and JSON Euler round-trips can straddle a learned limit
	// by a few ten-thousandths of a degree. Do not turn that into a real clamp.
	if (!OutValidation.bIsValid && OutValidation.ClampedRotation.Equals(Target, 0.001f))
	{
		OutValidation.bIsValid = true;
		OutValidation.ClampedRotation = Target;
	}
	OutEffectiveDelta = Delta;
	if (!OutValidation.bIsValid)
	{
		OutEffectiveDelta = bLocal
			? (CurrentRotation.Inverse() * OutValidation.ClampedRotation.Quaternion()).Rotator()
			: OutValidation.ClampedRotation;
	}
}

bool UAnimSequenceService::PreviewBoneRotation(
	const FString& AnimPath,
	const FString& BoneName,
	const FRotator& RotationDelta,
	const FString& Space,
	int32 PreviewFrame,
	FAnimationEditResult& OutResult)
{
	OutResult.bSuccess = false;
	OutResult.bWasClamped = false;

	// Note: failure paths return true (with bSuccess=false + ErrorMessage) so the Python
	// binding always yields an AnimationEditResult struct, never None. (issue #447)
	UAnimSequence* AnimSeq = LoadAnimSequence(AnimPath);
	if (!AnimSeq)
	{
		OutResult.ErrorMessage = TEXT("Failed to load animation");
		return true;
	}

	USkeleton* Skeleton = AnimSeq->GetSkeleton();
	if (!Skeleton)
	{
		OutResult.ErrorMessage = TEXT("Animation has no skeleton");
		return true;
	}

	// Verify bone exists
	const FReferenceSkeleton& RefSkeleton = Skeleton->GetReferenceSkeleton();
	int32 BoneIndex = RefSkeleton.FindBoneIndex(FName(*BoneName));
	if (BoneIndex == INDEX_NONE)
	{
		OutResult.ErrorMessage = FString::Printf(TEXT("Bone not found: %s"), *BoneName);
		return true;
	}

	// Validate rotation against constraints — enforce MANUAL constraints first (set via
	// set_bone_constraints), falling back to learned constraints when manual didn't clamp. (#447)
	FBoneValidationResult ValidationResult;
	FRotator EffectiveRotation = RotationDelta;
	ValidateAnimPreviewDelta(AnimSeq, BoneName, RotationDelta, Space, PreviewFrame,
		false, ValidationResult, EffectiveRotation);
	if (ValidationResult.bIsValid)
	{
		ValidateAnimPreviewDelta(AnimSeq, BoneName, RotationDelta, Space, PreviewFrame,
			true, ValidationResult, EffectiveRotation);
	}

	if (!ValidationResult.bIsValid)
	{
		OutResult.bWasClamped = true;
		OutResult.Messages.Add(ValidationResult.Message);
	}

	// Add to preview state
	FPreviewEditState& PreviewState = ActivePreviews.FindOrAdd(AnimPath);
	PreviewState.bIsActive = true;
	PreviewState.PreviewFrame = PreviewFrame;
	PreviewState.Space = Space;

	// Check if this bone already has a pending edit
	bool bFound = false;
	for (FBoneDelta& Delta : PreviewState.PendingDeltas)
	{
		if (Delta.BoneName.Equals(BoneName, ESearchCase::IgnoreCase))
		{
			Delta.RotationDelta = EffectiveRotation;
			bFound = true;
			break;
		}
	}

	if (!bFound)
	{
		FBoneDelta NewDelta;
		NewDelta.BoneName = BoneName;
		NewDelta.RotationDelta = EffectiveRotation;
		PreviewState.PendingDeltas.Add(NewDelta);
	}

	OutResult.bSuccess = true;
	OutResult.ModifiedBones.Add(BoneName);
	OutResult.StartFrame = PreviewFrame;
	OutResult.EndFrame = PreviewFrame;

	return true;
}

bool UAnimSequenceService::PreviewPoseDelta(
	const FString& AnimPath,
	const TArray<FBoneDelta>& BoneDeltas,
	const FString& Space,
	int32 PreviewFrame,
	FAnimationEditResult& OutResult)
{
	OutResult.bSuccess = false;
	OutResult.bWasClamped = false;

	// Note: failure paths return true (with bSuccess=false + ErrorMessage) so the Python
	// binding always yields an AnimationEditResult struct, never None. (issue #447)
	UAnimSequence* AnimSeq = LoadAnimSequence(AnimPath);
	if (!AnimSeq)
	{
		OutResult.ErrorMessage = TEXT("Failed to load animation");
		return true;
	}

	USkeleton* Skeleton = AnimSeq->GetSkeleton();
	if (!Skeleton)
	{
		OutResult.ErrorMessage = TEXT("Animation has no skeleton");
		return true;
	}

	const FReferenceSkeleton& RefSkeleton = Skeleton->GetReferenceSkeleton();

	// First pass: validate all bones exist
	for (const FBoneDelta& Delta : BoneDeltas)
	{
		int32 BoneIndex = RefSkeleton.FindBoneIndex(FName(*Delta.BoneName));
		if (BoneIndex == INDEX_NONE)
		{
			OutResult.ErrorMessage = FString::Printf(TEXT("Bone not found: %s"), *Delta.BoneName);
			return true;
		}
	}

	// Second pass: validate all rotations and collect effective values
	TArray<FBoneDelta> EffectiveDeltas;
	for (const FBoneDelta& Delta : BoneDeltas)
	{
		// Enforce MANUAL constraints first (set via set_bone_constraints); fall back to
		// learned constraints when the manual profile didn't clamp. (issue #447)
		FBoneValidationResult ValidationResult;
		FBoneDelta EffectiveDelta = Delta;
		ValidateAnimPreviewDelta(AnimSeq, Delta.BoneName, Delta.RotationDelta, Space,
			PreviewFrame, false, ValidationResult, EffectiveDelta.RotationDelta);
		if (ValidationResult.bIsValid)
		{
			ValidateAnimPreviewDelta(AnimSeq, Delta.BoneName, Delta.RotationDelta, Space,
				PreviewFrame, true, ValidationResult, EffectiveDelta.RotationDelta);
		}

		if (!ValidationResult.bIsValid)
		{
			OutResult.bWasClamped = true;
			OutResult.Messages.Add(ValidationResult.Message);
		}

		EffectiveDeltas.Add(EffectiveDelta);
		OutResult.ModifiedBones.Add(Delta.BoneName);
	}

	// Apply to preview state (atomic)
	FPreviewEditState& PreviewState = ActivePreviews.FindOrAdd(AnimPath);
	PreviewState.bIsActive = true;
	PreviewState.PreviewFrame = PreviewFrame;
	PreviewState.Space = Space;
	PreviewState.PendingDeltas = EffectiveDeltas;

	OutResult.bSuccess = true;
	OutResult.StartFrame = PreviewFrame;
	OutResult.EndFrame = PreviewFrame;

	return true;
}

bool UAnimSequenceService::CancelPreview(const FString& AnimPath)
{
	if (ActivePreviews.Contains(AnimPath))
	{
		ActivePreviews.Remove(AnimPath);
		return true;
	}
	return false;
}

bool UAnimSequenceService::GetPreviewState(const FString& AnimPath, FAnimationPreviewState& OutState)
{
	OutState.AnimPath = AnimPath;

	if (ActivePreviews.Contains(AnimPath))
	{
		const FPreviewEditState& PreviewState = ActivePreviews[AnimPath];
		OutState.bIsActive = PreviewState.bIsActive;
		OutState.PendingEditCount = PreviewState.PendingDeltas.Num();
		OutState.PreviewFrame = PreviewState.PreviewFrame;

		for (const FBoneDelta& Delta : PreviewState.PendingDeltas)
		{
			OutState.PendingBones.Add(Delta.BoneName);
		}
		return true;
	}

	OutState.bIsActive = false;
	OutState.PendingEditCount = 0;
	return true;
}

bool UAnimSequenceService::ValidatePose(
	const FString& AnimPath,
	bool bUseLearnedConstraints,
	FPoseValidationResult& OutResult)
{
	OutResult.bIsValid = true;
	OutResult.PassedCount = 0;
	OutResult.FailedCount = 0;

	if (!ActivePreviews.Contains(AnimPath))
	{
		// No preview active - nothing to validate
		return true;
	}

	UAnimSequence* AnimSeq = LoadAnimSequence(AnimPath);
	if (!AnimSeq)
	{
		return false;
	}

	USkeleton* Skeleton = AnimSeq->GetSkeleton();
	if (!Skeleton)
	{
		return false;
	}

	const FPreviewEditState& PreviewState = ActivePreviews[AnimPath];

	for (const FBoneDelta& Delta : PreviewState.PendingDeltas)
	{
		FBoneValidationResult BoneResult;
		FRotator EffectiveDelta;
		ValidateAnimPreviewDelta(AnimSeq, Delta.BoneName, Delta.RotationDelta,
			PreviewState.Space, PreviewState.PreviewFrame, bUseLearnedConstraints, BoneResult, EffectiveDelta);

		if (BoneResult.bIsValid)
		{
			OutResult.PassedCount++;
		}
		else
		{
			OutResult.FailedCount++;
			OutResult.bIsValid = false;
			OutResult.ViolatingBones.Add(Delta.BoneName);
			OutResult.ViolationMessages.Add(BoneResult.Message);
			OutResult.Suggestions.Add(FString::Printf(TEXT("Use clamped value: %s"), *BoneResult.ClampedRotation.ToString()));
		}
	}

	return true;
}

bool UAnimSequenceService::BakePreviewToKeyframes(
	const FString& AnimPath,
	int32 StartFrame,
	int32 EndFrame,
	const FString& InterpMode,
	FAnimationEditResult& OutResult)
{
	VIBEUE_REFUSE_ASSET_WRITE_DURING_PIE("AnimSequenceService.bake_preview_to_keyframes");
	OutResult.bSuccess = false;

	if (!ActivePreviews.Contains(AnimPath))
	{
		OutResult.ErrorMessage = TEXT("No preview active for this animation");
		return false;
	}

	UAnimSequence* AnimSeq = LoadAnimSequence(AnimPath);
	if (!AnimSeq)
	{
		OutResult.ErrorMessage = TEXT("Failed to load animation");
		return false;
	}

	const FPreviewEditState& PreviewState = ActivePreviews[AnimPath];
	IAnimationDataController& Controller = AnimSeq->GetController();
	const IAnimationDataModel* DataModel = AnimSeq->GetDataModel();

	// Resolve frame range
	int32 TotalFrames = AnimSeq->GetNumberOfSampledKeys();
	int32 ActualStartFrame = FMath::Max(0, StartFrame);
	int32 ActualEndFrame = EndFrame < 0 ? TotalFrames - 1 : FMath::Min(EndFrame, TotalFrames - 1);

	// Open bracket for batch editing
	Controller.OpenBracket(NSLOCTEXT("AnimSequenceService", "BakePreview", "Bake Preview Edits"));

	USkeleton* Skeleton = AnimSeq->GetSkeleton();
	const FReferenceSkeleton& RefSkeleton = Skeleton->GetReferenceSkeleton();
	float FrameRate = AnimSeq->GetSamplingFrameRate().AsDecimal();

	for (const FBoneDelta& Delta : PreviewState.PendingDeltas)
	{
		int32 BoneIndex = RefSkeleton.FindBoneIndex(FName(*Delta.BoneName));
		if (BoneIndex == INDEX_NONE) continue;

		FName BoneName = FName(*Delta.BoneName);
		
		// Build full key arrays for this bone
		TArray<FVector3f> PositionalKeys;
		TArray<FQuat4f> RotationalKeys;
		TArray<FVector3f> ScalingKeys;
		PositionalKeys.SetNum(TotalFrames);
		RotationalKeys.SetNum(TotalFrames);
		ScalingKeys.SetNum(TotalFrames);

		FQuat DeltaQuat = Delta.RotationDelta.Quaternion();

		for (int32 Frame = 0; Frame < TotalFrames; Frame++)
		{
			float Time = (float)Frame / FrameRate;

			// Get current transform
			FTransform CurrentTransform;
			FSkeletonPoseBoneIndex SkeletonBoneIdx(BoneIndex);
			FAnimExtractContext FrameExtractionContext(static_cast<double>(Time));
			VibeAnimSeqBoneTransformOrRefPose(AnimSeq, CurrentTransform, SkeletonBoneIdx, FrameExtractionContext);

			// Apply delta only within the specified range
			if (Frame >= ActualStartFrame && Frame <= ActualEndFrame)
			{
				FQuat NewRotation = CurrentTransform.GetRotation() * DeltaQuat;
				CurrentTransform.SetRotation(NewRotation);
			}

			PositionalKeys[Frame] = FVector3f(CurrentTransform.GetTranslation());
			RotationalKeys[Frame] = FQuat4f(CurrentTransform.GetRotation());
			ScalingKeys[Frame] = FVector3f(CurrentTransform.GetScale3D());
		}

		// Ensure bone track exists
		Controller.AddBoneCurve(BoneName, false);
		
		// Set all keys at once
		Controller.SetBoneTrackKeys(BoneName, PositionalKeys, RotationalKeys, ScalingKeys, false);

		OutResult.ModifiedBones.Add(Delta.BoneName);
	}

	Controller.CloseBracket();

	// Clear preview state
	ActivePreviews.Remove(AnimPath);

	OutResult.bSuccess = true;
	OutResult.StartFrame = ActualStartFrame;
	OutResult.EndFrame = ActualEndFrame;

	// Mark dirty and save
	AnimSeq->MarkPackageDirty();

	return true;
}

bool UAnimSequenceService::ApplyBoneRotation(
	const FString& AnimPath,
	const FString& BoneName,
	const FRotator& Rotation,
	const FString& Space,
	int32 StartFrame,
	int32 EndFrame,
	bool bIsDelta,
	FAnimationEditResult& OutResult)
{
	VIBEUE_REFUSE_ASSET_WRITE_DURING_PIE("AnimSequenceService.apply_bone_rotation");
	OutResult.bSuccess = false;

	UAnimSequence* AnimSeq = LoadAnimSequence(AnimPath);
	if (!AnimSeq)
	{
		OutResult.ErrorMessage = TEXT("Failed to load animation");
		return false;
	}

	USkeleton* Skeleton = AnimSeq->GetSkeleton();
	if (!Skeleton)
	{
		OutResult.ErrorMessage = TEXT("Animation has no skeleton");
		return false;
	}

	const FReferenceSkeleton& RefSkeleton = Skeleton->GetReferenceSkeleton();
	int32 BoneIndex = RefSkeleton.FindBoneIndex(FName(*BoneName));
	if (BoneIndex == INDEX_NONE)
	{
		OutResult.ErrorMessage = FString::Printf(TEXT("Bone not found: %s"), *BoneName);
		return false;
	}

	IAnimationDataController& Controller = AnimSeq->GetController();

	int32 TotalFrames = AnimSeq->GetNumberOfSampledKeys();
	int32 ActualStartFrame = FMath::Max(0, StartFrame);
	int32 ActualEndFrame = EndFrame < 0 ? TotalFrames - 1 : FMath::Min(EndFrame, TotalFrames - 1);
	float FrameRate = AnimSeq->GetSamplingFrameRate().AsDecimal();

	Controller.OpenBracket(NSLOCTEXT("AnimSequenceService", "ApplyRotation", "Apply Bone Rotation"));

	FName BoneNameFName = FName(*BoneName);
	FQuat RotationQuat = Rotation.Quaternion();

	// Raw evaluation returns IDENTITY for a bone without a track (see SampleBoneLocal), so a bone
	// that has none starts from its reference pose instead.
	const IAnimationDataModel* DataModel = AnimSeq->GetDataModel();
	const bool bHasTrack = DataModel && DataModel->IsValidBoneTrackName(BoneNameFName);

	// Build full key arrays for this bone
	TArray<FVector3f> PositionalKeys;
	TArray<FQuat4f> RotationalKeys;
	TArray<FVector3f> ScalingKeys;
	PositionalKeys.SetNum(TotalFrames);
	RotationalKeys.SetNum(TotalFrames);
	ScalingKeys.SetNum(TotalFrames);

	for (int32 Frame = 0; Frame < TotalFrames; Frame++)
	{
		float Time = (float)Frame / FrameRate;

		FTransform CurrentTransform = RefSkeleton.GetRefBonePose()[BoneIndex];
		if (bHasTrack)
		{
			FSkeletonPoseBoneIndex SkeletonBoneIdx(BoneIndex);
			FAnimExtractContext RotationExtractionContext(static_cast<double>(Time));
			AnimSeq->GetBoneTransform(CurrentTransform, SkeletonBoneIdx, RotationExtractionContext, true);
		}

		// Apply rotation only within the specified range
		if (Frame >= ActualStartFrame && Frame <= ActualEndFrame)
		{
			FQuat NewRotation;
			if (bIsDelta)
			{
				NewRotation = CurrentTransform.GetRotation() * RotationQuat;
			}
			else
			{
				NewRotation = RotationQuat;
			}
			CurrentTransform.SetRotation(NewRotation);
		}

		PositionalKeys[Frame] = FVector3f(CurrentTransform.GetTranslation());
		RotationalKeys[Frame] = FQuat4f(CurrentTransform.GetRotation());
		ScalingKeys[Frame] = FVector3f(CurrentTransform.GetScale3D());
	}

	// Ensure bone track exists and set all keys
	Controller.AddBoneCurve(BoneNameFName, false);
	Controller.SetBoneTrackKeys(BoneNameFName, PositionalKeys, RotationalKeys, ScalingKeys, false);

	Controller.CloseBracket();

	OutResult.bSuccess = true;
	OutResult.ModifiedBones.Add(BoneName);
	OutResult.StartFrame = ActualStartFrame;
	OutResult.EndFrame = ActualEndFrame;

	AnimSeq->MarkPackageDirty();

	return true;
}

// ============================================================================
// POSE UTILITIES
// ============================================================================

bool UAnimSequenceService::CopyPose(
	const FString& SrcAnimPath,
	int32 SrcFrame,
	const FString& DstAnimPath,
	int32 DstFrame,
	const TArray<FString>& BoneFilter,
	FAnimationEditResult& OutResult)
{
	VIBEUE_REFUSE_ASSET_WRITE_DURING_PIE("AnimSequenceService.copy_pose");
	OutResult.bSuccess = false;

	UAnimSequence* SrcAnim = LoadAnimSequence(SrcAnimPath);
	UAnimSequence* DstAnim = LoadAnimSequence(DstAnimPath);

	if (!SrcAnim || !DstAnim)
	{
		OutResult.ErrorMessage = TEXT("Failed to load source or destination animation");
		return false;
	}

	USkeleton* SrcSkeleton = SrcAnim->GetSkeleton();
	USkeleton* DstSkeleton = DstAnim->GetSkeleton();

	if (!SrcSkeleton || !DstSkeleton)
	{
		OutResult.ErrorMessage = TEXT("Source or destination animation has no skeleton");
		return false;
	}

	const FReferenceSkeleton& SrcRefSkeleton = SrcSkeleton->GetReferenceSkeleton();
	const FReferenceSkeleton& DstRefSkeleton = DstSkeleton->GetReferenceSkeleton();

	float SrcTime = (float)SrcFrame / SrcAnim->GetSamplingFrameRate().AsDecimal();
	float DstFrameRate = DstAnim->GetSamplingFrameRate().AsDecimal();
	int32 DstTotalFrames = DstAnim->GetNumberOfSampledKeys();

	IAnimationDataController& DstController = DstAnim->GetController();

	DstController.OpenBracket(NSLOCTEXT("AnimSequenceService", "CopyPose", "Copy Pose"));

	int32 BoneCount = SrcRefSkeleton.GetNum();
	for (int32 i = 0; i < BoneCount; i++)
	{
		FString BoneName = SrcRefSkeleton.GetBoneName(i).ToString();

		// Apply filter if provided
		if (BoneFilter.Num() > 0 && !BoneFilter.Contains(BoneName))
		{
			continue;
		}

		// Check if bone exists in destination
		int32 DstBoneIndex = DstRefSkeleton.FindBoneIndex(FName(*BoneName));
		if (DstBoneIndex == INDEX_NONE)
		{
			continue;
		}

		// Get source transform
		FTransform SrcTransform;
		FSkeletonPoseBoneIndex SrcSkeletonBoneIdx(i);
		FAnimExtractContext SrcExtractionContext(static_cast<double>(SrcTime));
		VibeAnimSeqBoneTransformOrRefPose(SrcAnim, SrcTransform, SrcSkeletonBoneIdx, SrcExtractionContext);

		// Build full key arrays for destination
		TArray<FVector3f> PositionalKeys;
		TArray<FQuat4f> RotationalKeys;
		TArray<FVector3f> ScalingKeys;
		PositionalKeys.SetNum(DstTotalFrames);
		RotationalKeys.SetNum(DstTotalFrames);
		ScalingKeys.SetNum(DstTotalFrames);

		// Get existing transforms for all frames
		for (int32 Frame = 0; Frame < DstTotalFrames; Frame++)
		{
			float Time = (float)Frame / DstFrameRate;
			FTransform CurrentTransform;
			FSkeletonPoseBoneIndex DstSkeletonBoneIdx(DstBoneIndex);
			FAnimExtractContext DstExtractionContext(static_cast<double>(Time));
			VibeAnimSeqBoneTransformOrRefPose(DstAnim, CurrentTransform, DstSkeletonBoneIdx, DstExtractionContext);

			// Override only the target frame with source pose
			if (Frame == DstFrame)
			{
				PositionalKeys[Frame] = FVector3f(SrcTransform.GetTranslation());
				RotationalKeys[Frame] = FQuat4f(SrcTransform.GetRotation());
				ScalingKeys[Frame] = FVector3f(SrcTransform.GetScale3D());
			}
			else
			{
				PositionalKeys[Frame] = FVector3f(CurrentTransform.GetTranslation());
				RotationalKeys[Frame] = FQuat4f(CurrentTransform.GetRotation());
				ScalingKeys[Frame] = FVector3f(CurrentTransform.GetScale3D());
			}
		}

		FName BoneNameFName = FName(*BoneName);
		DstController.AddBoneCurve(BoneNameFName, false);
		DstController.SetBoneTrackKeys(BoneNameFName, PositionalKeys, RotationalKeys, ScalingKeys, false);

		OutResult.ModifiedBones.Add(BoneName);
	}

	DstController.CloseBracket();

	OutResult.bSuccess = true;
	OutResult.StartFrame = DstFrame;
	OutResult.EndFrame = DstFrame;

	DstAnim->MarkPackageDirty();

	return true;
}

bool UAnimSequenceService::MirrorPose(
	const FString& AnimPath,
	int32 Frame,
	const FString& MirrorAxis,
	FAnimationEditResult& OutResult)
{
	VIBEUE_REFUSE_ASSET_WRITE_DURING_PIE("AnimSequenceService.mirror_pose");
	OutResult.bSuccess = false;

	UAnimSequence* AnimSeq = LoadAnimSequence(AnimPath);
	if (!AnimSeq)
	{
		OutResult.ErrorMessage = TEXT("Failed to load animation");
		return false;
	}

	USkeleton* Skeleton = AnimSeq->GetSkeleton();
	if (!Skeleton)
	{
		OutResult.ErrorMessage = TEXT("Animation has no skeleton");
		return false;
	}

	const FReferenceSkeleton& RefSkeleton = Skeleton->GetReferenceSkeleton();
	float FrameRate = AnimSeq->GetSamplingFrameRate().AsDecimal();
	float Time = (float)Frame / FrameRate;
	int32 TotalFrames = AnimSeq->GetNumberOfSampledKeys();

	// Build mapping of left/right bone pairs
	TMap<FString, FString> BonePairs;
	int32 BoneCount = RefSkeleton.GetNum();
	
	for (int32 i = 0; i < BoneCount; i++)
	{
		FString BoneName = RefSkeleton.GetBoneName(i).ToString();
		FString LowerName = BoneName.ToLower();
		
		FString MirroredName;
		if (LowerName.EndsWith(TEXT("_l")))
		{
			MirroredName = BoneName.Left(BoneName.Len() - 2) + TEXT("_r");
		}
		else if (LowerName.EndsWith(TEXT("_r")))
		{
			MirroredName = BoneName.Left(BoneName.Len() - 2) + TEXT("_l");
		}
		else if (LowerName.Contains(TEXT("left")))
		{
			MirroredName = BoneName.Replace(TEXT("left"), TEXT("right"), ESearchCase::IgnoreCase);
		}
		else if (LowerName.Contains(TEXT("right")))
		{
			MirroredName = BoneName.Replace(TEXT("right"), TEXT("left"), ESearchCase::IgnoreCase);
		}

		if (!MirroredName.IsEmpty())
		{
			// Verify mirrored bone exists
			if (RefSkeleton.FindBoneIndex(FName(*MirroredName)) != INDEX_NONE)
			{
				BonePairs.Add(BoneName, MirroredName);
			}
		}
	}

	// Collect transforms before swapping
	TMap<FString, FTransform> OriginalTransforms;
	FAnimExtractContext MirrorExtractionContext(static_cast<double>(Time));
	for (int32 i = 0; i < BoneCount; i++)
	{
		FString BoneName = RefSkeleton.GetBoneName(i).ToString();
		FTransform BoneTransform;
		FSkeletonPoseBoneIndex SkeletonBoneIdx(i);
		VibeAnimSeqBoneTransformOrRefPose(AnimSeq, BoneTransform, SkeletonBoneIdx, MirrorExtractionContext);
		OriginalTransforms.Add(BoneName, BoneTransform);
	}

	IAnimationDataController& Controller = AnimSeq->GetController();
	Controller.OpenBracket(NSLOCTEXT("AnimSequenceService", "MirrorPose", "Mirror Pose"));

	// Apply mirrored transforms
	TSet<FString> ProcessedBones;
	for (const auto& Pair : BonePairs)
	{
		if (ProcessedBones.Contains(Pair.Key))
		{
			continue;
		}

		const FString& BoneA = Pair.Key;
		const FString& BoneB = Pair.Value;

		FTransform TransformA = OriginalTransforms[BoneA];
		FTransform TransformB = OriginalTransforms[BoneB];

		// Mirror the transforms (flip on mirror axis)
		if (MirrorAxis.Equals(TEXT("X"), ESearchCase::IgnoreCase))
		{
			TransformA.Mirror(EAxis::X, EAxis::X);
			TransformB.Mirror(EAxis::X, EAxis::X);
		}
		else if (MirrorAxis.Equals(TEXT("Y"), ESearchCase::IgnoreCase))
		{
			TransformA.Mirror(EAxis::Y, EAxis::Y);
			TransformB.Mirror(EAxis::Y, EAxis::Y);
		}
		else
		{
			TransformA.Mirror(EAxis::Z, EAxis::Z);
			TransformB.Mirror(EAxis::Z, EAxis::Z);
		}

		// Build full key arrays for bone A
		int32 BoneAIndex = RefSkeleton.FindBoneIndex(FName(*BoneA));
		int32 BoneBIndex = RefSkeleton.FindBoneIndex(FName(*BoneB));

		// Process Bone A - copy all existing frames, override target frame with mirrored B
		{
			TArray<FVector3f> PositionalKeys;
			TArray<FQuat4f> RotationalKeys;
			TArray<FVector3f> ScalingKeys;
			PositionalKeys.SetNum(TotalFrames);
			RotationalKeys.SetNum(TotalFrames);
			ScalingKeys.SetNum(TotalFrames);

			for (int32 F = 0; F < TotalFrames; F++)
			{
				float FrameTime = (float)F / FrameRate;
				FTransform CurrentTransform;
				FSkeletonPoseBoneIndex SkeletonBoneIdx(BoneAIndex);
				FAnimExtractContext BoneAExtractionContext(static_cast<double>(FrameTime));
				VibeAnimSeqBoneTransformOrRefPose(AnimSeq, CurrentTransform, SkeletonBoneIdx, BoneAExtractionContext);

				if (F == Frame)
				{
					// Swap: A gets mirrored B
					PositionalKeys[F] = FVector3f(TransformB.GetTranslation());
					RotationalKeys[F] = FQuat4f(TransformB.GetRotation());
					ScalingKeys[F] = FVector3f(TransformB.GetScale3D());
				}
				else
				{
					PositionalKeys[F] = FVector3f(CurrentTransform.GetTranslation());
					RotationalKeys[F] = FQuat4f(CurrentTransform.GetRotation());
					ScalingKeys[F] = FVector3f(CurrentTransform.GetScale3D());
				}
			}

			Controller.AddBoneCurve(FName(*BoneA), false);
			Controller.SetBoneTrackKeys(FName(*BoneA), PositionalKeys, RotationalKeys, ScalingKeys, false);
		}

		// Process Bone B - copy all existing frames, override target frame with mirrored A
		{
			TArray<FVector3f> PositionalKeys;
			TArray<FQuat4f> RotationalKeys;
			TArray<FVector3f> ScalingKeys;
			PositionalKeys.SetNum(TotalFrames);
			RotationalKeys.SetNum(TotalFrames);
			ScalingKeys.SetNum(TotalFrames);

			for (int32 F = 0; F < TotalFrames; F++)
			{
				float FrameTime = (float)F / FrameRate;
				FTransform CurrentTransform;
				FSkeletonPoseBoneIndex SkeletonBoneIdx(BoneBIndex);
				FAnimExtractContext BoneBExtractionContext(static_cast<double>(FrameTime));
				VibeAnimSeqBoneTransformOrRefPose(AnimSeq, CurrentTransform, SkeletonBoneIdx, BoneBExtractionContext);

				if (F == Frame)
				{
					// Swap: B gets mirrored A
					PositionalKeys[F] = FVector3f(TransformA.GetTranslation());
					RotationalKeys[F] = FQuat4f(TransformA.GetRotation());
					ScalingKeys[F] = FVector3f(TransformA.GetScale3D());
				}
				else
				{
					PositionalKeys[F] = FVector3f(CurrentTransform.GetTranslation());
					RotationalKeys[F] = FQuat4f(CurrentTransform.GetRotation());
					ScalingKeys[F] = FVector3f(CurrentTransform.GetScale3D());
				}
			}

			Controller.AddBoneCurve(FName(*BoneB), false);
			Controller.SetBoneTrackKeys(FName(*BoneB), PositionalKeys, RotationalKeys, ScalingKeys, false);
		}

		OutResult.ModifiedBones.Add(BoneA);
		OutResult.ModifiedBones.Add(BoneB);
		
		ProcessedBones.Add(BoneA);
		ProcessedBones.Add(BoneB);
	}

	Controller.CloseBracket();

	OutResult.bSuccess = true;
	OutResult.StartFrame = Frame;
	OutResult.EndFrame = Frame;

	AnimSeq->MarkPackageDirty();

	return true;
}

TArray<FBonePose> UAnimSequenceService::GetReferencePose(const FString& SkeletonPath)
{
	TArray<FBonePose> Result;

	USkeleton* Skeleton = Cast<USkeleton>(LoadAssetAnyState(SkeletonPath));
	if (!Skeleton)
	{
		return Result;
	}

	const FReferenceSkeleton& RefSkeleton = Skeleton->GetReferenceSkeleton();
	
	for (int32 i = 0; i < RefSkeleton.GetNum(); i++)
	{
		FBonePose Pose;
		Pose.BoneName = RefSkeleton.GetBoneName(i).ToString();
		Pose.BoneIndex = i;
		Pose.Transform = RefSkeleton.GetRefBonePose()[i];
		Result.Add(Pose);
	}

	return Result;
}

void UAnimSequenceService::QuatToEuler(const FQuat& Quat, FRotator& OutRotator)
{
	OutRotator = Quat.Rotator();
}

// ============================================================================
// POSE AUTHORING (component-space targets instead of raw local keys)
// ============================================================================

namespace
{
	/**
	 * Local transform of one bone at Time: its track when one exists, the reference pose
	 * otherwise. Raw evaluation returns IDENTITY (not the reference pose) for a bone
	 * without a track, which would collapse every untracked joint onto the origin.
	 */
	FTransform SampleBoneLocal(UAnimSequence* AnimSeq, int32 BoneIndex, double Time)
	{
		const FReferenceSkeleton& Ref = AnimSeq->GetSkeleton()->GetReferenceSkeleton();
		const IAnimationDataModel* Model = AnimSeq->GetDataModel();
		if (!Model || !Model->IsValidBoneTrackName(Ref.GetBoneName(BoneIndex)))
		{
			return Ref.GetRefBonePose()[BoneIndex];
		}
		FTransform T;
		FAnimExtractContext Ctx(Time);
		AnimSeq->GetBoneTransform(T, FSkeletonPoseBoneIndex(BoneIndex), Ctx, true);
		return T;
	}

	/** Local transform of every bone at Frame: the track where one exists, the reference pose otherwise. */
	void SampleLocalPose(UAnimSequence* AnimSeq, int32 Frame, TArray<FTransform>& OutLocal)
	{
		const FReferenceSkeleton& Ref = AnimSeq->GetSkeleton()->GetReferenceSkeleton();
		const double Time = static_cast<double>(Frame) / AnimSeq->GetSamplingFrameRate().AsDecimal();
		OutLocal.SetNum(Ref.GetNum());
		for (int32 i = 0; i < Ref.GetNum(); ++i)
		{
			OutLocal[i] = SampleBoneLocal(AnimSeq, i, Time);
		}
	}

	/** Compose local transforms into component space (bone order is parents-first). */
	void LocalToComponent(const FReferenceSkeleton& Ref, const TArray<FTransform>& Local, TArray<FTransform>& OutComp)
	{
		OutComp.SetNum(Local.Num());
		for (int32 i = 0; i < Local.Num(); ++i)
		{
			const int32 Parent = Ref.GetParentIndex(i);
			OutComp[i] = (Parent == INDEX_NONE) ? Local[i] : Local[i] * OutComp[Parent];
		}
	}

	/** Orthonormal basis as a quaternion: X = Forward, Z ~= Up. */
	FQuat BasisQuat(FVector Forward, FVector Up)
	{
		return FRotationMatrix::MakeFromXZ(Forward, Up).ToQuat();
	}

	/** Rotation taking the (FromDir, FromNormal) frame onto the (ToDir, ToNormal) frame. */
	FQuat RotDelta(const FVector& FromDir, const FVector& FromNormal, const FVector& ToDir, const FVector& ToNormal)
	{
		return BasisQuat(ToDir, ToNormal) * BasisQuat(FromDir, FromNormal).Inverse();
	}

	/** True when Bone is Ancestor or sits below it in the hierarchy. */
	bool IsDescendantOf(const FReferenceSkeleton& Ref, int32 Bone, int32 Ancestor)
	{
		for (int32 i = Bone; i != INDEX_NONE; i = Ref.GetParentIndex(i))
		{
			if (i == Ancestor)
			{
				return true;
			}
		}
		return false;
	}

	/** Rewrite one bone's track so that only Frame gets NewLocal; every other key keeps its sampled value. */
	void WriteLocalKey(UAnimSequence* AnimSeq, IAnimationDataController& Controller,
		int32 BoneIndex, int32 Frame, const FTransform& NewLocal)
	{
		const FReferenceSkeleton& Ref = AnimSeq->GetSkeleton()->GetReferenceSkeleton();
		const FName BoneName = Ref.GetBoneName(BoneIndex);
		const int32 NumKeys = AnimSeq->GetNumberOfSampledKeys();
		const double FrameRate = AnimSeq->GetSamplingFrameRate().AsDecimal();

		TArray<FVector3f> Pos;
		TArray<FQuat4f> Rot;
		TArray<FVector3f> Scale;
		Pos.SetNum(NumKeys);
		Rot.SetNum(NumKeys);
		Scale.SetNum(NumKeys);
		for (int32 Key = 0; Key < NumKeys; ++Key)
		{
			const FTransform T = (Key == Frame)
				? NewLocal
				: SampleBoneLocal(AnimSeq, BoneIndex, static_cast<double>(Key) / FrameRate);
			Pos[Key] = FVector3f(T.GetTranslation());
			Rot[Key] = FQuat4f(T.GetRotation().GetNormalized());
			Scale[Key] = FVector3f(T.GetScale3D());
		}
		Controller.AddBoneCurve(BoneName, false);
		Controller.SetBoneTrackKeys(BoneName, Pos, Rot, Scale, false);
	}

	/** Curl degrees per finger joint (01..03), splay for index/ring/pinky, thumb joint degrees. */
	struct FHandPoseSpec
	{
		float Curl[4][3];   // index, middle, ring, pinky
		float Splay[3];     // index, ring, pinky (about the palm normal; middle stays)
		float Thumb[3];     // thumb_01..03 (about the palm normal)
	};

	bool FindHandPoseSpec(const FString& PoseName, FHandPoseSpec& Out)
	{
		if (PoseName.Equals(TEXT("fist"), ESearchCase::IgnoreCase))
		{
			Out = { {{78, 92, 70}, {82, 96, 74}, {84, 98, 76}, {86, 100, 78}}, {0, 0, 0}, {34, 28, 22} };
		}
		else if (PoseName.Equals(TEXT("open"), ESearchCase::IgnoreCase))
		{
			Out = { {{0, 2, 1}, {1, 3, 2}, {2, 4, 2}, {3, 5, 3}}, {-7, 4, 9}, {-8, -4, -2} };
		}
		else if (PoseName.Equals(TEXT("point"), ESearchCase::IgnoreCase))
		{
			Out = { {{2, 2, 2}, {80, 95, 75}, {84, 98, 78}, {88, 100, 80}}, {0, 0, 0}, {30, 26, 20} };
		}
		else if (PoseName.Equals(TEXT("relax"), ESearchCase::IgnoreCase))
		{
			Out = { {{12, 16, 10}, {15, 19, 12}, {18, 22, 14}, {20, 24, 15}}, {0, 0, 0}, {2, 5, 3} };
		}
		else if (PoseName.Equals(TEXT("spread"), ESearchCase::IgnoreCase))
		{
			Out = { {{0, 2, 1}, {1, 3, 2}, {2, 4, 2}, {3, 5, 3}}, {-14, 8, 18}, {-12, -6, -3} };
		}
		else
		{
			return false;
		}
		return true;
	}
}

FAnimationEditResult UAnimSequenceService::SolveLimbIK(
	const FString& AnimPath,
	int32 Frame,
	const FString& RootBone,
	const FString& MidBone,
	const FString& EndBone,
	FVector TargetLocation,
	FVector PoleHint,
	FVector EndAimDirection,
	FVector EndUpDirection)
{
	FAnimationEditResult OutResult;
	OutResult.bSuccess = false;

	UAnimSequence* AnimSeq = LoadAnimSequence(AnimPath);
	if (!AnimSeq)
	{
		OutResult.ErrorMessage = FString::Printf(TEXT("Failed to load animation: %s"), *AnimPath);
		return OutResult;
	}
	USkeleton* Skeleton = AnimSeq->GetSkeleton();
	if (!Skeleton)
	{
		OutResult.ErrorMessage = TEXT("Animation has no skeleton");
		return OutResult;
	}
	const FReferenceSkeleton& Ref = Skeleton->GetReferenceSkeleton();

	const int32 RootIdx = Ref.FindBoneIndex(FName(*RootBone));
	const int32 MidIdx = Ref.FindBoneIndex(FName(*MidBone));
	const int32 EndIdx = Ref.FindBoneIndex(FName(*EndBone));
	if (RootIdx == INDEX_NONE || MidIdx == INDEX_NONE || EndIdx == INDEX_NONE)
	{
		OutResult.ErrorMessage = FString::Printf(TEXT("Bone not found: %s"),
			RootIdx == INDEX_NONE ? *RootBone : (MidIdx == INDEX_NONE ? *MidBone : *EndBone));
		return OutResult;
	}
	if (!IsDescendantOf(Ref, MidIdx, RootIdx) || !IsDescendantOf(Ref, EndIdx, MidIdx) || MidIdx == RootIdx || EndIdx == MidIdx)
	{
		OutResult.ErrorMessage = FString::Printf(
			TEXT("%s -> %s -> %s is not a descending chain in this skeleton"), *RootBone, *MidBone, *EndBone);
		return OutResult;
	}

	const int32 NumKeys = AnimSeq->GetNumberOfSampledKeys();
	if (Frame < 0 || Frame >= NumKeys)
	{
		OutResult.ErrorMessage = FString::Printf(TEXT("Frame %d out of range 0..%d"), Frame, NumKeys - 1);
		return OutResult;
	}

	TArray<FTransform> Local, Comp;
	SampleLocalPose(AnimSeq, Frame, Local);
	LocalToComponent(Ref, Local, Comp);

	const FVector S = Comp[RootIdx].GetLocation();
	const FVector E0 = Comp[MidIdx].GetLocation();
	const FVector W0 = Comp[EndIdx].GetLocation();
	const double LenA = FVector::Dist(S, E0);
	const double LenB = FVector::Dist(E0, W0);
	if (LenA < UE_KINDA_SMALL_NUMBER || LenB < UE_KINDA_SMALL_NUMBER)
	{
		OutResult.ErrorMessage = TEXT("Chain has a zero-length segment at this frame");
		return OutResult;
	}

	FVector ToTarget = TargetLocation - S;
	if (ToTarget.IsNearlyZero())
	{
		OutResult.ErrorMessage = TEXT("TargetLocation coincides with the root joint");
		return OutResult;
	}
	// Keep a hair away from full extension / full fold so the joint never locks
	const double Margin = FMath::Min(0.25, 0.05 * FMath::Min(LenA, LenB));
	const double Dist = FMath::Clamp(ToTarget.Size(), FMath::Abs(LenA - LenB) + Margin, LenA + LenB - Margin);
	const FVector U = ToTarget.GetSafeNormal();
	const FVector Target = S + U * Dist;

	// Bend plane: pole hint if given, otherwise keep the current bend direction
	FVector PoleDir = FVector::ZeroVector;
	if (!PoleHint.IsNearlyZero())
	{
		const FVector P = PoleHint - S;
		PoleDir = (P - U * FVector::DotProduct(P, U)).GetSafeNormal();
	}
	if (PoleDir.IsNearlyZero())
	{
		const FVector P = E0 - S;
		PoleDir = (P - U * FVector::DotProduct(P, U)).GetSafeNormal();
	}
	if (PoleDir.IsNearlyZero())
	{
		// Chain is straight along the target line: any perpendicular works
		PoleDir = FVector::CrossProduct(U, FVector::UpVector).GetSafeNormal();
		if (PoleDir.IsNearlyZero())
		{
			PoleDir = FVector::CrossProduct(U, FVector::RightVector).GetSafeNormal();
		}
	}

	const double CosA = FMath::Clamp((LenA * LenA + Dist * Dist - LenB * LenB) / (2.0 * LenA * Dist), -1.0, 1.0);
	const double SinA = FMath::Sqrt(FMath::Max(0.0, 1.0 - CosA * CosA));
	const FVector NewElbow = S + U * (LenA * CosA) + PoleDir * (LenA * SinA);

	FVector CurNormal = FVector::CrossProduct(E0 - S, W0 - E0).GetSafeNormal();
	if (CurNormal.IsNearlyZero())
	{
		CurNormal = FVector::CrossProduct((E0 - S).GetSafeNormal(), PoleDir).GetSafeNormal();
	}
	FVector NewNormal = FVector::CrossProduct(NewElbow - S, Target - NewElbow).GetSafeNormal();
	if (NewNormal.IsNearlyZero())
	{
		NewNormal = FVector::CrossProduct(U, PoleDir).GetSafeNormal();
	}

	const FQuat RootDelta = RotDelta(E0 - S, CurNormal, NewElbow - S, NewNormal);
	const FQuat MidDelta = RotDelta(W0 - E0, CurNormal, Target - NewElbow, NewNormal);

	const FQuat RootCompNew = RootDelta * Comp[RootIdx].GetRotation();
	const FQuat MidCompNew = MidDelta * Comp[MidIdx].GetRotation();
	FQuat EndCompNew = Comp[EndIdx].GetRotation(); // default: keep the end bone's component orientation
	if (!EndAimDirection.IsNearlyZero())
	{
		const FVector Aim = EndAimDirection.GetSafeNormal();
		const FVector Up = EndUpDirection.IsNearlyZero() ? FVector::UpVector : EndUpDirection.GetSafeNormal();
		if (FMath::Abs(FVector::DotProduct(Aim, Up)) > 0.999)
		{
			OutResult.ErrorMessage = TEXT("EndAimDirection and EndUpDirection are parallel");
			return OutResult;
		}
		EndCompNew = BasisQuat(Aim, Up);
	}

	// Convert the new component rotations to locals. Bones strictly between the chain
	// joints (twist bones) keep their local keys, so their component rotation follows
	// the delta of the joint above them.
	const int32 RootParent = Ref.GetParentIndex(RootIdx);
	const int32 MidParent = Ref.GetParentIndex(MidIdx);
	const int32 EndParent = Ref.GetParentIndex(EndIdx);
	const FQuat RootParentComp = (RootParent == INDEX_NONE) ? FQuat::Identity : Comp[RootParent].GetRotation();
	const FQuat MidParentCompNew = (MidParent == RootIdx) ? RootCompNew : RootDelta * Comp[MidParent].GetRotation();
	const FQuat EndParentCompNew = (EndParent == MidIdx) ? MidCompNew : MidDelta * Comp[EndParent].GetRotation();

	auto WithRotation = [](const FTransform& LocalT, const FQuat& NewRot)
	{
		FTransform T = LocalT;
		T.SetRotation(NewRot.GetNormalized());
		return T;
	};

	IAnimationDataController& Controller = AnimSeq->GetController();
	Controller.OpenBracket(NSLOCTEXT("AnimSequenceService", "SolveLimbIK", "Solve Limb IK"));
	WriteLocalKey(AnimSeq, Controller, RootIdx, Frame, WithRotation(Local[RootIdx], RootParentComp.Inverse() * RootCompNew));
	WriteLocalKey(AnimSeq, Controller, MidIdx, Frame, WithRotation(Local[MidIdx], MidParentCompNew.Inverse() * MidCompNew));
	WriteLocalKey(AnimSeq, Controller, EndIdx, Frame, WithRotation(Local[EndIdx], EndParentCompNew.Inverse() * EndCompNew));
	Controller.CloseBracket();
	AnimSeq->MarkPackageDirty();

	OutResult.bSuccess = true;
	OutResult.ModifiedBones = { RootBone, MidBone, EndBone };
	OutResult.StartFrame = Frame;
	OutResult.EndFrame = Frame;
	return OutResult;
}

FAnimationEditResult UAnimSequenceService::ApplyHandPose(
	const FString& AnimPath,
	int32 Frame,
	const FString& HandBone,
	const FString& PoseName,
	float Alpha)
{
	VIBEUE_REFUSE_ASSET_WRITE_DURING_PIE("AnimSequenceService.apply_hand_pose");
	FAnimationEditResult OutResult;
	OutResult.bSuccess = false;

	FHandPoseSpec Pose;
	if (!FindHandPoseSpec(PoseName, Pose))
	{
		OutResult.ErrorMessage = FString::Printf(
			TEXT("Unknown pose '%s' (use fist, open, point, relax or spread)"), *PoseName);
		return OutResult;
	}
	Alpha = FMath::Clamp(Alpha, 0.0f, 1.0f);

	UAnimSequence* AnimSeq = LoadAnimSequence(AnimPath);
	if (!AnimSeq)
	{
		OutResult.ErrorMessage = FString::Printf(TEXT("Failed to load animation: %s"), *AnimPath);
		return OutResult;
	}
	USkeleton* Skeleton = AnimSeq->GetSkeleton();
	if (!Skeleton)
	{
		OutResult.ErrorMessage = TEXT("Animation has no skeleton");
		return OutResult;
	}
	const FReferenceSkeleton& Ref = Skeleton->GetReferenceSkeleton();

	const int32 HandIdx = Ref.FindBoneIndex(FName(*HandBone));
	if (HandIdx == INDEX_NONE)
	{
		OutResult.ErrorMessage = FString::Printf(TEXT("Bone not found: %s"), *HandBone);
		return OutResult;
	}
	FString Suffix;
	if (HandBone.EndsWith(TEXT("_r"), ESearchCase::IgnoreCase))
	{
		Suffix = HandBone.Right(2);
	}
	else if (HandBone.EndsWith(TEXT("_l"), ESearchCase::IgnoreCase))
	{
		Suffix = HandBone.Right(2);
	}
	else
	{
		OutResult.ErrorMessage = FString::Printf(
			TEXT("Hand bone '%s' has no _l/_r suffix; finger bones cannot be matched"), *HandBone);
		return OutResult;
	}

	const int32 NumKeys = AnimSeq->GetNumberOfSampledKeys();
	if (Frame < 0 || Frame >= NumKeys)
	{
		OutResult.ErrorMessage = FString::Printf(TEXT("Frame %d out of range 0..%d"), Frame, NumKeys - 1);
		return OutResult;
	}

	// Finger chains by the standard naming: <family>[_metacarpal]_01.._03<suffix>
	static const TCHAR* Families[4] = { TEXT("index"), TEXT("middle"), TEXT("ring"), TEXT("pinky") };
	struct FChain { TArray<int32> Bones; TArray<float> Degrees; };
	TArray<FChain> Chains;      // one per found non-thumb family
	TArray<int32> FamilyOf;     // index into Families for each chain
	for (int32 Fam = 0; Fam < 4; ++Fam)
	{
		FChain Chain;
		const int32 Metacarpal = Ref.FindBoneIndex(FName(*(FString(Families[Fam]) + TEXT("_metacarpal") + Suffix)));
		if (Metacarpal != INDEX_NONE)
		{
			Chain.Bones.Add(Metacarpal); // keeps its reference rotation; Degrees stays shorter by one
		}
		for (int32 Joint = 1; Joint <= 3; ++Joint)
		{
			const int32 Bone = Ref.FindBoneIndex(FName(*FString::Printf(TEXT("%s_%02d%s"), Families[Fam], Joint, *Suffix)));
			if (Bone == INDEX_NONE)
			{
				break;
			}
			Chain.Bones.Add(Bone);
			Chain.Degrees.Add(Pose.Curl[Fam][Joint - 1] * Alpha);
		}
		if (Chain.Degrees.Num() >= 2) // at least the _01 and _02 joints
		{
			Chains.Add(MoveTemp(Chain));
			FamilyOf.Add(Fam);
		}
	}
	TArray<int32> ThumbBones;
	for (int32 Joint = 1; Joint <= 3; ++Joint)
	{
		const int32 Bone = Ref.FindBoneIndex(FName(*FString::Printf(TEXT("thumb_%02d%s"), Joint, *Suffix)));
		if (Bone == INDEX_NONE)
		{
			break;
		}
		ThumbBones.Add(Bone);
	}

	if (Chains.Num() < 2)
	{
		OutResult.ErrorMessage = FString::Printf(
			TEXT("No finger bones found under '%s' (expected names like index_01%s, pinky_01%s)"),
			*HandBone, *Suffix, *Suffix);
		return OutResult;
	}

	// Geometric hand basis from the REFERENCE pose: forward = wrist toward the knuckles,
	// palm normal from the knuckle plane, sign fixed by the thumb side.
	TArray<FTransform> RefLocal;
	RefLocal.Append(Ref.GetRefBonePose());
	TArray<FTransform> RefComp;
	LocalToComponent(Ref, RefLocal, RefComp);

	const FVector Wrist = RefComp[HandIdx].GetLocation();
	// First knuckle (_01 joint, after any metacarpal) of the first and last found
	// families spans the palm plane
	auto FirstKnuckle = [&](const FChain& Chain) -> FVector
	{
		const int32 Idx = Chain.Bones.Num() - Chain.Degrees.Num(); // 0 or 1
		return RefComp[Chain.Bones[Idx]].GetLocation();
	};
	const FVector FirstK = FirstKnuckle(Chains[0]);
	const FVector LastK = FirstKnuckle(Chains.Last());
	const FVector KnuckleMean = (FirstK + LastK) * 0.5;

	FVector ForwardRef = (KnuckleMean - Wrist).GetSafeNormal();
	FVector NormalRef = FVector::CrossProduct(FirstK - Wrist, LastK - Wrist).GetSafeNormal();
	if (ForwardRef.IsNearlyZero() || NormalRef.IsNearlyZero())
	{
		OutResult.ErrorMessage = TEXT("Could not derive a hand basis from the reference pose");
		return OutResult;
	}
	if (ThumbBones.Num() > 0)
	{
		const FVector ThumbP = RefComp[ThumbBones.Last()].GetLocation();
		if (FVector::DotProduct(NormalRef, ThumbP - KnuckleMean) < 0.0)
		{
			NormalRef = -NormalRef;
		}
	}
	// Positive curl folds the fingers toward the palm
	const FVector FlexAxisRef = FVector::CrossProduct(ForwardRef, NormalRef).GetSafeNormal();

	// Current frame pose; finger axes follow the hand's current orientation
	TArray<FTransform> Local, Comp;
	SampleLocalPose(AnimSeq, Frame, Local);
	LocalToComponent(Ref, Local, Comp);

	const FQuat HandCompCur = Comp[HandIdx].GetRotation();
	const FQuat Qh = HandCompCur * RefComp[HandIdx].GetRotation().Inverse();
	const FVector FlexAxis = Qh.RotateVector(FlexAxisRef);
	const FVector PalmNormal = Qh.RotateVector(NormalRef);

	// Base chain: reference finger locals re-rooted under the hand's current orientation
	// (deterministic and idempotent: the result never depends on the fingers' current keys)
	IAnimationDataController& Controller = AnimSeq->GetController();
	Controller.OpenBracket(NSLOCTEXT("AnimSequenceService", "ApplyHandPose", "Apply Hand Pose"));

	auto ApplyChain = [&](const TArray<int32>& Bones, const TArray<float>& Degrees, float SplayDeg, const FVector& SplayAxis)
	{
		FQuat ParentCompNew = HandCompCur; // chains hang off the hand
		FQuat BaseComp = HandCompCur;      // ref chain under the current hand orientation
		FQuat Delta = FQuat::Identity;     // accumulated curl
		const int32 MetacarpalCount = Bones.Num() - Degrees.Num();
		for (int32 i = 0; i < Bones.Num(); ++i)
		{
			const int32 Bone = Bones[i];
			BaseComp = BaseComp * RefLocal[Bone].GetRotation();
			const float Deg = (i < MetacarpalCount) ? 0.0f : Degrees[i - MetacarpalCount];
			if (Deg != 0.0f)
			{
				Delta = FQuat(Delta.RotateVector(FlexAxis), FMath::DegreesToRadians(Deg)) * Delta;
			}
			if (i == MetacarpalCount && SplayDeg != 0.0f) // the _01 joint
			{
				Delta = FQuat(Delta.RotateVector(SplayAxis), FMath::DegreesToRadians(SplayDeg)) * Delta;
			}
			const FQuat CompNew = Delta * BaseComp;
			FTransform NewLocal = RefLocal[Bone];
			NewLocal.SetRotation((ParentCompNew.Inverse() * CompNew).GetNormalized());
			WriteLocalKey(AnimSeq, Controller, Bone, Frame, NewLocal);
			OutResult.ModifiedBones.Add(Ref.GetBoneName(Bone).ToString());
			ParentCompNew = CompNew;
		}
	};

	for (int32 c = 0; c < Chains.Num(); ++c)
	{
		const int32 Fam = FamilyOf[c];
		float SplayDeg = 0.0f;
		if (Fam == 0) { SplayDeg = Pose.Splay[0] * Alpha; }        // index
		else if (Fam == 2) { SplayDeg = Pose.Splay[1] * Alpha; }   // ring
		else if (Fam == 3) { SplayDeg = Pose.Splay[2] * Alpha; }   // pinky
		// Splay about the palm normal, matching the hand-authoring prototype's convention
		ApplyChain(Chains[c].Bones, Chains[c].Degrees, -SplayDeg, PalmNormal);
	}
	if (ThumbBones.Num() > 0)
	{
		// Thumb: accumulate about the palm normal (flexion/adduction blend)
		FQuat ParentCompNew = HandCompCur;
		FQuat BaseComp = HandCompCur;
		FQuat Delta = FQuat::Identity;
		for (int32 i = 0; i < ThumbBones.Num(); ++i)
		{
			const int32 Bone = ThumbBones[i];
			BaseComp = BaseComp * RefLocal[Bone].GetRotation();
			const float Deg = (i < 3) ? Pose.Thumb[i] * Alpha : 0.0f;
			if (Deg != 0.0f)
			{
				Delta = FQuat(Delta.RotateVector(PalmNormal), FMath::DegreesToRadians(-Deg)) * Delta;
			}
			const FQuat CompNew = Delta * BaseComp;
			FTransform NewLocal = RefLocal[Bone];
			NewLocal.SetRotation((ParentCompNew.Inverse() * CompNew).GetNormalized());
			WriteLocalKey(AnimSeq, Controller, Bone, Frame, NewLocal);
			OutResult.ModifiedBones.Add(Ref.GetBoneName(Bone).ToString());
			ParentCompNew = CompNew;
		}
	}

	Controller.CloseBracket();
	AnimSeq->MarkPackageDirty();

	OutResult.bSuccess = true;
	OutResult.StartFrame = Frame;
	OutResult.EndFrame = Frame;
	return OutResult;
}

FAnimationEditResult UAnimSequenceService::InterpolateBoneFrames(
	const FString& AnimPath,
	const TArray<FString>& BoneNames,
	int32 FromFrame,
	int32 ToFrame,
	const FString& Easing)
{
	FAnimationEditResult OutResult;
	OutResult.bSuccess = false;

	enum class EEase { Smooth, Linear, EaseIn, EaseOut };
	EEase Ease;
	if (Easing.IsEmpty() || Easing.Equals(TEXT("smooth"), ESearchCase::IgnoreCase)) { Ease = EEase::Smooth; }
	else if (Easing.Equals(TEXT("linear"), ESearchCase::IgnoreCase)) { Ease = EEase::Linear; }
	else if (Easing.Equals(TEXT("ease_in"), ESearchCase::IgnoreCase)) { Ease = EEase::EaseIn; }
	else if (Easing.Equals(TEXT("ease_out"), ESearchCase::IgnoreCase)) { Ease = EEase::EaseOut; }
	else
	{
		OutResult.ErrorMessage = FString::Printf(
			TEXT("Unknown easing '%s' (use smooth, linear, ease_in or ease_out)"), *Easing);
		return OutResult;
	}

	UAnimSequence* AnimSeq = LoadAnimSequence(AnimPath);
	if (!AnimSeq)
	{
		OutResult.ErrorMessage = FString::Printf(TEXT("Failed to load animation: %s"), *AnimPath);
		return OutResult;
	}
	USkeleton* Skeleton = AnimSeq->GetSkeleton();
	if (!Skeleton)
	{
		OutResult.ErrorMessage = TEXT("Animation has no skeleton");
		return OutResult;
	}
	const FReferenceSkeleton& Ref = Skeleton->GetReferenceSkeleton();

	const int32 NumKeys = AnimSeq->GetNumberOfSampledKeys();
	if (FromFrame < 0 || ToFrame >= NumKeys || FromFrame >= ToFrame)
	{
		OutResult.ErrorMessage = FString::Printf(
			TEXT("Frame span %d..%d is not inside 0..%d"), FromFrame, ToFrame, NumKeys - 1);
		return OutResult;
	}

	TArray<FName> Bones;
	if (BoneNames.Num() > 0)
	{
		for (const FString& Name : BoneNames)
		{
			if (Ref.FindBoneIndex(FName(*Name)) == INDEX_NONE)
			{
				OutResult.ErrorMessage = FString::Printf(TEXT("Bone not found: %s"), *Name);
				return OutResult;
			}
			Bones.Add(FName(*Name));
		}
	}
	else
	{
		const IAnimationDataModel* Model = AnimSeq->GetDataModel();
		if (Model)
		{
			Model->GetBoneTrackNames(Bones);
		}
	}
	if (Bones.Num() == 0)
	{
		OutResult.ErrorMessage = TEXT("No animated bones to interpolate");
		return OutResult;
	}

	if (ToFrame - FromFrame < 2)
	{
		// Nothing strictly between the two key frames; succeed without touching data
		OutResult.bSuccess = true;
		OutResult.StartFrame = FromFrame;
		OutResult.EndFrame = ToFrame;
		return OutResult;
	}

	auto Eased = [Ease](double T) -> double
	{
		switch (Ease)
		{
		case EEase::Linear: return T;
		case EEase::EaseIn: return T * T;
		case EEase::EaseOut: return 1.0 - (1.0 - T) * (1.0 - T);
		case EEase::Smooth:
		default: return T * T * (3.0 - 2.0 * T);
		}
	};

	const double FrameRate = AnimSeq->GetSamplingFrameRate().AsDecimal();
	IAnimationDataController& Controller = AnimSeq->GetController();
	Controller.OpenBracket(NSLOCTEXT("AnimSequenceService", "InterpolateBoneFrames", "Interpolate Bone Frames"));

	for (const FName& BoneName : Bones)
	{
		const int32 BoneIndex = Ref.FindBoneIndex(BoneName);
		if (BoneIndex == INDEX_NONE)
		{
			continue; // a track for a bone the skeleton no longer has
		}

		TArray<FVector3f> Pos;
		TArray<FQuat4f> Rot;
		TArray<FVector3f> Scale;
		Pos.SetNum(NumKeys);
		Rot.SetNum(NumKeys);
		Scale.SetNum(NumKeys);

		const FTransform KeyA = SampleBoneLocal(AnimSeq, BoneIndex, static_cast<double>(FromFrame) / FrameRate);
		const FTransform KeyB = SampleBoneLocal(AnimSeq, BoneIndex, static_cast<double>(ToFrame) / FrameRate);

		for (int32 Key = 0; Key < NumKeys; ++Key)
		{
			FTransform T;
			if (Key > FromFrame && Key < ToFrame)
			{
				const double T01 = Eased(static_cast<double>(Key - FromFrame) / (ToFrame - FromFrame));
				T.SetTranslation(FMath::Lerp(KeyA.GetTranslation(), KeyB.GetTranslation(), T01));
				T.SetRotation(FQuat::Slerp(KeyA.GetRotation(), KeyB.GetRotation(), T01).GetNormalized());
				T.SetScale3D(FMath::Lerp(KeyA.GetScale3D(), KeyB.GetScale3D(), T01));
			}
			else
			{
				T = SampleBoneLocal(AnimSeq, BoneIndex, static_cast<double>(Key) / FrameRate);
			}
			Pos[Key] = FVector3f(T.GetTranslation());
			Rot[Key] = FQuat4f(T.GetRotation().GetNormalized());
			Scale[Key] = FVector3f(T.GetScale3D());
		}

		Controller.AddBoneCurve(BoneName, false);
		Controller.SetBoneTrackKeys(BoneName, Pos, Rot, Scale, false);
		OutResult.ModifiedBones.Add(BoneName.ToString());
	}

	Controller.CloseBracket();
	AnimSeq->MarkPackageDirty();

	OutResult.bSuccess = true;
	OutResult.StartFrame = FromFrame;
	OutResult.EndFrame = ToFrame;
	return OutResult;
}

// ============================================================================
// RETARGETING
// ============================================================================

bool UAnimSequenceService::RetargetPreview(
	const FString& AnimPath,
	const FString& TargetSkeletonPath,
	FAnimationEditResult& OutResult)
{
	OutResult.bSuccess = false;

	UAnimSequence* AnimSeq = LoadAnimSequence(AnimPath);
	if (!AnimSeq)
	{
		OutResult.ErrorMessage = TEXT("Failed to load animation");
		return false;
	}

	USkeleton* SourceSkeleton = AnimSeq->GetSkeleton();
	USkeleton* TargetSkeleton = Cast<USkeleton>(LoadAssetAnyState(TargetSkeletonPath));

	if (!SourceSkeleton || !TargetSkeleton)
	{
		OutResult.ErrorMessage = TEXT("Failed to load source or target skeleton");
		return false;
	}

	if (SourceSkeleton == TargetSkeleton)
	{
		OutResult.ErrorMessage = TEXT("Source and target skeletons are the same");
		return false;
	}

	// Check bone compatibility
	const FReferenceSkeleton& SourceRef = SourceSkeleton->GetReferenceSkeleton();
	const FReferenceSkeleton& TargetRef = TargetSkeleton->GetReferenceSkeleton();

	TArray<FString> MissingInTarget;
	TArray<FString> MissingInSource;

	for (int32 i = 0; i < SourceRef.GetNum(); i++)
	{
		FString BoneName = SourceRef.GetBoneName(i).ToString();
		if (TargetRef.FindBoneIndex(FName(*BoneName)) == INDEX_NONE)
		{
			MissingInTarget.Add(BoneName);
		}
	}

	for (int32 i = 0; i < TargetRef.GetNum(); i++)
	{
		FString BoneName = TargetRef.GetBoneName(i).ToString();
		if (SourceRef.FindBoneIndex(FName(*BoneName)) == INDEX_NONE)
		{
			MissingInSource.Add(BoneName);
		}
	}

	if (MissingInTarget.Num() > 0)
	{
		OutResult.Messages.Add(FString::Printf(TEXT("Bones in source but not in target: %s"), 
			*FString::Join(MissingInTarget, TEXT(", "))));
	}

	if (MissingInSource.Num() > 0)
	{
		OutResult.Messages.Add(FString::Printf(TEXT("Bones in target but not in source: %s"), 
			*FString::Join(MissingInSource, TEXT(", "))));
	}

	// Open animation editor with the target skeleton context
	// Note: Full retarget preview requires IPersonaToolkit integration
	if (GEditor)
	{
		GEditor->GetEditorSubsystem<UAssetEditorSubsystem>()->OpenEditorForAsset(AnimSeq);
		OutResult.Messages.Add(TEXT("Animation editor opened. Manual retarget preview required."));
	}

	OutResult.bSuccess = true;
	return true;
}

// ============================================================================
// ANIMATION POSE CAPTURE (Visual Feedback)
// ============================================================================

USkeletalMesh* UAnimSequenceService::ResolveCaptureMesh(UAnimSequence* Sequence, const FString& MeshPath, FString& Error)
{
	USkeleton* Skeleton = Sequence ? Sequence->GetSkeleton() : nullptr;
	if (!Skeleton)
	{
		Error = Sequence ? TEXT("Animation has no skeleton") : TEXT("Failed to load animation");
		return nullptr;
	}

	auto CanPlay = [Skeleton](USkeletalMesh* Mesh)
	{
		return Mesh && Mesh->GetSkeleton() && Mesh->GetSkeleton()->IsCompatibleForEditor(Skeleton);
	};
	if (!MeshPath.IsEmpty())
	{
		USkeletalMesh* Mesh = Cast<USkeletalMesh>(LoadAssetAnyState(MeshPath));
		if (!CanPlay(Mesh))
		{
			Error = FString::Printf(TEXT("Cannot play this animation on skeletal mesh '%s'"), *MeshPath);
			return nullptr;
		}
		return Mesh;
	}

	if (USkeletalMesh* Preview = static_cast<const USkeleton*>(Skeleton)->GetPreviewMesh(); CanPlay(Preview))
	{
		return Preview;
	}

	IAssetRegistry& Registry = FModuleManager::LoadModuleChecked<FAssetRegistryModule>("AssetRegistry").Get();
	TArray<FAssetData> Meshes;
	Registry.GetAssetsByClass(USkeletalMesh::StaticClass()->GetClassPathName(), Meshes, true);
	const FSoftObjectPath TargetSkeleton(Skeleton);
	Meshes.RemoveAll([&TargetSkeleton](const FAssetData& Asset)
	{
		FString Tag;
		return !Asset.GetTagValue(TEXT("Skeleton"), Tag)
			|| FSoftObjectPath(FPackageName::ExportTextPathToObjectPath(Tag)) != TargetSkeleton;
	});
	Meshes.Sort([](const FAssetData& A, const FAssetData& B)
	{
		return A.GetSoftObjectPath().LexicalLess(B.GetSoftObjectPath());
	});
	for (const FAssetData& Asset : Meshes)
	{
		if (USkeletalMesh* Mesh = Cast<USkeletalMesh>(Asset.GetAsset()); CanPlay(Mesh))
		{
			return Mesh;
		}
	}
	Error = FString::Printf(TEXT("Could not find a capture mesh for skeleton '%s'"), *Skeleton->GetPathName());
	return nullptr;
}

static FAnimationPoseCaptureResult RenderAnimationPose(
	UAnimSequence* AnimSeq, USkeletalMesh* SkeletalMesh,
	const FString& AnimPath,
	float Time,
	const FString& OutputPath,
	const FString& CameraAngle,
	int32 ImageWidth,
	int32 ImageHeight)
{
	FAnimationPoseCaptureResult OutResult;
	OutResult.bSuccess = false;
	OutResult.AnimPath = AnimPath;
	OutResult.SkeletalMeshPath = SkeletalMesh->GetPathName();
	OutResult.CapturedTime = Time;

	// Validate and set defaults
	if (ImageWidth <= 0) ImageWidth = 512;
	if (ImageHeight <= 0) ImageHeight = 512;
	FString ActualCameraAngle = CameraAngle.IsEmpty() ? TEXT("three_quarter") : CameraAngle;
	
	// Use VibeUE screenshots directory as default if no path provided
	FString ActualOutputPath = OutputPath;
	if (ActualOutputPath.IsEmpty())
	{
		FString ScreenshotsDir = FVibeUEPaths::GetScreenshotsDir();
		FString AnimName = FPaths::GetBaseFilename(AnimPath);
		ActualOutputPath = ScreenshotsDir / FString::Printf(TEXT("%s_%.2fs.png"), *AnimName, Time);
	}

	// Clamp time to animation duration
	float Duration = AnimSeq->GetPlayLength();
	Time = FMath::Clamp(Time, 0.0f, Duration);
	OutResult.CapturedTime = Time;
	OutResult.CapturedFrame = FMath::RoundToInt(Time * AnimSeq->GetSamplingFrameRate().AsDecimal());

	// Create temporary render target
	UTextureRenderTarget2D* RenderTarget = NewObject<UTextureRenderTarget2D>(GetTransientPackage());
	RenderTarget->RenderTargetFormat = ETextureRenderTargetFormat::RTF_RGBA8;
	RenderTarget->InitAutoFormat(ImageWidth, ImageHeight);
	RenderTarget->UpdateResourceImmediate(true);

	// Render in a private preview scene: the open level is never touched or dirtied,
	// and the capture is independent of PIE state (#672). Scene captures skip eye
	// adaptation, so light the subject explicitly: a bright key, sky ambience, and a
	// fill light from the opposite side.
	FPreviewScene PreviewScene(FPreviewScene::ConstructionValues()
		.SetLightRotation(FRotator(-40.f, -67.5f, 0.f))
		.SetLightBrightness(20.f)
		.SetSkyBrightness(4.f));

	UDirectionalLightComponent* FillLight = NewObject<UDirectionalLightComponent>(GetTransientPackage());
	FillLight->Intensity = 8.f;
	FillLight->LightColor = FColor(255, 244, 228);
	FillLight->CastShadows = false;
	PreviewScene.AddComponent(FillLight, FTransform(FRotator(-20.f, 112.5f, 0.f)));

	USkeletalMeshComponent* SkelMeshComp = NewObject<USkeletalMeshComponent>(GetTransientPackage());
	SkelMeshComp->SetAnimationMode(EAnimationMode::AnimationSingleNode);
	SkelMeshComp->SetSkeletalMesh(SkeletalMesh);
	PreviewScene.AddComponent(SkelMeshComp, FTransform::Identity);

	// Set the animation and position AFTER registration
	SkelMeshComp->SetAnimation(AnimSeq);
	SkelMeshComp->Play(false); // Enable playback but don't loop
	SkelMeshComp->SetPosition(Time, false);
	SkelMeshComp->SetPlayRate(0.0f); // Freeze at this position

	// Force update the pose - need to tick to apply the animation
	SkelMeshComp->TickComponent(0.0f, ELevelTick::LEVELTICK_All, nullptr);
	SkelMeshComp->RefreshBoneTransforms();
	SkelMeshComp->FinalizeBoneTransform();

	// Calculate camera position based on angle
	// Use the actual component bounds which reflect current pose
	FBoxSphereBounds ActualBounds = SkelMeshComp->CalcBounds(SkelMeshComp->GetComponentTransform());
	FVector MeshCenter = ActualBounds.Origin;
	float MeshHeight = ActualBounds.BoxExtent.Z * 2.0f;
	float CameraDistance = FMath::Max(ActualBounds.SphereRadius * 3.0f, 200.0f);
	
	FVector CameraLocation;
	FRotator CameraRotation;

	// Camera rotations: (Pitch, Yaw, Roll)
	// Roll of 180 flips the camera's up vector to correct upside-down rendering
	// UE coordinate system: X=forward, Y=right, Z=up
	// Mannequin faces -Y by default, so "front" should look from +Y toward -Y
	if (ActualCameraAngle.Equals(TEXT("front"), ESearchCase::IgnoreCase))
	{
		CameraLocation = MeshCenter + FVector(0, CameraDistance, 0);
		CameraRotation = FRotator(0, -90, 180);  // Look at -Y (character's face), flip up
	}
	else if (ActualCameraAngle.Equals(TEXT("back"), ESearchCase::IgnoreCase))
	{
		CameraLocation = MeshCenter + FVector(0, -CameraDistance, 0);
		CameraRotation = FRotator(0, 90, 180);  // Look at +Y (character's back), flip up
	}
	else if (ActualCameraAngle.Equals(TEXT("side"), ESearchCase::IgnoreCase))
	{
		CameraLocation = MeshCenter + FVector(CameraDistance, 0, 0);
		CameraRotation = FRotator(0, 180, 180);  // Look at -X (character's right side), flip up
	}
	else if (ActualCameraAngle.Equals(TEXT("top"), ESearchCase::IgnoreCase))
	{
		CameraLocation = MeshCenter + FVector(0, 0, CameraDistance);
		CameraRotation = FRotator(-90, -90, 0);  // Top view looking down
	}
	else // three_quarter (default)
	{
		CameraLocation = MeshCenter + FVector(CameraDistance * 0.7f, CameraDistance * 0.7f, CameraDistance * 0.3f);
		CameraRotation = FRotator(-15, -135, 180);  // Angled view, flip up
	}

	// Create scene capture component in the same preview scene
	USceneCaptureComponent2D* CaptureComponent = NewObject<USceneCaptureComponent2D>(GetTransientPackage());
	CaptureComponent->TextureTarget = RenderTarget;
	CaptureComponent->CaptureSource = ESceneCaptureSource::SCS_FinalColorLDR;
	CaptureComponent->bCaptureEveryFrame = false;
	CaptureComponent->bCaptureOnMovement = false;
	CaptureComponent->FOVAngle = 60.0f;
	CaptureComponent->ShowOnlyComponent(SkelMeshComp);
	CaptureComponent->PrimitiveRenderMode = ESceneCapturePrimitiveRenderMode::PRM_UseShowOnlyList;
	PreviewScene.AddComponent(CaptureComponent, FTransform(CameraRotation, CameraLocation));
	CaptureComponent->SetWorldLocationAndRotation(CameraLocation, CameraRotation);

	// Capture the scene
	CaptureComponent->CaptureScene();

	// Ensure directory exists
	FString Directory = FPaths::GetPath(ActualOutputPath);
	if (!Directory.IsEmpty())
	{
		IPlatformFile& PlatformFile = FPlatformFileManager::Get().GetPlatformFile();
		if (!PlatformFile.DirectoryExists(*Directory))
		{
			PlatformFile.CreateDirectoryTree(*Directory);
		}
	}

	// Ensure .png extension
	if (!ActualOutputPath.EndsWith(TEXT(".png"), ESearchCase::IgnoreCase))
	{
		ActualOutputPath += TEXT(".png");
	}

	// Read render target pixels
	TArray<FColor> Pixels;
	FTextureRenderTargetResource* RTResource = RenderTarget->GameThread_GetRenderTargetResource();
	if (RTResource && RTResource->ReadPixels(Pixels))
	{
		// Flip both Y axis (render target is upside down) and X axis (mirror correction)
		TArray<FColor> FlippedPixels;
		FlippedPixels.SetNum(Pixels.Num());
		for (int32 Y = 0; Y < ImageHeight; ++Y)
		{
			for (int32 X = 0; X < ImageWidth; ++X)
			{
				// Flip Y (vertical) and X (horizontal) to correct both upside-down and mirror
				int32 SrcIndex = (ImageHeight - 1 - Y) * ImageWidth + (ImageWidth - 1 - X);
				int32 DstIndex = Y * ImageWidth + X;
				FlippedPixels[DstIndex] = Pixels[SrcIndex];
			}
		}

		// Save as PNG
		IImageWrapperModule& ImageWrapperModule = FModuleManager::LoadModuleChecked<IImageWrapperModule>(FName("ImageWrapper"));
		TSharedPtr<IImageWrapper> ImageWrapper = ImageWrapperModule.CreateImageWrapper(EImageFormat::PNG);
		
		if (ImageWrapper.IsValid() && ImageWrapper->SetRaw(FlippedPixels.GetData(), FlippedPixels.Num() * sizeof(FColor), ImageWidth, ImageHeight, ERGBFormat::BGRA, 8))
		{
			// UE 5.7: GetCompressed returns TArray64<uint8> directly
			TArray64<uint8> PNGData = ImageWrapper->GetCompressed(100);
			if (PNGData.Num() > 0)
			{
				if (FFileHelper::SaveArrayToFile(PNGData, *ActualOutputPath))
				{
					OutResult.bSuccess = true;
					OutResult.ImagePath = ActualOutputPath;
					OutResult.ImageWidth = ImageWidth;
					OutResult.ImageHeight = ImageHeight;
					OutResult.CameraAngle = ActualCameraAngle;
				}
				else
				{
					OutResult.ErrorMessage = FString::Printf(TEXT("Failed to write file: %s"), *ActualOutputPath);
				}
			}
			else
			{
				OutResult.ErrorMessage = TEXT("Failed to compress image to PNG");
			}
		}
		else
		{
			OutResult.ErrorMessage = TEXT("Failed to create PNG image wrapper");
		}
	}
	else
	{
		OutResult.ErrorMessage = TEXT("Failed to read render target pixels");
	}

	// The preview scene owns the components; its destructor tears the world down.
	return OutResult;
}

FAnimationPoseCaptureResult UAnimSequenceService::CaptureAnimationPose(
	const FString& AnimPath,
	float Time,
	const FString& OutputPath,
	const FString& CameraAngle,
	int32 ImageWidth,
	int32 ImageHeight,
	const FString& SkeletalMeshPath)
{
	UAnimSequence* Sequence = LoadAnimSequence(AnimPath);
	FAnimationPoseCaptureResult Result;
	Result.AnimPath = AnimPath;
	Result.CapturedTime = Time;
	if (USkeletalMesh* Mesh = ResolveCaptureMesh(Sequence, SkeletalMeshPath, Result.ErrorMessage))
	{
		return RenderAnimationPose(Sequence, Mesh, AnimPath, Time, OutputPath, CameraAngle, ImageWidth, ImageHeight);
	}
	return Result;
}

TArray<FAnimationPoseCaptureResult> UAnimSequenceService::CaptureAnimationSequence(
	const FString& AnimPath,
	const FString& OutputDirectory,
	int32 FrameCount,
	const FString& CameraAngle,
	int32 ImageWidth,
	int32 ImageHeight,
	const FString& SkeletalMeshPath)
{
	TArray<FAnimationPoseCaptureResult> Results;

	if (FrameCount <= 0)
	{
		FrameCount = 8;
	}

	// Load animation to get duration
	UAnimSequence* AnimSeq = LoadAnimSequence(AnimPath);
	if (!AnimSeq)
	{
		FAnimationPoseCaptureResult ErrorResult;
		ErrorResult.bSuccess = false;
		ErrorResult.ErrorMessage = TEXT("Failed to load animation");
		Results.Add(ErrorResult);
		return Results;
	}

	FAnimationPoseCaptureResult MeshError;
	MeshError.AnimPath = AnimPath;
	USkeletalMesh* Mesh = ResolveCaptureMesh(AnimSeq, SkeletalMeshPath, MeshError.ErrorMessage);
	if (!Mesh)
	{
		Results.Init(MeshError, FrameCount);
		return Results;
	}
	float Duration = AnimSeq->GetPlayLength();
	float TimeStep = Duration / FMath::Max(1, FrameCount - 1);

	// Use VibeUE screenshots directory as default if no directory provided
	FString ActualOutputDir = OutputDirectory;
	if (ActualOutputDir.IsEmpty())
	{
		FString AnimName = FPaths::GetBaseFilename(AnimPath);
		ActualOutputDir = FVibeUEPaths::GetScreenshotsDir() / AnimName;
	}
	
	// Ensure directory ends with separator
	if (!ActualOutputDir.EndsWith(TEXT("/")) && !ActualOutputDir.EndsWith(TEXT("\\")))
	{
		ActualOutputDir += TEXT("/");
	}

	// Capture each frame
	for (int32 i = 0; i < FrameCount; ++i)
	{
		float Time = (FrameCount > 1) ? (i * TimeStep) : 0.0f;
		FString OutputPath = FString::Printf(TEXT("%sframe_%03d.png"), *ActualOutputDir, i);

		Results.Add(RenderAnimationPose(AnimSeq, Mesh, AnimPath, Time, OutputPath, CameraAngle, ImageWidth, ImageHeight));
	}

	return Results;
}

// =================================================================================================
// Reflected forms (Python and MCP) of the functions that hand their result back through a reference.
// Epic's ToolsetRegistry publishes an output reference parameter as a required INPUT of the MCP tool
// and returns only the return value, so each of these returns its result instead, and fails the way
// Epic's own toolsets do: with a script error (a Python exception, an MCP tool error). Issue #687.
// =================================================================================================

FAnimSequenceInfo UAnimSequenceService::GetAnimSequenceInfo(const FString& AnimPath)
{
	FAnimSequenceInfo Result;
	const VibeUE::FToolFailureLog FailureLog;
	if (!GetAnimSequenceInfo(AnimPath, Result))
	{
		VibeUE::RaiseToolError(TEXT("GetAnimSequenceInfo"), FString::Printf(TEXT("no AnimSequence could be loaded from '%s'"), *AnimPath), FailureLog);
	}
	return Result;
}

FQuat UAnimSequenceService::EulerToQuat(float Roll, float Pitch, float Yaw)
{
	FQuat Result = FQuat::Identity;
	EulerToQuat(Roll, Pitch, Yaw, Result);
	return Result;
}

FQuat UAnimSequenceService::MultiplyQuats(const FQuat& A, const FQuat& B)
{
	FQuat Result = FQuat::Identity;
	MultiplyQuats(A, B, Result);
	return Result;
}

FTransform UAnimSequenceService::GetBoneTransformAtTime(const FString& AnimPath, const FString& BoneName, float Time, bool bGlobalSpace)
{
	FTransform Result = FTransform::Identity;
	const VibeUE::FToolFailureLog FailureLog;
	if (!GetBoneTransformAtTime(AnimPath, BoneName, Time, bGlobalSpace, Result))
	{
		VibeUE::RaiseToolError(TEXT("GetBoneTransformAtTime"), FString::Printf(TEXT("bone '%s' could not be read from '%s' (the animation did not load, or its skeleton has no such bone)"), *BoneName, *AnimPath), FailureLog);
	}
	return Result;
}

FTransform UAnimSequenceService::GetBoneTransformAtFrame(const FString& AnimPath, const FString& BoneName, int32 Frame, bool bGlobalSpace)
{
	FTransform Result = FTransform::Identity;
	const VibeUE::FToolFailureLog FailureLog;
	if (!GetBoneTransformAtFrame(AnimPath, BoneName, Frame, bGlobalSpace, Result))
	{
		VibeUE::RaiseToolError(TEXT("GetBoneTransformAtFrame"), FString::Printf(TEXT("bone '%s' could not be read from '%s' (the animation did not load, or its skeleton has no such bone)"), *BoneName, *AnimPath), FailureLog);
	}
	return Result;
}

FTransform UAnimSequenceService::GetRootMotionAtTime(const FString& AnimPath, float Time)
{
	FTransform Result = FTransform::Identity;
	const VibeUE::FToolFailureLog FailureLog;
	if (!GetRootMotionAtTime(AnimPath, Time, Result))
	{
		VibeUE::RaiseToolError(TEXT("GetRootMotionAtTime"), FString::Printf(TEXT("root motion could not be read from '%s'"), *AnimPath), FailureLog);
	}
	return Result;
}

FTransform UAnimSequenceService::GetTotalRootMotion(const FString& AnimPath)
{
	FTransform Result = FTransform::Identity;
	const VibeUE::FToolFailureLog FailureLog;
	if (!GetTotalRootMotion(AnimPath, Result))
	{
		VibeUE::RaiseToolError(TEXT("GetTotalRootMotion"), FString::Printf(TEXT("root motion could not be read from '%s'"), *AnimPath), FailureLog);
	}
	return Result;
}

FAnimCurveInfo UAnimSequenceService::GetCurveInfo(const FString& AnimPath, const FString& CurveName)
{
	FAnimCurveInfo Result;
	const VibeUE::FToolFailureLog FailureLog;
	if (!GetCurveInfo(AnimPath, CurveName, Result))
	{
		VibeUE::RaiseToolError(TEXT("GetCurveInfo"), FString::Printf(TEXT("curve '%s' was not found in '%s'"), *CurveName, *AnimPath), FailureLog);
	}
	return Result;
}

float UAnimSequenceService::GetCurveValueAtTime(const FString& AnimPath, const FString& CurveName, float Time)
{
	float Result = 0.f;
	const VibeUE::FToolFailureLog FailureLog;
	if (!GetCurveValueAtTime(AnimPath, CurveName, Time, Result))
	{
		VibeUE::RaiseToolError(TEXT("GetCurveValueAtTime"), FString::Printf(TEXT("curve '%s' was not found in '%s'"), *CurveName, *AnimPath), FailureLog);
	}
	return Result;
}

FAnimNotifyInfo UAnimSequenceService::GetNotifyInfo(const FString& AnimPath, int32 NotifyIndex)
{
	FAnimNotifyInfo Result;
	const VibeUE::FToolFailureLog FailureLog;
	if (!GetNotifyInfo(AnimPath, NotifyIndex, Result))
	{
		VibeUE::RaiseToolError(TEXT("GetNotifyInfo"), FString::Printf(TEXT("notify %d was not found in '%s'"), NotifyIndex, *AnimPath), FailureLog);
	}
	return Result;
}

FAnimCompressionInfo UAnimSequenceService::GetCompressionInfo(const FString& AnimPath)
{
	FAnimCompressionInfo Result;
	const VibeUE::FToolFailureLog FailureLog;
	if (!GetCompressionInfo(AnimPath, Result))
	{
		VibeUE::RaiseToolError(TEXT("GetCompressionInfo"), FString::Printf(TEXT("no AnimSequence could be loaded from '%s'"), *AnimPath), FailureLog);
	}
	return Result;
}

FAnimationEditResult UAnimSequenceService::PreviewBoneRotation(const FString& AnimPath, const FString& BoneName, const FRotator& RotationDelta, const FString& Space, int32 PreviewFrame)
{
	FAnimationEditResult Result;
	const VibeUE::FToolFailureLog FailureLog;
	if (!PreviewBoneRotation(AnimPath, BoneName, RotationDelta, Space, PreviewFrame, Result))
	{
		Result.bSuccess = false;
	}
	if (!Result.bSuccess && Result.ErrorMessage.IsEmpty())
	{
		Result.ErrorMessage = VibeUE::DescribeToolFailure(TEXT("PreviewBoneRotation"), TEXT("the edit was not applied"), FailureLog);
	}
	return Result;
}

FAnimationEditResult UAnimSequenceService::PreviewPoseDelta(const FString& AnimPath, const TArray<FBoneDelta>& BoneDeltas, const FString& Space, int32 PreviewFrame)
{
	FAnimationEditResult Result;
	const VibeUE::FToolFailureLog FailureLog;
	if (!PreviewPoseDelta(AnimPath, BoneDeltas, Space, PreviewFrame, Result))
	{
		Result.bSuccess = false;
	}
	if (!Result.bSuccess && Result.ErrorMessage.IsEmpty())
	{
		Result.ErrorMessage = VibeUE::DescribeToolFailure(TEXT("PreviewPoseDelta"), TEXT("the edit was not applied"), FailureLog);
	}
	return Result;
}

FAnimationPreviewState UAnimSequenceService::GetPreviewState(const FString& AnimPath)
{
	FAnimationPreviewState Result;
	GetPreviewState(AnimPath, Result);
	return Result;
}

FPoseValidationResult UAnimSequenceService::ValidatePose(const FString& AnimPath, bool bUseLearnedConstraints)
{
	FPoseValidationResult Result;
	const VibeUE::FToolFailureLog FailureLog;
	if (!ValidatePose(AnimPath, bUseLearnedConstraints, Result))
	{
		VibeUE::RaiseToolError(TEXT("ValidatePose"), FString::Printf(TEXT("the animation '%s' or its skeleton could not be loaded"), *AnimPath), FailureLog);
	}
	return Result;
}

FAnimationEditResult UAnimSequenceService::BakePreviewToKeyframes(const FString& AnimPath, int32 StartFrame, int32 EndFrame, const FString& InterpMode)
{
	FAnimationEditResult Result;
	const VibeUE::FToolFailureLog FailureLog;
	if (!BakePreviewToKeyframes(AnimPath, StartFrame, EndFrame, InterpMode, Result))
	{
		Result.bSuccess = false;
	}
	if (!Result.bSuccess && Result.ErrorMessage.IsEmpty())
	{
		Result.ErrorMessage = VibeUE::DescribeToolFailure(TEXT("BakePreviewToKeyframes"), TEXT("the edit was not applied"), FailureLog);
	}
	return Result;
}

FAnimationEditResult UAnimSequenceService::ApplyBoneRotation(const FString& AnimPath, const FString& BoneName, const FRotator& Rotation, const FString& Space, int32 StartFrame, int32 EndFrame, bool bIsDelta)
{
	FAnimationEditResult Result;
	const VibeUE::FToolFailureLog FailureLog;
	if (!ApplyBoneRotation(AnimPath, BoneName, Rotation, Space, StartFrame, EndFrame, bIsDelta, Result))
	{
		Result.bSuccess = false;
	}
	if (!Result.bSuccess && Result.ErrorMessage.IsEmpty())
	{
		Result.ErrorMessage = VibeUE::DescribeToolFailure(TEXT("ApplyBoneRotation"), TEXT("the edit was not applied"), FailureLog);
	}
	return Result;
}

FAnimationEditResult UAnimSequenceService::CopyPose(const FString& SrcAnimPath, int32 SrcFrame, const FString& DstAnimPath, int32 DstFrame, const TArray<FString>& BoneFilter)
{
	FAnimationEditResult Result;
	const VibeUE::FToolFailureLog FailureLog;
	if (!CopyPose(SrcAnimPath, SrcFrame, DstAnimPath, DstFrame, BoneFilter, Result))
	{
		Result.bSuccess = false;
	}
	if (!Result.bSuccess && Result.ErrorMessage.IsEmpty())
	{
		Result.ErrorMessage = VibeUE::DescribeToolFailure(TEXT("CopyPose"), TEXT("the edit was not applied"), FailureLog);
	}
	return Result;
}

FAnimationEditResult UAnimSequenceService::MirrorPose(const FString& AnimPath, int32 Frame, const FString& MirrorAxis)
{
	FAnimationEditResult Result;
	const VibeUE::FToolFailureLog FailureLog;
	if (!MirrorPose(AnimPath, Frame, MirrorAxis, Result))
	{
		Result.bSuccess = false;
	}
	if (!Result.bSuccess && Result.ErrorMessage.IsEmpty())
	{
		Result.ErrorMessage = VibeUE::DescribeToolFailure(TEXT("MirrorPose"), TEXT("the edit was not applied"), FailureLog);
	}
	return Result;
}

FRotator UAnimSequenceService::QuatToEuler(const FQuat& Quat)
{
	FRotator Result = FRotator::ZeroRotator;
	QuatToEuler(Quat, Result);
	return Result;
}

FAnimationEditResult UAnimSequenceService::RetargetPreview(const FString& AnimPath, const FString& TargetSkeletonPath)
{
	FAnimationEditResult Result;
	const VibeUE::FToolFailureLog FailureLog;
	if (!RetargetPreview(AnimPath, TargetSkeletonPath, Result))
	{
		Result.bSuccess = false;
	}
	if (!Result.bSuccess && Result.ErrorMessage.IsEmpty())
	{
		Result.ErrorMessage = VibeUE::DescribeToolFailure(TEXT("RetargetPreview"), TEXT("the edit was not applied"), FailureLog);
	}
	return Result;
}
