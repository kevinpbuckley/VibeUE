// Copyright Buckley Builds LLC 2026 All Rights Reserved.

#include "PythonAPI/UAssetDiscoveryService.h"
#include "Utils/VibeUEPIEGuard.h"
#include "Utils/VibeUEToolError.h"
#include "AssetRegistry/AssetRegistryModule.h"
#include "AssetRegistry/IAssetRegistry.h"
#include "EditorAssetLibrary.h"
#include "Subsystems/AssetEditorSubsystem.h"
#include "Editor.h"
#include "AssetToolsModule.h"
#include "IAssetTools.h"
#include "EditorFramework/AssetImportData.h"
#include "InterchangeManager.h"
#include "InterchangeResult.h"
#include "InterchangeResultsContainer.h"
#include "InterchangeProjectSettings.h"     // ImportAssetWithOptions: the default pipeline stack for a file
#include "InterchangePipelineBase.h"
#include "InterchangeSourceData.h"
#include "Materials/MaterialInstance.h"     // ImportAssetWithOptions report: a material instance's parent
#include "PhysicsEngine/PhysicsAsset.h"
#include "Misc/CommandLine.h"
#include "Misc/Parse.h"
#include "Misc/ScopeExit.h"
#include "Misc/StringOutputDevice.h"
#include "Engine/Texture2D.h"
#include "Engine/TextureRenderTarget.h"     // ExportTexture: render targets have no source and are still exportable
#include "VT/VirtualTextureBuilder.h"        // ExportTexture: a builder exports its UVirtualTexture2D
#include "VT/VirtualTexture.h"                // UVirtualTexture2D (a UTexture2D)
#include "Exporters/Exporter.h"
#include "Serialization/BufferArchive.h"
#include "UObject/UObjectIterator.h"
#include "Misc/FeedbackContext.h"
#include "HAL/PlatformFileManager.h"
#include "ContentBrowserModule.h"
#include "IContentBrowserSingleton.h"
#include "Misc/PackageName.h"
#include "Misc/Paths.h"
#include "Misc/FileHelper.h"
#include "Factories/TextureFactory.h"
#include "EditorReimportHandler.h"
#include "UObject/Package.h"
#include "ObjectTools.h"
#include "UObject/ReferencerFinder.h"
#include "UObject/GarbageCollection.h"
#include "UObject/UObjectGlobals.h"
#include "UObject/UObjectHash.h"
#include "BlueprintActionDatabase.h"   // A13 false-refusal fix: clear transient node spawners like the engine's own delete path
#include "BlueprintAssetHandler.h"     // A13: engine fallback for a non-Blueprint asset that still owns a UBlueprint
#include "Engine/Blueprint.h"          // A13: complete UBlueprint type for the UBlueprint* -> UObject* base conversion above
#include "Engine/Level.h"
#include "Engine/World.h"
#include "GameFramework/Actor.h"
#include "UObject/GCObject.h"          // A13: UGCObjectReferencer — the native GC root a Python global appears as (refusal signal)
#include "HAL/IConsoleManager.h"
#include "Misc/App.h"
#include "AssetImportTask.h"           // Meshes and other non-image files through AssetImportTask
#include "Async/TaskGraphInterfaces.h" // IsThreadProcessingTasks, the RecursionGuard check
#include "Engine/StaticMesh.h"         // ranking what a multi-asset import returns
#include "StaticMeshResources.h"       // MeshSummary: LOD render data
#include "StaticMeshCompiler.h"        // MeshSummary: finish an async build before reading render data
#include "PhysicsEngine/BodySetup.h"   // MeshSummary: simple collision and profile
#include "SkinnedAssetCompiler.h"                   // MeshSummary: finish a skeletal mesh build before reading it
#include "Engine/SkinnedAssetCommon.h"              // MeshSummary: FSkeletalMeshLODInfo, FSkeletalMaterial
#include "Rendering/SkeletalMeshRenderData.h"       // MeshSummary: skeletal LOD render data
#include "Rendering/SkeletalMeshLODRenderData.h"
#include "Engine/SkeletalMesh.h"
#include "Animation/Skeleton.h"
#include "Animation/AnimSequence.h"    // wait out in-flight async compression before force-deleting a clip
#include "PhysicsEngine/PhysicsAsset.h"
#include "Materials/MaterialInterface.h"
#include "UObject/SoftObjectPath.h"
#include "HAL/FileManager.h"                // P16: confirm the package file really left the disk
#include "Editor/Transactor.h"              // P16: UTransactor::GetQueueLength, to report the engine's undo reset
#include "UObject/ObjectRedirector.h"       // AB#273 MoveAssetsClean: redirectors left at the old paths
#include "Tools/PythonTools.h"              // AB#273 MoveAssetsClean: GetResidentMaps after the fix-up

namespace
{
	// How likely an imported object is the asset the file IS, for a file that brings several: a mesh first, then
	// anything else (animations, sounds, data), and last the side assets a mesh import creates next to the mesh
	// (materials, textures, its skeleton and physics asset).
	int32 RankImportedObjectForImportAsset(const UObject* Object)
	{
		if (!Object)
		{
			return 0;
		}
		if (Object->IsA<UStaticMesh>() || Object->IsA<USkeletalMesh>())
		{
			return 3;
		}
		if (Object->IsA<UMaterialInterface>() || Object->IsA<UTexture>() || Object->IsA<USkeleton>() || Object->IsA<UPhysicsAsset>())
		{
			return 1;
		}
		return 2;
	}

	// A synchronous AssetTools import must run on the game thread, and not from inside a game-thread task (see
	// ImportThroughAssetTools). Returns true and sets OutError when the call must be refused.
	bool RefuseSynchronousImport(FString& OutError)
	{
		if (!IsInGameThread())
		{
			OutError = TEXT("import_asset must run on the game thread");
			return true;
		}

		if (FTaskGraphInterface::Get().IsThreadProcessingTasks(ENamedThreads::GameThread))
		{
			OutError = TEXT("Refused: this call runs inside a game-thread task, where a synchronous import would ")
				TEXT("assert (TaskGraph RecursionGuard). Call import_asset from execute_python_code or a tool call.");
			return true;
		}
		return false;
	}

	// Every non-image format (FBX, OBJ, glTF, ...) goes through Epic's AssetImportTask, run synchronously.
	// Interchange waits for the import by pumping the game thread's task queue (ProcessThreadUntilIdle), which asserts
	// (TaskGraph RecursionGuard) only when the caller is itself running as a game-thread task. MCP tool calls and
	// execute_python_code run from the core ticker, not as a task, so the wait is safe there; a call made from inside a
	// game-thread task is refused instead of asserting.
	// bReplaceExisting replaces an asset of the requested name, and also any same-named asset in the folder that a
	// multi-asset file brings along (an FBX's materials and textures). The names of those are only known once the
	// importer ran, so there is no pre-check; the asset-management skill tells callers to use a dedicated folder.
	// Extras (ImportAssetWithOptions): task options (an Interchange pipeline stack override), replacement with the
	// save left to the caller, and whether Interchange ran the import.
	struct FAssetToolsImportExtras
	{
		UObject* Options = nullptr;
		bool bUsedInterchange = false;
	};

	FString ImportThroughAssetTools(const FString& SourceFilePath, const FString& Folder, const FString& FinalName,
		FString& OutError, TArray<FString>* FreshImportPaths = nullptr, FAssetToolsImportExtras* Extras = nullptr)
	{
		if (RefuseSynchronousImport(OutError))
		{
			return FString();
		}

		UAssetImportTask* Task = NewObject<UAssetImportTask>();
		Task->AddToRoot();
		Task->Filename = SourceFilePath;
		Task->DestinationPath = Folder;
		Task->DestinationName = FinalName;
		Task->bAutomated = true;  // no option dialogs, unattended for the import's scope
		Task->bReplaceExisting = FreshImportPaths == nullptr || Extras != nullptr;
		// Fresh imports save only after the caller has inspected the actual output paths.
		Task->bSave = FreshImportPaths == nullptr;
		Task->bAsync = false;
		if (Extras)
		{
			Task->Options = Extras->Options;
		}

		IAssetTools& AssetTools = FModuleManager::LoadModuleChecked<FAssetToolsModule>(TEXT("AssetTools")).Get();
		// Syncing the browser can hold Slate's throttle indefinitely under -nullrhi.
		IConsoleVariable* BrowserSync = nullptr;
		if (FApp::IsUnattended() || !FApp::CanEverRender())
		{
			BrowserSync = IConsoleManager::Get().FindConsoleVariable(TEXT("Interchange.FeatureFlags.Import.SyncToBrowser"));
		}
		const bool bRestoreBrowserSync = BrowserSync && BrowserSync->GetBool();
		if (bRestoreBrowserSync)
		{
			BrowserSync->SetWithCurrentPriority(false);
		}
		AssetTools.ImportAssetTasks({ Task });
		if (bRestoreBrowserSync)
		{
			BrowserSync->SetWithCurrentPriority(true);
		}

		const TArray<FString> Imported = Task->ImportedObjectPaths;
		if (FreshImportPaths && Task->AsyncResults && Task->AsyncResults->GetResults())
		{
			for (const UInterchangeResult* Message : Task->AsyncResults->GetResults()->GetResults())
			{
				if (Message && Message->GetResultType() == EInterchangeResultType::Error)
				{
					OutError = Message->GetText().ToString();
					if (OutError.IsEmpty()) OutError = TEXT("Interchange reported a mesh import error");
					break;
				}
			}
		}
		if (Extras)
		{
			Extras->bUsedInterchange = Task->AsyncResults.IsValid();
		}
		Task->RemoveFromRoot();
		if (FreshImportPaths)
		{
			*FreshImportPaths = Imported;
		}

		if (Imported.Num() == 0)
		{
			if (!OutError.IsEmpty()) return FString();
			OutError = FString::Printf(TEXT("AssetTools imported nothing from '%s' (unsupported format, or the importer failed: see the Output Log)"), *SourceFilePath);
			return FString();
		}

		// A file can bring several assets (an FBX: the mesh plus its materials, textures, skeleton and physics asset), and
		// the importer does not always give the main one the requested name. Return the asset the file is: the best
		// ranked, among equals the one named as asked, else the first the importer reported.
		FString Best;
		int32 BestRank = -1;
		bool bBestNamed = false;
		for (const FString& Path : Imported)
		{
			const int32 Rank = RankImportedObjectForImportAsset(FSoftObjectPath(Path).ResolveObject());
			const bool bNamed = FPackageName::ObjectPathToObjectName(Path) == FinalName;
			if (Rank > BestRank || (Rank == BestRank && bNamed && !bBestNamed))
			{
				Best = Path;
				BestRank = Rank;
				bBestNamed = bNamed;
			}
		}

		if (!bBestNamed)
		{
			UE_LOG(LogTemp, Log, TEXT("UAssetDiscoveryService::ImportAsset: the importer named the main asset '%s', not '%s'"),
				*FPackageName::ObjectPathToObjectName(Best), *FinalName);
		}
		return Best;
	}

	// Image formats take the texture factory's direct binary path in ImportAsset and ImportAssetWithOptions.
	bool IsImageImportExtension(const FString& Ext)
	{
		static const TSet<FString> ImageExts = {
			TEXT("png"), TEXT("jpg"), TEXT("jpeg"), TEXT("bmp"), TEXT("tga"),
			TEXT("dds"), TEXT("exr"), TEXT("hdr"), TEXT("tiff"), TEXT("tif"),
			TEXT("psd"), TEXT("pcx")
		};
		return ImageExts.Contains(Ext);
	}

	// The argument rules ImportAsset has always applied: both paths given, the file exists, the asset name sanitized
	// (derived from the file name when empty), the folder a content path without a trailing slash.
	bool ResolveImportArguments(const FString& SourceFilePath, const FString& DestinationFolder,
		const FString& AssetName, FString& OutName, FString& OutFolder, FString& OutError)
	{
		if (SourceFilePath.IsEmpty() || DestinationFolder.IsEmpty())
		{
			OutError = TEXT("SourceFilePath and DestinationFolder are both required");
			return false;
		}

		if (!FPaths::FileExists(SourceFilePath))
		{
			OutError = FString::Printf(TEXT("Source file does not exist: %s"), *SourceFilePath);
			return false;
		}

		// Resolve the asset name (derive from the file name when not provided) and sanitize it.
		OutName = AssetName.IsEmpty() ? FPaths::GetBaseFilename(SourceFilePath) : AssetName;
		{
			FString Sanitized;
			for (TCHAR Ch : OutName)
			{
				Sanitized.AppendChar((FChar::IsAlnum(Ch) || Ch == TEXT('_')) ? Ch : TEXT('_'));
			}
			OutName = Sanitized;
		}
		if (OutName.IsEmpty())
		{
			OutError = TEXT("Could not derive a valid asset name");
			return false;
		}

		// Normalize the destination folder into a content path.
		OutFolder = DestinationFolder;
		OutFolder.RemoveFromEnd(TEXT("/"));
		if (!OutFolder.StartsWith(TEXT("/")))
		{
			OutError = FString::Printf(TEXT("DestinationFolder must be a content path like /Game/...: '%s'"),
				*DestinationFolder);
			return false;
		}
		return true;
	}

