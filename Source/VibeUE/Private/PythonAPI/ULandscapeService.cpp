// Copyright Buckley Builds LLC 2026 All Rights Reserved.

#include "PythonAPI/ULandscapeService.h"
#include "Utils/VibeUEToolError.h"
#include "Landscape.h"
#include "LandscapeBlueprintBrushBase.h"
#include "LandscapeProxy.h"
#include "LandscapeStreamingProxy.h"
#include "LandscapeInfo.h"
#include "LandscapeComponent.h"
#include "LandscapeEdit.h"
#include "LandscapeEditorUtils.h"
#include "LandscapeLayerInfoObject.h"
#include "LandscapeHeightfieldCollisionComponent.h"
#include "LandscapeDataAccess.h"
#include "LandscapeEditLayer.h"
#include "LandscapeEditorModule.h"
#include "LandscapeSubsystem.h"
#include "LandscapeEditTypes.h"
#include "LandscapeNaniteComponent.h"
#include "Engine/StaticMesh.h"
#include "HAL/IConsoleManager.h"
#include "LandscapeFileFormatInterface.h"
#include "EditorAssetLibrary.h"
#include "Editor.h"
#include "EditorSubsystem.h"
#include "Subsystems/EditorActorSubsystem.h"
#include "Engine/World.h"
#include "Engine/LevelStreaming.h"
#include "EngineUtils.h"
#include "WorldPartition/WorldPartition.h"
#include "WorldPartition/WorldPartitionHelpers.h"
#include "ActorPartition/ActorPartitionSubsystem.h"
#include "WorldPartition/WorldPartitionActorDescInstance.h"
#include "WorldPartition/Landscape/LandscapeActorDesc.h"
#include "Materials/MaterialInterface.h"
#include "Misc/FileHelper.h"
#include "Misc/Paths.h"
#include "Modules/ModuleManager.h"
#include "ScopedTransaction.h"
#include "LandscapeSplinesComponent.h"
#include "LandscapeSplineControlPoint.h"
#include "LandscapeSplineSegment.h"
#include "IImageWrapper.h"
#include "IImageWrapperModule.h"
#include "Engine/StaticMeshActor.h"
#include "Components/StaticMeshComponent.h"
// Write-audit + explicit save (issue B8)
#include "FileHelpers.h"
#include "Misc/PackageName.h"
#include "HAL/FileManager.h"
#include "UObject/Package.h"
#include "UObject/UObjectGlobals.h"
// Read-only landscape access (#694)
#include "Misc/ITransaction.h"
#include "Templates/UnrealTemplate.h"
// Render materials (#704)
#include "MaterialStatsCommon.h"
#include "MaterialShared.h"
#include "VertexFactory.h"
#include "Materials/Material.h"
#include "Materials/MaterialInstance.h"
#include "Materials/MaterialInstanceConstant.h"
#include "Misc/App.h"
#include "RHIStrings.h"

// =================================================================
// Helper Methods
// =================================================================

UWorld* ULandscapeService::GetEditorWorld()
{
	if (GEditor)
	{
		return GEditor->GetEditorWorldContext().World();
	}
	return nullptr;
}

ALandscape* ULandscapeService::FindLandscapeByIdentifier(const FString& NameOrLabel, bool* bOutUnavailable, FString* OutUnavailableReason)
{
	if (bOutUnavailable) { *bOutUnavailable = false; }
	if (OutUnavailableReason) { OutUnavailableReason->Reset(); }
	UWorld* World = GetEditorWorld();
	if (!World)
	{
		return nullptr;
	}

	ALandscape* Match = nullptr;
	for (TActorIterator<ALandscape> It(World, ALandscape::StaticClass(), EActorIteratorFlags::SkipPendingKill); It; ++It)
	{
		ALandscape* Landscape = *It;
		if (Landscape->GetActorLabel().Equals(NameOrLabel, ESearchCase::IgnoreCase) ||
			Landscape->GetName().Equals(NameOrLabel, ESearchCase::IgnoreCase))
		{
			if (Match && Match != Landscape)
			{
				if (bOutUnavailable) { *bOutUnavailable = true; }
				if (OutUnavailableReason) { *OutUnavailableReason = FString::Printf(TEXT("Landscape identifier '%s' is ambiguous"), *NameOrLabel); }
				UE_LOG(LogTemp, Warning, TEXT("ULandscapeService: Landscape identifier '%s' is ambiguous"), *NameOrLabel);
				return nullptr;
			}
			Match = Landscape;
		}
	}
	if (Match)
	{
		for (TActorIterator<ALandscape> It(World); It; ++It)
		{
			if (*It == Match) { return Match; }
		}
		if (bOutUnavailable) { *bOutUnavailable = true; }
		if (OutUnavailableReason) { *OutUnavailableReason = FString::Printf(TEXT("Landscape identifier '%s' is in an inactive level"), *NameOrLabel); }
		UE_LOG(LogTemp, Warning, TEXT("ULandscapeService: Landscape identifier '%s' is in an inactive level"), *NameOrLabel);
	}
	return nullptr;
}

ULandscapeInfo* ULandscapeService::GetLandscapeInfoForActor(ALandscapeProxy* Landscape)
{
	if (!Landscape)
	{
		return nullptr;
	}
	return Landscape->GetLandscapeInfo();
}

/**
 * Resolve a valid editing layer GUID for the given landscape.
 * GetEditingLayer() can return an invalid GUID on freshly created landscapes
 * because nothing has explicitly called SetEditingLayer(). The Landscape editor UI
 * always has a selected layer (GetCurrentEditLayerConst()), so we replicate that
 * by falling back to the first available edit layer.
 */
static FGuid ResolveEditLayerGuid(ALandscape* Landscape)
{
	FGuid LayerGuid = Landscape->GetEditingLayer();
	if (!LayerGuid.IsValid())
	{
		const TArray<ULandscapeEditLayerBase*> EditLayers = Landscape->GetEditLayers();
		if (EditLayers.Num() > 0 && EditLayers[0])
		{
			LayerGuid = EditLayers[0]->GetGuid();
			UE_LOG(LogTemp, Log, TEXT("ResolveEditLayerGuid: Falling back to first edit layer '%s' GUID=%s"),
				*EditLayers[0]->GetFName().ToString(), *LayerGuid.ToString());
		}
	}
	return LayerGuid;
}

/**
 * Read access to landscape heights and weights that neither dirties a package nor records an undo entry (#694).
 *
 * FLandscapeEditDataInterface is the engine's read-and-write cache. The first time it touches a heightmap or
 * weightmap texture it builds an FLandscapeTextureDataInfo, whose constructor calls
 * Texture->Modify(bShouldDirtyPackage) (LandscapeEditInterface.cpp; the engine's own comment there says the better
 * fix would be not to call Modify for a read). bShouldDirtyPackage defaults to true, so every read marked the map
 * dirty, and while a transaction is open (execute_python runs each script inside one) Modify also saved the texture
 * into it: an undo entry holding the heightmap textures' Source. Every reader of this service goes through this
 * struct instead of a bare FLandscapeEditDataInterface / TAlphamapAccessor:
 *  - SetShouldDirtyPackage(false) (what FLandscapeDoNotDirtyScope does) makes that Modify leave the package alone;
 *  - GUndo is hidden for the struct's lifetime, so Modify finds no transaction to record into;
 *  - nothing is uploaded to the GPU on destruction (a read queues no update region anyway).
 * The read calls themselves are the engine's, unchanged, so the values are the same to the bit. Writers must not
 * use it: they need both the dirty flag and the undo record.
 */
struct FLandscapeReadOnlyAccess
{
	explicit FLandscapeReadOnlyAccess(ULandscapeInfo* InLandscapeInfo)
		: UndoGuard(GUndo, nullptr)
		, Edit(InLandscapeInfo, /*bInUploadTextureChangesToGPU=*/ false)
	{
		Edit.SetShouldDirtyPackage(false);
	}

	/** Reads the given edit layer's own heights instead of the merged view. */
	FLandscapeReadOnlyAccess(ULandscapeInfo* InLandscapeInfo, const FGuid& InEditLayerGuid)
		: UndoGuard(GUndo, nullptr)
		, Edit(InLandscapeInfo, InEditLayerGuid, /*bInUploadTextureChangesToGPU=*/ false)
	{
		Edit.SetShouldDirtyPackage(false);
	}

	FLandscapeReadOnlyAccess(const FLandscapeReadOnlyAccess&) = delete;
	FLandscapeReadOnlyAccess& operator=(const FLandscapeReadOnlyAccess&) = delete;

	// Declared first so it is released last: Edit unlocks its textures (and runs their destructors) with GUndo still hidden.
	TGuardValue<ITransaction*> UndoGuard;
	FLandscapeEditDataInterface Edit;
};

/**
 * Write a rectangle of uint16 heights into the current editing layer, updating BOTH stored copies of every vertex on a
 * component border (#717). Every height writer of this service goes through here.
 *
 * A vertex on a component border is stored once in each component that shares it. FHeightmapAccessor::SetData ->
 * FLandscapeEditDataInterface::SetHeightData picks the components to write with CalcComponentIndicesNoOverlap, which
 * leaves out the component above / left of the rectangle when the rectangle starts on a border, and the component
 * below / right of it when it ends on one (a rectangle lying on a border gets one side only). That component's copy
 * keeps the old height and the edit-layer merge keeps it, so the whole border row of the write never shows. The fix:
 * write one more ring of vertices around the rectangle (clamped to the landscape), with the layer's own current
 * heights, so the components on both sides of each border vertex are in the write. The ring's heights do not change;
 * as edge vertices of the write, their normals are left as they were.
 *
 * Must run inside the caller's FScopedSetLandscapeEditingLayer: the ring is read from, and everything written to, the
 * shared editing layer, exactly what FHeightmapAccessor uses.
 */
static void SetEditLayerHeights(ULandscapeInfo* LandscapeInfo, int32 X1, int32 Y1, int32 X2, int32 Y2, const uint16* HeightData)
{
	int32 MinX = X1, MinY = Y1, MaxX = X2, MaxY = Y2;
	LandscapeInfo->GetLandscapeExtent(MinX, MinY, MaxX, MaxY);
	const int32 WX1 = FMath::Max(MinX, X1 - 1), WY1 = FMath::Max(MinY, Y1 - 1);
	const int32 WX2 = FMath::Min(MaxX, X2 + 1), WY2 = FMath::Min(MaxY, Y2 + 1);

	TArray<uint16> Ringed;
	const uint16* WriteData = HeightData;
	if (WX1 != X1 || WY1 != Y1 || WX2 != X2 || WY2 != Y2)
	{
		const int32 Width = X2 - X1 + 1;
		const int32 RingedWidth = WX2 - WX1 + 1;
		Ringed.SetNumZeroed(RingedWidth * (WY2 - WY1 + 1));
		{
			// Destroyed before the accessor below locks the same textures for writing.
			FLandscapeReadOnlyAccess Read(LandscapeInfo);
			int32 RX1 = WX1, RY1 = WY1, RX2 = WX2, RY2 = WY2;   // GetHeightData narrows these; the buffer keeps the ringed rect
			Read.Edit.GetHeightData(RX1, RY1, RX2, RY2, Ringed.GetData(), 0);
		}
		for (int32 Y = Y1; Y <= Y2; ++Y)
		{
			FMemory::Memcpy(&Ringed[(Y - WY1) * RingedWidth + (X1 - WX1)], &HeightData[(Y - Y1) * Width], Width * sizeof(uint16));
		}
		WriteData = Ringed.GetData();
	}

	FHeightmapAccessor<false> HeightmapAccessor(LandscapeInfo);
	HeightmapAccessor.SetData(WX1, WY1, WX2, WY2, WriteData);
	HeightmapAccessor.Flush();
}

/**
 * Write a rectangle of uint16 heights through the edit-layer system (issue #524).
 * FLandscapeEditDataInterface::SetHeightData bypasses edit layers: the heights reach the merged
 * runtime heightmap but the per-layer data keeps its old values, so the next layer-content
 * resolve (triggered by any layer-aware edit such as sculpt_at_location/flatten_at_location)
 * rebuilds the heightmap from layer data and silently reverts the edit in unpredictable,
 * component-sized chunks far from the later edit's brush. Every height writer must use this
 * helper (or an equivalent FScopedSetLandscapeEditingLayer + SetEditLayerHeights block, never a bare FHeightmapAccessor: #717).
 * Any FLandscapeEditDataInterface used to read the source heights must be destroyed first.
 *
 * The HeightData rect passed here MUST have been read from the SAME edit layer via
 * ReadEditLayerHeights (never the merged multi-layer view) and MUST use the original,
 * un-narrowed rect/stride — see ReadEditLayerHeights for the two World Partition hazards this
 * avoids. FHeightmapAccessor::SetData writes only cells whose component is loaded, so vertices on
 * unloaded / absent components are skipped rather than zeroed.
 */
static void WriteHeightsToEditLayer(ALandscape* Landscape, ULandscapeInfo* LandscapeInfo,
	int32 MinX, int32 MinY, int32 MaxX, int32 MaxY, const uint16* HeightData)
{
	const FGuid EditLayerGuid = ResolveEditLayerGuid(Landscape);
	FScopedSetLandscapeEditingLayer EditLayerScope(
		Landscape,
		EditLayerGuid,
		[Landscape]()
		{
			if (Landscape)
			{
				Landscape->RequestLayersContentUpdate(ELandscapeLayerUpdateMode::Update_Heightmap_All);
			}
		});

	SetEditLayerHeights(LandscapeInfo, MinX, MinY, MaxX, MaxY, HeightData);
} // ~FHeightmapAccessor: flushes and releases heightmap texture write lock

/**
 * Read a rectangle of uint16 heights from the SOURCE of the edit layer that
 * WriteHeightsToEditLayer will write into — NOT the merged multi-layer view. Reading and writing
 * the same layer is the fix for the A2 World Partition corruption. Two hazards it guards against:
 *
 *   1. Reading the MERGED view (a plain FLandscapeEditDataInterface(LandscapeInfo), which resolves
 *      to the landscape's final heightmap) and writing it back into ONE layer bakes every OTHER
 *      layer's contribution into that layer. On the next layer merge those contributions
 *      double-count (e.g. a Water edit layer re-adds its delta) and cells whose real source is a
 *      different layer are stomped — the observed "corruption far outside the brush" and
 *      "old garbage re-surfaces after a later merge". Reading the SAME layer means the cells the
 *      brush did NOT touch round-trip to their own layer-source value, so the merge is unchanged.
 *   2. Vertices whose component is not loaded / does not exist (unloaded WP cells, or a
 *      non-rectangular component layout) read back as 0; writing 0 punches the terrain to the
 *      floor. If the whole rect has no loaded component this refuses (returns false, buffer
 *      untouched) so the caller can bail; where only part of the rect is loaded,
 *      FHeightmapAccessor::SetData / FLandscapeEditDataInterface::SetHeightData already skip the
 *      missing components on write.
 *
 * Reads the same edit-layer GUID ResolveEditLayerGuid returns, so read and write stay on one
 * layer. Rect params are taken BY VALUE: GetHeightData narrows the rect it is handed to the
 * loaded-component bounds, and the caller must keep the ORIGINAL MinX..MaxY (and its stride) for
 * the matching WriteHeightsToEditLayer / FHeightmapAccessor::SetData call. The buffer is sized to
 * the original rect and zero-filled first, so unloaded cells are a deterministic 0 (never written
 * back because SetData skips their component).
 */
static bool ReadEditLayerHeights(ALandscape* Landscape, ULandscapeInfo* LandscapeInfo,
	int32 MinX, int32 MinY, int32 MaxX, int32 MaxY, TArray<uint16>& OutHeightData)
{
	const FGuid EditLayerGuid = ResolveEditLayerGuid(Landscape);
	FLandscapeEditDataInterface LandscapeEdit(LandscapeInfo, EditLayerGuid);

	TSet<ULandscapeComponent*> Components;
	LandscapeEdit.GetComponentsInRegion(MinX, MinY, MaxX, MaxY, &Components);
	if (Components.Num() == 0)
	{
		return false;
	}

	OutHeightData.SetNumZeroed((MaxX - MinX + 1) * (MaxY - MinY + 1));
	int32 X1 = MinX, Y1 = MinY, X2 = MaxX, Y2 = MaxY;
	LandscapeEdit.GetHeightData(X1, Y1, X2, Y2, OutHeightData.GetData(), 0);
	return true;
}

// =================================================================
// Write-audit instrumentation (issue B8)
//
// A World Partition landscape uses ELandscapeDirtyingMode (LandscapeSettings, default
// InLandscapeModeAndUserTriggeredChanges): an edit made outside Landscape mode — every
// VibeUE/Python edit — is NOT marked dirty on its package (ULandscapeInfo::ModifyObject /
// MarkObjectDirty add it to the modified-package list instead of calling MarkPackageDirty).
// So the editor's dirty list can be empty while the proxy packages are still written to disk
// during the edit-layer resolve. We therefore bracket the resolve with an on-disk mtime probe
// (IFileManager::GetTimeStamp on the resolved .uasset) so the report tells the truth about what
// actually reached disk, independent of the dirty flag. git status remains the ground truth.
// =================================================================
namespace
{
	struct FProxyWriteSnapshot
	{
		FString PackageName;
		FString FilePath;      // resolved .uasset path (may not exist yet)
		bool bDirtyBefore = false;
		FDateTime MTimeBefore = FDateTime::MinValue(); // MinValue == file absent
	};

	static TArray<FProxyWriteSnapshot> GPendingLandscapeWriteSnapshots;
	static FString GPendingLandscapeLabel;
	static bool GLandscapeWriteCaptureActive = false;
	static FLandscapeWriteReport GLastLandscapeWriteReport;

	// Resolve a package's on-disk .uasset filename (empty if it cannot be mapped).
	static FString ResolvePackageFilename(UPackage* Package)
	{
		if (!Package)
		{
			return FString();
		}
		const FString PackageName = Package->GetName();
		FString Filename;
		// Prefer the actual on-disk file if it already exists (returns the real extension).
		if (FPackageName::DoesPackageExist(PackageName, &Filename))
		{
			return Filename;
		}
		// Otherwise compute where it WOULD live so a first-time save can still be detected.
		if (FPackageName::TryConvertLongPackageNameToFilename(
				PackageName, Filename, FPackageName::GetAssetPackageExtension()))
		{
			return Filename;
		}
		return FString();
	}
}

void ULandscapeService::BeginLandscapeWriteCapture(ALandscapeProxy* Landscape)
{
	GPendingLandscapeWriteSnapshots.Reset();
	GPendingLandscapeLabel.Reset();
	GLandscapeWriteCaptureActive = false;

	if (!Landscape)
	{
		return;
	}
	UWorld* World = Landscape->GetWorld();
	if (!World)
	{
		return;
	}

	if (ALandscape* Parent = Landscape->GetLandscapeActor())
	{
		GPendingLandscapeLabel = Parent->GetActorLabel();
	}
	else
	{
		GPendingLandscapeLabel = Landscape->GetActorLabel();
	}

	const FGuid LandscapeGuid = Landscape->GetLandscapeGuid();
	TSet<UPackage*> Seen;
	for (TActorIterator<ALandscapeProxy> It(World); It; ++It)
	{
		ALandscapeProxy* Proxy = *It;
		if (!Proxy || Proxy->GetLandscapeGuid() != LandscapeGuid)
		{
			continue;
		}
		// GetPackage() returns the external-actor package in a WP level — the file that is written.
		UPackage* Pkg = Proxy->GetPackage();
		if (!Pkg || Seen.Contains(Pkg))
		{
			continue;
		}
		Seen.Add(Pkg);

		FProxyWriteSnapshot Snap;
		Snap.PackageName = Pkg->GetName();
		Snap.FilePath = ResolvePackageFilename(Pkg);
		Snap.bDirtyBefore = Pkg->IsDirty();
		Snap.MTimeBefore = Snap.FilePath.IsEmpty()
			? FDateTime::MinValue()
			: IFileManager::Get().GetTimeStamp(*Snap.FilePath);
		GPendingLandscapeWriteSnapshots.Add(MoveTemp(Snap));
	}

	GLandscapeWriteCaptureActive = true;
}

void ULandscapeService::FinalizeLandscapeWriteCapture(ALandscapeProxy* Landscape)
{
	if (!GLandscapeWriteCaptureActive)
	{
		return;
	}
	GLandscapeWriteCaptureActive = false;

	FLandscapeWriteReport Report;
	Report.bSuccess = true;
	Report.LandscapeLabel = GPendingLandscapeLabel;

	int32 NumWritten = 0;
	for (const FProxyWriteSnapshot& Snap : GPendingLandscapeWriteSnapshots)
	{
		FLandscapeProxyWriteInfo Info;
		Info.PackageName = Snap.PackageName;
		Info.FilePath = Snap.FilePath;
		Info.bDirtyBefore = Snap.bDirtyBefore;

		UPackage* Pkg = FindPackage(nullptr, *Snap.PackageName);
		Info.bDirtyAfter = Pkg ? Pkg->IsDirty() : Snap.bDirtyBefore;

		const FDateTime MTimeAfter = Snap.FilePath.IsEmpty()
			? FDateTime::MinValue()
			: IFileManager::Get().GetTimeStamp(*Snap.FilePath);
		Info.FileSizeBytes = Snap.FilePath.IsEmpty()
			? -1
			: IFileManager::Get().FileSize(*Snap.FilePath);

		const bool bExistsNow = (MTimeAfter != FDateTime::MinValue());
		const bool bExistedBefore = (Snap.MTimeBefore != FDateTime::MinValue());
		// Written during the call if the file newly appeared or its mtime advanced.
		Info.bWrittenToDisk = bExistsNow && (!bExistedBefore || MTimeAfter > Snap.MTimeBefore);
		if (Info.bWrittenToDisk)
		{
			++NumWritten;
		}

		Report.Proxies.Add(MoveTemp(Info));
	}

	Report.NumProxiesDirtied = Report.Proxies.Num();
	Report.NumWrittenToDisk = NumWritten;
	Report.bAnyWrittenToDisk = (NumWritten > 0);

	if (NumWritten > 0)
	{
		Report.Summary = FString::Printf(
			TEXT("%d proxies dirtied; %d written to disk by the edit-layer flush (mtime changed)"),
			Report.NumProxiesDirtied, NumWritten);
	}
	else
	{
		Report.Summary = FString::Printf(
			TEXT("%d proxies dirtied; 0 written to disk during the call"),
			Report.NumProxiesDirtied);
	}

	GLastLandscapeWriteReport = Report;

	// Informational (Log, never Error): every height writer emits this honest line.
	UE_LOG(LogTemp, Log, TEXT("Landscape write ['%s']: %s"), *Report.LandscapeLabel, *Report.Summary);

	GPendingLandscapeWriteSnapshots.Reset();
}

void ULandscapeService::UpdateLandscapeAfterHeightEdit(ALandscapeProxy* Landscape)
{
	if (!Landscape)
	{
		return;
	}

	UWorld* World = Landscape->GetWorld();
	if (!World)
	{
		return;
	}

	// Snapshot the on-disk state of every proxy package sharing this GUID BEFORE the edit-layer
	// resolve below (ForceUpdateLayersContent), so FinalizeLandscapeWriteCapture can tell whether
	// the engine wrote them to disk during this call regardless of the dirty flag (issue B8).
	BeginLandscapeWriteCapture(Landscape);

	// Process any queued edit-layer content update synchronously. RequestLayersContentUpdate
	// only queues a merge for the next editor tick, so without this, height reads in the same
	// Python call (FLandscapeEditDataInterface reads the merged heightmap) return stale
	// pre-edit values, and collision below would be rebuilt from stale data too.
	// Note: ForceUpdateLayersContent only processes already-requested updates — unlike
	// ForceLayersFullUpdate, it does NOT force a full weightmap resolve.
	if (ALandscape* LandscapeActor = Landscape->GetLandscapeActor())
	{
		LandscapeActor->ForceUpdateLayersContent();
	}

	// Update every proxy that belongs to this landscape GUID. In partitioned levels,
	// components can be distributed across proxies, so updating only one actor can leave
	// terrain in a partially refreshed state.
	const FGuid LandscapeGuid = Landscape->GetLandscapeGuid();
	for (TActorIterator<ALandscapeProxy> It(World); It; ++It)
	{
		ALandscapeProxy* Proxy = *It;
		if (!Proxy || Proxy->GetLandscapeGuid() != LandscapeGuid)
		{
			continue;
		}

		for (ULandscapeComponent* Component : Proxy->LandscapeComponents)
		{
			if (!Component)
			{
				continue;
			}

			ULandscapeHeightfieldCollisionComponent* CollisionComp = Component->GetCollisionComponent();
			if (CollisionComp)
			{
				CollisionComp->RecreateCollision();
			}

			// Refresh material instances so weight map textures stay valid
			// after height edits. Without this, layer queries may find 0 layers.
			Component->UpdateMaterialInstances();

			Component->MarkRenderStateDirty();
			Component->UpdateComponentToWorld();
		}

		Proxy->MarkPackageDirty();
	}

	// Re-probe the proxy packages now that the resolve has run: record dirty state and whether
	// each .uasset was written to disk during this call, and emit the honest log line (issue B8).
	FinalizeLandscapeWriteCapture(Landscape);
}

FLandscapeWriteReport ULandscapeService::GetLastLandscapeWrite()
{
	if (!GLastLandscapeWriteReport.bSuccess)
	{
		FLandscapeWriteReport Empty;
		Empty.bSuccess = false;
		Empty.ErrorMessage = TEXT("No landscape height write has run in this editor session yet.");
		return Empty;
	}
	return GLastLandscapeWriteReport;
}

FLandscapeSaveResult ULandscapeService::SaveLandscape(const FString& LandscapeNameOrLabel)
{
	FLandscapeSaveResult Result;
	Result.LandscapeLabel = LandscapeNameOrLabel;

	UWorld* World = GetEditorWorld();
	if (!World)
	{
		Result.ErrorMessage = TEXT("SaveLandscape: no editor world available.");
		UE_LOG(LogTemp, Warning, TEXT("%s"), *Result.ErrorMessage);
		return Result;
	}

	// Resolve the landscape GUID from any actor (parent ALandscape or a streaming proxy)
	// matching the name/label.
	FGuid TargetGuid;
	ALandscapeProxy* Matched = nullptr;
	for (TActorIterator<ALandscapeProxy> It(World); It; ++It)
	{
		ALandscapeProxy* Proxy = *It;
		if (!Proxy)
		{
			continue;
		}
		if (Proxy->GetActorLabel().Equals(LandscapeNameOrLabel, ESearchCase::IgnoreCase) ||
			Proxy->GetName().Equals(LandscapeNameOrLabel, ESearchCase::IgnoreCase))
		{
			Matched = Proxy;
			TargetGuid = Proxy->GetLandscapeGuid();
			break;
		}
	}

	if (!Matched)
	{
		Result.ErrorMessage = FString::Printf(
			TEXT("SaveLandscape: no landscape actor named or labelled '%s'."), *LandscapeNameOrLabel);
		UE_LOG(LogTemp, Warning, TEXT("%s"), *Result.ErrorMessage);
		return Result;
	}
	if (ALandscape* ParentActor = Matched->GetLandscapeActor())
	{
		Result.LandscapeLabel = ParentActor->GetActorLabel();
	}

	// Collect the parent plus every proxy sharing the GUID, de-duplicated by package.
	TArray<UPackage*> Packages;
	TSet<UPackage*> Seen;
	for (TActorIterator<ALandscapeProxy> It(World); It; ++It)
	{
		ALandscapeProxy* Proxy = *It;
		if (!Proxy || Proxy->GetLandscapeGuid() != TargetGuid)
		{
			continue;
		}
		UPackage* Pkg = Proxy->GetPackage();
		if (Pkg && !Seen.Contains(Pkg))
		{
			Seen.Add(Pkg);
			Packages.Add(Pkg);
		}
	}

	Result.NumRequested = Packages.Num();
	if (Packages.Num() == 0)
	{
		Result.ErrorMessage = TEXT("SaveLandscape: resolved zero packages to save.");
		UE_LOG(LogTemp, Warning, TEXT("%s"), *Result.ErrorMessage);
		return Result;
	}

	// bOnlyDirty=false: save regardless of the (unreliable) dirty flag.
	const bool bSaved = UEditorLoadingAndSavingUtils::SavePackages(Packages, /*bOnlyDirty=*/false);
	if (bSaved)
	{
		for (UPackage* Pkg : Packages)
		{
			Result.SavedPackages.Add(Pkg->GetName());
		}
		Result.bSuccess = true;
		UE_LOG(LogTemp, Log, TEXT("SaveLandscape: saved %d package(s) for landscape '%s'."),
			Packages.Num(), *Result.LandscapeLabel);
	}
	else
	{
		Result.ErrorMessage = FString::Printf(
			TEXT("SaveLandscape: SavePackages reported failure saving %d package(s) for '%s' "
				 "(e.g. a read-only/source-controlled file)."),
			Packages.Num(), *Result.LandscapeLabel);
		UE_LOG(LogTemp, Warning, TEXT("%s"), *Result.ErrorMessage);
	}
	return Result;
}

namespace
{
	int32 CountUnloadedLandscapeProxies(const ALandscape* Landscape);  // defined with the World Partition helpers below

	/** Empty when CreateLandscape accepts these sizes; otherwise why not. */
	FString LandscapeSizeError(
		int32 QuadsPerSection, int32 SectionsPerComponent, int32 ComponentCountX, int32 ComponentCountY)
	{
		const TArray<int32> ValidQuadSizes = { 7, 15, 31, 63, 127, 255 };
		if (!ValidQuadSizes.Contains(QuadsPerSection))
		{
			return FString::Printf(
				TEXT("Invalid QuadsPerSection: %d. Must be one of: 7, 15, 31, 63, 127, 255"), QuadsPerSection);
		}
		if (SectionsPerComponent < 1 || SectionsPerComponent > 2)
		{
			return FString::Printf(TEXT("Invalid SectionsPerComponent: %d. Must be 1 or 2"), SectionsPerComponent);
		}
		if (ComponentCountX < 1 || ComponentCountY < 1)
		{
			return TEXT("ComponentCountX and ComponentCountY must be >= 1");
		}
		return FString();
	}

	/** Most components per World Partition streaming proxy per axis (up to 16 x 16 = 256 per proxy) the editor
	 *  creates: the New Landscape tool's range (LandscapeEditorObject.h, WorldPartitionGridSize ClampMin=1,
	 *  ClampMax=16) and LandscapeEditorSubsystem's refusal. The engine's ChangeGridSize does not validate the
	 *  grid-size range. */
	constexpr int32 MaxWorldPartitionGridSize = 16;

	/** Empty when CreateLandscape accepts this grid size: the service's 0 (one landscape actor, no grid; not an
	 *  engine grid size) or the editor's 1 to MaxWorldPartitionGridSize components per proxy per axis. */
	FString WorldPartitionGridSizeError(int32 WorldPartitionGridSize)
	{
		if (WorldPartitionGridSize < 0 || WorldPartitionGridSize > MaxWorldPartitionGridSize)
		{
			return FString::Printf(TEXT("WorldPartitionGridSize %d is out of range. Use 0 for one landscape actor, ")
				TEXT("or 1 to %d components per streaming proxy per axis (up to %d per proxy) in a World Partition ")
				TEXT("level. Nothing was created."),
				WorldPartitionGridSize, MaxWorldPartitionGridSize, MaxWorldPartitionGridSize * MaxWorldPartitionGridSize);
		}
		return FString();
	}
}

void ULandscapeService::PopulateLandscapeInfo(ALandscapeProxy* Landscape, FLandscapeInfo_Custom& OutInfo)
{
	if (!Landscape)
	{
		return;
	}

	OutInfo.ActorName = Landscape->GetName();
	OutInfo.ActorLabel = Landscape->GetActorLabel();
	OutInfo.Location = Landscape->GetActorLocation();
	OutInfo.Rotation = Landscape->GetActorRotation();
	OutInfo.Scale = Landscape->GetActorScale3D();
	OutInfo.ComponentSizeQuads = Landscape->ComponentSizeQuads;
	OutInfo.SubsectionSizeQuads = Landscape->SubsectionSizeQuads;
	OutInfo.NumSubsections = Landscape->NumSubsections;
	OutInfo.NumComponents = Landscape->LandscapeComponents.Num();

	ULandscapeInfo* Info = Landscape->GetLandscapeInfo();
	if (Info)
	{
		// Under World Partition the landscape actor owns no components: they live in its streaming proxies.
		// Count the loaded ones of the whole landscape instead (the landscape info maps each of them once).
		if (Landscape->IsA<ALandscape>())
		{
			OutInfo.NumComponents = Info->XYtoComponentMap.Num();
		}
		OutInfo.UnloadedProxyCount = CountUnloadedLandscapeProxies(Info->LandscapeActor.Get());

		// The loaded extent covers loaded proxies only, and nothing (MAX_int32..MIN_int32) when none is loaded;
		// the complete extent adds the grid cell of each unloaded proxy.
		const FIntRect Extent = Info->GetCompleteLandscapeExtent();
		if (Extent.Min.X <= Extent.Max.X && Extent.Min.Y <= Extent.Max.Y)
		{
			OutInfo.ResolutionX = Extent.Max.X - Extent.Min.X + 1;
			OutInfo.ResolutionY = Extent.Max.Y - Extent.Min.Y + 1;
		}
	}

	// Material
	if (Landscape->GetLandscapeMaterial())
	{
		OutInfo.MaterialPath = Landscape->GetLandscapeMaterial()->GetPathName();
	}

	// Layer info
	if (Info)
	{
		for (const FLandscapeInfoLayerSettings& LayerSettings : Info->Layers)
		{
			FLandscapeLayerInfo_Custom LayerInfo;
			if (LayerSettings.LayerInfoObj)
			{
				LayerInfo.LayerName = LayerSettings.LayerInfoObj->GetLayerName().ToString();
				LayerInfo.LayerInfoPath = LayerSettings.LayerInfoObj->GetPathName();
				LayerInfo.bIsWeightBlended = LayerSettings.LayerInfoObj->GetBlendMethod() != ELandscapeTargetLayerBlendMethod::None;
			}
			else
			{
				LayerInfo.LayerName = LayerSettings.GetLayerName().ToString();
			}
			OutInfo.Layers.Add(LayerInfo);
		}
	}
}

// =================================================================
// Discovery Operations
// =================================================================

TArray<FLandscapeInfo_Custom> ULandscapeService::ListLandscapes()
{
	TArray<FLandscapeInfo_Custom> Result;

	UWorld* World = GetEditorWorld();
	if (!World)
	{
		UE_LOG(LogTemp, Warning, TEXT("ULandscapeService::ListLandscapes: No editor world available"));
		return Result;
	}

	for (TActorIterator<ALandscapeProxy> It(World); It; ++It)
	{
		FLandscapeInfo_Custom Info;
		PopulateLandscapeInfo(*It, Info);
		Result.Add(Info);
	}

	return Result;
}

bool ULandscapeService::GetLandscapeInfo(const FString& LandscapeNameOrLabel, FLandscapeInfo_Custom& OutInfo)
{
	ALandscape* Landscape = FindLandscapeByIdentifier(LandscapeNameOrLabel);
	if (!Landscape)
	{
		UE_LOG(LogTemp, Warning, TEXT("ULandscapeService::GetLandscapeInfo: Landscape identifier '%s' could not be resolved"), *LandscapeNameOrLabel);
		return false;
	}

	PopulateLandscapeInfo(Landscape, OutInfo);
	return true;
}

// =================================================================
// Lifecycle Operations
// =================================================================

FLandscapeCreateResult ULandscapeService::CreateLandscape(
	FVector Location,
	FRotator Rotation,
	FVector Scale,
	int32 SectionsPerComponent,
	int32 QuadsPerSection,
	int32 ComponentCountX,
	int32 ComponentCountY,
	const FString& LandscapeLabel,
	int32 WorldPartitionGridSize)
{
	FLandscapeCreateResult Result;

	UWorld* World = GetEditorWorld();
	if (!World)
	{
		Result.ErrorMessage = TEXT("No editor world available");
		UE_LOG(LogTemp, Error, TEXT("ULandscapeService::CreateLandscape: %s"), *Result.ErrorMessage);
		return Result;
	}

	// A negative size used to make one actor and a size above the editor's range was passed to ChangeGridSize.
	Result.ErrorMessage = WorldPartitionGridSizeError(WorldPartitionGridSize);
	if (!Result.ErrorMessage.IsEmpty())
	{
		UE_LOG(LogTemp, Error, TEXT("ULandscapeService::CreateLandscape: %s"), *Result.ErrorMessage);
		return Result;
	}

	// Validate the WP request up front — ChangeGridSize is a silent no-op in a
	// non-partitioned world, so failing late would leave a monolithic landscape
	// while claiming success (issue #394).
	ULandscapeSubsystem* LandscapeSubsystem = World->GetSubsystem<ULandscapeSubsystem>();
	if (WorldPartitionGridSize > 0 && (!LandscapeSubsystem || !LandscapeSubsystem->IsGridBased()))
	{
		Result.ErrorMessage = TEXT("WorldPartitionGridSize requires a World Partition level — the current level is not partitioned. Create in a WP level, or omit the parameter for a monolithic landscape.");
		UE_LOG(LogTemp, Error, TEXT("ULandscapeService::CreateLandscape: %s"), *Result.ErrorMessage);
		return Result;
	}

	// Validate parameters (ResizeLandscape runs the same check before it deletes anything)
	Result.ErrorMessage = LandscapeSizeError(QuadsPerSection, SectionsPerComponent, ComponentCountX, ComponentCountY);
	if (!Result.ErrorMessage.IsEmpty())
	{
		UE_LOG(LogTemp, Error, TEXT("ULandscapeService::CreateLandscape: %s"), *Result.ErrorMessage);
		return Result;
	}

	// A timed-out create_landscape call keeps running and usually completes, so a
	// blind retry would stack a second landscape under the same label.
	if (!LandscapeLabel.IsEmpty() && LandscapeExists(LandscapeLabel))
	{
		Result.ErrorMessage = FString::Printf(
			TEXT("Landscape '%s' already exists. A timed-out create_landscape may still have completed in the background — check landscape_exists() before retrying, or delete the existing landscape / use a different label."),
			*LandscapeLabel);
		UE_LOG(LogTemp, Error, TEXT("ULandscapeService::CreateLandscape: %s"), *Result.ErrorMessage);
		return Result;
	}

	FScopedTransaction Transaction(NSLOCTEXT("LandscapeService", "CreateLandscape", "Create Landscape"));

	// Calculate total resolution
	int32 ComponentSizeQuads = QuadsPerSection * SectionsPerComponent;
	int32 SizeX = ComponentCountX * ComponentSizeQuads + 1;
	int32 SizeY = ComponentCountY * ComponentSizeQuads + 1;

	// Create flat heightmap data (mid-height = 32768 for uint16)
	TArray<uint16> HeightData;
	HeightData.SetNumZeroed(SizeX * SizeY);
	for (int32 i = 0; i < HeightData.Num(); i++)
	{
		HeightData[i] = 32768; // Mid-height (flat terrain)
	}

	// Create the landscape
	TMap<FGuid, TArray<uint16>> HeightDataPerLayers;
	TMap<FGuid, TArray<FLandscapeImportLayerInfo>> MaterialLayerDataPerLayers;

	// IMPORTANT: Import() internally looks up height data using FGuid() (default/empty GUID),
	// NOT the landscape GUID parameter. The InGuid param is only used for SetLandscapeGuid().
	FGuid LandscapeGuid = FGuid::NewGuid();
	HeightDataPerLayers.Add(FGuid(), MoveTemp(HeightData));
	MaterialLayerDataPerLayers.Add(FGuid(), TArray<FLandscapeImportLayerInfo>());

	ALandscape* NewLandscape = World->SpawnActor<ALandscape>(Location, Rotation);
	if (!NewLandscape)
	{
		Result.ErrorMessage = TEXT("Failed to spawn landscape actor");
		UE_LOG(LogTemp, Error, TEXT("ULandscapeService::CreateLandscape: %s"), *Result.ErrorMessage);
		return Result;
	}

	NewLandscape->SetActorScale3D(Scale);
	NewLandscape->SetLandscapeGuid(LandscapeGuid);

	TArrayView<const FLandscapeLayer> EmptyLayers;
	NewLandscape->Import(
		LandscapeGuid,
		0, 0,
		SizeX - 1, SizeY - 1,
		SectionsPerComponent, QuadsPerSection,
		HeightDataPerLayers,
		nullptr, // HeightmapFileName
		MaterialLayerDataPerLayers,
		ELandscapeImportAlphamapType::Additive,
		EmptyLayers
	);

	// Set label if provided
	if (!LandscapeLabel.IsEmpty())
	{
		NewLandscape->SetActorLabel(LandscapeLabel);
	}

	// Register landscape info
	ULandscapeInfo* LandscapeInfo = NewLandscape->GetLandscapeInfo();
	if (LandscapeInfo)
	{
		LandscapeInfo->UpdateComponentLayerAllowList();
	}

	// World Partition: split the freshly imported landscape into a grid of
	// ALandscapeStreamingProxy actors — the same call the editor's New Landscape
	// tool makes in a WP world (issue #394). Edit ops already fan out across
	// proxies by landscape GUID, so everything downstream keeps working.
	if (WorldPartitionGridSize > 0 && LandscapeSubsystem)
	{
		if (!LandscapeInfo)
		{
			Result.ErrorMessage = TEXT("Landscape imported but has no LandscapeInfo — cannot apply World Partition grid size");
			UE_LOG(LogTemp, Error, TEXT("ULandscapeService::CreateLandscape: %s"), *Result.ErrorMessage);
			return Result;
		}
		LandscapeSubsystem->ChangeGridSize(LandscapeInfo, static_cast<uint32>(WorldPartitionGridSize));
		UE_LOG(LogTemp, Log, TEXT("ULandscapeService::CreateLandscape: Applied World Partition grid size %d (landscape split into streaming proxies)"), WorldPartitionGridSize);
	}

	Result.bSuccess = true;
	Result.ActorLabel = NewLandscape->GetActorLabel();

	UE_LOG(LogTemp, Log, TEXT("ULandscapeService::CreateLandscape: Created landscape '%s' (%dx%d vertices, %d components)"),
		*Result.ActorLabel, SizeX, SizeY, ComponentCountX * ComponentCountY);

	return Result;
}

bool ULandscapeService::DeleteLandscape(const FString& LandscapeNameOrLabel, bool bIncludeProxies)
{
	ALandscape* Landscape = FindLandscapeByIdentifier(LandscapeNameOrLabel);
	if (!Landscape)
	{
		UE_LOG(LogTemp, Warning, TEXT("ULandscapeService::DeleteLandscape: Landscape identifier '%s' could not be resolved"), *LandscapeNameOrLabel);
		return false;
	}

	UWorld* World = GetEditorWorld();
	if (!World)
	{
		return false;
	}

	ULandscapeInfo* LandscapeInfo = Landscape->GetLandscapeInfo();
	const FGuid LandscapeGuid = Landscape->GetLandscapeGuid();

	FScopedTransaction Transaction(NSLOCTEXT("LandscapeService", "DeleteLandscape", "Delete Landscape"));

	// World Partition: destroy the streaming proxies that share this landscape's GUID BEFORE the
	// parent, and unregister each from the ULandscapeInfo FIRST. Destroying a proxy while the
	// LandscapeInfo still references it is the crash the skill's destroy_actor loop hit (A11) —
	// the editor's own delete unregisters, then destroys, then rebuilds the info (below).
	if (bIncludeProxies)
	{
		TArray<ALandscapeStreamingProxy*> Proxies;
		for (TActorIterator<ALandscapeStreamingProxy> It(World); It; ++It)
		{
			ALandscapeStreamingProxy* Proxy = *It;
			if (Proxy && Proxy->GetLandscapeGuid() == LandscapeGuid)
			{
				Proxies.Add(Proxy);
			}
		}

		for (ALandscapeStreamingProxy* Proxy : Proxies)
		{
			if (LandscapeInfo)
			{
				LandscapeInfo->UnregisterActor(Proxy);
			}
			if (!World->DestroyActor(Proxy))
			{
				UE_LOG(LogTemp, Warning, TEXT("ULandscapeService::DeleteLandscape: Failed to destroy streaming proxy '%s' of landscape '%s'"),
					*Proxy->GetName(), *LandscapeNameOrLabel);
				return false;
			}
		}

		if (Proxies.Num() > 0)
		{
			UE_LOG(LogTemp, Log, TEXT("ULandscapeService::DeleteLandscape: Destroyed %d streaming prox%s of landscape '%s'"),
				Proxies.Num(), Proxies.Num() == 1 ? TEXT("y") : TEXT("ies"), *LandscapeNameOrLabel);
		}
	}

	// Unregister and destroy the parent last, mirroring the proxy path above.
	if (LandscapeInfo)
	{
		LandscapeInfo->UnregisterActor(Landscape);
	}

	const bool bDestroyed = World->DestroyActor(Landscape);
	if (!bDestroyed)
	{
		UE_LOG(LogTemp, Warning, TEXT("ULandscapeService::DeleteLandscape: Failed to destroy landscape actor '%s'"), *LandscapeNameOrLabel);
		return false;
	}

	UE_LOG(LogTemp, Log, TEXT("ULandscapeService::DeleteLandscape: Destroyed landscape '%s'"), *LandscapeNameOrLabel);

	// Rebuild the per-world LandscapeInfo map so the now-empty GUID entry (and any dangling proxy
	// references) are cleaned up — the same call ULandscapeSubsystem::ChangeGridSize makes.
	ULandscapeInfo::RecreateLandscapeInfo(World, /*bMapCheck=*/false);

	return true;
}

// =================================================================
// Heightmap Operations
// =================================================================

namespace LandscapeHeightmapFiles
{
	static const ILandscapeHeightmapFileFormat* FormatFor(const FString& FilePath)
	{
		ILandscapeEditorModule& LandscapeEditorModule = FModuleManager::LoadModuleChecked<ILandscapeEditorModule>(TEXT("LandscapeEditor"));
		return LandscapeEditorModule.GetHeightmapFormatByExtension(*FString::Printf(TEXT(".%s"), *FPaths::GetExtension(FilePath, false).ToLower()));
	}

	/**
	 * Load a heightmap file of exactly Width x Height vertices through Unreal's native Landscape file format
	 * importer (the stack the Landscape UI's Import uses for PNG / RAW); an extension with no registered format is
	 * read as raw little-endian uint16.
	 */
	static bool Load(const FString& FilePath, int32 Width, int32 Height, TArray<uint16>& OutData, FString& OutError)
	{
		if (const ILandscapeHeightmapFileFormat* HeightmapFormat = FormatFor(FilePath))
		{
			const FLandscapeImportData<uint16> ImportData = HeightmapFormat->Import(*FilePath, FLandscapeFileResolution(Width, Height));
			if (ImportData.ResultCode == ELandscapeImportResult::Error)
			{
				OutError = FString::Printf(TEXT("Native import failed for '%s': %s"), *FilePath, *ImportData.ErrorMessage.ToString());
				return false;
			}
			if (ImportData.Data.Num() != Width * Height)
			{
				OutError = FString::Printf(TEXT("Heightmap size mismatch for '%s': expected %dx%d (%d samples) but the file has %d samples. "
					"The heightmap file resolution must exactly match."), *FilePath, Width, Height, Width * Height, ImportData.Data.Num());
				return false;
			}
			OutData = ImportData.Data;
			return true;
		}

		TArray<uint8> FileData;
		if (!FFileHelper::LoadFileToArray(FileData, *FilePath))
		{
			OutError = FString::Printf(TEXT("Failed to load RAW file '%s'"), *FilePath);
			return false;
		}
		const int32 ExpectedBytes = Width * Height * sizeof(uint16);
		if (FileData.Num() != ExpectedBytes)
		{
			OutError = FString::Printf(TEXT("RAW file size mismatch: expected %d bytes for %dx%d, got %d bytes. "
				"The heightmap file resolution must exactly match."), ExpectedBytes, Width, Height, FileData.Num());
			return false;
		}
		OutData.SetNumUninitialized(Width * Height);
		FMemory::Memcpy(OutData.GetData(), FileData.GetData(), ExpectedBytes);
		return true;
	}

	/** The size of a heightmap file whose size the file itself settles (a PNG, or a RAW with one possible resolution). */
	static bool GetResolution(const FString& FilePath, int32& OutWidth, int32& OutHeight, FString& OutError)
	{
		const ILandscapeHeightmapFileFormat* HeightmapFormat = FormatFor(FilePath);
		if (!HeightmapFormat)
		{
			OutError = FString::Printf(TEXT("No heightmap file format for '%s': use a 16-bit PNG"), *FilePath);
			return false;
		}
		const FLandscapeFileInfo FileInfo = HeightmapFormat->Validate(*FilePath);
		if (FileInfo.ResultCode == ELandscapeImportResult::Error)
		{
			OutError = FString::Printf(TEXT("Cannot read '%s': %s"), *FilePath, *FileInfo.ErrorMessage.ToString());
			return false;
		}
		if (FileInfo.PossibleResolutions.Num() != 1)
		{
			OutError = FString::Printf(TEXT("The size of '%s' is ambiguous (%d possible resolutions, as a RAW file can be): use a 16-bit PNG"),
				*FilePath, FileInfo.PossibleResolutions.Num());
			return false;
		}
		OutWidth = (int32)FileInfo.PossibleResolutions[0].Width;
		OutHeight = (int32)FileInfo.PossibleResolutions[0].Height;
		return true;
	}
}

/** Vertices of a landscape edit layer that differ from reference heights (#703). */
struct FHeightmapCompare
{
	FString EditLayer;
	int32 NumDifferent = 0;
	FIntRect Bounds = FIntRect(-1, -1, -1, -1);
	float MaxAbsDeltaCm = 0.0f;
	TArray<FHeightmapVertexDiff> Vertices;   // the first MaxListed differing vertices, in row order
	TArray<uint16> Current;                   // the layer's heights over the compared rectangle, row-major
};

static FString EditLayerNameOf(ALandscape* Landscape, const FGuid& LayerGuid)
{
	const ULandscapeEditLayerBase* Layer = Landscape ? Landscape->GetEditLayerConst(LayerGuid) : nullptr;
	return Layer ? Layer->GetName().ToString() : FString();
}

/**
 * Compare the heights of the edit layer import_heightmap writes into (ResolveEditLayerGuid), over the rectangle
 * X1..X2 x Y1..Y2, with reference heights stored row-major from (RefOriginX, RefOriginY) with RefStride per row.
 * Read-only (FLandscapeReadOnlyAccess): dirties nothing and records nothing.
 */
static void CompareLayerWithHeights(ALandscape* Landscape, ULandscapeInfo* LandscapeInfo,
	int32 X1, int32 Y1, int32 X2, int32 Y2,
	int32 RefOriginX, int32 RefOriginY, int32 RefStride, const TArray<uint16>& RefHeights,
	int32 MaxListed, FHeightmapCompare& Out)
{
	const FGuid LayerGuid = ResolveEditLayerGuid(Landscape);
	Out.EditLayer = EditLayerNameOf(Landscape, LayerGuid);

	const int32 Width = X2 - X1 + 1;
	const int32 Height = Y2 - Y1 + 1;
	Out.Current.SetNumZeroed(Width * Height);
	{
		FLandscapeReadOnlyAccess Read(LandscapeInfo, LayerGuid);
		int32 RX1 = X1, RY1 = Y1, RX2 = X2, RY2 = Y2;   // GetHeightData narrows these; the buffer keeps the original rect
		Read.Edit.GetHeightData(RX1, RY1, RX2, RY2, Out.Current.GetData(), 0);
	}

	const double BaseZ = Landscape->GetActorLocation().Z;
	const double ZScale = LANDSCAPE_ZSCALE * Landscape->GetActorScale3D().Z;
	auto ToWorldZ = [BaseZ, ZScale](uint16 Value) { return static_cast<float>(BaseZ + (static_cast<double>(Value) - 32768.0) * ZScale); };

	for (int32 Y = Y1; Y <= Y2; ++Y)
	{
		for (int32 X = X1; X <= X2; ++X)
		{
			const uint16 Current = Out.Current[(Y - Y1) * Width + (X - X1)];
			const uint16 Reference = RefHeights[(Y - RefOriginY) * RefStride + (X - RefOriginX)];
			if (Current == Reference)
			{
				continue;
			}
			if (Out.NumDifferent++ == 0)
			{
				Out.Bounds = FIntRect(X, Y, X, Y);
			}
			else
			{
				Out.Bounds.Min.X = FMath::Min(Out.Bounds.Min.X, X);
				Out.Bounds.Min.Y = FMath::Min(Out.Bounds.Min.Y, Y);
				Out.Bounds.Max.X = FMath::Max(Out.Bounds.Max.X, X);
				Out.Bounds.Max.Y = FMath::Max(Out.Bounds.Max.Y, Y);
			}
			const float DeltaCm = FMath::Abs(ToWorldZ(Current) - ToWorldZ(Reference));
			Out.MaxAbsDeltaCm = FMath::Max(Out.MaxAbsDeltaCm, DeltaCm);
			if (Out.Vertices.Num() < MaxListed)
			{
				FHeightmapVertexDiff& Diff = Out.Vertices.AddDefaulted_GetRef();
				Diff.X = X;
				Diff.Y = Y;
				Diff.LandscapeValue = Current;
				Diff.FileValue = Reference;
				Diff.LandscapeHeight = ToWorldZ(Current);
				Diff.FileHeight = ToWorldZ(Reference);
			}
		}
	}
}

/**
 * The write half of import_heightmap / import_heightmap_region: the optional baseline guard (#703), then the heights
 * into the edit layer through FHeightmapAccessor, exactly as the Landscape UI's Import button does
 * (FEdModeLandscape::ImportHeightData -> FHeightmapAccessor<false>::SetData). Heights stay uint16: no float round trip.
 * Returns false (Result.ErrorMessage set, nothing written) on a refusal or an error.
 */
bool ULandscapeService::WriteImportedHeights(ALandscape* Landscape, ULandscapeInfo* LandscapeInfo,
	int32 X1, int32 Y1, int32 X2, int32 Y2, TArray<uint16>& Heights,
	const FString& ExpectedBaseline, bool bKeepHandEdits, FHeightmapImportResult& Result)
{
	const FGuid EditLayerGuid = ResolveEditLayerGuid(Landscape);
	Result.EditLayer = EditLayerNameOf(Landscape, EditLayerGuid);

	if (!ExpectedBaseline.IsEmpty())
	{
		int32 MinX, MinY, MaxX, MaxY;
		LandscapeInfo->GetLandscapeExtent(MinX, MinY, MaxX, MaxY);
		const int32 FullX = MaxX - MinX + 1;
		const int32 FullY = MaxY - MinY + 1;

		TArray<uint16> Baseline;
		FString BaselineError;
		if (!LandscapeHeightmapFiles::Load(ExpectedBaseline, FullX, FullY, Baseline, BaselineError))
		{
			Result.ErrorMessage = TEXT("ExpectedBaseline: ") + BaselineError + TEXT(" (the baseline is a full-size heightmap of the landscape). Nothing was written.");
			return false;
		}

		FHeightmapCompare Compare;
		CompareLayerWithHeights(Landscape, LandscapeInfo, X1, Y1, X2, Y2, MinX, MinY, FullX, Baseline, 1000, Compare);
		Result.NumHandEditedVertices = Compare.NumDifferent;
		if (Compare.NumDifferent > 0)
		{
			Result.HandEditMinX = Compare.Bounds.Min.X;
			Result.HandEditMinY = Compare.Bounds.Min.Y;
			Result.HandEditMaxX = Compare.Bounds.Max.X;
			Result.HandEditMaxY = Compare.Bounds.Max.Y;
			Result.bHandEditsTruncated = Compare.NumDifferent > Compare.Vertices.Num();
			Result.HandEditedVertices = Compare.Vertices;

			if (!bKeepHandEdits)
			{
				Result.bRefused = true;
				Result.ErrorMessage = FString::Printf(
					TEXT("Refused: %d vertices of edit layer '%s' in %d,%d-%d,%d differ from the expected baseline (hand sculpting the file "
						"does not know about?), bounding box %d,%d-%d,%d, largest difference %.1f cm. Nothing was written. "
						"See HandEditedVertices; carry them into the file, or pass bKeepHandEdits to keep them."),
					Compare.NumDifferent, *Result.EditLayer, X1, Y1, X2, Y2,
					Compare.Bounds.Min.X, Compare.Bounds.Min.Y, Compare.Bounds.Max.X, Compare.Bounds.Max.Y, Compare.MaxAbsDeltaCm);
				UE_LOG(LogTemp, Warning, TEXT("ULandscapeService import: %s"), *Result.ErrorMessage);
				return false;
			}

			// Merge: every vertex that differs from the baseline keeps the landscape's own height.
			const int32 Width = X2 - X1 + 1;
			for (int32 Y = Y1; Y <= Y2; ++Y)
			{
				for (int32 X = X1; X <= X2; ++X)
				{
					const int32 Index = (Y - Y1) * Width + (X - X1);
					if (Compare.Current[Index] != Baseline[(Y - MinY) * FullX + (X - MinX)])
					{
						Heights[Index] = Compare.Current[Index];
						++Result.NumHandEditsKept;
					}
				}
			}
		}
	}

	{
		FScopedTransaction Transaction(NSLOCTEXT("LandscapeService", "ImportHeightmap", "Import Heightmap"));

		FScopedSetLandscapeEditingLayer EditLayerScope(
			Landscape,
			EditLayerGuid,
			[Landscape]()
			{
				if (Landscape)
				{
					Landscape->RequestLayersContentUpdate(ELandscapeLayerUpdateMode::Update_Heightmap_All);
				}
			});

		SetEditLayerHeights(LandscapeInfo, X1, Y1, X2, Y2, Heights.GetData());   // writes both copies of border vertices (#717)
	}

	// Only update heightmap — do NOT call ForceLayersFullUpdate() which would
	// also resolve weightmap layers and potentially zero out paint weights.
	Landscape->RequestLayersContentUpdate(ELandscapeLayerUpdateMode::Update_Heightmap_All);
	UpdateLandscapeAfterHeightEdit(Landscape);

	Result.bSuccess = true;
	Result.Region = FString::Printf(TEXT("%d,%d-%d,%d"), X1, Y1, X2, Y2);
	return true;
}

namespace
{
	/**
	 * World Partition streams a landscape in proxies, and ULandscapeInfo::GetLandscapeExtent covers only the
	 * registered ones (it is built from the registered components). File I/O sized from it would read or write
	 * a plausible subset without saying so.
	 *
	 * Calls Fn for the actor desc of each of this landscape's proxies that is not loaded: the rule of the
	 * engine's private ULandscapeInfo::ForEachUnloadedProxyDesc. An unloaded proxy stays in memory until
	 * garbage collection, so a live actor counts as loaded only once it is registered with the landscape
	 * info, and a proxy deleted but not saved yet is skipped. Covers landscapes in the persistent level of a
	 * World Partition world; does nothing otherwise.
	 */
	void ForEachUnloadedLandscapeProxyDesc(
		const ALandscape* Landscape, TFunctionRef<bool(const FLandscapeActorDesc&)> Fn)
	{
		UWorld* World = Landscape ? Landscape->GetWorld() : nullptr;
		UWorldPartition* WorldPartition = World ? World->GetWorldPartition() : nullptr;
		if (!WorldPartition || !WorldPartition->IsInitialized() || Landscape->GetLevel() != World->PersistentLevel)
		{
			return;
		}
		const FGuid OriginalGuid = Landscape->GetOriginalLandscapeGuid();
		const FGuid CurrentGuid = Landscape->GetLandscapeGuid();
		auto Visit = [&](const FWorldPartitionActorDescInstance* Instance)
		{
			const FLandscapeActorDesc* Desc = static_cast<const FLandscapeActorDesc*>(Instance->GetActorDesc());
			if (!Desc->GridGuid.IsValid() || (Desc->GridGuid != OriginalGuid && Desc->GridGuid != CurrentGuid))
			{
				return true;
			}
			if (const ALandscapeProxy* Proxy = Cast<ALandscapeProxy>(Instance->GetActor()))
			{
				if (!IsValidChecked(Proxy) || Proxy->bIsRegisteredWithLandscapeInfo)
				{
					return true;
				}
			}
			return Fn(*Desc);
		};
		FWorldPartitionHelpers::ForEachActorDescInstance<ALandscapeProxy>(WorldPartition, Visit);
	}

	/** How many of Landscape's proxies are not loaded (the rule above; 0 outside World Partition). */
	int32 CountUnloadedLandscapeProxies(const ALandscape* Landscape)
	{
		int32 Unloaded = 0;
		ForEachUnloadedLandscapeProxyDesc(Landscape, [&Unloaded](const FLandscapeActorDesc&)
		{
			++Unloaded;
			return true;
		});
		return Unloaded;
	}

	/** Empty when the whole landscape is loaded; otherwise why a whole-landscape read or write must not run. */
	FString PartiallyLoadedLandscapeError(const ALandscape* Landscape, const FString& LandscapeNameOrLabel)
	{
		const int32 Unloaded = CountUnloadedLandscapeProxies(Landscape);
		if (Unloaded == 0)
		{
			return FString();
		}
		const bool bOne = Unloaded == 1;
		return FString::Printf(
			TEXT("%d landscape prox%s of '%s' %s not loaded, so the loaded part is not the whole landscape: ")
			TEXT("load %s first (e.g. unreal.WorldPartitionBlueprintLibrary.load_actors). ")
			TEXT("Nothing was read or written."),
			Unloaded, bOne ? TEXT("y") : TEXT("ies"), *LandscapeNameOrLabel,
			bOne ? TEXT("is") : TEXT("are"),
			bOne ? TEXT("it") : TEXT("them"));
	}

	/** True when a proxy covering part of vertex rectangle X1,Y1-X2,Y2 is not loaded (cell test as in the engine's
	 *  ULandscapeInfo::HasUnloadedComponentsInRegion, with the loaded rule above). */
	bool HasUnloadedLandscapeProxiesInRegion(const ALandscape* Landscape, int32 X1, int32 Y1, int32 X2, int32 Y2)
	{
		bool bFound = false;
		// The grid math runs only for an unloaded proxy of this landscape, so never for a landscape outside
		// World Partition (whose grid size is 0).
		ForEachUnloadedLandscapeProxyDesc(Landscape, [&](const FLandscapeActorDesc& Desc)
		{
			const int32 Quads = Landscape->ComponentSizeQuads;
			const uint32 GridSize = Landscape->GetGridSize();
			if (Quads <= 0 || GridSize == 0)
			{
				bFound = true;  // cannot place the proxy: assume it overlaps
				return false;
			}
			int32 CX1, CY1, CX2, CY2;
			ALandscape::CalcComponentIndicesOverlap(X1, Y1, X2, Y2, Quads, CX1, CY1, CX2, CY2);
			using FCellCoord = UActorPartitionSubsystem::FCellCoord;
			ULevel* Level = Landscape->GetLevel();
			const FCellCoord Min = FCellCoord::GetCellCoord(FIntPoint(CX1 * Quads, CY1 * Quads), Level, GridSize);
			const FCellCoord Max = FCellCoord::GetCellCoord(FIntPoint(CX2 * Quads, CY2 * Quads), Level, GridSize);
			bFound = Desc.GridIndexX >= Min.X && Desc.GridIndexY >= Min.Y &&
				Desc.GridIndexX <= Max.X && Desc.GridIndexY <= Max.Y;
			return !bFound;
		});
		return bFound;
	}

	/**
	 * Empty when every vertex of X1,Y1-X2,Y2 is on a loaded proxy; otherwise why a read of them must not run.
	 * The engine's height and weight reads return made-up values for an unloaded proxy's vertices (interpolated
	 * from the loaded ones, or 0) and say nothing, so a read there would return plausible wrong data. A vertex on
	 * the border of an unloaded proxy counts as unloaded, as in the engine's HasUnloadedComponentsInRegion.
	 */
	FString UnloadedLandscapeReadError(
		const ALandscape* Landscape, const FString& LandscapeNameOrLabel, int32 X1, int32 Y1, int32 X2, int32 Y2)
	{
		if (!HasUnloadedLandscapeProxiesInRegion(Landscape, X1, Y1, X2, Y2))
		{
			return FString();
		}
		return FString::Printf(
			TEXT("Vertices %d,%d-%d,%d of '%s' are not all on loaded landscape proxies: load the proxies that cover ")
			TEXT("them first (e.g. unreal.WorldPartitionBlueprintLibrary.load_actors). Nothing was read."),
			X1, Y1, X2, Y2, *LandscapeNameOrLabel);
	}

	/** Logs Error for Function and returns true when it is set: the read is refused. */
	bool RefuseLandscapeRead(const TCHAR* Function, const FString& Error)
	{
		if (Error.IsEmpty())
		{
			return false;
		}
		UE_LOG(LogTemp, Warning, TEXT("ULandscapeService::%s: %s"), Function, *Error);
		return true;
	}
}

FHeightmapImportResult ULandscapeService::ImportHeightmap(
	const FString& LandscapeNameOrLabel,
	const FString& FilePath,
	const FString& ExpectedBaseline,
	bool bKeepHandEdits)
{
	FHeightmapImportResult Result;

	if (bKeepHandEdits && ExpectedBaseline.IsEmpty())
	{
		Result.ErrorMessage = TEXT("bKeepHandEdits needs ExpectedBaseline: without a baseline there is nothing to tell hand edits apart from");
		return Result;
	}

	bool bUnavailable = false;
	ALandscape* Landscape = FindLandscapeByIdentifier(LandscapeNameOrLabel, &bUnavailable);
	if (bUnavailable)
	{
		Result.ErrorMessage = FString::Printf(TEXT("Landscape identifier '%s' is ambiguous or in an inactive level"), *LandscapeNameOrLabel);
		return Result;
	}
	if (!Landscape && !ExpectedBaseline.IsEmpty())
	{
		Result.ErrorMessage = FString::Printf(TEXT("ExpectedBaseline was given but landscape '%s' does not exist; nothing to compare with"), *LandscapeNameOrLabel);
		return Result;
	}
	if (!Landscape)
	{
		const FHeightmapDimensions Dims = GetHeightmapDimensions(FilePath);
		if (!Dims.bSuccess || Dims.Width <= 1 || Dims.Height <= 1)
		{
			Result.ErrorMessage = FString::Printf(
				TEXT("Landscape '%s' not found, and failed to read heightmap dimensions from '%s': %s"),
				*LandscapeNameOrLabel,
				*FilePath,
				*Dims.ErrorMessage);
			UE_LOG(LogTemp, Warning, TEXT("ULandscapeService::ImportHeightmap: %s"), *Result.ErrorMessage);
			return Result;
		}

		struct FAutoCreateCandidate
		{
			int32 CountX = 0;
			int32 CountY = 0;
			int32 Quads = 0;
			int32 Sections = 0;
			int32 TotalComponents = TNumericLimits<int32>::Max();
		};

		FAutoCreateCandidate Best;
		const TArray<int32> ValidQuads = { 7, 15, 31, 63, 127, 255 };
		const TArray<int32> ValidSections = { 1, 2 };

		for (const int32 Sections : ValidSections)
		{
			for (const int32 Quads : ValidQuads)
			{
				const int32 ComponentQuads = Quads * Sections;
				if ((Dims.Width - 1) % ComponentQuads != 0 || (Dims.Height - 1) % ComponentQuads != 0)
				{
					continue;
				}

				const int32 CountX = (Dims.Width - 1) / ComponentQuads;
				const int32 CountY = (Dims.Height - 1) / ComponentQuads;
				if (CountX < 1 || CountX > 256 || CountY < 1 || CountY > 256)
				{
					continue;
				}

				const int32 TotalComponents = CountX * CountY;
				if (TotalComponents < Best.TotalComponents)
				{
					Best.CountX = CountX;
					Best.CountY = CountY;
					Best.Quads = Quads;
					Best.Sections = Sections;
					Best.TotalComponents = TotalComponents;
				}
			}
		}

		if (Best.TotalComponents == TNumericLimits<int32>::Max())
		{
			Result.ErrorMessage = FString::Printf(
				TEXT("Landscape '%s' not found and heightmap resolution %dx%d has no valid UE landscape config. Resize the heightmap first."),
				*LandscapeNameOrLabel,
				Dims.Width,
				Dims.Height);
			UE_LOG(LogTemp, Warning, TEXT("ULandscapeService::ImportHeightmap: %s"), *Result.ErrorMessage);
			return Result;
		}

		const FLandscapeCreateResult CreateResult = CreateLandscape(
			FVector::ZeroVector,
			FRotator::ZeroRotator,
			FVector(100.0f, 100.0f, 100.0f),
			Best.Sections,
			Best.Quads,
			Best.CountX,
			Best.CountY,
			LandscapeNameOrLabel);

		if (!CreateResult.bSuccess)
		{
			Result.ErrorMessage = FString::Printf(
				TEXT("Landscape '%s' not found and auto-create failed for %dx%d heightmap: %s"),
				*LandscapeNameOrLabel,
				Dims.Width,
				Dims.Height,
				*CreateResult.ErrorMessage);
			UE_LOG(LogTemp, Warning, TEXT("ULandscapeService::ImportHeightmap: %s"), *Result.ErrorMessage);
			return Result;
		}

		Landscape = FindLandscapeByIdentifier(LandscapeNameOrLabel);
		if (!Landscape)
		{
			Result.ErrorMessage = FString::Printf(
				TEXT("Landscape '%s' auto-created but could not be resolved for import"),
				*LandscapeNameOrLabel);
			UE_LOG(LogTemp, Warning, TEXT("ULandscapeService::ImportHeightmap: %s"), *Result.ErrorMessage);
			return Result;
		}

		UE_LOG(LogTemp, Log,
			TEXT("ULandscapeService::ImportHeightmap: Auto-created missing landscape '%s' (%dx%d, components=%dx%d, quads=%d, sections=%d, scale=100)") ,
			*LandscapeNameOrLabel,
			Dims.Width,
			Dims.Height,
			Best.CountX,
			Best.CountY,
			Best.Quads,
			Best.Sections);
	}

	ULandscapeInfo* LandscapeInfo = Landscape->GetLandscapeInfo();
	if (!LandscapeInfo)
	{
		Result.ErrorMessage = FString::Printf(TEXT("No landscape info for '%s'"), *LandscapeNameOrLabel);
		UE_LOG(LogTemp, Error, TEXT("ULandscapeService::ImportHeightmap: %s"), *Result.ErrorMessage);
		return Result;
	}

	Result.ErrorMessage = PartiallyLoadedLandscapeError(Landscape, LandscapeNameOrLabel);
	if (!Result.ErrorMessage.IsEmpty())
	{
		UE_LOG(LogTemp, Error, TEXT("ULandscapeService::ImportHeightmap: %s"), *Result.ErrorMessage);
		return Result;
	}

	// Get landscape extent
	int32 MinX, MinY, MaxX, MaxY;
	if (!LandscapeInfo->GetLandscapeExtent(MinX, MinY, MaxX, MaxY))
	{
		Result.ErrorMessage = TEXT("Failed to get landscape extent");
		UE_LOG(LogTemp, Error, TEXT("ULandscapeService::ImportHeightmap: %s"), *Result.ErrorMessage);
		return Result;
	}

	const int32 SizeX = MaxX - MinX + 1;
	const int32 SizeY = MaxY - MinY + 1;
	Result.Resolution = FString::Printf(TEXT("%dx%d"), SizeX, SizeY);

	TArray<uint16> ImportedHeightData;
	if (!LandscapeHeightmapFiles::Load(FilePath, SizeX, SizeY, ImportedHeightData, Result.ErrorMessage))
	{
		UE_LOG(LogTemp, Error, TEXT("ULandscapeService::ImportHeightmap: %s"), *Result.ErrorMessage);
		return Result;
	}

	if (!WriteImportedHeights(Landscape, LandscapeInfo, MinX, MinY, MaxX, MaxY, ImportedHeightData, ExpectedBaseline, bKeepHandEdits, Result))
	{
		return Result;
	}

	UE_LOG(LogTemp, Log, TEXT("ULandscapeService::ImportHeightmap: Imported '%s' into '%s' (%dx%d)%s"),
		*FilePath, *LandscapeNameOrLabel, SizeX, SizeY,
		Result.NumHandEditsKept > 0 ? *FString::Printf(TEXT(", kept %d hand-edited vertices"), Result.NumHandEditsKept) : TEXT(""));
	return Result;
}

FHeightmapImportResult ULandscapeService::ImportHeightmapRegion(
	const FString& LandscapeNameOrLabel,
	const FString& FilePath,
	int32 StartX,
	int32 StartY,
	const FString& ExpectedBaseline,
	bool bKeepHandEdits)
{
	FHeightmapImportResult Result;

	if (bKeepHandEdits && ExpectedBaseline.IsEmpty())
	{
		Result.ErrorMessage = TEXT("bKeepHandEdits needs ExpectedBaseline: without a baseline there is nothing to tell hand edits apart from");
		return Result;
	}

	ALandscape* Landscape = FindLandscapeByIdentifier(LandscapeNameOrLabel, nullptr, &Result.ErrorMessage);
	if (!Landscape)
	{
		if (Result.ErrorMessage.IsEmpty()) { Result.ErrorMessage = FString::Printf(TEXT("Landscape '%s' not found"), *LandscapeNameOrLabel); }
		return Result;
	}
	ULandscapeInfo* LandscapeInfo = Landscape->GetLandscapeInfo();
	if (!LandscapeInfo)
	{
		Result.ErrorMessage = TEXT("No landscape info");
		return Result;
	}

	// GetLandscapeExtent covers loaded proxies only, so check before using it. A baseline is a whole-landscape
	// file, so it needs the whole landscape; otherwise only the region has to be loaded.
	if (!ExpectedBaseline.IsEmpty())
	{
		Result.ErrorMessage = PartiallyLoadedLandscapeError(Landscape, LandscapeNameOrLabel);
		if (!Result.ErrorMessage.IsEmpty())
		{
			Result.ErrorMessage += TEXT(" (ExpectedBaseline is a whole-landscape file.)");
			return Result;
		}
	}

	int32 FileWidth = 0, FileHeight = 0;
	if (!LandscapeHeightmapFiles::GetResolution(FilePath, FileWidth, FileHeight, Result.ErrorMessage))
	{
		return Result;
	}

	const int32 X1 = StartX, Y1 = StartY, X2 = StartX + FileWidth - 1, Y2 = StartY + FileHeight - 1;
	if (ExpectedBaseline.IsEmpty() && HasUnloadedLandscapeProxiesInRegion(Landscape, X1, Y1, X2, Y2))
	{
		Result.ErrorMessage = FString::Printf(
			TEXT("The %dx%d file at vertex (%d,%d) covers %d,%d-%d,%d, and part of that region of '%s' ")
			TEXT("is not loaded: load the landscape proxies that cover it first ")
			TEXT("(e.g. unreal.WorldPartitionBlueprintLibrary.load_actors). ")
			TEXT("Nothing was written."),
			FileWidth, FileHeight, StartX, StartY, X1, Y1, X2, Y2, *LandscapeNameOrLabel);
		return Result;
	}

	int32 MinX, MinY, MaxX, MaxY;
	if (!LandscapeInfo->GetLandscapeExtent(MinX, MinY, MaxX, MaxY))
	{
		Result.ErrorMessage = TEXT("Failed to get landscape extent");
		return Result;
	}
	Result.Resolution = FString::Printf(TEXT("%dx%d"), MaxX - MinX + 1, MaxY - MinY + 1);
	if (X1 < MinX || Y1 < MinY || X2 > MaxX || Y2 > MaxY)
	{
		Result.ErrorMessage = FString::Printf(TEXT("The %dx%d file at vertex (%d,%d) covers %d,%d-%d,%d, outside the landscape's %d,%d-%d,%d"),
			FileWidth, FileHeight, StartX, StartY, X1, Y1, X2, Y2, MinX, MinY, MaxX, MaxY);
		return Result;
	}

	TArray<uint16> RegionHeights;
	if (!LandscapeHeightmapFiles::Load(FilePath, FileWidth, FileHeight, RegionHeights, Result.ErrorMessage))
	{
		return Result;
	}

	if (!WriteImportedHeights(Landscape, LandscapeInfo, X1, Y1, X2, Y2, RegionHeights, ExpectedBaseline, bKeepHandEdits, Result))
	{
		return Result;
	}

	UE_LOG(LogTemp, Log, TEXT("ULandscapeService::ImportHeightmapRegion: Imported '%s' into '%s' at %s"),
		*FilePath, *LandscapeNameOrLabel, *Result.Region);
	return Result;
}

FHeightmapDiffResult ULandscapeService::DiffHeightmap(
	const FString& LandscapeNameOrLabel,
	const FString& FilePath,
	int32 MaxVertices)
{
	FHeightmapDiffResult Result;

	ALandscape* Landscape = FindLandscapeByIdentifier(LandscapeNameOrLabel, nullptr, &Result.ErrorMessage);
	if (!Landscape)
	{
		if (Result.ErrorMessage.IsEmpty()) { Result.ErrorMessage = FString::Printf(TEXT("Landscape '%s' not found"), *LandscapeNameOrLabel); }
		return Result;
	}
	ULandscapeInfo* LandscapeInfo = Landscape->GetLandscapeInfo();
	Result.ErrorMessage = PartiallyLoadedLandscapeError(Landscape, LandscapeNameOrLabel);
	if (!Result.ErrorMessage.IsEmpty())
	{
		return Result;
	}
	int32 MinX, MinY, MaxX, MaxY;
	if (!LandscapeInfo || !LandscapeInfo->GetLandscapeExtent(MinX, MinY, MaxX, MaxY))
	{
		Result.ErrorMessage = TEXT("Failed to get landscape extent");
		return Result;
	}
	const int32 SizeX = MaxX - MinX + 1;
	const int32 SizeY = MaxY - MinY + 1;
	Result.Resolution = FString::Printf(TEXT("%dx%d"), SizeX, SizeY);

	TArray<uint16> FileHeights;
	if (!LandscapeHeightmapFiles::Load(FilePath, SizeX, SizeY, FileHeights, Result.ErrorMessage))
	{
		return Result;
	}

	FHeightmapCompare Compare;
	CompareLayerWithHeights(Landscape, LandscapeInfo, MinX, MinY, MaxX, MaxY, MinX, MinY, SizeX, FileHeights, FMath::Max(0, MaxVertices), Compare);

	Result.bSuccess = true;
	Result.EditLayer = Compare.EditLayer;
	Result.NumVerticesCompared = SizeX * SizeY;
	Result.NumDifferent = Compare.NumDifferent;
	Result.MinX = Compare.Bounds.Min.X;
	Result.MinY = Compare.Bounds.Min.Y;
	Result.MaxX = Compare.Bounds.Max.X;
	Result.MaxY = Compare.Bounds.Max.Y;
	Result.MaxAbsDeltaCm = Compare.MaxAbsDeltaCm;
	Result.Vertices = MoveTemp(Compare.Vertices);
	Result.bTruncated = Compare.NumDifferent > Result.Vertices.Num();
	return Result;
}

bool ULandscapeService::ExportHeightmap(
	const FString& LandscapeNameOrLabel,
	const FString& OutputFilePath)
{
	ALandscape* Landscape = FindLandscapeByIdentifier(LandscapeNameOrLabel);
	if (!Landscape)
	{
		UE_LOG(LogTemp, Warning, TEXT("ULandscapeService::ExportHeightmap: Landscape identifier '%s' could not be resolved"), *LandscapeNameOrLabel);
		return false;
	}

	ULandscapeInfo* LandscapeInfo = Landscape->GetLandscapeInfo();
	if (!LandscapeInfo)
	{
		UE_LOG(LogTemp, Error, TEXT("ULandscapeService::ExportHeightmap: No landscape info"));
		return false;
	}

	const FString PartialLoad = PartiallyLoadedLandscapeError(Landscape, LandscapeNameOrLabel);
	if (!PartialLoad.IsEmpty())
	{
		UE_LOG(LogTemp, Error, TEXT("ULandscapeService::ExportHeightmap: %s"), *PartialLoad);
		return false;
	}

	int32 MinX, MinY, MaxX, MaxY;
	if (!LandscapeInfo->GetLandscapeExtent(MinX, MinY, MaxX, MaxY))
	{
		UE_LOG(LogTemp, Error, TEXT("ULandscapeService::ExportHeightmap: Failed to get landscape extent"));
		return false;
	}

	int32 SizeX = MaxX - MinX + 1;
	int32 SizeY = MaxY - MinY + 1;

	// Export as PNG by default (if no extension or .png), with RAW fallback based on extension.
	FString FinalOutputPath = OutputFilePath;
	const FString Extension = FPaths::GetExtension(OutputFilePath, false).ToLower();
	const bool bExportPng = Extension.IsEmpty() || Extension == TEXT("png");

	if (bExportPng && Extension.IsEmpty())
	{
		FinalOutputPath += TEXT(".png");
	}

	// The same steps as the editor's ULandscapeInfo::ExportHeightmap (GetHeightDataFast over the extent, then the
	// LandscapeEditor file format for the extension), but read through FLandscapeReadOnlyAccess: the engine function
	// builds its own FLandscapeEditDataInterface, whose read dirtied the map and added an undo entry (#694).
	ILandscapeEditorModule& LandscapeEditorModule = FModuleManager::LoadModuleChecked<ILandscapeEditorModule>(TEXT("LandscapeEditor"));
	const ILandscapeHeightmapFileFormat* HeightmapFormat = LandscapeEditorModule.GetHeightmapFormatByExtension(*FPaths::GetExtension(FinalOutputPath, true));
	if (!HeightmapFormat)
	{
		UE_LOG(LogTemp, Error, TEXT("ULandscapeService::ExportHeightmap: No heightmap file format for the extension of '%s'"), *FinalOutputPath);
		return false;
	}

	TArray<uint16> HeightData;
	HeightData.AddZeroed(SizeX * SizeY);
	{
		FLandscapeReadOnlyAccess Read(LandscapeInfo);
		Read.Edit.GetHeightDataFast(MinX, MinY, MaxX, MaxY, HeightData.GetData(), 0);
	}
	IFileManager::Get().Delete(*FinalOutputPath, /*RequireExists=*/ false, /*EvenReadOnly=*/ true, /*Quiet=*/ true);
	HeightmapFormat->Export(*FinalOutputPath, NAME_None, HeightData, { (uint32)SizeX, (uint32)SizeY }, LandscapeInfo->DrawScale * FVector(1, 1, LANDSCAPE_ZSCALE));
	if (!FPaths::FileExists(FinalOutputPath))
	{
		UE_LOG(LogTemp, Error, TEXT("ULandscapeService::ExportHeightmap: Native export did not produce file '%s'"), *FinalOutputPath);
		return false;
	}

	UE_LOG(LogTemp, Log, TEXT("ULandscapeService::ExportHeightmap: Exported %s heightmap from '%s' (%dx%d) to '%s'"),
		bExportPng ? TEXT("PNG") : TEXT("RAW"), *LandscapeNameOrLabel, SizeX, SizeY, *FinalOutputPath);

	return true;
}

// =================================================================
// Heightmap Utility Operations
// =================================================================

FHeightmapDimensions ULandscapeService::GetHeightmapDimensions(const FString& FilePath)
{
	FHeightmapDimensions Result;

	if (!FPaths::FileExists(FilePath))
	{
		Result.ErrorMessage = FString::Printf(TEXT("File not found: %s"), *FilePath);
		return Result;
	}

	const FString Extension = FPaths::GetExtension(FilePath, false).ToLower();

	if (Extension == TEXT("png"))
	{
		TArray<uint8> FileData;
		if (!FFileHelper::LoadFileToArray(FileData, *FilePath))
		{
			Result.ErrorMessage = FString::Printf(TEXT("Failed to load file: %s"), *FilePath);
			return Result;
		}

		IImageWrapperModule& ImageWrapperModule = FModuleManager::LoadModuleChecked<IImageWrapperModule>(FName("ImageWrapper"));
		TSharedPtr<IImageWrapper> ImageWrapper = ImageWrapperModule.CreateImageWrapper(EImageFormat::PNG);
		if (!ImageWrapper.IsValid())
		{
			Result.ErrorMessage = TEXT("Failed to create PNG image wrapper");
			return Result;
		}

		if (!ImageWrapper->SetCompressed(FileData.GetData(), FileData.Num()))
		{
			Result.ErrorMessage = FString::Printf(TEXT("Failed to parse PNG: %s"), *FilePath);
			return Result;
		}

		Result.Width = ImageWrapper->GetWidth();
		Result.Height = ImageWrapper->GetHeight();
		Result.BitDepth = ImageWrapper->GetBitDepth();
		Result.bSuccess = true;
	}
	else if (Extension == TEXT("raw") || Extension == TEXT("r16"))
	{
		// RAW files are flat uint16 arrays - infer dimensions from file size
		IFileManager& FileManager = IFileManager::Get();
		const int64 FileSize = FileManager.FileSize(*FilePath);
		if (FileSize < 0)
		{
			Result.ErrorMessage = FString::Printf(TEXT("Failed to get file size: %s"), *FilePath);
			return Result;
		}

		// RAW heightmaps are uint16, so file size = width * height * 2
		const int64 PixelCount = FileSize / 2;
		// Assume square
		const int32 Side = FMath::RoundToInt(FMath::Sqrt(static_cast<double>(PixelCount)));
		if (static_cast<int64>(Side) * Side * 2 == FileSize)
		{
			Result.Width = Side;
			Result.Height = Side;
			Result.BitDepth = 16;
			Result.bSuccess = true;
		}
		else
		{
			Result.ErrorMessage = FString::Printf(TEXT("RAW file size %lld bytes does not form a square heightmap"), FileSize);
			return Result;
		}
	}
	else
	{
		Result.ErrorMessage = FString::Printf(TEXT("Unsupported heightmap format: .%s (use .png or .raw)"), *Extension);
	}

	return Result;
}

FHeightmapResizeResult ULandscapeService::ResizeHeightmap(
	const FString& SourcePath,
	int32 TargetWidth,
	int32 TargetHeight,
	const FString& OutputPath,
	const FString& Interpolation)
{
	FHeightmapResizeResult Result;

	if (TargetWidth <= 0 || TargetHeight <= 0)
	{
		Result.ErrorMessage = FString::Printf(TEXT("Invalid target dimensions: %dx%d"), TargetWidth, TargetHeight);
		return Result;
	}

	const bool bBicubic = !Interpolation.Equals(TEXT("bilinear"), ESearchCase::IgnoreCase);
	if (bBicubic && !Interpolation.Equals(TEXT("bicubic"), ESearchCase::IgnoreCase))
	{
		Result.ErrorMessage = FString::Printf(TEXT("Unknown interpolation '%s' — use \"bicubic\" or \"bilinear\""), *Interpolation);
		return Result;
	}

	// Get source dimensions
	FHeightmapDimensions SrcDims = GetHeightmapDimensions(SourcePath);
	if (!SrcDims.bSuccess)
	{
		Result.ErrorMessage = FString::Printf(TEXT("Failed to read source: %s"), *SrcDims.ErrorMessage);
		return Result;
	}

	Result.OriginalDimensions = FString::Printf(TEXT("%dx%d"), SrcDims.Width, SrcDims.Height);
	Result.NewDimensions = FString::Printf(TEXT("%dx%d"), TargetWidth, TargetHeight);

	// Load the source heightmap as uint16 data
	TArray<uint16> SourceData;
	const FString Extension = FPaths::GetExtension(SourcePath, false).ToLower();

	if (Extension == TEXT("png"))
	{
		// Use the Landscape editor's native PNG importer to get uint16 data
		ILandscapeEditorModule& LandscapeEditorModule = FModuleManager::LoadModuleChecked<ILandscapeEditorModule>(TEXT("LandscapeEditor"));
		const ILandscapeHeightmapFileFormat* HeightmapFormat = LandscapeEditorModule.GetHeightmapFormatByExtension(TEXT(".png"));
		if (!HeightmapFormat)
		{
			Result.ErrorMessage = TEXT("No PNG heightmap format handler available");
			return Result;
		}

		// Pass the source dimensions as the expected resolution (file is read at native size)
		const FLandscapeImportData<uint16> ImportData = HeightmapFormat->Import(*SourcePath, FLandscapeFileResolution(SrcDims.Width, SrcDims.Height));
		if (ImportData.ResultCode == ELandscapeImportResult::Error)
		{
			Result.ErrorMessage = FString::Printf(TEXT("Failed to load PNG heightmap: %s"), *ImportData.ErrorMessage.ToString());
			return Result;
		}
		SourceData = ImportData.Data;
	}
	else
	{
		// RAW: Load raw uint16 data directly
		TArray<uint8> FileData;
		if (!FFileHelper::LoadFileToArray(FileData, *SourcePath))
		{
			Result.ErrorMessage = FString::Printf(TEXT("Failed to load file: %s"), *SourcePath);
			return Result;
		}
		SourceData.SetNumUninitialized(SrcDims.Width * SrcDims.Height);
		FMemory::Memcpy(SourceData.GetData(), FileData.GetData(), FileData.Num());
	}

	if (SourceData.Num() != SrcDims.Width * SrcDims.Height)
	{
		Result.ErrorMessage = FString::Printf(TEXT("Source data size mismatch: expected %d pixels, got %d"),
			SrcDims.Width * SrcDims.Height, SourceData.Num());
		return Result;
	}

	// If source and target are the same size, just copy
	if (SrcDims.Width == TargetWidth && SrcDims.Height == TargetHeight)
	{
		FString FinalOutput = OutputPath;
		if (FinalOutput.IsEmpty())
		{
			FinalOutput = FPaths::GetPath(SourcePath) / FPaths::GetBaseFilename(SourcePath) + TEXT("_resized.png");
		}
		IFileManager::Get().Copy(*FinalOutput, *SourcePath);
		Result.bSuccess = true;
		Result.OutputFile = FinalOutput;
		UE_LOG(LogTemp, Log, TEXT("ULandscapeService::ResizeHeightmap: Source already matches target %dx%d, copied to %s"),
			TargetWidth, TargetHeight, *FinalOutput);
		return Result;
	}

	// Resample uint16 data. Bicubic (Catmull-Rom) by default: bilinear upsampling of
	// a low-res DEM is only C0-continuous, so flat plains come out as visible planar
	// facets ("blocky" terraces, issue #393); Catmull-Rom is C1 so normals stay smooth.
	TArray<uint16> ResizedData;
	ResizedData.SetNumUninitialized(TargetWidth * TargetHeight);

	const float ScaleX = static_cast<float>(SrcDims.Width - 1) / static_cast<float>(TargetWidth - 1);
	const float ScaleY = static_cast<float>(SrcDims.Height - 1) / static_cast<float>(TargetHeight - 1);

	auto SampleClamped = [&SourceData, &SrcDims](int32 X, int32 Y) -> float
	{
		X = FMath::Clamp(X, 0, SrcDims.Width - 1);
		Y = FMath::Clamp(Y, 0, SrcDims.Height - 1);
		return static_cast<float>(SourceData[Y * SrcDims.Width + X]);
	};

	// Catmull-Rom weight for 4 taps at offsets -1..2 around the sample point.
	auto CatmullRom = [](float P0, float P1, float P2, float P3, float T) -> float
	{
		const float T2 = T * T;
		const float T3 = T2 * T;
		return 0.5f * ((2.0f * P1)
			+ (-P0 + P2) * T
			+ (2.0f * P0 - 5.0f * P1 + 4.0f * P2 - P3) * T2
			+ (-P0 + 3.0f * P1 - 3.0f * P2 + P3) * T3);
	};

	for (int32 Y = 0; Y < TargetHeight; Y++)
	{
		const float SrcY = Y * ScaleY;
		const int32 Y0 = FMath::FloorToInt(SrcY);
		const float Fy = SrcY - static_cast<float>(Y0);

		for (int32 X = 0; X < TargetWidth; X++)
		{
			const float SrcX = X * ScaleX;
			const int32 X0 = FMath::FloorToInt(SrcX);
			const float Fx = SrcX - static_cast<float>(X0);

			float Interpolated;
			if (bBicubic)
			{
				float Rows[4];
				for (int32 Row = 0; Row < 4; Row++)
				{
					const int32 SampleY = Y0 - 1 + Row;
					Rows[Row] = CatmullRom(
						SampleClamped(X0 - 1, SampleY),
						SampleClamped(X0,     SampleY),
						SampleClamped(X0 + 1, SampleY),
						SampleClamped(X0 + 2, SampleY),
						Fx);
				}
				Interpolated = CatmullRom(Rows[0], Rows[1], Rows[2], Rows[3], Fy);
			}
			else
			{
				const float TL = SampleClamped(X0,     Y0);
				const float TR = SampleClamped(X0 + 1, Y0);
				const float BL = SampleClamped(X0,     Y0 + 1);
				const float BR = SampleClamped(X0 + 1, Y0 + 1);
				Interpolated = FMath::Lerp(FMath::Lerp(TL, TR, Fx), FMath::Lerp(BL, BR, Fx), Fy);
			}
			ResizedData[Y * TargetWidth + X] = static_cast<uint16>(FMath::Clamp(FMath::RoundToInt(Interpolated), 0, 65535));
		}
	}

	// Write as 16-bit grayscale PNG
	FString FinalOutput = OutputPath;
	if (FinalOutput.IsEmpty())
	{
		FinalOutput = FPaths::GetPath(SourcePath) / FPaths::GetBaseFilename(SourcePath)
			+ FString::Printf(TEXT("_%dx%d.png"), TargetWidth, TargetHeight);
	}

	// Convert uint16 big-endian for 16-bit PNG (PNG standard is network byte order = big-endian)
	TArray<uint8> PngRawData;
	PngRawData.SetNumUninitialized(TargetWidth * TargetHeight * 2);
	for (int32 i = 0; i < TargetWidth * TargetHeight; i++)
	{
		PngRawData[i * 2]     = static_cast<uint8>(ResizedData[i] >> 8);    // high byte
		PngRawData[i * 2 + 1] = static_cast<uint8>(ResizedData[i] & 0xFF); // low byte
	}

	IImageWrapperModule& ImageWrapperModule = FModuleManager::LoadModuleChecked<IImageWrapperModule>(FName("ImageWrapper"));
	TSharedPtr<IImageWrapper> ImageWrapper = ImageWrapperModule.CreateImageWrapper(EImageFormat::PNG);
	if (!ImageWrapper.IsValid())
	{
		Result.ErrorMessage = TEXT("Failed to create PNG image wrapper");
		return Result;
	}

	ImageWrapper->SetRaw(PngRawData.GetData(), PngRawData.Num(), TargetWidth, TargetHeight, ERGBFormat::Gray, 16);
	const TArray<uint8, FDefaultAllocator64>& CompressedData = ImageWrapper->GetCompressed(0);
	TArray<uint8> CompressedCopy(CompressedData.GetData(), CompressedData.Num());

	if (!FFileHelper::SaveArrayToFile(CompressedCopy, *FinalOutput))
	{
		Result.ErrorMessage = FString::Printf(TEXT("Failed to save resized heightmap to: %s"), *FinalOutput);
		return Result;
	}

	Result.bSuccess = true;
	Result.OutputFile = FinalOutput;
	UE_LOG(LogTemp, Log, TEXT("ULandscapeService::ResizeHeightmap: Resized %s from %dx%d to %dx%d, saved to %s"),
		*SourcePath, SrcDims.Width, SrcDims.Height, TargetWidth, TargetHeight, *FinalOutput);
	return Result;
}

FLandscapeResolutionInfo ULandscapeService::CalculateLandscapeResolution(
	int32 ComponentCountX,
	int32 ComponentCountY,
	int32 QuadsPerSection,
	int32 SectionsPerComponent)
{
	FLandscapeResolutionInfo Result;

	// Validate inputs
	TArray<int32> ValidQuads = { 7, 15, 31, 63, 127, 255 };
	if (!ValidQuads.Contains(QuadsPerSection))
	{
		QuadsPerSection = 63; // Default
	}
	if (SectionsPerComponent != 1 && SectionsPerComponent != 2)
	{
		SectionsPerComponent = 1; // Default
	}
	ComponentCountX = FMath::Clamp(ComponentCountX, 1, 256);
	ComponentCountY = FMath::Clamp(ComponentCountY, 1, 256);

	const int32 ComponentSizeQuads = QuadsPerSection * SectionsPerComponent;
	Result.ResolutionX = ComponentCountX * ComponentSizeQuads + 1;
	Result.ResolutionY = ComponentCountY * ComponentSizeQuads + 1;
	Result.TotalVertices = Result.ResolutionX * Result.ResolutionY;
	Result.TotalComponents = ComponentCountX * ComponentCountY;
	Result.Description = FString::Printf(TEXT("%dx%d components, %d quads/section, %d sections/component → %dx%d vertices (%d total)"),
		ComponentCountX, ComponentCountY, QuadsPerSection, SectionsPerComponent,
		Result.ResolutionX, Result.ResolutionY, Result.TotalVertices);

	return Result;
}

FLandscapeResolutionInfo ULandscapeService::FindLandscapeConfigForResolution(
	int32 TargetWidth,
	int32 TargetHeight)
{
	FLandscapeResolutionInfo BestResult;

	if (TargetWidth <= 1 || TargetHeight <= 1)
	{
		return BestResult;
	}

	// Search valid configurations, preferring fewer components (faster creation)
	struct FCandidate
	{
		int32 CountX, CountY, Quads, Sections, TotalComponents;
	};
	TArray<FCandidate> Candidates;

	TArray<int32> ValidQuads = { 7, 15, 31, 63, 127, 255 };
	TArray<int32> ValidSections = { 1, 2 };

	for (int32 Sections : ValidSections)
	{
		for (int32 Quads : ValidQuads)
		{
			const int32 ComponentQuads = Quads * Sections;
			// Resolution = CountX * ComponentQuads + 1
			// CountX = (TargetWidth - 1) / ComponentQuads
			if ((TargetWidth - 1) % ComponentQuads != 0) continue;
			if ((TargetHeight - 1) % ComponentQuads != 0) continue;

			const int32 CountX = (TargetWidth - 1) / ComponentQuads;
			const int32 CountY = (TargetHeight - 1) / ComponentQuads;

			if (CountX < 1 || CountX > 256 || CountY < 1 || CountY > 256) continue;

			FCandidate C;
			C.CountX = CountX;
			C.CountY = CountY;
			C.Quads = Quads;
			C.Sections = Sections;
			C.TotalComponents = CountX * CountY;
			Candidates.Add(C);
		}
	}

	if (Candidates.Num() == 0)
	{
		return BestResult; // No valid config
	}

	// Sort by total components ascending (fewer = faster, less likely to timeout)
	Candidates.Sort([](const FCandidate& A, const FCandidate& B) {
		return A.TotalComponents < B.TotalComponents;
	});

	const FCandidate& Best = Candidates[0];
	BestResult.ResolutionX = TargetWidth;
	BestResult.ResolutionY = TargetHeight;
	BestResult.TotalVertices = TargetWidth * TargetHeight;
	BestResult.TotalComponents = Best.TotalComponents;
	BestResult.Description = FString::Printf(
		TEXT("Recommended: %dx%d components, quads_per_section=%d, sections_per_component=%d → %dx%d vertices (%d components)"),
		Best.CountX, Best.CountY, Best.Quads, Best.Sections,
		TargetWidth, TargetHeight, Best.TotalComponents);

	return BestResult;
}

FLandscapeHeightSample ULandscapeService::GetHeightAtLocation(
	const FString& LandscapeNameOrLabel,
	float WorldX, float WorldY)
{
	FLandscapeHeightSample Sample;

	ALandscape* Landscape = FindLandscapeByIdentifier(LandscapeNameOrLabel);
	if (!Landscape)
	{
		UE_LOG(LogTemp, Warning, TEXT("ULandscapeService::GetHeightAtLocation: Landscape identifier '%s' could not be resolved"), *LandscapeNameOrLabel);
		return Sample;
	}

	ULandscapeInfo* LandscapeInfo = Landscape->GetLandscapeInfo();
	if (!LandscapeInfo)
	{
		return Sample;
	}

	// Primary method: Read directly from heightmap data via FLandscapeEditDataInterface.
	// This is more reliable than line traces, which depend on collision being rebuilt.
	FVector LandscapeLocation = Landscape->GetActorLocation();
	FVector LandscapeScale = Landscape->GetActorScale3D();

	// Convert world coords to landscape-local vertex coords
	float LocalX = (WorldX - LandscapeLocation.X) / LandscapeScale.X;
	float LocalY = (WorldY - LandscapeLocation.Y) / LandscapeScale.Y;

	// Get the 4 surrounding vertices for bilinear interpolation
	int32 X0 = FMath::FloorToInt(LocalX);
	int32 Y0 = FMath::FloorToInt(LocalY);
	int32 X1 = X0 + 1;
	int32 Y1 = Y0 + 1;

	// The engine's own query below has no data over an unloaded proxy either: refuse before both.
	if (RefuseLandscapeRead(TEXT("GetHeightAtLocation"),
		UnloadedLandscapeReadError(Landscape, LandscapeNameOrLabel, X0, Y0, X1, Y1)))
	{
		return Sample;
	}
	const int32 ReqX0 = X0, ReqY0 = Y0, ReqX1 = X1, ReqY1 = Y1;

	// Clamp to landscape extent
	int32 LandMinX, LandMinY, LandMaxX, LandMaxY;
	if (LandscapeInfo->GetLandscapeExtent(LandMinX, LandMinY, LandMaxX, LandMaxY))
	{
		X0 = FMath::Clamp(X0, LandMinX, LandMaxX);
		Y0 = FMath::Clamp(Y0, LandMinY, LandMaxY);
		X1 = FMath::Clamp(X1, LandMinX, LandMaxX);
		Y1 = FMath::Clamp(Y1, LandMinY, LandMaxY);

		// The clamp moves a point outside the loaded extent onto its edge, which can be on an unloaded proxy:
		// check the window again where it now reads.
		const bool bMoved = X0 != ReqX0 || Y0 != ReqY0 || X1 != ReqX1 || Y1 != ReqY1;
		if (bMoved && RefuseLandscapeRead(TEXT("GetHeightAtLocation"),
			UnloadedLandscapeReadError(Landscape, LandscapeNameOrLabel, X0, Y0, X1, Y1)))
		{
			return Sample;
		}

		// Read the 2x2 region
		int32 SizeX = X1 - X0 + 1;
		int32 SizeY = Y1 - Y0 + 1;
		TArray<uint16> HeightData;
		HeightData.SetNumUninitialized(SizeX * SizeY);

		FLandscapeReadOnlyAccess Read(LandscapeInfo);
		Read.Edit.GetHeightData(X0, Y0, X1, Y1, HeightData.GetData(), 0);

		// Bilinear interpolation
		float FracX = LocalX - FMath::FloorToFloat(LocalX);
		float FracY = LocalY - FMath::FloorToFloat(LocalY);

		float H00 = static_cast<float>(HeightData[0]);
		float H10 = (SizeX > 1) ? static_cast<float>(HeightData[1]) : H00;
		float H01 = (SizeY > 1) ? static_cast<float>(HeightData[SizeX]) : H00;
		float H11 = (SizeX > 1 && SizeY > 1) ? static_cast<float>(HeightData[SizeX + 1]) : H00;

		float InterpolatedHeight = FMath::Lerp(
			FMath::Lerp(H00, H10, FracX),
			FMath::Lerp(H01, H11, FracX),
			FracY);

		// Convert uint16 height to world-space Z
		// UE mapping: WorldZ = LandscapeZ + (HeightValue - 32768) * LANDSCAPE_ZSCALE * ActorScale.Z
		float WorldZ = LandscapeLocation.Z + (InterpolatedHeight - 32768.0f) * LANDSCAPE_ZSCALE * LandscapeScale.Z;

		Sample.Height = WorldZ;
		Sample.WorldLocation = FVector(WorldX, WorldY, WorldZ);
		Sample.bValid = true;
	}

	// Fallback: try the landscape's built-in height query
	if (!Sample.bValid)
	{
		TOptional<float> Height = Landscape->GetHeightAtLocation(FVector(WorldX, WorldY, 0.0f));
		if (Height.IsSet())
		{
			Sample.Height = Height.GetValue();
			Sample.WorldLocation = FVector(WorldX, WorldY, Height.GetValue());
			Sample.bValid = true;
		}
	}

	return Sample;
}

TArray<float> ULandscapeService::GetHeightInRegion(
	const FString& LandscapeNameOrLabel,
	int32 StartX, int32 StartY,
	int32 SizeX, int32 SizeY)
{
	TArray<float> Result;

	ALandscape* Landscape = FindLandscapeByIdentifier(LandscapeNameOrLabel);
	if (!Landscape)
	{
		UE_LOG(LogTemp, Warning, TEXT("ULandscapeService::GetHeightInRegion: Landscape identifier '%s' could not be resolved"), *LandscapeNameOrLabel);
		return Result;
	}

	if (SizeX <= 0 || SizeY <= 0)
	{
		UE_LOG(LogTemp, Error, TEXT("ULandscapeService::GetHeightInRegion: Invalid region size %dx%d"), SizeX, SizeY);
		return Result;
	}

	ULandscapeInfo* LandscapeInfo = Landscape->GetLandscapeInfo();
	if (!LandscapeInfo)
	{
		UE_LOG(LogTemp, Error, TEXT("ULandscapeService::GetHeightInRegion: No landscape info"));
		return Result;
	}

	int32 EndX = StartX + SizeX - 1;
	int32 EndY = StartY + SizeY - 1;
	if (RefuseLandscapeRead(TEXT("GetHeightInRegion"),
		UnloadedLandscapeReadError(Landscape, LandscapeNameOrLabel, StartX, StartY, EndX, EndY)))
	{
		return Result;
	}

	// Read raw uint16 height data
	TArray<uint16> HeightData;
	HeightData.SetNumUninitialized(SizeX * SizeY);

	{
		FLandscapeReadOnlyAccess Read(LandscapeInfo);
		Read.Edit.GetHeightData(StartX, StartY, EndX, EndY, HeightData.GetData(), 0);
	}

	// Convert uint16 to world-space float heights
	FVector LandscapeLocation = Landscape->GetActorLocation();
	float ZScale = Landscape->GetActorScale3D().Z;
	float LandscapeZScale = LANDSCAPE_ZSCALE;

	Result.SetNumUninitialized(SizeX * SizeY);
	for (int32 i = 0; i < HeightData.Num(); i++)
	{
		Result[i] = LandscapeLocation.Z + (static_cast<float>(HeightData[i]) - 32768.0f) * LandscapeZScale * ZScale;
	}

	UE_LOG(LogTemp, Log, TEXT("ULandscapeService::GetHeightInRegion: Read %d heights from region (%d,%d)-(%d,%d)"),
		Result.Num(), StartX, StartY, EndX, EndY);
	return Result;
}

bool ULandscapeService::SetHeightInRegion(
	const FString& LandscapeNameOrLabel,
	int32 StartX, int32 StartY,
	int32 SizeX, int32 SizeY,
	const TArray<float>& Heights)
{
	ALandscape* Landscape = FindLandscapeByIdentifier(LandscapeNameOrLabel);
	if (!Landscape)
	{
		UE_LOG(LogTemp, Warning, TEXT("ULandscapeService::SetHeightInRegion: Landscape identifier '%s' could not be resolved"), *LandscapeNameOrLabel);
		return false;
	}

	if (Heights.Num() != SizeX * SizeY)
	{
		UE_LOG(LogTemp, Error, TEXT("ULandscapeService::SetHeightInRegion: Heights array size %d doesn't match %d x %d = %d"),
			Heights.Num(), SizeX, SizeY, SizeX * SizeY);
		return false;
	}

	ULandscapeInfo* LandscapeInfo = Landscape->GetLandscapeInfo();
	if (!LandscapeInfo)
	{
		UE_LOG(LogTemp, Error, TEXT("ULandscapeService::SetHeightInRegion: No landscape info"));
		return false;
	}

	FScopedTransaction Transaction(NSLOCTEXT("LandscapeService", "SetHeightInRegion", "Set Height In Region"));

	// Convert float heights to uint16
	// UE landscape height range: 0-65535, where 32768 = zero (mid-height)
	// The mapping is: WorldHeight = (HeightValue - 32768) * LANDSCAPE_ZSCALE * ActorScale.Z
	float ZScale = Landscape->GetActorScale3D().Z;
	float LandscapeZScale = LANDSCAPE_ZSCALE;

	TArray<uint16> HeightData;
	HeightData.SetNumUninitialized(SizeX * SizeY);

	for (int32 i = 0; i < Heights.Num(); i++)
	{
		// Convert world-space height to uint16
		float NormalizedHeight = (Heights[i] - Landscape->GetActorLocation().Z) / (LandscapeZScale * ZScale);
		int32 UintHeight = FMath::RoundToInt(NormalizedHeight + 32768.0f);
		HeightData[i] = static_cast<uint16>(FMath::Clamp(UintHeight, 0, 65535));
	}

	const FGuid EditLayerGuid = ResolveEditLayerGuid(Landscape);

	const int32 EndX = StartX + SizeX - 1;
	const int32 EndY = StartY + SizeY - 1;

	// Refuse if the region lands entirely on unloaded / absent components (A2): SetData would
	// silently write nothing yet the call would report success. A partially-loaded region is fine
	// — SetData skips the missing components.
	{
		FLandscapeEditDataInterface RegionCheck(LandscapeInfo, EditLayerGuid);
		TSet<ULandscapeComponent*> Components;
		RegionCheck.GetComponentsInRegion(StartX, StartY, EndX, EndY, &Components);
		if (Components.Num() == 0)
		{
			UE_LOG(LogTemp, Warning, TEXT("ULandscapeService::SetHeightInRegion: region (%d,%d)-(%d,%d) has no loaded landscape components — nothing written"),
				StartX, StartY, EndX, EndY);
			return false;
		}
	}

	// Scope the HeightmapAccessor so its destructor flushes and releases the
	// heightmap texture write lock before UpdateLandscapeAfterHeightEdit
	// triggers UpdateMaterialInstances / texture compression.
	{
		FScopedSetLandscapeEditingLayer EditLayerScope(
			Landscape,
			EditLayerGuid,
			[Landscape]()
			{
				if (Landscape)
				{
					Landscape->RequestLayersContentUpdate(ELandscapeLayerUpdateMode::Update_Heightmap_All);
				}
			});

		SetEditLayerHeights(LandscapeInfo, StartX, StartY, EndX, EndY, HeightData.GetData());
	} // ~FHeightmapAccessor: flushes and releases heightmap texture write lock

	// Only update heightmap — do NOT call ForceLayersFullUpdate() which would
	// also resolve weightmap layers. If the edit layer has no stored weight data,
	// a full resolve zeroes out all paint layer weights.
	Landscape->RequestLayersContentUpdate(ELandscapeLayerUpdateMode::Update_Heightmap_All);

	UpdateLandscapeAfterHeightEdit(Landscape);

	UE_LOG(LogTemp, Log, TEXT("ULandscapeService::SetHeightInRegion: Set heights in region (%d,%d)-(%d,%d)"),
		StartX, StartY, StartX + SizeX - 1, StartY + SizeY - 1);
	return true;
}

// =================================================================
// Sculpting Operations
// =================================================================

static float CalculateBrushFalloff(float Distance, float Radius, const FString& FalloffType)
{
	if (Radius <= 0.0f || Distance >= Radius)
	{
		return 0.0f;
	}

	float Ratio = Distance / Radius;

	if (FalloffType.Equals(TEXT("Smooth"), ESearchCase::IgnoreCase))
	{
		// Cosine falloff
		return 0.5f * (FMath::Cos(Ratio * PI) + 1.0f);
	}
	else if (FalloffType.Equals(TEXT("Spherical"), ESearchCase::IgnoreCase))
	{
		return FMath::Sqrt(1.0f - Ratio * Ratio);
	}
	else if (FalloffType.Equals(TEXT("Tip"), ESearchCase::IgnoreCase))
	{
		return 1.0f - Ratio * Ratio;
	}
	else // Linear (default)
	{
		return 1.0f - Ratio;
	}
}

bool ULandscapeService::SculptAtLocation(
	const FString& LandscapeNameOrLabel,
	float WorldX, float WorldY,
	float BrushRadius,
	float Strength,
	const FString& BrushFalloffType)
{
	ALandscape* Landscape = FindLandscapeByIdentifier(LandscapeNameOrLabel);
	if (!Landscape)
	{
		UE_LOG(LogTemp, Warning, TEXT("ULandscapeService::SculptAtLocation: Landscape identifier '%s' could not be resolved"), *LandscapeNameOrLabel);
		return false;
	}

	ULandscapeInfo* LandscapeInfo = Landscape->GetLandscapeInfo();
	if (!LandscapeInfo)
	{
		return false;
	}

	// Convert world coordinates to landscape-local coordinates
	FVector LandscapeLocation = Landscape->GetActorLocation();
	FVector LandscapeScale = Landscape->GetActorScale3D();

	float LocalX = (WorldX - LandscapeLocation.X) / LandscapeScale.X;
	float LocalY = (WorldY - LandscapeLocation.Y) / LandscapeScale.Y;
	float LocalRadius = BrushRadius / LandscapeScale.X;

	// Get the region to modify
	int32 MinX = FMath::FloorToInt(LocalX - LocalRadius);
	int32 MinY = FMath::FloorToInt(LocalY - LocalRadius);
	int32 MaxX = FMath::CeilToInt(LocalX + LocalRadius);
	int32 MaxY = FMath::CeilToInt(LocalY + LocalRadius);

	// Clamp to landscape extent
	int32 LandMinX, LandMinY, LandMaxX, LandMaxY;
	if (!LandscapeInfo->GetLandscapeExtent(LandMinX, LandMinY, LandMaxX, LandMaxY))
	{
		return false;
	}

	MinX = FMath::Max(MinX, LandMinX);
	MinY = FMath::Max(MinY, LandMinY);
	MaxX = FMath::Min(MaxX, LandMaxX);
	MaxY = FMath::Min(MaxY, LandMaxY);

	if (MinX > MaxX || MinY > MaxY)
	{
		return false;
	}

	int32 SizeX = MaxX - MinX + 1;
	int32 SizeY = MaxY - MinY + 1;

	FScopedTransaction Transaction(NSLOCTEXT("LandscapeService", "SculptAtLocation", "Sculpt Landscape"));

	// Read the SOURCE heights of the edit layer we are about to write (not the merged view) and
	// refuse if the brush rect is entirely on unloaded / absent components (A2).
	TArray<uint16> HeightData;
	if (!ReadEditLayerHeights(Landscape, LandscapeInfo, MinX, MinY, MaxX, MaxY, HeightData))
	{
		UE_LOG(LogTemp, Warning, TEXT("ULandscapeService::SculptAtLocation: brush region (%d,%d)-(%d,%d) has no loaded landscape components — nothing written"),
			MinX, MinY, MaxX, MaxY);
		return false;
	}

	int32 SaturatedCount = 0;

	// Apply brush
	// Convert world-space height delta to uint16 heightmap delta
	// UE mapping: WorldHeight = (HeightValue - 32768) * LANDSCAPE_ZSCALE * ActorScale.Z
	// So: HeightDelta_uint16 = WorldDelta / (LANDSCAPE_ZSCALE * ActorScale.Z)
	float ZScale = LandscapeScale.Z;
	float StrengthInUnits = Strength / (LANDSCAPE_ZSCALE * ZScale);

	for (int32 Y = 0; Y < SizeY; Y++)
	{
		for (int32 X = 0; X < SizeX; X++)
		{
			float VertX = static_cast<float>(MinX + X);
			float VertY = static_cast<float>(MinY + Y);
			float Distance = FMath::Sqrt(FMath::Square(VertX - LocalX) + FMath::Square(VertY - LocalY));

			float Falloff = CalculateBrushFalloff(Distance, LocalRadius, BrushFalloffType);
			if (Falloff > 0.0f)
			{
				int32 Index = Y * SizeX + X;
				float CurrentHeight = static_cast<float>(HeightData[Index]);
				float Delta = StrengthInUnits * Falloff;
				float NewHeight = FMath::Clamp(CurrentHeight + Delta, 0.0f, 65535.0f);
				if (NewHeight == 0.0f || NewHeight == 65535.0f)
				{
					SaturatedCount++;
				}
				HeightData[Index] = static_cast<uint16>(FMath::RoundToInt(NewHeight));
			}
		}
	}

	// Write using edit-layer-aware path to preserve paint layer weights.
	// Using FLandscapeEditDataInterface::SetHeightData bypasses edit layers and
	// causes a full layer resolve that zeroes out all weightmap data.
	const FGuid EditLayerGuid = ResolveEditLayerGuid(Landscape);
	{
		FScopedSetLandscapeEditingLayer EditLayerScope(
			Landscape,
			EditLayerGuid,
			[Landscape]()
			{
				if (Landscape)
				{
					Landscape->RequestLayersContentUpdate(ELandscapeLayerUpdateMode::Update_Heightmap_All);
				}
			});

		SetEditLayerHeights(LandscapeInfo, MinX, MinY, MaxX, MaxY, HeightData.GetData());
	} // ~FHeightmapAccessor: flushes and releases heightmap texture write lock

	// Only update heightmap — do NOT call ForceLayersFullUpdate() which would
	// also resolve weightmap layers. If the edit layer has no stored weight data,
	// a full resolve zeroes out all paint layer weights.
	Landscape->RequestLayersContentUpdate(ELandscapeLayerUpdateMode::Update_Heightmap_All);

	UpdateLandscapeAfterHeightEdit(Landscape);

	if (SaturatedCount > 0)
	{
		UE_LOG(LogTemp, Warning, TEXT("ULandscapeService::SculptAtLocation: %d vertices hit height limit. Consider using landscape Z offset or higher Z scale."), SaturatedCount);
	}

	UE_LOG(LogTemp, Log, TEXT("ULandscapeService::SculptAtLocation: Sculpted at (%.0f, %.0f) with radius %.0f, strength %.2f"),
		WorldX, WorldY, BrushRadius, Strength);
	return true;
}

bool ULandscapeService::FlattenAtLocation(
	const FString& LandscapeNameOrLabel,
	float WorldX, float WorldY,
	float BrushRadius,
	float TargetHeight,
	float Strength,
	const FString& BrushFalloffType)
{
	ALandscape* Landscape = FindLandscapeByIdentifier(LandscapeNameOrLabel);
	if (!Landscape)
	{
		UE_LOG(LogTemp, Warning, TEXT("ULandscapeService::FlattenAtLocation: Landscape identifier '%s' could not be resolved"), *LandscapeNameOrLabel);
		return false;
	}

	ULandscapeInfo* LandscapeInfo = Landscape->GetLandscapeInfo();
	if (!LandscapeInfo)
	{
		return false;
	}

	FVector LandscapeLocation = Landscape->GetActorLocation();
	FVector LandscapeScale = Landscape->GetActorScale3D();

	float LocalX = (WorldX - LandscapeLocation.X) / LandscapeScale.X;
	float LocalY = (WorldY - LandscapeLocation.Y) / LandscapeScale.Y;
	float LocalRadius = BrushRadius / LandscapeScale.X;

	// Convert target height to uint16
	float ZScale = LandscapeScale.Z;
	float TargetLocal = (TargetHeight - LandscapeLocation.Z) / (LANDSCAPE_ZSCALE * ZScale);
	float TargetUint = TargetLocal + 32768.0f;

	int32 MinX = FMath::FloorToInt(LocalX - LocalRadius);
	int32 MinY = FMath::FloorToInt(LocalY - LocalRadius);
	int32 MaxX = FMath::CeilToInt(LocalX + LocalRadius);
	int32 MaxY = FMath::CeilToInt(LocalY + LocalRadius);

	int32 LandMinX, LandMinY, LandMaxX, LandMaxY;
	if (!LandscapeInfo->GetLandscapeExtent(LandMinX, LandMinY, LandMaxX, LandMaxY))
	{
		return false;
	}

	MinX = FMath::Max(MinX, LandMinX);
	MinY = FMath::Max(MinY, LandMinY);
	MaxX = FMath::Min(MaxX, LandMaxX);
	MaxY = FMath::Min(MaxY, LandMaxY);

	if (MinX > MaxX || MinY > MaxY)
	{
		return false;
	}

	int32 SizeX = MaxX - MinX + 1;
	int32 SizeY = MaxY - MinY + 1;

	FScopedTransaction Transaction(NSLOCTEXT("LandscapeService", "FlattenAtLocation", "Flatten Landscape"));

	// Read the SOURCE heights of the edit layer we are about to write (not the merged view) and
	// refuse if the brush rect is entirely on unloaded / absent components (A2).
	TArray<uint16> HeightData;
	if (!ReadEditLayerHeights(Landscape, LandscapeInfo, MinX, MinY, MaxX, MaxY, HeightData))
	{
		UE_LOG(LogTemp, Warning, TEXT("ULandscapeService::FlattenAtLocation: brush region (%d,%d)-(%d,%d) has no loaded landscape components — nothing written"),
			MinX, MinY, MaxX, MaxY);
		return false;
	}

	for (int32 Y = 0; Y < SizeY; Y++)
	{
		for (int32 X = 0; X < SizeX; X++)
		{
			float VertX = static_cast<float>(MinX + X);
			float VertY = static_cast<float>(MinY + Y);
			float Distance = FMath::Sqrt(FMath::Square(VertX - LocalX) + FMath::Square(VertY - LocalY));

			float Falloff = CalculateBrushFalloff(Distance, LocalRadius, BrushFalloffType);
			if (Falloff > 0.0f)
			{
				int32 Index = Y * SizeX + X;
				float CurrentHeight = static_cast<float>(HeightData[Index]);
				float NewHeight = FMath::Lerp(CurrentHeight, TargetUint, Strength * Falloff);
				HeightData[Index] = static_cast<uint16>(FMath::Clamp(FMath::RoundToInt(NewHeight), 0, 65535));
			}
		}
	}

	// Write using edit-layer-aware path to preserve paint layer weights.
	const FGuid EditLayerGuid = ResolveEditLayerGuid(Landscape);
	{
		FScopedSetLandscapeEditingLayer EditLayerScope(
			Landscape,
			EditLayerGuid,
			[Landscape]()
			{
				if (Landscape)
				{
					Landscape->RequestLayersContentUpdate(ELandscapeLayerUpdateMode::Update_Heightmap_All);
				}
			});

		SetEditLayerHeights(LandscapeInfo, MinX, MinY, MaxX, MaxY, HeightData.GetData());
	} // ~FHeightmapAccessor: flushes and releases heightmap texture write lock

	Landscape->RequestLayersContentUpdate(ELandscapeLayerUpdateMode::Update_Heightmap_All);

	UpdateLandscapeAfterHeightEdit(Landscape);

	UE_LOG(LogTemp, Log, TEXT("ULandscapeService::FlattenAtLocation: Flattened at (%.0f, %.0f) to height %.0f"),
		WorldX, WorldY, TargetHeight);
	return true;
}

bool ULandscapeService::SmoothAtLocation(
	const FString& LandscapeNameOrLabel,
	float WorldX, float WorldY,
	float BrushRadius,
	float Strength,
	const FString& BrushFalloffType)
{
	ALandscape* Landscape = FindLandscapeByIdentifier(LandscapeNameOrLabel);
	if (!Landscape)
	{
		UE_LOG(LogTemp, Warning, TEXT("ULandscapeService::SmoothAtLocation: Landscape identifier '%s' could not be resolved"), *LandscapeNameOrLabel);
		return false;
	}

	ULandscapeInfo* LandscapeInfo = Landscape->GetLandscapeInfo();
	if (!LandscapeInfo)
	{
		return false;
	}

	FVector LandscapeLocation = Landscape->GetActorLocation();
	FVector LandscapeScale = Landscape->GetActorScale3D();

	float LocalX = (WorldX - LandscapeLocation.X) / LandscapeScale.X;
	float LocalY = (WorldY - LandscapeLocation.Y) / LandscapeScale.Y;
	float LocalRadius = BrushRadius / LandscapeScale.X;

	// Adaptive kernel radius: scales with brush radius and strength
	// At Strength=1.0, kernel covers ~10% of the brush radius in vertex space
	// Clamped to [1, 32] to balance effectiveness vs performance
	int32 KernelRadius = FMath::Max(1, FMath::RoundToInt(LocalRadius * Strength * 0.1f));
	KernelRadius = FMath::Min(KernelRadius, 32);

	// Read a larger region to accommodate the kernel sampling
	int32 MinX = FMath::FloorToInt(LocalX - LocalRadius) - KernelRadius;
	int32 MinY = FMath::FloorToInt(LocalY - LocalRadius) - KernelRadius;
	int32 MaxX = FMath::CeilToInt(LocalX + LocalRadius) + KernelRadius;
	int32 MaxY = FMath::CeilToInt(LocalY + LocalRadius) + KernelRadius;

	int32 LandMinX, LandMinY, LandMaxX, LandMaxY;
	if (!LandscapeInfo->GetLandscapeExtent(LandMinX, LandMinY, LandMaxX, LandMaxY))
	{
		return false;
	}

	MinX = FMath::Max(MinX, LandMinX);
	MinY = FMath::Max(MinY, LandMinY);
	MaxX = FMath::Min(MaxX, LandMaxX);
	MaxY = FMath::Min(MaxY, LandMaxY);

	if (MinX > MaxX || MinY > MaxY)
	{
		return false;
	}

	int32 SizeX = MaxX - MinX + 1;
	int32 SizeY = MaxY - MinY + 1;

	FScopedTransaction Transaction(NSLOCTEXT("LandscapeService", "SmoothAtLocation", "Smooth Landscape"));

	// Read the SOURCE heights of the edit layer we are about to write (not the merged view) and
	// refuse if the brush rect is entirely on unloaded / absent components (A2).
	TArray<uint16> HeightData;
	if (!ReadEditLayerHeights(Landscape, LandscapeInfo, MinX, MinY, MaxX, MaxY, HeightData))
	{
		UE_LOG(LogTemp, Warning, TEXT("ULandscapeService::SmoothAtLocation: brush region (%d,%d)-(%d,%d) has no loaded landscape components — nothing written"),
			MinX, MinY, MaxX, MaxY);
		return false;
	}

	// Pre-compute Gaussian weights for the kernel
	float Sigma = static_cast<float>(KernelRadius) / 2.0f;
	float SigmaSq2 = 2.0f * Sigma * Sigma;
	const int32 KernelSize = 2 * KernelRadius + 1;
	TArray<float> KernelWeights;
	KernelWeights.SetNumUninitialized(KernelSize * KernelSize);
	float WeightSum = 0.0f;
	for (int32 DY = -KernelRadius; DY <= KernelRadius; DY++)
	{
		for (int32 DX = -KernelRadius; DX <= KernelRadius; DX++)
		{
			float Dist = FMath::Sqrt(static_cast<float>(DX * DX + DY * DY));
			float Weight = FMath::Exp(-(Dist * Dist) / SigmaSq2);
			KernelWeights[(DY + KernelRadius) * KernelSize + (DX + KernelRadius)] = Weight;
			WeightSum += Weight;
		}
	}

	// Create output copy
	TArray<uint16> SmoothedData = HeightData;

	// Apply adaptive Gaussian blur kernel
	for (int32 Y = KernelRadius; Y < SizeY - KernelRadius; Y++)
	{
		for (int32 X = KernelRadius; X < SizeX - KernelRadius; X++)
		{
			float VertX = static_cast<float>(MinX + X);
			float VertY = static_cast<float>(MinY + Y);
			float Distance = FMath::Sqrt(FMath::Square(VertX - LocalX) + FMath::Square(VertY - LocalY));

			float Falloff = CalculateBrushFalloff(Distance, LocalRadius, BrushFalloffType);
			if (Falloff > 0.0f)
			{
				// Gaussian-weighted average over KernelRadius neighborhood
				float Sum = 0.0f;
				const float* Weight = KernelWeights.GetData();
				for (int32 DY = -KernelRadius; DY <= KernelRadius; DY++)
				{
					for (int32 DX = -KernelRadius; DX <= KernelRadius; DX++)
					{
						Sum += static_cast<float>(HeightData[(Y + DY) * SizeX + (X + DX)]) * *Weight++;
					}
				}
				float Average = Sum / WeightSum;

				int32 Index = Y * SizeX + X;
				float Current = static_cast<float>(HeightData[Index]);
				float NewHeight = FMath::Lerp(Current, Average, Strength * Falloff);
				SmoothedData[Index] = static_cast<uint16>(FMath::Clamp(FMath::RoundToInt(NewHeight), 0, 65535));
			}
		}
	}

	// Write using edit-layer-aware path to preserve paint layer weights.
	const FGuid EditLayerGuid = ResolveEditLayerGuid(Landscape);
	{
		FScopedSetLandscapeEditingLayer EditLayerScope(
			Landscape,
			EditLayerGuid,
			[Landscape]()
			{
				if (Landscape)
				{
					Landscape->RequestLayersContentUpdate(ELandscapeLayerUpdateMode::Update_Heightmap_All);
				}
			});

		SetEditLayerHeights(LandscapeInfo, MinX, MinY, MaxX, MaxY, SmoothedData.GetData());
	} // ~FHeightmapAccessor: flushes and releases heightmap texture write lock

	Landscape->RequestLayersContentUpdate(ELandscapeLayerUpdateMode::Update_Heightmap_All);

	UpdateLandscapeAfterHeightEdit(Landscape);

	UE_LOG(LogTemp, Log, TEXT("ULandscapeService::SmoothAtLocation: Smoothed at (%.0f, %.0f) with radius %.0f, kernel %d"),
		WorldX, WorldY, BrushRadius, KernelRadius);
	return true;
}

bool ULandscapeService::RaiseLowerRegion(
	const FString& LandscapeNameOrLabel,
	float WorldCenterX, float WorldCenterY,
	float WorldWidth, float WorldHeight,
	float HeightDelta,
	float FalloffWidth)
{
	ALandscape* Landscape = FindLandscapeByIdentifier(LandscapeNameOrLabel);
	if (!Landscape)
	{
		UE_LOG(LogTemp, Warning, TEXT("ULandscapeService::RaiseLowerRegion: Landscape identifier '%s' could not be resolved"), *LandscapeNameOrLabel);
		return false;
	}

	ULandscapeInfo* LandscapeInfo = Landscape->GetLandscapeInfo();
	if (!LandscapeInfo)
	{
		return false;
	}

	FVector LandscapeLocation = Landscape->GetActorLocation();
	FVector LandscapeScale = Landscape->GetActorScale3D();

	// Inner rectangle (full strength)
	float HalfW = WorldWidth * 0.5f;
	float HalfH = WorldHeight * 0.5f;

	// Outer rectangle expands by FalloffWidth
	float OuterHalfW = HalfW + FalloffWidth;
	float OuterHalfH = HalfH + FalloffWidth;

	int32 MinX = FMath::FloorToInt((WorldCenterX - OuterHalfW - LandscapeLocation.X) / LandscapeScale.X);
	int32 MinY = FMath::FloorToInt((WorldCenterY - OuterHalfH - LandscapeLocation.Y) / LandscapeScale.Y);
	int32 MaxX = FMath::CeilToInt((WorldCenterX + OuterHalfW - LandscapeLocation.X) / LandscapeScale.X);
	int32 MaxY = FMath::CeilToInt((WorldCenterY + OuterHalfH - LandscapeLocation.Y) / LandscapeScale.Y);

	// Clamp to landscape extent
	int32 LandMinX, LandMinY, LandMaxX, LandMaxY;
	if (!LandscapeInfo->GetLandscapeExtent(LandMinX, LandMinY, LandMaxX, LandMaxY))
	{
		return false;
	}

	MinX = FMath::Max(MinX, LandMinX);
	MinY = FMath::Max(MinY, LandMinY);
	MaxX = FMath::Min(MaxX, LandMaxX);
	MaxY = FMath::Min(MaxY, LandMaxY);

	if (MinX > MaxX || MinY > MaxY)
	{
		UE_LOG(LogTemp, Warning, TEXT("ULandscapeService::RaiseLowerRegion: Region outside landscape bounds"));
		return false;
	}

	int32 SizeX = MaxX - MinX + 1;
	int32 SizeY = MaxY - MinY + 1;

	// Convert world-space height delta to uint16 heightmap delta
	float ZScale = LandscapeScale.Z;
	float DeltaUint16 = HeightDelta / (LANDSCAPE_ZSCALE * ZScale);

	// Inner rectangle edges in world coords
	float InnerMinWX = WorldCenterX - HalfW;
	float InnerMaxWX = WorldCenterX + HalfW;
	float InnerMinWY = WorldCenterY - HalfH;
	float InnerMaxWY = WorldCenterY + HalfH;

	FScopedTransaction Transaction(NSLOCTEXT("LandscapeService", "RaiseLowerRegion", "Raise/Lower Landscape Region"));

	// Read the SOURCE heights of the edit layer we are about to write (not the merged view) and
	// refuse if the region is entirely on unloaded / absent components (A2).
	TArray<uint16> HeightData;
	if (!ReadEditLayerHeights(Landscape, LandscapeInfo, MinX, MinY, MaxX, MaxY, HeightData))
	{
		UE_LOG(LogTemp, Warning, TEXT("ULandscapeService::RaiseLowerRegion: region (%d,%d)-(%d,%d) has no loaded landscape components — nothing written"),
			MinX, MinY, MaxX, MaxY);
		return false;
	}

	int32 SaturatedCount = 0;

	for (int32 Y = 0; Y < SizeY; Y++)
	{
		for (int32 X = 0; X < SizeX; X++)
		{
			// Convert back to world coords for falloff calculation
			float VertWorldX = LandscapeLocation.X + static_cast<float>(MinX + X) * LandscapeScale.X;
			float VertWorldY = LandscapeLocation.Y + static_cast<float>(MinY + Y) * LandscapeScale.Y;

			// Calculate distance from vertex to the inner rectangle edge
			// Negative = inside inner rect, Positive = in falloff band
			float DistX = 0.0f;
			if (VertWorldX < InnerMinWX) DistX = InnerMinWX - VertWorldX;
			else if (VertWorldX > InnerMaxWX) DistX = VertWorldX - InnerMaxWX;

			float DistY = 0.0f;
			if (VertWorldY < InnerMinWY) DistY = InnerMinWY - VertWorldY;
			else if (VertWorldY > InnerMaxWY) DistY = VertWorldY - InnerMaxWY;

			float DistToEdge = FMath::Sqrt(DistX * DistX + DistY * DistY);

			// Compute falloff strength
			float FalloffStrength = 1.0f;
			if (FalloffWidth > 0.0f && DistToEdge > 0.0f)
			{
				if (DistToEdge >= FalloffWidth)
				{
					continue; // Outside the falloff band entirely
				}
				// Cosine falloff for smooth transition
				float NormDist = DistToEdge / FalloffWidth;
				FalloffStrength = 0.5f * (FMath::Cos(NormDist * PI) + 1.0f);
			}
			else if (FalloffWidth <= 0.0f && DistToEdge > 0.0f)
			{
				continue; // No falloff and outside inner rect
			}

			int32 Index = Y * SizeX + X;
			float CurrentHeight = static_cast<float>(HeightData[Index]);
			float NewHeight = FMath::Clamp(CurrentHeight + DeltaUint16 * FalloffStrength, 0.0f, 65535.0f);
			if (NewHeight == 0.0f || NewHeight == 65535.0f)
			{
				SaturatedCount++;
			}
			HeightData[Index] = static_cast<uint16>(FMath::RoundToInt(NewHeight));
		}
	}

	// Write using edit-layer-aware path to preserve paint layer weights.
	const FGuid EditLayerGuid = ResolveEditLayerGuid(Landscape);
	{
		FScopedSetLandscapeEditingLayer EditLayerScope(
			Landscape,
			EditLayerGuid,
			[Landscape]()
			{
				if (Landscape)
				{
					Landscape->RequestLayersContentUpdate(ELandscapeLayerUpdateMode::Update_Heightmap_All);
				}
			});

		SetEditLayerHeights(LandscapeInfo, MinX, MinY, MaxX, MaxY, HeightData.GetData());
	} // ~FHeightmapAccessor: flushes and releases heightmap texture write lock

	Landscape->RequestLayersContentUpdate(ELandscapeLayerUpdateMode::Update_Heightmap_All);

	UpdateLandscapeAfterHeightEdit(Landscape);

	if (SaturatedCount > 0)
	{
		UE_LOG(LogTemp, Warning, TEXT("ULandscapeService::RaiseLowerRegion: %d vertices hit height limit. Consider using landscape Z offset or higher Z scale."), SaturatedCount);
	}

	UE_LOG(LogTemp, Log, TEXT("ULandscapeService::RaiseLowerRegion: Raised/lowered region (%.0f,%.0f)-(%.0f,%.0f) by %.0f world units, falloff %.0f"),
		WorldCenterX - HalfW, WorldCenterY - HalfH, WorldCenterX + HalfW, WorldCenterY + HalfH, HeightDelta, FalloffWidth);
	return true;
}

// Simple hash-based noise function (no external dependencies)
static float HashNoise2D(int32 X, int32 Y, int32 Seed)
{
	// Simple integer hash
	int32 N = X + Y * 57 + Seed * 131;
	N = (N << 13) ^ N;
	return (1.0f - ((N * (N * N * 15731 + 789221) + 1376312589) & 0x7fffffff) / 1073741824.0f);
}

static float SmoothNoise2D(int32 X, int32 Y, int32 Seed)
{
	float Corners = (HashNoise2D(X - 1, Y - 1, Seed) + HashNoise2D(X + 1, Y - 1, Seed)
		+ HashNoise2D(X - 1, Y + 1, Seed) + HashNoise2D(X + 1, Y + 1, Seed)) / 16.0f;
	float Sides = (HashNoise2D(X - 1, Y, Seed) + HashNoise2D(X + 1, Y, Seed)
		+ HashNoise2D(X, Y - 1, Seed) + HashNoise2D(X, Y + 1, Seed)) / 8.0f;
	float Center = HashNoise2D(X, Y, Seed) / 4.0f;
	return Corners + Sides + Center;
}

static float CosineInterpolate(float A, float B, float X)
{
	float Ft = X * PI;
	float F = (1.0f - FMath::Cos(Ft)) * 0.5f;
	return A * (1.0f - F) + B * F;
}

static float InterpolatedNoise2D(float X, float Y, int32 Seed)
{
	int32 IntX = FMath::FloorToInt(X);
	int32 IntY = FMath::FloorToInt(Y);
	float FracX = X - IntX;
	float FracY = Y - IntY;

	float V1 = SmoothNoise2D(IntX, IntY, Seed);
	float V2 = SmoothNoise2D(IntX + 1, IntY, Seed);
	float V3 = SmoothNoise2D(IntX, IntY + 1, Seed);
	float V4 = SmoothNoise2D(IntX + 1, IntY + 1, Seed);

	float I1 = CosineInterpolate(V1, V2, FracX);
	float I2 = CosineInterpolate(V3, V4, FracX);

	return CosineInterpolate(I1, I2, FracY);
}

static float PerlinNoise2D(float X, float Y, float Frequency, int32 Octaves, int32 Seed)
{
	float Total = 0.0f;
	float Amplitude = 1.0f;
	float MaxAmplitude = 0.0f;

	for (int32 i = 0; i < Octaves; i++)
	{
		Total += InterpolatedNoise2D(X * Frequency, Y * Frequency, Seed + i * 1000) * Amplitude;
		MaxAmplitude += Amplitude;
		Frequency *= 2.0f;
		Amplitude *= 0.5f;
	}

	return Total / MaxAmplitude; // Normalize to [-1, 1]
}

FLandscapeNoiseResult ULandscapeService::ApplyNoise(
	const FString& LandscapeNameOrLabel,
	float WorldCenterX, float WorldCenterY,
	float WorldRadius,
	float Amplitude,
	float Frequency,
	int32 Seed,
	int32 Octaves)
{
	FLandscapeNoiseResult Result;

	ALandscape* Landscape = FindLandscapeByIdentifier(LandscapeNameOrLabel, nullptr, &Result.ErrorMessage);
	if (!Landscape)
	{
		if (Result.ErrorMessage.IsEmpty()) { Result.ErrorMessage = FString::Printf(TEXT("Landscape '%s' not found"), *LandscapeNameOrLabel); }
		UE_LOG(LogTemp, Warning, TEXT("ULandscapeService::ApplyNoise: %s"), *Result.ErrorMessage);
		return Result;
	}

	ULandscapeInfo* LandscapeInfo = Landscape->GetLandscapeInfo();
	if (!LandscapeInfo)
	{
		Result.ErrorMessage = TEXT("Could not get landscape info");
		return Result;
	}

	FVector LandscapeLocation = Landscape->GetActorLocation();
	FVector LandscapeScale = Landscape->GetActorScale3D();

	float LocalCenterX = (WorldCenterX - LandscapeLocation.X) / LandscapeScale.X;
	float LocalCenterY = (WorldCenterY - LandscapeLocation.Y) / LandscapeScale.Y;
	float LocalRadius = WorldRadius / LandscapeScale.X;

	int32 MinX = FMath::FloorToInt(LocalCenterX - LocalRadius);
	int32 MinY = FMath::FloorToInt(LocalCenterY - LocalRadius);
	int32 MaxX = FMath::CeilToInt(LocalCenterX + LocalRadius);
	int32 MaxY = FMath::CeilToInt(LocalCenterY + LocalRadius);

	// Clamp to landscape extent
	int32 LandMinX, LandMinY, LandMaxX, LandMaxY;
	if (!LandscapeInfo->GetLandscapeExtent(LandMinX, LandMinY, LandMaxX, LandMaxY))
	{
		Result.ErrorMessage = TEXT("Failed to get landscape extent");
		return Result;
	}

	MinX = FMath::Max(MinX, LandMinX);
	MinY = FMath::Max(MinY, LandMinY);
	MaxX = FMath::Min(MaxX, LandMaxX);
	MaxY = FMath::Min(MaxY, LandMaxY);

	if (MinX > MaxX || MinY > MaxY)
	{
		UE_LOG(LogTemp, Warning, TEXT("ULandscapeService::ApplyNoise: Region outside landscape bounds"));
		Result.ErrorMessage = TEXT("Region outside landscape bounds");
		return Result;
	}

	int32 SizeX = MaxX - MinX + 1;
	int32 SizeY = MaxY - MinY + 1;

	// Convert amplitude to uint16 heightmap units
	float ZScale = LandscapeScale.Z;
	float AmplitudeUint16 = Amplitude / (LANDSCAPE_ZSCALE * ZScale);

	// Clamp octaves to reasonable range
	Octaves = FMath::Clamp(Octaves, 1, 8);

	float MinDelta = 0.0f;
	float MaxDelta = 0.0f;
	int32 VerticesModified = 0;
	int32 SaturatedCount = 0;

	FScopedTransaction Transaction(NSLOCTEXT("LandscapeService", "ApplyNoise", "Apply Noise to Landscape"));

	// Read the SOURCE heights of the edit layer we are about to write (not the merged view) and
	// refuse if the region is entirely on unloaded / absent components (A2). The write goes
	// through WriteHeightsToEditLayer below.
	TArray<uint16> HeightData;
	if (!ReadEditLayerHeights(Landscape, LandscapeInfo, MinX, MinY, MaxX, MaxY, HeightData))
	{
		UE_LOG(LogTemp, Warning, TEXT("ULandscapeService::ApplyNoise: region (%d,%d)-(%d,%d) has no loaded landscape components — nothing written"),
			MinX, MinY, MaxX, MaxY);
		Result.ErrorMessage = TEXT("Region has no loaded landscape components");
		return Result;
	}

	{
		for (int32 Y = 0; Y < SizeY; Y++)
		{
			for (int32 X = 0; X < SizeX; X++)
			{
				float VertX = static_cast<float>(MinX + X);
				float VertY = static_cast<float>(MinY + Y);

			// Distance from center for circular falloff
			float Distance = FMath::Sqrt(FMath::Square(VertX - LocalCenterX) + FMath::Square(VertY - LocalCenterY));
			if (Distance >= LocalRadius)
			{
				continue;
			}

			// Smooth falloff at edges
			float Falloff = 0.5f * (FMath::Cos(Distance / LocalRadius * PI) + 1.0f);

			// Generate noise using world coordinates for consistency across calls
			float WorldVertX = LandscapeLocation.X + VertX * LandscapeScale.X;
			float WorldVertY = LandscapeLocation.Y + VertY * LandscapeScale.Y;
			float NoiseValue = PerlinNoise2D(WorldVertX, WorldVertY, Frequency, Octaves, Seed);

			int32 Index = Y * SizeX + X;
			float CurrentHeight = static_cast<float>(HeightData[Index]);
			float Delta = NoiseValue * AmplitudeUint16 * Falloff;

			// Track delta statistics in world units
			float DeltaWorld = Delta * LANDSCAPE_ZSCALE * ZScale;
			MinDelta = FMath::Min(MinDelta, DeltaWorld);
			MaxDelta = FMath::Max(MaxDelta, DeltaWorld);
			VerticesModified++;

			float NewHeight = FMath::Clamp(CurrentHeight + Delta, 0.0f, 65535.0f);
			if (NewHeight == 0.0f || NewHeight == 65535.0f)
			{
				SaturatedCount++;
			}
			HeightData[Index] = static_cast<uint16>(FMath::RoundToInt(NewHeight));
		}
	}

	} // end noise application

	WriteHeightsToEditLayer(Landscape, LandscapeInfo, MinX, MinY, MaxX, MaxY, HeightData.GetData());

	UpdateLandscapeAfterHeightEdit(Landscape);

	if (SaturatedCount > 0)
	{
		UE_LOG(LogTemp, Warning, TEXT("ULandscapeService::ApplyNoise: %d vertices hit height limit."), SaturatedCount);
	}

	Result.bSuccess = true;
	Result.MinDeltaApplied = MinDelta;
	Result.MaxDeltaApplied = MaxDelta;
	Result.VerticesModified = VerticesModified;
	Result.SaturatedVertices = SaturatedCount;

	UE_LOG(LogTemp, Log, TEXT("ULandscapeService::ApplyNoise: Applied noise at (%.0f, %.0f) radius %.0f, amplitude %.0f, freq %.4f, octaves %d. Delta range [%.1f, %.1f], %d vertices modified, %d saturated"),
		WorldCenterX, WorldCenterY, WorldRadius, Amplitude, Frequency, Octaves, MinDelta, MaxDelta, VerticesModified, SaturatedCount);
	return Result;
}

// =================================================================
// Paint Layer Operations
// =================================================================

TArray<FLandscapeLayerInfo_Custom> ULandscapeService::ListLayers(const FString& LandscapeNameOrLabel)
{
	TArray<FLandscapeLayerInfo_Custom> Result;

	ALandscape* Landscape = FindLandscapeByIdentifier(LandscapeNameOrLabel);
	if (!Landscape)
	{
		UE_LOG(LogTemp, Warning, TEXT("ULandscapeService::ListLayers: Landscape identifier '%s' could not be resolved"), *LandscapeNameOrLabel);
		return Result;
	}

	ULandscapeInfo* Info = Landscape->GetLandscapeInfo();
	if (!Info)
	{
		return Result;
	}

	for (const FLandscapeInfoLayerSettings& LayerSettings : Info->Layers)
	{
		FLandscapeLayerInfo_Custom LayerInfo;
		if (LayerSettings.LayerInfoObj)
		{
			LayerInfo.LayerName = LayerSettings.LayerInfoObj->GetLayerName().ToString();
			LayerInfo.LayerInfoPath = LayerSettings.LayerInfoObj->GetPathName();
			LayerInfo.bIsWeightBlended = LayerSettings.LayerInfoObj->GetBlendMethod() != ELandscapeTargetLayerBlendMethod::None;
		}
		else
		{
			LayerInfo.LayerName = LayerSettings.GetLayerName().ToString();
		}
		Result.Add(LayerInfo);
	}

	return Result;
}

// Defined later in this file (near the paint functions).
static ULandscapeLayerInfoObject* FindLayerInfoByName(ULandscapeInfo* Info, const FString& LayerName);

bool ULandscapeService::AddLayer(
	const FString& LandscapeNameOrLabel,
	const FString& LayerInfoAssetPath)
{
	ALandscape* Landscape = FindLandscapeByIdentifier(LandscapeNameOrLabel);
	if (!Landscape)
	{
		UE_LOG(LogTemp, Warning, TEXT("ULandscapeService::AddLayer: Landscape identifier '%s' could not be resolved"), *LandscapeNameOrLabel);
		return false;
	}

	UObject* LoadedObj = UEditorAssetLibrary::LoadAsset(LayerInfoAssetPath);
	if (!LoadedObj)
	{
		UE_LOG(LogTemp, Error, TEXT("ULandscapeService::AddLayer: Failed to load layer info asset '%s'"), *LayerInfoAssetPath);
		return false;
	}

	ULandscapeLayerInfoObject* LayerInfoObj = Cast<ULandscapeLayerInfoObject>(LoadedObj);
	if (!LayerInfoObj)
	{
		UE_LOG(LogTemp, Error, TEXT("ULandscapeService::AddLayer: Asset is not a ULandscapeLayerInfoObject: '%s'"), *LayerInfoAssetPath);
		return false;
	}

	ULandscapeInfo* Info = Landscape->GetLandscapeInfo();
	if (!Info)
	{
		UE_LOG(LogTemp, Error, TEXT("ULandscapeService::AddLayer: No landscape info"));
		return false;
	}

	FScopedTransaction Transaction(NSLOCTEXT("LandscapeService", "AddLayer", "Add Landscape Layer"));

	// Register in the PERSISTENT per-proxy target-layer list FIRST. ULandscapeInfo is a
	// transient object rebuilt from the proxies' TargetLayers on every map load — writing
	// only Info->Layers (the old behaviour) meant the layer (and all painted weights for it)
	// silently vanished on save/reload.
	const FName LayerFName = LayerInfoObj->GetLayerName();
	if (!Landscape->HasTargetLayer(LayerFName))
	{
		Landscape->Modify();
		Landscape->AddTargetLayer(LayerFName, FLandscapeTargetLayerSettings(LayerInfoObj));
	}

	// Keep the transient LandscapeInfo in sync for this session (AddTargetLayer's
	// PostEditChange may already have refreshed it — guard against a duplicate entry).
	if (!FindLayerInfoByName(Info, LayerFName.ToString()))
	{
		FLandscapeInfoLayerSettings NewLayerSettings(LayerInfoObj, Landscape);
		Info->Layers.Add(NewLayerSettings);
	}

	// Update the component layer allowlist
	Info->UpdateComponentLayerAllowList();

	UE_LOG(LogTemp, Log, TEXT("ULandscapeService::AddLayer: Added layer '%s' to landscape '%s'"),
		*LayerInfoObj->GetLayerName().ToString(), *LandscapeNameOrLabel);
	return true;
}

FLandscapeLayerInfoReplacementResult ULandscapeService::ReplaceLayerInfoWithResult(
	const FString& LandscapeNameOrLabel,
	ULandscapeLayerInfoObject* FromLayerInfo,
	ULandscapeLayerInfoObject* ToLayerInfo,
	bool bAllowUnrepairedReferences)
{
	FLandscapeLayerInfoReplacementResult Result;
	Result.bSuccess = ReplaceLayerInfoInternal(LandscapeNameOrLabel, FromLayerInfo, ToLayerInfo, bAllowUnrepairedReferences, Result.Message);
	if (!Result.bSuccess)
	{
		Result.Message = TEXT("Replacement did not complete; no changes made. Other safety checks still apply. ") + Result.Message;
	}
	return Result;
}

bool ULandscapeService::ReplaceLayerInfo(
	const FString& LandscapeNameOrLabel,
	ULandscapeLayerInfoObject* FromLayerInfo,
	ULandscapeLayerInfoObject* ToLayerInfo)
{
	FString Message;
	const bool bSuccess = ReplaceLayerInfoInternal(LandscapeNameOrLabel, FromLayerInfo, ToLayerInfo, false, Message);
	if (!bSuccess && (Message.Contains(TEXT("brush references")) || Message.Contains(TEXT("Custom edit layer")) ||
		Message.StartsWith(TEXT("All Landscape components")) || Message.StartsWith(TEXT("Load all Landscape components")) ||
		Message.StartsWith(TEXT("Load and register all Landscape proxies")) || Message.StartsWith(TEXT("Ambiguous edit-layer references"))))
	{
		UE_LOG(LogTemp, Warning, TEXT("ULandscapeService::ReplaceLayerInfo: %s"), *Message);
	}
	return bSuccess;
}

bool ULandscapeService::ReplaceLayerInfoInternal(
	const FString& LandscapeNameOrLabel,
	ULandscapeLayerInfoObject* FromLayerInfo,
	ULandscapeLayerInfoObject* ToLayerInfo,
	bool bAllowUnrepairedReferences,
	FString& OutMessage)
{
	const auto Fail = [&](const FString& Reason) { OutMessage = Reason; return false; };
	if (!IsInGameThread() || !GEditor || GEditor->PlayWorld) { return Fail(TEXT("Requires the Editor game thread with PIE stopped.")); }
	FString UnavailableReason;
	ALandscape* Landscape = FindLandscapeByIdentifier(LandscapeNameOrLabel, nullptr, &UnavailableReason);
	if (!UnavailableReason.IsEmpty()) { return Fail(UnavailableReason); }
	ULandscapeInfo* Info = Landscape ? Landscape->GetLandscapeInfo() : nullptr;
	if (!Info || !Landscape->GetWorld() || Landscape->GetWorld()->WorldType != EWorldType::Editor || !FromLayerInfo || !ToLayerInfo ||
		FromLayerInfo->GetLayerName().IsNone() || FromLayerInfo->GetLayerName() != ToLayerInfo->GetLayerName() ||
		FromLayerInfo->GetBlendMethod() != ToLayerInfo->GetBlendMethod() ||
		FromLayerInfo->GetBlendGroup() != ToLayerInfo->GetBlendGroup() ||
		FromLayerInfo->GetPhysicalMaterial() != ToLayerInfo->GetPhysicalMaterial() ||
		FromLayerInfo->GetMinimumCollisionRelevanceWeight() != ToLayerInfo->GetMinimumCollisionRelevanceWeight())
	{
		return Fail(TEXT("Landscape or LayerInfo assets are invalid, or their names, blend settings, physical materials or collision thresholds do not match."));
	}
	if (FromLayerInfo == ToLayerInfo) { return true; }

	UWorld* World = Landscape->GetWorld();
	if (World->IsPartitionedWorld())
	{
		// The engine's unloaded-component query only covers the persistent level.
		if (Landscape->GetLevel() != World->PersistentLevel || !World->GetWorldPartition()->IsInitialized()) { return Fail(TEXT("World Partition must be initialized and the Landscape must be in the persistent level.")); }
	}
	else
	{
		for (const ULevelStreaming* Level : World->GetStreamingLevels())
		{
			if (Level && (!Level->IsLevelLoaded() || !Level->IsLevelVisible())) { return Fail(TEXT("Load and show all streaming levels before replacement.")); }
		}
	}
	if (!Info->AreAllComponentsRegistered())
	{
		return Fail(TEXT("All Landscape components must be registered"));
	}
	const FIntRect Extent = Info->GetCompleteLandscapeExtent();
	if (World->IsPartitionedWorld() && (Extent.Min.X > Extent.Max.X || Extent.Min.Y > Extent.Max.Y)) { return Fail(TEXT("Landscape extent is unavailable; save the new Landscape and load all proxies.")); }
	if (Extent.Min.X <= Extent.Max.X && Extent.Min.Y <= Extent.Max.Y &&
		Info->HasUnloadedComponentsInRegion(Extent.Min.X, Extent.Min.Y, Extent.Max.X, Extent.Max.Y))
	{
		return Fail(TEXT("Load all Landscape components before replacing LayerInfo"));
	}

	bool bFoundSource = false;
	bool bWouldMerge = false;
	bool bUnmappedComponent = false;
	TSet<ULandscapeComponent*> InspectedComponents;
	TArray<ALandscapeProxy*> Proxies;
	const auto Inspect = [&](const TArray<FWeightmapLayerAllocationInfo>& Allocations)
	{
		bool bFrom = false;
		bool bTo = false;
		for (const FWeightmapLayerAllocationInfo& Allocation : Allocations)
		{
			bFrom |= Allocation.LayerInfo == FromLayerInfo;
			bTo |= Allocation.LayerInfo == ToLayerInfo;
		}
		bFoundSource |= bFrom;
		bWouldMerge |= bFrom && bTo;
	};
	Info->ForEachLandscapeProxy([&](ALandscapeProxy* Proxy)
	{
		Proxies.Add(Proxy);
		for (const auto& Pair : Proxy->GetTargetLayers()) { bFoundSource |= Pair.Value.LayerInfoObj == FromLayerInfo; }
		for (ULandscapeComponent* Component : Proxy->LandscapeComponents)
		{
			if (!Component) { continue; }
			InspectedComponents.Add(Component);
			bUnmappedComponent |= Info->XYtoComponentMap.FindRef(Component->GetComponentKey()) != Component;
			Inspect(Component->GetWeightmapLayerAllocations(false));
			Inspect(Component->MobileWeightmapLayerAllocations);
			Component->ForEachLayer([&](const FGuid&, FLandscapeLayerComponentData& Data) { Inspect(Data.WeightmapData.LayerAllocations); });
		}
		for (ULandscapeHeightfieldCollisionComponent* Component : Proxy->CollisionComponents)
		{
			if (Component && Component->ComponentLayerInfos.Contains(FromLayerInfo) && Component->ComponentLayerInfos.Contains(ToLayerInfo))
			{
				bWouldMerge = true;
			}
		}
		return true;
	});
	for (const auto& Pair : Info->XYtoComponentMap)
	{
		if (!Pair.Value || !InspectedComponents.Contains(Pair.Value) || Pair.Key != Pair.Value->GetComponentKey()) { return Fail(TEXT("Landscape component inventory is incomplete or inconsistent.")); }
	}
	TSet<ALandscapeProxy*> LiveProxies;
	for (TActorIterator<ALandscapeProxy> It(World, ALandscapeProxy::StaticClass(), EActorIteratorFlags::SkipPendingKill); It; ++It)
	{
		ALandscapeProxy* Proxy = *It;
		if (Proxy->GetLandscapeGuid() == Landscape->GetLandscapeGuid())
		{
			if (!Proxies.Contains(Proxy)) { return Fail(TEXT("A live Landscape proxy is missing from the registered inventory.")); }
			LiveProxies.Add(Proxy);
		}
	}
	for (ALandscapeProxy* Proxy : Proxies)
	{
		if (!IsValid(Proxy) || Proxy->GetWorld() != World || Proxy->GetLandscapeGuid() != Landscape->GetLandscapeGuid() ||
			!Proxy->HasActorRegisteredAllComponents() || !LiveProxies.Contains(Proxy)) { return Fail(TEXT("A Landscape proxy is unavailable or unregistered.")); }
	}
	if (UWorldPartition* WorldPartition = World->GetWorldPartition())
	{
		bool bMissingProxy = false;
		FWorldPartitionHelpers::ForEachActorDescInstance<ALandscapeProxy>(WorldPartition, [&](const FWorldPartitionActorDescInstance* Instance)
		{
			const FLandscapeActorDesc* Desc = static_cast<const FLandscapeActorDesc*>(Instance->GetActorDesc());
			if (Desc->GridGuid != Landscape->GetOriginalLandscapeGuid() && Desc->GridGuid != Landscape->GetLandscapeGuid() &&
				Desc->GetSceneOutlinerParent() != Landscape->GetActorGuid()) { return true; }
			ALandscapeProxy* Proxy = Instance->IsLoaded() ? Cast<ALandscapeProxy>(Instance->GetActor(false)) : nullptr;
			// A removed proxy may remain resident, so IsLoaded alone does not establish registration.
			bMissingProxy = !IsValid(Proxy) || Proxy->GetWorld() != World || Proxy->GetLevel() != World->PersistentLevel ||
				Proxy->GetLandscapeGuid() != Landscape->GetLandscapeGuid() ||
				!Proxy->HasActorRegisteredAllComponents() || !Proxies.Contains(Proxy) || !LiveProxies.Contains(Proxy);
			return !bMissingProxy;
		});
		if (bMissingProxy)
		{
			return Fail(TEXT("Load and register all Landscape proxies before replacing LayerInfo"));
		}
	}
	if (bWouldMerge) { return Fail(TEXT("Source and destination have overlapping allocations or collision identities.")); }
	if (bUnmappedComponent) { return Fail(TEXT("A Landscape component is missing from the component map.")); }
	bool bMissingBrush = false;
	Landscape->ForEachLayerConst([&](const FLandscapeLayer& Layer)
	{
		for (const FLandscapeLayerBrush& Brush : Layer.Brushes)
		{
			const ALandscapeBlueprintBrushBase* Actor = Brush.GetBrush();
			if (!IsValid(Actor)) { bMissingBrush = true; continue; }
			OutMessage += FString::Printf(TEXT("Attached brush '%s': brush references may remain unchanged. "), *Actor->GetPathName());
		}
		return true;
	});
	if (bMissingBrush) { return Fail(TEXT("An attached brush is unavailable; resolve the missing brush before retrying.")); }
	TArray<ULandscapeEditLayerBase*> BlendLayers;
	TArray<ULandscapeEditLayerBase*> CustomLayers;
	for (ULandscapeEditLayerBase* EditLayer : Landscape->GetEditLayers())
	{
		if (!EditLayer) { return Fail(TEXT("A Landscape edit layer is unavailable.")); }
		// Custom layers can retain soft or indirect references invisible to this scan.
		if (EditLayer->GetClass() != ULandscapeEditLayer::StaticClass() && EditLayer->GetClass() != ULandscapeEditLayerSplines::StaticClass())
		{
			CustomLayers.Add(EditLayer);
			OutMessage += FString::Printf(TEXT("Custom edit layer '%s' (%s): its references may remain unchanged. "), *EditLayer->GetName().ToString(), *EditLayer->GetGuid().ToString());
		}
		TArray<UObject*> References;
		FReferenceFinder Finder(References, nullptr, true, true, false, false);
		Finder.FindReferences(EditLayer);
		if (References.Contains(FromLayerInfo))
		{
			if (References.Contains(ToLayerInfo))
			{
				return Fail(FString::Printf(TEXT("Ambiguous edit-layer references on '%s'; both LayerInfo assets are referenced."), *EditLayer->GetName().ToString()));
			}
			BlendLayers.Add(EditLayer);
		}
	}
	if (!bFoundSource)
	{
		const FLandscapeTargetLayerSettings* Settings = Landscape->GetTargetLayers().Find(ToLayerInfo->GetLayerName());
		if (!Settings || Settings->LayerInfoObj != ToLayerInfo) { return Fail(TEXT("The source is not allocated and the target does not already use the destination LayerInfo.")); }
	}
	if (!OutMessage.IsEmpty())
	{
		OutMessage += TEXT("External references are not verified or repaired.");
		if (!bAllowUnrepairedReferences)
		{
			OutMessage += TEXT(" Obtain user approval before setting bAllowUnrepairedReferences.");
			return false;
		}
	}
	const auto RebindAllowList = [&](ULandscapeComponent* Component)
	{
		if (Component->LayerAllowList.Remove(FromLayerInfo) > 0) { Component->LayerAllowList.AddUnique(ToLayerInfo); }
	};
	if (!bFoundSource)
	{
		bool bStaleCache = !BlendLayers.IsEmpty();
		for (ALandscapeProxy* Proxy : Proxies)
		{
			for (ULandscapeComponent* Component : Proxy->LandscapeComponents)
			{
				if (Component && Component->LayerAllowList.Contains(FromLayerInfo)) { bStaleCache = true; }
			}
			for (ULandscapeHeightfieldCollisionComponent* Component : Proxy->CollisionComponents)
			{
				if (Component && Component->ComponentLayerInfos.Contains(FromLayerInfo)) { bStaleCache = true; }
			}
		}
		if (!bStaleCache) { return true; }
		FScopedTransaction Transaction(NSLOCTEXT("LandscapeService", "RepairLayerInfoCache", "Repair Landscape Layer Info References"));
		if (!BlendLayers.IsEmpty())
		{
			for (ULandscapeEditLayerBase* EditLayer : BlendLayers) { EditLayer->Modify(); }
			for (ULandscapeEditLayerBase* EditLayer : CustomLayers) { if (!BlendLayers.Contains(EditLayer)) { EditLayer->Modify(); } }
			Landscape->ReplaceLayerSubstractiveBlendStatus(FromLayerInfo, ToLayerInfo, true);
		}
		for (ALandscapeProxy* Proxy : Proxies)
		{
			for (ULandscapeComponent* Component : Proxy->LandscapeComponents)
			{
				if (!Component || !Component->LayerAllowList.Contains(FromLayerInfo)) { continue; }
				Component->Modify();
				RebindAllowList(Component);
			}
			for (ULandscapeHeightfieldCollisionComponent* Component : Proxy->CollisionComponents)
			{
				if (!Component || !Component->ComponentLayerInfos.Contains(FromLayerInfo)) { continue; }
				Component->Modify();
				for (TObjectPtr<ULandscapeLayerInfoObject>& Layer : Component->ComponentLayerInfos)
				{
					if (Layer == FromLayerInfo) { Layer = ToLayerInfo; }
				}
			}
		}
		return true;
	}

	const FLandscapeTargetLayerSettings* ExistingTarget = Landscape->GetTargetLayers().Find(FromLayerInfo->GetLayerName());
	const FString ReimportPath = ExistingTarget ? ExistingTarget->ReimportLayerFilePath : FString();
	FScopedTransaction Transaction(NSLOCTEXT("LandscapeService", "ReplaceLayerInfo", "Replace Landscape Layer Info"));
	Info->Modify();
	for (ULandscapeEditLayerBase* EditLayer : BlendLayers) { EditLayer->Modify(); }
	for (ULandscapeEditLayerBase* EditLayer : CustomLayers) { if (!BlendLayers.Contains(EditLayer)) { EditLayer->Modify(); } }
	for (ALandscapeProxy* Proxy : Proxies)
	{
		Proxy->Modify();
		for (ULandscapeComponent* Component : Proxy->LandscapeComponents) { if (Component) { Component->Modify(); } }
		for (ULandscapeHeightfieldCollisionComponent* Component : Proxy->CollisionComponents) { if (Component) { Component->Modify(); } }
	}
	// Same call used by the Landscape Paint target-layer picker. It preserves the
	// active edit layer and replaces all edit-layer allocations without stamping paint.
	Info->ReplaceLayer(FromLayerInfo, ToLayerInfo);
	if (!ReimportPath.IsEmpty())
	{
		FLandscapeTargetLayerSettings Settings = Landscape->GetTargetLayers().FindChecked(ToLayerInfo->GetLayerName());
		Settings.ReimportLayerFilePath = ReimportPath;
		Landscape->UpdateTargetLayer(ToLayerInfo->GetLayerName(), Settings);
	}
	const auto Rebind = [&](TArray<FWeightmapLayerAllocationInfo>& Allocations)
	{
		for (FWeightmapLayerAllocationInfo& Allocation : Allocations)
		{
			if (Allocation.LayerInfo == FromLayerInfo) { Allocation.LayerInfo = ToLayerInfo; }
		}
	};
	for (ALandscapeProxy* Proxy : Proxies)
	{
		// Native replacement schedules a weightmap refresh; do not leave serialized
		// derived/mobile/collision identities pointing at the old asset until that tick.
		for (ULandscapeComponent* Component : Proxy->LandscapeComponents)
		{
			if (!Component) { continue; }
			Rebind(Component->GetWeightmapLayerAllocations(false));
			Rebind(Component->MobileWeightmapLayerAllocations);
			RebindAllowList(Component);
		}
		for (ULandscapeHeightfieldCollisionComponent* Component : Proxy->CollisionComponents)
		{
			if (!Component) { continue; }
			for (TObjectPtr<ULandscapeLayerInfoObject>& Layer : Component->ComponentLayerInfos)
			{
				if (Layer == FromLayerInfo) { Layer = ToLayerInfo; }
			}
		}
	}
	Info->UpdateComponentLayerAllowList();
	UE_LOG(LogTemp, Log, TEXT("ULandscapeService::ReplaceLayerInfo: Rebound '%s' to '%s' on '%s' (not saved)"),
		*FromLayerInfo->GetPathName(), *ToLayerInfo->GetPathName(), *LandscapeNameOrLabel);
	return true;
}

bool ULandscapeService::RemoveLayer(
	const FString& LandscapeNameOrLabel,
	const FString& LayerName)
{
	ALandscape* Landscape = FindLandscapeByIdentifier(LandscapeNameOrLabel);
	if (!Landscape)
	{
		UE_LOG(LogTemp, Warning, TEXT("ULandscapeService::RemoveLayer: Landscape identifier '%s' could not be resolved"), *LandscapeNameOrLabel);
		return false;
	}

	ULandscapeInfo* Info = Landscape->GetLandscapeInfo();
	if (!Info)
	{
		return false;
	}

	FScopedTransaction Transaction(NSLOCTEXT("LandscapeService", "RemoveLayer", "Remove Landscape Layer"));

	bool bFound = false;
	for (int32 i = Info->Layers.Num() - 1; i >= 0; i--)
	{
		FName CurrentLayerName = Info->Layers[i].GetLayerName();
		if (CurrentLayerName.ToString().Equals(LayerName, ESearchCase::IgnoreCase))
		{
			Info->Layers.RemoveAt(i);
			bFound = true;
			break;
		}
	}

	if (bFound)
	{
		Info->UpdateComponentLayerAllowList();
		UE_LOG(LogTemp, Log, TEXT("ULandscapeService::RemoveLayer: Removed layer '%s' from '%s'"), *LayerName, *LandscapeNameOrLabel);
	}
	else
	{
		UE_LOG(LogTemp, Warning, TEXT("ULandscapeService::RemoveLayer: Layer '%s' not found on '%s'"), *LayerName, *LandscapeNameOrLabel);
	}

	return bFound;
}

TArray<FLandscapeLayerWeightSample> ULandscapeService::GetLayerWeightsAtLocation(
	const FString& LandscapeNameOrLabel,
	float WorldX, float WorldY)
{
	TArray<FLandscapeLayerWeightSample> Result;

	ALandscape* Landscape = FindLandscapeByIdentifier(LandscapeNameOrLabel);
	if (!Landscape)
	{
		UE_LOG(LogTemp, Warning, TEXT("ULandscapeService::GetLayerWeightsAtLocation: Landscape identifier '%s' could not be resolved"), *LandscapeNameOrLabel);
		return Result;
	}

	ULandscapeInfo* Info = Landscape->GetLandscapeInfo();
	if (!Info)
	{
		return Result;
	}

	// Convert world to landscape local
	FVector LandscapeLocation = Landscape->GetActorLocation();
	FVector LandscapeScale = Landscape->GetActorScale3D();

	int32 LocalX = FMath::RoundToInt((WorldX - LandscapeLocation.X) / LandscapeScale.X);
	int32 LocalY = FMath::RoundToInt((WorldY - LandscapeLocation.Y) / LandscapeScale.Y);
	if (RefuseLandscapeRead(TEXT("GetLayerWeightsAtLocation"),
		UnloadedLandscapeReadError(Landscape, LandscapeNameOrLabel, LocalX, LocalY, LocalX, LocalY)))
	{
		return Result;
	}

	// Read from the edit layer (matching paint/set write paths) so that
	// weight changes are visible immediately without waiting for deferred layer resolution.
	FGuid LayerGuid = ResolveEditLayerGuid(Landscape);
	FScopedSetLandscapeEditingLayer EditLayerScope(Landscape, LayerGuid);

	for (const FLandscapeInfoLayerSettings& LayerSettings : Info->Layers)
	{
		if (!LayerSettings.LayerInfoObj)
		{
			continue;
		}

		// Read a single pixel of weight data from the edit layer
		TArray<uint8> WeightData;
		WeightData.SetNumZeroed(1);
		int32 X1 = LocalX, Y1 = LocalY, X2 = LocalX, Y2 = LocalY;
		FLandscapeReadOnlyAccess Read(Info);
		Read.Edit.GetWeightData(LayerSettings.LayerInfoObj, X1, Y1, X2, Y2, WeightData.GetData(), 0);

		FLandscapeLayerWeightSample Sample;
		Sample.LayerName = LayerSettings.LayerInfoObj->GetLayerName().ToString();
		Sample.Weight = WeightData[0] / 255.0f;
		Result.Add(Sample);
	}

	return Result;
}

bool ULandscapeService::PaintLayerAtLocation(
	const FString& LandscapeNameOrLabel,
	const FString& LayerName,
	float WorldX, float WorldY,
	float BrushRadius,
	float Strength)
{
	ALandscape* Landscape = FindLandscapeByIdentifier(LandscapeNameOrLabel);
	if (!Landscape)
	{
		UE_LOG(LogTemp, Warning, TEXT("ULandscapeService::PaintLayerAtLocation: Landscape identifier '%s' could not be resolved"), *LandscapeNameOrLabel);
		return false;
	}

	ULandscapeInfo* Info = Landscape->GetLandscapeInfo();
	if (!Info)
	{
		return false;
	}

	// Find the target layer info
	ULandscapeLayerInfoObject* TargetLayer = nullptr;
	for (const FLandscapeInfoLayerSettings& LayerSettings : Info->Layers)
	{
		if (LayerSettings.LayerInfoObj &&
			LayerSettings.LayerInfoObj->GetLayerName().ToString().Equals(LayerName, ESearchCase::IgnoreCase))
		{
			TargetLayer = LayerSettings.LayerInfoObj;
			break;
		}
	}

	if (!TargetLayer)
	{
		UE_LOG(LogTemp, Error, TEXT("ULandscapeService::PaintLayerAtLocation: Layer '%s' not found on landscape"), *LayerName);
		return false;
	}

	FVector LandscapeLocation = Landscape->GetActorLocation();
	FVector LandscapeScale = Landscape->GetActorScale3D();

	float LocalX = (WorldX - LandscapeLocation.X) / LandscapeScale.X;
	float LocalY = (WorldY - LandscapeLocation.Y) / LandscapeScale.Y;
	float LocalRadius = BrushRadius / LandscapeScale.X;

	int32 MinX = FMath::FloorToInt(LocalX - LocalRadius);
	int32 MinY = FMath::FloorToInt(LocalY - LocalRadius);
	int32 MaxX = FMath::CeilToInt(LocalX + LocalRadius);
	int32 MaxY = FMath::CeilToInt(LocalY + LocalRadius);

	int32 LandMinX, LandMinY, LandMaxX, LandMaxY;
	if (!Info->GetLandscapeExtent(LandMinX, LandMinY, LandMaxX, LandMaxY))
	{
		return false;
	}

	MinX = FMath::Max(MinX, LandMinX);
	MinY = FMath::Max(MinY, LandMinY);
	MaxX = FMath::Min(MaxX, LandMaxX);
	MaxY = FMath::Min(MaxY, LandMaxY);

	if (MinX > MaxX || MinY > MaxY)
	{
		return false;
	}

	int32 SizeX = MaxX - MinX + 1;
	int32 SizeY = MaxY - MinY + 1;

	FScopedTransaction Transaction(NSLOCTEXT("LandscapeService", "PaintLayer", "Paint Landscape Layer"));

	// Use edit layer system (same fix as heightmap writing)
	FGuid LayerGuid = ResolveEditLayerGuid(Landscape);
	FScopedSetLandscapeEditingLayer EditLayerScope(Landscape, LayerGuid);

	// Scope the TAlphamapAccessor so its destructor releases the texture write
	// lock before any subsequent layer resolve / texture compression.
	{
		// Use TAlphamapAccessor which properly handles edit layers (mirrors FHeightmapAccessor pattern)
		TAlphamapAccessor<false> AlphaAccessor(Info, TargetLayer);

		// Read current weight data for the target layer
		TArray<uint8> WeightData;
		WeightData.SetNumZeroed(SizeX * SizeY);
		AlphaAccessor.GetData(MinX, MinY, MaxX, MaxY, WeightData.GetData());

		// Apply brush to weight data
		for (int32 Y = 0; Y < SizeY; Y++)
		{
			for (int32 X = 0; X < SizeX; X++)
			{
				float VertX = static_cast<float>(MinX + X);
				float VertY = static_cast<float>(MinY + Y);
				float Distance = FMath::Sqrt(FMath::Square(VertX - LocalX) + FMath::Square(VertY - LocalY));

				float Falloff = CalculateBrushFalloff(Distance, LocalRadius, TEXT("Smooth"));
				if (Falloff > 0.0f)
				{
					int32 Index = Y * SizeX + X;
					float Current = WeightData[Index] / 255.0f;
					float NewWeight = FMath::Clamp(Current + Strength * Falloff, 0.0f, 1.0f);
					WeightData[Index] = static_cast<uint8>(FMath::RoundToInt(NewWeight * 255.0f));
				}
			}
		}

		// Write weight data through the edit layer system
		AlphaAccessor.SetData(MinX, MinY, MaxX, MaxY, WeightData.GetData(), ELandscapeLayerPaintingRestriction::None);
		AlphaAccessor.Flush();
	} // ~TAlphamapAccessor: releases texture write lock

	// NOTE: ForceLayersFullUpdate() is intentionally NOT called here to allow
	// batching multiple paint strokes. Call UpdateLandscapeAfterHeightEdit()
	// or trigger a layer update after completing all paint operations.

	UE_LOG(LogTemp, Log, TEXT("ULandscapeService::PaintLayerAtLocation: Painted '%s' at (%.0f, %.0f)"),
		*LayerName, WorldX, WorldY);
	return true;
}

// =================================================================
// Property Operations
// =================================================================

bool ULandscapeService::SetLandscapeMaterial(
	const FString& LandscapeNameOrLabel,
	const FString& MaterialPath)
{
	ALandscape* Landscape = FindLandscapeByIdentifier(LandscapeNameOrLabel);
	if (!Landscape)
	{
		UE_LOG(LogTemp, Warning, TEXT("ULandscapeService::SetLandscapeMaterial: Landscape identifier '%s' could not be resolved"), *LandscapeNameOrLabel);
		return false;
	}

	UObject* LoadedObj = UEditorAssetLibrary::LoadAsset(MaterialPath);
	UMaterialInterface* Material = Cast<UMaterialInterface>(LoadedObj);
	if (!Material)
	{
		UE_LOG(LogTemp, Error, TEXT("ULandscapeService::SetLandscapeMaterial: Failed to load material '%s'"), *MaterialPath);
		return false;
	}

	FScopedTransaction Transaction(NSLOCTEXT("LandscapeService", "SetMaterial", "Set Landscape Material"));

	Landscape->Modify();
	Landscape->LandscapeMaterial = Material;

	// Name the changed property (as ALandscapeProxy::EditorSetLandscapeMaterial does) so
	// ALandscape::PostEditChangeProperty rebuilds materials and propagates the change to
	// World Partition streaming proxies; a bare PostEditChange() does not reach them.
	if (FProperty* MaterialProperty = FindFProperty<FProperty>(ALandscapeProxy::StaticClass(), GET_MEMBER_NAME_CHECKED(ALandscapeProxy, LandscapeMaterial)))
	{
		FPropertyChangedEvent PropertyChangedEvent(MaterialProperty);
		Landscape->PostEditChangeProperty(PropertyChangedEvent);
	}
	else
	{
		Landscape->PostEditChange();
	}

	// Refresh components
	for (ULandscapeComponent* Component : Landscape->LandscapeComponents)
	{
		if (Component)
		{
			Component->MarkRenderStateDirty();
		}
	}

	UE_LOG(LogTemp, Log, TEXT("ULandscapeService::SetLandscapeMaterial: Set material '%s' on landscape '%s'"),
		*MaterialPath, *LandscapeNameOrLabel);
	return true;
}

// =================================================================
// Render materials (#704)
// =================================================================

namespace LandscapeRenderMaterials
{
	/** The object that owns the shader map an instance draws with: the first instance up the chain with its own static permutation, else the base material. */
	static UMaterialInterface* PermutationOwner(UMaterialInterface* Material)
	{
		UMaterialInterface* Current = Material;
		while (UMaterialInstance* Instance = Cast<UMaterialInstance>(Current))
		{
			if (Instance->bHasStaticPermutationResource || !Instance->Parent)
			{
				return Instance;
			}
			Current = Instance->Parent;
		}
		return Current;
	}

	static FString PathOf(const UObject* Object)
	{
		return Object ? Object->GetPathName() : FString();
	}

	/** Fills the statistics of one permutation the way UMaterialEditingLibrary::GetStatistics does, without raising. */
	static void FillStatistics(UMaterialInterface* Material, FLandscapeRenderPermutationInfo& Out)
	{
		if (!FApp::CanEverRender())
		{
			Out.Note = TEXT("No statistics: this editor has no renderer (-nullrhi), so materials are not compiled.");
			return;
		}
		FMaterialResource* Resource = Material ? Material->GetMaterialResource(GMaxRHIShaderPlatform) : nullptr;
		if (!Resource)
		{
			Out.Note = TEXT("No statistics: the material has no resource for this shader platform.");
			return;
		}
		if (!Resource->IsGameThreadShaderMapComplete())
		{
			Resource->SubmitCompileJobs_GameThread(EShaderCompileJobPriority::High);
		}
		Resource->FinishCompilation();

		Out.CompileErrors = Resource->GetCompileErrors();
		if (Out.CompileErrors.Num() > 0 || !Resource->GetGameThreadShaderMap())
		{
			Out.bFallsBackToDefaultMaterial = true;
			Out.Note = Out.CompileErrors.Num() > 0
				? FString::Printf(TEXT("Fails to compile (%d errors): components using it draw the engine default material."), Out.CompileErrors.Num())
				: TEXT("No shader map after compiling: components using it draw the engine default material.");
			return;
		}

		TArray<FMaterialStatsUtils::FShaderInstructionsInfo> InstructionInfos;
		FMaterialStatsUtils::GetRepresentativeInstructionCounts(InstructionInfos, Resource);
		for (const FMaterialStatsUtils::FShaderInstructionsInfo& Info : InstructionInfos)
		{
			const int32 ShaderType = (int32)Info.ShaderType;
			if (ShaderType >= (int32)ERepresentativeShader::FirstFragmentShader && ShaderType <= (int32)ERepresentativeShader::LastFragmentShader)
			{
				Out.NumPixelShaderInstructions = FMath::Max(Out.NumPixelShaderInstructions, Info.InstructionCount);
			}
			else if (ShaderType >= (int32)ERepresentativeShader::FirstVertexShader && ShaderType <= (int32)ERepresentativeShader::LastVertexShader)
			{
				Out.NumVertexShaderInstructions = FMath::Max(Out.NumVertexShaderInstructions, Info.InstructionCount);
			}
		}
		// The material editor's representative shaders are looked up for FLocalVertexFactory, which a landscape
		// permutation's shader map does not hold (every count above reads 0). Read the base pass shaders of the
		// landscape vertex factory instead, the worst one of each stage, as the Stats panel reports a worst case.
		if (const FMaterialShaderMap* ShaderMap = Resource->GetGameThreadShaderMap())
		{
			if (const FMeshMaterialShaderMap* LandscapeShaders = ShaderMap->GetMeshShaderMap(FHashedName(TEXT("FLandscapeVertexFactory"))))
			{
				TMap<FHashedName, TShaderRef<FShader>> Shaders;
				LandscapeShaders->GetShaderList(*ShaderMap, Shaders);
				int32 MaxPixel = 0, MaxVertex = 0;
				for (const TPair<FHashedName, TShaderRef<FShader>>& Entry : Shaders)
				{
					FShaderType* ShaderType = Entry.Value.GetType();
					const FString TypeName = ShaderType ? FString(ShaderType->GetName()) : FString();
					const int32 NumInstructions = ShaderType ? (int32)LandscapeShaders->GetMaxNumInstructionsForShader(*ShaderMap, ShaderType) : 0;
					if (TypeName.StartsWith(TEXT("TBasePassPS")))
					{
						MaxPixel = FMath::Max(MaxPixel, NumInstructions);
					}
					else if (TypeName.StartsWith(TEXT("TBasePassVS")))
					{
						MaxVertex = FMath::Max(MaxVertex, NumInstructions);
					}
				}
				if (MaxPixel > 0 || MaxVertex > 0)
				{
					Out.NumPixelShaderInstructions = MaxPixel;
					Out.NumVertexShaderInstructions = MaxVertex;
				}
			}
		}

		Out.NumSamplers = Resource->GetSamplerUsage();
		uint32 NumVSTextureSamples = 0, NumPSTextureSamples = 0;
		Resource->GetEstimatedNumTextureSamples(NumVSTextureSamples, NumPSTextureSamples);
		Out.NumVertexTextureSamples = (int32)NumVSTextureSamples;
		Out.NumPixelTextureSamples = (int32)NumPSTextureSamples;
		Out.NumVirtualTextureSamples = Resource->GetEstimatedNumVirtualTextureLookups();
		Out.bStatisticsAvailable = true;
	}
}

FLandscapeRenderMaterialsResult ULandscapeService::GetRenderMaterials(
	const FString& LandscapeNameOrLabel,
	bool bIncludeComponents,
	bool bIncludeStatistics)
{
	using namespace LandscapeRenderMaterials;
	FLandscapeRenderMaterialsResult Result;

	ALandscape* Landscape = FindLandscapeByIdentifier(LandscapeNameOrLabel, nullptr, &Result.ErrorMessage);
	if (!Landscape)
	{
		if (Result.ErrorMessage.IsEmpty()) { Result.ErrorMessage = FString::Printf(TEXT("Landscape '%s' not found"), *LandscapeNameOrLabel); }
		return Result;
	}
	ULandscapeInfo* Info = Landscape->GetLandscapeInfo();
	if (!Info)
	{
		Result.ErrorMessage = TEXT("No landscape info");
		return Result;
	}

	UMaterialInterface* DefaultMaterial = UMaterial::GetDefaultMaterial(MD_Surface);
	Result.LandscapeMaterial = PathOf(Landscape->LandscapeMaterial.Get());
	Result.ShaderPlatform = LexToString(GMaxRHIShaderPlatform, false);
	if (!Landscape->LandscapeMaterial)
	{
		Result.Notes.Add(TEXT("The landscape has no LandscapeMaterial: it draws the engine default material (WorldGridMaterial)."));
	}

	// Every component of the landscape, in every loaded proxy, sorted by section base so the order is stable.
	TArray<ULandscapeComponent*> Components;
	Info->XYtoComponentMap.GenerateValueArray(Components);
	Components.RemoveAll([](const ULandscapeComponent* C) { return C == nullptr; });
	Components.Sort([](const ULandscapeComponent& A, const ULandscapeComponent& B)
	{
		const FIntPoint BA = A.GetSectionBase(), BB = B.GetSectionBase();
		return BA.Y != BB.Y ? BA.Y < BB.Y : BA.X < BB.X;
	});
	Result.NumComponents = Components.Num();

	TMap<UMaterialInterface*, int32> PermutationIndex;
	int32 NumNoInstances = 0;
	for (ULandscapeComponent* Component : Components)
	{
		FLandscapeRenderComponentInfo ComponentInfo;
		ComponentInfo.ComponentName = Component->GetName();
		ComponentInfo.ProxyLabel = Component->GetLandscapeProxy() ? Component->GetLandscapeProxy()->GetActorLabel() : FString();
		ComponentInfo.SectionBaseX = Component->GetSectionBase().X;
		ComponentInfo.SectionBaseY = Component->GetSectionBase().Y;
		ComponentInfo.NumMaterialInstances = Component->MaterialInstances.Num();

		UMaterialInterface* Assigned = Component->GetLandscapeMaterial(0);
		ComponentInfo.AssignedMaterial = PathOf(Assigned);

		for (const FWeightmapLayerAllocationInfo& Allocation : Component->GetWeightmapLayerAllocations())
		{
			if (Allocation.LayerInfo)
			{
				ComponentInfo.PaintedLayers.Add(Allocation.LayerInfo->GetLayerName().ToString());
			}
		}
		ComponentInfo.PaintedLayers.Sort();

		// LOD 0 draws MaterialInstances[LODIndexToMaterialIndex[0]], as FLandscapeComponentSceneProxy does.
		const int32 MaterialIndex = Component->LODIndexToMaterialIndex.Num() > 0 ? Component->LODIndexToMaterialIndex[0] : 0;
		UMaterialInterface* Drawn = Component->MaterialInstances.IsValidIndex(MaterialIndex) ? Component->MaterialInstances[MaterialIndex].Get() : nullptr;

		if (!Drawn)
		{
			// The scene proxy then has no available material and adds the default one.
			Drawn = DefaultMaterial;
			ComponentInfo.bFallsBackToDefaultMaterial = true;
			ComponentInfo.Note = TEXT("No generated material instance: draws the engine default material until the instances are rebuilt.");
			++NumNoInstances;
		}
		else if (UMaterialInstance* Instance = Cast<UMaterialInstance>(Drawn); Instance && !Instance->IsChildOf(Instance->GetMaterial()))
		{
			// The scene proxy's own validity check (a MIC whose parent chain is broken, e.g. force-deleted content).
			ComponentInfo.bFallsBackToDefaultMaterial = true;
			ComponentInfo.Note = TEXT("The generated instance has a broken parent chain: draws the engine default material.");
		}

		ComponentInfo.MaterialInstance = PathOf(Component->MaterialInstances.IsValidIndex(MaterialIndex) ? Component->MaterialInstances[MaterialIndex].Get() : nullptr);
		ComponentInfo.BaseMaterial = PathOf(Drawn->GetMaterial());

		const UMaterial* AssignedBase = Assigned ? Assigned->GetMaterial() : nullptr;
		if (!ComponentInfo.bFallsBackToDefaultMaterial && AssignedBase && Drawn->GetMaterial() != AssignedBase)
		{
			ComponentInfo.bStaleInstances = true;
			ComponentInfo.Note = FString::Printf(TEXT("Stale: the generated instances end in %s, but the landscape's material is %s; they were not rebuilt after the change."),
				*PathOf(Drawn->GetMaterial()), *PathOf(AssignedBase));
		}

		UMaterialInterface* Owner = ComponentInfo.bFallsBackToDefaultMaterial ? DefaultMaterial : PermutationOwner(Drawn);
		ComponentInfo.Permutation = PathOf(Owner);

		int32* Existing = PermutationIndex.Find(Owner);
		if (!Existing)
		{
			FLandscapeRenderPermutationInfo& Permutation = Result.Permutations.AddDefaulted_GetRef();
			Permutation.Permutation = PathOf(Owner);
			Permutation.BaseMaterial = PathOf(Owner->GetMaterial());
			Permutation.PaintedLayers = ComponentInfo.PaintedLayers;
			Existing = &PermutationIndex.Add(Owner, Result.Permutations.Num() - 1);
		}
		Result.Permutations[*Existing].ComponentCount++;

		Result.NumComponentsStale += ComponentInfo.bStaleInstances ? 1 : 0;
		Result.NumComponentsFallingBack += ComponentInfo.bFallsBackToDefaultMaterial ? 1 : 0;
		if (bIncludeComponents)
		{
			Result.Components.Add(MoveTemp(ComponentInfo));
		}
	}

	// Statistics and compile errors, once per distinct permutation.
	for (TPair<UMaterialInterface*, int32>& Pair : PermutationIndex)
	{
		FLandscapeRenderPermutationInfo& Permutation = Result.Permutations[Pair.Value];
		if (Pair.Key == DefaultMaterial)
		{
			Permutation.bFallsBackToDefaultMaterial = true;
			Permutation.Note = TEXT("The engine default material.");
			continue;
		}
		if (bIncludeStatistics)
		{
			FillStatistics(Pair.Key, Permutation);
		}
		if (Permutation.bFallsBackToDefaultMaterial)
		{
			Result.NumComponentsFallingBack += Permutation.ComponentCount;
			Result.Notes.Add(FString::Printf(TEXT("%d component(s) draw the default material: %s %s"),
				Permutation.ComponentCount, *Permutation.Permutation, *Permutation.Note));
			for (FLandscapeRenderComponentInfo& ComponentInfo : Result.Components)
			{
				if (ComponentInfo.Permutation == Permutation.Permutation)
				{
					ComponentInfo.bFallsBackToDefaultMaterial = true;
					ComponentInfo.Note = Permutation.Note;
				}
			}
		}
	}

	if (NumNoInstances > 0)
	{
		Result.Notes.Add(FString::Printf(TEXT("%d component(s) have no generated material instance and draw the default material."), NumNoInstances));
	}
	if (Result.NumComponentsStale > 0)
	{
		Result.Notes.Add(FString::Printf(TEXT("%d component(s) still draw instances of another material than the landscape's: set the material "
			"through PostEditChangeProperty (ObjectToolset.SetProperties, or Landscape.editor_set_landscape_material) to rebuild them."), Result.NumComponentsStale));
	}

	Result.bSuccess = true;
	return Result;
}

FString ULandscapeService::GetLandscapeProperty(
	const FString& LandscapeNameOrLabel,
	const FString& PropertyName)
{
	ALandscape* Landscape = FindLandscapeByIdentifier(LandscapeNameOrLabel);
	if (!Landscape)
	{
		UE_LOG(LogTemp, Warning, TEXT("ULandscapeService::GetLandscapeProperty: Landscape identifier '%s' could not be resolved"), *LandscapeNameOrLabel);
		return FString();
	}

	// Handle common transform properties via getter methods (these live on USceneComponent, not AActor)
	if (PropertyName.Equals(TEXT("RelativeScale3D"), ESearchCase::IgnoreCase) ||
		PropertyName.Equals(TEXT("Scale"), ESearchCase::IgnoreCase) ||
		PropertyName.Equals(TEXT("ActorScale3D"), ESearchCase::IgnoreCase))
	{
		FVector Scale = Landscape->GetActorScale3D();
		return FString::Printf(TEXT("X=%f Y=%f Z=%f"), Scale.X, Scale.Y, Scale.Z);
	}
	if (PropertyName.Equals(TEXT("RelativeLocation"), ESearchCase::IgnoreCase) ||
		PropertyName.Equals(TEXT("Location"), ESearchCase::IgnoreCase) ||
		PropertyName.Equals(TEXT("ActorLocation"), ESearchCase::IgnoreCase))
	{
		FVector Loc = Landscape->GetActorLocation();
		return FString::Printf(TEXT("X=%f Y=%f Z=%f"), Loc.X, Loc.Y, Loc.Z);
	}
	if (PropertyName.Equals(TEXT("RelativeRotation"), ESearchCase::IgnoreCase) ||
		PropertyName.Equals(TEXT("Rotation"), ESearchCase::IgnoreCase) ||
		PropertyName.Equals(TEXT("ActorRotation"), ESearchCase::IgnoreCase))
	{
		FRotator Rot = Landscape->GetActorRotation();
		return FString::Printf(TEXT("Pitch=%f Yaw=%f Roll=%f"), Rot.Pitch, Rot.Yaw, Rot.Roll);
	}

	// Search on the actor class
	FProperty* Property = Landscape->GetClass()->FindPropertyByName(FName(*PropertyName));
	UObject* Container = Landscape;

	// If not found on actor, also check the root component
	if (!Property && Landscape->GetRootComponent())
	{
		Property = Landscape->GetRootComponent()->GetClass()->FindPropertyByName(FName(*PropertyName));
		if (Property)
		{
			Container = Landscape->GetRootComponent();
		}
	}

	if (!Property)
	{
		UE_LOG(LogTemp, Warning, TEXT("ULandscapeService::GetLandscapeProperty: Property '%s' not found"), *PropertyName);
		return FString();
	}

	FString Value;
	Property->ExportTextItem_Direct(Value, Property->ContainerPtrToValuePtr<void>(Container), nullptr, Cast<UObject>(Container), PPF_None);
	return Value;
}

// =================================================================
// Collision
// =================================================================

bool ULandscapeService::SetLandscapeCollision(
	const FString& LandscapeNameOrLabel,
	bool bEnableCollision)
{
	ALandscape* Landscape = FindLandscapeByIdentifier(LandscapeNameOrLabel);
	if (!Landscape)
	{
		UE_LOG(LogTemp, Warning, TEXT("ULandscapeService::SetLandscapeCollision: Landscape identifier '%s' could not be resolved"), *LandscapeNameOrLabel);
		return false;
	}

	FScopedTransaction Transaction(NSLOCTEXT("LandscapeService", "SetCollision", "Set Landscape Collision"));
	Landscape->Modify();

	Landscape->SetActorEnableCollision(bEnableCollision);
	Landscape->PostEditChange();

	UE_LOG(LogTemp, Log, TEXT("ULandscapeService::SetLandscapeCollision: Set collision %s on '%s'"),
		bEnableCollision ? TEXT("enabled") : TEXT("disabled"), *LandscapeNameOrLabel);
	return true;
}

// =================================================================
// Existence Checks
// =================================================================

bool ULandscapeService::LandscapeExists(const FString& LandscapeNameOrLabel)
{
	bool bUnavailable = false;
	ALandscape* Landscape = FindLandscapeByIdentifier(LandscapeNameOrLabel, &bUnavailable);
	return Landscape != nullptr || bUnavailable;
}

bool ULandscapeService::LayerExists(
	const FString& LandscapeNameOrLabel,
	const FString& LayerName)
{
	ALandscape* Landscape = FindLandscapeByIdentifier(LandscapeNameOrLabel);
	if (!Landscape)
	{
		return false;
	}

	ULandscapeInfo* Info = Landscape->GetLandscapeInfo();
	if (!Info)
	{
		return false;
	}

	for (const FLandscapeInfoLayerSettings& LayerSettings : Info->Layers)
	{
		if (LayerSettings.GetLayerName().ToString().Equals(LayerName, ESearchCase::IgnoreCase))
		{
			return true;
		}
	}

	return false;
}

// =================================================================
// Internal Helpers (file-local)
// =================================================================

/** Find the ULandscapeLayerInfoObject for the given layer name, or nullptr */
static ULandscapeLayerInfoObject* FindLayerInfoByName(ULandscapeInfo* Info, const FString& LayerName)
{
	if (!Info)
	{
		return nullptr;
	}
	for (const FLandscapeInfoLayerSettings& LayerSettings : Info->Layers)
	{
		if (LayerSettings.LayerInfoObj &&
			LayerSettings.LayerInfoObj->GetLayerName().ToString().Equals(LayerName, ESearchCase::IgnoreCase))
		{
			return LayerSettings.LayerInfoObj;
		}
	}
	return nullptr;
}

/** Bilinear sample from a flat float array */
static float BilinearSampleFloat(const TArray<float>& Data, int32 Width, int32 Height, float U, float V)
{
	float X = U * static_cast<float>(Width - 1);
	float Y = V * static_cast<float>(Height - 1);
	int32 X0 = FMath::FloorToInt(X);
	int32 Y0 = FMath::FloorToInt(Y);
	int32 X1 = FMath::Min(X0 + 1, Width - 1);
	int32 Y1 = FMath::Min(Y0 + 1, Height - 1);
	float Fx = X - static_cast<float>(X0);
	float Fy = Y - static_cast<float>(Y0);

	float TL = Data[Y0 * Width + X0];
	float TR = Data[Y0 * Width + X1];
	float BL = Data[Y1 * Width + X0];
	float BR = Data[Y1 * Width + X1];
	return FMath::Lerp(FMath::Lerp(TL, TR, Fx), FMath::Lerp(BL, BR, Fx), Fy);
}

/** Get or create the ULandscapeSplinesComponent on a landscape */
static ULandscapeSplinesComponent* GetOrCreateSplinesComponent(ALandscape* Landscape)
{
	if (!Landscape)
	{
		return nullptr;
	}

	ULandscapeSplinesComponent* SplinesComp = Landscape->GetSplinesComponent();
	if (!SplinesComp)
	{
		Landscape->Modify();
		Landscape->CreateSplineComponent();
		SplinesComp = Landscape->GetSplinesComponent();
	}

	return SplinesComp;
}

// =================================================================
// Batch Painting Operations
// =================================================================

bool ULandscapeService::PaintLayerInRegion(
	const FString& LandscapeNameOrLabel,
	const FString& LayerName,
	int32 StartX, int32 StartY,
	int32 SizeX, int32 SizeY,
	float Strength)
{
	ALandscape* Landscape = FindLandscapeByIdentifier(LandscapeNameOrLabel);
	if (!Landscape)
	{
		UE_LOG(LogTemp, Warning, TEXT("ULandscapeService::PaintLayerInRegion: Landscape identifier '%s' could not be resolved"), *LandscapeNameOrLabel);
		return false;
	}

	if (SizeX <= 0 || SizeY <= 0)
	{
		UE_LOG(LogTemp, Error, TEXT("ULandscapeService::PaintLayerInRegion: Invalid region size %dx%d"), SizeX, SizeY);
		return false;
	}

	ULandscapeInfo* Info = Landscape->GetLandscapeInfo();
	if (!Info)
	{
		return false;
	}

	ULandscapeLayerInfoObject* TargetLayer = FindLayerInfoByName(Info, LayerName);
	if (!TargetLayer)
	{
		UE_LOG(LogTemp, Error, TEXT("ULandscapeService::PaintLayerInRegion: Layer '%s' not found"), *LayerName);
		return false;
	}

	int32 EndX = StartX + SizeX - 1;
	int32 EndY = StartY + SizeY - 1;

	FScopedTransaction Transaction(NSLOCTEXT("LandscapeService", "PaintLayerInRegion", "Paint Layer In Region"));

	FGuid LayerGuid = ResolveEditLayerGuid(Landscape);
	FScopedSetLandscapeEditingLayer EditLayerScope(Landscape, LayerGuid);

	// Scope the TAlphamapAccessor so its destructor releases the texture write
	// lock before ForceLayersFullUpdate() triggers texture compression.
	{
		TAlphamapAccessor<false> AlphaAccessor(Info, TargetLayer);

		// Build flat array at the requested strength
		uint8 WeightVal = static_cast<uint8>(FMath::Clamp(FMath::RoundToInt(Strength * 255.0f), 0, 255));
		TArray<uint8> WeightData;
		WeightData.Init(WeightVal, SizeX * SizeY);

		AlphaAccessor.SetData(StartX, StartY, EndX, EndY, WeightData.GetData(), ELandscapeLayerPaintingRestriction::None);
		AlphaAccessor.Flush();
	} // ~TAlphamapAccessor: releases texture write lock

	Info->ForceLayersFullUpdate();

	UE_LOG(LogTemp, Log, TEXT("ULandscapeService::PaintLayerInRegion: Painted '%s' in region (%d,%d)-(%d,%d) strength=%.2f"),
		*LayerName, StartX, StartY, EndX, EndY, Strength);
	return true;
}

bool ULandscapeService::PaintLayerInWorldRect(
	const FString& LandscapeNameOrLabel,
	const FString& LayerName,
	float WorldMinX, float WorldMinY,
	float WorldMaxX, float WorldMaxY,
	float Strength)
{
	ALandscape* Landscape = FindLandscapeByIdentifier(LandscapeNameOrLabel);
	if (!Landscape)
	{
		UE_LOG(LogTemp, Warning, TEXT("ULandscapeService::PaintLayerInWorldRect: Landscape identifier '%s' could not be resolved"), *LandscapeNameOrLabel);
		return false;
	}

	FVector LandscapeLocation = Landscape->GetActorLocation();
	FVector LandscapeScale = Landscape->GetActorScale3D();

	int32 StartX = FMath::FloorToInt((WorldMinX - LandscapeLocation.X) / LandscapeScale.X);
	int32 StartY = FMath::FloorToInt((WorldMinY - LandscapeLocation.Y) / LandscapeScale.Y);
	int32 EndX   = FMath::CeilToInt((WorldMaxX - LandscapeLocation.X) / LandscapeScale.X);
	int32 EndY   = FMath::CeilToInt((WorldMaxY - LandscapeLocation.Y) / LandscapeScale.Y);

	// Clamp to landscape extent
	ULandscapeInfo* Info = Landscape->GetLandscapeInfo();
	if (Info)
	{
		int32 LandMinX, LandMinY, LandMaxX, LandMaxY;
		if (Info->GetLandscapeExtent(LandMinX, LandMinY, LandMaxX, LandMaxY))
		{
			StartX = FMath::Max(StartX, LandMinX);
			StartY = FMath::Max(StartY, LandMinY);
			EndX   = FMath::Min(EndX,   LandMaxX);
			EndY   = FMath::Min(EndY,   LandMaxY);
		}
	}

	int32 SizeX = EndX - StartX + 1;
	int32 SizeY = EndY - StartY + 1;

	if (SizeX <= 0 || SizeY <= 0)
	{
		UE_LOG(LogTemp, Warning, TEXT("ULandscapeService::PaintLayerInWorldRect: World rect is outside landscape bounds"));
		return false;
	}

	return PaintLayerInRegion(LandscapeNameOrLabel, LayerName, StartX, StartY, SizeX, SizeY, Strength);
}

// =================================================================
// Weight Map Import / Export
// =================================================================

TArray<float> ULandscapeService::GetWeightsInRegion(
	const FString& LandscapeNameOrLabel,
	const FString& LayerName,
	int32 StartX, int32 StartY,
	int32 SizeX, int32 SizeY)
{
	TArray<float> Result;

	ALandscape* Landscape = FindLandscapeByIdentifier(LandscapeNameOrLabel);
	if (!Landscape)
	{
		UE_LOG(LogTemp, Warning, TEXT("ULandscapeService::GetWeightsInRegion: Landscape identifier '%s' could not be resolved"), *LandscapeNameOrLabel);
		return Result;
	}

	if (SizeX <= 0 || SizeY <= 0)
	{
		UE_LOG(LogTemp, Error, TEXT("ULandscapeService::GetWeightsInRegion: Invalid region size %dx%d"), SizeX, SizeY);
		return Result;
	}

	ULandscapeInfo* Info = Landscape->GetLandscapeInfo();
	if (!Info)
	{
		return Result;
	}

	int32 EndX = StartX + SizeX - 1;
	int32 EndY = StartY + SizeY - 1;
	// Before the layer lookup: a layer used only on unloaded proxies would otherwise read as "not found".
	if (RefuseLandscapeRead(TEXT("GetWeightsInRegion"),
		UnloadedLandscapeReadError(Landscape, LandscapeNameOrLabel, StartX, StartY, EndX, EndY)))
	{
		return Result;
	}

	ULandscapeLayerInfoObject* TargetLayer = FindLayerInfoByName(Info, LayerName);
	if (!TargetLayer)
	{
		UE_LOG(LogTemp, Error, TEXT("ULandscapeService::GetWeightsInRegion: Layer '%s' not found"), *LayerName);
		return Result;
	}

	TArray<uint8> WeightData;
	WeightData.SetNumZeroed(SizeX * SizeY);

	// Read from the edit layer (matching SetWeightsInRegion's write path) so that
	// weight changes are visible immediately without waiting for deferred layer resolution.
	FGuid LayerGuid = ResolveEditLayerGuid(Landscape);
	FScopedSetLandscapeEditingLayer EditLayerScope(Landscape, LayerGuid);

	{
		FLandscapeReadOnlyAccess Read(Info);
		Read.Edit.GetWeightData(TargetLayer, StartX, StartY, EndX, EndY, WeightData.GetData(), 0);
	}

	Result.SetNumUninitialized(SizeX * SizeY);
	for (int32 i = 0; i < WeightData.Num(); i++)
	{
		Result[i] = WeightData[i] / 255.0f;
	}

	return Result;
}

bool ULandscapeService::SetWeightsInRegion(
	const FString& LandscapeNameOrLabel,
	const FString& LayerName,
	int32 StartX, int32 StartY,
	int32 SizeX, int32 SizeY,
	const TArray<float>& Weights)
{
	ALandscape* Landscape = FindLandscapeByIdentifier(LandscapeNameOrLabel);
	if (!Landscape)
	{
		UE_LOG(LogTemp, Warning, TEXT("ULandscapeService::SetWeightsInRegion: Landscape identifier '%s' could not be resolved"), *LandscapeNameOrLabel);
		return false;
	}

	if (Weights.Num() != SizeX * SizeY)
	{
		UE_LOG(LogTemp, Error, TEXT("ULandscapeService::SetWeightsInRegion: Array size %d doesn't match %dx%d=%d"),
			Weights.Num(), SizeX, SizeY, SizeX * SizeY);
		return false;
	}

	ULandscapeInfo* Info = Landscape->GetLandscapeInfo();
	if (!Info)
	{
		return false;
	}

	ULandscapeLayerInfoObject* TargetLayer = FindLayerInfoByName(Info, LayerName);
	if (!TargetLayer)
	{
		UE_LOG(LogTemp, Error, TEXT("ULandscapeService::SetWeightsInRegion: Layer '%s' not found"), *LayerName);
		return false;
	}

	int32 EndX = StartX + SizeX - 1;
	int32 EndY = StartY + SizeY - 1;

	FScopedTransaction Transaction(NSLOCTEXT("LandscapeService", "SetWeightsInRegion", "Set Weights In Region"));

	FGuid LayerGuid = ResolveEditLayerGuid(Landscape);
	FScopedSetLandscapeEditingLayer EditLayerScope(Landscape, LayerGuid);

	// Scope the TAlphamapAccessor so its destructor releases the texture write
	// lock before ForceLayersFullUpdate() triggers texture compression.
	{
		TAlphamapAccessor<false> AlphaAccessor(Info, TargetLayer);

		TArray<uint8> WeightData;
		WeightData.SetNumUninitialized(SizeX * SizeY);
		for (int32 i = 0; i < Weights.Num(); i++)
		{
			WeightData[i] = static_cast<uint8>(FMath::Clamp(FMath::RoundToInt(Weights[i] * 255.0f), 0, 255));
		}

		AlphaAccessor.SetData(StartX, StartY, EndX, EndY, WeightData.GetData(), ELandscapeLayerPaintingRestriction::None);
		AlphaAccessor.Flush();
	} // ~TAlphamapAccessor: releases texture write lock

	Info->ForceLayersFullUpdate();

	UE_LOG(LogTemp, Log, TEXT("ULandscapeService::SetWeightsInRegion: Set %d weights in region (%d,%d)-(%d,%d)"),
		Weights.Num(), StartX, StartY, EndX, EndY);
	return true;
}

FWeightMapExportResult ULandscapeService::ExportWeightMap(
	const FString& LandscapeNameOrLabel,
	const FString& LayerName,
	const FString& OutputFilePath)
{
	FWeightMapExportResult ExportResult;

	ALandscape* Landscape = FindLandscapeByIdentifier(LandscapeNameOrLabel, nullptr, &ExportResult.ErrorMessage);
	if (!Landscape)
	{
		if (ExportResult.ErrorMessage.IsEmpty()) { ExportResult.ErrorMessage = FString::Printf(TEXT("Landscape '%s' not found"), *LandscapeNameOrLabel); }
		UE_LOG(LogTemp, Warning, TEXT("ULandscapeService::ExportWeightMap: %s"), *ExportResult.ErrorMessage);
		return ExportResult;
	}

	ULandscapeInfo* Info = Landscape->GetLandscapeInfo();
	if (!Info)
	{
		ExportResult.ErrorMessage = TEXT("No landscape info");
		return ExportResult;
	}

	ExportResult.ErrorMessage = PartiallyLoadedLandscapeError(Landscape, LandscapeNameOrLabel);
	if (!ExportResult.ErrorMessage.IsEmpty())
	{
		UE_LOG(LogTemp, Error, TEXT("ULandscapeService::ExportWeightMap: %s"), *ExportResult.ErrorMessage);
		return ExportResult;
	}

	ULandscapeLayerInfoObject* TargetLayer = FindLayerInfoByName(Info, LayerName);
	if (!TargetLayer)
	{
		ExportResult.ErrorMessage = FString::Printf(TEXT("Layer '%s' not found"), *LayerName);
		UE_LOG(LogTemp, Error, TEXT("ULandscapeService::ExportWeightMap: %s"), *ExportResult.ErrorMessage);
		return ExportResult;
	}

	int32 MinX, MinY, MaxX, MaxY;
	if (!Info->GetLandscapeExtent(MinX, MinY, MaxX, MaxY))
	{
		ExportResult.ErrorMessage = TEXT("Failed to get landscape extent");
		return ExportResult;
	}

	int32 SizeX = MaxX - MinX + 1;
	int32 SizeY = MaxY - MinY + 1;

	TArray<uint8> WeightData;
	WeightData.SetNumZeroed(SizeX * SizeY);

	{
		FLandscapeReadOnlyAccess Read(Info);
		Read.Edit.GetWeightData(TargetLayer, MinX, MinY, MaxX, MaxY, WeightData.GetData(), 0);
	}

	// Write as 8-bit grayscale PNG using IImageWrapper
	IImageWrapperModule& ImageWrapperModule = FModuleManager::LoadModuleChecked<IImageWrapperModule>(FName("ImageWrapper"));
	TSharedPtr<IImageWrapper> ImageWrapper = ImageWrapperModule.CreateImageWrapper(EImageFormat::PNG);
	if (!ImageWrapper.IsValid())
	{
		ExportResult.ErrorMessage = TEXT("Failed to create PNG image wrapper");
		return ExportResult;
	}

	ImageWrapper->SetRaw(WeightData.GetData(), WeightData.Num(), SizeX, SizeY, ERGBFormat::Gray, 8);

	const TArray<uint8, FDefaultAllocator64>& CompressedData64 = ImageWrapper->GetCompressed(0);
	TArray<uint8> CompressedData;
	CompressedData.Append(CompressedData64.GetData(), (int32)CompressedData64.Num());
	if (!FFileHelper::SaveArrayToFile(CompressedData, *OutputFilePath))
	{
		ExportResult.ErrorMessage = FString::Printf(TEXT("Failed to write file '%s'"), *OutputFilePath);
		UE_LOG(LogTemp, Error, TEXT("ULandscapeService::ExportWeightMap: %s"), *ExportResult.ErrorMessage);
		return ExportResult;
	}

	ExportResult.bSuccess = true;
	ExportResult.FilePath = OutputFilePath;
	ExportResult.Width = SizeX;
	ExportResult.Height = SizeY;

	UE_LOG(LogTemp, Log, TEXT("ULandscapeService::ExportWeightMap: Exported layer '%s' to '%s' (%dx%d)"),
		*LayerName, *OutputFilePath, SizeX, SizeY);
	return ExportResult;
}

FWeightMapImportResult ULandscapeService::ImportWeightMap(
	const FString& LandscapeNameOrLabel,
	const FString& LayerName,
	const FString& FilePath)
{
	FWeightMapImportResult ImportResult;

	ALandscape* Landscape = FindLandscapeByIdentifier(LandscapeNameOrLabel, nullptr, &ImportResult.ErrorMessage);
	if (!Landscape)
	{
		if (ImportResult.ErrorMessage.IsEmpty()) { ImportResult.ErrorMessage = FString::Printf(TEXT("Landscape '%s' not found"), *LandscapeNameOrLabel); }
		UE_LOG(LogTemp, Warning, TEXT("ULandscapeService::ImportWeightMap: %s"), *ImportResult.ErrorMessage);
		return ImportResult;
	}

	ULandscapeInfo* Info = Landscape->GetLandscapeInfo();
	if (!Info)
	{
		ImportResult.ErrorMessage = TEXT("No landscape info");
		return ImportResult;
	}

	ImportResult.ErrorMessage = PartiallyLoadedLandscapeError(Landscape, LandscapeNameOrLabel);
	if (!ImportResult.ErrorMessage.IsEmpty())
	{
		UE_LOG(LogTemp, Error, TEXT("ULandscapeService::ImportWeightMap: %s"), *ImportResult.ErrorMessage);
		return ImportResult;
	}

	ULandscapeLayerInfoObject* TargetLayer = FindLayerInfoByName(Info, LayerName);
	if (!TargetLayer)
	{
		ImportResult.ErrorMessage = FString::Printf(TEXT("Layer '%s' not found"), *LayerName);
		UE_LOG(LogTemp, Error, TEXT("ULandscapeService::ImportWeightMap: %s"), *ImportResult.ErrorMessage);
		return ImportResult;
	}

	int32 MinX, MinY, MaxX, MaxY;
	if (!Info->GetLandscapeExtent(MinX, MinY, MaxX, MaxY))
	{
		ImportResult.ErrorMessage = TEXT("Failed to get landscape extent");
		return ImportResult;
	}

	int32 SizeX = MaxX - MinX + 1;
	int32 SizeY = MaxY - MinY + 1;

	// Load file
	TArray<uint8> FileData;
	if (!FFileHelper::LoadFileToArray(FileData, *FilePath))
	{
		ImportResult.ErrorMessage = FString::Printf(TEXT("Failed to load file '%s'"), *FilePath);
		UE_LOG(LogTemp, Error, TEXT("ULandscapeService::ImportWeightMap: %s"), *ImportResult.ErrorMessage);
		return ImportResult;
	}

	// Decode PNG
	IImageWrapperModule& ImageWrapperModule = FModuleManager::LoadModuleChecked<IImageWrapperModule>(FName("ImageWrapper"));
	TSharedPtr<IImageWrapper> ImageWrapper = ImageWrapperModule.CreateImageWrapper(EImageFormat::PNG);
	if (!ImageWrapper.IsValid() || !ImageWrapper->SetCompressed(FileData.GetData(), FileData.Num()))
	{
		ImportResult.ErrorMessage = TEXT("Failed to decode PNG file");
		return ImportResult;
	}

	int32 ImgWidth  = ImageWrapper->GetWidth();
	int32 ImgHeight = ImageWrapper->GetHeight();
	if (ImgWidth != SizeX || ImgHeight != SizeY)
	{
		ImportResult.ErrorMessage = FString::Printf(TEXT("Image size %dx%d does not match landscape size %dx%d"),
			ImgWidth, ImgHeight, SizeX, SizeY);
		UE_LOG(LogTemp, Error, TEXT("ULandscapeService::ImportWeightMap: %s"), *ImportResult.ErrorMessage);
		return ImportResult;
	}

	TArray<uint8> RawData;
	if (!ImageWrapper->GetRaw(ERGBFormat::Gray, 8, RawData))
	{
		ImportResult.ErrorMessage = TEXT("Failed to extract raw pixels from PNG");
		return ImportResult;
	}

	FScopedTransaction Transaction(NSLOCTEXT("LandscapeService", "ImportWeightMap", "Import Weight Map"));

	FGuid LayerGuid = ResolveEditLayerGuid(Landscape);
	FScopedSetLandscapeEditingLayer EditLayerScope(Landscape, LayerGuid);

	// Scope the TAlphamapAccessor so its destructor releases the texture write
	// lock before ForceLayersFullUpdate() triggers texture compression.
	{
		TAlphamapAccessor<false> AlphaAccessor(Info, TargetLayer);
		AlphaAccessor.SetData(MinX, MinY, MaxX, MaxY, RawData.GetData(), ELandscapeLayerPaintingRestriction::None);
		AlphaAccessor.Flush();
	} // ~TAlphamapAccessor: releases texture write lock

	Info->ForceLayersFullUpdate();

	ImportResult.bSuccess = true;
	ImportResult.VerticesModified = SizeX * SizeY;

	UE_LOG(LogTemp, Log, TEXT("ULandscapeService::ImportWeightMap: Imported '%s' from '%s' (%dx%d = %d vertices)"),
		*LayerName, *FilePath, SizeX, SizeY, ImportResult.VerticesModified);
	return ImportResult;
}

// =================================================================
// Landscape Holes (Visibility Mask)
// =================================================================

bool ULandscapeService::SetHoleAtLocation(
	const FString& LandscapeNameOrLabel,
	float WorldX, float WorldY,
	float BrushRadius,
	bool bCreateHole)
{
	ALandscape* Landscape = FindLandscapeByIdentifier(LandscapeNameOrLabel);
	if (!Landscape)
	{
		UE_LOG(LogTemp, Warning, TEXT("ULandscapeService::SetHoleAtLocation: Landscape identifier '%s' could not be resolved"), *LandscapeNameOrLabel);
		return false;
	}

	ULandscapeInfo* Info = Landscape->GetLandscapeInfo();
	if (!Info)
	{
		return false;
	}

	ULandscapeLayerInfoObject* VisLayer = ALandscapeProxy::VisibilityLayer;
	if (!VisLayer)
	{
		UE_LOG(LogTemp, Error, TEXT("ULandscapeService::SetHoleAtLocation: VisibilityLayer not initialized"));
		return false;
	}

	FVector LandscapeLocation = Landscape->GetActorLocation();
	FVector LandscapeScale    = Landscape->GetActorScale3D();

	float LocalX      = (WorldX - LandscapeLocation.X) / LandscapeScale.X;
	float LocalY      = (WorldY - LandscapeLocation.Y) / LandscapeScale.Y;
	float LocalRadius = BrushRadius / LandscapeScale.X;

	int32 MinX = FMath::FloorToInt(LocalX - LocalRadius);
	int32 MinY = FMath::FloorToInt(LocalY - LocalRadius);
	int32 MaxX = FMath::CeilToInt(LocalX + LocalRadius);
	int32 MaxY = FMath::CeilToInt(LocalY + LocalRadius);

	int32 LandMinX, LandMinY, LandMaxX, LandMaxY;
	if (!Info->GetLandscapeExtent(LandMinX, LandMinY, LandMaxX, LandMaxY))
	{
		return false;
	}

	MinX = FMath::Max(MinX, LandMinX);
	MinY = FMath::Max(MinY, LandMinY);
	MaxX = FMath::Min(MaxX, LandMaxX);
	MaxY = FMath::Min(MaxY, LandMaxY);

	if (MinX > MaxX || MinY > MaxY)
	{
		return false;
	}

	int32 SizeX = MaxX - MinX + 1;
	int32 SizeY = MaxY - MinY + 1;

	FScopedTransaction Transaction(NSLOCTEXT("LandscapeService", "SetHoleAtLocation", "Set Landscape Hole"));

	FGuid LayerGuid = ResolveEditLayerGuid(Landscape);
	FScopedSetLandscapeEditingLayer EditLayerScope(Landscape, LayerGuid);

	bool bWritePersisted = false;

	// Scope the TAlphamapAccessor so its destructor releases the texture write
	// lock before ForceLayersFullUpdate() triggers texture compression.
	{
		TAlphamapAccessor<false> AlphaAccessor(Info, VisLayer);

		TArray<uint8> WeightData;
		WeightData.SetNumZeroed(SizeX * SizeY);
		AlphaAccessor.GetData(MinX, MinY, MaxX, MaxY, WeightData.GetData());

		uint8 HoleWeight = bCreateHole ? 255 : 0;

		for (int32 Y = 0; Y < SizeY; Y++)
		{
			for (int32 X = 0; X < SizeX; X++)
			{
				float VertX    = static_cast<float>(MinX + X);
				float VertY    = static_cast<float>(MinY + Y);
				float Distance = FMath::Sqrt(FMath::Square(VertX - LocalX) + FMath::Square(VertY - LocalY));
				if (Distance <= LocalRadius)
				{
					WeightData[Y * SizeX + X] = HoleWeight;
				}
			}
		}

		AlphaAccessor.SetData(MinX, MinY, MaxX, MaxY, WeightData.GetData(), ELandscapeLayerPaintingRestriction::None);
		AlphaAccessor.Flush();

		// Verify the visibility paint actually persisted by reading the center vertex back
		// in the same edit-layer scope. If a hole we just wrote (255) reads back as 0, the
		// VisibilityLayer is not a paintable target on this landscape — i.e. its material has
		// no Landscape Visibility Mask, so holes are unsupported. Report a clear failure
		// instead of the old silent false-positive that made get_hole "always False". (#456)
		if (bCreateHole)
		{
			const int32 CX = FMath::Clamp(FMath::RoundToInt(LocalX), MinX, MaxX);
			const int32 CY = FMath::Clamp(FMath::RoundToInt(LocalY), MinY, MaxY);
			uint8 BackVal = 0;
			AlphaAccessor.GetDataFast(CX, CY, CX, CY, &BackVal);
			bWritePersisted = (BackVal > 128);
		}
		else
		{
			bWritePersisted = true; // filling/clearing a hole is always valid
		}
	} // ~TAlphamapAccessor: releases texture write lock

	if (!bWritePersisted)
	{
		UE_LOG(LogTemp, Warning,
			TEXT("ULandscapeService::SetHoleAtLocation: '%s' — visibility paint did not persist. ")
			TEXT("The landscape material has no Landscape Visibility Mask node, so holes are not ")
			TEXT("supported on this landscape. Assign a hole-capable material first."),
			*LandscapeNameOrLabel);
		return false;
	}

	Info->ForceLayersFullUpdate();

	UE_LOG(LogTemp, Log, TEXT("ULandscapeService::SetHoleAtLocation: %s hole at (%.0f, %.0f) r=%.0f"),
		bCreateHole ? TEXT("Created") : TEXT("Filled"), WorldX, WorldY, BrushRadius);
	return true;
}

bool ULandscapeService::SetHoleInRegion(
	const FString& LandscapeNameOrLabel,
	int32 StartX, int32 StartY,
	int32 SizeX, int32 SizeY,
	bool bCreateHole)
{
	ALandscape* Landscape = FindLandscapeByIdentifier(LandscapeNameOrLabel);
	if (!Landscape)
	{
		UE_LOG(LogTemp, Warning, TEXT("ULandscapeService::SetHoleInRegion: Landscape identifier '%s' could not be resolved"), *LandscapeNameOrLabel);
		return false;
	}

	if (SizeX <= 0 || SizeY <= 0)
	{
		UE_LOG(LogTemp, Error, TEXT("ULandscapeService::SetHoleInRegion: Invalid region size %dx%d"), SizeX, SizeY);
		return false;
	}

	ULandscapeInfo* Info = Landscape->GetLandscapeInfo();
	if (!Info)
	{
		return false;
	}

	ULandscapeLayerInfoObject* VisLayer = ALandscapeProxy::VisibilityLayer;
	if (!VisLayer)
	{
		UE_LOG(LogTemp, Error, TEXT("ULandscapeService::SetHoleInRegion: VisibilityLayer not initialized"));
		return false;
	}

	int32 EndX = StartX + SizeX - 1;
	int32 EndY = StartY + SizeY - 1;

	FScopedTransaction Transaction(NSLOCTEXT("LandscapeService", "SetHoleInRegion", "Set Landscape Hole In Region"));

	FGuid LayerGuid = ResolveEditLayerGuid(Landscape);
	FScopedSetLandscapeEditingLayer EditLayerScope(Landscape, LayerGuid);

	// Scope the TAlphamapAccessor so its destructor releases the texture write
	// lock before ForceLayersFullUpdate() triggers texture compression.
	{
		TAlphamapAccessor<false> AlphaAccessor(Info, VisLayer);

		uint8 HoleWeight = bCreateHole ? 255 : 0;
		TArray<uint8> WeightData;
		WeightData.Init(HoleWeight, SizeX * SizeY);

		AlphaAccessor.SetData(StartX, StartY, EndX, EndY, WeightData.GetData(), ELandscapeLayerPaintingRestriction::None);
		AlphaAccessor.Flush();
	} // ~TAlphamapAccessor: releases texture write lock

	Info->ForceLayersFullUpdate();

	UE_LOG(LogTemp, Log, TEXT("ULandscapeService::SetHoleInRegion: %s hole in region (%d,%d)-(%d,%d)"),
		bCreateHole ? TEXT("Created") : TEXT("Filled"), StartX, StartY, EndX, EndY);
	return true;
}

bool ULandscapeService::GetHoleAtLocation(
	const FString& LandscapeNameOrLabel,
	float WorldX, float WorldY)
{
	ALandscape* Landscape = FindLandscapeByIdentifier(LandscapeNameOrLabel);
	if (!Landscape)
	{
		UE_LOG(LogTemp, Warning, TEXT("ULandscapeService::GetHoleAtLocation: Landscape identifier '%s' could not be resolved"), *LandscapeNameOrLabel);
		return false;
	}

	ULandscapeInfo* Info = Landscape->GetLandscapeInfo();
	if (!Info)
	{
		return false;
	}

	ULandscapeLayerInfoObject* VisLayer = ALandscapeProxy::VisibilityLayer;
	if (!VisLayer)
	{
		return false;
	}

	FVector LandscapeLocation = Landscape->GetActorLocation();
	FVector LandscapeScale    = Landscape->GetActorScale3D();

	int32 LocalX = FMath::RoundToInt((WorldX - LandscapeLocation.X) / LandscapeScale.X);
	int32 LocalY = FMath::RoundToInt((WorldY - LandscapeLocation.Y) / LandscapeScale.Y);
	if (RefuseLandscapeRead(TEXT("GetHoleAtLocation"),
		UnloadedLandscapeReadError(Landscape, LandscapeNameOrLabel, LocalX, LocalY, LocalX, LocalY)))
	{
		return false;
	}

	// Read the raw (NOT total-normalized, matching SetHoleAtLocation's write) visibility
	// weight. Check both the active edit layer and the final merged data so a hole reads
	// back regardless of whether it has been resolved into the base weightmap yet. (#456)
	uint8 EditVal = 0;
	uint8 FinalVal = 0;
	{
		FScopedSetLandscapeEditingLayer EditLayerScope(Landscape, ResolveEditLayerGuid(Landscape));
		FLandscapeReadOnlyAccess Read(Info);
		Read.Edit.GetWeightDataFast(VisLayer, LocalX, LocalY, LocalX, LocalY, &EditVal, 0);
	}
	{
		FLandscapeReadOnlyAccess Read(Info);
		Read.Edit.GetWeightDataFast(VisLayer, LocalX, LocalY, LocalX, LocalY, &FinalVal, 0);
	}

	return FMath::Max(EditVal, FinalVal) > 128;
}

// =================================================================
// Landscape Splines
// =================================================================

namespace
{
	void DeleteLandscapeSplineSegment(ULandscapeSplinesComponent* Component, ULandscapeSplineSegment* Segment)
	{
		Segment->Modify();
		Segment->DeleteSplinePoints();
		Component->GetSegments().Remove(Segment);
		for (int32 End = 0; End < 2; ++End)
		{
			if (ULandscapeSplineControlPoint* Point = Segment->Connections[End].ControlPoint)
			{
				Point->Modify();
				Point->ConnectedSegments.Remove(FLandscapeSplineConnection(Segment, End));
				if (Point->GetOuterSafe())
				{
					Point->UpdateSplinePoints();
				}
			}
		}
	}
}

FSplineCreateResult ULandscapeService::CreateSplinePoint(
	const FString& LandscapeNameOrLabel,
	FVector WorldLocation,
	float Width,
	float SideFalloff,
	float EndFalloff,
	const FString& PaintLayerName,
	bool bRaiseTerrain,
	bool bLowerTerrain)
{
	FSplineCreateResult CreateResult;

	ALandscape* Landscape = FindLandscapeByIdentifier(LandscapeNameOrLabel, nullptr, &CreateResult.ErrorMessage);
	if (!Landscape)
	{
		if (CreateResult.ErrorMessage.IsEmpty()) { CreateResult.ErrorMessage = FString::Printf(TEXT("Landscape '%s' not found"), *LandscapeNameOrLabel); }
		UE_LOG(LogTemp, Warning, TEXT("ULandscapeService::CreateSplinePoint: %s"), *CreateResult.ErrorMessage);
		return CreateResult;
	}

	FScopedTransaction Transaction(NSLOCTEXT("LandscapeService", "CreateSplinePoint", "Create Spline Point"));
	Landscape->Modify();

	ULandscapeSplinesComponent* SplinesComp = GetOrCreateSplinesComponent(Landscape);
	if (!SplinesComp)
	{
		CreateResult.ErrorMessage = TEXT("Failed to get/create spline component");
		return CreateResult;
	}

	SplinesComp->Modify();

	// Control points belong to the spline component, whose scale cancels the
	// landscape scale. Using the actor transform silently shrinks world offsets.
	const FVector LocalLocation = SplinesComp->GetComponentTransform().InverseTransformPosition(WorldLocation);

	ULandscapeSplineControlPoint* NewCP = NewObject<ULandscapeSplineControlPoint>(SplinesComp, NAME_None, RF_Transactional);
	NewCP->Location     = LocalLocation;
	NewCP->Width        = Width;
	NewCP->SideFalloff  = SideFalloff;
	NewCP->EndFalloff   = EndFalloff;
	NewCP->LayerName    = FName(*PaintLayerName);
	NewCP->bRaiseTerrain = bRaiseTerrain;
	NewCP->bLowerTerrain = bLowerTerrain;

	CreateResult.PointIndex = SplinesComp->GetControlPoints().Num();
	SplinesComp->GetControlPoints().Add(NewCP);

	// Note: Do NOT call UpdateSplinePoints() here - the point has no connected
	// segments yet, and the update is unnecessary. The editor only calls it for
	// visible mesh rendering. UpdateSplinePoints will be called properly when
	// the point gets connected via ConnectSplinePoints or CreateSplineFromPoints.

	SplinesComp->MarkRenderStateDirty();
	Landscape->MarkPackageDirty();

	CreateResult.bSuccess = true;
	UE_LOG(LogTemp, Log, TEXT("ULandscapeService::CreateSplinePoint: Created point %d at (%.0f,%.0f,%.0f)"),
		CreateResult.PointIndex, WorldLocation.X, WorldLocation.Y, WorldLocation.Z);
	return CreateResult;
}

bool ULandscapeService::ConnectSplinePoints(
	const FString& LandscapeNameOrLabel,
	int32 StartPointIndex,
	int32 EndPointIndex,
	float TangentLength,
	float EndTangentLength,
	const FString& PaintLayerName,
	bool bRaiseTerrain,
	bool bLowerTerrain)
{
	ALandscape* Landscape = FindLandscapeByIdentifier(LandscapeNameOrLabel);
	if (!Landscape)
	{
		UE_LOG(LogTemp, Warning, TEXT("ULandscapeService::ConnectSplinePoints: Landscape identifier '%s' could not be resolved"), *LandscapeNameOrLabel);
		return false;
	}

	ULandscapeSplinesComponent* SplinesComp = Landscape->GetSplinesComponent();
	if (!SplinesComp)
	{
		UE_LOG(LogTemp, Error, TEXT("ULandscapeService::ConnectSplinePoints: No spline component on landscape"));
		return false;
	}

	if (!SplinesComp->GetControlPoints().IsValidIndex(StartPointIndex) ||
		!SplinesComp->GetControlPoints().IsValidIndex(EndPointIndex))
	{
		UE_LOG(LogTemp, Error, TEXT("ULandscapeService::ConnectSplinePoints: Invalid point indices %d, %d (have %d points)"),
			StartPointIndex, EndPointIndex, SplinesComp->GetControlPoints().Num());
		return false;
	}

	ULandscapeSplineControlPoint* StartCP = SplinesComp->GetControlPoints()[StartPointIndex];
	ULandscapeSplineControlPoint* EndCP   = SplinesComp->GetControlPoints()[EndPointIndex];

	if (!StartCP || !EndCP)
	{
		UE_LOG(LogTemp, Error, TEXT("ULandscapeService::ConnectSplinePoints: Null control point"));
		return false;
	}

	FScopedTransaction Transaction(NSLOCTEXT("LandscapeService", "ConnectSplinePoints", "Connect Spline Points"));
	SplinesComp->Modify();
	StartCP->Modify();
	EndCP->Modify();

	// Auto-calculate tangent from distance if not specified (0.0 = sentinel for auto).
	// Non-zero values — including NEGATIVE — are used as-is. Negative tangent lengths
	// are valid in UE and reverse the spline mesh flow direction along the segment.
	float UsedStartTangent = TangentLength;
	if (UsedStartTangent == 0.0f)
	{
		UsedStartTangent = (StartCP->Location - EndCP->Location).Size() * 0.5f;
	}

	// End tangent: 0.0 (default) = negate start tangent, which is the standard UE
	// convention (end tangent points back toward start for proper mesh flow).
	// Non-zero values are used as-is for explicit control.
	float UsedEndTangent = EndTangentLength;
	if (UsedEndTangent == 0.0f)
	{
		UsedEndTangent = -UsedStartTangent;
	}

	ULandscapeSplineSegment* NewSeg = NewObject<ULandscapeSplineSegment>(SplinesComp, NAME_None, RF_Transactional);
	NewSeg->Connections[0].ControlPoint = StartCP;
	NewSeg->Connections[0].TangentLen   = UsedStartTangent;
	NewSeg->Connections[1].ControlPoint = EndCP;
	NewSeg->Connections[1].TangentLen   = UsedEndTangent;
	NewSeg->LayerName    = FName(*PaintLayerName);
	NewSeg->bRaiseTerrain = bRaiseTerrain;
	NewSeg->bLowerTerrain = bLowerTerrain;

	SplinesComp->GetSegments().Add(NewSeg);

	// Add back-references from control points to the segment
	StartCP->ConnectedSegments.Add(FLandscapeSplineConnection(NewSeg, 0));
	EndCP->ConnectedSegments.Add(FLandscapeSplineConnection(NewSeg, 1));

	// Auto-calculate rotations for smooth tangents
	StartCP->AutoCalcRotation(false);
	EndCP->AutoCalcRotation(false);

	// Update control points (which cascades to connected segments automatically).
	// No need to separately call NewSeg->UpdateSplinePoints() since the CP updates
	// propagate to all connected segments. This matches the UE editor's pattern
	// in LandscapeEdModeSplineTools.cpp.
	StartCP->UpdateSplinePoints();
	EndCP->UpdateSplinePoints();

	SplinesComp->MarkRenderStateDirty();
	Landscape->MarkPackageDirty();

	UE_LOG(LogTemp, Log, TEXT("ULandscapeService::ConnectSplinePoints: Connected points %d → %d (start_tan=%.0f, end_tan=%.0f)"),
		StartPointIndex, EndPointIndex, UsedStartTangent, UsedEndTangent);
	return true;
}

FLandscapeSplineInfo ULandscapeService::CreateSplineFromPoints(
	const FString& LandscapeNameOrLabel,
	const TArray<FVector>& WorldLocations,
	float Width,
	float SideFalloff,
	float EndFalloff,
	const FString& PaintLayerName,
	bool bRaiseTerrain,
	bool bLowerTerrain,
	bool bClosedLoop)
{
	FLandscapeSplineInfo SplineInfo;

	if (WorldLocations.Num() < 2)
	{
		SplineInfo.ErrorMessage = TEXT("Need at least 2 points to create a spline");
		UE_LOG(LogTemp, Warning, TEXT("ULandscapeService::CreateSplineFromPoints: %s"), *SplineInfo.ErrorMessage);
		return SplineInfo;
	}

	ALandscape* Landscape = FindLandscapeByIdentifier(LandscapeNameOrLabel, nullptr, &SplineInfo.ErrorMessage);
	if (!Landscape)
	{
		if (SplineInfo.ErrorMessage.IsEmpty()) { SplineInfo.ErrorMessage = FString::Printf(TEXT("Landscape '%s' not found"), *LandscapeNameOrLabel); }
		UE_LOG(LogTemp, Warning, TEXT("ULandscapeService::CreateSplineFromPoints: %s"), *SplineInfo.ErrorMessage);
		return SplineInfo;
	}

	// Remember the starting index so we can connect relative indices
	ULandscapeSplinesComponent* SplinesComp = GetOrCreateSplinesComponent(Landscape);
	if (!SplinesComp)
	{
		SplineInfo.ErrorMessage = TEXT("Failed to get/create spline component");
		return SplineInfo;
	}

	int32 BaseIndex = SplinesComp->GetControlPoints().Num();

	// Create all control points
	for (const FVector& Loc : WorldLocations)
	{
		FSplineCreateResult PointResult = CreateSplinePoint(
			LandscapeNameOrLabel, Loc, Width, SideFalloff, EndFalloff, PaintLayerName, bRaiseTerrain, bLowerTerrain);
		if (!PointResult.bSuccess)
		{
			SplineInfo.ErrorMessage = FString::Printf(TEXT("Failed to create control point: %s"), *PointResult.ErrorMessage);
			return SplineInfo;
		}
	}

	// Connect them sequentially
	int32 NumPoints = WorldLocations.Num();
	for (int32 i = 0; i < NumPoints - 1; i++)
	{
		if (!ConnectSplinePoints(LandscapeNameOrLabel, BaseIndex + i, BaseIndex + i + 1, 0.0f, 0.0f, PaintLayerName, bRaiseTerrain, bLowerTerrain))
		{
			SplineInfo.ErrorMessage = FString::Printf(TEXT("Failed to connect points %d → %d"), i, i + 1);
			return SplineInfo;
		}
	}

	// Close loop if requested
	if (bClosedLoop && NumPoints >= 2)
	{
		ConnectSplinePoints(LandscapeNameOrLabel, BaseIndex + NumPoints - 1, BaseIndex, 0.0f, 0.0f, PaintLayerName, bRaiseTerrain, bLowerTerrain);
	}

	// Return the current spline state
	return GetSplineInfo(LandscapeNameOrLabel);
}

FLandscapeSplineInfo ULandscapeService::GetSplineInfo(const FString& LandscapeNameOrLabel)
{
	FLandscapeSplineInfo SplineInfo;

	ALandscape* Landscape = FindLandscapeByIdentifier(LandscapeNameOrLabel, nullptr, &SplineInfo.ErrorMessage);
	if (!Landscape)
	{
		if (SplineInfo.ErrorMessage.IsEmpty()) { SplineInfo.ErrorMessage = FString::Printf(TEXT("Landscape '%s' not found"), *LandscapeNameOrLabel); }
		return SplineInfo;
	}

	ULandscapeSplinesComponent* SplinesComp = Landscape->GetSplinesComponent();
	if (!SplinesComp)
	{
		// No splines yet — return empty but success
		SplineInfo.bSuccess = true;
		return SplineInfo;
	}

	const FTransform SplineTransform = SplinesComp->GetComponentTransform();

	// Enumerate control points
	for (int32 i = 0; i < SplinesComp->GetControlPoints().Num(); i++)
	{
		ULandscapeSplineControlPoint* CP = SplinesComp->GetControlPoints()[i];
		if (!CP)
		{
			continue;
		}

		FLandscapeSplinePointInfo PointInfo;
		PointInfo.PointIndex    = i;
		PointInfo.Location      = SplineTransform.TransformPosition(CP->Location);
		PointInfo.Rotation      = CP->Rotation;
		PointInfo.Width         = CP->Width;
		PointInfo.SideFalloff   = CP->SideFalloff;
		PointInfo.EndFalloff    = CP->EndFalloff;
		PointInfo.LayerName     = CP->LayerName.ToString();
		PointInfo.bRaiseTerrain = CP->bRaiseTerrain;
		PointInfo.bLowerTerrain = CP->bLowerTerrain;

		// Mesh properties on control point
		if (CP->Mesh)
		{
			PointInfo.MeshPath = CP->Mesh->GetPathName();
		}
		PointInfo.MeshScale = CP->MeshScale;
		PointInfo.SegmentMeshOffset = CP->SegmentMeshOffset;

		SplineInfo.ControlPoints.Add(PointInfo);
	}

	// Enumerate segments
	for (int32 i = 0; i < SplinesComp->GetSegments().Num(); i++)
	{
		ULandscapeSplineSegment* Seg = SplinesComp->GetSegments()[i];
		if (!Seg)
		{
			continue;
		}

		// Find start/end point indices
		auto FindCPIndex = [&](ULandscapeSplineControlPoint* CP) -> int32
		{
			for (int32 j = 0; j < SplinesComp->GetControlPoints().Num(); j++)
			{
				if (SplinesComp->GetControlPoints()[j] == CP)
				{
					return j;
				}
			}
			return -1;
		};

		FLandscapeSplineSegmentInfo SegInfo;
		SegInfo.SegmentIndex      = i;
		SegInfo.StartPointIndex   = FindCPIndex(Seg->Connections[0].ControlPoint.Get());
		SegInfo.EndPointIndex     = FindCPIndex(Seg->Connections[1].ControlPoint.Get());
		SegInfo.StartTangentLength = Seg->Connections[0].TangentLen;
		SegInfo.EndTangentLength   = Seg->Connections[1].TangentLen;
		SegInfo.LayerName         = Seg->LayerName.ToString();
		SegInfo.bRaiseTerrain     = Seg->bRaiseTerrain;
		SegInfo.bLowerTerrain     = Seg->bLowerTerrain;

		// Populate spline mesh entries
		for (const FLandscapeSplineMeshEntry& MeshEntry : Seg->SplineMeshes)
		{
			FLandscapeSplineMeshEntryInfo EntryInfo;
			if (MeshEntry.Mesh)
			{
				EntryInfo.MeshPath = MeshEntry.Mesh->GetPathName();
			}
			EntryInfo.Scale = MeshEntry.Scale;
			EntryInfo.bScaleToWidth = MeshEntry.bScaleToWidth;
			EntryInfo.CenterAdjust = MeshEntry.CenterAdjust;
			EntryInfo.ForwardAxis = static_cast<int32>(MeshEntry.ForwardAxis);
			EntryInfo.UpAxis = static_cast<int32>(MeshEntry.UpAxis);

			for (UMaterialInterface* Mat : MeshEntry.MaterialOverrides)
			{
				EntryInfo.MaterialOverridePaths.Add(Mat ? Mat->GetPathName() : TEXT(""));
			}

			SegInfo.SplineMeshes.Add(EntryInfo);
		}

		SplineInfo.Segments.Add(SegInfo);
	}

	SplineInfo.NumControlPoints = SplineInfo.ControlPoints.Num();
	SplineInfo.NumSegments      = SplineInfo.Segments.Num();
	SplineInfo.bSuccess         = true;
	return SplineInfo;
}

bool ULandscapeService::ModifySplinePoint(
	const FString& LandscapeNameOrLabel,
	int32 PointIndex,
	FVector WorldLocation,
	float Width,
	float SideFalloff,
	float EndFalloff,
	const FString& PaintLayerName,
	FRotator Rotation,
	bool bAutoCalcRotation)
{
	ALandscape* Landscape = FindLandscapeByIdentifier(LandscapeNameOrLabel);
	if (!Landscape)
	{
		UE_LOG(LogTemp, Warning, TEXT("ULandscapeService::ModifySplinePoint: Landscape identifier '%s' could not be resolved"), *LandscapeNameOrLabel);
		return false;
	}

	ULandscapeSplinesComponent* SplinesComp = Landscape->GetSplinesComponent();
	if (!SplinesComp || !SplinesComp->GetControlPoints().IsValidIndex(PointIndex))
	{
		UE_LOG(LogTemp, Error, TEXT("ULandscapeService::ModifySplinePoint: Invalid index %d"), PointIndex);
		return false;
	}

	ULandscapeSplineControlPoint* CP = SplinesComp->GetControlPoints()[PointIndex];
	if (!CP)
	{
		return false;
	}

	FScopedTransaction Transaction(NSLOCTEXT("LandscapeService", "ModifySplinePoint", "Modify Spline Point"));
	CP->Modify();

	CP->Location = SplinesComp->GetComponentTransform().InverseTransformPosition(WorldLocation);

	if (Width >= 0.0f)       CP->Width       = Width;
	if (SideFalloff >= 0.0f) CP->SideFalloff = SideFalloff;
	if (EndFalloff >= 0.0f)  CP->EndFalloff  = EndFalloff;

	if (!PaintLayerName.Equals(TEXT("__unchanged__"), ESearchCase::CaseSensitive))
	{
		CP->LayerName = FName(*PaintLayerName);
	}

	if (bAutoCalcRotation)
	{
		// UE averages the connected segment rotations; an isolated point would
		// divide by zero and store NaNs. Keep its rotation until it is connected.
		if (!CP->ConnectedSegments.IsEmpty())
		{
			CP->AutoCalcRotation(false);
		}
	}
	else
	{
		// Apply explicit rotation supplied by caller
		CP->Rotation = Rotation;
	}
	CP->UpdateSplinePoints();

	SplinesComp->MarkRenderStateDirty();
	Landscape->MarkPackageDirty();

	UE_LOG(LogTemp, Log, TEXT("ULandscapeService::ModifySplinePoint: Modified point %d (rotation=%s)"),
		PointIndex, bAutoCalcRotation ? TEXT("auto") : *Rotation.ToString());
	return true;
}

bool ULandscapeService::DeleteSplinePoint(
	const FString& LandscapeNameOrLabel,
	int32 PointIndex)
{
	ALandscape* Landscape = FindLandscapeByIdentifier(LandscapeNameOrLabel);
	if (!Landscape)
	{
		UE_LOG(LogTemp, Warning, TEXT("ULandscapeService::DeleteSplinePoint: Landscape identifier '%s' could not be resolved"), *LandscapeNameOrLabel);
		return false;
	}

	ULandscapeSplinesComponent* SplinesComp = Landscape->GetSplinesComponent();
	if (!SplinesComp || !SplinesComp->GetControlPoints().IsValidIndex(PointIndex))
	{
		UE_LOG(LogTemp, Error, TEXT("ULandscapeService::DeleteSplinePoint: Invalid index %d"), PointIndex);
		return false;
	}

	ULandscapeSplineControlPoint* CP = SplinesComp->GetControlPoints()[PointIndex];
	if (!CP)
	{
		// Invalid null slots cannot be restored by Undo: the engine removes them in PostEditUndo.
		SplinesComp->GetControlPoints().RemoveAt(PointIndex);
		Landscape->MarkPackageDirty();
		return true;
	}

	FScopedTransaction Transaction(NSLOCTEXT("LandscapeService", "DeleteSplinePoint", "Delete Spline Point"));
	SplinesComp->Modify();
	CP->Modify();
	CP->DeleteSplinePoints();

	// Collect connected segments to delete
	TArray<ULandscapeSplineSegment*> SegsToDelete;
	for (const FLandscapeSplineConnection& Conn : CP->ConnectedSegments)
	{
		if (Conn.Segment)
		{
			SegsToDelete.AddUnique(Conn.Segment);
		}
	}

	for (ULandscapeSplineSegment* Seg : SegsToDelete)
	{
		DeleteLandscapeSplineSegment(SplinesComp, Seg);
	}

	CP->ConnectedSegments.Empty();
	SplinesComp->GetControlPoints().RemoveAt(PointIndex);

	Landscape->RequestSplineLayerUpdate();
	SplinesComp->MarkRenderStateDirty();
	Landscape->MarkPackageDirty();

	UE_LOG(LogTemp, Log, TEXT("ULandscapeService::DeleteSplinePoint: Deleted point %d and %d connected segments"),
		PointIndex, SegsToDelete.Num());
	return true;
}

bool ULandscapeService::DeleteAllSplines(const FString& LandscapeNameOrLabel)
{
	ALandscape* Landscape = FindLandscapeByIdentifier(LandscapeNameOrLabel);
	if (!Landscape)
	{
		UE_LOG(LogTemp, Warning, TEXT("ULandscapeService::DeleteAllSplines: Landscape identifier '%s' could not be resolved"), *LandscapeNameOrLabel);
		return false;
	}

	ULandscapeSplinesComponent* SplinesComp = Landscape->GetSplinesComponent();
	if (!SplinesComp)
	{
		// Nothing to delete
		return true;
	}

	FScopedTransaction Transaction(NSLOCTEXT("LandscapeService", "DeleteAllSplines", "Delete All Splines"));
	SplinesComp->Modify();

	int32 NumPoints   = SplinesComp->GetControlPoints().Num();
	int32 NumSegments = SplinesComp->GetSegments().Num();

	const auto Segments = SplinesComp->GetSegments();
	for (ULandscapeSplineSegment* Segment : Segments)
	{
		if (Segment)
		{
			DeleteLandscapeSplineSegment(SplinesComp, Segment);
		}
	}
	for (ULandscapeSplineControlPoint* Point : SplinesComp->GetControlPoints())
	{
		if (Point)
		{
			Point->Modify();
			Point->DeleteSplinePoints();
			Point->ConnectedSegments.Empty();
		}
	}
	SplinesComp->GetControlPoints().Empty();
	SplinesComp->GetSegments().Empty();

	Landscape->RequestSplineLayerUpdate();
	SplinesComp->MarkRenderStateDirty();
	Landscape->MarkPackageDirty();

	UE_LOG(LogTemp, Log, TEXT("ULandscapeService::DeleteAllSplines: Cleared %d points and %d segments from '%s'"),
		NumPoints, NumSegments, *LandscapeNameOrLabel);
	return true;
}

int32 ULandscapeService::EnsureSplineEditLayer(const FString& LandscapeNameOrLabel, FName LayerName)
{
	if (!IsInGameThread() || !GEditor || GEditor->PlayWorld) { return INDEX_NONE; }
	ALandscape* Landscape = FindLandscapeByIdentifier(LandscapeNameOrLabel);
	if (!Landscape || Landscape->IsTemplate() || !Landscape->GetWorld()
		|| Landscape->GetWorld()->WorldType != EWorldType::Editor)
	{
		return INDEX_NONE;
	}
	if (const ULandscapeEditLayerBase* Existing = Landscape->FindEditLayerOfTypeConst(ULandscapeEditLayerSplines::StaticClass()))
	{
		return Landscape->GetLayerIndex(Existing->GetGuid());
	}
	if (LayerName.IsNone()) { LayerName = TEXT("Splines"); }
	if (Landscape->GetLayerIndex(LayerName) != INDEX_NONE || Landscape->IsMaxLayersReached()) { return INDEX_NONE; }
	FScopedTransaction Transaction(NSLOCTEXT("LandscapeService", "EnsureSplineEditLayer", "Create Spline Edit Layer"));
	return Landscape->CreateLayer(LayerName, ULandscapeEditLayerSplines::StaticClass());
}

bool ULandscapeService::RebuildSplines(const FString& LandscapeNameOrLabel)
{
	if (!IsInGameThread() || !GEditor || GEditor->PlayWorld) { return false; }
	ALandscape* Landscape = FindLandscapeByIdentifier(LandscapeNameOrLabel);
	if (!Landscape || !Landscape->GetWorld() || Landscape->GetWorld()->WorldType != EWorldType::Editor)
	{
		UE_LOG(LogTemp, Warning, TEXT("ULandscapeService::RebuildSplines: Landscape identifier '%s' could not be resolved"), *LandscapeNameOrLabel);
		return false;
	}

	// Derived-data recovery must not add an Undo entry or discard the caller's Redo.
	if (ULandscapeSplinesComponent* Component = Landscape->GetSplinesComponent())
	{
		Component->RebuildAllSplines(true);
		Component->MarkRenderStateDirty();
	}
	Landscape->RequestSplineLayerUpdate();
	Landscape->MarkPackageDirty();
	return true;
}

FSplineCreateResult ULandscapeService::SplitSplineSegment(
	const FString& LandscapeNameOrLabel, int32 SegmentIndex, float SplitFraction)
{
	FSplineCreateResult Result;
	if (!IsInGameThread() || !GEditor || GEditor->PlayWorld)
	{
		Result.ErrorMessage = TEXT("Spline splitting requires the idle Editor game thread");
		return Result;
	}
	ALandscape* Landscape = FindLandscapeByIdentifier(LandscapeNameOrLabel, nullptr, &Result.ErrorMessage);
	if (!Result.ErrorMessage.IsEmpty()) { return Result; }
	ULandscapeSplinesComponent* Component = Landscape && Landscape->GetWorld() && Landscape->GetWorld()->WorldType == EWorldType::Editor
		? Landscape->GetSplinesComponent() : nullptr;
	if (!Component || !Component->GetSegments().IsValidIndex(SegmentIndex))
	{
		Result.ErrorMessage = TEXT("Landscape or spline segment not found");
		return Result;
	}
	if (!FMath::IsFinite(SplitFraction) || SplitFraction <= 0.0f || SplitFraction >= 1.0f)
	{
		Result.ErrorMessage = TEXT("SplitFraction must be finite and strictly between 0 and 1");
		return Result;
	}

	ULandscapeSplineSegment* Segment = Component->GetSegments()[SegmentIndex];
	ULandscapeSplineControlPoint* Start = Segment ? Segment->Connections[0].ControlPoint.Get() : nullptr;
	ULandscapeSplineControlPoint* End = Segment ? Segment->Connections[1].ControlPoint.Get() : nullptr;
	if (!Start || !End || Start == End || Start->GetOuterSafe() != Component || End->GetOuterSafe() != Component)
	{
		Result.ErrorMessage = TEXT("Segment must have two distinct control points on the target component");
		return Result;
	}
	// shortcut: socket-connected splits are unsupported; add their transform contract before enabling them.
	if (!Segment->Connections[0].SocketName.IsNone() || !Segment->Connections[1].SocketName.IsNone())
	{
		Result.ErrorMessage = TEXT("Socket-connected segment splits are not supported");
		return Result;
	}
	const FVector StartTangent = Start->Rotation.Vector() * Segment->Connections[0].TangentLen;
	const FVector EndTangent = End->Rotation.Vector() * -Segment->Connections[1].TangentLen;
	const FVector Location = FMath::CubicInterp(Start->Location, StartTangent, End->Location, EndTangent, SplitFraction);
	const FVector Tangent = FMath::CubicInterpDerivative(Start->Location, StartTangent, End->Location, EndTangent, SplitFraction);
	if (Location.ContainsNaN() || Tangent.ContainsNaN() || Tangent.IsNearlyZero())
	{
		Result.ErrorMessage = TEXT("Segment has a non-finite or degenerate split tangent");
		return Result;
	}

	FScopedTransaction Transaction(NSLOCTEXT("LandscapeService", "SplitSplineSegment", "Split Spline Segment"));
	Component->Modify();
	Segment->Modify();
	End->Modify();
	ULandscapeSplineControlPoint* Point = NewObject<ULandscapeSplineControlPoint>(Component, NAME_None, RF_Transactional);
	Result.PointIndex = Component->GetControlPoints().Num();
	Component->GetControlPoints().Add(Point);
	Point->Location = Location;
	Point->Rotation = Tangent.Rotation();
	Point->Rotation.Roll = FMath::Lerp(Start->Rotation.Roll, End->Rotation.Roll, SplitFraction);
	Point->Width = FMath::Lerp(Start->Width, End->Width, SplitFraction);
	Point->LayerWidthRatio = FMath::Lerp(Start->LayerWidthRatio, End->LayerWidthRatio, SplitFraction);
	Point->SideFalloff = FMath::Lerp(Start->SideFalloff, End->SideFalloff, SplitFraction);
	Point->EndFalloff = FMath::Lerp(Start->EndFalloff, End->EndFalloff, SplitFraction);
	Point->LeftSideFalloffFactor = FMath::Lerp(Start->LeftSideFalloffFactor, End->LeftSideFalloffFactor, SplitFraction);
	Point->RightSideFalloffFactor = FMath::Lerp(Start->RightSideFalloffFactor, End->RightSideFalloffFactor, SplitFraction);
	Point->LeftSideLayerFalloffFactor = FMath::Lerp(Start->LeftSideLayerFalloffFactor, End->LeftSideLayerFalloffFactor, SplitFraction);
	Point->RightSideLayerFalloffFactor = FMath::Lerp(Start->RightSideLayerFalloffFactor, End->RightSideLayerFalloffFactor, SplitFraction);
	Point->SegmentMeshOffset = FMath::Lerp(Start->SegmentMeshOffset, End->SegmentMeshOffset, SplitFraction);
	Point->LayerName = Segment->LayerName;
	Point->bRaiseTerrain = Segment->bRaiseTerrain;
	Point->bLowerTerrain = Segment->bLowerTerrain;

	ULandscapeSplineSegment* NewSegment = NewObject<ULandscapeSplineSegment>(Component, NAME_None, RF_Transactional);
	Component->GetSegments().Add(NewSegment);
	NewSegment->Connections[0].ControlPoint = Point;
	NewSegment->Connections[0].TangentLen = static_cast<float>(Tangent.Size() * (1.0f - SplitFraction));
	NewSegment->Connections[1] = Segment->Connections[1];
	NewSegment->Connections[1].TangentLen *= 1.0f - SplitFraction;
	NewSegment->LayerName = Segment->LayerName;
	NewSegment->SplineMeshes = Segment->SplineMeshes;
	NewSegment->bRaiseTerrain = Segment->bRaiseTerrain;
	NewSegment->bLowerTerrain = Segment->bLowerTerrain;
	NewSegment->BodyInstance = Segment->BodyInstance;
	NewSegment->bCastShadow = Segment->bCastShadow;
	NewSegment->bHiddenInGame = Segment->bHiddenInGame;
	NewSegment->bPlaceSplineMeshesInStreamingLevels = Segment->bPlaceSplineMeshesInStreamingLevels;
	NewSegment->RandomSeed = Segment->RandomSeed;
	NewSegment->LDMaxDrawDistance = Segment->LDMaxDrawDistance;
	NewSegment->TranslucencySortPriority = Segment->TranslucencySortPriority;
	NewSegment->RuntimeVirtualTextures = Segment->RuntimeVirtualTextures;
	NewSegment->VirtualTextureLodBias = Segment->VirtualTextureLodBias;
	NewSegment->VirtualTextureCullMips = Segment->VirtualTextureCullMips;
	NewSegment->VirtualTextureMainPassMaxDrawDistance = Segment->VirtualTextureMainPassMaxDrawDistance;
	NewSegment->VirtualTextureRenderPassType = Segment->VirtualTextureRenderPassType;
	NewSegment->bRenderCustomDepth = Segment->bRenderCustomDepth;
	NewSegment->CustomDepthStencilWriteMask = Segment->CustomDepthStencilWriteMask;
	NewSegment->CustomDepthStencilValue = Segment->CustomDepthStencilValue;
	NewSegment->HLODLayerOverrideForSplinePartitioning = Segment->HLODLayerOverrideForSplinePartitioning;
	End->ConnectedSegments.Remove(FLandscapeSplineConnection(Segment, 1));
	End->ConnectedSegments.Add(FLandscapeSplineConnection(NewSegment, 1));
	Segment->Connections[0].TangentLen *= SplitFraction;
	Segment->Connections[1].ControlPoint = Point;
	Segment->Connections[1].TangentLen = static_cast<float>(-Tangent.Size() * SplitFraction);
	Point->ConnectedSegments.Add(FLandscapeSplineConnection(Segment, 1));
	Point->ConnectedSegments.Add(FLandscapeSplineConnection(NewSegment, 0));
	Segment->UpdateSplinePoints();
	NewSegment->UpdateSplinePoints();
	Landscape->RequestSplineLayerUpdate();
	Component->MarkRenderStateDirty();
	Landscape->MarkPackageDirty();
	Result.bSuccess = true;
	return Result;
}

bool ULandscapeService::ApplySplinesToLandscape(const FString& LandscapeNameOrLabel)
{
	ALandscape* Landscape = FindLandscapeByIdentifier(LandscapeNameOrLabel);
	if (!Landscape)
	{
		UE_LOG(LogTemp, Warning, TEXT("ULandscapeService::ApplySplinesToLandscape: Landscape identifier '%s' could not be resolved"), *LandscapeNameOrLabel);
		return false;
	}

	ULandscapeInfo* LandscapeInfo = Landscape->GetLandscapeInfo();
	if (!LandscapeInfo)
	{
		UE_LOG(LogTemp, Error, TEXT("ULandscapeService::ApplySplinesToLandscape: No landscape info"));
		return false;
	}

	const ULandscapeEditLayerBase* SplinesLayer = Landscape->FindEditLayerOfTypeConst(ULandscapeEditLayerSplines::StaticClass());
	const ULandscapeEditLayerBase* TargetLayer = SplinesLayer ? SplinesLayer : Landscape->GetEditLayerConst(Landscape->GetEditingLayer());
	if (!TargetLayer || (!SplinesLayer && (!TargetLayer->SupportsEditingTools() || TargetLayer->IsLocked())))
	{
		UE_LOG(LogTemp, Error, TEXT("ULandscapeService::ApplySplinesToLandscape: No writable spline target. Create a Splines edit layer or explicitly set an unlocked editing layer; refusing to fall back to the first layer."));
		return false;
	}
	if (!LandscapeInfo->AreAllComponentsRegistered())
	{
		UE_LOG(LogTemp, Error, TEXT("ULandscapeService::ApplySplinesToLandscape: Load all landscape components before applying splines."));
		return false;
	}

	FScopedTransaction Transaction(NSLOCTEXT("LandscapeService", "ApplySplines", "Apply Splines to Landscape"));

	// ForceLayersFullUpdate below requests the engine's reserved-spline rebuild:
	// it clears previous spline contributions, rasterizes into the Splines layer,
	// then merges height AND paint data. Direct ApplySplines would bake into the
	// current sculpt layer and leave stale deformation when points move/delete.
	// Without a reserved layer, only an explicitly scoped editing layer is allowed.
	if (!SplinesLayer)
	{
		Landscape->UpdateAllLandscapeSplines(TargetLayer->GetGuid());
	}

	LandscapeInfo->ForceLayersFullUpdate();
	UpdateLandscapeAfterHeightEdit(Landscape);

	UE_LOG(LogTemp, Log, TEXT("ULandscapeService::ApplySplinesToLandscape: Applied splines to '%s'"), *LandscapeNameOrLabel);
	return true;
}

bool ULandscapeService::SetSplineSegmentMeshes(
	const FString& LandscapeNameOrLabel,
	int32 SegmentIndex,
	const TArray<FLandscapeSplineMeshEntryInfo>& MeshEntries)
{
	ALandscape* Landscape = FindLandscapeByIdentifier(LandscapeNameOrLabel);
	if (!Landscape)
	{
		UE_LOG(LogTemp, Warning, TEXT("ULandscapeService::SetSplineSegmentMeshes: Landscape identifier '%s' could not be resolved"), *LandscapeNameOrLabel);
		return false;
	}

	ULandscapeSplinesComponent* SplinesComp = Landscape->GetSplinesComponent();
	if (!SplinesComp || !SplinesComp->GetSegments().IsValidIndex(SegmentIndex))
	{
		UE_LOG(LogTemp, Error, TEXT("ULandscapeService::SetSplineSegmentMeshes: Invalid segment index %d"), SegmentIndex);
		return false;
	}

	ULandscapeSplineSegment* Seg = SplinesComp->GetSegments()[SegmentIndex];
	if (!Seg)
	{
		return false;
	}

	FScopedTransaction Transaction(NSLOCTEXT("LandscapeService", "SetSegmentMeshes", "Set Spline Segment Meshes"));
	Seg->Modify();

	// Clear existing mesh entries and rebuild
	Seg->SplineMeshes.Empty();

	for (const FLandscapeSplineMeshEntryInfo& EntryInfo : MeshEntries)
	{
		FLandscapeSplineMeshEntry NewEntry;

		if (!EntryInfo.MeshPath.IsEmpty())
		{
			UStaticMesh* Mesh = Cast<UStaticMesh>(StaticLoadObject(UStaticMesh::StaticClass(), nullptr, *EntryInfo.MeshPath));
			if (Mesh)
			{
				NewEntry.Mesh = Mesh;
			}
			else
			{
				UE_LOG(LogTemp, Warning, TEXT("ULandscapeService::SetSplineSegmentMeshes: Could not load mesh '%s'"), *EntryInfo.MeshPath);
			}
		}

		NewEntry.Scale = EntryInfo.Scale;
		NewEntry.bScaleToWidth = EntryInfo.bScaleToWidth;
		NewEntry.CenterAdjust = EntryInfo.CenterAdjust;
		NewEntry.ForwardAxis = static_cast<ESplineMeshAxis::Type>(FMath::Clamp(EntryInfo.ForwardAxis, 0, 2));
		NewEntry.UpAxis = static_cast<ESplineMeshAxis::Type>(FMath::Clamp(EntryInfo.UpAxis, 0, 2));

		// Load material overrides
		for (const FString& MatPath : EntryInfo.MaterialOverridePaths)
		{
			if (!MatPath.IsEmpty())
			{
				UMaterialInterface* Mat = Cast<UMaterialInterface>(StaticLoadObject(UMaterialInterface::StaticClass(), nullptr, *MatPath));
				NewEntry.MaterialOverrides.Add(Mat);
			}
			else
			{
				NewEntry.MaterialOverrides.Add(nullptr);
			}
		}

		Seg->SplineMeshes.Add(NewEntry);
	}

	// Update the spline mesh components
	Seg->UpdateSplinePoints();

	SplinesComp->MarkRenderStateDirty();
	Landscape->MarkPackageDirty();

	UE_LOG(LogTemp, Log, TEXT("ULandscapeService::SetSplineSegmentMeshes: Set %d mesh entries on segment %d"),
		MeshEntries.Num(), SegmentIndex);
	return true;
}

bool ULandscapeService::SetSplinePointMesh(
	const FString& LandscapeNameOrLabel,
	int32 PointIndex,
	const FString& MeshPath,
	FVector MeshScale,
	float SegmentMeshOffset)
{
	ALandscape* Landscape = FindLandscapeByIdentifier(LandscapeNameOrLabel);
	if (!Landscape)
	{
		UE_LOG(LogTemp, Warning, TEXT("ULandscapeService::SetSplinePointMesh: Landscape identifier '%s' could not be resolved"), *LandscapeNameOrLabel);
		return false;
	}

	ULandscapeSplinesComponent* SplinesComp = Landscape->GetSplinesComponent();
	if (!SplinesComp || !SplinesComp->GetControlPoints().IsValidIndex(PointIndex))
	{
		UE_LOG(LogTemp, Error, TEXT("ULandscapeService::SetSplinePointMesh: Invalid point index %d"), PointIndex);
		return false;
	}

	ULandscapeSplineControlPoint* CP = SplinesComp->GetControlPoints()[PointIndex];
	if (!CP)
	{
		return false;
	}

	FScopedTransaction Transaction(NSLOCTEXT("LandscapeService", "SetPointMesh", "Set Spline Point Mesh"));
	CP->Modify();

	if (MeshPath.IsEmpty())
	{
		CP->Mesh = nullptr;
	}
	else
	{
		UStaticMesh* Mesh = Cast<UStaticMesh>(StaticLoadObject(UStaticMesh::StaticClass(), nullptr, *MeshPath));
		if (Mesh)
		{
			CP->Mesh = Mesh;
		}
		else
		{
			UE_LOG(LogTemp, Warning, TEXT("ULandscapeService::SetSplinePointMesh: Could not load mesh '%s'"), *MeshPath);
		}
	}

	CP->MeshScale = MeshScale;
	CP->SegmentMeshOffset = SegmentMeshOffset;

	CP->UpdateSplinePoints();

	SplinesComp->MarkRenderStateDirty();
	Landscape->MarkPackageDirty();

	UE_LOG(LogTemp, Log, TEXT("ULandscapeService::SetSplinePointMesh: Set mesh on point %d (mesh=%s, offset=%.1f)"),
		PointIndex, *MeshPath, SegmentMeshOffset);
	return true;
}

/**
 * Compute the landscape heightmap world-space bounds using vertex extents.
 *
 * IMPORTANT: Do NOT use GetActorBounds() for auto-centering — it includes
 * spline mesh geometry that can shift the center.
 * Instead, use ULandscapeInfo::GetLandscapeExtent() which returns the raw
 * heightmap vertex range, then convert to world space via actor transform.
 *
 * Returns true if successful. OutCenter/OutExtent behave like GetActorBounds:
 *   OutCenter = world center of the heightmap area
 *   OutExtent = half-size in each axis
 */
static bool GetLandscapeHeightmapBounds(ALandscape* Landscape, FVector& OutCenter, FVector& OutExtent)
{
	if (!Landscape) return false;

	ULandscapeInfo* Info = Landscape->GetLandscapeInfo();
	if (!Info) return false;

	int32 MinVX, MinVY, MaxVX, MaxVY;
	if (!Info->GetLandscapeExtent(MinVX, MinVY, MaxVX, MaxVY))
		return false;

	FVector ActorLoc = Landscape->GetActorLocation();
	FVector ActorScale = Landscape->GetActorScale3D();

	// Convert vertex indices to world XY
	float WorldMinX = ActorLoc.X + MinVX * ActorScale.X;
	float WorldMinY = ActorLoc.Y + MinVY * ActorScale.Y;
	float WorldMaxX = ActorLoc.X + MaxVX * ActorScale.X;
	float WorldMaxY = ActorLoc.Y + MaxVY * ActorScale.Y;

	OutCenter = FVector(
		(WorldMinX + WorldMaxX) * 0.5f,
		(WorldMinY + WorldMaxY) * 0.5f,
		ActorLoc.Z);
	OutExtent = FVector(
		(WorldMaxX - WorldMinX) * 0.5f,
		(WorldMaxY - WorldMinY) * 0.5f,
		0.0f);

	return true;
}

// =================================================================
// Landscape Resize
// =================================================================

FLandscapeCreateResult ULandscapeService::ResizeLandscape(
	const FString& LandscapeNameOrLabel,
	int32 NewComponentCountX,
	int32 NewComponentCountY,
	int32 NewQuadsPerSection,
	int32 NewSectionsPerComponent)
{
	FLandscapeCreateResult FinalResult;

	ALandscape* Landscape = FindLandscapeByIdentifier(LandscapeNameOrLabel, nullptr, &FinalResult.ErrorMessage);
	if (!Landscape)
	{
		if (FinalResult.ErrorMessage.IsEmpty()) { FinalResult.ErrorMessage = FString::Printf(TEXT("Landscape '%s' not found"), *LandscapeNameOrLabel); }
		UE_LOG(LogTemp, Warning, TEXT("ULandscapeService::ResizeLandscape: %s"), *FinalResult.ErrorMessage);
		return FinalResult;
	}

	ULandscapeInfo* Info = Landscape->GetLandscapeInfo();
	if (!Info)
	{
		FinalResult.ErrorMessage = TEXT("No landscape info");
		return FinalResult;
	}

	// The snapshot below is sized from the loaded extent and the old landscape is deleted after it, so with a
	// proxy unloaded its terrain would be replaced by made-up values and the proxy left behind on disk.
	FinalResult.ErrorMessage = PartiallyLoadedLandscapeError(Landscape, LandscapeNameOrLabel);
	if (!FinalResult.ErrorMessage.IsEmpty())
	{
		UE_LOG(LogTemp, Warning, TEXT("ULandscapeService::ResizeLandscape: %s"), *FinalResult.ErrorMessage);
		return FinalResult;
	}

	// --- Snapshot old landscape properties ---
	FVector OldLocation = Landscape->GetActorLocation();
	FRotator OldRotation = Landscape->GetActorRotation();
	FVector OldScale = Landscape->GetActorScale3D();
	FString OldLabel = Landscape->GetActorLabel();
	int32 OldSectionsPerComp = Landscape->NumSubsections;
	int32 OldQuadsPerSection = Landscape->SubsectionSizeQuads;
	FString MaterialPath;
	if (Landscape->GetLandscapeMaterial())
	{
		MaterialPath = Landscape->GetLandscapeMaterial()->GetPathName();
	}

	// Resolve new params (keep old values when -1)
	int32 UsedQuadsPerSection      = (NewQuadsPerSection > 0)      ? NewQuadsPerSection      : OldQuadsPerSection;
	int32 UsedSectionsPerComponent = (NewSectionsPerComponent > 0) ? NewSectionsPerComponent : OldSectionsPerComp;

	// Get current full extent
	int32 MinX, MinY, MaxX, MaxY;
	if (!Info->GetLandscapeExtent(MinX, MinY, MaxX, MaxY))
	{
		FinalResult.ErrorMessage = TEXT("Failed to get landscape extent");
		return FinalResult;
	}

	int32 OldSizeX = MaxX - MinX + 1;
	int32 OldSizeY = MaxY - MinY + 1;

	int32 NewComponentSizeQuads = UsedQuadsPerSection * UsedSectionsPerComponent;
	int32 NewSizeX = NewComponentCountX * NewComponentSizeQuads + 1;
	int32 NewSizeY = NewComponentCountY * NewComponentSizeQuads + 1;

	// CreateLandscape below refuses bad sizes; check them now, before the old landscape is deleted.
	FinalResult.ErrorMessage = LandscapeSizeError(
		UsedQuadsPerSection, UsedSectionsPerComponent, NewComponentCountX, NewComponentCountY);
	if (!FinalResult.ErrorMessage.IsEmpty())
	{
		UE_LOG(LogTemp, Warning, TEXT("ULandscapeService::ResizeLandscape: %s"), *FinalResult.ErrorMessage);
		return FinalResult;
	}

	// Keep a landscape that is split into World Partition streaming proxies split, with cells of about the same
	// size (the grid size is in quads, CreateLandscape takes components). Without this the new landscape is one
	// actor. Decided by its proxies (all loaded by now), not the grid size: a landscape in a World Partition level
	// that was never split still has a grid size of 1. IsGridBased is CreateLandscape's own test for a grid, and
	// rules out the level-streaming proxies of a world without World Partition.
	int32 NewGridSizeComponents = 0;
	int32 RequestedGridSizeComponents = 0;
	int32 OldGridSizeQuads = 0;
	UWorld* LandscapeWorld = Landscape->GetWorld();
	ULandscapeSubsystem* LandscapeSubsystem =
		LandscapeWorld ? LandscapeWorld->GetSubsystem<ULandscapeSubsystem>() : nullptr;
	if (Info->GetSortedStreamingProxies().Num() > 0 && Landscape->GetGridSize() > 0 && NewComponentSizeQuads > 0
		&& LandscapeSubsystem && LandscapeSubsystem->IsGridBased())
	{
		// Best effort: cells of about the old size, at least 1 and at most the editor's 16 components per proxy
		// per axis (CreateLandscape refuses more). A smaller component size can ask for more (17 from 120-quad
		// cells at 7 quads per component); the cells are then smaller than before, and a warning says so once the
		// new landscape exists.
		OldGridSizeQuads = static_cast<int32>(Landscape->GetGridSize());
		RequestedGridSizeComponents = FMath::RoundToInt(
			static_cast<float>(OldGridSizeQuads) / static_cast<float>(NewComponentSizeQuads));
		NewGridSizeComponents = FMath::Clamp(RequestedGridSizeComponents, 1, MaxWorldPartitionGridSize);

		// CreateLandscape spawns in the editor's current level; splitting a landscape there needs that level to be
		// partitioned (the engine asserts otherwise).
		ULevel* CurrentLevel = LandscapeWorld->GetCurrentLevel();
		if (!CurrentLevel || !CurrentLevel->GetWorldPartition())
		{
			FinalResult.ErrorMessage = TEXT("The landscape is split into World Partition streaming proxies, but the ")
				TEXT("current level is not partitioned: make the persistent level current first. Nothing was changed.");
			UE_LOG(LogTemp, Warning, TEXT("ULandscapeService::ResizeLandscape: %s"), *FinalResult.ErrorMessage);
			return FinalResult;
		}
	}

	// CreateLandscape below refuses a grid size outside its range; check it with the same helper now, before the
	// old landscape is deleted.
	FinalResult.ErrorMessage = WorldPartitionGridSizeError(NewGridSizeComponents);
	if (!FinalResult.ErrorMessage.IsEmpty())
	{
		FinalResult.ErrorMessage += TEXT(" The landscape was not changed.");
		UE_LOG(LogTemp, Warning, TEXT("ULandscapeService::ResizeLandscape: %s"), *FinalResult.ErrorMessage);
		return FinalResult;
	}

	UE_LOG(LogTemp, Log, TEXT("ULandscapeService::ResizeLandscape: Resizing '%s' from %dx%d to %dx%d vertices"),
		*LandscapeNameOrLabel, OldSizeX, OldSizeY, NewSizeX, NewSizeY);

	// --- Export all height data ---
	TArray<float> OldHeights = GetHeightInRegion(LandscapeNameOrLabel, MinX, MinY, OldSizeX, OldSizeY);
	if (OldHeights.Num() != OldSizeX * OldSizeY)
	{
		FinalResult.ErrorMessage = TEXT("Failed to read height data from old landscape");
		return FinalResult;
	}

	// --- Export all layer weight data ---
	TArray<TPair<FString, TArray<float>>> LayerWeights;
	TArray<FString> LayerPaths;
	for (const FLandscapeInfoLayerSettings& LayerSettings : Info->Layers)
	{
		if (!LayerSettings.LayerInfoObj)
		{
			continue;
		}
		FString LName = LayerSettings.LayerInfoObj->GetLayerName().ToString();
		LayerPaths.Add(LayerSettings.LayerInfoObj->GetPathName());
		TArray<float> Weights = GetWeightsInRegion(LandscapeNameOrLabel, LName, MinX, MinY, OldSizeX, OldSizeY);
		if (Weights.Num() != OldSizeX * OldSizeY)
		{
			// Checked before the delete below: a layer that could not be read would come back empty.
			FinalResult.ErrorMessage = FString::Printf(TEXT("Failed to read layer '%s' from old landscape"), *LName);
			return FinalResult;
		}
		LayerWeights.Add(TPair<FString, TArray<float>>(LName, MoveTemp(Weights)));
	}

	// --- Delete old landscape ---
	if (!DeleteLandscape(LandscapeNameOrLabel))
	{
		FinalResult.ErrorMessage = TEXT("Failed to delete old landscape");
		return FinalResult;
	}

	// --- Create new landscape ---
	FLandscapeCreateResult CreateResult = CreateLandscape(
		OldLocation, OldRotation, OldScale,
		UsedSectionsPerComponent, UsedQuadsPerSection,
		NewComponentCountX, NewComponentCountY,
		OldLabel, NewGridSizeComponents);

	if (!CreateResult.bSuccess)
	{
		FinalResult.ErrorMessage = FString::Printf(TEXT("Failed to create new landscape: %s"), *CreateResult.ErrorMessage);
		return FinalResult;
	}

	// Logged only now that the new landscape exists: a refusal above leaves the old grid and logs no clamp.
	if (NewGridSizeComponents < RequestedGridSizeComponents)
	{
		UE_LOG(LogTemp, Warning, TEXT("ULandscapeService::ResizeLandscape: '%s' World Partition grid clamped: %d ")
			TEXT("components per proxy per axis (%d-quad cells at %d quads per component) is above the limit of ")
			TEXT("%d; using %d (%d-quad cells)."),
			*LandscapeNameOrLabel, RequestedGridSizeComponents, OldGridSizeQuads, NewComponentSizeQuads,
			MaxWorldPartitionGridSize, NewGridSizeComponents, NewGridSizeComponents * NewComponentSizeQuads);
	}

	FString NewLabel = CreateResult.ActorLabel;

	// Restore material
	if (!MaterialPath.IsEmpty())
	{
		SetLandscapeMaterial(NewLabel, MaterialPath);
	}

	// Restore layers
	for (const FString& LayerPath : LayerPaths)
	{
		AddLayer(NewLabel, LayerPath);
	}

	// --- Bilinear resample and import heights ---
	TArray<float> NewHeights;
	NewHeights.SetNumUninitialized(NewSizeX * NewSizeY);
	for (int32 Y = 0; Y < NewSizeY; Y++)
	{
		for (int32 X = 0; X < NewSizeX; X++)
		{
			float U = (NewSizeX > 1) ? static_cast<float>(X) / static_cast<float>(NewSizeX - 1) : 0.5f;
			float V = (NewSizeY > 1) ? static_cast<float>(Y) / static_cast<float>(NewSizeY - 1) : 0.5f;
			NewHeights[Y * NewSizeX + X] = BilinearSampleFloat(OldHeights, OldSizeX, OldSizeY, U, V);
		}
	}

	SetHeightInRegion(NewLabel, 0, 0, NewSizeX, NewSizeY, NewHeights);

	// --- Bilinear resample and import weights per layer ---
	for (const TPair<FString, TArray<float>>& LayerEntry : LayerWeights)
	{
		const FString& LName     = LayerEntry.Key;
		const TArray<float>& Old = LayerEntry.Value;

		TArray<float> NewWeights;
		NewWeights.SetNumUninitialized(NewSizeX * NewSizeY);
		for (int32 Y = 0; Y < NewSizeY; Y++)
		{
			for (int32 X = 0; X < NewSizeX; X++)
			{
				float U = (NewSizeX > 1) ? static_cast<float>(X) / static_cast<float>(NewSizeX - 1) : 0.5f;
				float V = (NewSizeY > 1) ? static_cast<float>(Y) / static_cast<float>(NewSizeY - 1) : 0.5f;
				NewWeights[Y * NewSizeX + X] = BilinearSampleFloat(Old, OldSizeX, OldSizeY, U, V);
			}
		}

		SetWeightsInRegion(NewLabel, LName, 0, 0, NewSizeX, NewSizeY, NewWeights);
	}

	FinalResult.bSuccess  = true;
	FinalResult.ActorLabel = NewLabel;

	UE_LOG(LogTemp, Log, TEXT("ULandscapeService::ResizeLandscape: Successfully resized to '%s' (%dx%d vertices, %d layers)"),
		*NewLabel, NewSizeX, NewSizeY, LayerWeights.Num());
	return FinalResult;
}

// =================================================================
// Internal helpers (file-scope, v3)
// =================================================================

namespace LandscapeServiceV3
{
	/** Convert a uint16 heightmap value to world Z. */
	static float RawToWorldZ(uint16 Raw, float LandscapeZ, float LandscapeScaleZ)
	{
		return LandscapeZ + (static_cast<float>(Raw) - 32768.0f) * LANDSCAPE_ZSCALE * LandscapeScaleZ;
	}

	/** Convert world Z to a clamped uint16 heightmap value. */
	static uint16 WorldZToRaw(float WorldZ, float LandscapeZ, float LandscapeScaleZ)
	{
		float Raw = (WorldZ - LandscapeZ) / (LANDSCAPE_ZSCALE * LandscapeScaleZ) + 32768.0f;
		return static_cast<uint16>(FMath::Clamp(FMath::RoundToInt(Raw), 0, 65535));
	}

	/** Compute slope in degrees at vertex (X, Y) using central differences on uint16 data. */
	static float SlopeDegrees(const TArray<uint16>& H, int32 X, int32 Y, int32 SzX, int32 SzY,
	                           float ScaleX, float ScaleY, float LandscapeScaleZ)
	{
		int32 X0 = FMath::Max(X - 1, 0),    X1 = FMath::Min(X + 1, SzX - 1);
		int32 Y0 = FMath::Max(Y - 1, 0),    Y1 = FMath::Min(Y + 1, SzY - 1);

		float DivX = static_cast<float>(X1 - X0) * ScaleX;
		float DivY = static_cast<float>(Y1 - Y0) * ScaleY;

		float dZdX = (DivX > 0.0f)
			? (static_cast<float>(H[Y * SzX + X1]) - static_cast<float>(H[Y * SzX + X0]))
			  * LANDSCAPE_ZSCALE * LandscapeScaleZ / DivX
			: 0.0f;

		float dZdY = (DivY > 0.0f)
			? (static_cast<float>(H[Y1 * SzX + X]) - static_cast<float>(H[Y0 * SzX + X]))
			  * LANDSCAPE_ZSCALE * LandscapeScaleZ / DivY
			: 0.0f;

		return FMath::RadiansToDegrees(FMath::Atan(FMath::Sqrt(dZdX * dZdX + dZdY * dZdY)));
	}

	/** Compute surface normal at vertex (X, Y). */
	static FVector SurfaceNormal(const TArray<uint16>& H, int32 X, int32 Y, int32 SzX, int32 SzY,
	                              float ScaleX, float ScaleY, float LandscapeScaleZ)
	{
		int32 X0 = FMath::Max(X - 1, 0),    X1 = FMath::Min(X + 1, SzX - 1);
		int32 Y0 = FMath::Max(Y - 1, 0),    Y1 = FMath::Min(Y + 1, SzY - 1);

		float DivX = static_cast<float>(X1 - X0) * ScaleX;
		float DivY = static_cast<float>(Y1 - Y0) * ScaleY;

		float dZdX = (DivX > 0.0f)
			? (static_cast<float>(H[Y * SzX + X1]) - static_cast<float>(H[Y * SzX + X0]))
			  * LANDSCAPE_ZSCALE * LandscapeScaleZ / DivX
			: 0.0f;

		float dZdY = (DivY > 0.0f)
			? (static_cast<float>(H[Y1 * SzX + X]) - static_cast<float>(H[Y0 * SzX + X]))
			  * LANDSCAPE_ZSCALE * LandscapeScaleZ / DivY
			: 0.0f;

		return FVector(-dZdX, -dZdY, 1.0f).GetSafeNormal();
	}

	/** Smooth cosine falloff: 1.0 at centre, 0.0 at radius. */
	static float CosFalloff(float Dist, float Radius)
	{
		if (Dist >= Radius) return 0.0f;
		return 0.5f * (FMath::Cos(Dist / Radius * PI) + 1.0f);
	}

	/** Power-shaped radial falloff (1 at centre, 0 at edge). Sharpness > 1 peaks the tip. */
	static float PowerFalloff(float Dist, float Radius, float Sharpness)
	{
		if (Dist >= Radius) return 0.0f;
		float t = 1.0f - Dist / Radius;
		return FMath::Pow(t, Sharpness);
	}

	/** Apply a radial height delta (mountain / valley / crater) to a uint16 buffer. */
	static bool ApplyRadialDelta(
		ALandscape* Landscape, ULandscapeInfo* LInfo,
		float WorldCX, float WorldCY, float WorldRadius,
		TFunctionRef<float(float /* dist */, float /* curWorldZ */)> DeltaFn,
		const TCHAR* OpName)
	{
		FVector LocXY  = Landscape->GetActorLocation();
		FVector ScaleV = Landscape->GetActorScale3D();

		float LocalCX = (WorldCX - LocXY.X) / ScaleV.X;
		float LocalCY = (WorldCY - LocXY.Y) / ScaleV.Y;
		float LocalR  = WorldRadius / FMath::Max(ScaleV.X, 0.001f);

		int32 LandMinX, LandMinY, LandMaxX, LandMaxY;
		if (!LInfo->GetLandscapeExtent(LandMinX, LandMinY, LandMaxX, LandMaxY)) return false;

		int32 MinX = FMath::Max(LandMinX, FMath::FloorToInt(LocalCX - LocalR));
		int32 MinY = FMath::Max(LandMinY, FMath::FloorToInt(LocalCY - LocalR));
		int32 MaxX = FMath::Min(LandMaxX, FMath::CeilToInt (LocalCX + LocalR));
		int32 MaxY = FMath::Min(LandMaxY, FMath::CeilToInt (LocalCY + LocalR));
		if (MinX > MaxX || MinY > MaxY) return false;

		int32 SzX = MaxX - MinX + 1;
		int32 SzY = MaxY - MinY + 1;

		// Read the SOURCE heights of the edit layer we are about to write (not the merged view) and
		// refuse if the region is entirely on unloaded / absent components (A2).
		TArray<uint16> HeightData;
		if (!ReadEditLayerHeights(Landscape, LInfo, MinX, MinY, MaxX, MaxY, HeightData))
		{
			UE_LOG(LogTemp, Warning, TEXT("ULandscapeService::%s: region (%d,%d)-(%d,%d) has no loaded landscape components — nothing written"),
				OpName, MinX, MinY, MaxX, MaxY);
			return false;
		}

		for (int32 Y = 0; Y < SzY; Y++)
		{
			for (int32 X = 0; X < SzX; X++)
			{
				float VertX = static_cast<float>(MinX + X);
				float VertY = static_cast<float>(MinY + Y);
				float Dist  = FMath::Sqrt(FMath::Square(VertX - LocalCX) + FMath::Square(VertY - LocalCY));

				if (Dist >= LocalR) continue;

				int32 Idx = Y * SzX + X;
				float WorldZ = RawToWorldZ(HeightData[Idx], LocXY.Z, ScaleV.Z);
				float Delta  = DeltaFn(Dist * ScaleV.X, WorldZ); // pass world-unit dist

				HeightData[Idx] = WorldZToRaw(WorldZ + Delta, LocXY.Z, ScaleV.Z);
			}
		}

		// Write using edit-layer-aware path (matches SculptAtLocation/SetHeightInRegion/etc.) —
		// writing via FLandscapeEditDataInterface::SetHeightData bypasses edit layers entirely,
		// so a subsequent layer-content update (UpdateLandscapeAfterHeightEdit) recomputes the
		// merged heightmap from the real per-layer data and silently discards this edit.
		const FGuid EditLayerGuid = ResolveEditLayerGuid(Landscape);
		{
			FScopedSetLandscapeEditingLayer EditLayerScope(
				Landscape,
				EditLayerGuid,
				[Landscape]()
				{
					if (Landscape)
					{
						Landscape->RequestLayersContentUpdate(ELandscapeLayerUpdateMode::Update_Heightmap_All);
					}
				});

			SetEditLayerHeights(LInfo, MinX, MinY, MaxX, MaxY, HeightData.GetData());
		} // ~FHeightmapAccessor: flushes and releases heightmap texture write lock

		return true;
	}
} // namespace LandscapeServiceV3

// =================================================================
// Mesh Projection (v3)
// =================================================================

FMeshProjectionResult ULandscapeService::ProjectMeshToLandscape(
	const FString& LandscapeNameOrLabel,
	const FString& MeshActorLabel,
	float BlendWeight,
	bool bAdditive)
{
	FMeshProjectionResult Result;

	UWorld* World = GetEditorWorld();
	if (!World) { Result.ErrorMessage = TEXT("No editor world"); return Result; }

	ALandscape* Landscape = FindLandscapeByIdentifier(LandscapeNameOrLabel, nullptr, &Result.ErrorMessage);
	if (!Landscape) { if (Result.ErrorMessage.IsEmpty()) { Result.ErrorMessage = TEXT("Landscape not found: ") + LandscapeNameOrLabel; } return Result; }

	// Find the actor to project
	AActor* MeshActor = nullptr;
	for (TActorIterator<AActor> It(World); It; ++It)
	{
		if (It->GetActorLabel().Equals(MeshActorLabel, ESearchCase::IgnoreCase) ||
		    It->GetName().Equals(MeshActorLabel, ESearchCase::IgnoreCase))
		{
			MeshActor = *It;
			break;
		}
	}
	if (!MeshActor) { Result.ErrorMessage = TEXT("Actor not found: ") + MeshActorLabel; return Result; }

	FVector Origin, Extent;
	MeshActor->GetActorBounds(false, Origin, Extent);
	FVector BoundsMin = Origin - Extent;
	FVector BoundsMax = Origin + Extent;
	Result.BoundsMin = BoundsMin;
	Result.BoundsMax = BoundsMax;

	ULandscapeInfo* LInfo = Landscape->GetLandscapeInfo();
	if (!LInfo) { Result.ErrorMessage = TEXT("Landscape info not found"); return Result; }

	FVector LocXY  = Landscape->GetActorLocation();
	FVector ScaleV = Landscape->GetActorScale3D();

	int32 LandMinX, LandMinY, LandMaxX, LandMaxY;
	if (!LInfo->GetLandscapeExtent(LandMinX, LandMinY, LandMaxX, LandMaxY))
	{ Result.ErrorMessage = TEXT("Failed to get landscape extent"); return Result; }

	// Convert mesh bounds to vertex index range
	int32 MinX = FMath::Max(LandMinX, FMath::FloorToInt((BoundsMin.X - LocXY.X) / ScaleV.X));
	int32 MinY = FMath::Max(LandMinY, FMath::FloorToInt((BoundsMin.Y - LocXY.Y) / ScaleV.Y));
	int32 MaxX = FMath::Min(LandMaxX, FMath::CeilToInt ((BoundsMax.X - LocXY.X) / ScaleV.X));
	int32 MaxY = FMath::Min(LandMaxY, FMath::CeilToInt ((BoundsMax.Y - LocXY.Y) / ScaleV.Y));
	if (MinX > MaxX || MinY > MaxY) { Result.bSuccess = true; return Result; }

	int32 SzX = MaxX - MinX + 1;
	int32 SzY = MaxY - MinY + 1;

	TArray<uint16> HeightData;

	FCollisionQueryParams Params;
	Params.bTraceComplex = true;
	Params.AddIgnoredActor(Landscape);

	int32 Modified = 0;

	FScopedTransaction Transaction(NSLOCTEXT("LandscapeService", "ProjectMesh", "Project Mesh to Landscape"));

	// Read the SOURCE heights of the edit layer we are about to write (not the merged view) and
	// refuse if the mesh footprint is entirely on unloaded / absent components (A2).
	if (!ReadEditLayerHeights(Landscape, LInfo, MinX, MinY, MaxX, MaxY, HeightData))
	{
		UE_LOG(LogTemp, Warning, TEXT("ULandscapeService::ProjectMeshToLandscape: region (%d,%d)-(%d,%d) has no loaded landscape components — nothing written"),
			MinX, MinY, MaxX, MaxY);
		Result.ErrorMessage = TEXT("Region has no loaded landscape components");
		return Result;
	}

	{
		for (int32 Y = 0; Y < SzY; Y++)
		{
			for (int32 X = 0; X < SzX; X++)
			{
				float WorldX = LocXY.X + static_cast<float>(MinX + X) * ScaleV.X;
				float WorldY = LocXY.Y + static_cast<float>(MinY + Y) * ScaleV.Y;

				FVector TraceStart(WorldX, WorldY, BoundsMax.Z + 1000.0f);
				FVector TraceEnd  (WorldX, WorldY, BoundsMin.Z - 1000.0f);

				FHitResult Hit;
				if (World->LineTraceSingleByChannel(Hit, TraceStart, TraceEnd, ECC_Visibility, Params) &&
				    Hit.GetActor() == MeshActor)
				{
					int32 Idx = Y * SzX + X;
					float CurWorldZ = LandscapeServiceV3::RawToWorldZ(HeightData[Idx], LocXY.Z, ScaleV.Z);
					float TargetZ   = bAdditive ? CurWorldZ + (Hit.Location.Z - Origin.Z) * BlendWeight
					                            : FMath::Lerp(CurWorldZ, Hit.Location.Z, BlendWeight);

					HeightData[Idx] = LandscapeServiceV3::WorldZToRaw(TargetZ, LocXY.Z, ScaleV.Z);
					Modified++;
				}
			}
		}

	}

	WriteHeightsToEditLayer(Landscape, LInfo, MinX, MinY, MaxX, MaxY, HeightData.GetData());

	UpdateLandscapeAfterHeightEdit(Landscape);

	Result.bSuccess = true;
	Result.VerticesModified = Modified;
	UE_LOG(LogTemp, Log, TEXT("ULandscapeService::ProjectMeshToLandscape: '%s' → %d vertices modified"), *MeshActorLabel, Modified);
	return Result;
}

TArray<FMeshProjectionResult> ULandscapeService::ProjectMultipleMeshesToLandscape(
	const FString& LandscapeNameOrLabel,
	const TArray<FString>& MeshActorLabels,
	float BlendWeight,
	bool bAdditive)
{
	TArray<FMeshProjectionResult> Results;
	Results.Reserve(MeshActorLabels.Num());
	for (const FString& Label : MeshActorLabels)
	{
		Results.Add(ProjectMeshToLandscape(LandscapeNameOrLabel, Label, BlendWeight, bAdditive));
	}
	return Results;
}

TArray<FVector> ULandscapeService::SampleMeshHeights(
	const FString& MeshActorLabel,
	float CenterX,
	float CenterY,
	float Radius,
	int32 SampleCount)
{
	TArray<FVector> Results;

	UWorld* World = GetEditorWorld();
	if (!World) return Results;

	AActor* MeshActor = nullptr;
	for (TActorIterator<AActor> It(World); It; ++It)
	{
		if (It->GetActorLabel().Equals(MeshActorLabel, ESearchCase::IgnoreCase) ||
		    It->GetName().Equals(MeshActorLabel, ESearchCase::IgnoreCase))
		{
			MeshActor = *It;
			break;
		}
	}
	if (!MeshActor) return Results;

	FVector Origin, Extent;
	MeshActor->GetActorBounds(false, Origin, Extent);

	FCollisionQueryParams Params;
	Params.bTraceComplex = true;

	int32 N = FMath::Max(SampleCount, 1);
	float Step = (N > 1) ? 2.0f * Radius / static_cast<float>(N - 1) : 0.0f;

	for (int32 Y = 0; Y < N; Y++)
	{
		for (int32 X = 0; X < N; X++)
		{
			float WorldX = CenterX - Radius + X * Step;
			float WorldY = CenterY - Radius + Y * Step;

			FVector TraceStart(WorldX, WorldY, Origin.Z + Extent.Z + 1000.0f);
			FVector TraceEnd  (WorldX, WorldY, Origin.Z - Extent.Z - 1000.0f);

			FHitResult Hit;
			if (World->LineTraceSingleByChannel(Hit, TraceStart, TraceEnd, ECC_Visibility, Params) &&
			    Hit.GetActor() == MeshActor)
			{
				Results.Add(Hit.Location);
			}
		}
	}

	return Results;
}

// =================================================================
// Terrain Analysis (v3)
// =================================================================

FTerrainAnalysis ULandscapeService::AnalyzeTerrain(
	const FString& LandscapeNameOrLabel,
	float CenterX,
	float CenterY,
	float Radius)
{
	FTerrainAnalysis Result;

	ALandscape* Landscape = FindLandscapeByIdentifier(LandscapeNameOrLabel, nullptr, &Result.ErrorMessage);
	if (!Landscape) { if (Result.ErrorMessage.IsEmpty()) { Result.ErrorMessage = TEXT("Landscape not found: ") + LandscapeNameOrLabel; } return Result; }

	ULandscapeInfo* LInfo = Landscape->GetLandscapeInfo();
	if (!LInfo) { Result.ErrorMessage = TEXT("Landscape info not found"); return Result; }

	FVector LocXY  = Landscape->GetActorLocation();
	FVector ScaleV = Landscape->GetActorScale3D();

	// The vertices asked for. The extent below covers loaded proxies only, so check them against it first.
	const bool bWholeLandscape = Radius <= 0.0f;
	int32 ReqMinX = 0, ReqMinY = 0, ReqMaxX = 0, ReqMaxY = 0;
	if (!bWholeLandscape)
	{
		const float LocalCX = (CenterX - LocXY.X) / ScaleV.X;
		const float LocalCY = (CenterY - LocXY.Y) / ScaleV.Y;
		const float LocalR  = Radius / FMath::Max(ScaleV.X, 0.001f);
		ReqMinX = FMath::FloorToInt(LocalCX - LocalR);
		ReqMinY = FMath::FloorToInt(LocalCY - LocalR);
		ReqMaxX = FMath::CeilToInt (LocalCX + LocalR);
		ReqMaxY = FMath::CeilToInt (LocalCY + LocalR);
	}
	Result.ErrorMessage = bWholeLandscape
		? PartiallyLoadedLandscapeError(Landscape, LandscapeNameOrLabel)
		: UnloadedLandscapeReadError(Landscape, LandscapeNameOrLabel, ReqMinX, ReqMinY, ReqMaxX, ReqMaxY);
	if (RefuseLandscapeRead(TEXT("AnalyzeTerrain"), Result.ErrorMessage))
	{
		return Result;
	}

	int32 LandMinX, LandMinY, LandMaxX, LandMaxY;
	if (!LInfo->GetLandscapeExtent(LandMinX, LandMinY, LandMaxX, LandMaxY))
	{ Result.ErrorMessage = TEXT("Failed to get landscape extent"); return Result; }

	int32 MinX = LandMinX, MinY = LandMinY, MaxX = LandMaxX, MaxY = LandMaxY;

	if (!bWholeLandscape)
	{
		MinX = FMath::Max(LandMinX, ReqMinX);
		MinY = FMath::Max(LandMinY, ReqMinY);
		MaxX = FMath::Min(LandMaxX, ReqMaxX);
		MaxY = FMath::Min(LandMaxY, ReqMaxY);
	}
	if (MinX > MaxX || MinY > MaxY) { Result.ErrorMessage = TEXT("Region out of bounds"); return Result; }

	int32 SzX = MaxX - MinX + 1;
	int32 SzY = MaxY - MinY + 1;

	TArray<uint16> HeightData;
	HeightData.SetNumUninitialized(SzX * SzY);

	{
		FLandscapeReadOnlyAccess Read(LInfo);
		Read.Edit.GetHeightData(MinX, MinY, MaxX, MaxY, HeightData.GetData(), 0);
	}

	float MinH =  FLT_MAX, MaxH = -FLT_MAX, SumH = 0.0f, SumSlope = 0.0f, MaxSlope = 0.0f;
	double SumSqH = 0.0;
	int32 Count = 0;

	for (int32 Y = 0; Y < SzY; Y++)
	{
		for (int32 X = 0; X < SzX; X++)
		{
			float WorldZ = LandscapeServiceV3::RawToWorldZ(HeightData[Y * SzX + X], LocXY.Z, ScaleV.Z);
			MinH = FMath::Min(MinH, WorldZ);
			MaxH = FMath::Max(MaxH, WorldZ);
			SumH += WorldZ;
			SumSqH += static_cast<double>(WorldZ) * WorldZ;

			float Slope = LandscapeServiceV3::SlopeDegrees(HeightData, X, Y, SzX, SzY, ScaleV.X, ScaleV.Y, ScaleV.Z);
			SumSlope += Slope;
			MaxSlope  = FMath::Max(MaxSlope, Slope);
			Count++;
		}
	}

	if (Count == 0) { Result.ErrorMessage = TEXT("No vertices in region"); return Result; }

	float AvgH = SumH / Count;
	float Var  = static_cast<float>(SumSqH / Count) - AvgH * AvgH;

	Result.bSuccess           = true;
	Result.MinHeight          = MinH;
	Result.MaxHeight          = MaxH;
	Result.AverageHeight      = AvgH;
	Result.AverageSlopeDegrees = SumSlope / Count;
	Result.MaxSlopeDegrees    = MaxSlope;
	Result.Roughness          = FMath::Sqrt(FMath::Max(Var, 0.0f));
	Result.VerticesAnalyzed   = Count;
	return Result;
}

float ULandscapeService::GetSlopeAtLocation(
	const FString& LandscapeNameOrLabel,
	float WorldX,
	float WorldY)
{
	ALandscape* Landscape = FindLandscapeByIdentifier(LandscapeNameOrLabel);
	if (!Landscape) return -1.0f;

	ULandscapeInfo* LInfo = Landscape->GetLandscapeInfo();
	if (!LInfo) return -1.0f;

	FVector LocXY  = Landscape->GetActorLocation();
	FVector ScaleV = Landscape->GetActorScale3D();

	int32 VX = FMath::RoundToInt((WorldX - LocXY.X) / ScaleV.X);
	int32 VY = FMath::RoundToInt((WorldY - LocXY.Y) / ScaleV.Y);
	if (RefuseLandscapeRead(TEXT("GetSlopeAtLocation"),
		UnloadedLandscapeReadError(Landscape, LandscapeNameOrLabel, VX - 1, VY - 1, VX + 1, VY + 1)))
	{
		return -1.0f;
	}

	// Read 3x3 patch
	int32 LandMinX, LandMinY, LandMaxX, LandMaxY;
	if (!LInfo->GetLandscapeExtent(LandMinX, LandMinY, LandMaxX, LandMaxY)) return -1.0f;

	int32 MinX = FMath::Max(LandMinX, VX - 1);
	int32 MinY = FMath::Max(LandMinY, VY - 1);
	int32 MaxX = FMath::Min(LandMaxX, VX + 1);
	int32 MaxY = FMath::Min(LandMaxY, VY + 1);

	int32 SzX = MaxX - MinX + 1;
	int32 SzY = MaxY - MinY + 1;

	TArray<uint16> HeightData;
	HeightData.SetNumUninitialized(SzX * SzY);

	{
		FLandscapeReadOnlyAccess Read(LInfo);
		Read.Edit.GetHeightData(MinX, MinY, MaxX, MaxY, HeightData.GetData(), 0);
	}

	int32 CX = VX - MinX;
	int32 CY = VY - MinY;
	return LandscapeServiceV3::SlopeDegrees(HeightData, CX, CY, SzX, SzY, ScaleV.X, ScaleV.Y, ScaleV.Z);
}

FVector ULandscapeService::GetNormalAtLocation(
	const FString& LandscapeNameOrLabel,
	float WorldX,
	float WorldY)
{
	ALandscape* Landscape = FindLandscapeByIdentifier(LandscapeNameOrLabel);
	if (!Landscape) return FVector::ZeroVector;

	ULandscapeInfo* LInfo = Landscape->GetLandscapeInfo();
	if (!LInfo) return FVector::ZeroVector;

	FVector LocXY  = Landscape->GetActorLocation();
	FVector ScaleV = Landscape->GetActorScale3D();

	int32 VX = FMath::RoundToInt((WorldX - LocXY.X) / ScaleV.X);
	int32 VY = FMath::RoundToInt((WorldY - LocXY.Y) / ScaleV.Y);
	if (RefuseLandscapeRead(TEXT("GetNormalAtLocation"),
		UnloadedLandscapeReadError(Landscape, LandscapeNameOrLabel, VX - 1, VY - 1, VX + 1, VY + 1)))
	{
		return FVector::ZeroVector;
	}

	int32 LandMinX, LandMinY, LandMaxX, LandMaxY;
	if (!LInfo->GetLandscapeExtent(LandMinX, LandMinY, LandMaxX, LandMaxY)) return FVector::ZeroVector;

	int32 MinX = FMath::Max(LandMinX, VX - 1);
	int32 MinY = FMath::Max(LandMinY, VY - 1);
	int32 MaxX = FMath::Min(LandMaxX, VX + 1);
	int32 MaxY = FMath::Min(LandMaxY, VY + 1);
	int32 SzX  = MaxX - MinX + 1;
	int32 SzY  = MaxY - MinY + 1;

	TArray<uint16> HeightData;
	HeightData.SetNumUninitialized(SzX * SzY);
	{
		FLandscapeReadOnlyAccess Read(LInfo);
		Read.Edit.GetHeightData(MinX, MinY, MaxX, MaxY, HeightData.GetData(), 0);
	}

	int32 CX = VX - MinX;
	int32 CY = VY - MinY;
	return LandscapeServiceV3::SurfaceNormal(HeightData, CX, CY, SzX, SzY, ScaleV.X, ScaleV.Y, ScaleV.Z);
}

TArray<float> ULandscapeService::GetSlopeMap(
	const FString& LandscapeNameOrLabel,
	float MinWorldX,
	float MinWorldY,
	float MaxWorldX,
	float MaxWorldY)
{
	TArray<float> Results;

	ALandscape* Landscape = FindLandscapeByIdentifier(LandscapeNameOrLabel);
	if (!Landscape) return Results;

	ULandscapeInfo* LInfo = Landscape->GetLandscapeInfo();
	if (!LInfo) return Results;

	FVector LocXY  = Landscape->GetActorLocation();
	FVector ScaleV = Landscape->GetActorScale3D();

	// The vertices asked for. The extent below covers loaded proxies only, so check them against it first.
	const bool bWholeLandscape = MinWorldX == 0.0f && MaxWorldX == 0.0f;
	int32 ReqMinX = 0, ReqMinY = 0, ReqMaxX = 0, ReqMaxY = 0;
	if (!bWholeLandscape)
	{
		ReqMinX = FMath::FloorToInt((MinWorldX - LocXY.X) / ScaleV.X);
		ReqMinY = FMath::FloorToInt((MinWorldY - LocXY.Y) / ScaleV.Y);
		ReqMaxX = FMath::CeilToInt ((MaxWorldX - LocXY.X) / ScaleV.X);
		ReqMaxY = FMath::CeilToInt ((MaxWorldY - LocXY.Y) / ScaleV.Y);
	}
	if (RefuseLandscapeRead(TEXT("GetSlopeMap"), bWholeLandscape
		? PartiallyLoadedLandscapeError(Landscape, LandscapeNameOrLabel)
		: UnloadedLandscapeReadError(Landscape, LandscapeNameOrLabel, ReqMinX, ReqMinY, ReqMaxX, ReqMaxY)))
	{
		return Results;
	}

	int32 LandMinX, LandMinY, LandMaxX, LandMaxY;
	if (!LInfo->GetLandscapeExtent(LandMinX, LandMinY, LandMaxX, LandMaxY)) return Results;

	int32 MinX = LandMinX, MinY = LandMinY, MaxX = LandMaxX, MaxY = LandMaxY;

	if (!bWholeLandscape)
	{
		MinX = FMath::Max(LandMinX, ReqMinX);
		MinY = FMath::Max(LandMinY, ReqMinY);
		MaxX = FMath::Min(LandMaxX, ReqMaxX);
		MaxY = FMath::Min(LandMaxY, ReqMaxY);
	}
	if (MinX > MaxX || MinY > MaxY) return Results;

	int32 SzX = MaxX - MinX + 1;
	int32 SzY = MaxY - MinY + 1;

	TArray<uint16> HeightData;
	HeightData.SetNumUninitialized(SzX * SzY);
	{
		FLandscapeReadOnlyAccess Read(LInfo);
		Read.Edit.GetHeightData(MinX, MinY, MaxX, MaxY, HeightData.GetData(), 0);
	}

	Results.SetNumUninitialized(SzX * SzY);
	for (int32 Y = 0; Y < SzY; Y++)
		for (int32 X = 0; X < SzX; X++)
			Results[Y * SzX + X] = LandscapeServiceV3::SlopeDegrees(HeightData, X, Y, SzX, SzY, ScaleV.X, ScaleV.Y, ScaleV.Z);

	return Results;
}

TArray<FVector> ULandscapeService::FindFlatAreas(
	const FString& LandscapeNameOrLabel,
	float MaxSlopeDegrees,
	float MinRadius,
	int32 MaxResults)
{
	TArray<FVector> Results;

	ALandscape* Landscape = FindLandscapeByIdentifier(LandscapeNameOrLabel);
	if (!Landscape) return Results;

	ULandscapeInfo* LInfo = Landscape->GetLandscapeInfo();
	if (!LInfo) return Results;

	FVector LocXY  = Landscape->GetActorLocation();
	FVector ScaleV = Landscape->GetActorScale3D();

	// Searches the whole landscape: the extent below covers loaded proxies only.
	if (RefuseLandscapeRead(TEXT("FindFlatAreas"), PartiallyLoadedLandscapeError(Landscape, LandscapeNameOrLabel)))
	{
		return Results;
	}

	int32 LandMinX, LandMinY, LandMaxX, LandMaxY;
	if (!LInfo->GetLandscapeExtent(LandMinX, LandMinY, LandMaxX, LandMaxY)) return Results;

	int32 SzX = LandMaxX - LandMinX + 1;
	int32 SzY = LandMaxY - LandMinY + 1;

	TArray<uint16> HeightData;
	HeightData.SetNumUninitialized(SzX * SzY);
	{
		FLandscapeReadOnlyAccess Read(LInfo);
		Read.Edit.GetHeightData(LandMinX, LandMinY, LandMaxX, LandMaxY, HeightData.GetData(), 0);
	}

	// Build a boolean mask of flat vertices
	TArray<bool> IsFlatMask;
	IsFlatMask.SetNumZeroed(SzX * SzY);
	for (int32 Y = 0; Y < SzY; Y++)
		for (int32 X = 0; X < SzX; X++)
			IsFlatMask[Y * SzX + X] = (LandscapeServiceV3::SlopeDegrees(HeightData, X, Y, SzX, SzY, ScaleV.X, ScaleV.Y, ScaleV.Z) <= MaxSlopeDegrees);

	// Simple flood-fill clustering
	TArray<bool> Visited;
	Visited.SetNumZeroed(SzX * SzY);

	int32 MinClusterRadius = FMath::Max(1, FMath::RoundToInt(MinRadius / ScaleV.X));

	for (int32 Y = 0; Y < SzY && Results.Num() < MaxResults; Y++)
	{
		for (int32 X = 0; X < SzX && Results.Num() < MaxResults; X++)
		{
			int32 Idx = Y * SzX + X;
			if (!IsFlatMask[Idx] || Visited[Idx]) continue;

			// BFS
			TArray<FIntPoint> Cluster;
			TQueue<FIntPoint> Queue;
			Queue.Enqueue({X, Y});
			Visited[Idx] = true;

			while (!Queue.IsEmpty())
			{
				FIntPoint P;
				Queue.Dequeue(P);
				Cluster.Add(P);

				const FIntPoint Neighbors[4] = {{P.X-1,P.Y},{P.X+1,P.Y},{P.X,P.Y-1},{P.X,P.Y+1}};
				for (auto& N : Neighbors)
				{
					if (N.X < 0 || N.X >= SzX || N.Y < 0 || N.Y >= SzY) continue;
					int32 NIdx = N.Y * SzX + N.X;
					if (!IsFlatMask[NIdx] || Visited[NIdx]) continue;
					Visited[NIdx] = true;
					Queue.Enqueue(N);
				}
			}

			if (Cluster.Num() < MinClusterRadius * MinClusterRadius) continue;

			// Compute cluster center in world space
			float SumX = 0.0f, SumY = 0.0f, SumZ = 0.0f;
			for (auto& P : Cluster)
			{
				SumX += LocXY.X + static_cast<float>(LandMinX + P.X) * ScaleV.X;
				SumY += LocXY.Y + static_cast<float>(LandMinY + P.Y) * ScaleV.Y;
				SumZ += LandscapeServiceV3::RawToWorldZ(HeightData[P.Y * SzX + P.X], LocXY.Z, ScaleV.Z);
			}
			float N = static_cast<float>(Cluster.Num());
			Results.Add(FVector(SumX / N, SumY / N, SumZ / N));
		}
	}

	return Results;
}

// =================================================================
// Batch Geometry (v3)
// =================================================================

TArray<FLineTraceHit> ULandscapeService::BatchLineTrace(
	const TArray<FVector>& StartLocations,
	const TArray<FVector>& EndLocations)
{
	TArray<FLineTraceHit> Results;

	UWorld* World = GetEditorWorld();
	if (!World) return Results;

	int32 Count = FMath::Min(StartLocations.Num(), EndLocations.Num());
	Results.SetNum(Count);

	FCollisionQueryParams Params;
	Params.bTraceComplex = true;

	for (int32 i = 0; i < Count; i++)
	{
		FHitResult Hit;
		if (World->LineTraceSingleByChannel(Hit, StartLocations[i], EndLocations[i], ECC_Visibility, Params))
		{
			Results[i].bHit        = true;
			Results[i].HitLocation = Hit.Location;
			Results[i].HitNormal   = Hit.Normal;
			Results[i].Distance    = Hit.Distance;
			Results[i].ActorName   = Hit.GetActor() ? Hit.GetActor()->GetActorLabel() : FString();
		}
	}

	return Results;
}

TArray<FLineTraceHit> ULandscapeService::BatchLineTraceGrid(
	float OriginX,
	float OriginY,
	float Width,
	float Height,
	int32 GridResolution,
	float StartZ,
	float EndZ)
{
	TArray<FLineTraceHit> Results;

	UWorld* World = GetEditorWorld();
	if (!World) return Results;

	int32 N = FMath::Max(GridResolution, 1);
	Results.SetNum(N * N);

	FCollisionQueryParams Params;
	Params.bTraceComplex = true;

	for (int32 Y = 0; Y < N; Y++)
	{
		for (int32 X = 0; X < N; X++)
		{
			float U = (N > 1) ? static_cast<float>(X) / static_cast<float>(N - 1) : 0.5f;
			float V = (N > 1) ? static_cast<float>(Y) / static_cast<float>(N - 1) : 0.5f;

			float WorldX = OriginX + U * Width;
			float WorldY = OriginY + V * Height;

			FVector TraceStart(WorldX, WorldY, StartZ);
			FVector TraceEnd  (WorldX, WorldY, EndZ);

			int32 Idx = Y * N + X;
			FHitResult Hit;
			if (World->LineTraceSingleByChannel(Hit, TraceStart, TraceEnd, ECC_Visibility, Params))
			{
				Results[Idx].bHit        = true;
				Results[Idx].HitLocation = Hit.Location;
				Results[Idx].HitNormal   = Hit.Normal;
				Results[Idx].Distance    = Hit.Distance;
				Results[Idx].ActorName   = Hit.GetActor() ? Hit.GetActor()->GetActorLabel() : FString();
			}
		}
	}

	return Results;
}

// =================================================================
// Semantic Terrain Features (v3)
// =================================================================

bool ULandscapeService::CreateMountain(
	const FString& LandscapeNameOrLabel,
	float CenterX, float CenterY,
	float Radius, float Height,
	float Sharpness, bool bAddNoise, int32 Seed)
{
	ALandscape* Landscape = FindLandscapeByIdentifier(LandscapeNameOrLabel);
	if (!Landscape) return false;

	ULandscapeInfo* LInfo = Landscape->GetLandscapeInfo();
	if (!LInfo) return false;

	FVector LocXY  = Landscape->GetActorLocation();
	FVector ScaleV = Landscape->GetActorScale3D();
	float NoiseAmplitude = Height * 0.15f;

	FScopedTransaction Transaction(NSLOCTEXT("LandscapeService", "CreateMountain", "Create Mountain"));

	bool bOk = LandscapeServiceV3::ApplyRadialDelta(Landscape, LInfo, CenterX, CenterY, Radius,
		[&](float WorldDist, float CurZ) -> float
		{
			float t = LandscapeServiceV3::PowerFalloff(WorldDist, Radius, Sharpness);
			float Delta = Height * t;
			if (bAddNoise)
			{
				float WorldX = CenterX + (WorldDist > 0.0f ? WorldDist : 0.0f);
				float NoiseVal = PerlinNoise2D(WorldX, CurZ, 0.002f, 4, Seed);
				Delta += NoiseVal * NoiseAmplitude * t;
			}
			return Delta;
		},
		TEXT("CreateMountain"));

	if (bOk) UpdateLandscapeAfterHeightEdit(Landscape);
	return bOk;
}

bool ULandscapeService::CreateValley(
	const FString& LandscapeNameOrLabel,
	float CenterX, float CenterY,
	float Radius, float Depth,
	float Sharpness, bool bAddNoise, int32 Seed)
{
	ALandscape* Landscape = FindLandscapeByIdentifier(LandscapeNameOrLabel);
	if (!Landscape) return false;

	ULandscapeInfo* LInfo = Landscape->GetLandscapeInfo();
	if (!LInfo) return false;

	float NoiseAmplitude = Depth * 0.1f;

	FScopedTransaction Transaction(NSLOCTEXT("LandscapeService", "CreateValley", "Create Valley"));

	bool bOk = LandscapeServiceV3::ApplyRadialDelta(Landscape, LInfo, CenterX, CenterY, Radius,
		[&](float WorldDist, float CurZ) -> float
		{
			float t = LandscapeServiceV3::PowerFalloff(WorldDist, Radius, Sharpness);
			float Delta = -Depth * t;
			if (bAddNoise)
			{
				float NoiseVal = PerlinNoise2D(CenterX + WorldDist, CenterY, 0.002f, 4, Seed);
				Delta += NoiseVal * NoiseAmplitude * t;
			}
			return Delta;
		},
		TEXT("CreateValley"));

	if (bOk) UpdateLandscapeAfterHeightEdit(Landscape);
	return bOk;
}

bool ULandscapeService::CreateRidge(
	const FString& LandscapeNameOrLabel,
	float StartX, float StartY,
	float EndX, float EndY,
	float Width, float Height,
	float Sharpness, bool bAddNoise, int32 Seed)
{
	ALandscape* Landscape = FindLandscapeByIdentifier(LandscapeNameOrLabel);
	if (!Landscape) return false;

	ULandscapeInfo* LInfo = Landscape->GetLandscapeInfo();
	if (!LInfo) return false;

	FVector LocXY  = Landscape->GetActorLocation();
	FVector ScaleV = Landscape->GetActorScale3D();

	int32 LandMinX, LandMinY, LandMaxX, LandMaxY;
	if (!LInfo->GetLandscapeExtent(LandMinX, LandMinY, LandMaxX, LandMaxY)) return false;

	// AABB of the ridge (expand by Width on all sides)
	float BMinX = FMath::Min(StartX, EndX) - Width;
	float BMinY = FMath::Min(StartY, EndY) - Width;
	float BMaxX = FMath::Max(StartX, EndX) + Width;
	float BMaxY = FMath::Max(StartY, EndY) + Width;

	int32 MinX = FMath::Max(LandMinX, FMath::FloorToInt((BMinX - LocXY.X) / ScaleV.X));
	int32 MinY = FMath::Max(LandMinY, FMath::FloorToInt((BMinY - LocXY.Y) / ScaleV.Y));
	int32 MaxX = FMath::Min(LandMaxX, FMath::CeilToInt ((BMaxX - LocXY.X) / ScaleV.X));
	int32 MaxY = FMath::Min(LandMaxY, FMath::CeilToInt ((BMaxY - LocXY.Y) / ScaleV.Y));
	if (MinX > MaxX || MinY > MaxY) return false;

	int32 SzX = MaxX - MinX + 1;
	int32 SzY = MaxY - MinY + 1;

	FVector2D SpineDir = FVector2D(EndX - StartX, EndY - StartY);
	float SpineLen = SpineDir.Size();
	if (SpineLen < 0.001f) return false;
	FVector2D SpineN = SpineDir / SpineLen;

	float NoiseAmplitude = Height * 0.12f;

	FScopedTransaction Transaction(NSLOCTEXT("LandscapeService", "CreateRidge", "Create Ridge"));

	// Read the SOURCE heights of the edit layer we are about to write (not the merged view) and
	// refuse if the ridge footprint is entirely on unloaded / absent components (A2).
	TArray<uint16> HeightData;
	if (!ReadEditLayerHeights(Landscape, LInfo, MinX, MinY, MaxX, MaxY, HeightData))
	{
		UE_LOG(LogTemp, Warning, TEXT("ULandscapeService::CreateRidge: region (%d,%d)-(%d,%d) has no loaded landscape components — nothing written"),
			MinX, MinY, MaxX, MaxY);
		return false;
	}

	{
		for (int32 Y = 0; Y < SzY; Y++)
		{
			for (int32 X = 0; X < SzX; X++)
			{
				float WorldX = LocXY.X + static_cast<float>(MinX + X) * ScaleV.X;
				float WorldY = LocXY.Y + static_cast<float>(MinY + Y) * ScaleV.Y;

				// Point-to-segment distance
				FVector2D ToP(WorldX - StartX, WorldY - StartY);
				float Along = FVector2D::DotProduct(ToP, SpineN);
				float ClampedAlong = FMath::Clamp(Along, 0.0f, SpineLen);
				FVector2D Closest(StartX + SpineN.X * ClampedAlong, StartY + SpineN.Y * ClampedAlong);
				float PerpDist = FVector2D(WorldX - Closest.X, WorldY - Closest.Y).Size();

				if (PerpDist >= Width) continue;

				int32 Idx = Y * SzX + X;
				float CurWorldZ = LandscapeServiceV3::RawToWorldZ(HeightData[Idx], LocXY.Z, ScaleV.Z);
				float t = LandscapeServiceV3::PowerFalloff(PerpDist, Width, Sharpness);
				float Delta = Height * t;
				if (bAddNoise)
				{
					float NoiseVal = PerlinNoise2D(WorldX, WorldY, 0.0015f, 4, Seed);
					Delta += NoiseVal * NoiseAmplitude * t;
				}
				HeightData[Idx] = LandscapeServiceV3::WorldZToRaw(CurWorldZ + Delta, LocXY.Z, ScaleV.Z);
			}
		}

	}

	WriteHeightsToEditLayer(Landscape, LInfo, MinX, MinY, MaxX, MaxY, HeightData.GetData());

	UpdateLandscapeAfterHeightEdit(Landscape);
	return true;
}

bool ULandscapeService::CreatePlateau(
	const FString& LandscapeNameOrLabel,
	float CenterX, float CenterY,
	float Radius, float Height,
	float EdgeBlend)
{
	ALandscape* Landscape = FindLandscapeByIdentifier(LandscapeNameOrLabel);
	if (!Landscape) return false;

	ULandscapeInfo* LInfo = Landscape->GetLandscapeInfo();
	if (!LInfo) return false;

	float TotalRadius = Radius + EdgeBlend;

	FScopedTransaction Transaction(NSLOCTEXT("LandscapeService", "CreatePlateau", "Create Plateau"));

	bool bOk = LandscapeServiceV3::ApplyRadialDelta(Landscape, LInfo, CenterX, CenterY, TotalRadius,
		[&](float WorldDist, float /*CurZ*/) -> float
		{
			if (WorldDist <= Radius) return Height;
			// EdgeBlend zone: smooth step from Height to 0
			float t = 1.0f - (WorldDist - Radius) / FMath::Max(EdgeBlend, 0.001f);
			t = FMath::Clamp(t, 0.0f, 1.0f);
			t = t * t * (3.0f - 2.0f * t); // smoothstep
			return Height * t;
		},
		TEXT("CreatePlateau"));

	if (bOk) UpdateLandscapeAfterHeightEdit(Landscape);
	return bOk;
}

bool ULandscapeService::ApplyErosion(
	const FString& LandscapeNameOrLabel,
	float CenterX, float CenterY,
	float Radius,
	int32 Iterations,
	float Strength,
	int32 Seed)
{
	ALandscape* Landscape = FindLandscapeByIdentifier(LandscapeNameOrLabel);
	if (!Landscape) return false;

	ULandscapeInfo* LInfo = Landscape->GetLandscapeInfo();
	if (!LInfo) return false;

	FVector LocXY  = Landscape->GetActorLocation();
	FVector ScaleV = Landscape->GetActorScale3D();

	int32 LandMinX, LandMinY, LandMaxX, LandMaxY;
	if (!LInfo->GetLandscapeExtent(LandMinX, LandMinY, LandMaxX, LandMaxY)) return false;

	float LocalCX = (CenterX - LocXY.X) / ScaleV.X;
	float LocalCY = (CenterY - LocXY.Y) / ScaleV.Y;
	float LocalR  = Radius / FMath::Max(ScaleV.X, 0.001f);

	int32 MinX = FMath::Max(LandMinX, FMath::FloorToInt(LocalCX - LocalR));
	int32 MinY = FMath::Max(LandMinY, FMath::FloorToInt(LocalCY - LocalR));
	int32 MaxX = FMath::Min(LandMaxX, FMath::CeilToInt (LocalCX + LocalR));
	int32 MaxY = FMath::Min(LandMaxY, FMath::CeilToInt (LocalCY + LocalR));
	if (MinX > MaxX || MinY > MaxY) return false;

	int32 SzX = MaxX - MinX + 1;
	int32 SzY = MaxY - MinY + 1;

	FScopedTransaction Transaction(NSLOCTEXT("LandscapeService", "ApplyErosionV3", "Apply Erosion"));

	// Read the SOURCE heights of the edit layer we are about to write (not the merged view) and
	// refuse if the region is entirely on unloaded / absent components (A2).
	TArray<uint16> HeightData;
	if (!ReadEditLayerHeights(Landscape, LInfo, MinX, MinY, MaxX, MaxY, HeightData))
	{
		UE_LOG(LogTemp, Warning, TEXT("ULandscapeService::ApplyErosion: region (%d,%d)-(%d,%d) has no loaded landscape components — nothing written"),
			MinX, MinY, MaxX, MaxY);
		return false;
	}

	{
		// Thermal erosion: iteratively move material from steep to adjacent lower cells
		int32 Passes = FMath::Max(1, Iterations / 100);
		float TalusThreshold = 4.0f * Strength; // in uint16 units

		FRandomStream Rand(Seed);

		for (int32 Pass = 0; Pass < Passes; Pass++)
		{
			TArray<uint16> Temp = HeightData;

			for (int32 Y = 1; Y < SzY - 1; Y++)
			{
				for (int32 X = 1; X < SzX - 1; X++)
				{
					// Only process vertices within the circular region
					float VertX = static_cast<float>(MinX + X);
					float VertY = static_cast<float>(MinY + Y);
					float Dist  = FMath::Sqrt(FMath::Square(VertX - LocalCX) + FMath::Square(VertY - LocalCY));
					if (Dist >= LocalR) continue;

					float EdgeFalloff = LandscapeServiceV3::CosFalloff(Dist, LocalR);

					float h = static_cast<float>(HeightData[Y * SzX + X]);

					// Neighbors (4-connected)
					int32 NbrsIdx[4] = {
						(Y - 1) * SzX + X,
						(Y + 1) * SzX + X,
						Y * SzX + (X - 1),
						Y * SzX + (X + 1)
					};

					float MinNeighbor = h;
					int32 MinIdx = -1;
					for (int32 k = 0; k < 4; k++)
					{
						float nh = static_cast<float>(HeightData[NbrsIdx[k]]);
						if (nh < MinNeighbor) { MinNeighbor = nh; MinIdx = k; }
					}

					float Diff = h - MinNeighbor;
					if (MinIdx >= 0 && Diff > TalusThreshold)
					{
						float Transfer = (Diff - TalusThreshold) * 0.5f * EdgeFalloff;
						Temp[Y * SzX + X]       = static_cast<uint16>(FMath::Clamp(FMath::RoundToInt(h - Transfer), 0, 65535));
						Temp[NbrsIdx[MinIdx]]   = static_cast<uint16>(FMath::Clamp(FMath::RoundToInt(MinNeighbor + Transfer), 0, 65535));
					}
				}
			}

			HeightData = MoveTemp(Temp);
		}

	}

	WriteHeightsToEditLayer(Landscape, LInfo, MinX, MinY, MaxX, MaxY, HeightData.GetData());

	UpdateLandscapeAfterHeightEdit(Landscape);
	UE_LOG(LogTemp, Log, TEXT("ULandscapeService::ApplyErosion: %d passes applied at (%.0f,%.0f) r=%.0f"), Iterations/100, CenterX, CenterY, Radius);
	return true;
}

bool ULandscapeService::CreateCrater(
	const FString& LandscapeNameOrLabel,
	float CenterX, float CenterY,
	float Radius, float Depth,
	float RimHeight)
{
	ALandscape* Landscape = FindLandscapeByIdentifier(LandscapeNameOrLabel);
	if (!Landscape) return false;

	ULandscapeInfo* LInfo = Landscape->GetLandscapeInfo();
	if (!LInfo) return false;

	float TotalRadius = Radius * 1.3f; // rim extends beyond crater bowl

	FScopedTransaction Transaction(NSLOCTEXT("LandscapeService", "CreateCrater", "Create Crater"));

	bool bOk = LandscapeServiceV3::ApplyRadialDelta(Landscape, LInfo, CenterX, CenterY, TotalRadius,
		[&](float WorldDist, float /*CurZ*/) -> float
		{
			float t = WorldDist / Radius; // 0=centre, 1=rim edge, >1=outside
			if (t <= 1.0f)
			{
				// Bowl: deepest at t=0, 0 at t=1
				float BowlT = 1.0f - t * t;
				float RimT  = LandscapeServiceV3::CosFalloff(FMath::Abs(t - 0.85f) * Radius, Radius * 0.2f);
				return -Depth * BowlT + RimHeight * RimT;
			}
			else
			{
				// Outer rim taper
				float TaperT = LandscapeServiceV3::CosFalloff(WorldDist - Radius, Radius * 0.3f);
				return RimHeight * TaperT;
			}
		},
		TEXT("CreateCrater"));

	if (bOk) UpdateLandscapeAfterHeightEdit(Landscape);
	return bOk;
}

bool ULandscapeService::CreateTerraces(
	const FString& LandscapeNameOrLabel,
	float CenterX, float CenterY,
	float Radius,
	int32 NumTerraces,
	float Smoothness)
{
	ALandscape* Landscape = FindLandscapeByIdentifier(LandscapeNameOrLabel);
	if (!Landscape) return false;

	ULandscapeInfo* LInfo = Landscape->GetLandscapeInfo();
	if (!LInfo) return false;

	FVector LocXY  = Landscape->GetActorLocation();
	FVector ScaleV = Landscape->GetActorScale3D();

	int32 LandMinX, LandMinY, LandMaxX, LandMaxY;
	if (!LInfo->GetLandscapeExtent(LandMinX, LandMinY, LandMaxX, LandMaxY)) return false;

	float LocalCX = (CenterX - LocXY.X) / ScaleV.X;
	float LocalCY = (CenterY - LocXY.Y) / ScaleV.Y;
	float LocalR  = Radius / FMath::Max(ScaleV.X, 0.001f);

	int32 MinX = FMath::Max(LandMinX, FMath::FloorToInt(LocalCX - LocalR));
	int32 MinY = FMath::Max(LandMinY, FMath::FloorToInt(LocalCY - LocalR));
	int32 MaxX = FMath::Min(LandMaxX, FMath::CeilToInt (LocalCX + LocalR));
	int32 MaxY = FMath::Min(LandMaxY, FMath::CeilToInt (LocalCY + LocalR));
	if (MinX > MaxX || MinY > MaxY) return false;

	int32 SzX = MaxX - MinX + 1;
	int32 SzY = MaxY - MinY + 1;

	FScopedTransaction Transaction(NSLOCTEXT("LandscapeService", "CreateTerraces", "Create Terraces"));

	// Read the SOURCE heights of the edit layer we are about to write (not the merged view) and
	// refuse if the region is entirely on unloaded / absent components (A2).
	TArray<uint16> HeightData;
	if (!ReadEditLayerHeights(Landscape, LInfo, MinX, MinY, MaxX, MaxY, HeightData))
	{
		UE_LOG(LogTemp, Warning, TEXT("ULandscapeService::CreateTerraces: region (%d,%d)-(%d,%d) has no loaded landscape components — nothing written"),
			MinX, MinY, MaxX, MaxY);
		return false;
	}

	{
		// Find height range in region to determine terrace step size
		float MinH = FLT_MAX, MaxH = -FLT_MAX;
		for (int32 Y = 0; Y < SzY; Y++)
		{
			for (int32 X = 0; X < SzX; X++)
			{
				float VertX = static_cast<float>(MinX + X);
				float VertY = static_cast<float>(MinY + Y);
				float Dist  = FMath::Sqrt(FMath::Square(VertX - LocalCX) + FMath::Square(VertY - LocalCY));
				if (Dist >= LocalR) continue;

				float WorldZ = LandscapeServiceV3::RawToWorldZ(HeightData[Y * SzX + X], LocXY.Z, ScaleV.Z);
				MinH = FMath::Min(MinH, WorldZ);
				MaxH = FMath::Max(MaxH, WorldZ);
			}
		}

		if (MaxH <= MinH || NumTerraces < 1) return false;

		float StepH = (MaxH - MinH) / static_cast<float>(NumTerraces);

		for (int32 Y = 0; Y < SzY; Y++)
		{
			for (int32 X = 0; X < SzX; X++)
			{
				float VertX = static_cast<float>(MinX + X);
				float VertY = static_cast<float>(MinY + Y);
				float Dist  = FMath::Sqrt(FMath::Square(VertX - LocalCX) + FMath::Square(VertY - LocalCY));
				if (Dist >= LocalR) continue;

				float EdgeFalloff = LandscapeServiceV3::CosFalloff(Dist, LocalR);
				if (EdgeFalloff < 0.01f) continue;

				int32 Idx = Y * SzX + X;
				float WorldZ   = LandscapeServiceV3::RawToWorldZ(HeightData[Idx], LocXY.Z, ScaleV.Z);
				float Normalised = (WorldZ - MinH) / (MaxH - MinH); // [0,1]

				// Quantize to terrace
				float TerracedN  = FMath::FloorToFloat(Normalised * NumTerraces) / NumTerraces;
				// Add fractional smoothness within each terrace
				float Frac = FMath::Fmod(Normalised * NumTerraces, 1.0f);
				float SmoothedFrac = Smoothness * Frac / NumTerraces;
				float NewNormalised = TerracedN + SmoothedFrac;
				float NewWorldZ = MinH + NewNormalised * (MaxH - MinH);

				// Blend toward terraced value based on distance from centre
				float Blended = FMath::Lerp(WorldZ, NewWorldZ, EdgeFalloff);
				HeightData[Idx] = LandscapeServiceV3::WorldZToRaw(Blended, LocXY.Z, ScaleV.Z);
			}
		}

	}

	WriteHeightsToEditLayer(Landscape, LInfo, MinX, MinY, MaxX, MaxY, HeightData.GetData());

	UpdateLandscapeAfterHeightEdit(Landscape);
	return true;
}

bool ULandscapeService::BlendTerrainFeatures(
	const FString& LandscapeNameOrLabel,
	float CenterX, float CenterY,
	float Radius,
	float BlendWeight)
{
	ALandscape* Landscape = FindLandscapeByIdentifier(LandscapeNameOrLabel);
	if (!Landscape) return false;

	ULandscapeInfo* LInfo = Landscape->GetLandscapeInfo();
	if (!LInfo) return false;

	FVector LocXY  = Landscape->GetActorLocation();
	FVector ScaleV = Landscape->GetActorScale3D();

	int32 LandMinX, LandMinY, LandMaxX, LandMaxY;
	if (!LInfo->GetLandscapeExtent(LandMinX, LandMinY, LandMaxX, LandMaxY)) return false;

	float LocalCX = (CenterX - LocXY.X) / ScaleV.X;
	float LocalCY = (CenterY - LocXY.Y) / ScaleV.Y;
	float LocalR  = Radius / FMath::Max(ScaleV.X, 0.001f);

	// Add 1 vertex border for neighbour sampling
	int32 MinX = FMath::Max(LandMinX, FMath::FloorToInt(LocalCX - LocalR) - 1);
	int32 MinY = FMath::Max(LandMinY, FMath::FloorToInt(LocalCY - LocalR) - 1);
	int32 MaxX = FMath::Min(LandMaxX, FMath::CeilToInt (LocalCX + LocalR) + 1);
	int32 MaxY = FMath::Min(LandMaxY, FMath::CeilToInt (LocalCY + LocalR) + 1);
	if (MinX > MaxX || MinY > MaxY) return false;

	int32 SzX = MaxX - MinX + 1;
	int32 SzY = MaxY - MinY + 1;

	FScopedTransaction Transaction(NSLOCTEXT("LandscapeService", "BlendTerrainFeatures", "Blend Terrain"));

	// Read the SOURCE heights of the edit layer we are about to write (not the merged view) and
	// refuse if the region is entirely on unloaded / absent components (A2).
	TArray<uint16> HeightData;
	if (!ReadEditLayerHeights(Landscape, LInfo, MinX, MinY, MaxX, MaxY, HeightData))
	{
		UE_LOG(LogTemp, Warning, TEXT("ULandscapeService::BlendTerrainFeatures: region (%d,%d)-(%d,%d) has no loaded landscape components — nothing written"),
			MinX, MinY, MaxX, MaxY);
		return false;
	}

	TArray<uint16> Smoothed;

	{
		Smoothed = HeightData;

		// 3x3 box average
		for (int32 Y = 1; Y < SzY - 1; Y++)
		{
			for (int32 X = 1; X < SzX - 1; X++)
			{
				float VertX = static_cast<float>(MinX + X);
				float VertY = static_cast<float>(MinY + Y);
				float Dist  = FMath::Sqrt(FMath::Square(VertX - LocalCX) + FMath::Square(VertY - LocalCY));
				if (Dist >= LocalR) continue;

				float EdgeFalloff = LandscapeServiceV3::CosFalloff(Dist, LocalR);
				float EffectiveBlend = BlendWeight * EdgeFalloff;

				float Sum = 0.0f;
				for (int32 DY = -1; DY <= 1; DY++)
					for (int32 DX = -1; DX <= 1; DX++)
						Sum += static_cast<float>(HeightData[(Y + DY) * SzX + (X + DX)]);

				float Avg = Sum / 9.0f;
				float Original = static_cast<float>(HeightData[Y * SzX + X]);
				float Blended = FMath::Lerp(Original, Avg, EffectiveBlend);
				Smoothed[Y * SzX + X] = static_cast<uint16>(FMath::Clamp(FMath::RoundToInt(Blended), 0, 65535));
			}
		}

	}

	WriteHeightsToEditLayer(Landscape, LInfo, MinX, MinY, MaxX, MaxY, Smoothed.GetData());

	UpdateLandscapeAfterHeightEdit(Landscape);
	return true;
}

// =================================================================================================
// Reflected forms (Python and MCP) of the functions that hand their result back through a reference.
// Epic's ToolsetRegistry publishes an output reference parameter as a required INPUT of the MCP tool
// and returns only the return value, so each of these returns its result instead, and fails the way
// Epic's own toolsets do: with a script error (a Python exception, an MCP tool error). Issue #687.
// =================================================================================================

FLandscapeInfo_Custom ULandscapeService::GetLandscapeInfo(const FString& LandscapeNameOrLabel)
{
	FLandscapeInfo_Custom Result;
	const VibeUE::FToolFailureLog FailureLog;
	if (!GetLandscapeInfo(LandscapeNameOrLabel, Result))
	{
		VibeUE::RaiseToolError(TEXT("GetLandscapeInfo"), FString::Printf(TEXT("no landscape named or labelled '%s' was found in the editor level"), *LandscapeNameOrLabel), FailureLog);
	}
	return Result;
}

// =================================================================
// Nanite
// =================================================================

FLandscapeNaniteResult ULandscapeService::SetNaniteLandscape(
	const FString& LandscapeNameOrLabel,
	bool bEnable,
	bool bForceRebuild,
	bool bSkirt,
	int32 NaniteLODIndex)
{
	FLandscapeNaniteResult Result;
	const auto Fail = [&Result](const FString& Reason) { Result.ErrorMessage = Reason; return Result; };

	if (!IsInGameThread() || !GEditor || GEditor->PlayWorld)
	{
		return Fail(TEXT("Requires the Editor game thread with PIE stopped."));
	}
	FString UnavailableReason;
	ALandscape* Landscape = FindLandscapeByIdentifier(LandscapeNameOrLabel, nullptr, &UnavailableReason);
	if (!Landscape)
	{
		return Fail(UnavailableReason.IsEmpty() ? FString::Printf(TEXT("Landscape '%s' not found."), *LandscapeNameOrLabel) : UnavailableReason);
	}
	ULandscapeInfo* Info = Landscape->GetLandscapeInfo();
	UWorld* World = Landscape->GetWorld();
	ULandscapeSubsystem* Subsystem = World ? World->GetSubsystem<ULandscapeSubsystem>() : nullptr;
	if (!Info || !Subsystem || !Info->AreAllComponentsRegistered())
	{
		return Fail(TEXT("The landscape is not fully registered in the editor world."));
	}

	// A property edit re-registers the actor, and the live rebuild it would start asserts because the proxy is not registered
	// with the landscape subsystem at that moment. Build explicitly afterwards instead.
	IConsoleVariable* LiveRebuild = IConsoleManager::Get().FindConsoleVariable(TEXT("landscape.Nanite.LiveRebuildOnModification"));
	const int32 OldLiveRebuild = LiveRebuild ? LiveRebuild->GetInt() : 0;
	if (OldLiveRebuild != 0)
	{
		LiveRebuild->SetWithCurrentPriority(0);
	}

	const auto SetProperty = [Landscape](FProperty* Property, TFunctionRef<void()> Apply)
	{
		Landscape->PreEditChange(Property);
		Apply();
		FPropertyChangedEvent Event(Property, EPropertyChangeType::ValueSet);
		Landscape->PostEditChangeProperty(Event);
	};
	const auto SetBool = [&](const TCHAR* Name, bool bValue)
	{
		FBoolProperty* Property = FindFProperty<FBoolProperty>(ALandscapeProxy::StaticClass(), Name);
		if (Property && Property->GetPropertyValue_InContainer(Landscape) != bValue)
		{
			SetProperty(Property, [&]() { Property->SetPropertyValue_InContainer(Landscape, bValue); });
		}
	};

	{
		const FScopedTransaction Transaction(NSLOCTEXT("VibeUE", "SetNaniteLandscape", "Set Nanite Landscape"));
		Landscape->Modify();
		if (bEnable)
		{
			FIntProperty* LODProperty = FindFProperty<FIntProperty>(ALandscapeProxy::StaticClass(), TEXT("NaniteLODIndex"));
			if (LODProperty && LODProperty->GetPropertyValue_InContainer(Landscape) != NaniteLODIndex)
			{
				SetProperty(LODProperty, [&]() { LODProperty->SetPropertyValue_InContainer(Landscape, NaniteLODIndex); });
			}
			SetBool(TEXT("bNaniteSkirtEnabled"), bSkirt);
		}
		SetBool(TEXT("bEnableNanite"), bEnable);
	}
	if (OldLiveRebuild != 0)
	{
		LiveRebuild->SetWithCurrentPriority(OldLiveRebuild);
	}

	if (bEnable)
	{
		const double Start = FPlatformTime::Seconds();
		TArray<ALandscapeProxy*> ToBuild = { Landscape };
		const UE::Landscape::EBuildFlags Flags = bForceRebuild
			? UE::Landscape::EBuildFlags::ForceRebuild | UE::Landscape::EBuildFlags::WriteFinalLog
			: UE::Landscape::EBuildFlags::WriteFinalLog;
		Subsystem->BuildNanite(Flags, MakeArrayView(ToBuild));
		Result.BuildSeconds = FPlatformTime::Seconds() - Start;
	}

	Result.bNaniteEnabled = Landscape->IsNaniteEnabled();
	Info->ForEachLandscapeProxy([&Result](ALandscapeProxy* Proxy)
	{
		++Result.TotalProxies;
		if (Proxy->IsNaniteMeshUpToDate())
		{
			++Result.UpToDateProxies;
		}
		TInlineComponentArray<ULandscapeNaniteComponent*> NaniteComponents(Proxy);
		for (const ULandscapeNaniteComponent* Component : NaniteComponents)
		{
			++Result.NumNaniteComponents;
			if (const UStaticMesh* Mesh = Component->GetStaticMesh())
			{
				Result.NumNaniteTriangles += Mesh->GetNumNaniteTriangles();
			}
		}
		return true;
	});

	Result.bSuccess = Result.bNaniteEnabled == bEnable
		&& (bEnable ? Result.UpToDateProxies == Result.TotalProxies && Result.NumNaniteComponents > 0 : Result.NumNaniteComponents == 0);
	if (!Result.bSuccess)
	{
		Result.ErrorMessage = TEXT("The landscape's Nanite state does not match the request; see LogLandscape.");
	}
	return Result;
}

bool ULandscapeService::BuildLandscapeGrassMaps(bool bForceRebuild)
{
	if (!IsInGameThread() || !GEditor || GEditor->PlayWorld)
	{
		return false;
	}
	UE::Landscape::BuildGrassMaps(bForceRebuild
		? UE::Landscape::EBuildFlags::ForceRebuild | UE::Landscape::EBuildFlags::WriteFinalLog
		: UE::Landscape::EBuildFlags::WriteFinalLog);
	return true;
}
