// Copyright Buckley Builds LLC 2026 All Rights Reserved.

#pragma once

#include "CoreMinimal.h"
#include "ToolsetRegistry/ToolsetDefinition.h"
#include "AssetRegistry/AssetData.h"
#include "UAssetDiscoveryService.generated.h"

/** Outcome of importing a mesh into a fresh project folder. Paths survive partial failure. */
USTRUCT(BlueprintType)
struct FFreshMeshImportResult
{
	GENERATED_BODY()

	UPROPERTY(BlueprintReadOnly, Category="Assets")
	bool bSuccess = false;

	UPROPERTY(BlueprintReadOnly, Category="Assets")
	FString MainAsset;

	UPROPERTY(BlueprintReadOnly, Category="Assets")
	TArray<FString> CreatedAssets;

	/** Materials assigned to imported meshes which were not created by this import. */
	UPROPERTY(BlueprintReadOnly, Category="Assets")
	TArray<FString> ExternalMaterials;

	UPROPERTY(BlueprintReadOnly, Category="Assets")
	FString ErrorMessage;
};

/** One asset an ImportAssetWithOptions call created or replaced, with the settings it ended with */
USTRUCT(BlueprintType)
struct FVibeUEImportedAsset
{
	GENERATED_BODY()

	/** Object path (/Game/Props/SM_Crate.SM_Crate) */
	UPROPERTY(BlueprintReadWrite, Category = "Assets")
	FString Path;

	/** Class name: StaticMesh, SkeletalMesh, Texture2D, MaterialInstanceConstant, Skeleton, PhysicsAsset, ... */
	UPROPERTY(BlueprintReadWrite, Category = "Assets")
	FString AssetClass;

	/**
	 * Effective settings read from the asset after the import and the asset overrides, as "Name=Value". A static
	 * mesh: LODs (source LODs), Nanite, LODGroup, RecomputeNormals (LOD 0), Materials. A skeletal mesh: LODs, Nanite,
	 * RecomputeNormals (LOD 0), Skeleton, PhysicsAsset, Materials. A texture: SRGB, CompressionSettings, LODGroup,
	 * FlipGreenChannel. A material instance: Parent. Other classes: none.
	 */
	UPROPERTY(BlueprintReadWrite, Category = "Assets")
	TArray<FString> Settings;
};

/** Result of ImportAssetWithOptions */
USTRUCT(BlueprintType)
struct FVibeUEImportReport
{
	GENERATED_BODY()

	/**
	 * True when the import ran, its main asset is in DestinationFolder, every matched asset override applied and
	 * every asset in Assets was saved. Unmatched asset overrides (UnmatchedAssetOverrides) do not prevent success.
	 */
	UPROPERTY(BlueprintReadWrite, Category = "Assets")
	bool bSuccess = false;

	/** The asset the file is (the mesh over its materials, skeleton and physics asset), as ImportAsset returns it */
	UPROPERTY(BlueprintReadWrite, Category = "Assets")
	FString MainAsset;

	/** "Interchange", "TextureFactory" (images: the same path ImportAsset takes) or "Factory" (a legacy importer) */
	UPROPERTY(BlueprintReadWrite, Category = "Assets")
	FString Importer;

	/**
	 * Every asset in DestinationFolder the import created or replaced, also on a failure after the import
	 * (IMPORT_FAILED, OVERRIDE_FAILED, SAVE_FAILED)
	 */
	UPROPERTY(BlueprintReadWrite, Category = "Assets")
	TArray<FVibeUEImportedAsset> Assets;

	/**
	 * Objects the importer reported whose package (after redirectors) is outside DestinationFolder: excluded from
	 * Assets and from this call's overrides and saves. The importer itself may still have changed them.
	 */
	UPROPERTY(BlueprintReadWrite, Category = "Assets")
	TArray<FString> OutsideAssets;

	/** Each pipeline override as set, read back: "<pipeline>.<path>=<value>" */
	UPROPERTY(BlueprintReadWrite, Category = "Assets")
	TArray<FString> AppliedPipelineOverrides;

	/** Each asset override as set, read back from the asset: "<asset object path>:<path>=<value>" */
	UPROPERTY(BlueprintReadWrite, Category = "Assets")
	TArray<FString> AppliedAssetOverrides;

	/** Asset overrides whose class matched none of the imported assets (not an error) */
	UPROPERTY(BlueprintReadWrite, Category = "Assets")
	TArray<FString> UnmatchedAssetOverrides;

	/** True when every asset in Assets was saved */
	UPROPERTY(BlueprintReadWrite, Category = "Assets")
	bool bSaved = false;

	/**
	 * Empty on success, else INVALID_ARGUMENTS, REFUSED, BAD_OVERRIDE or NOT_INTERCHANGE (refused: nothing was
	 * imported), or IMPORT_FAILED (including a main asset that is unresolved or outside DestinationFolder, and a
	 * reported path in DestinationFolder that resolves to no object),
	 * OVERRIDE_FAILED or SAVE_FAILED (Assets lists what the import made in DestinationFolder, and what the import
	 * replaced stays changed in memory; saves run one asset at a time with no rollback, so on SAVE_FAILED assets
	 * saved before the failing one are already on disk)
	 */
	UPROPERTY(BlueprintReadWrite, Category = "Assets")
	FString ErrorCode;

	/** Why the call refused or failed, naming the override, asset or file; empty on success */
	UPROPERTY(BlueprintReadWrite, Category = "Assets")
	FString ErrorMessage;
};

/**
 * Result of DeleteAssetUnattended.
 *
 * The function used to return bool with OutReferencers/OutError out-params, and Python maps a
 * false bool return to None, which dropped the referencers AND the reason on every refusal — the
 * exact information the caller needs to recover. A struct return always survives to Python.
 */
USTRUCT(BlueprintType)
struct FUnattendedDeleteResult
{
	GENERATED_BODY()

	/** True only when the asset is gone: out of memory and the registry, and its package file off disk if it had one. */
	UPROPERTY(BlueprintReadWrite, Category = "Assets")
	bool bSuccess = false;

	/** Package paths / object names that referenced the asset (filled on refusal AND on a forced delete). */
	UPROPERTY(BlueprintReadWrite, Category = "Assets")
	TArray<FString> Referencers;

	/** Human-readable reason when the delete did not happen; empty on success. */
	UPROPERTY(BlueprintReadWrite, Category = "Assets")
	FString ErrorMessage;

	/**
	 * Machine-readable refusal code. "TRANSACTION_OPEN": an editor transaction is still open, so nothing
	 * was deleted. "FILE_NOT_REMOVED": the engine delete ran but the package file is still on disk. Empty on success
	 * and on the older refusal paths (empty path, not found, read-only, referenced, native GC root),
	 * which ErrorMessage describes.
	 */
	UPROPERTY(BlueprintReadWrite, Category = "Assets")
	FString ErrorCode;