	// Read the file into memory and feed it straight to the texture factory. bSave: save the texture (ImportAsset);
	// ImportAssetWithOptions saves after its asset overrides.
	UObject* ImportImageWithTextureFactory(const FString& SourceFilePath, const FString& Folder,
		const FString& FinalName, const FString& Ext, bool bSave, FString& OutError)
	{
		TArray<uint8> FileData;
		if (!FFileHelper::LoadFileToArray(FileData, *SourceFilePath) || FileData.Num() == 0)
		{
			OutError = FString::Printf(TEXT("Failed to read file: %s"), *SourceFilePath);
			return nullptr;
		}

		const FString PackageName = Folder / FinalName;
		UPackage* Package = CreatePackage(*PackageName);
		if (!Package)
		{
			OutError = FString::Printf(TEXT("Failed to create package: %s"), *PackageName);
			return nullptr;
		}
		Package->FullyLoad();

		UTextureFactory* Factory = NewObject<UTextureFactory>();
		Factory->AddToRoot();
		UTextureFactory::SuppressImportOverwriteDialog();

		const uint8* BufferStart = FileData.GetData();
		const uint8* BufferEnd   = BufferStart + FileData.Num();

		UObject* NewObj = Factory->FactoryCreateBinary(
			UTexture2D::StaticClass(),
			Package,
			FName(*FinalName),
			RF_Public | RF_Standalone,
			nullptr,
			*Ext,
			BufferStart,
			BufferEnd,
			GWarn);

		Factory->RemoveFromRoot();

		if (!NewObj)
		{
			OutError = FString::Printf(TEXT("Texture factory failed to import '%s'"), *SourceFilePath);
			return nullptr;
		}

		FAssetRegistryModule::AssetCreated(NewObj);
		Package->MarkPackageDirty();
		if (bSave && !UEditorAssetLibrary::SaveLoadedAsset(NewObj, false))
		{
			OutError = FString::Printf(TEXT("Failed to save imported asset '%s'"), *NewObj->GetPathName());
			return nullptr;
		}
		return NewObj;
	}

	// A property named by a dotted path of C++ property names: the leaf, the top-level property of the object that
	// holds it (for PreEditChange / PostEditChangeProperty), the memory the leaf lives in and that object.
	struct FResolvedProperty
	{
		FProperty* Leaf = nullptr;
		FProperty* Member = nullptr;
		void* Container = nullptr;
		UObject* Owner = nullptr;
	};

	// Why ResolvePropertyPath refused a path. A pipeline override tries every pipeline of the stack: NoProperty and
	// CannotStep mean "not this pipeline"; NotEditable, ObjectValue and LeafType refuse the override outright.
	enum class EPropertyPathMiss : uint8
	{
		None,
		NoProperty,
		CannotStep,
		NotEditable,
		ObjectValue,
		LeafType,
	};

	// The leaf kinds an override sets: a bool, number (byte enums included), enum, name, string or soft reference, and
	// a hard object reference where allowed. A struct, container or static array leaf would take the whole value as
	// text (e.g. NaniteSettings=(...)), past the per-member checks a dotted path gets.
	bool IsOverrideLeafKind(const FProperty* Property, bool bAllowHardObjectLeaf)
	{
		if (Property->ArrayDim != 1)
		{
			return false;
		}
		if (CastField<FBoolProperty>(Property) || CastField<FNumericProperty>(Property)
			|| CastField<FEnumProperty>(Property) || CastField<FNameProperty>(Property)
			|| CastField<FStrProperty>(Property) || CastField<FSoftObjectProperty>(Property))
		{
			return true;
		}
		return bAllowHardObjectLeaf && (CastField<FObjectProperty>(Property)
			|| CastField<FWeakObjectProperty>(Property) || CastField<FLazyObjectProperty>(Property));
	}

	// AssetTools rewrites the destination before importing (AssetTools.cpp ~4319: ObjectTools::SanitizeObjectPath, which
	// replaces INVALID_OBJECTPATH_CHARACTERS with '_' (ObjectTools.cpp ~4962-4986), then
	// TryConvertFilenameToLongPackageName and IsValidPath), so /Game/Props(1) imports into /Game/Props_1_. Refuse any
	// folder that step would change or reject, so the import goes exactly where the caller asked.
	bool ValidateImportDestination(const FString& Folder, FString& OutError)
	{
		const FString Sanitized = ObjectTools::SanitizeObjectPath(Folder);
		FString Converted;
		if (Sanitized != Folder)
		{
			OutError = FString::Printf(TEXT("DestinationFolder '%s' has characters AssetTools would replace (it would "
				"import into '%s')"), *Folder, *Sanitized);
			return false;
		}
		if (!FPackageName::TryConvertFilenameToLongPackageName(Folder, Converted) || Converted != Folder
			|| !FPackageName::IsValidPath(Folder) || !FPackageName::IsValidLongPackageName(Folder))
		{
			OutError = FString::Printf(TEXT("DestinationFolder '%s' is not a mounted content folder AssetTools imports "
				"into unchanged"), *Folder);
			return false;
		}
		return true;
	}

#if WITH_DEV_AUTOMATION_TESTS
	// Test seams for ImportAssetWithOptions (scripts/tests/import_asset_options_regression.py): states a blank editor
	// cannot produce on demand. "0" (the default) is off. They act only in an editor started with -VibeUETestSeams AND
	// for a DestinationFolder under /Game/VibeUETests/ (ImportOptionsTestSeamsActive), so a stray setting in an ordinary
	// Development editor cannot change a real import.
	TAutoConsoleVariable<FString> CVarImportOptionsTestExtraPath(TEXT("VibeUE.Test.ImportOptions.ExtraImportedPath"),
		TEXT("0"), TEXT("Test only: an object path ImportAssetWithOptions adds to what the importer reported"));
	TAutoConsoleVariable<FString> CVarImportOptionsTestMainAsset(TEXT("VibeUE.Test.ImportOptions.MainAsset"),
		TEXT("0"), TEXT("Test only: replaces the main asset path the import returned"));
	TAutoConsoleVariable<int32> CVarImportOptionsTestFail(TEXT("VibeUE.Test.ImportOptions.Fail"), 0,
		TEXT("Test only: 1 = report an import error after the import, 2 = fail setting the first asset override"));

	// True when a seam is set AND may act for this import. A set seam that may not act is ignored, logged once per call.
	bool ImportOptionsTestSeamsActive(const FString& Folder)
	{
		if (CVarImportOptionsTestExtraPath.GetValueOnGameThread() == TEXT("0")
			&& CVarImportOptionsTestMainAsset.GetValueOnGameThread() == TEXT("0")
			&& CVarImportOptionsTestFail.GetValueOnGameThread() == 0)
		{
			return false;
		}
		if (FParse::Param(FCommandLine::Get(), TEXT("VibeUETestSeams"))
			&& Folder.StartsWith(TEXT("/Game/VibeUETests/"), ESearchCase::CaseSensitive))
		{
			return true;
		}
		UE_LOG(LogTemp, Warning, TEXT("UAssetDiscoveryService::ImportAssetWithOptions: test seams are set but ignored "
			"for '%s' (they need -VibeUETestSeams and a folder under /Game/VibeUETests/)"), *Folder);
		return false;
	}
#endif

	// Walk Path from Struct. A struct property steps into the struct. An object property steps into the object it
	// holds only when Owner is given and owns that object (a pipeline's instanced sub-objects such as MeshPipeline);
	// without Owner (checking a class before the import) there is no object to step into. Container may be null when
	// only the path is checked.
	// Every segment must carry CPF_Edit. The leaf and every struct segment must also not carry CPF_EditConst: the
	// Details panel makes the members of a read-only struct read-only, but not the properties of an instanced
	// sub-object shown inline (FPropertyNode::IsEditConst walks up struct and container parents only), which is how
	// the import dialog edits MeshPipeline's settings although MeshPipeline is VisibleAnywhere. These flag rules are
	// not full Details panel parity: EditCondition, CanEditChange and property customizations are not evaluated. A
	// leaf holding instanced sub-objects is refused (setting it would put another object's sub-objects in this one),
	// and so is a hard object reference unless bAllowHardObjectLeaf (pipelines: an override must not repoint a
	// sub-object that a later path steps into); other leaves must be an IsOverrideLeafKind.
	EPropertyPathMiss ResolvePropertyPath(const UStruct* Struct, void* Container, UObject* Owner, const FString& Path,
		bool bAllowHardObjectLeaf, FResolvedProperty& Out, FString& OutError)
	{
		TArray<FString> Segments;
		Path.ParseIntoArray(Segments, TEXT("."), false);
		if (Segments.IsEmpty())
		{
			OutError = FString::Printf(TEXT("Empty property path in '%s'"), *Path);
			return EPropertyPathMiss::NoProperty;
		}
		FProperty* Member = nullptr;
		bool bAtObjectLevel = true;
		for (int32 Index = 0; Index < Segments.Num(); ++Index)
		{
			FProperty* Property = Segments[Index].IsEmpty()
				? nullptr : FindFProperty<FProperty>(Struct, *Segments[Index]);
			if (!Property)
			{
				OutError = FString::Printf(TEXT("%s has no property '%s' (in '%s')"), *Struct->GetName(),
					*Segments[Index], *Path);
				return EPropertyPathMiss::NoProperty;
			}
			if (bAtObjectLevel)
			{
				Member = Property;
			}
			const bool bLeaf = Index == Segments.Num() - 1;
			const FStructProperty* StructProperty = CastField<FStructProperty>(Property);
			if (!Property->HasAnyPropertyFlags(CPF_Edit)
				|| ((bLeaf || StructProperty) && Property->HasAnyPropertyFlags(CPF_EditConst)))
			{
				OutError = FString::Printf(
					TEXT("'%s' in '%s' is not editable (not a Details panel setting, or read-only)"),
					*Segments[Index], *Path);
				return EPropertyPathMiss::NotEditable;
			}
			if (bLeaf)
			{
				const bool bInstanced = Property->HasAnyPropertyFlags(
					CPF_InstancedReference | CPF_ContainsInstancedReference | CPF_PersistentInstance);
				const bool bHardObject = CastField<FObjectProperty>(Property) || CastField<FWeakObjectProperty>(Property)
					|| CastField<FLazyObjectProperty>(Property);
				if (bInstanced || (bHardObject && !bAllowHardObjectLeaf))
				{
					OutError = FString::Printf(TEXT("'%s' holds %s, which an override does not set"), *Path,
						bInstanced ? TEXT("instanced sub-objects")
							: TEXT("an object reference (pipeline overrides take soft references only)"));
					return EPropertyPathMiss::ObjectValue;
				}
				if (!IsOverrideLeafKind(Property, bAllowHardObjectLeaf))
				{
					OutError = FString::Printf(TEXT("'%s' is a %s: an override sets a bool, number, enum, name, string or "
						"object reference (set a struct's members by a dotted path)"), *Path, *Property->GetCPPType());
					return EPropertyPathMiss::LeafType;
				}
				Out = { Property, Member, Container, Owner };
				return EPropertyPathMiss::None;
			}
			if (StructProperty)
			{
				Container = Container ? StructProperty->ContainerPtrToValuePtr<void>(Container) : nullptr;
				Struct = StructProperty->Struct;
				bAtObjectLevel = false;
				continue;
			}
			const FObjectProperty* ObjectProperty = CastField<FObjectProperty>(Property);
			UObject* SubObject = (ObjectProperty && Owner && Container)
				? ObjectProperty->GetObjectPropertyValue_InContainer(Container) : nullptr;
			if (!SubObject || !SubObject->IsIn(Owner))
			{
				OutError = FString::Printf(TEXT("'%s' in '%s' is not a struct or a sub-object this path can step into"),
					*Segments[Index], *Path);
				return EPropertyPathMiss::CannotStep;
			}
			Owner = SubObject;
			Container = SubObject;
			Struct = SubObject->GetClass();
			bAtObjectLevel = true;
		}
		checkNoEntry();  // the last segment returns above
		return EPropertyPathMiss::NoProperty;
	}

	// The engine's text import of Value into Data (the leaf's value), refusing text it stops short of and any text
	// the parser reported (OutDiagnostic gets it: e.g. EnumProperty.cpp ~78 "... with an invalid value of ...").
	bool ImportPropertyText(const FProperty* Leaf, const FString& Value, void* Data, UObject* Owner,
		FString& OutDiagnostic)
	{
		FStringOutputDevice Errors;  // a refused value is reported by the caller, not logged as a warning
		Errors.SetAutoEmitLineTerminator(true);
		const TCHAR* End = Leaf->ImportText_Direct(*Value, Data, Owner, PPF_None, &Errors);
		OutDiagnostic = Errors.TrimStartAndEnd().Replace(LINE_TERMINATOR, TEXT("; "));
		if (!End)
		{
			return false;
		}
		while (FChar::IsWhitespace(*End))
		{
			++End;
		}
		return *End == TEXT('\0') && OutDiagnostic.IsEmpty();
	}

	bool CanImportPropertyText(const FProperty* Leaf, const FString& Value, FString& OutDiagnostic)
	{
		void* Buffer = Leaf->AllocateAndInitializeValue();
		const bool bParsed = ImportPropertyText(Leaf, Value, Buffer, nullptr, OutDiagnostic);
		Leaf->DestroyAndFreeValue(Buffer);
		return bParsed;
	}

	// "Override 'X': 'V' is not a valid value for P", plus what the parser said.
	FString BadValueMessage(const FString& Raw, const FString& Value, const FProperty* Leaf, const FString& Diagnostic)
	{
		return FString::Printf(TEXT("Override '%s': '%s' is not a valid value for %s%s"), *Raw, *Value, *Leaf->GetName(),
			*(Diagnostic.IsEmpty() ? FString() : TEXT(" (") + Diagnostic + TEXT(")")));
	}

