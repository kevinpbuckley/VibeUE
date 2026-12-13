// Copyright Buckley Builds LLC 2026 All Rights Reserved.

#include "PythonAPI/UAnimMontageService.h"
#include "Utils/VibeUEPIEGuard.h"
#include "Utils/VibeUEToolError.h"
#include "Utils/VibeUEAnimPreview.h"
#include "AnimPreviewInstance.h"

#include "Animation/AnimMontage.h"
#include "Animation/AnimSequence.h"
#include "Animation/Skeleton.h"
#include "Animation/AnimNotifies/AnimNotify.h"
#include "Animation/AnimNotifies/AnimNotifyState.h"
#include "Animation/AnimTypes.h"
#include "Animation/AnimData/IAnimationDataModel.h"
#include "Animation/AnimData/IAnimationDataController.h"
#include "AssetRegistry/AssetRegistryModule.h"
#include "EditorAssetLibrary.h"
#include "Editor.h"
#include "Misc/PackageName.h"
#include "UObject/SoftObjectPath.h"
#include "Subsystems/AssetEditorSubsystem.h"
#include "AssetToolsModule.h"
#include "Factories/AnimMontageFactory.h"
#include "ObjectTools.h"

// ============================================================================
// PRIVATE HELPERS
// ============================================================================

// Close any open asset editor (Persona / montage editor) for this montage before a
// STRUCTURAL edit. Persona's preview scene keeps a live FAnimMontageInstance that holds
// raw pointers/indices into SlotAnimTracks / AnimSegments / CompositeSections. Mutating
// those arrays (an Add can grow-reallocate, a RemoveAt always shifts/reallocates) leaves
// the running preview instance dangling, and the next editor tick dereferences freed
// memory -> EXCEPTION_ACCESS_VIOLATION (observed crashing the editor during batch montage
// edits while the editor happened to be open from an earlier refresh_montage_editor call).
// Closing the editor first tears the preview down so the structural edit is safe. Callers
// should re-open / refresh ONCE with refresh_montage_editor() AFTER all edits are done.
// In-place property setters (blend times, play rate, etc.) do NOT reallocate and are left
// untouched so an open editor survives non-structural tweaks.
static void CloseMontageEditorForSafeEdit(UAnimMontage* Montage)
{
#if WITH_EDITOR
	if (Montage && GEditor)
	{
		if (UAssetEditorSubsystem* AssetEditorSubsystem = GEditor->GetEditorSubsystem<UAssetEditorSubsystem>())
		{
			AssetEditorSubsystem->CloseAllEditorsForAsset(Montage);
		}
	}
#endif
}

UAnimMontage* UAnimMontageService::LoadMontage(const FString& MontagePath)
{
	if (MontagePath.IsEmpty())
	{
		UE_LOG(LogTemp, Warning, TEXT("UAnimMontageService::LoadMontage: Path is empty"));
		return nullptr;
	}

	UObject* LoadedObject = VibeUE::LoadAssetAnyState(MontagePath);
	if (!LoadedObject)
	{
		UE_LOG(LogTemp, Warning, TEXT("UAnimMontageService::LoadMontage: Failed to load: %s"), *MontagePath);
		return nullptr;
	}

	UAnimMontage* Montage = Cast<UAnimMontage>(LoadedObject);
	if (!Montage)
	{
		UE_LOG(LogTemp, Warning, TEXT("UAnimMontageService::LoadMontage: Not an AnimMontage: %s (got %s)"),
			*MontagePath, *LoadedObject->GetClass()->GetName());
		return nullptr;
	}

	return Montage;
}

UAnimMontage* UAnimMontageService::LoadMontageToRead(const FString& MontagePath)
{
	// Editor scripting refuses every asset load while a play session runs (EditorScriptingHelpers::
	// CheckIfInEditorAndPIE: "The Editor is currently in a play mode"), so during PIE every read returned -1, an
	// empty string or an empty list, as for a montage that does not exist. A read loads the montage directly then;
	// an edit keeps LoadMontage and stays refused, since a montage a live actor plays must not change under it.
	if (!GEditor || !GEditor->PlayWorld)
	{
		return LoadMontage(MontagePath);
	}
	if (MontagePath.IsEmpty())
	{
		UE_LOG(LogTemp, Warning, TEXT("UAnimMontageService::LoadMontageToRead: Path is empty"));
		return nullptr;
	}

	// A package path (/Game/X/AM_Y) names the asset /Game/X/AM_Y.AM_Y
	const FString ObjectPath = MontagePath.Contains(TEXT("."))
		? MontagePath
		: MontagePath + TEXT(".") + FPackageName::GetShortName(MontagePath);
	UAnimMontage* Montage = Cast<UAnimMontage>(FSoftObjectPath(ObjectPath).TryLoad());
	if (!Montage)
	{
		UE_LOG(LogTemp, Warning, TEXT("UAnimMontageService::LoadMontageToRead: No AnimMontage at %s"), *MontagePath);
	}
	return Montage;
}

void UAnimMontageService::MarkMontageModified(UAnimMontage* Montage)
{
	if (!Montage) return;

	// Enable undo/redo support
	Montage->Modify();

	// Recalculate the sequence length based on segments
	// This is needed because adding/removing segments doesn't automatically update length
	float CalculatedLength = Montage->CalculateSequenceLength();
	
	// Update the sequence length using the controller
	PRAGMA_DISABLE_DEPRECATION_WARNINGS
	Montage->GetController().SetPlayLength(CalculatedLength, false);
	PRAGMA_ENABLE_DEPRECATION_WARNINGS

	// Mark package as needing save
	Montage->MarkPackageDirty();

	// Notify listeners that the montage has changed
	Montage->PostEditChange();
	
#if WITH_EDITOR
	// Also broadcast property change notification for editor refresh
	FPropertyChangedEvent EmptyPropertyChangedEvent(nullptr);
	Montage->PostEditChangeProperty(EmptyPropertyChangedEvent);
#endif
}

bool UAnimMontageService::ValidateSection(UAnimMontage* Montage, const FString& SectionName)
{
	if (!Montage) return false;

	const FName SectionFName(*SectionName);
	const int32 Index = Montage->GetSectionIndex(SectionFName);
	return Index != INDEX_NONE;
}

bool UAnimMontageService::ValidateTrackIndex(UAnimMontage* Montage, int32 TrackIndex)
{
	if (!Montage) return false;
	return TrackIndex >= 0 && TrackIndex < Montage->SlotAnimTracks.Num();
}

bool UAnimMontageService::ValidateSegmentIndex(UAnimMontage* Montage, int32 TrackIndex, int32 SegmentIndex)
{
	if (!ValidateTrackIndex(Montage, TrackIndex)) return false;

	const TArray<FAnimSegment>& Segments = Montage->SlotAnimTracks[TrackIndex].AnimTrack.AnimSegments;
	return SegmentIndex >= 0 && SegmentIndex < Segments.Num();
}

void UAnimMontageService::FillMontageInfo(UAnimMontage* Montage, FMontageInfo& OutInfo)
{
	if (!Montage) return;

	OutInfo.MontagePath = Montage->GetPathName();
	OutInfo.MontageName = Montage->GetName();

	if (USkeleton* Skeleton = Montage->GetSkeleton())
	{
		OutInfo.SkeletonPath = Skeleton->GetPathName();
	}

	OutInfo.Duration = Montage->GetPlayLength();
	OutInfo.SectionCount = Montage->CompositeSections.Num();
	OutInfo.SlotTrackCount = Montage->SlotAnimTracks.Num();
	OutInfo.NotifyCount = Montage->Notifies.Num();

	// Count branching points
	OutInfo.BranchingPointCount = 0;
	for (const FAnimNotifyEvent& Notify : Montage->Notifies)
	{
		if (Notify.MontageTickType == EMontageNotifyTickType::BranchingPoint)
		{
			OutInfo.BranchingPointCount++;
		}
	}

	OutInfo.BlendInTime = Montage->BlendIn.GetBlendTime();
	OutInfo.BlendOutTime = Montage->BlendOut.GetBlendTime();
	OutInfo.BlendOutTriggerTime = Montage->BlendOutTriggerTime;
	OutInfo.bEnableRootMotionTranslation = Montage->bEnableRootMotionTranslation;
	OutInfo.bEnableRootMotionRotation = Montage->bEnableRootMotionRotation;

	// Collect slot names
	for (const FSlotAnimationTrack& Track : Montage->SlotAnimTracks)
	{
		OutInfo.SlotNames.AddUnique(Track.SlotName.ToString());
	}
}