	/** True when the asset's package file existed on disk before the delete and is gone after it. */
	UPROPERTY(BlueprintReadWrite, Category = "Assets")
	bool bFileRemoved = false;

	/**
	 * What happened to the package FILE: "removed", "never_on_disk" (an in-memory asset that was never
	 * saved, so there was no file to remove), "still_on_disk" (bSuccess is false, ErrorCode
	 * FILE_NOT_REMOVED), or empty when the call refused before deleting anything.
	 */
	UPROPERTY(BlueprintReadWrite, Category = "Assets")
	FString FileStatus;

	/**
	 * True when the editor's undo history was reset across the engine delete call: the undo queue held at
	 * least one transaction before ForceDeleteObjects and none after (the engine resets it whenever undo is
	 * the asset's only holder). Earlier edits can no longer be undone. Reported on EVERY return after the
	 * delete call, failures included (bSuccess false, e.g. FILE_NOT_REMOVED); false on refusals before it.
	 */
	UPROPERTY(BlueprintReadWrite, Category = "Assets")
	bool bUndoBufferReset = false;

	/**
	 * Human-readable note, set whenever there is something to say about the undo history or the delete
	 * outcome, on success or failure (e.g. that the undo history was reset, or that an undo-held asset's
	 * history was NOT reset); empty otherwise. Errors themselves go in ErrorMessage.
	 */
	UPROPERTY(BlueprintReadWrite, Category = "Assets")
	FString Message;
};

/**
 * What one source -> destination pair of MoveAssetsClean / CheckMovedAsset ended as, read back from the registry, the
 * disk and memory instead of trusting AssetTools.rename_assets' bare True.
 */
USTRUCT(BlueprintType)
struct FVibeUEAssetMoveEntry
{
	GENERATED_BODY()

	/** Source package path (/Game/Folder/Asset), as resolved from the argument */
	UPROPERTY(BlueprintReadWrite, Category = "Assets")
	FString Source;

	/** Destination package path (/Game/NewFolder/NewName) */
	UPROPERTY(BlueprintReadWrite, Category = "Assets")
	FString Destination;

	/**
	 * "moved": the asset is at Destination and nothing of it is left at Source (no file, no registry entry, nothing live
	 * in memory). "redirector_left": an ObjectRedirector is still at Source (a referencer could not be re-saved, e.g. a
	 * read-only file; RedirectorReferencers lists them). "twin_left": a real asset (not a redirector) is still at Source
	 * beside the one at Destination: a live object held it during the move and the engine copied it. "failed": nothing
	 * usable arrived at Destination. "refused": the call refused before moving anything (Message says why).
	 * "not_attempted": another pair was refused, so this one was not moved either.
	 */
	UPROPERTY(BlueprintReadWrite, Category = "Assets")
	FString Status;

	/** Class of the asset at Destination after the move ("" when there is none) */
	UPROPERTY(BlueprintReadWrite, Category = "Assets")
	FString DestinationClass;

	/** True when a package file is still on disk at Source */
	UPROPERTY(BlueprintReadWrite, Category = "Assets")
	bool bSourceFileOnDisk = false;

	/** Classes the asset registry lists at Source after the move (after a rescan of the file when there is one) */
	UPROPERTY(BlueprintReadWrite, Category = "Assets")
	TArray<FString> SourceClasses;

	/** Packages that still reference Source (they hold the redirector in place) */
	UPROPERTY(BlueprintReadWrite, Category = "Assets")
	TArray<FString> RedirectorReferencers;

	/**
	 * True when the Source package was dirty in memory with a twin in it and its dirty flag was cleared, so that a later
	 * save-all cannot write the stale twin back over the move. The package is never saved by this service.
	 */
	UPROPERTY(BlueprintReadWrite, Category = "Assets")
	bool bSourceDirtyFlagCleared = false;

	/** What to do next for anything but "moved"; empty otherwise */
	UPROPERTY(BlueprintReadWrite, Category = "Assets")
	FString Message;
};

/** Result of MoveAssetsClean: one entry per pair, plus the engine's own answer for comparison */
USTRUCT(BlueprintType)
struct FVibeUEMoveAssetsResult
{
	GENERATED_BODY()

	/** True only when every pair ended "moved" */
	UPROPERTY(BlueprintReadWrite, Category = "Assets")
	bool bSuccess = false;

	/** What IAssetTools::RenameAssets returned (true does not mean the move is clean; Entries do) */
	UPROPERTY(BlueprintReadWrite, Category = "Assets")
	bool bEngineRenameReturned = false;

	UPROPERTY(BlueprintReadWrite, Category = "Assets")
	TArray<FVibeUEAssetMoveEntry> Entries;

	/** Redirectors the move left behind and then fixed up (deleted) */
	UPROPERTY(BlueprintReadWrite, Category = "Assets")
	int32 RedirectorsFixedUp = 0;

	/** Entries with Status "redirector_left" */
	UPROPERTY(BlueprintReadWrite, Category = "Assets")
	int32 RedirectorsLeft = 0;

	/** Entries with Status "twin_left" */
	UPROPERTY(BlueprintReadWrite, Category = "Assets")
	int32 TwinsLeft = 0;

	/** Maps loaded as assets after the call (GetResidentMaps): non-empty means the next level load can be fatal */
	UPROPERTY(BlueprintReadWrite, Category = "Assets")
	TArray<FString> ResidentMaps;

	/** "INVALID_ARGUMENTS", "TRANSACTION_OPEN" or "REFUSED" when nothing was moved; empty otherwise */
	UPROPERTY(BlueprintReadWrite, Category = "Assets")
	FString ErrorCode;

	/** Why nothing was moved, or a summary of what was left; empty on a clean move */
	UPROPERTY(BlueprintReadWrite, Category = "Assets")
	FString ErrorMessage;
};

/** One LOD of a mesh's render data (a Nanite mesh: its fallback mesh) */
USTRUCT(BlueprintType)
struct FVibeUEMeshLodSummary
{
	GENERATED_BODY()

	UPROPERTY(BlueprintReadWrite, Category = "Assets")
	int32 Triangles = 0;

	UPROPERTY(BlueprintReadWrite, Category = "Assets")
	int32 Vertices = 0;

	/** Screen size this LOD starts at (the default, not a per-platform override): a static mesh's render data value
	 *  (the auto-computed one when auto compute is on), a skeletal mesh's LOD setting */
	UPROPERTY(BlueprintReadWrite, Category = "Assets")
	float ScreenSize = 0.0f;

	UPROPERTY(BlueprintReadWrite, Category = "Assets")
	int32 Sections = 0;
};

/** One material slot of a static or skeletal mesh */
USTRUCT(BlueprintType)
struct FVibeUEMeshSlotSummary
{
	GENERATED_BODY()