	FString ExportPropertyText(const FResolvedProperty& Resolved)
	{
		FString Text;
		// Data == Delta: export the value even when it equals the property's zero default (a null Delta skips it).
		const void* Value = Resolved.Leaf->ContainerPtrToValuePtr<void>(Resolved.Container);
		Resolved.Leaf->ExportText_Direct(Text, Value, Value, Resolved.Owner, PPF_None);
		return Text;
	}

	// "Path=Value" (pipelines) or "Class:Path=Value" (assets).
	struct FParsedOverride
	{
		FString Raw;
		UClass* Class = nullptr;
		FString Path;
		FString Value;
		bool bMatched = false;
	};

	bool ParseOverride(const FString& Raw, bool bWithClass, FParsedOverride& Out, FString& OutError)
	{
		Out.Raw = Raw;
		FString Target;
		if (!Raw.Split(TEXT("="), &Target, &Out.Value) || Target.TrimStartAndEnd().IsEmpty())
		{
			OutError = FString::Printf(TEXT("Override '%s' is not %s"), *Raw,
				bWithClass ? TEXT("Class:Path=Value") : TEXT("Path=Value"));
			return false;
		}
		Target.TrimStartAndEndInline();
		Out.Value.TrimStartAndEndInline();
		if (!bWithClass)
		{
			Out.Path = Target;
			return true;
		}
		FString ClassName;
		if (!Target.Split(TEXT(":"), &ClassName, &Out.Path) || ClassName.IsEmpty() || Out.Path.IsEmpty())
		{
			OutError = FString::Printf(TEXT("Override '%s' is not Class:Path=Value"), *Raw);
			return false;
		}
		// A short name (Texture2D) or a class path (/Script/Engine.Texture2D), the path checked before the lookup.
		if (!ClassName.Contains(TEXT("/")))
		{
			Out.Class = UClass::TryFindTypeSlow<UClass>(ClassName);
		}
		else if (FPackageName::IsValidObjectPath(ClassName))
		{
			Out.Class = FindObject<UClass>(nullptr, *ClassName);
		}
		if (!Out.Class)
		{
			OutError = FString::Printf(TEXT("Override '%s': no class named '%s'"), *Raw, *ClassName);
			return false;
		}
		return true;
	}

	FString EnumName(const UEnum* Enum, int64 Value)
	{
		return Enum ? Enum->GetNameStringByValue(Value) : FString::FromInt(static_cast<int32>(Value));
	}

	FString JoinMaterials(const TArray<UMaterialInterface*>& Materials)
	{
		TArray<FString> Paths;
		for (const UMaterialInterface* Material : Materials)
		{
			Paths.Add(Material ? Material->GetPathName() : TEXT("None"));
		}
		return FString::Join(Paths, TEXT(","));
	}

	// The settings the report lists for one asset (FVibeUEImportedAsset::Settings).
	TArray<FString> ImportedAssetSettings(UObject* Asset)
	{
		TArray<FString> Settings;
		auto Add = [&Settings](const TCHAR* Name, const FString& Value)
		{
			Settings.Add(FString::Printf(TEXT("%s=%s"), Name, *Value));
		};
		auto Bool = [](bool bValue) { return FString(bValue ? TEXT("True") : TEXT("False")); };
		if (UStaticMesh* Mesh = Cast<UStaticMesh>(Asset))
		{
			TArray<UMaterialInterface*> Materials;
			for (const FStaticMaterial& Slot : Mesh->GetStaticMaterials())
			{
				Materials.Add(Slot.MaterialInterface);
			}
			Add(TEXT("LODs"), FString::FromInt(Mesh->GetNumSourceModels()));
			Add(TEXT("Nanite"), Bool(Mesh->IsNaniteEnabled()));
			Add(TEXT("LODGroup"), Mesh->GetLODGroup().ToString());
			Add(TEXT("RecomputeNormals"), Mesh->GetNumSourceModels() > 0
				? Bool(Mesh->GetSourceModel(0).BuildSettings.bRecomputeNormals) : FString());
			Add(TEXT("Materials"), JoinMaterials(Materials));
		}
		else if (USkeletalMesh* Skeletal = Cast<USkeletalMesh>(Asset))
		{
			TArray<UMaterialInterface*> Materials;
			for (const FSkeletalMaterial& Slot : Skeletal->GetMaterials())
			{
				Materials.Add(Slot.MaterialInterface);
			}
			const FSkeletalMeshLODInfo* Lod0 = Skeletal->GetLODInfo(0);
			Add(TEXT("LODs"), FString::FromInt(Skeletal->GetLODNum()));
			Add(TEXT("Nanite"), Bool(Skeletal->IsNaniteEnabled()));
			Add(TEXT("RecomputeNormals"), Lod0 ? Bool(Lod0->BuildSettings.bRecomputeNormals) : FString());
			Add(TEXT("Skeleton"), GetPathNameSafe(Skeletal->GetSkeleton()));
			Add(TEXT("PhysicsAsset"), GetPathNameSafe(Skeletal->GetPhysicsAsset()));
			Add(TEXT("Materials"), JoinMaterials(Materials));
		}
		else if (UTexture* Texture = Cast<UTexture>(Asset))
		{
			Add(TEXT("SRGB"), Bool(Texture->SRGB));
			Add(TEXT("CompressionSettings"),
				EnumName(StaticEnum<TextureCompressionSettings>(), Texture->CompressionSettings));
			Add(TEXT("LODGroup"), EnumName(StaticEnum<TextureGroup>(), Texture->LODGroup));
			Add(TEXT("FlipGreenChannel"), Bool(Texture->bFlipGreenChannel));
		}
		else if (UMaterialInstance* Instance = Cast<UMaterialInstance>(Asset))
		{
			Add(TEXT("Parent"), GetPathNameSafe(Instance->Parent));
		}
		return Settings;
	}

	FVibeUEImportedAsset DescribeImportedAsset(UObject* Asset)
	{
		FVibeUEImportedAsset Entry;
		Entry.Path = Asset->GetPathName();
		Entry.AssetClass = Asset->GetClass()->GetName();
		Entry.Settings = ImportedAssetSettings(Asset);
		return Entry;
	}
}

// ========== Texture Operations ==========

FString UAssetDiscoveryService::ImportAsset(
	const FString& SourceFilePath,
	const FString& DestinationFolder,
	const FString& AssetName,
	FString& OutError)
{
	VIBEUE_REFUSE_ASSET_WRITE_DURING_PIE("AssetDiscoveryService.import_asset");
	OutError.Empty();

	FString FinalName;
	FString Folder;
	if (!ResolveImportArguments(SourceFilePath, DestinationFolder, AssetName, FinalName, Folder, OutError))
	{
		return FString();
	}

	// Image formats take the fast texture-factory path; everything else goes through AssetImportTask.
	const FString Ext = FPaths::GetExtension(SourceFilePath).ToLower();
	if (!IsImageImportExtension(Ext))
	{
		const FString Imported = ImportThroughAssetTools(SourceFilePath, Folder, FinalName, OutError);
		if (!Imported.IsEmpty())
		{
			UE_LOG(LogTemp, Log, TEXT("UAssetDiscoveryService::ImportAsset: imported '%s' -> '%s'"), *SourceFilePath, *Imported);
		}
		return Imported;
	}

	// Images keep this path, which saves each texture itself; other formats take AssetImportTask above.
	UObject* NewObj = ImportImageWithTextureFactory(SourceFilePath, Folder, FinalName, Ext, true, OutError);
	if (!NewObj)
	{
		return FString();
	}

	UE_LOG(LogTemp, Log, TEXT("UAssetDiscoveryService::ImportAsset: imported '%s' -> '%s'"), *SourceFilePath,
		*NewObj->GetPathName());
	return NewObj->GetPathName();
}

