// Copyright Buckley Builds LLC 2026 All Rights Reserved.

#pragma once

#include "CoreMinimal.h"
#include "UObject/Object.h"
#include "PythonTools.generated.h"

/**
 * What the editor is busy with right now (#700): read by vibeue.wait_idle() and vibeue.editor_busy().
 */
USTRUCT(BlueprintType)
struct VIBEUE_API FVibeUEEditorBusyState
{
	GENERATED_BODY()

	/** A slow task (progress-bar task) is running: the MCP server refuses tool calls meanwhile. */
	UPROPERTY(BlueprintReadOnly, Category = "VibeUE|Python")
	bool bSlowTask = false;

	/** The slow task's message, when it has one. */
	UPROPERTY(BlueprintReadOnly, Category = "VibeUE|Python")
	FString SlowTaskText;

	/** A Slate modal window is open: the MCP server refuses tool calls until a person closes it. */
	UPROPERTY(BlueprintReadOnly, Category = "VibeUE|Python")
	bool bModal = false;

	/** The modal window's title. */
	UPROPERTY(BlueprintReadOnly, Category = "VibeUE|Python")
	FString ModalTitle;

	/** Shader compile jobs still outstanding (GShaderCompilingManager->GetNumRemainingJobs()). */
	UPROPERTY(BlueprintReadOnly, Category = "VibeUE|Python")
	int32 ShaderJobs = 0;

	/** Assets still compiling: static and skeletal meshes, textures, materials and the rest the asset compiling manager tracks. */
	UPROPERTY(BlueprintReadOnly, Category = "VibeUE|Python")
	int32 AssetCompileJobs = 0;

	/** True when none of the above is pending. */
	UPROPERTY(BlueprintReadOnly, Category = "VibeUE|Python")
	bool bIdle = true;
};

/**
 * What saving one package writes, read from the engine's own save path (FileHelpers.cpp SaveWorld / SaveAsset).
 * Read by vibeue.safe_save_packages() before it writes anything.
 */
USTRUCT(BlueprintType)
struct VIBEUE_API FVibeUEPackageSaveInfo
{
	GENERATED_BODY()

	/** The package's name as the engine spells it (the name asked for when it is not loaded). */
	UPROPERTY(BlueprintReadOnly, Category = "VibeUE|Python")
	FString PackageName;

	/** The package is in memory. Every other field keeps its default when it is not (or the name is not a valid long
	 *  package name). */
	UPROPERTY(BlueprintReadOnly, Category = "VibeUE|Python")
	bool bLoaded = false;

	/** The package has unsaved changes (UPackage::IsDirty). */
	UPROPERTY(BlueprintReadOnly, Category = "VibeUE|Python")
	bool bDirty = false;

	/** UPackage::IsFullyLoaded. A save fully loads a partly loaded package first (FileHelpers.cpp
	 *  InternalGetValidPackages), so what it writes is only known for a fully loaded one. */
	UPROPERTY(BlueprintReadOnly, Category = "VibeUE|Python")
	bool bFullyLoaded = false;

	/** Never saved (PKG_NewlyCreated): its save also writes its CLEAN external packages. */
	UPROPERTY(BlueprintReadOnly, Category = "VibeUE|Python")
	bool bNewlyCreated = false;

	/** Fully loaded and holds no asset (UPackage::IsEmptyPackage), e.g. a deleted actor's external package: a save
	 *  DELETES its file. */
	UPROPERTY(BlueprintReadOnly, Category = "VibeUE|Python")
	bool bEmpty = false;

	/** Holds a level, or a redirector to one: saved as a .umap. */
	UPROPERTY(BlueprintReadOnly, Category = "VibeUE|Python")
	bool bIsMap = false;

	/** Where a save writes it (absolute): the existing file, else the name with .umap / .uasset. Empty when the name
	 *  maps to no file. */
	UPROPERTY(BlueprintReadOnly, Category = "VibeUE|Python")
	FString Filename;

	/** Filename is on disk now. */
	UPROPERTY(BlueprintReadOnly, Category = "VibeUE|Python")
	bool bFileExists = false;