	UPROPERTY(BlueprintReadWrite, Category = "Assets")
	FString Slot;

	/** Object path of the slot's material, "None" when empty */
	UPROPERTY(BlueprintReadWrite, Category = "Assets")
	FString Material;
};

/** A one-screen summary of a static or skeletal mesh (#706): what agents ask of a mesh, without reading every
 *  property */
USTRUCT(BlueprintType)
struct FVibeUEMeshSummary
{
	GENERATED_BODY()

	UPROPERTY(BlueprintReadWrite, Category = "Assets")
	FString Mesh;

	/** Local bounding box (cm, rounded to 0.01): the editor's Approx Size is Max - Min */
	UPROPERTY(BlueprintReadWrite, Category = "Assets")
	FVector BoundsMin = FVector::ZeroVector;

	UPROPERTY(BlueprintReadWrite, Category = "Assets")
	FVector BoundsMax = FVector::ZeroVector;

	/** Static meshes only (false for a skeletal mesh) */
	UPROPERTY(BlueprintReadWrite, Category = "Assets")
	bool bAutoComputeLodScreenSize = false;

	UPROPERTY(BlueprintReadWrite, Category = "Assets")
	TArray<FVibeUEMeshLodSummary> Lods;

	UPROPERTY(BlueprintReadWrite, Category = "Assets")
	bool bNanite = false;

	/** Nanite triangles, 0 when Nanite is off. Read from the getter the asset registry's NaniteTriangles tag uses, so
	 *  equal to the tag once the mesh has finished building. A Nanite Assembly counts every placed copy of each part
	 *  (a skeletal assembly also its base mesh); its Lods describe the fallback mesh only */
	UPROPERTY(BlueprintReadWrite, Category = "Assets")
	int32 NaniteTriangles = 0;

	/** Nanite vertices, 0 when Nanite is off; the getter of the registry's NaniteVertices tag, counted like
	 *  NaniteTriangles */
	UPROPERTY(BlueprintReadWrite, Category = "Assets")
	int32 NaniteVertices = 0;

	/** Nanite settings that differ from the defaults, as "Name=Value" (e.g. "KeepPercentTriangles=0.500000") */
	UPROPERTY(BlueprintReadWrite, Category = "Assets")
	TArray<FString> NaniteSettings;

	UPROPERTY(BlueprintReadWrite, Category = "Assets")
	TArray<FVibeUEMeshSlotSummary> Slots;

	/** UseDefault, SimpleAndComplex, UseSimpleAsComplex or UseComplexAsSimple. The collision fields are empty for a
	 *  skeletal mesh, whose collision is its physics asset */
	UPROPERTY(BlueprintReadWrite, Category = "Assets")
	FString CollisionComplexity;

	UPROPERTY(BlueprintReadWrite, Category = "Assets")
	FString CollisionProfile;

	/** Simple collision shapes, e.g. "1 box, 3 convex"; "none" when the mesh has none */
	UPROPERTY(BlueprintReadWrite, Category = "Assets")
	FString SimpleCollision;
};

/**
 * One soft reference field of an asset (TSoftObjectPtr, TSoftClassPtr, FSoftObjectPath, FSoftClassPath), read as a
 * path (#763). The referenced object is never resolved or loaded to fill this in: the target columns come from the
 * asset registry and from objects that are already in memory.
 */
USTRUCT(BlueprintType)
struct FVibeUESoftReferenceField
{
	GENERATED_BODY()

	/**
	 * Where the field is, e.g. "Levels[2].Map", "Maps[0]", "ByName[\"Boss\"].Map", "Rows[\"Level2\"].Map" (a DataTable
	 * row). ReplaceSoftReferences takes it back as PropertyPath; on a data asset the same text is also a property path
	 * of Epic's ObjectToolset.GetProperties / SetProperties.
	 */
	UPROPERTY(BlueprintReadWrite, Category = "Assets")
	FString PropertyPath;

	/** "SoftObject" (TSoftObjectPtr), "SoftClass" (TSoftClassPtr), "SoftObjectPath" or "SoftClassPath" */
	UPROPERTY(BlueprintReadWrite, Category = "Assets")
	FString Kind;

	/**
	 * Class the property is declared to hold, as a class path (/Script/Engine.World); for a bare FSoftObjectPath /
	 * FSoftClassPath its AllowedClasses / MetaClass metadata, empty when it has none (any object).
	 */
	UPROPERTY(BlueprintReadWrite, Category = "Assets")
	FString DeclaredClass;

	/** True when the field holds no reference. Value is then "None" and the package / object columns are empty. */
	UPROPERTY(BlueprintReadWrite, Category = "Assets")
	bool bIsNull = false;

	/**
	 * The path the field holds, as it is in memory (/Game/Maps/L_A.L_A), "None" when null. Pass it back as
	 * ExpectedValue. The editor applies CoreRedirects and the ObjectRedirectors it knows to a soft path when its
	 * package loads, so this can differ from the bytes in the package file (which are not read here); RedirectsTo
	 * covers a redirect that is still pending.
	 */
	UPROPERTY(BlueprintReadWrite, Category = "Assets")
	FString Value;

	/** Package of the target (/Game/Maps/L_A) */
	UPROPERTY(BlueprintReadWrite, Category = "Assets")
	FString PackageName;

	/** Top-level object name in that package (L_A) */
	UPROPERTY(BlueprintReadWrite, Category = "Assets")
	FString ObjectName;

	/** Sub-object part of the path (PersistentLevel.Actor), empty for an asset reference */
	UPROPERTY(BlueprintReadWrite, Category = "Assets")
	FString SubPath;

	/**
	 * "null"; "found" (the asset registry lists the target, or it is an object in memory such as a native class);
	 * "redirected" (an ObjectRedirector is at the path, or a CoreRedirect maps a path nothing is at: RedirectsTo
	 * says where; rare, because the editor has usually applied the redirect to the value already);
	 * "missing" (nothing is there).
	 */
	UPROPERTY(BlueprintReadWrite, Category = "Assets")
	FString TargetStatus;

	/** Class path of the target as the registry has it (/Script/Engine.World); empty when null or missing */
	UPROPERTY(BlueprintReadWrite, Category = "Assets")
	FString TargetClass;

	/** Where the stored path resolves to when TargetStatus is "redirected" */
	UPROPERTY(BlueprintReadWrite, Category = "Assets")
	FString RedirectsTo;

	/** False for a field ReplaceSoftReferences cannot write (a map key, a set element); ReadOnlyReason says why */
	UPROPERTY(BlueprintReadWrite, Category = "Assets")
	bool bWritable = true;

	UPROPERTY(BlueprintReadWrite, Category = "Assets")
	FString ReadOnlyReason;
};

/** Result of ListSoftReferences */
USTRUCT(BlueprintType)
struct FVibeUESoftReferenceList
{
	GENERATED_BODY()