FVibeUEImportReport UAssetDiscoveryService::ImportAssetWithOptions(
	const FString& SourceFilePath,
	const FString& DestinationFolder,
	const FString& AssetName,
	const TArray<FString>& PipelineOverrides,
	const TArray<FString>& AssetOverrides)
{
	VIBEUE_REFUSE_ASSET_WRITE_DURING_PIE("AssetDiscoveryService.import_asset_with_options");
	FVibeUEImportReport Report;
	auto Fail = [&Report](const TCHAR* Code, const FString& Message)
	{
		Report.ErrorCode = Code;
		Report.ErrorMessage = Message;
		return Report;
	};

	FString FinalName;
	FString Folder;
	FString ArgumentError;
	if (!ResolveImportArguments(SourceFilePath, DestinationFolder, AssetName, FinalName, Folder, ArgumentError))
	{
		return Fail(TEXT("INVALID_ARGUMENTS"), ArgumentError);
	}
	if (!ValidateImportDestination(Folder, ArgumentError))
	{
		return Fail(TEXT("INVALID_ARGUMENTS"), ArgumentError);
	}
	const FString Ext = FPaths::GetExtension(SourceFilePath).ToLower();
	const bool bImage = IsImageImportExtension(Ext);
	FString ThreadError;
	if (!bImage && RefuseSynchronousImport(ThreadError))
	{
		return Fail(TEXT("REFUSED"), ThreadError);
	}

	// Every override is checked before anything is imported.
	TArray<FParsedOverride> ParsedAssetOverrides;
	for (const FString& Raw : AssetOverrides)
	{
		FParsedOverride& Parsed = ParsedAssetOverrides.AddDefaulted_GetRef();
		FResolvedProperty Resolved;
		FString OverrideError;
		if (!ParseOverride(Raw, true, Parsed, OverrideError))
		{
			return Fail(TEXT("BAD_OVERRIDE"), OverrideError);
		}
		if (ResolvePropertyPath(Parsed.Class, nullptr, nullptr, Parsed.Path, true, Resolved, OverrideError)
			!= EPropertyPathMiss::None)
		{
			return Fail(TEXT("BAD_OVERRIDE"), FString::Printf(TEXT("Override '%s': %s"), *Raw, *OverrideError));
		}
		FString Diagnostic;
		if (!CanImportPropertyText(Resolved.Leaf, Parsed.Value, Diagnostic))
		{
			return Fail(TEXT("BAD_OVERRIDE"), BadValueMessage(Raw, Parsed.Value, Resolved.Leaf, Diagnostic));
		}
	}

	// Pipeline overrides go on duplicates of the default stack for this file (GetPipelineStackFromSourceData copies),
	// handed to the import as a UInterchangePipelineStackOverride. Kept rooted until the import is done.
	UInterchangePipelineStackOverride* StackOverride = nullptr;
	TArray<UObject*> Rooted;
	ON_SCOPE_EXIT
	{
		for (UObject* Object : Rooted)
		{
			Object->RemoveFromRoot();
		}
	};
	if (PipelineOverrides.Num() > 0)
	{
		if (bImage)
		{
			return Fail(TEXT("NOT_INTERCHANGE"), FString::Printf(TEXT("'%s' is an image: images are imported with the "
				"texture factory, not Interchange, so pipeline overrides do not apply. Use asset overrides such as "
				"Texture2D:SRGB=False"), *SourceFilePath));
		}
		UInterchangeSourceData* SourceData = UInterchangeManager::CreateSourceData(SourceFilePath);
		if (SourceData)
		{
			SourceData->AddToRoot();
			Rooted.Add(SourceData);
		}
		if (!SourceData || !UInterchangeManager::IsInterchangeImportEnabled()
			|| !UInterchangeManager::GetInterchangeManager().CanTranslateSourceData(SourceData))
		{
			return Fail(TEXT("NOT_INTERCHANGE"), FString::Printf(TEXT("Interchange does not import '%s' in this editor "
				"(a legacy importer would), so pipeline overrides would be ignored"), *SourceFilePath));
		}
		TArray<UInterchangePipelineBase*> Pipelines =
			UInterchangeProjectSettingsScript::GetPipelineStackFromSourceData(false, SourceData);
		Pipelines.Remove(nullptr);
		if (Pipelines.IsEmpty())
		{
			return Fail(TEXT("NOT_INTERCHANGE"),
				FString::Printf(TEXT("No default Interchange pipeline stack for '%s'"), *SourceFilePath));
		}
		for (UInterchangePipelineBase* Pipeline : Pipelines)
		{
			Pipeline->AddToRoot();
			Rooted.Add(Pipeline);
		}
		for (const FString& Raw : PipelineOverrides)
		{
			FParsedOverride Parsed;
			FString OverrideError;
			if (!ParseOverride(Raw, false, Parsed, OverrideError))
			{
				return Fail(TEXT("BAD_OVERRIDE"), OverrideError);
			}
			TArray<FString> Misses;
			for (UInterchangePipelineBase* Pipeline : Pipelines)
			{
				FResolvedProperty Resolved;
				FString Miss;
				const EPropertyPathMiss Kind =
					ResolvePropertyPath(Pipeline->GetClass(), Pipeline, Pipeline, Parsed.Path, false, Resolved, Miss);
				if (Kind == EPropertyPathMiss::NotEditable || Kind == EPropertyPathMiss::ObjectValue
					|| Kind == EPropertyPathMiss::LeafType)
				{
					return Fail(TEXT("BAD_OVERRIDE"), FString::Printf(TEXT("Override '%s': %s"), *Raw, *Miss));
				}
				if (Kind != EPropertyPathMiss::None)
				{
					Misses.Add(Miss);
					continue;
				}
				void* Data = Resolved.Leaf->ContainerPtrToValuePtr<void>(Resolved.Container);
				FString Diagnostic;
				if (!ImportPropertyText(Resolved.Leaf, Parsed.Value, Data, Resolved.Owner, Diagnostic))
				{
					return Fail(TEXT("BAD_OVERRIDE"), BadValueMessage(Raw, Parsed.Value, Resolved.Leaf, Diagnostic));
				}
				Parsed.bMatched = true;
				Report.AppliedPipelineOverrides.Add(FString::Printf(TEXT("%s.%s=%s"), *Pipeline->GetName(),
					*Parsed.Path, *ExportPropertyText(Resolved)));
			}
			if (!Parsed.bMatched)
			{
				return Fail(TEXT("BAD_OVERRIDE"),
					FString::Printf(TEXT("Override '%s' matches no pipeline of the stack: %s"),
					*Raw, *FString::Join(Misses, TEXT("; "))));
			}
		}
		StackOverride = NewObject<UInterchangePipelineStackOverride>();
		StackOverride->AddToRoot();
		Rooted.Add(StackOverride);
		for (UInterchangePipelineBase* Pipeline : Pipelines)
		{
			StackOverride->AddPipeline(Pipeline);
		}
	}

	// The import, with replacement and without its own save.
	FString ImportError;
	TArray<FString> ImportedPaths;
	if (bImage)
	{
		Report.Importer = TEXT("TextureFactory");
		if (UObject* Texture = ImportImageWithTextureFactory(SourceFilePath, Folder, FinalName, Ext, false, ImportError))
		{
			Report.MainAsset = Texture->GetPathName();
			ImportedPaths.Add(Report.MainAsset);
		}
	}
	else
	{
		FAssetToolsImportExtras Extras;
		Extras.Options = StackOverride;
		Report.MainAsset = ImportThroughAssetTools(SourceFilePath, Folder, FinalName, ImportError, &ImportedPaths,
			&Extras);
		Report.Importer = Extras.bUsedInterchange ? TEXT("Interchange") : TEXT("Factory");
	}

#if WITH_DEV_AUTOMATION_TESTS
	const bool bTestSeams = ImportOptionsTestSeamsActive(Folder);
	if (bTestSeams && CVarImportOptionsTestExtraPath.GetValueOnGameThread() != TEXT("0"))
	{
		ImportedPaths.Add(CVarImportOptionsTestExtraPath.GetValueOnGameThread());
	}
	if (bTestSeams && CVarImportOptionsTestMainAsset.GetValueOnGameThread() != TEXT("0"))
	{
		Report.MainAsset = CVarImportOptionsTestMainAsset.GetValueOnGameThread();
	}
	if (bTestSeams && CVarImportOptionsTestFail.GetValueOnGameThread() == 1)
	{
		ImportError = TEXT("Test seam: injected import error");
	}
#endif

	// Only assets whose package is in DestinationFolder are overridden, described and saved by this call; anything else
	// the importer reports (an existing asset it reused or changed elsewhere) is listed in OutsideAssets and excluded.
	// Scope is the package of the object a path resolves to (ResolveObject follows redirectors, SoftObjectPath.cpp
	// ~924), so an in-folder redirector to an asset elsewhere is outside too.
	ImportedPaths.Sort();
	const FString Prefix = Folder + TEXT("/");
	TArray<UObject*> Assets;
	TArray<FString> Unresolved;
	for (const FString& Path : ImportedPaths)
	{
		UObject* Asset = FSoftObjectPath(Path).ResolveObject();
		const FString Package = Asset ? Asset->GetPackage()->GetName() : FPackageName::ObjectPathToPackageName(Path);
		if (!Package.StartsWith(Prefix))
		{
			Report.OutsideAssets.Add(Path);
			continue;
		}
		if (Asset)
		{
			Assets.AddUnique(Asset);
		}
		else
		{
			Unresolved.Add(Path);
		}
	}
	// Assets is described now, so every failure from here on lists what the import made, and again after the overrides.
	auto DescribeAssets = [&Report, &Assets]()
	{
		Report.Assets.Reset();
		for (UObject* Asset : Assets)
		{
			Report.Assets.Add(DescribeImportedAsset(Asset));
		}
	};
	DescribeAssets();
	if (!ImportError.IsEmpty() || Report.MainAsset.IsEmpty())
	{
		return Fail(TEXT("IMPORT_FAILED"), ImportError.IsEmpty()
			? FString::Printf(TEXT("Nothing was imported from '%s'"), *SourceFilePath) : ImportError);
	}
	// Success needs the main asset itself in scope: resolved, and one of Assets.
	if (!Assets.Contains(FSoftObjectPath(Report.MainAsset).ResolveObject()))
	{
		return Fail(TEXT("IMPORT_FAILED"), FString::Printf(TEXT("The main asset '%s' is not an imported asset in '%s' "
			"(unresolved, or its package is elsewhere)"), *Report.MainAsset, *Folder));
	}
	// A reported path in the folder that resolves to nothing could be neither described nor saved: not a success.
	if (!Unresolved.IsEmpty())
	{
		return Fail(TEXT("IMPORT_FAILED"), FString::Printf(TEXT("The importer reported '%s' in '%s', but it does not "
			"resolve to an object"), *FString::Join(Unresolved, TEXT("', '")), *Folder));
	}

	// Asset overrides, with the notifications a Details panel edit sends (PreEditChange / PostEditChangeProperty).
	for (FParsedOverride& Parsed : ParsedAssetOverrides)
	{
		for (UObject* Asset : Assets)
		{
			FResolvedProperty Resolved;
			FString Miss;
			if (!Asset->IsA(Parsed.Class)
				|| ResolvePropertyPath(Asset->GetClass(), Asset, nullptr, Parsed.Path, true, Resolved, Miss)
				!= EPropertyPathMiss::None)
			{
				continue;
			}
			Resolved.Owner = Asset;
			Asset->Modify();
			Asset->PreEditChange(Resolved.Member);
			FString Diagnostic;
			bool bSet = ImportPropertyText(Resolved.Leaf, Parsed.Value,
				Resolved.Leaf->ContainerPtrToValuePtr<void>(Resolved.Container), Asset, Diagnostic);
#if WITH_DEV_AUTOMATION_TESTS
			bSet = bSet && !(bTestSeams && CVarImportOptionsTestFail.GetValueOnGameThread() == 2);
#endif
			FPropertyChangedEvent Changed(Resolved.Leaf, EPropertyChangeType::ValueSet);
			Changed.SetActiveMemberProperty(Resolved.Member);
			Asset->PostEditChangeProperty(Changed);
			if (!bSet)
			{
				DescribeAssets();
				return Fail(TEXT("OVERRIDE_FAILED"), FString::Printf(TEXT("Override '%s' could not be set on %s%s"),
					*Parsed.Raw, *Asset->GetPathName(), *(Diagnostic.IsEmpty() ? FString() : TEXT(": ") + Diagnostic)));
			}
			Parsed.bMatched = true;
			Report.AppliedAssetOverrides.Add(FString::Printf(TEXT("%s:%s=%s"), *Asset->GetPathName(), *Parsed.Path,
				*ExportPropertyText(Resolved)));
		}
		if (!Parsed.bMatched)
		{
			Report.UnmatchedAssetOverrides.Add(Parsed.Raw);
		}
	}

	DescribeAssets();
	for (UObject* Asset : Assets)
	{
		if (!UEditorAssetLibrary::SaveLoadedAsset(Asset, false))
		{
			return Fail(TEXT("SAVE_FAILED"),
				FString::Printf(TEXT("Could not save imported asset: %s"), *Asset->GetPathName()));
		}
	}
	Report.bSaved = true;
	Report.bSuccess = true;
	return Report;
}

FFreshMeshImportResult UAssetDiscoveryService::ImportMeshIntoFreshFolder(const FString& SourceFilePath, const FString& DestinationFolder)
{
	VIBEUE_REFUSE_ASSET_WRITE_DURING_PIE("AssetDiscoveryService.import_mesh_into_fresh_folder");
	FFreshMeshImportResult Result;
	FString Folder = DestinationFolder;
	Folder.RemoveFromEnd(TEXT("/"));
	FString DiskFolder;
	if (!IsInGameThread() || !Folder.StartsWith(TEXT("/Game/")) || !FPackageName::IsValidLongPackageName(Folder)
		|| !FPackageName::TryConvertLongPackageNameToFilename(Folder, DiskFolder))
	{
		Result.ErrorMessage = TEXT("Expected a valid /Game subfolder on the editor game thread");
		return Result;
	}
	const FString Ext = FPaths::GetExtension(SourceFilePath).ToLower();
	if (!(Ext == TEXT("fbx") || Ext == TEXT("obj") || Ext == TEXT("gltf") || Ext == TEXT("glb")) || !FPaths::FileExists(SourceFilePath))
	{
		Result.ErrorMessage = TEXT("Expected an existing FBX, OBJ, glTF or GLB mesh file");
		return Result;
	}
	IAssetRegistry& Registry = FModuleManager::LoadModuleChecked<FAssetRegistryModule>("AssetRegistry").Get();
	TArray<FString> Entries;
	IFileManager::Get().FindFiles(Entries, *(DiskFolder / TEXT("*")), true, true);
	if (!Entries.IsEmpty() || Registry.HasAssets(FName(*Folder), true) || FPackageName::DoesPackageExist(Folder))
	{
		Result.ErrorMessage = FString::Printf(TEXT("Destination is occupied: %s"), *Folder);
		return Result;
	}

	TArray<FString> Imported;
	Result.MainAsset = ImportThroughAssetTools(SourceFilePath, Folder, FPaths::GetBaseFilename(SourceFilePath), Result.ErrorMessage, &Imported);
	const FString Prefix = Folder + TEXT("/");
	for (const FString& Path : Imported)
	{
		if (Path.StartsWith(Prefix))
		{
			Result.CreatedAssets.AddUnique(Path);
		}
		else
		{
			Result.ErrorMessage = FString::Printf(TEXT("Importer reported an object outside the destination: %s"), *Path);
		}
	}
	// Include partial package outputs which the factory registered but omitted from the task.
	TArray<FAssetData> Assets;
	Registry.GetAssetsByPath(FName(*Folder), Assets, true);
	for (const FAssetData& Asset : Assets)
	{
		Result.CreatedAssets.AddUnique(Asset.GetObjectPathString());
	}
	Result.CreatedAssets.Sort();
	auto RecordMaterial = [&Result](const UMaterialInterface* Material)
	{
		if (Material && !Result.CreatedAssets.Contains(Material->GetPathName()))
		{
			Result.ExternalMaterials.AddUnique(Material->GetPathName());
		}
	};
	for (const FString& Path : Result.CreatedAssets)
	{
		UObject* Object = FSoftObjectPath(Path).ResolveObject();
		if (const UStaticMesh* Mesh = Cast<UStaticMesh>(Object))
		{
			for (const FStaticMaterial& Slot : Mesh->GetStaticMaterials())
			{
				RecordMaterial(Slot.MaterialInterface);
			}
		}
		else if (const USkeletalMesh* Skeletal = Cast<USkeletalMesh>(Object))
		{
			for (const FSkeletalMaterial& Slot : Skeletal->GetMaterials())
			{
				RecordMaterial(Slot.MaterialInterface);
			}
		}
	}
	Result.ExternalMaterials.Sort();
	UObject* Main = FSoftObjectPath(Result.MainAsset).ResolveObject();
	if (Result.ErrorMessage.IsEmpty() && !Cast<UStaticMesh>(Main) && !Cast<USkeletalMesh>(Main))
	{
		Result.ErrorMessage = TEXT("Import did not produce a mesh");
	}
	if (!Result.ErrorMessage.IsEmpty())
	{
		return Result;
	}
	for (const FString& Path : Result.CreatedAssets)
	{
		UObject* Asset = FSoftObjectPath(Path).ResolveObject();
		if (!Asset || !UEditorAssetLibrary::SaveLoadedAsset(Asset, false))
		{
			Result.ErrorMessage = FString::Printf(TEXT("Could not save imported asset: %s"), *Path);
			return Result;
		}
	}
	Result.bSuccess = true;
	return Result;
}