// ============================================================================
// MONTAGE DISCOVERY
// ============================================================================

TArray<FMontageInfo> UAnimMontageService::ListMontages(
	const FString& SearchPath,
	const FString& SkeletonFilter)
{
	TArray<FMontageInfo> Results;

	FAssetRegistryModule& AssetRegistryModule = FModuleManager::LoadModuleChecked<FAssetRegistryModule>("AssetRegistry");
	IAssetRegistry& AssetRegistry = AssetRegistryModule.Get();

	FARFilter Filter;
	Filter.ClassPaths.Add(UAnimMontage::StaticClass()->GetClassPathName());
	Filter.PackagePaths.Add(*SearchPath);
	Filter.bRecursivePaths = true;

	TArray<FAssetData> AssetList;
	AssetRegistry.GetAssets(Filter, AssetList);

	const int32 MaxResults = 100;
	int32 LoadedCount = 0;

	for (const FAssetData& Asset : AssetList)
	{
		if (LoadedCount >= MaxResults)
		{
			UE_LOG(LogTemp, Warning, TEXT("ListMontages: Limiting results to %d montages (found %d total)"),
				MaxResults, AssetList.Num());
			break;
		}

		FSoftObjectPath AssetPath(Asset.GetSoftObjectPath());
		UAnimMontage* Montage = Cast<UAnimMontage>(AssetPath.TryLoad());
		if (!Montage) continue;

		// Apply skeleton filter if specified
		if (!SkeletonFilter.IsEmpty())
		{
			USkeleton* Skeleton = Montage->GetSkeleton();
			if (!Skeleton || !Skeleton->GetPathName().Contains(SkeletonFilter))
			{
				continue;
			}
		}

		FMontageInfo Info;
		FillMontageInfo(Montage, Info);
		Results.Add(Info);
		LoadedCount++;
	}

	return Results;
}

bool UAnimMontageService::GetMontageInfo(const FString& MontagePath, FMontageInfo& OutInfo)
{
	UAnimMontage* Montage = LoadMontageToRead(MontagePath);
	if (!Montage)
	{
		return false;
	}

	FillMontageInfo(Montage, OutInfo);
	return true;
}

TArray<FMontageInfo> UAnimMontageService::FindMontagesForSkeleton(const FString& SkeletonPath)
{
	return ListMontages(TEXT("/Game"), SkeletonPath);
}

TArray<FMontageInfo> UAnimMontageService::FindMontagesUsingAnimation(const FString& AnimSequencePath)
{
	TArray<FMontageInfo> Results;

	UAnimSequence* AnimSeq = Cast<UAnimSequence>(VibeUE::LoadAssetAnyState(AnimSequencePath));
	if (!AnimSeq) return Results;

	TArray<FMontageInfo> AllMontages = ListMontages();
	for (const FMontageInfo& Info : AllMontages)
	{
		UAnimMontage* Montage = LoadMontageToRead(Info.MontagePath);
		if (!Montage) continue;

		bool bFound = false;
		for (const FSlotAnimationTrack& Track : Montage->SlotAnimTracks)
		{
			for (const FAnimSegment& Segment : Track.AnimTrack.AnimSegments)
			{
				if (Segment.GetAnimReference() == AnimSeq)
				{
					Results.Add(Info);
					bFound = true;
					break;
				}
			}
			if (bFound) break;
		}
	}

	return Results;
}

// ============================================================================
// SECTION MANAGEMENT
// ============================================================================

TArray<FMontageSectionInfo> UAnimMontageService::ListSections(const FString& MontagePath)
{
	TArray<FMontageSectionInfo> Results;

	UAnimMontage* Montage = LoadMontageToRead(MontagePath);
	if (!Montage) return Results;

	for (int32 i = 0; i < Montage->CompositeSections.Num(); ++i)
	{
		const FCompositeSection& Section = Montage->CompositeSections[i];

		FMontageSectionInfo Info;
		Info.SectionName = Section.SectionName.ToString();
		Info.SectionIndex = i;
		Info.StartTime = Section.GetTime();

		// Calculate end time (start of next section or end of montage)
		float NextTime = Montage->GetPlayLength();
		for (const FCompositeSection& OtherSection : Montage->CompositeSections)
		{
			if (OtherSection.GetTime() > Section.GetTime() && OtherSection.GetTime() < NextTime)
			{
				NextTime = OtherSection.GetTime();
			}
		}
		Info.EndTime = NextTime;
		Info.Duration = Info.EndTime - Info.StartTime;

		// Get linked section from CompositeSections
		Info.NextSectionName = Section.NextSectionName.ToString();
		Info.bLoops = (Section.NextSectionName == Section.SectionName);

		// Count segments in this section's time range
		Info.SegmentCount = 0;
		if (Montage->SlotAnimTracks.Num() > 0)
		{
			for (const FAnimSegment& Seg : Montage->SlotAnimTracks[0].AnimTrack.AnimSegments)
			{
				if (Seg.StartPos >= Info.StartTime && Seg.StartPos < Info.EndTime)
				{
					Info.SegmentCount++;
				}
			}
		}

		Results.Add(Info);
	}

	// Sort by start time
	Results.Sort([](const FMontageSectionInfo& A, const FMontageSectionInfo& B) {
		return A.StartTime < B.StartTime;
	});

	return Results;
}

bool UAnimMontageService::GetSectionInfo(
	const FString& MontagePath,
	const FString& SectionName,
	FMontageSectionInfo& OutInfo)
{
	TArray<FMontageSectionInfo> Sections = ListSections(MontagePath);
	for (const FMontageSectionInfo& Section : Sections)
	{
		if (Section.SectionName.Equals(SectionName, ESearchCase::IgnoreCase))
		{
			OutInfo = Section;
			return true;
		}
	}
	return false;
}

int32 UAnimMontageService::GetSectionIndexAtTime(const FString& MontagePath, float Time)
{
	UAnimMontage* Montage = LoadMontageToRead(MontagePath);
	if (!Montage) return -1;

	return Montage->GetSectionIndexFromPosition(Time);
}

FString UAnimMontageService::GetSectionNameAtTime(const FString& MontagePath, float Time)
{
	UAnimMontage* Montage = LoadMontageToRead(MontagePath);
	if (!Montage) return FString();

	int32 Index = Montage->GetSectionIndexFromPosition(Time);
	if (Index != INDEX_NONE)
	{
		return Montage->GetSectionName(Index).ToString();
	}
	return FString();
}

bool UAnimMontageService::AddSection(
	const FString& MontagePath,
	const FString& SectionName,
	float StartTime)
{
	VIBEUE_REFUSE_ASSET_WRITE_DURING_PIE("AnimMontageService.add_section");
	UAnimMontage* Montage = LoadMontage(MontagePath);
	if (!Montage)
	{
		UE_LOG(LogTemp, Error, TEXT("UAnimMontageService::AddSection: Montage not found '%s'"), *MontagePath);
		return false;
	}

	// Validate time is within montage
	if (StartTime < 0.0f || StartTime > Montage->GetPlayLength())
	{
		UE_LOG(LogTemp, Error, TEXT("UAnimMontageService::AddSection: StartTime %.2f is out of range [0, %.2f]"),
			StartTime, Montage->GetPlayLength());
		return false;
	}

	// Check for duplicate section name
	if (Montage->GetSectionIndex(FName(*SectionName)) != INDEX_NONE)
	{
		UE_LOG(LogTemp, Error, TEXT("UAnimMontageService::AddSection: Section '%s' already exists"), *SectionName);
		return false;
	}

	CloseMontageEditorForSafeEdit(Montage);
	Montage->Modify();
	int32 NewIndex = Montage->AddAnimCompositeSection(FName(*SectionName), StartTime);

	if (NewIndex == INDEX_NONE)
	{
		UE_LOG(LogTemp, Error, TEXT("UAnimMontageService::AddSection: Failed to add section '%s'"), *SectionName);
		return false;
	}

	MarkMontageModified(Montage);
	return true;
}