	/** Object path of the object whose properties were read (a Blueprint: its class default object) */
	UPROPERTY(BlueprintReadWrite, Category = "Assets")
	FString Asset;

	UPROPERTY(BlueprintReadWrite, Category = "Assets")
	FString AssetClass;

	/** The fields that passed the filters, in property order */
	UPROPERTY(BlueprintReadWrite, Category = "Assets")
	TArray<FVibeUESoftReferenceField> Fields;

	/** Soft reference fields in the asset before the filters */
	UPROPERTY(BlueprintReadWrite, Category = "Assets")
	int32 TotalFields = 0;

	/** True when Fields was cut at 500 entries, or the walk stopped at its object limit: narrow the filters */
	UPROPERTY(BlueprintReadWrite, Category = "Assets")
	bool bTruncated = false;

	/** What to know about this asset type (DataTable rows, Blueprint defaults); empty otherwise */
	UPROPERTY(BlueprintReadWrite, Category = "Assets")
	FString Note;
};

/** Result of ReplaceSoftReferences */
USTRUCT(BlueprintType)
struct FVibeUESoftReferenceReplaceResult
{
	GENERATED_BODY()

	/** True when the call did what was asked: every match was written, or (bPreview) the write would be accepted */
	UPROPERTY(BlueprintReadWrite, Category = "Assets")
	bool bSuccess = false;

	UPROPERTY(BlueprintReadWrite, Category = "Assets")
	bool bPreview = false;

	UPROPERTY(BlueprintReadWrite, Category = "Assets")
	FString Asset;

	/** Fields that matched PropertyPath and held ExpectedValue */
	UPROPERTY(BlueprintReadWrite, Category = "Assets")
	int32 MatchCount = 0;

	/** Fields written by this call: 0 on a preview and on every refusal */
	UPROPERTY(BlueprintReadWrite, Category = "Assets")
	int32 ChangedCount = 0;

	/** The matching fields as they were BEFORE the write (on STALE_EXPECTED_VALUE: what the named fields hold now) */
	UPROPERTY(BlueprintReadWrite, Category = "Assets")
	TArray<FVibeUESoftReferenceField> Matches;

	/** The value written, or that would be written: a full object path, or "None" */
	UPROPERTY(BlueprintReadWrite, Category = "Assets")
	FString NewValue;

	/** True when the asset's package is dirty after the call. Nothing is saved for you. */
	UPROPERTY(BlueprintReadWrite, Category = "Assets")
	bool bPackageDirty = false;

	/**
	 * Empty on success, else one of: "INVALID_ARGUMENTS", "ASSET_NOT_FOUND", "ASSET_IS_MAP", "BLUEPRINT_DEFAULTS",
	 * "PROPERTY_NOT_FOUND", "STALE_EXPECTED_VALUE", "AMBIGUOUS", "READ_ONLY_FIELD", "DESTINATION_NOT_FOUND",
	 * "DESTINATION_IS_REDIRECTOR", "DESTINATION_WRONG_CLASS". Nothing was written when it is set.
	 */
	UPROPERTY(BlueprintReadWrite, Category = "Assets")
	FString ErrorCode;

	/** What was wrong and what to pass instead; on success, a note when there is one (e.g. an unchecked sub-object) */
	UPROPERTY(BlueprintReadWrite, Category = "Assets")
	FString ErrorMessage;
};

/**
 * Asset Service - reimport, texture export, any-format import, and a dialog-free delete.
 *
 * Cut to the delta on the 5-9 branch. Use the engine for everything else:
 *  - find / load / save / move / duplicate / delete assets, folders, redirectors, referencers,
 *    dependencies: `EditorToolset.AssetToolset` (FindAssets / LoadAsset / SaveAsset / Move /
 *    Duplicate / Delete / Exists / CreateFolder / ListFolders / FixUpRedirectors / ReloadAsset /
 *    IsDirty / ValidateAssets / GetReferencers / GetDependencies / GetAssetClass)
 *  - importing ONE typed asset: ImportFile on the matching toolset --
 *    `EditorToolset.TextureToolset`, `StaticMeshToolset`, `SkeletalMeshToolset`,
 *    `SoundWaveToolset`, `DataTableToolset`, `CurveTableToolset`, `StringTableToolset`
 *  - a texture out as PNG, or read into the session: `EditorToolset.TextureToolset`
 *    (ExportPng / ReadTexture / GetSize)
 *  - Content Browser selection and navigation, and which assets are open in an editor:
 *    `EditorToolset.EditorAppToolset` (GetSelectedAssets -- this is what replaced VibeUE's
 *    content-browser-selection call -- SelectAssets / GetContentBrowserPath /
 *    SetContentBrowserPath / GetOpenAssets)
 *  - files on disk: `FileSystemToolset` (ReadTextFile / WriteTextFile / ListDirectory / DeleteFile)
 *
 * MeshSummary (an MCP tool) answers what agents ask of a static or skeletal mesh in one small result; Epic's
 * `EditorToolset.StaticMeshToolset` has the same numbers as one call each (GetBounds, GetLodCount, GetTriangleCount,
 * GetLodThresholds, GetMaterialSlots, IsNaniteMesh, GetCollisionComplexity) and nothing for Nanite settings or
 * simple-collision shapes. For a skeletal mesh, Epic's `SkeletalMeshEditor.SkeletalMeshEditorSubsystem` ListLODs tool
 * has the LOD numbers, but its Nanite counts have no direct Python getter (only the NaniteTriangles / NaniteVertices
 * asset registry tags).
 *
 * What is left besides is four calls. Two are MCP tools: ReimportAsset, because nothing in the engine
 * surface reimports an asset, and ExportTexture, because the engine's export is PNG-only while
 * this picks a registered exporter that accepts the texture (PNG, TGA, BMP, EXR, HDR, DDS, JPG).
 *
 * MoveAssetsClean and CheckMovedAsset (MCP tools, AB#273) move assets and READ THE RESULT BACK: Epic's AssetToolset
 * Move and AssetTools.rename_assets return success while leaving redirectors (unloaded referencing maps) or a twin
 * copy (an asset a live object held) at the old path; MoveAssetsClean fixes up the redirectors it caused and reports
 * every pair as moved / redirector_left / twin_left / failed.
 *
 * ListSoftReferences and ReplaceSoftReferences (MCP tools, #763) read and retarget the soft references a data asset or
 * DataTable holds, as paths: a Python read of a TSoftObjectPtr property loads its target, and a map loaded that way
 * stays resident. Epic's `EditorToolset.ObjectToolset` GetProperties / SetProperties read and write ONE field whose
 * path is known as a path too; they do not find the fields that reference a target, tell a soft reference from a
 * hard one, check the value being replaced, preview, count matches, or refuse a destination that does not exist.
 *
 * Two are DEMOTED -- no longer MCP tools, still callable from execute_python:
 *   path, err = unreal.AssetDiscoveryService.import_asset(
 *       "C:/Art/crate.fbx", "/Game/Props", "SM_Crate")        # any importable format, one call
 *   result = unreal.AssetDiscoveryService.delete_asset_unattended("/Game/Anim/AS_Temp", True)
 * import_asset takes an image, a mesh or anything else the editor imports without first choosing a
 * per-type toolset; delete_asset_unattended never raises the engine's referenced-asset modal, which
 * wedges the game thread of an unattended editor until the process is killed.
 */