bool UAssetDiscoveryService::ReimportAsset(
	const FString& AssetPath,
	const FString& NewSourcePath,
	FString& OutSourceFileUsed,
	FString& OutError)
{
	VIBEUE_REFUSE_ASSET_WRITE_DURING_PIE("AssetDiscoveryService.reimport_asset");
	OutSourceFileUsed.Empty();
	OutError.Empty();

	if (AssetPath.IsEmpty())
	{
		OutError = TEXT("AssetPath is required");
		return false;
	}

	if (!UEditorAssetLibrary::DoesAssetExist(AssetPath))
	{
		OutError = FString::Printf(TEXT("Asset was not found: %s"), *AssetPath);
		return false;
	}

	UObject* Asset = VibeUE::LoadAssetAnyState(AssetPath);
	if (!Asset)
	{
		OutError = FString::Printf(TEXT("Asset was not found or could not be loaded: %s"), *AssetPath);
		return false;
	}

	FReimportManager* ReimportManager = FReimportManager::Instance();
	if (!ReimportManager)
	{
		OutError = TEXT("Unreal's reimport manager is unavailable");
		return false;
	}

	FString ReplacementSource;
	if (!NewSourcePath.IsEmpty())
	{
		ReplacementSource = FPaths::ConvertRelativePathToFull(NewSourcePath);
		FPaths::NormalizeFilename(ReplacementSource);
		if (!FPaths::FileExists(ReplacementSource))
		{
			OutError = FString::Printf(TEXT("New source file does not exist: %s"), *ReplacementSource);
			return false;
		}

		// Let the registered handler update the correct import-data representation. This
		// works for both Interchange and legacy factories without asset-type branching.
		ReimportManager->UpdateReimportPath(Asset, ReplacementSource, INDEX_NONE);
	}

	TArray<FString> SourceFiles;
	if (!ReimportManager->CanReimport(Asset, &SourceFiles))
	{
		OutError = FString::Printf(
			TEXT("No registered reimport handler supports asset '%s'%s"),
			*AssetPath,
			ReplacementSource.IsEmpty() ? TEXT("") : TEXT(" with the supplied source file"));
		return false;
	}

	if (SourceFiles.IsEmpty())
	{
		OutError = FString::Printf(TEXT("Asset has no stored source file: %s"), *AssetPath);
		return false;
	}

	// Report the selected source even when validation or the handler later fails. This makes
	// failure responses actionable, especially for assets whose stored source has moved.
	OutSourceFileUsed = ReplacementSource.IsEmpty()
		? UAssetImportData::ResolveImportFilename(SourceFiles[0], Asset->GetOutermost())
		: ReplacementSource;
	FPaths::NormalizeFilename(OutSourceFileUsed);

	for (const FString& SourceFile : SourceFiles)
	{
		if (SourceFile.IsEmpty())
		{
			OutError = FString::Printf(TEXT("Asset has an empty stored source file: %s"), *AssetPath);
			return false;
		}
		FString ResolvedSourceFile = UAssetImportData::ResolveImportFilename(SourceFile, Asset->GetOutermost());
		FPaths::NormalizeFilename(ResolvedSourceFile);
		if (!FPaths::FileExists(ResolvedSourceFile))
		{
			OutError = FString::Printf(TEXT("Stored source file does not exist: %s"), *ResolvedSourceFile);
			return false;
		}
	}

	const bool bReimported = ReimportManager->Reimport(
		Asset,
		/*bAskForNewFileIfMissing=*/ false,
		/*bShowNotification=*/ false,
		/*PreferredReimportFile=*/ TEXT(""),
		/*SpecifiedReimportHandler=*/ nullptr,
		/*SourceFileIndex=*/ INDEX_NONE,
		/*bForceNewFile=*/ false,
		/*bAutomated=*/ true);

	if (!bReimported)
	{
		OutError = FString::Printf(
			TEXT("Reimport failed for asset '%s' using source file '%s'. See the Unreal log for handler details."),
			*AssetPath,
			*OutSourceFileUsed);
		return false;
	}

	UE_LOG(LogTemp, Log, TEXT("UAssetDiscoveryService::ReimportAsset: reimported '%s' from '%s'"),
		*AssetPath, *OutSourceFileUsed);
	return true;
}

namespace VibeUETextureExport
{
	/** The texture whose source an exporter would read (a VirtualTextureBuilder exports its built texture) */
	UTexture* TextureOf(UObject* Object)
	{
		if (UVirtualTextureBuilder* Builder = Cast<UVirtualTextureBuilder>(Object))
		{
			return Builder->Texture;
		}
		return Cast<UTexture>(Object);
	}

	struct FFormat
	{
		UClass* ExporterClass = nullptr;
		FString Extension;
	};

	/**
	 * Every binary exporter whose SupportsObject accepts Object, with each of its extensions. Callers must have
	 * ruled out a texture without source data first: UTextureExporterGeneric::SupportsObject does check(0) on a
	 * UTexture2D whose Source is not valid (EditorFactories.cpp), and UExporter::FindExporter asks every registered
	 * exporter, so even AssetTools' export of such a texture asserts.
	 */
	TArray<FFormat> FindFormats(UObject* Object)
	{
		TArray<FFormat> Formats;
		for (TObjectIterator<UClass> It; It; ++It)
		{
			UClass* Class = *It;
			if (!Class->IsChildOf(UExporter::StaticClass())
				|| Class->HasAnyClassFlags(CLASS_Abstract | CLASS_Deprecated | CLASS_NewerVersionExists))
			{
				continue;
			}
			const UExporter* Default = Class->GetDefaultObject<UExporter>();
			if (!Default || Default->bText || !Default->SupportedClass || !Object->IsA(Default->SupportedClass)
				|| !Default->SupportsObject(Object))
			{
				continue;
			}
			for (const FString& Extension : Default->FormatExtension)
			{
				if (!Extension.IsEmpty() && Extension != TEXT("*"))
				{
					Formats.Add({ Class, Extension });
				}
			}
		}
		return Formats;
	}

	FString DescribeFormats(const TArray<FFormat>& Formats)
	{
		TArray<FString> Names;
		for (const FFormat& Format : Formats)
		{
			Names.AddUnique(Format.Extension.ToLower());
		}
		Names.Sort();
		return Names.Num() > 0 ? FString::Join(Names, TEXT(", ")) : FString(TEXT("none"));
	}

	FString DescribeSource(const UTexture* Texture)
	{
		if (!Texture || !Texture->Source.IsValid())
		{
			return TEXT("no source");
		}
		const UEnum* FormatEnum = StaticEnum<ETextureSourceFormat>();
		const FString Format = FormatEnum ? FormatEnum->GetNameStringByValue(static_cast<int64>(Texture->Source.GetFormat())) : FString();
		return FString::Printf(TEXT("source %s %lldx%lld%s"), *Format, Texture->Source.GetSizeX(), Texture->Source.GetSizeY(),
			Texture->VirtualTextureStreaming ? TEXT(", virtual texture") : TEXT(""));
	}

	UObject* LoadExportable(const FString& AssetPath)
	{
		// An object path finds in-memory objects too (a texture made in this session); a package path finds the package,
		// which is not exportable, so fall through to the asset load
		if (UObject* Found = StaticFindObject(UObject::StaticClass(), nullptr, *AssetPath))
		{
			if (TextureOf(Found))
			{
				return Found;
			}
		}
		return VibeUE::LoadAssetAnyState(AssetPath);   // PIE-safe (#705)
	}
}

bool UAssetDiscoveryService::ExportTexture(const FString& AssetPath, const FString& ExportFilePath, FString& OutWrittenPath, FString& OutError)
{
	OutWrittenPath.Reset();
	OutError.Reset();
	if (AssetPath.IsEmpty() || ExportFilePath.IsEmpty())
	{
		OutError = TEXT("AssetPath and ExportFilePath must both be given");
		return false;
	}

	UObject* Object = VibeUETextureExport::LoadExportable(AssetPath);
	UTexture* Texture = Object ? VibeUETextureExport::TextureOf(Object) : nullptr;
	if (!Texture)
	{
		OutError = Object
			? FString::Printf(TEXT("'%s' is a %s, not a texture"), *AssetPath, *Object->GetClass()->GetName())
			: FString::Printf(TEXT("no texture at '%s'"), *AssetPath);
		return false;
	}
	if (Object->GetPackage()->HasAnyPackageFlags(PKG_DisallowExport))
	{
		OutError = FString::Printf(TEXT("'%s' is in a package that disallows export"), *AssetPath);
		return false;
	}

	// Before any SupportsObject call: the generic texture exporters check(0) on a Texture2D without source data
	if (!Texture->Source.IsValid() && !Texture->IsA<UTextureRenderTarget>())
	{
		OutError = FString::Printf(TEXT("'%s' has no source data to export (made at run time, cooked, or its source was stripped)"), *AssetPath);
		return false;
	}

	FString FilePath = ExportFilePath;
	if (FPaths::IsRelative(FilePath))
	{
		FilePath = FPaths::Combine(FPaths::ProjectDir(), FilePath);
	}
	FilePath = FPaths::ConvertRelativePathToFull(FilePath);
	FPaths::NormalizeFilename(FilePath);
	const FString Extension = FPaths::GetExtension(FilePath);

	const TArray<VibeUETextureExport::FFormat> Formats = VibeUETextureExport::FindFormats(Object);
	if (Extension.IsEmpty())
	{
		OutError = FString::Printf(TEXT("'%s' has no extension; this texture (%s) can be written as: %s"),
			*ExportFilePath, *VibeUETextureExport::DescribeSource(Texture), *VibeUETextureExport::DescribeFormats(Formats));
		return false;
	}
	const VibeUETextureExport::FFormat* Chosen = Formats.FindByPredicate([&Extension](const VibeUETextureExport::FFormat& Format)
	{
		return Format.Extension.Equals(Extension, ESearchCase::IgnoreCase);
	});
	if (!Chosen)
	{
		OutError = FString::Printf(TEXT("no exporter writes this texture (%s) as .%s; it can be written as: %s"),
			*VibeUETextureExport::DescribeSource(Texture), *Extension.ToLower(), *VibeUETextureExport::DescribeFormats(Formats));
		return false;
	}

	UExporter* Exporter = NewObject<UExporter>(GetTransientPackage(), Chosen->ExporterClass);
	const int32 FileCount = Exporter->GetFileCount(Object);
	if (FileCount != 1)
	{
		OutError = FString::Printf(TEXT("this texture's source is %d images (UDIM blocks x layers) and would need %d files; ExportTexture writes one file"),
			FileCount, FileCount);
		return false;
	}

	FBufferArchive64 Buffer;
	const bool bExported = Exporter->ExportBinary(Object, *Chosen->Extension, Buffer, GWarn, 0, 0);
	if (!bExported || Buffer.Num() == 0)
	{
		OutError = FString::Printf(TEXT("%s produced no data for '%s'"), *Chosen->ExporterClass->GetName(), *AssetPath);
		return false;
	}

	const FString Directory = FPaths::GetPath(FilePath);
	if (!Directory.IsEmpty() && !IFileManager::Get().DirectoryExists(*Directory) && !IFileManager::Get().MakeDirectory(*Directory, true))
	{
		OutError = FString::Printf(TEXT("could not create directory '%s'"), *Directory);
		return false;
	}
	if (!FFileHelper::SaveArrayToFile(Buffer, *FilePath))
	{
		OutError = FString::Printf(TEXT("could not write '%s'"), *FilePath);
		return false;
	}
	const int64 WrittenSize = IFileManager::Get().FileSize(*FilePath);
	if (WrittenSize != Buffer.Num())
	{
		OutError = FString::Printf(TEXT("'%s' is %lld bytes on disk after writing %lld"), *FilePath, WrittenSize, static_cast<int64>(Buffer.Num()));
		return false;
	}

	OutWrittenPath = FilePath;
	UE_LOG(LogTemp, Log, TEXT("UAssetDiscoveryService::ExportTexture: %s -> %s (%s, %lld bytes)"),
		*AssetPath, *FilePath, *Chosen->ExporterClass->GetName(), WrittenSize);
	return true;
}

namespace VibeUEMeshSummary
{
	double Round2(double Value)
	{
		return FMath::RoundToDouble(Value * 100.0) / 100.0;
	}

	FVector Round2(const FVector& Value)
	{
		return FVector(Round2(Value.X), Round2(Value.Y), Round2(Value.Z));
	}

	FString TraceFlagName(ECollisionTraceFlag Flag)
	{
		switch (Flag)
		{
		case CTF_UseDefault: return TEXT("UseDefault");
		case CTF_UseSimpleAndComplex: return TEXT("SimpleAndComplex");
		case CTF_UseSimpleAsComplex: return TEXT("UseSimpleAsComplex");
		case CTF_UseComplexAsSimple: return TEXT("UseComplexAsSimple");
		default: return TEXT("?");
		}
	}

	/** The Nanite settings that differ from a default FMeshNaniteSettings, as "Name=Value" (reflection, so new
	 *  engine fields are covered without a code change) */
	TArray<FString> ChangedNaniteSettings(const FMeshNaniteSettings& Settings)
	{
		TArray<FString> Changed;
		const FMeshNaniteSettings Defaults;
		const UScriptStruct* Struct = FMeshNaniteSettings::StaticStruct();
		for (TFieldIterator<FProperty> It(Struct); It; ++It)
		{
			const FProperty* Property = *It;
			if (Property->GetFName() == TEXT("bEnabled"))
			{
				continue; // reported as bNanite
			}
			const void* Value = Property->ContainerPtrToValuePtr<void>(&Settings);
			const void* Default = Property->ContainerPtrToValuePtr<void>(&Defaults);
			if (!Property->Identical(Value, Default))
			{
				FString Text;
				Property->ExportTextItem_Direct(Text, Value, Default, nullptr, PPF_None);
				if (Text.Len() > 120)
				{
					Text = Text.Left(117) + TEXT("...");
				}
				Changed.Add(FString::Printf(TEXT("%s=%s"), *Property->GetName(), *Text));
			}
		}
		return Changed;
	}

	/** The skeletal mesh part of MeshSummary: the same fields, read from the skeletal render data. The collision fields
	 *  stay empty (a skeletal mesh collides through its physics asset) and bAutoComputeLodScreenSize stays false. */
	FVibeUEMeshSummary SkeletalMeshSummary(USkeletalMesh* Mesh)
	{
		FVibeUEMeshSummary Summary;

		// Render data is rebuilt asynchronously after an edit: read it once it is there, as the static path does.
		// (GetResourceForRendering waits on its own; GetNaniteSettings does not, and GetBounds waits only for a
		// read lock)
		FSkinnedAssetCompilingManager::Get().FinishCompilation({ Mesh });

		Summary.Mesh = Mesh->GetPathName();
		const FBox Box = Mesh->GetBounds().GetBox();
		Summary.BoundsMin = Round2(Box.Min);
		Summary.BoundsMax = Round2(Box.Max);

		if (const FSkeletalMeshRenderData* RenderData = Mesh->GetResourceForRendering())
		{
			for (int32 LodIndex = 0; LodIndex < RenderData->LODRenderData.Num(); ++LodIndex)
			{
				const FSkeletalMeshLODRenderData& Lod = RenderData->LODRenderData[LodIndex];
				FVibeUEMeshLodSummary LodSummary;
				LodSummary.Triangles = Lod.GetTotalFaces();
				LodSummary.Vertices = static_cast<int32>(Lod.GetNumVertices());
				LodSummary.Sections = Lod.RenderSections.Num();
				const FSkeletalMeshLODInfo* Info = Mesh->GetLODInfo(LodIndex);
				LodSummary.ScreenSize = Info
					? static_cast<float>(Round2(Info->ScreenSize.Default * 10000.0) / 10000.0)
					: 0.0f;
				Summary.Lods.Add(LodSummary);
			}
		}

		// USkeletalMesh's Nanite counts are not UFUNCTIONs: this is their only script-side reader besides the
		// NaniteTriangles / NaniteVertices asset registry tags, which the engine fills from the same getters
		const FMeshNaniteSettings& Nanite = Mesh->GetNaniteSettings();
		Summary.bNanite = Nanite.bEnabled;
		Summary.NaniteTriangles = Nanite.bEnabled ? Mesh->GetNumNaniteTriangles() : 0;
		Summary.NaniteVertices = Nanite.bEnabled ? Mesh->GetNumNaniteVertices() : 0;
		Summary.NaniteSettings = ChangedNaniteSettings(Nanite);

		for (const FSkeletalMaterial& Material : Mesh->GetMaterials())
		{
			FVibeUEMeshSlotSummary Slot;
			Slot.Slot = Material.MaterialSlotName.ToString();
			Slot.Material = Material.MaterialInterface
				? Material.MaterialInterface->GetPathName()
				: FString(TEXT("None"));
			Summary.Slots.Add(Slot);
		}
		return Summary;
	}
}