	/** For an external package (an actor or actor folder stored in its own file): the package of the level
	 *  that owns it. */
	UPROPERTY(BlueprintReadOnly, Category = "VibeUE|Python")
	FString OwnerPackage;

	/** UPackage::GetExternalPackages(): the external packages a save of this package also writes when they are dirty
	 *  (all of them when bNewlyCreated). Includes External Data Layer and Content Bundle actors. Sorted. */
	UPROPERTY(BlueprintReadOnly, Category = "VibeUE|Python")
	TArray<FString> ExternalPackages;

	/** The ExternalPackages that are dirty now (UPackage::IsDirty, as SaveExternalPackages checks). Sorted. */
	UPROPERTY(BlueprintReadOnly, Category = "VibeUE|Python")
	TArray<FString> DirtyExternalPackages;

	/** For a level: its map build data package(s), which a save of the level rewrites even when they are clean. */
	UPROPERTY(BlueprintReadOnly, Category = "VibeUE|Python")
	TArray<FString> MapDataPackages;
};

/**
 * Editor-safety helpers for scripts run through the engine's execute_python.
 *
 * Registered as AICallable tools via ToolsetRegistry. Python execution and API discovery
 * themselves are engine-native in 5.9 (EditorToolset.PythonScriptingTools).
 */
UCLASS(meta=(ToolCategory="Python"))
class VIBEUE_API UPythonTools : public UObject
{
	GENERATED_BODY()

public:

	/**
	 * Map worlds currently resident besides the open level, as full object paths.
	 *
	 * A map opened as an ASSET (unreal.load_asset("/Game/Maps/Foo"), EditorAssetLibrary.load_asset,
	 * find_object, ...) stays loaded afterwards. The engine checks on every level load that no other
	 * map package is still alive, and that check is FATAL, not a warning - so the crash lands on
	 * whoever loads a level next, naming neither the script nor the tool that left it behind.
	 * execute_python_code reports this after every run so the warning arrives with its cause.
	 *
	 * Excludes the open editor world, PIE worlds, and the transient preview worlds the editor keeps
	 * alive for Blueprint/material/thumbnail previews. Empty when GEditor is unavailable.
	 */
	static TArray<FString> GetResidentMapWorlds();

	/**
	 * Map worlds currently resident besides the open level, as full object paths, readable from inside a
	 * script. Same rule as the resident_maps reply field EXCEPT that worlds which are streaming sublevels
	 * of the open level are left out here (a level change unloads them with it, so they are not
	 * stragglers). The reply field keeps upstream's broader rule.
	 *
	 * Non-empty means the NEXT level load fails the engine's stale-world check and FATALS the editor, unless the
	 * maps are released first. vibeue.safe_load_level() checks this before it loads anything, unless
	 * HostReleasesResidentMaps().
	 *
	 * @return Full object paths of the resident map worlds (e.g. "/Game/Maps/Foo.Foo"); empty when none.
	 *
	 * Python usage:
	 *   stranded = unreal.PythonTools.get_resident_maps()
	 *   if stranded:
	 *       print("maps left in memory:", list(stranded))
	 */
	UFUNCTION(BlueprintCallable, Category="VibeUE|Python", meta=(AICallable))
	static TArray<FString> GetResidentMaps();

	/**
	 * True when the host editor releases maps loaded as assets before every map load through
	 * FEditorFileUtils::LoadMap (load_level, load_map, File > Open, the Content Browser), and refuses, saying why
	 * in its log, a load it cannot make safe. Such a host says so by setting the console variable
	 * VibeUE.HostReleasesResidentMaps to true (off by default), at runtime or under [ConsoleVariables].
	 * vibeue.safe_load_level reads it and then checks only that the target map exists. (#613, #685)
	 *
	 * Python usage:
	 *   unreal.PythonTools.host_releases_resident_maps()
	 */
	UFUNCTION(BlueprintCallable, Category="VibeUE|Python")
	static bool HostReleasesResidentMaps();