bool UAnimMontageService::RemoveSection(const FString& MontagePath, const FString& SectionName)
{
	VIBEUE_REFUSE_ASSET_WRITE_DURING_PIE("AnimMontageService.remove_section");
	UAnimMontage* Montage = LoadMontage(MontagePath);
	if (!Montage) return false;

	// Cannot remove the only section
	if (Montage->CompositeSections.Num() <= 1)
	{
		UE_LOG(LogTemp, Error, TEXT("UAnimMontageService::RemoveSection: Cannot remove the only section"));
		return false;
	}

	CloseMontageEditorForSafeEdit(Montage);
	Montage->Modify();

	const FName SectionFName(*SectionName);
	for (int32 i = Montage->CompositeSections.Num() - 1; i >= 0; --i)
	{
		if (Montage->CompositeSections[i].SectionName == SectionFName)
		{
			Montage->CompositeSections.RemoveAt(i);
			// Unlink the sections that led to it, as the montage editor does (SAnimMontagePanel::RemoveSection)
			for (FCompositeSection& Other : Montage->CompositeSections)
			{
				if (Other.NextSectionName == SectionFName)
				{
					Other.NextSectionName = NAME_None;
				}
			}
			MarkMontageModified(Montage);
			return true;
		}
	}

	UE_LOG(LogTemp, Warning, TEXT("UAnimMontageService::RemoveSection: Section '%s' not found"), *SectionName);
	return false;
}

bool UAnimMontageService::RenameSection(
	const FString& MontagePath,
	const FString& OldName,
	const FString& NewName)
{
	VIBEUE_REFUSE_ASSET_WRITE_DURING_PIE("AnimMontageService.rename_section");
	UAnimMontage* Montage = LoadMontage(MontagePath);
	if (!Montage) return false;

	// Check new name doesn't already exist
	if (Montage->GetSectionIndex(FName(*NewName)) != INDEX_NONE)
	{
		UE_LOG(LogTemp, Error, TEXT("UAnimMontageService::RenameSection: Section '%s' already exists"), *NewName);
		return false;
	}

	Montage->Modify();

	const FName OldFName(*OldName);
	const FName NewFName(*NewName);

	for (FCompositeSection& Section : Montage->CompositeSections)
	{
		if (Section.SectionName == OldFName)
		{
			Section.SectionName = NewFName;
			// Links are by name: point the sections that led to it (itself too, when it loops) at the new name
			for (FCompositeSection& Other : Montage->CompositeSections)
			{
				if (Other.NextSectionName == OldFName)
				{
					Other.NextSectionName = NewFName;
				}
			}
			MarkMontageModified(Montage);
			return true;
		}
	}

	UE_LOG(LogTemp, Warning, TEXT("UAnimMontageService::RenameSection: Section '%s' not found"), *OldName);
	return false;
}

bool UAnimMontageService::SetSectionStartTime(
	const FString& MontagePath,
	const FString& SectionName,
	float NewStartTime)
{
	VIBEUE_REFUSE_ASSET_WRITE_DURING_PIE("AnimMontageService.set_section_start_time");
	UAnimMontage* Montage = LoadMontage(MontagePath);
	if (!Montage) return false;

	if (NewStartTime < 0.0f || NewStartTime > Montage->GetPlayLength())
	{
		UE_LOG(LogTemp, Error, TEXT("UAnimMontageService::SetSectionStartTime: Time %.2f is out of range"), NewStartTime);
		return false;
	}

	Montage->Modify();

	const FName SectionFName(*SectionName);
	for (FCompositeSection& Section : Montage->CompositeSections)
	{
		if (Section.SectionName == SectionFName)
		{
			Section.SetTime(NewStartTime);
			MarkMontageModified(Montage);
			return true;
		}
	}

	UE_LOG(LogTemp, Warning, TEXT("UAnimMontageService::SetSectionStartTime: Section '%s' not found"), *SectionName);
	return false;
}

float UAnimMontageService::GetSectionLength(const FString& MontagePath, const FString& SectionName)
{
	FMontageSectionInfo Info;
	if (GetSectionInfo(MontagePath, SectionName, Info))
	{
		return Info.Duration;
	}
	return -1.0f;
}

// ============================================================================
// SECTION LINKING
// ============================================================================

FString UAnimMontageService::GetNextSection(const FString& MontagePath, const FString& SectionName)
{
	UAnimMontage* Montage = LoadMontageToRead(MontagePath);
	if (!Montage) return FString();

	const FName SectionFName(*SectionName);
	for (const FCompositeSection& Section : Montage->CompositeSections)
	{
		if (Section.SectionName == SectionFName)
		{
			return Section.NextSectionName.ToString();
		}
	}
	return FString();
}

bool UAnimMontageService::SetNextSection(
	const FString& MontagePath,
	const FString& SectionName,
	const FString& NextSectionName)
{
	VIBEUE_REFUSE_ASSET_WRITE_DURING_PIE("AnimMontageService.set_next_section");
	UAnimMontage* Montage = LoadMontage(MontagePath);
	if (!Montage) return false;

	// Validate source section exists
	if (!ValidateSection(Montage, SectionName))
	{
		UE_LOG(LogTemp, Error, TEXT("UAnimMontageService::SetNextSection: Section '%s' not found"), *SectionName);
		return false;
	}

	// Validate target section exists (if not empty)
	if (!NextSectionName.IsEmpty() && !ValidateSection(Montage, NextSectionName))
	{
		UE_LOG(LogTemp, Error, TEXT("UAnimMontageService::SetNextSection: Target section '%s' not found"), *NextSectionName);
		return false;
	}

	Montage->Modify();

	// Find section and set NextSectionName directly
	const FName SectionFName(*SectionName);
	const FName NextFName(*NextSectionName);
	for (FCompositeSection& Section : Montage->CompositeSections)
	{
		if (Section.SectionName == SectionFName)
		{
			Section.NextSectionName = NextFName;
			MarkMontageModified(Montage);
			return true;
		}
	}

	return false;
}

bool UAnimMontageService::SetSectionLoop(
	const FString& MontagePath,
	const FString& SectionName,
	bool bLoop)
{
	VIBEUE_REFUSE_ASSET_WRITE_DURING_PIE("AnimMontageService.set_section_loop");
	if (bLoop)
	{
		return SetNextSection(MontagePath, SectionName, SectionName);
	}
	else
	{
		return ClearSectionLink(MontagePath, SectionName);
	}
}

TArray<FSectionLink> UAnimMontageService::GetAllSectionLinks(const FString& MontagePath)
{
	TArray<FSectionLink> Results;

	UAnimMontage* Montage = LoadMontageToRead(MontagePath);
	if (!Montage) return Results;

	for (const FCompositeSection& Section : Montage->CompositeSections)
	{
		if (!Section.NextSectionName.IsNone())
		{
			FSectionLink Link;
			Link.FromSection = Section.SectionName.ToString();
			Link.ToSection = Section.NextSectionName.ToString();
			Link.bIsLoop = (Section.NextSectionName == Section.SectionName);
			Results.Add(Link);
		}
	}

	return Results;
}

bool UAnimMontageService::ClearSectionLink(const FString& MontagePath, const FString& SectionName)
{
	VIBEUE_REFUSE_ASSET_WRITE_DURING_PIE("AnimMontageService.clear_section_link");
	return SetNextSection(MontagePath, SectionName, TEXT(""));
}

// ============================================================================
// SLOT TRACK MANAGEMENT
// ============================================================================

TArray<FSlotTrackInfo> UAnimMontageService::ListSlotTracks(const FString& MontagePath)
{
	TArray<FSlotTrackInfo> Results;

	UAnimMontage* Montage = LoadMontageToRead(MontagePath);
	if (!Montage) return Results;

	for (int32 i = 0; i < Montage->SlotAnimTracks.Num(); ++i)
	{
		const FSlotAnimationTrack& Track = Montage->SlotAnimTracks[i];

		FSlotTrackInfo Info;
		Info.TrackIndex = i;
		Info.SlotName = Track.SlotName.ToString();
		Info.SegmentCount = Track.AnimTrack.AnimSegments.Num();

		// Calculate total duration
		Info.TotalDuration = 0.0f;
		for (const FAnimSegment& Seg : Track.AnimTrack.AnimSegments)
		{
			float SegEnd = Seg.StartPos + Seg.GetLength();
			Info.TotalDuration = FMath::Max(Info.TotalDuration, SegEnd);
		}

		Results.Add(Info);
	}

	return Results;
}