FVibeUEMeshSummary UAssetDiscoveryService::MeshSummary(const FString& MeshPath)
{
	FVibeUEMeshSummary Summary;
	UObject* Loaded = VibeUE::LoadAssetAnyState(MeshPath);   // PIE-safe (#705)
	if (USkeletalMesh* SkeletalMesh = Cast<USkeletalMesh>(Loaded))
	{
		return VibeUEMeshSummary::SkeletalMeshSummary(SkeletalMesh);
	}
	UStaticMesh* Mesh = Cast<UStaticMesh>(Loaded);
	if (!Mesh)
	{
		VibeUE::RaiseToolError(TEXT("MeshSummary"), Loaded
			? FString::Printf(TEXT("'%s' is a %s, not a StaticMesh or SkeletalMesh"), *MeshPath,
				*Loaded->GetClass()->GetName())
			: FString::Printf(TEXT("no StaticMesh or SkeletalMesh at '%s'"), *MeshPath));
		return Summary;
	}

	// Render data is rebuilt asynchronously after an edit: read it once it is there
	FStaticMeshCompilingManager::Get().FinishCompilation({ Mesh });

	Summary.Mesh = Mesh->GetPathName();
	const FBox Box = Mesh->GetBoundingBox();
	Summary.BoundsMin = VibeUEMeshSummary::Round2(Box.Min);
	Summary.BoundsMax = VibeUEMeshSummary::Round2(Box.Max);
	Summary.bAutoComputeLodScreenSize = Mesh->GetAutoComputeLODScreenSize();

	if (const FStaticMeshRenderData* RenderData = Mesh->GetRenderData())
	{
		for (int32 LodIndex = 0; LodIndex < RenderData->LODResources.Num(); ++LodIndex)
		{
			const FStaticMeshLODResources& Lod = RenderData->LODResources[LodIndex];
			FVibeUEMeshLodSummary LodSummary;
			LodSummary.Triangles = Lod.GetNumTriangles();
			LodSummary.Vertices = Lod.GetNumVertices();
			LodSummary.Sections = Lod.Sections.Num();
			LodSummary.ScreenSize = LodIndex < MAX_STATIC_MESH_LODS
				? static_cast<float>(VibeUEMeshSummary::Round2(RenderData->ScreenSize[LodIndex].Default * 10000.0) / 10000.0)
				: 0.0f;
			Summary.Lods.Add(LodSummary);
		}
	}

	const FMeshNaniteSettings& Nanite = Mesh->GetNaniteSettings();
	Summary.bNanite = Nanite.bEnabled;
	Summary.NaniteTriangles = Nanite.bEnabled ? Mesh->GetNumNaniteTriangles() : 0;
	Summary.NaniteVertices = Nanite.bEnabled ? Mesh->GetNumNaniteVertices() : 0;
	Summary.NaniteSettings = VibeUEMeshSummary::ChangedNaniteSettings(Nanite);

	for (const FStaticMaterial& Material : Mesh->GetStaticMaterials())
	{
		FVibeUEMeshSlotSummary Slot;
		Slot.Slot = Material.MaterialSlotName.ToString();
		Slot.Material = Material.MaterialInterface ? Material.MaterialInterface->GetPathName() : FString(TEXT("None"));
		Summary.Slots.Add(Slot);
	}

	if (const UBodySetup* Body = Mesh->GetBodySetup())
	{
		Summary.CollisionComplexity = VibeUEMeshSummary::TraceFlagName(Body->CollisionTraceFlag);
		Summary.CollisionProfile = Body->DefaultInstance.GetCollisionProfileName().ToString();
		TArray<FString> Shapes;
		const FKAggregateGeom& Geom = Body->AggGeom;
		const auto AddShapes = [&Shapes](int32 Count, const TCHAR* Name)
		{
			if (Count > 0)
			{
				Shapes.Add(FString::Printf(TEXT("%d %s"), Count, Name));
			}
		};
		AddShapes(Geom.BoxElems.Num(), TEXT("box"));
		AddShapes(Geom.SphereElems.Num(), TEXT("sphere"));
		AddShapes(Geom.SphylElems.Num(), TEXT("capsule"));
		AddShapes(Geom.TaperedCapsuleElems.Num(), TEXT("tapered capsule"));
		AddShapes(Geom.ConvexElems.Num(), TEXT("convex"));
		AddShapes(Geom.LevelSetElems.Num(), TEXT("level set"));
		Summary.SimpleCollision = Shapes.Num() > 0 ? FString::Join(Shapes, TEXT(", ")) : FString(TEXT("none"));
	}
	else
	{
		Summary.CollisionComplexity = TEXT("no body setup");
		Summary.SimpleCollision = TEXT("none");
	}
	return Summary;
}

FString UAssetDiscoveryService::ExportTexture(const FString& AssetPath, const FString& ExportFilePath)
{
	VibeUE::FToolFailureLog FailureLog;
	FString WrittenPath;
	FString Error;
	if (!ExportTexture(AssetPath, ExportFilePath, WrittenPath, Error))
	{
		VibeUE::RaiseToolError(TEXT("ExportTexture"), Error, FailureLog);
	}
	return WrittenPath;
}

// ========== Open Assets & Content Browser ==========