UCLASS(BlueprintType)
class VIBEUE_API UAssetDiscoveryService : public UToolsetDefinition
{
	GENERATED_BODY()

public:
	/**
	 * Import a file from disk into the Content Browser and save it: an image as a Texture2D, a mesh (FBX, OBJ, glTF, ...)
	 * or any other format the editor's importers take as its asset. An existing asset of the same name is replaced,
	 * and so is any same-named asset in DestinationFolder that a multi-asset file brings along (an FBX's materials and
	 * textures), without a prompt: import such files into a folder of their own.
	 *
	 * Images use the texture factory's direct binary path (FactoryCreateBinary). Every other format goes
	 * through AssetTools' AssetImportTask, automated and synchronous. Its wait pumps the game thread's task queue,
	 * which asserts (RecursionGuard) only when the caller is itself a game-thread task; tool calls and
	 * execute_python_code are not, and a call from inside such a task is refused with a message.
	 *
	 * Image formats: png, jpg, jpeg, bmp, tga, dds, exr, hdr, tiff, tif, psd, pcx.
	 *
	 * @param SourceFilePath    - Absolute path to the file on disk
	 * @param DestinationFolder - Content Browser folder (e.g. "/Game/UI/Textures")
	 * @param AssetName         - Optional asset name; if empty, derived from the file name
	 * @param OutError          - Receives a human-readable error message on failure
	 * @return The created asset's object path (e.g. "/Game/UI/Textures/T_Foo.T_Foo"), or empty on failure. For a file
	 *         that brings several assets, the main one: the mesh over its materials, textures, skeleton and physics
	 *         asset (named AssetName when the importer used it; otherwise the importer's name is in the path)
	 *
	 * Example:
	 *   path, err = unreal.AssetDiscoveryService.import_asset("C:/Images/rocks.jpg", "/Game/UI/Textures", "T_Rocks")
	 *   path, err = unreal.AssetDiscoveryService.import_asset("C:/Art/crate.fbx", "/Game/Props", "SM_Crate")
	 */
	UFUNCTION(BlueprintCallable, Category = "VibeUE|Assets")
	static FString ImportAsset(
		const FString& SourceFilePath,
		const FString& DestinationFolder,
		const FString& AssetName,
		FString& OutError);

	/** Import FBX, OBJ or glTF into an empty /Game subfolder, with replacement disabled.
	 * Refuses occupied destinations, saves only newly created assets, and reports partial output on failure.
	 * Python-only on 5-9 (not an MCP tool), like ImportAsset: Epic's StaticMeshToolset / SkeletalMeshToolset
	 * ImportFile with bReplaceExisting false is the MCP route for a create-only import. */
	UFUNCTION(BlueprintCallable, Category="VibeUE|Assets")
	static FFreshMeshImportResult ImportMeshIntoFreshFolder(const FString& SourceFilePath, const FString& DestinationFolder);

	/**
	 * Delete an asset with NO dialog, for unattended agent sessions. The engine's
	 * EditorAssetLibrary.delete_asset pops a modal "asset is referenced" dialog when anything
	 * points at the asset, and an MCP-driven editor cannot answer it: the game thread stalls
	 * until someone force-kills the process. This function never asks. With
	 * bForceEvenIfReferenced it force-deletes and nulls every reference (the same thing the
	 * dialog's Force Delete button does); without it, a referenced asset is refused and the
	 * referencers are returned so the caller can decide.
	 *
	 * IMPLEMENTATION: the refusal DECISION is a strictly NON-MUTATING, conservative native-root check.
	 * It clears the Blueprint action database (harmless; mirrors the engine's OnAssetsPreDelete handler),
	 * collects garbage, then runs ObjectTools::GatherObjectReferencersForDeletion with default flags to
	 * see who holds the asset — WITHOUT replacing any references first. It refuses ONLY when an external
	 * referencer is a UGCObjectReferencer: a native GC root holding the asset directly, which in an
	 * unattended session is a Python module-level global that created or loaded it. That is the one case
	 * the engine's force delete cannot clear, so it would stall on the modal "is in use" dialog. Every
	 * other in-memory referencer — on-disk asset references, the action database's transient node
	 * spawners, transient editor helpers like AnimSequencerController — the engine's own force delete
	 * clears without prompting, so those are left to it.
	 *
	 * The decision does NOT run ForceReplaceReferences: an earlier shape did, and on a refusal it left the
	 * Blueprint's skeleton/generated classes with a null ClassGeneratedBy, crashing the caller's retry
	 * ("UBlueprintGeneratedClass::GetAuthoritativeClass: ClassGeneratedBy is null"). So the check only
	 * looks; it never mutates.
	 *
	 * On success the ACTUAL deletion is handed to the real ObjectTools::ForceDeleteObjects(bShowConfirmation
	 * =false), exactly as the pre-A13 code did, so child-Blueprint reparenting, child-redirector/
	 * generated-class removal and UUserDefinedStruct reinstancing keep full engine fidelity. Its own
	 * internal "is in use" check cannot reach a dialog, because we already confirmed no native root holds
	 * the asset. A read-only package is also refused before ForceDeleteObjects, preventing its remaining
	 * read-only-package prompt. The function therefore preserves its unattended/no-modal contract.
	 *
	 * OPEN TRANSACTION: every delete is refused with ErrorCode "TRANSACTION_OPEN" while an editor
	 * transaction is still open (e.g. inside a unreal.ScopedEditorTransaction block). The engine delete
	 * can reset the undo buffer, and a reset with a transaction open cancels that transaction.
	 *
	 * UNDO BUFFER: an asset a committed transaction still holds is deleted as the engine always did:
	 * when undo is its only holder, the engine's delete resets the undo history (ObjectTools.cpp
	 * DeleteSingleObject / CleanupAfterSuccessfulDelete) and the asset goes completely. A Warning is
	 * logged. bUndoBufferReset (the undo queue went from non-empty to empty across the delete call) and
	 * Message report what happened on every return after the delete call, success or failure, not only
	 * on success. bForceEvenIfReferenced does not affect this.
	 * If undo AND another holder keep the package, the engine leaves its file on disk; the FILE CHECK
	 * reports that.
	 *
	 * FILE CHECK: after the engine delete the package file is looked up on disk again. bFileRemoved and
	 * FileStatus report it; a file that is still there makes the call fail with ErrorCode
	 * "FILE_NOT_REMOVED" (the asset would come back on the next editor start).
	 *
	 * @param AssetPath              - Package path of the asset (/Game/Folder/Asset)
	 * @param bForceEvenIfReferenced - True: delete anyway and clear references; false: refuse if referenced
	 * @return FUnattendedDeleteResult: bSuccess, Referencers (filled on refusal AND on force), ErrorMessage
	 *
	 * Python usage (the result struct always comes back, so the reason survives a refusal):
	 *   result = unreal.AssetDiscoveryService.delete_asset_unattended("/Game/Anim/AS_Temp", True)
	 *   if not result.b_success:
	 *       print(result.error_code, result.error_message, result.referencers)
	 *   else:
	 *       print(result.file_status, result.b_file_removed, result.b_undo_buffer_reset, result.message)
	 */
	UFUNCTION(BlueprintCallable, meta = (CPP_Default_bForceEvenIfReferenced = "false"), Category = "VibeUE|Assets")
	static FUnattendedDeleteResult DeleteAssetUnattended(
		const FString& AssetPath,
		bool bForceEvenIfReferenced);

