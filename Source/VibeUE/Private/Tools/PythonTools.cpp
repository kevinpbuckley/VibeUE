// Copyright Buckley Builds LLC 2026 All Rights Reserved.

#include "Tools/PythonTools.h"
#include "Json.h"
#include "JsonUtilities.h"
#include "Core/ErrorCodes.h"
#include "HAL/PlatformProcess.h"
#include "HAL/IConsoleManager.h"
#include "UObject/Package.h"
#include "UObject/UObjectIterator.h" // TObjectIterator<UWorld> for the resident-map check
#include "Engine/World.h"
#include "Engine/Level.h"          // ULevel::OwningWorld, for the sublevel filter in GetResidentMaps
#include "Engine/LevelStreaming.h" // ULevelStreaming::GetLoadedLevel
#include "FileHelpers.h" // FEditorFileUtils + UEditorLoadingAndSavingUtils (headless SavePackages)

#include "WorldPartition/WorldPartition.h"
#include "Utils/VibeUEHealthSignal.h"
#include "Utils/VibeUEPIEGuard.h"
#include "ShaderCompiler.h"          // GShaderCompilingManager, for GetEditorBusyState
#include "AssetCompilingManager.h"   // FAssetCompilingManager, for GetEditorBusyState
#include "Engine/MapBuildDataRegistry.h" // UMapBuildDataRegistry, for GetPackageSaveInfo
#include "Misc/PackageName.h"
#include "Misc/Paths.h"
#include "UObject/UObjectHash.h" // ForEachObjectWithPackage

DEFINE_LOG_CATEGORY_STATIC(LogPythonTools, Log, All);

TArray<FString> UPythonTools::GetResidentMapWorlds()
{
	// A map opened as an ASSET (unreal.load_asset("/Game/Maps/Foo"), EditorAssetLibrary.load_asset,
	// find_object, ...) stays resident afterwards, and a resident map that is not the one currently
	// open makes the engine's own "old level package cleaned up?" check fail the NEXT time any level
	// is loaded. That check is a fatal, not a warning:
	//
	//   EditorServer.cpp:2544  World Memory Leaks: N leaks objects and packages
	//   LogEditorServer: Error: Old level package /Game/Maps/Foo not cleaned up by garbage collection
	//
	// The crash therefore lands minutes later, on whoever calls load_level next, with nothing in the
	// message pointing at the script that actually caused it. Listing the stragglers in the reply of
	// the run that created them turns that into an immediate, attributable warning.
	TArray<FString> Resident;

	if (!GEditor)
	{
		return Resident;
	}

	const UWorld* EditorWorld = GEditor->GetEditorWorldContext().World();

	for (TObjectIterator<UWorld> It; It; ++It)
	{
		UWorld* World = *It;
		if (!World || World == EditorWorld || !IsValid(World))
		{
			continue;
		}

		// Only worlds that came from a real map package can block a level load. This drops the
		// transient preview worlds the editor legitimately keeps alive in numbers (Blueprint,
		// material and thumbnail previews all live in the transient package), and PIE worlds, whose
		// lifetime EndPlayMap owns.
		const UPackage* Package = World->GetPackage();
		if (!Package || Package == GetTransientPackage())
		{
			continue;
		}
		if (World->WorldType != EWorldType::Editor && World->WorldType != EWorldType::Inactive)
		{
			continue;
		}
		if (!FPackageName::IsValidLongPackageName(Package->GetName()))
		{
			continue;
		}

		Resident.AddUnique(World->GetPathName());
	}

	return Resident;
}

// A host editor that releases maps loaded as assets before every map load announces it by setting this variable;
// VibeUE only reads it. Off by default, so a host that does nothing keeps safe_load_level's refusals. (#613, #685)
static TAutoConsoleVariable<bool> CVarHostReleasesResidentMaps(
	TEXT("VibeUE.HostReleasesResidentMaps"),
	false,
	TEXT("Set to true by a host editor that releases maps loaded as assets before every map load through FEditorFileUtils::LoadMap ")
	TEXT("(load_level, load_map, File > Open, the Content Browser) and refuses a load it cannot make safe. ")
	TEXT("vibeue.safe_load_level then defers to that release and checks only that the target map exists."),
	ECVF_Default);

bool UPythonTools::HostReleasesResidentMaps()
{
	return CVarHostReleasesResidentMaps.GetValueOnAnyThread();
}