bool UAnimMontageService::GetSlotTrackInfo(
	const FString& MontagePath,
	int32 TrackIndex,
	FSlotTrackInfo& OutInfo)
{
	UAnimMontage* Montage = LoadMontageToRead(MontagePath);
	if (!Montage) return false;

	if (!ValidateTrackIndex(Montage, TrackIndex)) return false;

	const FSlotAnimationTrack& Track = Montage->SlotAnimTracks[TrackIndex];

	OutInfo.TrackIndex = TrackIndex;
	OutInfo.SlotName = Track.SlotName.ToString();
	OutInfo.SegmentCount = Track.AnimTrack.AnimSegments.Num();

	OutInfo.TotalDuration = 0.0f;
	for (const FAnimSegment& Seg : Track.AnimTrack.AnimSegments)
	{
		float SegEnd = Seg.StartPos + Seg.GetLength();
		OutInfo.TotalDuration = FMath::Max(OutInfo.TotalDuration, SegEnd);
	}

	return true;
}

int32 UAnimMontageService::AddSlotTrack(const FString& MontagePath, const FString& SlotName)
{
	VIBEUE_REFUSE_ASSET_WRITE_DURING_PIE("AnimMontageService.add_slot_track");
	UAnimMontage* Montage = LoadMontage(MontagePath);
	if (!Montage) return -1;

	CloseMontageEditorForSafeEdit(Montage);
	Montage->Modify();

	FSlotAnimationTrack& NewTrack = Montage->SlotAnimTracks.AddDefaulted_GetRef();
	NewTrack.SlotName = FName(*SlotName);

	MarkMontageModified(Montage);

	return Montage->SlotAnimTracks.Num() - 1;
}

bool UAnimMontageService::RemoveSlotTrack(const FString& MontagePath, int32 TrackIndex)
{
	VIBEUE_REFUSE_ASSET_WRITE_DURING_PIE("AnimMontageService.remove_slot_track");
	UAnimMontage* Montage = LoadMontage(MontagePath);
	if (!Montage) return false;

	if (Montage->SlotAnimTracks.Num() <= 1)
	{
		UE_LOG(LogTemp, Error, TEXT("UAnimMontageService::RemoveSlotTrack: Cannot remove the only slot track"));
		return false;
	}

	if (!ValidateTrackIndex(Montage, TrackIndex))
	{
		UE_LOG(LogTemp, Error, TEXT("UAnimMontageService::RemoveSlotTrack: Invalid track index %d"), TrackIndex);
		return false;
	}

	CloseMontageEditorForSafeEdit(Montage);
	Montage->Modify();
	Montage->SlotAnimTracks.RemoveAt(TrackIndex);
	MarkMontageModified(Montage);

	return true;
}

bool UAnimMontageService::SetSlotName(
	const FString& MontagePath,
	int32 TrackIndex,
	const FString& NewSlotName)
{
	VIBEUE_REFUSE_ASSET_WRITE_DURING_PIE("AnimMontageService.set_slot_name");
	UAnimMontage* Montage = LoadMontage(MontagePath);
	if (!Montage) return false;

	if (!ValidateTrackIndex(Montage, TrackIndex)) return false;

	Montage->Modify();
	Montage->SlotAnimTracks[TrackIndex].SlotName = FName(*NewSlotName);
	MarkMontageModified(Montage);

	return true;
}

TArray<FString> UAnimMontageService::GetAllUsedSlotNames(const FString& MontagePath)
{
	TArray<FString> Results;

	UAnimMontage* Montage = LoadMontageToRead(MontagePath);
	if (!Montage) return Results;

	for (const FSlotAnimationTrack& Track : Montage->SlotAnimTracks)
	{
		Results.AddUnique(Track.SlotName.ToString());
	}

	return Results;
}

// ============================================================================
// ANIMATION SEGMENTS
// ============================================================================

TArray<FAnimSegmentInfo> UAnimMontageService::ListAnimSegments(const FString& MontagePath, int32 TrackIndex)
{
	TArray<FAnimSegmentInfo> Results;

	UAnimMontage* Montage = LoadMontageToRead(MontagePath);
	if (!Montage) return Results;

	if (!ValidateTrackIndex(Montage, TrackIndex)) return Results;

	const TArray<FAnimSegment>& Segments = Montage->SlotAnimTracks[TrackIndex].AnimTrack.AnimSegments;

	for (int32 i = 0; i < Segments.Num(); ++i)
	{
		const FAnimSegment& Seg = Segments[i];

		FAnimSegmentInfo Info;
		Info.SegmentIndex = i;

		if (UAnimSequenceBase* AnimSeqBase = Seg.GetAnimReference())
		{
			Info.AnimSequencePath = AnimSeqBase->GetPathName();
			Info.AnimName = AnimSeqBase->GetName();
		}

		Info.StartTime = Seg.StartPos;
		Info.Duration = Seg.GetLength();
		Info.PlayRate = Seg.AnimPlayRate;
		Info.AnimStartPos = Seg.AnimStartTime;
		Info.AnimEndPos = Seg.AnimEndTime;
		Info.LoopCount = Seg.LoopingCount;
		Info.bLoops = Seg.LoopingCount > 1;

		Results.Add(Info);
	}

	return Results;
}

bool UAnimMontageService::GetAnimSegmentInfo(
	const FString& MontagePath,
	int32 TrackIndex,
	int32 SegmentIndex,
	FAnimSegmentInfo& OutInfo)
{
	UAnimMontage* Montage = LoadMontageToRead(MontagePath);
	if (!Montage) return false;

	if (!ValidateSegmentIndex(Montage, TrackIndex, SegmentIndex)) return false;

	const FAnimSegment& Seg = Montage->SlotAnimTracks[TrackIndex].AnimTrack.AnimSegments[SegmentIndex];

	OutInfo.SegmentIndex = SegmentIndex;

	if (UAnimSequenceBase* AnimSeqBase = Seg.GetAnimReference())
	{
		OutInfo.AnimSequencePath = AnimSeqBase->GetPathName();
		OutInfo.AnimName = AnimSeqBase->GetName();
	}

	OutInfo.StartTime = Seg.StartPos;
	OutInfo.Duration = Seg.GetLength();
	OutInfo.PlayRate = Seg.AnimPlayRate;
	OutInfo.AnimStartPos = Seg.AnimStartTime;
	OutInfo.AnimEndPos = Seg.AnimEndTime;
	OutInfo.LoopCount = Seg.LoopingCount;
	OutInfo.bLoops = Seg.LoopingCount > 1;

	return true;
}

int32 UAnimMontageService::AddAnimSegment(
	const FString& MontagePath,
	int32 TrackIndex,
	const FString& AnimSequencePath,
	float StartTime,
	float PlayRate)
{
	VIBEUE_REFUSE_ASSET_WRITE_DURING_PIE("AnimMontageService.add_anim_segment");
	UAnimMontage* Montage = LoadMontage(MontagePath);
	if (!Montage) return -1;

	if (!ValidateTrackIndex(Montage, TrackIndex))
	{
		UE_LOG(LogTemp, Error, TEXT("UAnimMontageService::AddAnimSegment: Invalid track index %d"), TrackIndex);
		return -1;
	}

	UAnimSequence* AnimSeq = Cast<UAnimSequence>(VibeUE::LoadAssetAnyState(AnimSequencePath));
	if (!AnimSeq)
	{
		UE_LOG(LogTemp, Error, TEXT("UAnimMontageService::AddAnimSegment: Failed to load animation '%s'"), *AnimSequencePath);
		return -1;
	}

	// Verify skeleton compatibility
	if (Montage->GetSkeleton() != AnimSeq->GetSkeleton())
	{
		UE_LOG(LogTemp, Error, TEXT("UAnimMontageService::AddAnimSegment: Animation skeleton mismatch"));
		return -1;
	}

	CloseMontageEditorForSafeEdit(Montage);
	Montage->Modify();

	FAnimSegment NewSegment;
	NewSegment.SetAnimReference(AnimSeq);
	NewSegment.StartPos = StartTime;
	NewSegment.AnimStartTime = 0.0f;
	NewSegment.AnimEndTime = AnimSeq->GetPlayLength();
	NewSegment.AnimPlayRate = FMath::Max(0.01f, PlayRate);
	NewSegment.LoopingCount = 1;  // Must be at least 1 to play the animation once

	int32 Index = Montage->SlotAnimTracks[TrackIndex].AnimTrack.AnimSegments.Add(NewSegment);

	// The montage will recalculate its length on PostEditChange via MarkMontageModified
	// SetCompositeLength requires DataModelInterface which may be null
	
#if WITH_EDITOR
	// Update linkable elements (sections, notifies) after the new segment
	Montage->UpdateLinkableElements(TrackIndex, Index);
#endif

	MarkMontageModified(Montage);

	return Index;
}