	/**
	 * Reimport an existing asset through the same handler used by Content Browser Reimport.
	 * No engine toolset reimports an asset, which is why this one is still a tool.
	 *
	 * Supports both Interchange and legacy factory imports. When NewSourcePath is supplied,
	 * the registered reimport handler is asked to retarget the asset before reimporting it.
	 * The operation is automated and never opens a missing-file picker or notification.
	 *
	 * @param AssetPath         - Content path or object path of the asset to reimport
	 * @param NewSourcePath     - Optional replacement source file; empty uses the stored source
	 * @return The source file the reimport read. Raises a script error (a Python exception, an MCP tool error) that
	 *         says why when it fails: asset or source file not found, no reimport handler, or the reimport failed
	 *
	 * Python usage:
	 *   source_file = unreal.AssetDiscoveryService.reimport_asset(
	 *       "/Game/Characters/SKM_Player", "D:/Source/SKM_Player.fbx")
	 */
	UFUNCTION(BlueprintCallable, meta = (AICallable, CPP_Default_NewSourcePath = ""), Category = "VibeUE|Assets")
	static FString ReimportAsset(const FString& AssetPath, const FString& NewSourcePath);

	/** C++ form of ReimportAsset: false on failure, the result through the reference. Not reflected: an output reference
	 *  would become a required input of the MCP tool and its value would be dropped (#687). */
	static bool ReimportAsset(const FString& AssetPath, const FString& NewSourcePath, FString& OutSourceFileUsed, FString& OutError);

	/**
	 * Export a texture's source image to exactly the file asked for. The format is the file's extension (png, tga,
	 * bmp, exr, hdr, dds, jpg); the exporter is a registered one whose SupportsObject accepts THIS texture, so a
	 * format the texture cannot be written as is refused with the formats it can be written as, instead of reaching
	 * the engine's check(SupportsTexture(Texture)) in UTextureExporterGeneric::ExportBinary (an editor crash that
	 * AssetExportTask + TextureExporterPNG hits on an HDR source, e.g. some virtual textures). Which exporter takes
	 * which source format: PNG every 8 / 16-bit format, TGA and BMP only BGRA8 and G8, EXR every float format, HDR
	 * only BGRE8, DDS any texture, JPG only a texture imported from a JPEG (its stored bits, no re-compression).
	 *
	 * Refused with a reason (a script error: a Python exception, an MCP tool error): no texture at AssetPath, no
	 * source data (a texture made at run time or cooked; render targets excepted), no or an unsupported extension,
	 * a source that would need several files (UDIM blocks or several layers), the exporter producing nothing, or the
	 * file not being on disk afterwards. Existing files are overwritten.
	 *
	 * Changed on 5-9 (#696): it used to take only the directory of ExportFilePath, name the file itself, and return
	 * true whatever happened.
	 *
	 * @param AssetPath - Texture asset (/Game/T_Name or /Game/T_Name.T_Name), an in-memory texture's object path,
	 *        or a VirtualTextureBuilder asset
	 * @param ExportFilePath - The file to write, with its extension; absolute, or relative to the project directory.
	 *        The directory is created when missing.
	 * @return The absolute path of the file written
	 *
	 * Example:
	 *   path = unreal.AssetDiscoveryService.export_texture("/Game/Textures/T_Rock_N", "C:/Exports/T_Rock_N.png")
	 */
	UFUNCTION(BlueprintCallable, meta = (AICallable), Category = "VibeUE|Assets")
	static FString ExportTexture(const FString& AssetPath, const FString& ExportFilePath);