TArray<FString> UPythonTools::GetResidentMaps()
{
	// Narrower than the resident_maps reply field (which keeps GetResidentMapWorlds' rule unchanged):
	// a legacy streaming sublevel of the open map is a separate map package that is resident by design,
	// and the level change unloads it with its persistent world. Reporting it here would make
	// vibeue.safe_load_level refuse forever on any map that has sublevels.
	TArray<FString> Resident = GetResidentMapWorlds();
	const UWorld* EditorWorld = GEditor ? GEditor->GetEditorWorldContext().World() : nullptr;
	if (!EditorWorld || Resident.Num() == 0)
	{
		return Resident;
	}

	TSet<FString> Sublevels;
	for (const ULevelStreaming* Streaming : EditorWorld->GetStreamingLevels())
	{
		const ULevel* Loaded = Streaming ? Streaming->GetLoadedLevel() : nullptr;
		const UWorld* SublevelWorld = Loaded ? Loaded->GetTypedOuter<UWorld>() : nullptr;
		if (SublevelWorld && SublevelWorld != EditorWorld)
		{
			Sublevels.Add(SublevelWorld->GetPathName());
		}
	}
	for (TObjectIterator<UWorld> It; It; ++It)
	{
		const UWorld* World = *It;
		if (World && World != EditorWorld && World->PersistentLevel && World->PersistentLevel->OwningWorld == EditorWorld)
		{
			Sublevels.Add(World->GetPathName());
		}
	}
	Resident.RemoveAll([&Sublevels](const FString& Path) { return Sublevels.Contains(Path); });
	return Resident;
}

TArray<FString> UPythonTools::GetDirtyPackages(bool bIncludeMaps)
{
	TArray<FString> Names;
	if (!GEditor)
	{
		return Names;
	}

	// The same enumeration as the pre-run auto-save sweep, so this is exactly what an auto_save=true
	// call would write.
	TArray<UPackage*> DirtyPackages;
	FEditorFileUtils::GetDirtyContentPackages(DirtyPackages);
	if (bIncludeMaps)
	{
		FEditorFileUtils::GetDirtyWorldPackages(DirtyPackages);
	}

	// A TSet, not AddUnique: a World Partition map can have thousands of dirty external-actor packages,
	// and this runs twice per execute_python_code call.
	TSet<FString> Unique;
	Unique.Reserve(DirtyPackages.Num());
	for (const UPackage* DirtyPackage : DirtyPackages)
	{
		if (DirtyPackage)
		{
			Unique.Add(DirtyPackage->GetName());
		}
	}
	Names = Unique.Array();
	Names.Sort();
	return Names;
}

void UPythonTools::ComputeDirtyPackageDelta(const TArray<FString>& Before, const TArray<FString>& After,
	TArray<FString>& OutDirtied, TArray<FString>& OutCleaned)
{
	OutDirtied.Reset();
	OutCleaned.Reset();

	const TSet<FString> BeforeSet(Before);
	const TSet<FString> AfterSet(After);
	for (const FString& Name : AfterSet)
	{
		if (!BeforeSet.Contains(Name))
		{
			OutDirtied.Add(Name);
		}
	}
	for (const FString& Name : BeforeSet)
	{
		if (!AfterSet.Contains(Name))
		{
			OutCleaned.Add(Name);
		}
	}
	OutDirtied.Sort();
	OutCleaned.Sort();
}

FVibeUEEditorBusyState UPythonTools::GetEditorBusyState()
{
	FVibeUEEditorBusyState State;
	State.bSlowTask = FVibeUEHealthSignal::IsInSlowTask(&State.SlowTaskText);
	State.bModal = FVibeUEHealthSignal::IsModalWindowOpen(&State.ModalTitle);
	if (GShaderCompilingManager)
	{
		State.ShaderJobs = GShaderCompilingManager->GetNumRemainingJobs();
	}
	State.AssetCompileJobs = FAssetCompilingManager::Get().GetNumRemainingAssets();
	State.bIdle = !State.bSlowTask && !State.bModal && State.ShaderJobs == 0 && State.AssetCompileJobs == 0;
	return State;
}

bool UPythonTools::IsPlaySessionRunning()
{
	return VibeUE::IsPlaySessionRunning();
}

FString UPythonTools::GetPIEWriteRefusal(const FString& Operation)
{
	return VibeUE::MakePIEWriteRefusal(Operation);
}