bool UAnimMontageService::RemoveAnimSegment(
	const FString& MontagePath,
	int32 TrackIndex,
	int32 SegmentIndex)
{
	VIBEUE_REFUSE_ASSET_WRITE_DURING_PIE("AnimMontageService.remove_anim_segment");
	UAnimMontage* Montage = LoadMontage(MontagePath);
	if (!Montage) return false;

	if (!ValidateSegmentIndex(Montage, TrackIndex, SegmentIndex))
	{
		UE_LOG(LogTemp, Error, TEXT("UAnimMontageService::RemoveAnimSegment: Invalid indices track=%d segment=%d"),
			TrackIndex, SegmentIndex);
		return false;
	}

	CloseMontageEditorForSafeEdit(Montage);
	Montage->Modify();
	Montage->SlotAnimTracks[TrackIndex].AnimTrack.AnimSegments.RemoveAt(SegmentIndex);
	
#if WITH_EDITOR
	// Update linkable elements
	Montage->UpdateLinkableElements();
#endif

	MarkMontageModified(Montage);

	return true;
}

bool UAnimMontageService::SetSegmentStartTime(
	const FString& MontagePath,
	int32 TrackIndex,
	int32 SegmentIndex,
	float NewStartTime)
{
	VIBEUE_REFUSE_ASSET_WRITE_DURING_PIE("AnimMontageService.set_segment_start_time");
	UAnimMontage* Montage = LoadMontage(MontagePath);
	if (!Montage) return false;

	if (!ValidateSegmentIndex(Montage, TrackIndex, SegmentIndex)) return false;

	Montage->Modify();
	Montage->SlotAnimTracks[TrackIndex].AnimTrack.AnimSegments[SegmentIndex].StartPos = NewStartTime;
	MarkMontageModified(Montage);

	return true;
}

bool UAnimMontageService::SetSegmentPlayRate(
	const FString& MontagePath,
	int32 TrackIndex,
	int32 SegmentIndex,
	float PlayRate)
{
	VIBEUE_REFUSE_ASSET_WRITE_DURING_PIE("AnimMontageService.set_segment_play_rate");
	UAnimMontage* Montage = LoadMontage(MontagePath);
	if (!Montage) return false;

	if (!ValidateSegmentIndex(Montage, TrackIndex, SegmentIndex)) return false;

	Montage->Modify();
	Montage->SlotAnimTracks[TrackIndex].AnimTrack.AnimSegments[SegmentIndex].AnimPlayRate = FMath::Max(0.01f, PlayRate);
	MarkMontageModified(Montage);

	return true;
}

bool UAnimMontageService::SetSegmentStartPosition(
	const FString& MontagePath,
	int32 TrackIndex,
	int32 SegmentIndex,
	float AnimStartPos)
{
	VIBEUE_REFUSE_ASSET_WRITE_DURING_PIE("AnimMontageService.set_segment_start_position");
	UAnimMontage* Montage = LoadMontage(MontagePath);
	if (!Montage) return false;

	if (!ValidateSegmentIndex(Montage, TrackIndex, SegmentIndex)) return false;

	Montage->Modify();
	Montage->SlotAnimTracks[TrackIndex].AnimTrack.AnimSegments[SegmentIndex].AnimStartTime = AnimStartPos;
	MarkMontageModified(Montage);

	return true;
}

bool UAnimMontageService::SetSegmentEndPosition(
	const FString& MontagePath,
	int32 TrackIndex,
	int32 SegmentIndex,
	float AnimEndPos)
{
	VIBEUE_REFUSE_ASSET_WRITE_DURING_PIE("AnimMontageService.set_segment_end_position");
	UAnimMontage* Montage = LoadMontage(MontagePath);
	if (!Montage) return false;

	if (!ValidateSegmentIndex(Montage, TrackIndex, SegmentIndex)) return false;

	Montage->Modify();
	Montage->SlotAnimTracks[TrackIndex].AnimTrack.AnimSegments[SegmentIndex].AnimEndTime = AnimEndPos;
	MarkMontageModified(Montage);

	return true;
}

bool UAnimMontageService::SetSegmentLoopCount(
	const FString& MontagePath,
	int32 TrackIndex,
	int32 SegmentIndex,
	int32 LoopCount)
{
	VIBEUE_REFUSE_ASSET_WRITE_DURING_PIE("AnimMontageService.set_segment_loop_count");
	UAnimMontage* Montage = LoadMontage(MontagePath);
	if (!Montage) return false;

	if (!ValidateSegmentIndex(Montage, TrackIndex, SegmentIndex)) return false;

	Montage->Modify();
	// LoopingCount is how many times the segment plays: its length is LoopingCount x the clip, so 0
	// would collapse the segment (and the montage) to zero length. 0 and 1 both mean play once.
	Montage->SlotAnimTracks[TrackIndex].AnimTrack.AnimSegments[SegmentIndex].LoopingCount = FMath::Max(1, LoopCount);
	MarkMontageModified(Montage);

	return true;
}

// ============================================================================
// MONTAGE NOTIFIES
// ============================================================================

TArray<FMontageNotifyInfo> UAnimMontageService::ListNotifies(const FString& MontagePath)
{
	TArray<FMontageNotifyInfo> Results;

	UAnimMontage* Montage = LoadMontageToRead(MontagePath);
	if (!Montage) return Results;

	for (int32 i = 0; i < Montage->Notifies.Num(); ++i)
	{
		const FAnimNotifyEvent& Notify = Montage->Notifies[i];

		FMontageNotifyInfo Info;
		Info.NotifyIndex = i;
		Info.NotifyName = Notify.NotifyName.ToString();
		Info.TriggerTime = Notify.GetTriggerTime();
		Info.Duration = Notify.GetDuration();
		Info.bIsState = Notify.NotifyStateClass != nullptr;
		Info.bIsBranchingPoint = (Notify.MontageTickType == EMontageNotifyTickType::BranchingPoint);
		Info.TrackIndex = Notify.TrackIndex;

		if (Notify.Notify)
		{
			Info.NotifyClass = Notify.Notify->GetClass()->GetPathName();
		}
		else if (Notify.NotifyStateClass)
		{
			Info.NotifyClass = Notify.NotifyStateClass->GetClass()->GetPathName();
		}

		// Get linked section
		int32 SectionIdx = Montage->GetSectionIndexFromPosition(Info.TriggerTime);
		if (SectionIdx != INDEX_NONE)
		{
			Info.LinkedSectionName = Montage->GetSectionName(SectionIdx).ToString();
		}

		Results.Add(Info);
	}

	return Results;
}

int32 UAnimMontageService::AddNotify(
	const FString& MontagePath,
	const FString& NotifyClass,
	float TriggerTime,
	const FString& NotifyName)
{
	VIBEUE_REFUSE_ASSET_WRITE_DURING_PIE("AnimMontageService.add_notify");
	UAnimMontage* Montage = LoadMontage(MontagePath);
	if (!Montage) return -1;

	if (TriggerTime < 0.0f || TriggerTime > Montage->GetPlayLength())
	{
		UE_LOG(LogTemp, Error, TEXT("UAnimMontageService::AddNotify: TriggerTime %.2f is out of range"), TriggerTime);
		return -1;
	}

	// Load notify class
	UClass* NotifyUClass = FindObject<UClass>(nullptr, *NotifyClass);
	if (!NotifyUClass)
	{
		NotifyUClass = LoadObject<UClass>(nullptr, *NotifyClass);
	}

	if (!NotifyUClass || !NotifyUClass->IsChildOf(UAnimNotify::StaticClass()))
	{
		UE_LOG(LogTemp, Error, TEXT("UAnimMontageService::AddNotify: Invalid notify class '%s'"), *NotifyClass);
		return -1;
	}

	CloseMontageEditorForSafeEdit(Montage);
	Montage->Modify();

	// Create new notify
	FAnimNotifyEvent& NewNotify = Montage->Notifies.AddDefaulted_GetRef();
	NewNotify.NotifyName = NotifyName.IsEmpty() ? FName(*NotifyUClass->GetName()) : FName(*NotifyName);

	// Create the notify object
	UAnimNotify* NotifyObj = NewObject<UAnimNotify>(Montage, NotifyUClass, NAME_None, RF_Transactional);
	NewNotify.Notify = NotifyObj;

	// Set time
	NewNotify.Link(Montage, TriggerTime);
	NewNotify.TriggerTimeOffset = 0.0f;
	NewNotify.TrackIndex = 0;

	MarkMontageModified(Montage);

	return Montage->Notifies.Num() - 1;
}