	/**
	 * ImportAsset with import options and a report: the same file routing, replacement and main-asset choice, plus
	 * Interchange pipeline overrides set before the import, asset property overrides set after it, and the settings
	 * every created asset ended with. Saves every created asset in DestinationFolder once the overrides are in, one
	 * at a time, with no rollback if a later save fails.
	 *
	 * Pipeline overrides ("Path=Value") are set on a copy of the project's default Interchange pipeline stack for the
	 * file (the stack an automated import uses), on every pipeline that has the property. Path is a dotted path of
	 * C++ property names from the pipeline, through its sub-objects: "MeshPipeline.bBuildNanite=False",
	 * "MeshPipeline.LodGroup=SmallProp", "CommonMeshesProperties.bRecomputeNormals=False",
	 * "CommonMeshesProperties.bImportLods=False", "MaterialPipeline.TexturePipeline.bDetectNormalMapTexture=False".
	 * Object references take soft references only (CommonSkeletalMeshesAndAnimationsProperties.Skeleton=/Game/...).
	 * Images do not go through Interchange here (see ImportAsset), so pipeline overrides for an image are refused.
	 *
	 * Asset overrides ("Class:Path=Value") are set after the import on every imported asset of that class (or a
	 * subclass), with PreEditChange / PostEditChangeProperty around the change, the notifications a Details panel
	 * edit sends: a mesh rebuilds, and a texture re-validates its settings (TC_Masks, TC_Normalmap, TC_Alpha and HDR
	 * compression turn SRGB off). Path names a property and, through structs, a member: "Texture2D:SRGB=False",
	 * "Texture:CompressionSettings=TC_Masks", "SkeletalMesh:NaniteSettings.bEnabled=True" (Interchange's
	 * bBuildNanite applies to static meshes only).
	 *
	 * DestinationFolder and every override are checked before anything is imported. A folder AssetTools would
	 * rewrite or reject (characters it replaces, as in "/Game/Props(1)", or an unmounted root) is INVALID_ARGUMENTS.
	 * Each property on an override's path must carry CPF_Edit, and the leaf and any struct on the way must not carry
	 * CPF_EditConst (a flag rule, not full Details panel parity: EditCondition and customizations are not
	 * evaluated). The leaf must be a bool, number, enum, name, string or soft object reference (asset overrides
	 * also take hard object references); set a struct's members by a dotted path, not the whole struct. A leaf
	 * holding instanced sub-objects is refused. The value must parse as the property's text form with no parser
	 * message (the message is in ErrorMessage); checking an asset override's hard object reference may load the
	 * referenced object. A refusal imports and saves nothing.
	 *
	 * Differences from ImportAsset beyond the options: an Interchange import that reports an error is IMPORT_FAILED
	 * even when it produced assets (ImportAsset returns the main asset); a failure after the import leaves what it
	 * replaced changed in memory; only assets whose package is in DestinationFolder are overridden and saved by
	 * this call (OutsideAssets lists the rest, which the importer may still have changed). Where Interchange stores
	 * the pipelines it ran in an asset's import data, a reimport uses those stored pipelines. Refused during Play In
	 * Editor, like ImportAsset; a non-image file is refused (REFUSED) from inside a game-thread task.
	 *
	 * @param SourceFilePath    - Absolute path to the file on disk
	 * @param DestinationFolder - Content Browser folder (e.g. "/Game/Props/Crate"), used unchanged; same-named
	 *                            assets in it are replaced
	 * @param AssetName         - Optional asset name; if empty, derived from the file name
	 * @param PipelineOverrides - "Path=Value" entries for the Interchange pipelines; may be empty
	 * @param AssetOverrides    - "Class:Path=Value" entries for the imported assets; may be empty
	 * @return FVibeUEImportReport: bSuccess, MainAsset, Importer, Assets (path, class, settings), OutsideAssets, the
	 *         overrides as applied, UnmatchedAssetOverrides, bSaved, ErrorCode, ErrorMessage
	 *
	 * Example:
	 *   r = unreal.AssetDiscoveryService.import_asset_with_options(
	 *       "C:/Art/crate.fbx", "/Game/Props/Crate", "SM_Crate",
	 *       ["MeshPipeline.bBuildNanite=False", "MeshPipeline.LodGroup=SmallProp"], [])
	 *   for a in r.assets:
	 *       print(a.path, a.asset_class, list(a.settings))
	 *   r = unreal.AssetDiscoveryService.import_asset_with_options(
	 *       "C:/Art/T_Crate_ORM.png", "/Game/Props/Crate", "", [], ["Texture2D:CompressionSettings=TC_Masks"])
	 */
	UFUNCTION(BlueprintCallable, Category = "VibeUE|Assets")
	static FVibeUEImportReport ImportAssetWithOptions(
		const FString& SourceFilePath,
		const FString& DestinationFolder,
		const FString& AssetName,
		const TArray<FString>& PipelineOverrides,
		const TArray<FString>& AssetOverrides);

	/**
	 * A compact summary of a static or skeletal mesh: bounds, every LOD's triangles / vertices / screen size /
	 * sections, Nanite (on or off, Nanite triangles and vertices, the settings that differ from the defaults),
	 * material slots, and for a static mesh collision (complexity, profile, simple shapes). About 0.5-1 KB for a
	 * typical mesh.
	 *
	 * @param MeshPath - StaticMesh or SkeletalMesh asset path
	 * @return The summary. Raises a script error when the path is neither a StaticMesh nor a SkeletalMesh.
	 *
	 * Example:
	 *   s = unreal.AssetDiscoveryService.mesh_summary("/Game/Foliage/SM_Oak_A")
	 *   print(s.nanite, s.nanite_triangles, s.nanite_vertices, [(l.triangles, l.screen_size) for l in s.lods])
	 */
	UFUNCTION(BlueprintCallable, meta = (AICallable), Category = "VibeUE|Assets")
	static FVibeUEMeshSummary MeshSummary(const FString& MeshPath);

	/**
	 * Move (or rename) assets and prove the result, for unattended sessions. AssetTools.rename_assets returns True while
	 * leaving a move half done: a map that references the asset is not loaded, so an ObjectRedirector stays at the old
	 * path; a referencer that cannot be saved (read-only) does the same; and an asset a live object holds can be copied,
	 * leaving the old package on disk, missing from the registry and dirty in memory, where a save-all brings the
	 * duplicate back. This call:
	 *   1. refuses before touching anything when an argument is wrong (lengths differ, a source missing or already a
	 *      redirector, a destination already taken or invalid, two pairs to one destination), during PIE, or while an
	 *      editor transaction is open (ErrorCode TRANSACTION_OPEN);
	 *   2. renames every pair in one IAssetTools::RenameAssets call, with editor prompts suppressed;
	 *   3. fixes up every redirector the rename left at an old path (IAssetTools::FixupReferencersForScript: loads the
	 *      referencers, maps included, re-saves them, deletes the redirector, unloads what it loaded);
	 *   4. reads each old and new path back from the disk, the registry (after a rescan of any file still at the old
	 *      path) and memory, and reports each pair as moved, redirector_left, twin_left or failed;
	 *   5. never saves an old package; a dirty old package holding a twin gets its dirty flag cleared so a later
	 *      save-all cannot write it back.
	 * Only the redirectors this move created are fixed up; older ones in the same folders are left alone.
	 *
	 * @param SourcePaths      - Assets to move: /Game/Folder/Asset or /Game/Folder/Asset.Asset
	 * @param DestinationPaths - Same length: the new package path of each (/Game/NewFolder/NewName), or a folder ending
	 *                           in "/" to keep the asset's name
	 * @return FVibeUEMoveAssetsResult: bSuccess (every pair "moved"), Entries, RedirectorsLeft, TwinsLeft, ResidentMaps
	 *
	 * Python usage:
	 *   r = unreal.AssetDiscoveryService.move_assets_clean(["/Game/Old/M_Rock"], ["/Game/Env/Materials/M_Rock"])
	 *   for e in r.entries:
	 *       print(e.source, "->", e.destination, e.status, e.message)
	 */
	UFUNCTION(BlueprintCallable, meta = (AICallable), Category = "VibeUE|Assets")
	static FVibeUEMoveAssetsResult MoveAssetsClean(const TArray<FString>& SourcePaths, const TArray<FString>& DestinationPaths);

	/**
	 * Re-check a move made earlier (by MoveAssetsClean, rename_assets or the Content Browser), e.g. after an editor
	 * relaunch: the same read-back as MoveAssetsClean's step 4, nothing is changed except clearing a twin's dirty flag.
	 *
	 * @param SourcePath      - The old package path
	 * @param DestinationPath - The new package path
	 * @return The pair's entry: Status moved / redirector_left / twin_left / failed
	 *
	 * Python usage:
	 *   e = unreal.AssetDiscoveryService.check_moved_asset("/Game/Old/M_Rock", "/Game/Env/Materials/M_Rock")
	 */
	UFUNCTION(BlueprintCallable, meta = (AICallable), Category = "VibeUE|Assets")
	static FVibeUEAssetMoveEntry CheckMovedAsset(const FString& SourcePath, const FString& DestinationPath);