FUnattendedDeleteResult UAssetDiscoveryService::DeleteAssetUnattended(const FString& AssetPath, bool bForceEvenIfReferenced)
{
	VIBEUE_REFUSE_ASSET_WRITE_DURING_PIE("AssetDiscoveryService.delete_asset_unattended");
	FUnattendedDeleteResult Result;
	if (AssetPath.IsEmpty())
	{
		Result.ErrorMessage = TEXT("AssetPath is empty");
		return Result;
	}
	if (!UEditorAssetLibrary::DoesAssetExist(AssetPath))
	{
		Result.ErrorMessage = FString::Printf(TEXT("Asset not found: %s"), *AssetPath);
		return Result;
	}

	// P16: never delete while an editor transaction is OPEN (a ScopedEditorTransaction block that is
	// still running). The engine delete below resets the undo history itself whenever undo is an
	// asset's only holder (ObjectTools.cpp DeleteSingleObject and CleanupAfterSuccessfulDelete call
	// GEditor->ResetTransaction), and ForceReplaceReferences transacts too; with ActiveCount != 0,
	// UTransBuffer::Reset cancels the caller's open transaction out from under it. This is refused for
	// every asset, undo-held or not, before anything is touched.
	if (GEditor && GEditor->IsTransactionActive())
	{
		Result.ErrorCode = TEXT("TRANSACTION_OPEN");
		Result.ErrorMessage = FString::Printf(
			TEXT("Refusing to delete %s while an editor transaction is open (a ScopedEditorTransaction block?): the delete ")
			TEXT("can reset the undo buffer, which would cancel that transaction. Leave the transaction, then retry."),
			*AssetPath);
		UE_LOG(LogTemp, Warning, TEXT("UAssetDiscoveryService::DeleteAssetUnattended: %s"), *Result.ErrorMessage);
		return Result;
	}

	// Who points at it (the question the modal dialog would have asked the human)
	FAssetRegistryModule& AssetRegistryModule = FModuleManager::LoadModuleChecked<FAssetRegistryModule>("AssetRegistry");
	const FString PackageName = FPackageName::ObjectPathToPackageName(AssetPath);
	TArray<FName> ReferencerNames;
	AssetRegistryModule.Get().GetReferencers(FName(*PackageName), ReferencerNames);
	for (const FName& Referencer : ReferencerNames)
	{
		const FString ReferencerString = Referencer.ToString();
		if (ReferencerString != PackageName && !ReferencerString.StartsWith(TEXT("/Temp/")) && !ReferencerString.StartsWith(TEXT("/Engine/Transient")))
		{
			Result.Referencers.Add(ReferencerString);
		}
	}
	UObject* Asset = VibeUE::LoadAssetAnyState(AssetPath);
	if (!Asset)
	{
		Result.ErrorMessage = FString::Printf(TEXT("Failed to load asset: %s"), *AssetPath);
		return Result;
	}

	// An anim sequence may still be compressing on a worker thread (the save that created
	// it a moment ago queued the build); force-deleting mid-build hands the worker a dying
	// data model and crashes in FTransform::Blend. Finish any in-flight compression first.
	if (UAnimSequence* AnimSeqToDelete = Cast<UAnimSequence>(Asset))
	{
		AnimSeqToDelete->WaitOnExistingCompression(false);
	}

	// ForceDeleteObjects can still open a read-only-package prompt even when confirmation is
	// disabled. Preflight the resolved package file so this API keeps its unattended/no-modal
	// contract instead of wedging the game thread on a source-control or filesystem attribute.
	//
	// Whether the package had a file at all is also kept for the post-delete check: an in-memory asset
	// that was never saved has nothing on disk to remove.
	FString PackageFilename;
	const bool bFileExistedBefore = FPackageName::DoesPackageExist(PackageName, &PackageFilename);
	if (bFileExistedBefore &&
		FPlatformFileManager::Get().GetPlatformFile().IsReadOnly(*PackageFilename))
	{
		Result.ErrorMessage = FString::Printf(
			TEXT("Asset package is read-only; refusing unattended delete to avoid a modal prompt: %s"),
			*PackageFilename);
		return Result;
	}

	// The registry lags a freshly saved referencer (a montage built on this clip seconds ago is
	// not in its dependency map yet), so also ask memory: every loaded asset package that holds
	// a pointer to this object or its owned subobjects counts.
	TArray<UObject*> Referencees;
	GetObjectsWithOuter(Asset, Referencees);
	Referencees.Add(Asset);
	if (const UBlueprint* Blueprint = Cast<UBlueprint>(Asset))
	{
		if (Blueprint->GeneratedClass)
		{
			Referencees.Add(Blueprint->GeneratedClass);
		}
	}
	// Match the engine's delete check: weak caches such as Blueprint
	// CachedDependents do not keep an asset alive. Strong references to a
	// Blueprint's generated class still count, including unsaved child assets.
	for (UObject* Referencer : FReferencerFinder::GetAllReferencers(
		Referencees, nullptr, EReferencerFinderFlags::SkipWeakReferences))
	{
		if (!IsValid(Referencer))
		{
			continue;
		}
		UPackage* Package = Referencer->GetOutermost();
		if (!Package || Package == Asset->GetOutermost())
		{
			continue;
		}
		// Unsaved editor maps use transient package paths. Their placed actors still
		// own references which a non-forced delete must preserve.
		AActor* Actor = Cast<AActor>(Referencer);
		if (!Actor) Actor = Referencer->GetTypedOuter<AActor>();
		UWorld* EditorWorld = GEditor ? GEditor->GetEditorWorldContext().World() : nullptr;
		if (IsValid(Actor) && !Actor->IsTemplate() && EditorWorld
			&& EditorWorld->WorldType == EWorldType::Editor && Actor->GetWorld() == EditorWorld
			&& Actor->GetLevel() && Actor->GetLevel()->Actors.Contains(Actor))
		{
			Result.Referencers.AddUnique(Referencer->GetPathName());
			continue;
		}
		if (Package == GetTransientPackage())
		{
			continue;
		}
		if (Package->HasAnyPackageFlags(PKG_CompiledIn))
		{
			// A native class default or one of its subobjects can hold the asset
			// without appearing in the asset registry.
			for (UObject* Outer = Referencer; Outer && Outer != Package; Outer = Outer->GetOuter())
			{
				if (Outer->HasAnyFlags(RF_ClassDefaultObject))
				{
					Result.Referencers.AddUnique(Referencer->GetPathName());
					break;
				}
			}
			continue;
		}
		const FString ReferencerPackage = Package->GetName();
		if (ReferencerPackage.StartsWith(TEXT("/Game/")) || ReferencerPackage.StartsWith(TEXT("/Engine/")) || FPackageName::IsValidLongPackageName(ReferencerPackage))
		{
			if (!ReferencerPackage.StartsWith(TEXT("/Temp/")) && !ReferencerPackage.StartsWith(TEXT("/Engine/Transient")))
			{
				Result.Referencers.AddUnique(ReferencerPackage);
			}
		}
	}
	if (Result.Referencers.Num() > 0 && !bForceEvenIfReferenced)
	{
		Result.ErrorMessage = FString::Printf(TEXT("%s is referenced by %d asset(s); pass bForceEvenIfReferenced to delete anyway and clear the references"), *AssetPath, Result.Referencers.Num());
		return Result;
	}
	// Close any editor showing it first, or the delete is refused
	if (GEditor)
	{
		if (UAssetEditorSubsystem* AssetEditors = GEditor->GetEditorSubsystem<UAssetEditorSubsystem>())
		{
			AssetEditors->CloseAllEditorsForAsset(Asset);
		}
	}

	// A13 follow-up: mirror what the engine's own delete does BEFORE its in-memory referencer check.
	// FBlueprintActionDatabase roots a set of transient UBlueprintNodeSpawner objects (variable /
	// function / event spawners) for every loaded Blueprint, kept alive by its AddReferencedObjects
	// (BlueprintActionDatabase.cpp:1221-1238). Those spawners hold a pointer back to the Blueprint, so
	// GatherObjectReferencersForDeletion would report them and we would refuse a perfectly deletable
	// Blueprint. Inside ObjectTools::ForceDeleteObjects the engine avoids exactly this: it broadcasts
	// FEditorDelegates::OnAssetsPreDelete (ObjectTools.cpp:3978) *before* DeleteSingleObject's gather
	// (ObjectTools.cpp:3500), and FBlueprintActionDatabase::OnAssetsPendingDelete
	// (BlueprintActionDatabase.cpp:985-1014) responds by calling ClearAssetActions on the deleting
	// object. ClearAssetActions(UBlueprint) drops the single entry that holds BOTH the blueprint-graph
	// spawners and the skeleton-class member spawners (RefreshAssetActions:1656-1660). We do the same
	// here, then let the CollectGarbage below actually reap the now-unreferenced spawners before we
	// gather. On a refusal we rebuild the entry so the editor's palette is left intact.
	bool bClearedActionDatabase = false;
	if (FBlueprintActionDatabase* ActionDatabase = FBlueprintActionDatabase::TryGet())
	{
		bClearedActionDatabase = ActionDatabase->ClearAssetActions(Asset);
		if (!bClearedActionDatabase)
		{
			// A non-Blueprint asset can still own a Blueprint (matches the engine's own fallback branch,
			// BlueprintActionDatabase.cpp:1006-1013).
			if (const IBlueprintAssetHandler* Handler = FBlueprintAssetHandler::Get().FindHandler(Asset->GetClass()))
			{
				if (UBlueprint* OwnedBlueprint = Handler->RetrieveBlueprint(Asset))
				{
					bClearedActionDatabase = ActionDatabase->ClearAssetActions(OwnedBlueprint);
				}
			}
		}
	}
	// Rebuild the action-database entry we cleared, so refusing the delete does not leave the loaded
	// Blueprint's palette actions empty until its next compile/reload.
	auto RestoreActionDatabase = [&]()
	{
		if (bClearedActionDatabase && IsValid(Asset))
		{
			if (FBlueprintActionDatabase* ActionDatabase = FBlueprintActionDatabase::TryGet())
			{
				ActionDatabase->RefreshAssetActions(Asset);
			}
		}
	};

	// The refusal DECISION must be strictly NON-MUTATING. A previous shape ran ForceReplaceReferences
	// here to mirror the engine before its check; on a refusal that left the Blueprint's skeleton/generated
	// classes with a null ClassGeneratedBy, and the caller's retry (after releasing the global) then
	// crashed: "Fatal error: UBlueprintGeneratedClass::GetAuthoritativeClass: ClassGeneratedBy is null"
	// (BlueprintGeneratedClass.cpp:686). So we only LOOK before deciding, and never replace.
	//
	// ClearAssetActions above already dropped the transient Blueprint-palette node spawners (harmless —
	// mirrors the engine's OnAssetsPreDelete handler). Collect garbage the same way the engine does so a
	// global that was already del'd but not yet swept does not cause a false refusal; the asset carries
	// RF_Standalone (a GARBAGE_COLLECTION_KEEPFLAGS flag) so it survives the sweep.
	CollectGarbage(GARBAGE_COLLECTION_KEEPFLAGS);
	if (!IsValid(Asset))
	{
		Result.ErrorMessage = FString::Printf(TEXT("Asset %s was garbage-collected before deletion could proceed"), *AssetPath);
		return Result;
	}

	// Look at who holds the asset WITHOUT mutating anything (default flags, no replace first). The only
	// referencer that would make the engine's force delete stall on its modal "is in use" dialog is a
	// NATIVE GC root holding the asset directly — a UGCObjectReferencer, which is what a Python
	// module-level global manifests as. Everything else the engine's own force delete clears without
	// prompting: on-disk asset references (it nulls them via ForceReplaceReferences), the action
	// database's transient node spawners, and transient editor helpers like AnimSequencerController
	// (unrooted once the reflected refs are gone). Observed in the editor (2026-09-12): the held
	// duplicated Blueprint listed GCObjectReferencer + 2 node spawners (refuse); after releasing the
	// Python global it listed only the 2 spawners (deletes fine); an anim sequence listed only its
	// AnimSequencerController (deletes fine). So the conservative, correct signal is: refuse iff some
	// external referencer is a UGCObjectReferencer.
	bool bIsReferencedByUndo = false;
	{
		FReferencerInformationList Refs;
		bool bIsReferenced = false;
		ObjectTools::GatherObjectReferencersForDeletion(Asset, bIsReferenced, bIsReferencedByUndo, &Refs);

		TArray<FString> NativeRoots;
		for (const FReferencerInformation& Info : Refs.ExternalReferences)
		{
			if (Info.Referencer && Info.Referencer->IsA<UGCObjectReferencer>())
			{
				NativeRoots.AddUnique(Info.Referencer->GetFullName());
			}
		}

		if (NativeRoots.Num() > 0)
		{
			for (const FString& Ref : NativeRoots)
			{
				Result.Referencers.AddUnique(Ref);
			}
			Result.ErrorMessage = FString::Printf(
				TEXT("%s is held by %d native GC root(s) (e.g. %s); in an unattended session that is a Python ")
				TEXT("module-level global that created or loaded the asset. The engine's force delete would stall ")
				TEXT("on its modal 'is in use' dialog, so this refuses instead of deleting. Release the Python ")
				TEXT("globals holding it (del them, then unreal.SystemLibrary.collect_garbage()) and retry."),
				*AssetPath, NativeRoots.Num(), *NativeRoots.Last());
			UE_LOG(LogTemp, Warning, TEXT("UAssetDiscoveryService::DeleteAssetUnattended: %s"), *Result.ErrorMessage);
			RestoreActionDatabase();
			return Result;
		}
	}

	// P16: the undo buffer. An asset edited inside a committed editor transaction is held by the undo
	// history. That alone does not stop the delete: when undo is the asset's ONLY holder the engine's own
	// delete resets the undo history and deletes it fully (ObjectTools.cpp DeleteSingleObject and
	// CleanupAfterSuccessfulDelete -> GEditor->ResetTransaction), and it always did so through this
	// function. So proceed, but say so: the caller loses its undo history. The case that really leaves a
	// file behind is undo PLUS a second holder (the 2026-10-21 SM_Rails copy): the engine then keeps the
	// package, and the post-delete file check below reports it as FILE_NOT_REMOVED.
	const bool bUndoHeld = bIsReferencedByUndo || (GEditor && GEditor->IsObjectInTransactionBuffer(Asset));
	const int32 UndoQueueLengthBefore = (GEditor && GEditor->Trans) ? GEditor->Trans->GetQueueLength() : 0;
	if (bUndoHeld)
	{
		UE_LOG(LogTemp, Warning, TEXT("delete_asset_unattended: '%s' is in the undo buffer; the engine resets the undo history to delete it"), *AssetPath);
	}

	// No native root holds it: hand the deletion to the engine's real force delete, exactly as the
	// pre-A13 code did. ForceDeleteObjects nulls the reflected references itself (on-disk data-asset
	// pointers etc.), reparents child Blueprints, removes child redirectors / generated classes and
	// reinstances UUserDefinedStructs, and clears the transient helpers — none of which makes it prompt,
	// because nothing rooted-and-native holds the asset (we just checked).
	TArray<UObject*> Objects;
	Objects.Add(Asset);
	const int32 Deleted = ObjectTools::ForceDeleteObjects(Objects, /*bShowConfirmation*/ false);

	// Whether the engine's delete really reset the undo history, measured around ForceDeleteObjects itself so
	// EVERY return below reports it truthfully, failures included: the reset happens inside the delete
	// (DeleteSingleObject / CleanupAfterSuccessfulDelete), before the outcome checks. Read from the queue
	// length, not the asset: the asset may already be garbage-collected here. The Warning above names the
	// reset in advance; when the queue did not go to 0, the result says what happened instead.
	const int32 UndoQueueLengthAfter = (GEditor && GEditor->Trans) ? GEditor->Trans->GetQueueLength() : 0;
	Result.bUndoBufferReset = GEditor && GEditor->Trans && UndoQueueLengthBefore > 0 && UndoQueueLengthAfter == 0;
	if (Result.bUndoBufferReset)
	{
		Result.Message = bUndoHeld
			? FString(TEXT("The asset was in the undo buffer, and the engine reset the undo history during the delete: earlier edits can no longer be undone."))
			: FString(TEXT("The engine reset the undo history during the delete: earlier edits can no longer be undone."));
	}
	else if (bUndoHeld)
	{
		Result.Message = FString::Printf(
			TEXT("The asset was in the undo buffer, but the engine did NOT reset the undo history (queue length %d before the delete, %d after): ")
			TEXT("earlier edits are still undoable, and the undo buffer may still hold the asset."),
			UndoQueueLengthBefore, UndoQueueLengthAfter);
	}

	if (Deleted <= 0)
	{
		Result.ErrorMessage = FString::Printf(TEXT("ForceDeleteObjects returned 0 for %s (system veto; see the log)"), *AssetPath);
		UE_LOG(LogTemp, Warning, TEXT("UAssetDiscoveryService::DeleteAssetUnattended: %s"), *Result.ErrorMessage);
		RestoreActionDatabase();
		return Result;
	}

	// P16: "deleted" must mean the file is gone too. The engine skips the file of a package something
	// still holds (CleanupAfterSuccessfulDelete culls referenced packages), and a file left behind brings
	// the asset back on the next editor start. Check the file resolved BEFORE the delete; a package that
	// never had one (an in-memory asset that was never saved) is reported as such, not as removed.
	if (bFileExistedBefore)
	{
		if (IFileManager::Get().FileExists(*PackageFilename))
		{
			Result.FileStatus = TEXT("still_on_disk");
			Result.ErrorCode = TEXT("FILE_NOT_REMOVED");
			Result.ErrorMessage = FString::Printf(
				TEXT("%s was deleted in memory and from the asset registry, but its package file is still on disk (%s): something ")
				TEXT("still held the package, and the asset will come back on the next editor start. Delete the file with the editor closed."),
				*AssetPath, *PackageFilename);
			UE_LOG(LogTemp, Warning, TEXT("UAssetDiscoveryService::DeleteAssetUnattended: %s"), *Result.ErrorMessage);
			return Result;
		}
		Result.bFileRemoved = true;
		Result.FileStatus = TEXT("removed");
	}
	else
	{
		Result.FileStatus = TEXT("never_on_disk");
	}

	UE_LOG(LogTemp, Log, TEXT("UAssetDiscoveryService::DeleteAssetUnattended: deleted %s (%d referencer(s) reported, file: %s)"),
		*AssetPath, Result.Referencers.Num(), *Result.FileStatus);
	Result.bSuccess = true;
	return Result;
}

// =================================================================================================
// Reflected forms (Python and MCP) of the functions that hand their result back through a reference.
// Epic's ToolsetRegistry publishes an output reference parameter as a required INPUT of the MCP tool
// and returns only the return value, so each of these returns its result instead, and fails the way
// Epic's own toolsets do: with a script error (a Python exception, an MCP tool error). Issue #687.
// =================================================================================================

FString UAssetDiscoveryService::ReimportAsset(const FString& AssetPath, const FString& NewSourcePath)
{
	FString Result;
	FString Error;
	if (!ReimportAsset(AssetPath, NewSourcePath, Result, Error))
	{
		VibeUE::RaiseToolError(TEXT("ReimportAsset"), Error.IsEmpty() ? FString(TEXT("it failed without giving a reason")) : Error);
	}
	return Result;
}

// =================================================================================================
// MoveAssetsClean / CheckMovedAsset (AB#273): a move whose result is read back, not trusted.
// =================================================================================================

namespace VibeUEMoveAssets
{
	/** "/Game/A/B.B" or "/Game/A/B" -> "/Game/A/B" */
	static FString ToPackageName(const FString& Path)
	{
		FString Trimmed = Path.TrimStartAndEnd();
		return Trimmed.Contains(TEXT(".")) ? FPackageName::ObjectPathToPackageName(Trimmed) : Trimmed;
	}

	/** Live (valid, not garbage) objects of a package in memory, split into redirectors and real assets */
	static void LiveObjectsIn(const FString& PackageName, TArray<UObjectRedirector*>& OutRedirectors, TArray<UObject*>& OutAssets)
	{
		UPackage* Package = FindPackage(nullptr, *PackageName);
		if (!Package || !IsValid(Package))
		{
			return;
		}
		ForEachObjectWithPackage(Package, [&OutRedirectors, &OutAssets](UObject* Object)
		{
			if (!IsValid(Object))
			{
				return true;
			}
			if (UObjectRedirector* Redirector = Cast<UObjectRedirector>(Object))
			{
				OutRedirectors.Add(Redirector);
			}
			else if (Object->IsAsset())
			{
				OutAssets.Add(Object);
			}
			return true;
		}, EGetObjectsFlags::None);
	}