int32 UAnimMontageService::AddNotifyState(
	const FString& MontagePath,
	const FString& NotifyStateClass,
	float StartTime,
	float Duration,
	const FString& NotifyName)
{
	VIBEUE_REFUSE_ASSET_WRITE_DURING_PIE("AnimMontageService.add_notify_state");
	UAnimMontage* Montage = LoadMontage(MontagePath);
	if (!Montage) return -1;

	if (StartTime < 0.0f || StartTime > Montage->GetPlayLength())
	{
		UE_LOG(LogTemp, Error, TEXT("UAnimMontageService::AddNotifyState: StartTime %.2f is out of range"), StartTime);
		return -1;
	}

	// Load notify state class
	UClass* NotifyUClass = FindObject<UClass>(nullptr, *NotifyStateClass);
	if (!NotifyUClass)
	{
		NotifyUClass = LoadObject<UClass>(nullptr, *NotifyStateClass);
	}

	if (!NotifyUClass || !NotifyUClass->IsChildOf(UAnimNotifyState::StaticClass()))
	{
		UE_LOG(LogTemp, Error, TEXT("UAnimMontageService::AddNotifyState: Invalid notify state class '%s'"), *NotifyStateClass);
		return -1;
	}

	CloseMontageEditorForSafeEdit(Montage);
	Montage->Modify();

	// Create new notify
	FAnimNotifyEvent& NewNotify = Montage->Notifies.AddDefaulted_GetRef();
	NewNotify.NotifyName = NotifyName.IsEmpty() ? FName(*NotifyUClass->GetName()) : FName(*NotifyName);

	// Create the notify state object
	UAnimNotifyState* NotifyStateObj = NewObject<UAnimNotifyState>(Montage, NotifyUClass, NAME_None, RF_Transactional);
	NewNotify.NotifyStateClass = NotifyStateObj;

	// Set time and duration
	NewNotify.Link(Montage, StartTime);
	NewNotify.SetDuration(Duration);
	NewNotify.TriggerTimeOffset = 0.0f;
	NewNotify.TrackIndex = 0;

	MarkMontageModified(Montage);

	return Montage->Notifies.Num() - 1;
}

bool UAnimMontageService::RemoveNotify(const FString& MontagePath, int32 NotifyIndex)
{
	VIBEUE_REFUSE_ASSET_WRITE_DURING_PIE("AnimMontageService.remove_notify");
	UAnimMontage* Montage = LoadMontage(MontagePath);
	if (!Montage) return false;

	if (NotifyIndex < 0 || NotifyIndex >= Montage->Notifies.Num())
	{
		UE_LOG(LogTemp, Error, TEXT("UAnimMontageService::RemoveNotify: Invalid notify index %d"), NotifyIndex);
		return false;
	}

	CloseMontageEditorForSafeEdit(Montage);

	Montage->Modify();
	Montage->Notifies.RemoveAt(NotifyIndex);
	MarkMontageModified(Montage);

	return true;
}

/**
 * Move a notify's start to NewTime. Link() moves only the start: a notify state's EndLink keeps its
 * old time, so its duration would change (and go negative when moved past its end). Keep the duration,
 * as FAnimNotifyEvent::SetTime does.
 */
static void RelinkNotifyKeepingDuration(UAnimMontage* Montage, FAnimNotifyEvent& Notify, float NewTime)
{
	const float Duration = Notify.GetDuration();
	Notify.Link(Montage, NewTime);
	if (Notify.NotifyStateClass)
	{
		Notify.SetDuration(Duration);
	}
}

bool UAnimMontageService::SetNotifyTriggerTime(
	const FString& MontagePath,
	int32 NotifyIndex,
	float NewTime)
{
	VIBEUE_REFUSE_ASSET_WRITE_DURING_PIE("AnimMontageService.set_notify_trigger_time");
	UAnimMontage* Montage = LoadMontage(MontagePath);
	if (!Montage) return false;

	if (NotifyIndex < 0 || NotifyIndex >= Montage->Notifies.Num()) return false;

	if (NewTime < 0.0f || NewTime > Montage->GetPlayLength()) return false;

	Montage->Modify();
	RelinkNotifyKeepingDuration(Montage, Montage->Notifies[NotifyIndex], NewTime);
	MarkMontageModified(Montage);

	return true;
}

bool UAnimMontageService::SetNotifyLinkToSection(
	const FString& MontagePath,
	int32 NotifyIndex,
	const FString& SectionName)
{
	VIBEUE_REFUSE_ASSET_WRITE_DURING_PIE("AnimMontageService.set_notify_link_to_section");
	UAnimMontage* Montage = LoadMontage(MontagePath);
	if (!Montage) return false;

	if (NotifyIndex < 0 || NotifyIndex >= Montage->Notifies.Num()) return false;

	int32 SectionIndex = Montage->GetSectionIndex(FName(*SectionName));
	if (SectionIndex == INDEX_NONE)
	{
		UE_LOG(LogTemp, Error, TEXT("UAnimMontageService::SetNotifyLinkToSection: Section '%s' not found"), *SectionName);
		return false;
	}

	Montage->Modify();
	// Move notify to section start time
	float SectionTime = 0.0f;
	for (const FCompositeSection& Section : Montage->CompositeSections)
	{
		if (Section.SectionName == FName(*SectionName))
		{
			SectionTime = Section.GetTime();
			break;
		}
	}
	RelinkNotifyKeepingDuration(Montage, Montage->Notifies[NotifyIndex], SectionTime);
	MarkMontageModified(Montage);

	return true;
}

// ============================================================================
// BRANCHING POINTS
// ============================================================================

TArray<FBranchingPointInfo> UAnimMontageService::ListBranchingPoints(const FString& MontagePath)
{
	TArray<FBranchingPointInfo> Results;

	UAnimMontage* Montage = LoadMontageToRead(MontagePath);
	if (!Montage) return Results;

	int32 BPIndex = 0;
	for (int32 i = 0; i < Montage->Notifies.Num(); ++i)
	{
		const FAnimNotifyEvent& Notify = Montage->Notifies[i];

		if (Notify.MontageTickType == EMontageNotifyTickType::BranchingPoint)
		{
			FBranchingPointInfo Info;
			Info.Index = BPIndex++;
			Info.NotifyName = Notify.NotifyName.ToString();
			Info.TriggerTime = Notify.GetTriggerTime();

			// Find which section this branching point is in
			int32 SectionIdx = Montage->GetSectionIndexFromPosition(Info.TriggerTime);
			if (SectionIdx != INDEX_NONE)
			{
				Info.SectionName = Montage->GetSectionName(SectionIdx).ToString();
			}

			Results.Add(Info);
		}
	}

	return Results;
}

int32 UAnimMontageService::AddBranchingPoint(
	const FString& MontagePath,
	const FString& NotifyName,
	float TriggerTime)
{
	VIBEUE_REFUSE_ASSET_WRITE_DURING_PIE("AnimMontageService.add_branching_point");
	UAnimMontage* Montage = LoadMontage(MontagePath);
	if (!Montage) return -1;

	if (TriggerTime < 0.0f || TriggerTime > Montage->GetPlayLength())
	{
		UE_LOG(LogTemp, Error, TEXT("UAnimMontageService::AddBranchingPoint: TriggerTime %.2f is out of range"), TriggerTime);
		return -1;
	}

	CloseMontageEditorForSafeEdit(Montage);
	Montage->Modify();

	FAnimNotifyEvent& NewNotify = Montage->Notifies.AddDefaulted_GetRef();
	NewNotify.NotifyName = FName(*NotifyName);
	NewNotify.Link(Montage, TriggerTime);
	NewNotify.TriggerTimeOffset = 0.0f;
	NewNotify.MontageTickType = EMontageNotifyTickType::BranchingPoint;
	NewNotify.TrackIndex = 0;

	MarkMontageModified(Montage);

	// Return index among branching points only
	int32 BPCount = 0;
	for (const FAnimNotifyEvent& N : Montage->Notifies)
	{
		if (N.MontageTickType == EMontageNotifyTickType::BranchingPoint)
		{
			BPCount++;
		}
	}
	return BPCount - 1;
}