	/** C++ form of ExportTexture: false with the reason on failure. Not reflected (#687). */
	static bool ExportTexture(const FString& AssetPath, const FString& ExportFilePath, FString& OutWrittenPath, FString& OutError);

	/**
	 * List the soft references an asset holds, as paths, without resolving any of them (#763). Reading a
	 * TSoftObjectPtr property from editor Python loads its target, and a map loaded that way stays resident and makes
	 * the next level change fatal; this reads the stored path instead. Only the OWNING asset is loaded.
	 *
	 * Walks every reflected property of the asset: nested structs, arrays (of structs and of soft references), map
	 * values, fixed-size arrays, instanced structs and the sub-objects the asset owns. Map keys and set elements are
	 * listed read-only. A DataTable lists its rows as Rows["RowName"].Field. A Blueprint lists its class defaults.
	 * A map (World asset) is refused: this call never loads one.
	 *
	 * @param AssetPath       - The asset that holds the references: /Game/Data/DA_Campaign or /Game/Data/DA_Campaign.DA_Campaign
	 * @param ReferencedClass - Optional: only fields declared to hold this class or a subclass of it, or whose target
	 *                          is one ("World", "/Script/Engine.World")
	 * @param TargetPath      - Optional: only fields that hold this target (package or object path; "None" for null fields)
	 * @param PropertyPath    - Optional: only fields at or under this path. Subscripts may be left out to mean every
	 *                          element: "Levels", "Levels.Map", "Levels[2]", "Levels[2].Map"
	 * @return FVibeUESoftReferenceList: Fields (PropertyPath, Kind, DeclaredClass, bIsNull, Value, PackageName,
	 *         ObjectName, TargetStatus, TargetClass, RedirectsTo, bWritable), TotalFields, bTruncated, Note. Raises a
	 *         script error when there is no asset at AssetPath, it is a map, or ReferencedClass names no class.
	 *
	 * Python usage:
	 *   r = unreal.AssetDiscoveryService.list_soft_references("/Game/Data/DA_Campaign", "World")
	 *   for f in r.fields:
	 *       print(f.property_path, f.is_null, f.value, f.target_status)
	 */
	UFUNCTION(BlueprintCallable, meta = (AICallable), Category = "VibeUE|Assets")
	static FVibeUESoftReferenceList ListSoftReferences(
		const FString& AssetPath,
		const FString& ReferencedClass = TEXT(""),
		const FString& TargetPath = TEXT(""),
		const FString& PropertyPath = TEXT(""));

	/**
	 * Point soft reference fields of an asset at another target, guarded by the value they are expected to hold (#763).
	 * Nothing is resolved or loaded except the owning asset; the new target is checked in the asset registry. The
	 * asset is modified through Modify / PreEditChange / PostEditChange inside one undo transaction and its package
	 * is left dirty: nothing is saved, no asset is deleted, no level is loaded. Save it yourself
	 * (unreal.EditorAssetLibrary.save_asset, or EditorToolset.AssetToolset.SaveAsset).
	 *
	 * Which fields: those at or under PropertyPath (every soft reference of the asset when it is empty) that hold
	 * ExpectedValue. Exactly one must match, unless bReplaceAllMatches is true. Refused, with ErrorCode set and
	 * nothing written:
	 *   - ASSET_NOT_FOUND / ASSET_IS_MAP / BLUEPRINT_DEFAULTS: no asset there; a map is never loaded by this call;
	 *     Blueprint class defaults are written with Epic's ObjectToolset.SetProperties (same property path, value
	 *     {"refPath": "<path>"}), which also stores a soft reference without loading it;
	 *   - PROPERTY_NOT_FOUND: no soft reference field at PropertyPath (the message lists the ones there are);
	 *   - STALE_EXPECTED_VALUE: the named fields hold something else (Matches lists what they hold now);
	 *   - AMBIGUOUS: several fields match and bReplaceAllMatches is false (Matches lists them);
	 *   - READ_ONLY_FIELD: a match is a map key or a set element;
	 *   - DESTINATION_NOT_FOUND / DESTINATION_IS_REDIRECTOR / DESTINATION_WRONG_CLASS: NewValue is not in the asset
	 *     registry, is an ObjectRedirector, or is not of the class the property is declared to hold;
	 *   - INVALID_ARGUMENTS: an empty ExpectedValue or NewValue ("None" is the explicit null), both the same, or a
	 *     null ExpectedValue with no PropertyPath.
	 * During PIE a write raises the PIE_ACTIVE script error every VibeUE asset writer raises; a preview still runs.
	 *
	 * @param AssetPath          - The asset that holds the references
	 * @param ExpectedValue      - What the field holds now: the Value ListSoftReferences returned (/Game/Maps/L_A or
	 *                             /Game/Maps/L_A.L_A; "None" for a null field)
	 * @param NewValue           - The new target (/Game/Maps/L_B or /Game/Maps/L_B.L_B), or "None" to clear the field
	 * @param PropertyPath       - Optional: the field ("Levels[2].Map"), or a scope with subscripts left out ("Levels",
	 *                             "Levels.Map"). Empty searches the whole asset.
	 * @param bPreview           - True: validate and report the matches, write nothing
	 * @param bReplaceAllMatches - True: write every match instead of refusing when there are several
	 * @return FVibeUESoftReferenceReplaceResult: bSuccess, MatchCount, ChangedCount, Matches (as they were before),
	 *         NewValue, bPackageDirty, ErrorCode, ErrorMessage
	 *
	 * Python usage:
	 *   svc = unreal.AssetDiscoveryService
	 *   r = svc.replace_soft_references("/Game/Data/DA_Campaign", "/Game/Maps/L_Old", "/Game/Maps/L_New",
	 *                                   "Levels[2].Map", preview=True)
	 *   if r.success and r.match_count == 1:
	 *       r = svc.replace_soft_references("/Game/Data/DA_Campaign", "/Game/Maps/L_Old", "/Game/Maps/L_New", "Levels[2].Map")
	 *       unreal.EditorAssetLibrary.save_asset("/Game/Data/DA_Campaign", only_if_is_dirty=False)
	 *   else:
	 *       print(r.error_code, r.error_message, [m.property_path for m in r.matches])
	 */
	UFUNCTION(BlueprintCallable, meta = (AICallable), Category = "VibeUE|Assets")
	static FVibeUESoftReferenceReplaceResult ReplaceSoftReferences(
		const FString& AssetPath,
		const FString& ExpectedValue,
		const FString& NewValue,
		const FString& PropertyPath = TEXT(""),
		bool bPreview = false,
		bool bReplaceAllMatches = false);

};