	/** Registry classes at a package (in-memory entries included) */
	static TArray<FString> RegistryClassesAt(IAssetRegistry& Registry, const FString& PackageName)
	{
		TArray<FAssetData> Assets;
		Registry.GetAssetsByPackageName(FName(*PackageName), Assets, /*bIncludeOnlyOnDiskAssets=*/false);
		TArray<FString> Classes;
		for (const FAssetData& Data : Assets)
		{
			Classes.Add(Data.AssetClassPath.GetAssetName().ToString());
		}
		return Classes;
	}

	/** The read-back shared by MoveAssetsClean and CheckMovedAsset */
	static FVibeUEAssetMoveEntry Inspect(const FString& Source, const FString& Destination)
	{
		FVibeUEAssetMoveEntry Entry;
		Entry.Source = Source;
		Entry.Destination = Destination;
		IAssetRegistry& Registry = FModuleManager::LoadModuleChecked<FAssetRegistryModule>("AssetRegistry").Get();

		// Disk first: a file the registry does not know about (the twin case) is rescanned so its class is read.
		FString SourceFile;
		Entry.bSourceFileOnDisk = FPackageName::DoesPackageExist(Source, &SourceFile);
		if (Entry.bSourceFileOnDisk)
		{
			Registry.ScanFilesSynchronous({ FPaths::ConvertRelativePathToFull(SourceFile) }, /*bForceRescan=*/true);
		}

		TArray<UObjectRedirector*> SourceRedirectors;
		TArray<UObject*> SourceAssets;
		LiveObjectsIn(Source, SourceRedirectors, SourceAssets);
		UPackage* SourcePackage = FindPackage(nullptr, *Source);
		const bool bSourceInMemory = SourceRedirectors.Num() > 0 || SourceAssets.Num() > 0;

		// A registry entry with no file and nothing in memory is stale bookkeeping, not a leftover.
		if (Entry.bSourceFileOnDisk || bSourceInMemory)
		{
			Entry.SourceClasses = RegistryClassesAt(Registry, Source);
		}
		const bool bRegistryRedirector = Entry.SourceClasses.Contains(TEXT("ObjectRedirector"));
		const bool bRegistryReal = Entry.SourceClasses.ContainsByPredicate([](const FString& C) { return C != TEXT("ObjectRedirector"); });

		// Destination: a real asset in memory or in the registry.
		TArray<UObjectRedirector*> DestRedirectors;
		TArray<UObject*> DestAssets;
		LiveObjectsIn(Destination, DestRedirectors, DestAssets);
		if (DestAssets.Num() > 0)
		{
			Entry.DestinationClass = DestAssets[0]->GetClass()->GetName();
		}
		else
		{
			for (const FString& Class : RegistryClassesAt(Registry, Destination))
			{
				if (Class != TEXT("ObjectRedirector"))
				{
					Entry.DestinationClass = Class;
					break;
				}
			}
		}

		if (Entry.DestinationClass.IsEmpty())
		{
			Entry.Status = TEXT("failed");
			Entry.Message = FString::Printf(TEXT("No asset arrived at %s; the Output Log has the engine's reason."), *Destination);
			return Entry;
		}

		if (SourceRedirectors.Num() > 0 || bRegistryRedirector)
		{
			Entry.Status = TEXT("redirector_left");
			TArray<FName> Referencers;
			Registry.GetReferencers(FName(*Source), Referencers);
			for (const FName& Referencer : Referencers)
			{
				if (Referencer.ToString() != Source)
				{
					Entry.RedirectorReferencers.Add(Referencer.ToString());
				}
			}
			Entry.Message = FString::Printf(
				TEXT("An ObjectRedirector is still at %s (%d referencer(s) could not be re-saved: read-only or failed to save). Make ")
				TEXT("them writable and fix up the redirector (EditorToolset.AssetToolset FixUpRedirectors), then check_moved_asset again."),
				*Source, Entry.RedirectorReferencers.Num());
			return Entry;
		}

		if (SourceAssets.Num() > 0 || bRegistryReal || Entry.bSourceFileOnDisk)
		{
			Entry.Status = TEXT("twin_left");
			if (SourcePackage && SourcePackage->IsDirty())
			{
				SourcePackage->SetDirtyFlag(false);
				Entry.bSourceDirtyFlagCleared = true;
			}
			Entry.Message = FString::Printf(
				TEXT("A copy is still at %s beside %s (a live object held the asset during the move). Do NOT save %s. Relaunch the ")
				TEXT("editor, run check_moved_asset again, confirm nothing references the old path, then delete it with ")
				TEXT("delete_asset_unattended."),
				*Source, *Destination, *Source);
			return Entry;
		}

		Entry.Status = TEXT("moved");
		return Entry;
	}
}

FVibeUEAssetMoveEntry UAssetDiscoveryService::CheckMovedAsset(const FString& SourcePath, const FString& DestinationPath)
{
	VIBEUE_REFUSE_ASSET_WRITE_DURING_PIE("AssetDiscoveryService.check_moved_asset");
	const FString Source = VibeUEMoveAssets::ToPackageName(SourcePath);
	const FString Destination = VibeUEMoveAssets::ToPackageName(DestinationPath);
	if (!FPackageName::IsValidLongPackageName(Source) || !FPackageName::IsValidLongPackageName(Destination))
	{
		FVibeUEAssetMoveEntry Entry;
		Entry.Source = SourcePath;
		Entry.Destination = DestinationPath;
		Entry.Status = TEXT("refused");
		Entry.Message = TEXT("SourcePath and DestinationPath must be long package names such as /Game/Folder/Asset.");
		return Entry;
	}
	return VibeUEMoveAssets::Inspect(Source, Destination);
}

FVibeUEMoveAssetsResult UAssetDiscoveryService::MoveAssetsClean(const TArray<FString>& SourcePaths, const TArray<FString>& DestinationPaths)
{
	VIBEUE_REFUSE_ASSET_WRITE_DURING_PIE("AssetDiscoveryService.move_assets_clean");
	FVibeUEMoveAssetsResult Result;

	if (SourcePaths.Num() == 0 || SourcePaths.Num() != DestinationPaths.Num())
	{
		Result.ErrorCode = TEXT("INVALID_ARGUMENTS");
		Result.ErrorMessage = FString::Printf(TEXT("SourcePaths (%d) and DestinationPaths (%d) must be non-empty and the same length."),
			SourcePaths.Num(), DestinationPaths.Num());
		return Result;
	}
	if (GEditor && GEditor->IsTransactionActive())
	{
		Result.ErrorCode = TEXT("TRANSACTION_OPEN");
		Result.ErrorMessage = TEXT("Refusing to move assets while an editor transaction is open (a ScopedEditorTransaction block, or an ")
			TEXT("execute_python script with no top-level await): the rename can delete packages and reset the undo buffer. Leave the ")
			TEXT("transaction (start the script with `await asyncio.sleep(0)`), then retry.");
		return Result;
	}

	IAssetRegistry& Registry = FModuleManager::LoadModuleChecked<FAssetRegistryModule>("AssetRegistry").Get();
	if (Registry.IsLoadingAssets())
	{
		Registry.WaitForCompletion();
	}

	// 1. Validate every pair before anything moves.
	TArray<FAssetRenameData> RenameData;
	TSet<FString> Destinations;
	bool bAnyRefused = false;
	for (int32 Index = 0; Index < SourcePaths.Num(); ++Index)
	{
		FVibeUEAssetMoveEntry& Entry = Result.Entries.AddDefaulted_GetRef();
		const FString Source = VibeUEMoveAssets::ToPackageName(SourcePaths[Index]);
		FString Destination = DestinationPaths[Index].TrimStartAndEnd();
		if (Destination.EndsWith(TEXT("/")))
		{
			Destination = Destination.LeftChop(1) / FPackageName::GetShortName(Source);
		}
		Destination = VibeUEMoveAssets::ToPackageName(Destination);
		Entry.Source = Source;
		Entry.Destination = Destination;

		FString Refusal;
		UObject* Asset = nullptr;
		if (!FPackageName::IsValidLongPackageName(Source) || !FPackageName::IsValidLongPackageName(Destination))
		{
			Refusal = TEXT("source and destination must be long package names such as /Game/Folder/Asset");
		}
		else if (Source.Equals(Destination, ESearchCase::IgnoreCase))
		{
			Refusal = TEXT("source and destination are the same package (case-only renames are not supported here)");
		}
		else if (Destinations.Contains(Destination))
		{
			Refusal = TEXT("another pair moves to the same destination");
		}
		else if (FindPackage(nullptr, *Destination) || FPackageName::DoesPackageExist(Destination)
			|| VibeUEMoveAssets::RegistryClassesAt(Registry, Destination).Num() > 0)
		{
			Refusal = TEXT("the destination already exists (on disk, in the registry or in memory)");
		}
		else
		{
			const TArray<FString> Classes = VibeUEMoveAssets::RegistryClassesAt(Registry, Source);
			if (Classes.Contains(TEXT("ObjectRedirector")))
			{
				Refusal = TEXT("the source is an ObjectRedirector: fix it up instead of moving it");
			}
			else
			{
				Asset = VibeUE::LoadAssetAnyState(Source);
				if (!Asset || Cast<UObjectRedirector>(Asset))
				{
					Refusal = TEXT("no asset at the source");
				}
			}
		}
		Destinations.Add(Destination);

		if (!Refusal.IsEmpty())
		{
			Entry.Status = TEXT("refused");
			Entry.Message = Refusal;
			bAnyRefused = true;
			continue;
		}
		RenameData.Emplace(Asset, FPackageName::GetLongPackagePath(Destination), FPackageName::GetShortName(Destination));
	}
	if (bAnyRefused)
	{
		for (FVibeUEAssetMoveEntry& Entry : Result.Entries)
		{
			if (Entry.Status.IsEmpty())
			{
				Entry.Status = TEXT("not_attempted");
			}
		}
		Result.ErrorCode = TEXT("REFUSED");
		Result.ErrorMessage = TEXT("Nothing was moved: at least one pair was refused (see each entry's Message).");
		return Result;
	}

	// 2. One rename call, no prompts.
	{
		TGuardValue<bool> Unattended(GIsRunningUnattendedScript, true);
		FAssetToolsModule& AssetTools = FModuleManager::LoadModuleChecked<FAssetToolsModule>("AssetTools");
		Result.bEngineRenameReturned = AssetTools.Get().RenameAssets(RenameData);
	}

	// 3. Fix up the redirectors the rename left at the old paths (maps it did not load, unsaveable referencers).
	TArray<UObjectRedirector*> Redirectors;
	for (const FVibeUEAssetMoveEntry& Entry : Result.Entries)
	{
		TArray<UObjectRedirector*> Found;
		TArray<UObject*> Ignored;
		VibeUEMoveAssets::LiveObjectsIn(Entry.Source, Found, Ignored);
		if (Found.Num() == 0 && VibeUEMoveAssets::RegistryClassesAt(Registry, Entry.Source).Contains(TEXT("ObjectRedirector")))
		{
			const FString ObjectPath = Entry.Source + TEXT(".") + FPackageName::GetShortName(Entry.Source);
			if (UObjectRedirector* Loaded = Cast<UObjectRedirector>(StaticLoadObject(UObjectRedirector::StaticClass(), nullptr, *ObjectPath, nullptr, LOAD_NoRedirects)))
			{
				Found.Add(Loaded);
			}
		}
		Redirectors.Append(Found);
	}
	FString FixupNote;
	if (Redirectors.Num() > 0)
	{
		FAssetToolsModule& AssetTools = FModuleManager::LoadModuleChecked<FAssetToolsModule>("AssetTools");
		const TOptional<TArray<UObjectRedirector*>> NotFixed = AssetTools.Get().FixupReferencersForScript(Redirectors, /*bDeleteRedirectors=*/true);
		if (NotFixed.IsSet())
		{
			Result.RedirectorsFixedUp = Redirectors.Num() - NotFixed.GetValue().Num();
		}
		else
		{
			FixupNote = TEXT(" The redirector fix-up could not run.");
		}
	}

	// 4. Read every pair back.
	TArray<FString> Problems;
	for (FVibeUEAssetMoveEntry& Entry : Result.Entries)
	{
		Entry = VibeUEMoveAssets::Inspect(Entry.Source, Entry.Destination);
		if (Entry.Status == TEXT("redirector_left"))
		{
			++Result.RedirectorsLeft;
		}
		else if (Entry.Status == TEXT("twin_left"))
		{
			++Result.TwinsLeft;
		}
		if (Entry.Status != TEXT("moved"))
		{
			Problems.Add(FString::Printf(TEXT("%s: %s"), *Entry.Source, *Entry.Status));
		}
	}
	Result.ResidentMaps = UPythonTools::GetResidentMaps();
	Result.bSuccess = Problems.Num() == 0;
	if (!Result.bSuccess || !FixupNote.IsEmpty())
	{
		Result.ErrorMessage = FString::Join(Problems, TEXT("; ")) + FixupNote;
	}
	UE_LOG(LogTemp, Log, TEXT("UAssetDiscoveryService::MoveAssetsClean: %d pair(s), engine returned %s, %d redirector(s) fixed up, %d left, %d twin(s) left%s"),
		Result.Entries.Num(), Result.bEngineRenameReturned ? TEXT("true") : TEXT("false"), Result.RedirectorsFixedUp,
		Result.RedirectorsLeft, Result.TwinsLeft, *FixupNote);
	return Result;
}