	/**
	 * Names of the packages that are dirty right now, sorted: the content packages, plus the world
	 * packages (maps and their external actor packages) when bIncludeMaps is true. Same enumeration
	 * as the execute_python_code auto-save sweep (FEditorFileUtils::GetDirtyContentPackages /
	 * GetDirtyWorldPackages), so it is exactly the set an auto_save=true call would write.
	 *
	 * Two engine side effects to expect with bIncludeMaps: the world enumeration MARKS a dirty map's
	 * MapBuildData package dirty when that package has no saved name yet (FileHelpers.cpp
	 * EnumerateDirtyWorldPackages), and a never-saved map shows up under its /Temp/Untitled_N name. Both
	 * can therefore appear in execute_python_code's dirtied_packages.
	 *
	 * @param bIncludeMaps - Also list dirty world packages (default true)
	 * @return Sorted package names (e.g. "/Game/UI/W_Prompt"); empty when nothing is dirty or GEditor is unavailable.
	 *
	 * Python usage:
	 *   before = set(unreal.PythonTools.get_dirty_packages())
	 *   # ... edit ...
	 *   dirtied = set(unreal.PythonTools.get_dirty_packages()) - before
	 */
	UFUNCTION(BlueprintCallable, Category="VibeUE|Python", meta=(AICallable))
	static TArray<FString> GetDirtyPackages(bool bIncludeMaps = true);

	/**
	 * Diff two dirty-package snapshots. OutDirtied = in After but not Before; OutCleaned = in Before but
	 * not After. Both come back sorted. Public so the reply fields can be tested without a script that
	 * has to clean a package.
	 */
	static void ComputeDirtyPackageDelta(const TArray<FString>& Before, const TArray<FString>& After,
		TArray<FString>& OutDirtied, TArray<FString>& OutCleaned);

	/**
	 * What the editor is busy with right now: a slow task, a modal window, shader compile jobs, assets still
	 * compiling. bIdle is true when none of them is pending. A script cannot run while a slow task or a modal
	 * blocks the MCP server, but a background job (vibeue.start_job) or a script that awaits can see both. (#700)
	 *
	 * Python usage:
	 *   s = unreal.PythonTools.get_editor_busy_state()
	 *   s.idle, s.shader_jobs, s.asset_compile_jobs, s.slow_task, s.modal
	 *   # or: await vibeue.wait_idle(120)
	 */
	UFUNCTION(BlueprintCallable, Category="VibeUE|Python", meta=(AICallable))
	static FVibeUEEditorBusyState GetEditorBusyState();

	/**
	 * True while a Play-In-Editor (or Simulate) session runs. VibeUE's asset-writing services refuse during PIE with
	 * one message ("PIE_ACTIVE: ... Stop PIE first ..."); vibeue.require_no_pie() raises the same refusal in a script. (#705)
	 */
	UFUNCTION(BlueprintCallable, Category="VibeUE|Python", meta=(AICallable))
	static bool IsPlaySessionRunning();

	/** The refusal text VibeUE's asset-writing services give while PIE runs, for Operation (e.g. "BlueprintService.add_timeline"). (#705) */
	UFUNCTION(BlueprintCallable, Category="VibeUE|Python")
	static FString GetPIEWriteRefusal(const FString& Operation);

	/**
	 * What saving PackageName writes besides itself, from the engine's own rules: its external packages, a level's map
	 * build data, and whether the save writes, deletes (empty package) or also writes clean external packages (never
	 * saved). Reads only: never loads, creates or dirties a package. vibeue.safe_save_packages()
	 * uses it to refuse, before the first write, a save that would write a package nobody listed.
	 *
	 * Python usage:
	 *   info = unreal.PythonTools.get_package_save_info("/Game/Maps/L_Test")
	 *   info.is_map, list(info.external_packages), list(info.map_data_packages), info.newly_created
	 *
	 * @param PackageName - A long package name, e.g. /Game/Maps/L_Test (any letter case)
	 */
	UFUNCTION(BlueprintCallable, Category="VibeUE|Python")
	static FVibeUEPackageSaveInfo GetPackageSaveInfo(const FString& PackageName);

};