bool UAnimMontageService::RemoveBranchingPoint(const FString& MontagePath, int32 Index)
{
	VIBEUE_REFUSE_ASSET_WRITE_DURING_PIE("AnimMontageService.remove_branching_point");
	UAnimMontage* Montage = LoadMontage(MontagePath);
	if (!Montage) return false;

	// Find the branching point at this index
	int32 BPCount = 0;
	for (int32 i = 0; i < Montage->Notifies.Num(); ++i)
	{
		if (Montage->Notifies[i].MontageTickType == EMontageNotifyTickType::BranchingPoint)
		{
			if (BPCount == Index)
			{
				CloseMontageEditorForSafeEdit(Montage);
				Montage->Modify();
				Montage->Notifies.RemoveAt(i);
				MarkMontageModified(Montage);
				return true;
			}
			BPCount++;
		}
	}

	UE_LOG(LogTemp, Error, TEXT("UAnimMontageService::RemoveBranchingPoint: Branching point index %d not found"), Index);
	return false;
}

bool UAnimMontageService::IsBranchingPointAtTime(const FString& MontagePath, float Time)
{
	TArray<FBranchingPointInfo> BPs = ListBranchingPoints(MontagePath);
	for (const FBranchingPointInfo& BP : BPs)
	{
		if (FMath::IsNearlyEqual(BP.TriggerTime, Time, 0.01f))
		{
			return true;
		}
	}
	return false;
}

// ============================================================================
// ROOT MOTION
// ============================================================================

bool UAnimMontageService::GetEnableRootMotionTranslation(const FString& MontagePath)
{
	UAnimMontage* Montage = LoadMontageToRead(MontagePath);
	if (!Montage) return false;

	return Montage->bEnableRootMotionTranslation;
}

bool UAnimMontageService::SetEnableRootMotionTranslation(const FString& MontagePath, bool bEnable)
{
	VIBEUE_REFUSE_ASSET_WRITE_DURING_PIE("AnimMontageService.set_enable_root_motion_translation");
	UAnimMontage* Montage = LoadMontage(MontagePath);
	if (!Montage) return false;

	Montage->Modify();
	Montage->bEnableRootMotionTranslation = bEnable;
	MarkMontageModified(Montage);

	return true;
}

bool UAnimMontageService::GetEnableRootMotionRotation(const FString& MontagePath)
{
	UAnimMontage* Montage = LoadMontageToRead(MontagePath);
	if (!Montage) return false;

	return Montage->bEnableRootMotionRotation;
}

bool UAnimMontageService::SetEnableRootMotionRotation(const FString& MontagePath, bool bEnable)
{
	VIBEUE_REFUSE_ASSET_WRITE_DURING_PIE("AnimMontageService.set_enable_root_motion_rotation");
	UAnimMontage* Montage = LoadMontage(MontagePath);
	if (!Montage) return false;

	Montage->Modify();
	Montage->bEnableRootMotionRotation = bEnable;
	MarkMontageModified(Montage);

	return true;
}

bool UAnimMontageService::GetRootMotionAtTime(
	const FString& MontagePath,
	float Time,
	FTransform& OutTransform)
{
	UAnimMontage* Montage = LoadMontageToRead(MontagePath);
	if (!Montage) return false;

	// Get root motion from the montage's underlying animation segments
	OutTransform = FTransform::Identity;

	if (Montage->SlotAnimTracks.Num() > 0 && Montage->SlotAnimTracks[0].AnimTrack.AnimSegments.Num() > 0)
	{
		for (const FAnimSegment& Seg : Montage->SlotAnimTracks[0].AnimTrack.AnimSegments)
		{
			if (Time >= Seg.StartPos && Time < Seg.StartPos + Seg.GetLength())
			{
				if (UAnimSequence* AnimSeq = Cast<UAnimSequence>(Seg.GetAnimReference()))
				{
					double LocalTime = static_cast<double>((Time - Seg.StartPos) * Seg.AnimPlayRate + Seg.AnimStartTime);
					// Use FAnimExtractContext with double to avoid deprecation warning
					FAnimExtractContext ExtractionContext(LocalTime, true);
					OutTransform = AnimSeq->ExtractRootMotion(ExtractionContext);
				}
				break;
			}
		}
	}

	return true;
}

// ============================================================================
// MONTAGE CREATION
// ============================================================================

FString UAnimMontageService::CreateMontageFromAnimation(
	const FString& AnimSequencePath,
	const FString& DestPath,
	const FString& MontageName)
{
	VIBEUE_REFUSE_ASSET_WRITE_DURING_PIE("AnimMontageService.create_montage_from_animation");
	// Load animation sequence
	UAnimSequence* AnimSeq = Cast<UAnimSequence>(VibeUE::LoadAssetAnyState(AnimSequencePath));
	if (!AnimSeq)
	{
		UE_LOG(LogTemp, Error, TEXT("UAnimMontageService::CreateMontageFromAnimation: Failed to load animation '%s'"),
			*AnimSequencePath);
		return FString();
	}

	// Get skeleton
	USkeleton* Skeleton = AnimSeq->GetSkeleton();
	if (!Skeleton)
	{
		UE_LOG(LogTemp, Error, TEXT("UAnimMontageService::CreateMontageFromAnimation: Animation has no skeleton"));
		return FString();
	}

	// Construct full asset path
	FString FullPath = DestPath;
	if (!FullPath.EndsWith(TEXT("/")))
	{
		FullPath += TEXT("/");
	}
	FullPath += MontageName;

	// Check if asset already exists
	if (UEditorAssetLibrary::DoesAssetExist(FullPath))
	{
		UE_LOG(LogTemp, Warning, TEXT("UAnimMontageService::CreateMontageFromAnimation: Asset already exists: %s"), *FullPath);
		return FString();
	}

	// Create factory
	UAnimMontageFactory* Factory = NewObject<UAnimMontageFactory>();
	Factory->TargetSkeleton = Skeleton;
	Factory->SourceAnimation = AnimSeq;

	// Create the montage
	IAssetTools& AssetTools = FModuleManager::LoadModuleChecked<FAssetToolsModule>("AssetTools").Get();
	UAnimMontage* NewMontage = Cast<UAnimMontage>(
		AssetTools.CreateAsset(MontageName, DestPath, UAnimMontage::StaticClass(), Factory)
	);

	if (!NewMontage)
	{
		UE_LOG(LogTemp, Error, TEXT("UAnimMontageService::CreateMontageFromAnimation: Failed to create montage"));
		return FString();
	}

	// Set default blend settings
	NewMontage->BlendIn.SetBlendTime(0.25f);
	NewMontage->BlendOut.SetBlendTime(0.25f);
	NewMontage->BlendOutTriggerTime = -1.0f;

	NewMontage->MarkPackageDirty();
	if (!UEditorAssetLibrary::SaveAsset(FullPath))
	{
		UE_LOG(LogTemp, Error, TEXT("UAnimMontageService::CreateMontageFromAnimation: Failed to save asset: %s"), *FullPath);
		return FString();
	}

	UE_LOG(LogTemp, Log, TEXT("UAnimMontageService::CreateMontageFromAnimation: Created montage: %s"), *FullPath);
	return FullPath;
}

FString UAnimMontageService::CreateEmptyMontage(
	const FString& SkeletonPath,
	const FString& DestPath,
	const FString& MontageName)
{
	VIBEUE_REFUSE_ASSET_WRITE_DURING_PIE("AnimMontageService.create_empty_montage");
	// Load skeleton
	USkeleton* Skeleton = Cast<USkeleton>(VibeUE::LoadAssetAnyState(SkeletonPath));
	if (!Skeleton)
	{
		UE_LOG(LogTemp, Error, TEXT("UAnimMontageService::CreateEmptyMontage: Failed to load skeleton '%s'"),
			*SkeletonPath);
		return FString();
	}

	// Construct full asset path
	FString FullPath = DestPath;
	if (!FullPath.EndsWith(TEXT("/")))
	{
		FullPath += TEXT("/");
	}
	FullPath += MontageName;

	// Check if asset already exists
	if (UEditorAssetLibrary::DoesAssetExist(FullPath))
	{
		UE_LOG(LogTemp, Warning, TEXT("UAnimMontageService::CreateEmptyMontage: Asset already exists: %s"), *FullPath);
		return FString();
	}

	// Create factory
	UAnimMontageFactory* Factory = NewObject<UAnimMontageFactory>();
	Factory->TargetSkeleton = Skeleton;

	// Create the montage
	IAssetTools& AssetTools = FModuleManager::LoadModuleChecked<FAssetToolsModule>("AssetTools").Get();
	UAnimMontage* NewMontage = Cast<UAnimMontage>(
		AssetTools.CreateAsset(MontageName, DestPath, UAnimMontage::StaticClass(), Factory)
	);

	if (!NewMontage)
	{
		UE_LOG(LogTemp, Error, TEXT("UAnimMontageService::CreateEmptyMontage: Failed to create montage"));
		return FString();
	}

	// Ensure we have at least one slot track
	if (NewMontage->SlotAnimTracks.Num() == 0)
	{
		FSlotAnimationTrack& Track = NewMontage->SlotAnimTracks.AddDefaulted_GetRef();
		Track.SlotName = FName("DefaultSlot");
	}

	// Ensure we have at least one section
	if (NewMontage->CompositeSections.Num() == 0)
	{
		NewMontage->AddAnimCompositeSection(FName("Default"), 0.0f);
	}

	NewMontage->BlendIn.SetBlendTime(0.25f);
	NewMontage->BlendOut.SetBlendTime(0.25f);

	NewMontage->MarkPackageDirty();
	if (!UEditorAssetLibrary::SaveAsset(FullPath))
	{
		UE_LOG(LogTemp, Error, TEXT("UAnimMontageService::CreateEmptyMontage: Failed to save asset: %s"), *FullPath);
		return FString();
	}

	UE_LOG(LogTemp, Log, TEXT("UAnimMontageService::CreateEmptyMontage: Created montage: %s"), *FullPath);
	return FullPath;
}