FVibeUEPackageSaveInfo UPythonTools::GetPackageSaveInfo(const FString& PackageName)
{
	FVibeUEPackageSaveInfo Info;
	Info.PackageName = PackageName;
	// A pure in-memory lookup: FindPackage() would resolve dotted names by loading or creating packages, and logs
	// Fatal for 'None'.
	if (!FPackageName::IsValidLongPackageName(PackageName, /*bIncludeReadOnlyRoots*/ true))
	{
		return Info;
	}
	const FName Name(*PackageName, FNAME_Find);
	UPackage* Package = Name.IsNone() ? nullptr : FindObjectFast<UPackage>(nullptr, Name);
	if (!IsValid(Package) || Package == GetTransientPackage() || Package->HasAnyPackageFlags(PKG_CompiledIn))
	{
		return Info;
	}
	Info.bLoaded = true;
	Info.PackageName = Package->GetName();
	// IsEmptyPackage() fully loads a partly loaded package; only ask when that cannot happen. A partly loaded
	// package has exports on disk, so it is not empty.
	Info.bFullyLoaded = Package->IsFullyLoaded();
	Info.bEmpty = Info.bFullyLoaded && UPackage::IsEmptyPackage(Package);
	Info.bDirty = Package->IsDirty();
	Info.bNewlyCreated = Package->HasAnyPackageFlags(PKG_NewlyCreated);

	// The same rules as FileHelpers.cpp: InternalSavePackage saves a level through SaveWorld, which also rewrites the
	// level's map build data (InternalGetMapDataPackages, not dirty-checked there), and both SaveWorld and SaveAsset
	// save GetExternalPackages() (SaveExternalPackages: the dirty ones, or all of them for a never-saved package).
	UWorld* World = UWorld::FindWorldInPackage(Package);
	Info.bIsMap = World != nullptr || UWorld::FollowWorldRedirectorInPackage(Package) != nullptr;
	if (World && !Package->HasAnyFlags(RF_Transient) && !Package->HasAnyPackageFlags(PKG_PlayInEditor)
		&& World->PersistentLevel && World->PersistentLevel->MapBuildData)
	{
		const UPackage* DataPackage = World->PersistentLevel->MapBuildData->GetPackage();
		if (DataPackage && DataPackage != Package && DataPackage != GetTransientPackage())
		{
			Info.MapDataPackages.Add(DataPackage->GetName());
		}
	}
	for (const UPackage* External : Package->GetExternalPackages())
	{
		if (External && External != GetTransientPackage() && !External->HasAnyPackageFlags(PKG_CompiledIn))
		{
			Info.ExternalPackages.Add(External->GetName());
			if (External->IsDirty())
			{
				Info.DirtyExternalPackages.Add(External->GetName());
			}
		}
	}
	Info.ExternalPackages.Sort();
	Info.DirtyExternalPackages.Sort();

	// An external package's objects keep their level as outer. GetPackage()/GetOutermost() stop at the external
	// package, so walk the outer chain itself: the outermost object's outer is the package that owns it. Destroyed
	// (garbage) actors are included, as UPackage::GetExternalPackages() includes them.
	ForEachObjectWithPackage(Package, [Package, &Info](UObject* Object)
	{
		const UObject* Top = Object->GetOutermostObject();
		const UPackage* Owner = Top ? Cast<UPackage>(Top->GetOuter()) : nullptr;
		if (Owner && Owner != Package && Owner != GetTransientPackage())
		{
			Info.OwnerPackage = Owner->GetName();
			return false;
		}
		return true;
	}, EGetObjectsFlags::None, RF_ClassDefaultObject, EInternalObjectFlags::None);

	// Where InternalSavePackage writes: the existing file when there is one, else the name with the map or asset
	// extension.
	FString Filename;
	if (!FPackageName::IsMemoryPackage(Info.PackageName) && FPackageName::DoesPackageExist(Info.PackageName, &Filename))
	{
		Info.bFileExists = true;
	}
	else if (!FPackageName::TryConvertLongPackageNameToFilename(Info.PackageName, Filename, Info.bIsMap
		? FPackageName::GetMapPackageExtension() : FPackageName::GetAssetPackageExtension()))
	{
		Filename.Reset();
	}
	Info.Filename = Filename.IsEmpty() ? FString() : FPaths::ConvertRelativePathToFull(Filename);
	return Info;
}