// ============================================================================
// EDITOR NAVIGATION
// ============================================================================

bool UAnimMontageService::OpenMontageEditor(const FString& MontagePath)
{
	UAnimMontage* Montage = LoadMontage(MontagePath);
	if (!Montage) return false;

	if (GEditor)
	{
		GEditor->GetEditorSubsystem<UAssetEditorSubsystem>()->OpenEditorForAsset(Montage);
		return true;
	}

	return false;
}

bool UAnimMontageService::RefreshMontageEditor(const FString& MontagePath)
{
	UAnimMontage* Montage = LoadMontage(MontagePath);
	if (!Montage) return false;

	if (!GEditor) return false;

	UAssetEditorSubsystem* AssetEditorSubsystem = GEditor->GetEditorSubsystem<UAssetEditorSubsystem>();
	if (!AssetEditorSubsystem) return false;

	// Close the editor if it's open
	AssetEditorSubsystem->CloseAllEditorsForAsset(Montage);

	// Reopen it to force a full refresh
	AssetEditorSubsystem->OpenEditorForAsset(Montage);

	return true;
}

bool UAnimMontageService::JumpToSection(const FString& MontagePath, const FString& SectionName)
{
	UAnimMontage* Montage = LoadMontage(MontagePath);
	if (!Montage) return false;

	int32 SectionIndex = Montage->GetSectionIndex(FName(*SectionName));
	if (SectionIndex == INDEX_NONE)
	{
		UE_LOG(LogTemp, Error, TEXT("UAnimMontageService::JumpToSection: Section '%s' not found"), *SectionName);
		return false;
	}

	// Open editor and try to set time to section start
	OpenMontageEditor(MontagePath);

	// Get section start time
	for (const FCompositeSection& Section : Montage->CompositeSections)
	{
		if (Section.SectionName == FName(*SectionName))
		{
			return SetPreviewTime(MontagePath, Section.GetTime());
		}
	}

	return false;
}

bool UAnimMontageService::SetPreviewTime(const FString& MontagePath, float Time)
{
	UAnimMontage* Montage = LoadMontage(MontagePath);
	if (!Montage) return false;

	if (Time < 0.0f || Time > Montage->GetPlayLength())
	{
		UE_LOG(LogTemp, Warning, TEXT("UAnimMontageService::SetPreviewTime: Time %.2f is out of range"), Time);
		return false;
	}

	FString Error;
	UAnimPreviewInstance* Preview = VibeUE::AnimPreview::FindPreviewInstance(Montage, /*bOpenEditor=*/true, Error);
	if (!Preview)
	{
		UE_LOG(LogTemp, Warning, TEXT("UAnimMontageService::SetPreviewTime: %s"), *Error);
		return false;
	}

	// Pause first so the pose stays at Time: a scrub, like dragging the montage editor's timeline.
	Preview->MontagePreview_SetPlaying(false);
	Preview->MontagePreview_JumpToPosition(Time);
	return true;
}

bool UAnimMontageService::PlayPreview(const FString& MontagePath, const FString& StartSection)
{
	UAnimMontage* Montage = LoadMontage(MontagePath);
	if (!Montage) return false;

	// Empty StartSection plays from the beginning: the section at time 0 (INDEX_NONE when the montage has none).
	const int32 SectionIndex = StartSection.IsEmpty()
		? Montage->GetSectionIndexFromPosition(0.0f)
		: Montage->GetSectionIndex(FName(*StartSection));
	if (!StartSection.IsEmpty() && SectionIndex == INDEX_NONE)
	{
		UE_LOG(LogTemp, Warning, TEXT("UAnimMontageService::PlayPreview: Section '%s' not found"), *StartSection);
		return false;
	}

	FString Error;
	UAnimPreviewInstance* Preview = VibeUE::AnimPreview::FindPreviewInstance(Montage, /*bOpenEditor=*/true, Error);
	if (!Preview)
	{
		UE_LOG(LogTemp, Warning, TEXT("UAnimMontageService::PlayPreview: %s"), *Error);
		return false;
	}

	// The montage editor's own Play: restarts the montage from the section and plays the sections in order.
	Preview->MontagePreview_PreviewNormal(SectionIndex, /*bPlay=*/true);
	return true;
}

// =================================================================================================
// Reflected forms (Python and MCP) of the functions that hand their result back through a reference.
// Epic's ToolsetRegistry publishes an output reference parameter as a required INPUT of the MCP tool
// and returns only the return value, so each of these returns its result instead, and fails the way
// Epic's own toolsets do: with a script error (a Python exception, an MCP tool error). Issue #687.
// =================================================================================================

FMontageInfo UAnimMontageService::GetMontageInfo(const FString& MontagePath)
{
	FMontageInfo Result;
	const VibeUE::FToolFailureLog FailureLog;
	if (!GetMontageInfo(MontagePath, Result))
	{
		VibeUE::RaiseToolError(TEXT("GetMontageInfo"), FString::Printf(TEXT("no AnimMontage could be loaded from '%s'"), *MontagePath), FailureLog);
	}
	return Result;
}

FMontageSectionInfo UAnimMontageService::GetSectionInfo(const FString& MontagePath, const FString& SectionName)
{
	FMontageSectionInfo Result;
	const VibeUE::FToolFailureLog FailureLog;
	if (!GetSectionInfo(MontagePath, SectionName, Result))
	{
		VibeUE::RaiseToolError(TEXT("GetSectionInfo"), FString::Printf(TEXT("section '%s' was not found in '%s'"), *SectionName, *MontagePath), FailureLog);
	}
	return Result;
}

FSlotTrackInfo UAnimMontageService::GetSlotTrackInfo(const FString& MontagePath, int32 TrackIndex)
{
	FSlotTrackInfo Result;
	const VibeUE::FToolFailureLog FailureLog;
	if (!GetSlotTrackInfo(MontagePath, TrackIndex, Result))
	{
		VibeUE::RaiseToolError(TEXT("GetSlotTrackInfo"), FString::Printf(TEXT("slot track %d was not found in '%s'"), TrackIndex, *MontagePath), FailureLog);
	}
	return Result;
}

FAnimSegmentInfo UAnimMontageService::GetAnimSegmentInfo(const FString& MontagePath, int32 TrackIndex, int32 SegmentIndex)
{
	FAnimSegmentInfo Result;
	const VibeUE::FToolFailureLog FailureLog;
	if (!GetAnimSegmentInfo(MontagePath, TrackIndex, SegmentIndex, Result))
	{
		VibeUE::RaiseToolError(TEXT("GetAnimSegmentInfo"), FString::Printf(TEXT("segment %d of slot track %d was not found in '%s'"), SegmentIndex, TrackIndex, *MontagePath), FailureLog);
	}
	return Result;
}

FTransform UAnimMontageService::GetRootMotionAtTime(const FString& MontagePath, float Time)
{
	FTransform Result = FTransform::Identity;
	const VibeUE::FToolFailureLog FailureLog;
	if (!GetRootMotionAtTime(MontagePath, Time, Result))
	{
		VibeUE::RaiseToolError(TEXT("GetRootMotionAtTime"), FString::Printf(TEXT("root motion could not be read from '%s'"), *MontagePath), FailureLog);
	}
	return Result;
}
