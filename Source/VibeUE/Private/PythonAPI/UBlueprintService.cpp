// Copyright Buckley Builds LLC 2026 All Rights Reserved.

#include "PythonAPI/UBlueprintService.h"
#include "PythonAPI/BlueprintTypeParser.h"
#include "Engine/CollisionProfile.h"     // Custom collision channel names (set_collision_settings)
#include "PythonAPI/BlueprintClassResolve.h" // Short-name ambiguity policy (VibeBlueprintClassResolve)
#include "Engine/Blueprint.h"
#include "EdGraph/EdGraph.h"
#include "Engine/BlueprintGeneratedClass.h"
#include "Engine/Level.h"                // Level Blueprint resolution (LoadBlueprint on a map path)
#include "Engine/LevelScriptBlueprint.h"
#include "Engine/World.h"
#include "Engine/SimpleConstructionScript.h"
#include "Engine/SCS_Node.h"
#include "WidgetBlueprint.h"
#include "Blueprint/WidgetTree.h"       // For WBP widget component class discovery
#include "EditorAssetLibrary.h"
#include "Kismet2/BlueprintEditorUtils.h"
#include "Kismet2/KismetEditorUtilities.h"
#include "Kismet2/CompilerResultsLog.h"
#include "Logging/TokenizedMessage.h"
#include "K2Node_FunctionEntry.h"
#include "K2Node_FunctionResult.h"
#include "K2Node_Variable.h"            // Base of Get/Set nodes — reference counting for RemoveMemberVariable
#include "K2Node_VariableGet.h"
#include "K2Node_VariableSet.h"
#include "K2Node_IfThenElse.h"
#include "K2Node_CallFunction.h"
#include "K2Node_CallArrayFunction.h"   // For array library functions with wildcard pins
#include "K2Node_GetArrayItem.h"        // For Array Get (replaces deprecated Array_Get)
#include "K2Node_CreateDelegate.h"
#include "K2Node_ComponentBoundEvent.h"
#include "K2Node_CustomEvent.h"
#include "EdGraphSchema_K2_Actions.h"
#include "K2Node_DynamicCast.h"
#include "K2Node_Event.h"
#include "K2Node_EnhancedInputAction.h"  // For Enhanced Input Action event nodes
#include "K2Node_AddDelegate.h"          // For delegate bind nodes (add_delegate_bind_node)
#include "K2Node_CreateDelegate.h"       // For create event nodes (add_create_delegate_node)
#include "K2Node_CallDelegate.h"         // For dispatcher broadcast nodes (add_call_delegate_node)
#include "K2Node_MakeStruct.h"           // For STRUCT key: creating typed struct Make nodes
#include "K2Node_Timeline.h"             // For UK2Node_Timeline (add_timeline)
#include "Engine/TimelineTemplate.h"     // For UTimelineTemplate / FTTFloatTrack
#include "Curves/CurveFloat.h"           // For UCurveFloat / FRichCurve (timeline float tracks)
#include "Curves/CurveVector.h"          // For UCurveVector (timeline vector tracks)
#include "Curves/CurveLinearColor.h"     // For UCurveLinearColor (timeline color tracks)
#include "EdGraphNode_Comment.h"         // For UEdGraphNode_Comment (comment box nodes)
#include "K2Node_MacroInstance.h"        // For UK2Node_MacroInstance (add_macro_instance_node)
#include "InputAction.h"                 // For UInputAction
#include "Kismet/KismetSystemLibrary.h"
#include "Kismet/KismetMathLibrary.h"
#include "Kismet/KismetStringLibrary.h"
#include "Kismet/KismetArrayLibrary.h"
#include "Kismet/GameplayStatics.h"
#include "EdGraphSchema_K2.h"
#include "Components/ActorComponent.h"
#include "Components/SceneComponent.h"
#include "Components/PrimitiveComponent.h"
#include "GameFramework/Actor.h"
#include "GameFramework/Pawn.h"
#include "GameFramework/Character.h"
#include "GameFramework/PlayerController.h"
#include "UObject/Package.h"
#include "UObject/UnrealType.h"
#include "UObject/UObjectIterator.h"
#include "Factories/BlueprintFactory.h"
#include "WidgetBlueprintFactory.h"      // For creating WidgetBlueprints (UBlueprintFactory can't)
#include "Blueprint/UserWidget.h"
#include "AssetRegistry/AssetRegistryModule.h"
#include "SubobjectDataSubsystem.h"
// For BlueprintActionDatabase - proper node discovery
#include "BlueprintActionDatabase.h"
#include "BlueprintNodeSpawner.h"
#include "BlueprintFunctionNodeSpawner.h"
#include "BlueprintVariableNodeSpawner.h"
#include "BlueprintEventNodeSpawner.h"
// For OpenFunctionGraph - Blueprint Editor navigation
#include "Subsystems/AssetEditorSubsystem.h"
#include "BlueprintEditor.h"
#include "Framework/Docking/TabManager.h"   // For FGlobalTabmanager (active-tab anchoring)
#include "Widgets/Docking/SDockTab.h"        // For SDockTab::GetTabManagerPtr
#include "Materials/Material.h"              // For UMaterial::MaterialGraph (focused-graph context)
#include "MaterialGraph/MaterialGraph.h"     // For UMaterialGraph
#include "IMaterialEditor.h"                 // For IMaterialEditor::GetSelectedNodes
#include "AssetRegistry/ARFilter.h"          // For FARFilter (resolve original material asset path)
// For FScopedTransaction (undo support)
#include "ScopedTransaction.h"
// For AnalyzeGraphLayout JSON report
#include "Dom/JsonObject.h"
#include "Dom/JsonValue.h"
#include "Serialization/JsonWriter.h"
#include "Serialization/JsonSerializer.h"
#include "Policies/CondensedJsonPrintPolicy.h"

UClass* VibeBlueprintClassResolve::ChooseCandidate(const FString& ShortName, const TArray<FCandidate>& Candidates)
{
	if (Candidates.Num() > 1)
	{
		TArray<FString> Paths;
		for (const FCandidate& Candidate : Candidates)
		{
			Paths.Add(Candidate.ObjectPath);
		}
		Paths.Sort();
		UE_LOG(LogTemp, Warning, TEXT("ResolveClassByName: short name '%s' is ambiguous, %d Blueprints match: %s. Pass the full asset path instead."),
			*ShortName, Paths.Num(), *FString::Join(Paths, TEXT(", ")));
		return nullptr;
	}

	if (Candidates.Num() == 1)
	{
		if (Candidates[0].Class)
		{
			return Candidates[0].Class;
		}
		if (Candidates[0].Asset.IsValid())
		{
			if (UBlueprint* Blueprint = Cast<UBlueprint>(Candidates[0].Asset.GetAsset()))
			{
				return Blueprint->GeneratedClass;
			}
		}
	}

	return nullptr;
}

namespace
{
	class FScopedVibePropertyValue
	{
	public:
		explicit FScopedVibePropertyValue(FProperty* InProperty)
			: Property(InProperty)
			, Data(InProperty ? FMemory::Malloc(InProperty->GetSize(), InProperty->GetMinAlignment()) : nullptr)
		{
			if (Data)
			{
				Property->InitializeValue(Data);
			}
		}

		~FScopedVibePropertyValue()
		{
			if (Data)
			{
				Property->DestroyValue(Data);
				FMemory::Free(Data);
			}
		}

		FScopedVibePropertyValue(const FScopedVibePropertyValue&) = delete;
		FScopedVibePropertyValue& operator=(const FScopedVibePropertyValue&) = delete;

		explicit operator bool() const { return Data != nullptr; }
		void* GetData() const { return Data; }

	private:
		FProperty* Property = nullptr;
		void* Data = nullptr;
	};

	/** Parse into default-initialized storage, then replace the destination as one value. ImportText
	 * otherwise merges compound members into their existing storage, so an explicit empty array or
	 * tag container can leave old entries behind. */
	static bool ImportPropertyValueReplacing(
		FProperty* Property,
		void* Destination,
		UObject* Owner,
		const FString& Text)
	{
		FScopedVibePropertyValue ParsedValue(Property);
		if (!ParsedValue || !Property->ImportText_Direct(*Text, ParsedValue.GetData(), Owner, PPF_None))
		{
			return false;
		}

		Property->CopyCompleteValue(Destination, ParsedValue.GetData());
		return true;
	}

	/**
	 * UE 5.3+ keeps the two legacy GameplayEffect tag containers as read-only compatibility
	 * mirrors. UGameplayEffect::PreSave clears them and rebuilds them from GEComponents, so a
	 * successful ImportText on the legacy property alone is discarded during SaveAsset.
	 *
	 * Keep BlueprintService independent of the optional GameplayAbilities plugin by using
	 * reflection. When the target really is a GameplayEffect, mirror the requested legacy value
	 * into the modern component that owns it before the asset is saved.
	 */
	static bool TrySetGameplayEffectTagCompatibilityProperty(
		UObject* CDO,
		const FString& PropertyName,
		const FString& PropertyValue,
		bool& bOutHandled,
		FString& InOutExpectedValue)
	{
		bOutHandled = false;

		const TCHAR* ComponentClassPath = nullptr;
		const TCHAR* ComponentPropertyName = nullptr;
		if (PropertyName == TEXT("InheritableGameplayEffectTags"))
		{
			ComponentClassPath = TEXT("/Script/GameplayAbilities.AssetTagsGameplayEffectComponent");
			ComponentPropertyName = TEXT("InheritableAssetTags");
		}
		else if (PropertyName == TEXT("InheritableOwnedTagsContainer"))
		{
			ComponentClassPath = TEXT("/Script/GameplayAbilities.TargetTagsGameplayEffectComponent");
			ComponentPropertyName = TEXT("InheritableGrantedTagsContainer");
		}
		else
		{
			return true;
		}

		bool bIsGameplayEffect = false;
		for (UClass* Class = CDO ? CDO->GetClass() : nullptr; Class; Class = Class->GetSuperClass())
		{
			if (Class->GetPathName() == TEXT("/Script/GameplayAbilities.GameplayEffect"))
			{
				bIsGameplayEffect = true;
				break;
			}
		}
		if (!bIsGameplayEffect)
		{
			return true;
		}
		bOutHandled = true;

		UClass* ComponentClass = LoadObject<UClass>(nullptr, ComponentClassPath);
		FArrayProperty* ComponentsProperty = FindFProperty<FArrayProperty>(CDO->GetClass(), TEXT("GEComponents"));
		FObjectPropertyBase* ComponentObjectProperty = ComponentsProperty
			? CastField<FObjectPropertyBase>(ComponentsProperty->Inner)
			: nullptr;
		FProperty* ComponentValueProperty = ComponentClass
			? ComponentClass->FindPropertyByName(ComponentPropertyName)
			: nullptr;
		if (!ComponentClass || !ComponentsProperty || !ComponentObjectProperty || !ComponentValueProperty)
		{
			UE_LOG(LogTemp, Error,
				TEXT("SetProperty: GameplayEffect compatibility mapping for '%s' is unavailable in this engine build"),
				*PropertyName);
			return false;
		}

		void* ComponentsAddress = ComponentsProperty->ContainerPtrToValuePtr<void>(CDO);
		FScriptArrayHelper Components(ComponentsProperty, ComponentsAddress);
		UObject* Component = nullptr;
		int32 AddedComponentIndex = INDEX_NONE;
		for (int32 Index = 0; Index < Components.Num(); ++Index)
		{
			UObject* Candidate = ComponentObjectProperty->GetObjectPropertyValue(Components.GetRawPtr(Index));
			if (Candidate && Candidate->IsA(ComponentClass))
			{
				Component = Candidate;
				break;
			}
		}

		if (!Component)
		{
			CDO->Modify();
			Component = NewObject<UObject>(
				CDO,
				ComponentClass,
				NAME_None,
				CDO->GetMaskedFlags(RF_PropagateToSubObjects) | RF_Transactional);
			if (!Component)
			{
				UE_LOG(LogTemp, Error,
					TEXT("SetProperty: Failed to create GameplayEffect component '%s' for '%s'"),
					ComponentClassPath, *PropertyName);
				return false;
			}

			AddedComponentIndex = Components.AddValue();
			ComponentObjectProperty->SetObjectPropertyValue(Components.GetRawPtr(AddedComponentIndex), Component);
			UE_LOG(LogTemp, Log,
				TEXT("SetProperty: Added GameplayEffect component '%s' for legacy property '%s'"),
				ComponentClassPath, *PropertyName);
		}

		Component->Modify();
		void* ComponentValueAddress = ComponentValueProperty->ContainerPtrToValuePtr<void>(Component);
		if (!ImportPropertyValueReplacing(
			ComponentValueProperty, ComponentValueAddress, Component, PropertyValue))
		{
			if (AddedComponentIndex != INDEX_NONE)
			{
				Components.RemoveValues(AddedComponentIndex, 1);
				Component->MarkAsGarbage();
			}
			UE_LOG(LogTemp, Error,
				TEXT("SetProperty: Failed to parse '%s' for GameplayEffect component property '%s'"),
				*PropertyValue, ComponentPropertyName);
			return false;
		}

#if WITH_EDITOR
		FPropertyChangedEvent ChangedEvent(ComponentValueProperty, EPropertyChangeType::ValueSet);
		Component->PostEditChangeProperty(ChangedEvent);
#endif
		// The component recomputes CombinedTags from Added/Removed (and any parent), so this is the
		// canonical value the legacy compatibility mirror must contain after save.
		ComponentValueProperty->ExportTextItem_Direct(
			InOutExpectedValue, ComponentValueAddress, nullptr, Component, PPF_None);
		return true;
	}

	static UEdGraph* ResolveBlueprintGraph(UBlueprint* Blueprint, const FString& GraphName)
	{
		if (!Blueprint)
		{
			return nullptr;
		}

		if (GraphName.Equals(TEXT("EventGraph"), ESearchCase::IgnoreCase))
		{
			for (UEdGraph* UberGraph : Blueprint->UbergraphPages)
			{
				if (UberGraph && UberGraph->GetFName() == UEdGraphSchema_K2::GN_EventGraph)
				{
					return UberGraph;
				}
			}
		}

		TArray<UEdGraph*> Graphs;
		Blueprint->GetAllGraphs(Graphs);

		for (UEdGraph* Graph : Graphs)
		{
			if (Graph && Graph->GetName().Equals(GraphName, ESearchCase::IgnoreCase))
			{
				return Graph;
			}
		}

		return nullptr;
	}

	// Generated classes left behind by recompiles, hot reload and deletes carry these prefixes.
	// They are never the class a caller means.
	static bool IsStaleGeneratedClassName(const FString& Name)
	{
		return Name.StartsWith(TEXT("SKEL_"), ESearchCase::CaseSensitive)
			|| Name.StartsWith(TEXT("REINST_"), ESearchCase::CaseSensitive)
			|| Name.StartsWith(TEXT("TRASHCLASS_"), ESearchCase::CaseSensitive)
			|| Name.StartsWith(TEXT("HOTRELOADED_"), ESearchCase::CaseSensitive);
	}

	// Resolve a Blueprint by short name (no "_C", no path) to its generated class. Candidates are
	// the union, de-duplicated by package, of
	//   - LOADED generated classes named "<Short>_C" whose Blueprint's current GeneratedClass is
	//     that class (stale/outdated classes skipped), and
	//   - asset-registry assets of ANY UBlueprint subclass named "<Short>" (plain, Widget, Anim,
	//     Editor Utility...). Without bSearchSubClasses only plain UBlueprint assets match (bug B6).
	// The ambiguity policy (two or more packages = refusal, no implicit preference) is
	// VibeBlueprintClassResolve::ChooseCandidate, documented in BlueprintClassResolve.h.
	static UClass* ResolveBlueprintShortName(const FString& ShortName)
	{
		// FName construction from a string longer than NAME_SIZE is a Fatal engine log.
		if (ShortName.IsEmpty() || ShortName.Len() + 2 >= NAME_SIZE)
		{
			return nullptr;
		}

		using VibeBlueprintClassResolve::FCandidate;
		TArray<FCandidate> Candidates;
		auto HasPackage = [&Candidates](FName PackageName)
		{
			return Candidates.ContainsByPredicate([PackageName](const FCandidate& C) { return C.PackageName == PackageName; });
		};

		// (1) Loaded generated classes. FNAME_Find: a name absent from the name table cannot name
		// any object, so a miss costs nothing and adds nothing to the table.
		const FName GeneratedFName(*(ShortName + TEXT("_C")), FNAME_Find);
		if (!GeneratedFName.IsNone())
		{
			TArray<UObject*> Found;
			StaticFindAllObjectsFast(Found, UClass::StaticClass(), GeneratedFName, EFindObjectFlags::None);
			for (UObject* Object : Found)
			{
				UClass* Class = Cast<UClass>(Object);
				if (!IsValid(Class) || Class->HasAnyClassFlags(CLASS_NewerVersionExists) || IsStaleGeneratedClassName(Class->GetName()))
				{
					continue;
				}
				UBlueprint* Blueprint = Cast<UBlueprint>(Class->ClassGeneratedBy);
				if (!IsValid(Blueprint) || Blueprint->GeneratedClass != Class)
				{
					continue; // native, or an outdated class its Blueprint no longer points at
				}
				const FName PackageName = Blueprint->GetPackage()->GetFName();
				if (!HasPackage(PackageName))
				{
					FCandidate& Candidate = Candidates.AddDefaulted_GetRef();
					Candidate.PackageName = PackageName;
					Candidate.ObjectPath = Blueprint->GetPathName();
					Candidate.Class = Class;
				}
			}
		}

		// (2) Asset registry, every UBlueprint subclass.
		const FName AssetFName(*ShortName, FNAME_Find);
		if (!AssetFName.IsNone())
		{
			IAssetRegistry& Registry = FModuleManager::LoadModuleChecked<FAssetRegistryModule>(TEXT("AssetRegistry")).Get();
			TArray<FAssetData> Assets;
			Registry.GetAssetsByClass(UBlueprint::StaticClass()->GetClassPathName(), Assets, /*bSearchSubClasses*/ true);
			for (const FAssetData& Asset : Assets)
			{
				if (Asset.AssetName == AssetFName && !HasPackage(Asset.PackageName))
				{
					FCandidate& Candidate = Candidates.AddDefaulted_GetRef();
					Candidate.PackageName = Asset.PackageName;
					Candidate.ObjectPath = Asset.GetObjectPathString();
					Candidate.Asset = Asset;
				}
			}
		}

		return VibeBlueprintClassResolve::ChooseCandidate(ShortName, Candidates);
	}

	// Resolve a class name as node keys, class pins and node properties spell it. Tried in order:
	//   1. A native class by its object name ("Actor", "KismetSystemLibrary"; the C++ prefix is
	//      not stripped, so "AActor" does not resolve), then /Script/Engine.<Name>. Native
	//      classes always win.
	//   2. A full asset path ("/Game/UI/WBP_Menu", "/Game/UI/WBP_Menu.WBP_Menu",
	//      "/Game/UI/WBP_Menu.WBP_Menu_C"): the asset is loaded and its generated class returned.
	//   3. A Blueprint short name with or without "_C" ("BP_Enemy", "WBP_Menu_C", "ABP_Zombie_C"),
	//      any Blueprint type, loaded or not, under the ambiguity policy of ResolveBlueprintShortName.
	// A "SKEL_" prefix is stripped first so older discover_nodes keys still resolve.
	static UClass* ResolveClassByName(const FString& ClassName)
	{
		if (ClassName.IsEmpty())
		{
			return nullptr;
		}

		// Fully qualified paths identify an exact loaded class, including
		// BlueprintGeneratedClass subclasses and classes in transient fixtures.
		// The short-name ExactClass search below intentionally matches UClass
		// itself; it must not turn a loaded generated-class path into an asset load.
		if (ClassName.StartsWith(TEXT("/")))
		{
			if (UClass* ExactClass = FindObject<UClass>(nullptr, *ClassName))
			{
				return ExactClass;
			}
		}

		// discover_nodes historically emitted skeleton-class names (SKEL_<BP>_C) for Blueprint
		// functions and variables; the skeleton class is transient and not resolvable here, but the
		// persistent generated class is "<BP>_C". Strip the prefix so those older keys still resolve.
		if (ClassName.StartsWith(TEXT("SKEL_"), ESearchCase::CaseSensitive))
		{
			return ResolveClassByName(ClassName.RightChop(5));
		}

		// ExactClass is deliberate in the native lookups: it matches only objects whose class is
		// exactly UClass (native classes), so a Blueprint can never shadow a native type. Blueprint
		// generated classes are found by the short-name step at the end.
		if (UClass* FoundClass = FindFirstObject<UClass>(*ClassName, EFindFirstObjectOptions::ExactClass))
		{
			return FoundClass;
		}

		if (!ClassName.StartsWith(TEXT("U"), ESearchCase::CaseSensitive))
		{
			if (UClass* FoundClass = FindFirstObject<UClass>(*FString::Printf(TEXT("U%s"), *ClassName), EFindFirstObjectOptions::ExactClass))
			{
				return FoundClass;
			}
		}

		if (!ClassName.StartsWith(TEXT("A"), ESearchCase::CaseSensitive))
		{
			if (UClass* FoundClass = FindFirstObject<UClass>(*FString::Printf(TEXT("A%s"), *ClassName), EFindFirstObjectOptions::ExactClass))
			{
				return FoundClass;
			}
		}

		if (UClass* FoundClass = FindObject<UClass>(nullptr, *FString::Printf(TEXT("/Script/Engine.%s"), *ClassName)))
		{
			return FoundClass;
		}

		if (!ClassName.StartsWith(TEXT("A"), ESearchCase::CaseSensitive))
		{
			if (UClass* FoundClass = FindObject<UClass>(nullptr, *FString::Printf(TEXT("/Script/Engine.A%s"), *ClassName)))
			{
				return FoundClass;
			}
		}

		if (!ClassName.StartsWith(TEXT("U"), ESearchCase::CaseSensitive))
		{
			if (UClass* FoundClass = FindObject<UClass>(nullptr, *FString::Printf(TEXT("/Script/Engine.U%s"), *ClassName)))
			{
				return FoundClass;
			}
		}

		// Blueprint asset path forms: "/Game/Path/BP_Foo", "/Game/Path/BP_Foo.BP_Foo",
		// or "/Game/Path/BP_Foo.BP_Foo_C". FindObject/FindFirstObject only see classes
		// already loaded into memory — for an unloaded Blueprint we have to actually
		// load the asset to materialize its GeneratedClass.
		if (ClassName.StartsWith(TEXT("/")))
		{
			FString PackagePath = ClassName;
			int32 DotIdx;
			if (PackagePath.FindChar(TEXT('.'), DotIdx))
			{
				PackagePath.LeftInline(DotIdx);
			}
			if (UObject* Loaded = UEditorAssetLibrary::LoadAsset(PackagePath))
			{
				if (UBlueprint* BP = Cast<UBlueprint>(Loaded))
				{
					if (BP->GeneratedClass)
					{
						return BP->GeneratedClass;
					}
				}
				if (UClass* DirectClass = Cast<UClass>(Loaded))
				{
					return DirectClass;
				}
			}
			return nullptr;
		}

		// Blueprint short name: "BP_PatrolPointManager_C" or "BP_PatrolPointManager", loaded or not.
		FString ShortName = ClassName;
		if (ShortName.EndsWith(TEXT("_C"), ESearchCase::CaseSensitive))
		{
			ShortName.LeftChopInline(2);
		}
		if (ShortName.Contains(TEXT("/")) || ShortName.Contains(TEXT(".")))
		{
			return nullptr;
		}
		return ResolveBlueprintShortName(ShortName);
	}

	// Blueprint functions and variables are registered against the transient SKELETON class
	// (SKEL_<BP>_C) during editing; that name is not resolvable by create_node_by_key. Map a
	// skeleton/generated class back to the persistent generated-class name so discover_nodes emits
	// keys that round-trip. Native classes (no ClassGeneratedBy) pass through unchanged.
	static FString GetResolvableClassName(const UClass* Class)
	{
		if (!Class)
		{
			return FString();
		}
		if (const UBlueprint* BP = Cast<UBlueprint>(Class->ClassGeneratedBy))
		{
			if (BP->GeneratedClass)
			{
				return BP->GeneratedClass->GetName();
			}
		}
		return Class->GetName();
	}

	// Reduce a skeleton/generated Blueprint class to its authoritative (persistent generated) class
	// so a class-hierarchy test is not defeated by the fact that variable spawners are registered
	// against the SKEL_ class. Native classes pass through unchanged.
	static UClass* GetAuthoritativeClass(UClass* Class)
	{
		if (Class)
		{
			if (const UBlueprint* BP = Cast<UBlueprint>(Class->ClassGeneratedBy))
			{
				if (BP->GeneratedClass)
				{
					return BP->GeneratedClass;
				}
			}
		}
		return Class;
	}

	// Single implementation of the compiler-message harvest so BuildGraph and CompileBlueprint agree
	// on what counts as an error vs a warning. Prefix is prepended to each message (BuildGraph tags
	// them "Compile: "; CompileBlueprint passes an empty prefix).
	static void HarvestCompilerMessages(const FCompilerResultsLog& CompileResults, const FString& Prefix,
		TArray<FString>& OutErrors, TArray<FString>& OutWarnings)
	{
		for (const TSharedRef<FTokenizedMessage>& Msg : CompileResults.Messages)
		{
			const FString MsgText = Msg->ToText().ToString();
			if (Msg->GetSeverity() == EMessageSeverity::Error)
			{
				OutErrors.Add(Prefix + MsgText);
			}
			else if (Msg->GetSeverity() == EMessageSeverity::Warning || Msg->GetSeverity() == EMessageSeverity::PerformanceWarning)
			{
				OutWarnings.Add(Prefix + MsgText);
			}
		}
	}

	// Object/class default of a pin as an object path, empty when the pin holds none. Hard
	// object/class pins store the resolved object in DefaultObject; soft object/class pins store
	// the path string in DefaultValue. Lets get_node_pins report class/object defaults that the
	// string-only DefaultValue field does not capture for hard reference pins.
	static FString GetPinDefaultObjectPath(const UEdGraphPin* Pin)
	{
		if (!Pin)
		{
			return FString();
		}
		if (Pin->DefaultObject)
		{
			return Pin->DefaultObject->GetPathName();
		}
		const FName Cat = Pin->PinType.PinCategory;
		if ((Cat == UEdGraphSchema_K2::PC_SoftObject || Cat == UEdGraphSchema_K2::PC_SoftClass) && !Pin->DefaultValue.IsEmpty())
		{
			return Pin->DefaultValue;
		}
		return FString();
	}

	// Loads a UScriptStruct by asset path. Accepts both full paths ("/Game/X/Foo.Foo")
	// and package-only paths ("/Game/X/Foo") by auto-appending the asset name suffix.
	static UScriptStruct* LoadStructByPath(const FString& StructPath)
	{
		if (StructPath.IsEmpty()) return nullptr;

		// Try the path as-is first (handles "/Script/Engine.HitResult" and "/Game/X/Foo.Foo")
		if (UScriptStruct* Found = LoadObject<UScriptStruct>(nullptr, *StructPath))
		{
			return Found;
		}

		// If no dot suffix, auto-append the last path component as the asset name
		// e.g. "/Game/StateTree/FStartChasingPayload" -> "/Game/StateTree/FStartChasingPayload.FStartChasingPayload"
		if (!StructPath.Contains(TEXT(".")))
		{
			FString AssetName;
			StructPath.Split(TEXT("/"), nullptr, &AssetName, ESearchCase::IgnoreCase, ESearchDir::FromEnd);
			if (!AssetName.IsEmpty())
			{
				if (UScriptStruct* Found = LoadObject<UScriptStruct>(nullptr, *FString::Printf(TEXT("%s.%s"), *StructPath, *AssetName)))
				{
					return Found;
				}
			}
		}

		return nullptr;
	}

	static FString NormalizeBlueprintNodeSearchText(const FString& Text)
	{
		FString Normalized;
		Normalized.Reserve(Text.Len());

		for (const TCHAR Character : Text)
		{
			if (FChar::IsAlnum(Character))
			{
				Normalized.AppendChar(FChar::ToLower(Character));
			}
		}

		return Normalized;
	}

	static bool MatchesBlueprintFunctionSearch(const FString& RequestedName, const FString& CandidateName)
	{
		const FString NormalizedRequested = NormalizeBlueprintNodeSearchText(RequestedName);
		const FString NormalizedCandidate = NormalizeBlueprintNodeSearchText(CandidateName);

		if (NormalizedRequested.IsEmpty() || NormalizedCandidate.IsEmpty())
		{
			return false;
		}

		if (NormalizedRequested == NormalizedCandidate)
		{
			return true;
		}

		if (NormalizedCandidate.StartsWith(TEXT("k2")) && NormalizedCandidate.RightChop(2) == NormalizedRequested)
		{
			return true;
		}

		if (NormalizedRequested.StartsWith(TEXT("k2")) && NormalizedRequested.RightChop(2) == NormalizedCandidate)
		{
			return true;
		}

		return false;
	}

	// Result of trying to write a class/object default onto a pin.
	//   NotApplicable — the pin is not a class/object reference pin; caller should fall back to
	//                   Schema->TrySetDefaultValue (plain string default).
	//   Applied        — the class/object was resolved and landed on the pin.
	//   Failed         — the pin IS a class/object pin but the value could not be resolved, or the
	//                    pin's metaclass/class rejected it (OutError describes which).
	enum class EApplyPinDefaultResult : uint8 { NotApplicable, Applied, Failed };

	// Shared class/object pin-default path used by BOTH SetNodePinValue and BuildGraph's pin-default
	// loop (issue #552 follow-up). A hard class/object pin stores its default in Pin->DefaultObject,
	// which Schema->TrySetDefaultValue (a string path) cannot write — so a build_graph pin_default
	// like {"ActorClass":"/Script/Engine.StaticMeshActor"} used to silently no-op. Resolve the
	// class/object, write the field that matches (soft pins keep the path string in DefaultValue),
	// then read it back so a metaclass rejection is a hard failure, not a false success.
	static EApplyPinDefaultResult ApplyPinDefault(UEdGraphPin* Pin, const FString& Value, FString& OutError)
	{
		if (!Pin)
		{
			OutError = TEXT("null pin");
			return EApplyPinDefaultResult::Failed;
		}

		const FName PinCategory = Pin->PinType.PinCategory;
		const bool bClass  = (PinCategory == UEdGraphSchema_K2::PC_Class  || PinCategory == UEdGraphSchema_K2::PC_SoftClass);
		const bool bObject = (PinCategory == UEdGraphSchema_K2::PC_Object || PinCategory == UEdGraphSchema_K2::PC_SoftObject);
		if (!bClass && !bObject)
		{
			return EApplyPinDefaultResult::NotApplicable;
		}

		const UEdGraphSchema_K2* K2Schema = nullptr;
		if (const UEdGraphNode* OwningNode = Pin->GetOwningNodeUnchecked())
		{
			if (const UEdGraph* OwningGraph = OwningNode->GetGraph())
			{
				K2Schema = Cast<UEdGraphSchema_K2>(OwningGraph->GetSchema());
			}
		}

		if (bClass)
		{
			// Resolve the full path first, then native names (with U/A prefix fallbacks) and Blueprint
			// short names of any Blueprint type ("BP_Enemy_C", "WBP_Menu") via ResolveClassByName.
			UClass* ResolvedClass = LoadObject<UClass>(nullptr, *Value);
			if (!ResolvedClass)
				ResolvedClass = ResolveClassByName(Value);

			if (!ResolvedClass)
			{
				OutError = FString::Printf(TEXT("could not resolve class '%s' for class reference pin '%s'"), *Value, *Pin->PinName.ToString());
				return EApplyPinDefaultResult::Failed;
			}

			const bool bSoft = (PinCategory == UEdGraphSchema_K2::PC_SoftClass);
			if (K2Schema)
				K2Schema->TrySetDefaultObject(*Pin, ResolvedClass);
			else if (bSoft)
				Pin->DefaultValue = ResolvedClass->GetPathName();
			else
				Pin->DefaultObject = ResolvedClass;

			const bool bLanded = bSoft
				? Pin->DefaultValue.Equals(ResolvedClass->GetPathName())
				: (Pin->DefaultObject == ResolvedClass);
			if (!bLanded)
			{
				OutError = FString::Printf(TEXT("class '%s' was not accepted on class pin '%s' (the pin's expected metaclass likely rejected it)"), *Value, *Pin->PinName.ToString());
				return EApplyPinDefaultResult::Failed;
			}
			return EApplyPinDefaultResult::Applied;
		}

		// Object reference pin.
		UObject* ResolvedObject = LoadObject<UObject>(nullptr, *Value);
		if (!ResolvedObject)
		{
			OutError = FString::Printf(TEXT("could not load object '%s' for object reference pin '%s'"), *Value, *Pin->PinName.ToString());
			return EApplyPinDefaultResult::Failed;
		}

		const bool bSoft = (PinCategory == UEdGraphSchema_K2::PC_SoftObject);
		if (K2Schema)
			K2Schema->TrySetDefaultObject(*Pin, ResolvedObject);
		else if (bSoft)
			Pin->DefaultValue = ResolvedObject->GetPathName();
		else
			Pin->DefaultObject = ResolvedObject;

		const bool bLanded = bSoft
			? Pin->DefaultValue.Equals(ResolvedObject->GetPathName())
			: (Pin->DefaultObject == ResolvedObject);
		if (!bLanded)
		{
			OutError = FString::Printf(TEXT("object '%s' was not accepted on object pin '%s' (the pin's expected class likely rejected it)"), *Value, *Pin->PinName.ToString());
			return EApplyPinDefaultResult::Failed;
		}
		return EApplyPinDefaultResult::Applied;
	}

	static UBlueprintFunctionNodeSpawner* FindBestFunctionSpawner(
		UBlueprint* Blueprint,
		UEdGraph* UiGraph,
		UClass* OwnerClass,
		const FString& RequestedFunctionName)
	{
		if (!Blueprint || !OwnerClass || RequestedFunctionName.IsEmpty())
		{
			return nullptr;
		}

		const FString NormalizedRequested = NormalizeBlueprintNodeSearchText(RequestedFunctionName);
		if (NormalizedRequested.IsEmpty())
		{
			return nullptr;
		}

		UBlueprintFunctionNodeSpawner* BestSpawner = nullptr;
		int32 BestScore = MIN_int32;

		const FBlueprintActionDatabase::FActionRegistry& ActionRegistry = FBlueprintActionDatabase::Get().GetAllActions();
		for (const TPair<FObjectKey, FBlueprintActionDatabase::FActionList>& Entry : ActionRegistry)
		{
			for (UBlueprintNodeSpawner* NodeSpawner : Entry.Value)
			{
				UBlueprintFunctionNodeSpawner* FunctionSpawner = Cast<UBlueprintFunctionNodeSpawner>(NodeSpawner);
				if (!FunctionSpawner)
				{
					continue;
				}

				const UFunction* CandidateFunction = FunctionSpawner->GetFunction();
				if (!CandidateFunction || !CandidateFunction->HasAnyFunctionFlags(FUNC_BlueprintCallable))
				{
					continue;
				}

				UClass* CandidateOwnerClass = CandidateFunction->GetOwnerClass();
				if (!CandidateOwnerClass)
				{
					continue;
				}

				const bool bExactOwnerMatch = CandidateOwnerClass == OwnerClass;
				const bool bInheritedOwnerMatch = OwnerClass->IsChildOf(CandidateOwnerClass);
				if (!bExactOwnerMatch && !bInheritedOwnerMatch)
				{
					continue;
				}

				const FBlueprintActionUiSpec& UiSpec = FunctionSpawner->PrimeDefaultUiSpec(UiGraph);
				const FString DisplayName = UiSpec.MenuName.ToString();
				const FString Tooltip = UiSpec.Tooltip.ToString();
				const FString Keywords = UiSpec.Keywords.ToString();

				int32 Score = bExactOwnerMatch ? 20 : 10;
				if (MatchesBlueprintFunctionSearch(RequestedFunctionName, CandidateFunction->GetName()))
				{
					Score += 90;
				}
				if (MatchesBlueprintFunctionSearch(RequestedFunctionName, CandidateFunction->GetDisplayNameText().ToString()))
				{
					Score += 85;
				}
				if (MatchesBlueprintFunctionSearch(RequestedFunctionName, DisplayName))
				{
					Score += 100;
				}

				const FString NormalizedKeywords = NormalizeBlueprintNodeSearchText(Keywords);
				const FString NormalizedTooltip = NormalizeBlueprintNodeSearchText(Tooltip);
				if (!NormalizedKeywords.IsEmpty() && NormalizedKeywords.Contains(NormalizedRequested))
				{
					Score += 25;
				}
				if (!NormalizedTooltip.IsEmpty() && NormalizedTooltip.Contains(NormalizedRequested))
				{
					Score += 10;
				}

				if (Score > BestScore)
				{
					BestScore = Score;
					BestSpawner = FunctionSpawner;
				}
			}
		}

		return BestScore > 20 ? BestSpawner : nullptr;
	}

	// Item 16: map a "Get X"/"Set X" spawner menu name (or a bare name) to an SCS or inherited
	// component variable that belongs to the TARGET blueprint's own class hierarchy. The Blueprint
	// action database does not reliably register a spawner for SCS component variables (so
	// "SPAWN K2Node_VariableGet|Get <Component>" returned an empty id), and any same-named spawner it
	// does surface may belong to an unrelated blueprint. Returns the actual member FName, or NAME_None
	// when no component of the target matches. Matching ignores case and non-alphanumerics so the
	// display name ("Static Mesh") lines up with the variable name ("StaticMesh").
	static FName ResolveSelfComponentVariable(UBlueprint* Blueprint, const FString& MenuOrVarName)
	{
		if (!Blueprint)
		{
			return NAME_None;
		}

		FString Requested = MenuOrVarName;
		Requested.TrimStartAndEndInline();
		if (Requested.StartsWith(TEXT("Get "), ESearchCase::IgnoreCase))
			Requested = Requested.RightChop(4);
		else if (Requested.StartsWith(TEXT("Set "), ESearchCase::IgnoreCase))
			Requested = Requested.RightChop(4);

		const FString NormRequested = NormalizeBlueprintNodeSearchText(Requested);
		if (NormRequested.IsEmpty())
		{
			return NAME_None;
		}

		// 1. SCS nodes declared on this blueprint (covers components added before a compile has
		// reflected them onto the generated class).
		if (USimpleConstructionScript* SCS = Blueprint->SimpleConstructionScript)
		{
			for (USCS_Node* Node : SCS->GetAllNodes())
			{
				if (!Node)
				{
					continue;
				}
				const FName VarName = Node->GetVariableName();
				if (!VarName.IsNone() && NormalizeBlueprintNodeSearchText(VarName.ToString()) == NormRequested)
				{
					return VarName;
				}
			}
		}

		// 2. Component object properties on the generated class (covers inherited native components).
		if (UClass* GenClass = Blueprint->GeneratedClass)
		{
			for (TFieldIterator<FProperty> It(GenClass); It; ++It)
			{
				if (const FObjectProperty* ObjProp = CastField<FObjectProperty>(*It))
				{
					if (ObjProp->PropertyClass && ObjProp->PropertyClass->IsChildOf(UActorComponent::StaticClass()) &&
						NormalizeBlueprintNodeSearchText(ObjProp->GetName()) == NormRequested)
					{
						return ObjProp->GetFName();
					}
				}
			}
		}

		return NAME_None;
	}

	// Does this property answer to the requested (already normalised) name? A menu name is the
	// property's DISPLAY string, not its raw name — and for a bool the display string drops the
	// Hungarian "b" prefix, so AActor::bCanBeDamaged surfaces in the menu as "Can Be Damaged".
	// Matching the raw name alone therefore misses every boolean, which is exactly what made the
	// qualified key "…|Get Can Be Damaged|Actor" fail. Try both spellings.
	static bool PropertyMatchesSearchName(const FProperty* Property, const FString& NormRequested)
	{
		if (!Property)
		{
			return false;
		}
		if (NormalizeBlueprintNodeSearchText(Property->GetName()) == NormRequested)
		{
			return true;
		}
		const FString DisplayName = FName::NameToDisplayString(Property->GetName(), Property->IsA<FBoolProperty>());
		return NormalizeBlueprintNodeSearchText(DisplayName) == NormRequested;
	}

	// Issue #609: the same action-database staleness that hid SCS component variables (see
	// ResolveSelfComponentVariable above) also hides a member variable that was just added with
	// add_member_variable — the DB has no spawner for it yet, so "SPAWN K2Node_VariableGet|Get My Var"
	// returned an empty id and the natural "add a variable, then wire it up" flow failed on step two.
	// This resolves any variable the TARGET Blueprint genuinely owns (its own NewVariables, or an
	// inherited property on its class hierarchy) so it can be bound directly as a self member, using
	// the same normalised-name matching as the component resolver ("My Var" <-> "MyVar").
	// It deliberately does NOT widen what is reachable: a property owned by an unrelated class is not
	// on this Blueprint's hierarchy and still falls through to the ownership check.
	static FName ResolveSelfMemberVariable(UBlueprint* Blueprint, const FString& MenuOrVarName)
	{
		if (!Blueprint)
		{
			return NAME_None;
		}

		FString Requested = MenuOrVarName;
		Requested.TrimStartAndEndInline();
		if (Requested.StartsWith(TEXT("Get "), ESearchCase::IgnoreCase))
			Requested = Requested.RightChop(4);
		else if (Requested.StartsWith(TEXT("Set "), ESearchCase::IgnoreCase))
			Requested = Requested.RightChop(4);

		const FString NormRequested = NormalizeBlueprintNodeSearchText(Requested);
		if (NormRequested.IsEmpty())
		{
			return NAME_None;
		}

		// 1. Variables declared on this Blueprint, including ones added moments ago that no compile
		//    has reflected onto the generated class yet.
		for (const FBPVariableDescription& Var : Blueprint->NewVariables)
		{
			if (Var.VarName.IsNone())
			{
				continue;
			}
			const FString RawName = Var.VarName.ToString();
			// Same display-name rule as PropertyMatchesSearchName: a bool declared "bIsOpen" appears
			// in the menu as "Is Open".
			const bool bIsBool = (Var.VarType.PinCategory == UEdGraphSchema_K2::PC_Boolean);
			if (NormalizeBlueprintNodeSearchText(RawName) == NormRequested
				|| NormalizeBlueprintNodeSearchText(FName::NameToDisplayString(RawName, bIsBool)) == NormRequested)
			{
				return Var.VarName;
			}
		}

		// 2. Any property on the generated class (covers inherited native/Blueprint variables).
		if (UClass* GenClass = Blueprint->GeneratedClass)
		{
			for (TFieldIterator<FProperty> It(GenClass); It; ++It)
			{
				if (PropertyMatchesSearchName(*It, NormRequested))
				{
					return It->GetFName();
				}
			}
		}

		return NAME_None;
	}

	// Issue #610: bind a variable get/set to an EXPLICITLY named owning class, for the qualified-key
	// form "SPAWN K2Node_VariableGet|Get Jump Max Count|Character". Returns the resolved property's
	// name and fills OutOwnerClass, or NAME_None when the class or the property cannot be resolved.
	static FName ResolveExplicitOwnerVariable(const FString& OwnerClassName, const FString& MenuOrVarName, UClass*& OutOwnerClass)
	{
		OutOwnerClass = ResolveClassByName(OwnerClassName);
		if (!OutOwnerClass)
		{
			return NAME_None;
		}

		FString Requested = MenuOrVarName;
		Requested.TrimStartAndEndInline();
		if (Requested.StartsWith(TEXT("Get "), ESearchCase::IgnoreCase))
			Requested = Requested.RightChop(4);
		else if (Requested.StartsWith(TEXT("Set "), ESearchCase::IgnoreCase))
			Requested = Requested.RightChop(4);

		const FString NormRequested = NormalizeBlueprintNodeSearchText(Requested);
		if (NormRequested.IsEmpty())
		{
			return NAME_None;
		}

		for (TFieldIterator<FProperty> It(OutOwnerClass); It; ++It)
		{
			if (PropertyMatchesSearchName(*It, NormRequested))
			{
				return It->GetFName();
			}
		}

		return NAME_None;
	}

	static FString BuildEventSpawnerKey(const UBlueprintEventNodeSpawner* EventSpawner)
	{
		if (!EventSpawner)
		{
			return FString();
		}

		if (EventSpawner->IsForCustomEvent())
		{
			return TEXT("EVENT CUSTOM");
		}

		const UFunction* EventFunction = EventSpawner->GetEventFunction();
		if (!EventFunction || !EventFunction->GetOwnerClass())
		{
			return FString();
		}

		return FString::Printf(TEXT("EVENT %s::%s"), *EventFunction->GetOwnerClass()->GetName(), *EventFunction->GetName());
	}
}

UBlueprint* UBlueprintService::LoadBlueprint(const FString& BlueprintPath)
{
	if (BlueprintPath.IsEmpty())
	{
		return nullptr;
	}

	// BlueprintService edits are unsafe under Play-In-Editor, so refuse every load while PIE runs:
	// log a fixed PIE_ACTIVE: prefix naming the Blueprint path and return nullptr (LoadBlueprint is
	// the shared choke point every BlueprintService entry point funnels through). The early return
	// matters for subobject (":") paths: UEditorAssetLibrary::LoadAsset already refuses during PIE,
	// but StaticLoadObject below does not, so without it a Level Blueprint path would still resolve
	// and be edited while the log claimed the call was refused.
	if (GEditor && GEditor->PlayWorld)
	{
		UE_LOG(LogTemp, Error, TEXT("PIE_ACTIVE: LoadBlueprint refused '%s' — a Play-In-Editor session is running; stop PIE before using BlueprintService."), *BlueprintPath);
		return nullptr;
	}

	// Subobject paths (":" present) don't load through the asset library — resolve them
	// directly. Covers explicit LevelScriptBlueprint paths like
	// /Game/Maps/MyMap.MyMap:PersistentLevel.MyMap.
	if (BlueprintPath.Contains(TEXT(":")))
	{
		return Cast<UBlueprint>(StaticLoadObject(UObject::StaticClass(), nullptr, *BlueprintPath));
	}

	UObject* LoadedObject = UEditorAssetLibrary::LoadAsset(BlueprintPath);
	if (UBlueprint* Blueprint = Cast<UBlueprint>(LoadedObject))
	{
		return Blueprint;
	}

	// A map/world path resolves to its persistent level's Level Blueprint, so every
	// BlueprintService function works on level scripts by passing the map path.
	if (const UWorld* World = Cast<UWorld>(LoadedObject))
	{
		if (World->PersistentLevel)
		{
			return World->PersistentLevel->GetLevelScriptBlueprint(/*bDontCreate*/ false);
		}
	}

	return nullptr;
}

bool UBlueprintService::GetBlueprintInfo(const FString& BlueprintPath, FBlueprintDetailedInfo& OutInfo)
{
	UBlueprint* Blueprint = LoadBlueprint(BlueprintPath);
	if (!Blueprint)
	{
		UE_LOG(LogTemp, Warning, TEXT("UBlueprintService::GetBlueprintInfo: Failed to load blueprint: %s"), *BlueprintPath);
		return false;
	}

	OutInfo.BlueprintName = Blueprint->GetName();
	OutInfo.BlueprintPath = BlueprintPath;
	OutInfo.bIsWidgetBlueprint = Blueprint->IsA<UWidgetBlueprint>();

	// Get parent class
	if (UClass* ParentClass = Blueprint->ParentClass)
	{
		OutInfo.ParentClass = ParentClass->GetName();
	}

	// Get variables
	OutInfo.Variables = ListVariables(BlueprintPath);

	// Get functions
	OutInfo.Functions = ListFunctions(BlueprintPath);

	// Get components
	OutInfo.Components = ListComponents(BlueprintPath);

	return true;
}

TArray<FBlueprintVariableInfo> UBlueprintService::ListVariables(const FString& BlueprintPath)
{
	TArray<FBlueprintVariableInfo> Variables;

	UBlueprint* Blueprint = LoadBlueprint(BlueprintPath);
	if (!Blueprint)
	{
		return Variables;
	}

	for (const FBPVariableDescription& VarDesc : Blueprint->NewVariables)
	{
		FBlueprintVariableInfo VarInfo;
		VarInfo.VariableName = VarDesc.VarName.ToString();
		VarInfo.VariableType = FBlueprintTypeParser::GetFriendlyTypeName(VarDesc.VarType);
		VarInfo.Category = VarDesc.Category.ToString();
		VarInfo.bIsPublic = (VarDesc.PropertyFlags & CPF_DisableEditOnInstance) == 0;
		VarInfo.bIsExposed = (VarDesc.PropertyFlags & CPF_ExposeOnSpawn) != 0;
		VarInfo.DefaultValue = VarDesc.DefaultValue;

		Variables.Add(VarInfo);
	}

	return Variables;
}

TArray<FVibeBlueprintFunctionInfo> UBlueprintService::ListFunctions(const FString& BlueprintPath)
{
	TArray<FVibeBlueprintFunctionInfo> Functions;

	UBlueprint* Blueprint = LoadBlueprint(BlueprintPath);
	if (!Blueprint)
	{
		return Functions;
	}

	// First, enumerate from compiled GeneratedClass (provides full type info)
	if (UClass* GeneratedClass = Blueprint->GeneratedClass)
	{
		for (TFieldIterator<UFunction> FuncIt(GeneratedClass, EFieldIteratorFlags::ExcludeSuper); FuncIt; ++FuncIt)
		{
			UFunction* Function = *FuncIt;
			if (!Function)
			{
				continue;
			}

			FVibeBlueprintFunctionInfo FuncInfo;
			FuncInfo.FunctionName = Function->GetName();
			FuncInfo.bIsPure = Function->HasAnyFunctionFlags(FUNC_BlueprintPure);

			UFunction* SuperFunc = Function->GetSuperFunction();
			FuncInfo.bIsOverride = (SuperFunc != nullptr);

			for (TFieldIterator<FProperty> PropIt(Function); PropIt; ++PropIt)
			{
				FProperty* Prop = *PropIt;
				if (Prop->HasAnyPropertyFlags(CPF_ReturnParm))
				{
					FuncInfo.ReturnType = Prop->GetCPPType();
				}
				else if (Prop->HasAnyPropertyFlags(CPF_Parm))
				{
					FString ParamStr = FString::Printf(TEXT("%s: %s"), *Prop->GetName(), *Prop->GetCPPType());
					FuncInfo.Parameters.Add(ParamStr);
				}
			}

			if (FuncInfo.ReturnType.IsEmpty())
			{
				FuncInfo.ReturnType = TEXT("void");
			}

			Functions.Add(FuncInfo);
		}
	}

	// Also enumerate FunctionGraphs to catch functions added since last compile
	for (UEdGraph* Graph : Blueprint->FunctionGraphs)
	{
		if (!Graph)
		{
			continue;
		}

		const FString GraphName = Graph->GetName();

		// Skip if already found in the compiled class
		const bool bAlreadyFound = Functions.ContainsByPredicate([&GraphName](const FVibeBlueprintFunctionInfo& F)
		{
			return F.FunctionName == GraphName;
		});

		if (!bAlreadyFound)
		{
			FVibeBlueprintFunctionInfo FuncInfo;
			FuncInfo.FunctionName = GraphName;
			FuncInfo.bIsPure = false;
			FuncInfo.bIsOverride = false;
			FuncInfo.ReturnType = TEXT("void");
			Functions.Add(FuncInfo);
		}
	}

	return Functions;
}

TArray<FBlueprintGraphInfo> UBlueprintService::ListGraphs(const FString& BlueprintPath)
{
	TArray<FBlueprintGraphInfo> Graphs;

	UBlueprint* Blueprint = LoadBlueprint(BlueprintPath);
	if (!Blueprint)
	{
		UE_LOG(LogTemp, Warning, TEXT("UBlueprintService::ListGraphs: Failed to load blueprint: %s"), *BlueprintPath);
		return Graphs;
	}

	TSet<UEdGraph*> Seen;
	const auto AppendGraph = [&Graphs, &Seen](UEdGraph* Graph, const TCHAR* Kind)
	{
		if (!Graph || Seen.Contains(Graph)) { return; }
		Seen.Add(Graph);
		FBlueprintGraphInfo Info;
		Info.GraphName = Graph->GetName();
		Info.GraphKind = Kind;
		Info.NodeCount = Graph->Nodes.Num();
		Info.GraphPath = Graph->GetPathName();
		Graphs.Add(MoveTemp(Info));
	};
	const auto AppendGraphs = [&AppendGraph](const TArray<UEdGraph*>& Source, const TCHAR* Kind)
	{
		for (UEdGraph* Graph : Source)
		{
			AppendGraph(Graph, Kind);
		}
	};

	// UbergraphPages = the event-graph tabs (default "EventGraph" + any user-added pages).
	// FunctionGraphs = user functions, overrides, and auto-generated input event functions.
	// MacroGraphs   = blueprint macros.
	// DelegateSignatureGraphs = event dispatcher signature graphs.
	AppendGraphs(Blueprint->UbergraphPages,          TEXT("Ubergraph"));
	AppendGraphs(Blueprint->FunctionGraphs,          TEXT("Function"));
	AppendGraphs(Blueprint->MacroGraphs,             TEXT("Macro"));
	AppendGraphs(Blueprint->DelegateSignatureGraphs, TEXT("DelegateSignature"));

	// Return-valued interface functions are auto-materialised as graphs stored per interface
	// (FBPInterfaceDescription::Graphs), NOT in FunctionGraphs, so the loops above miss them.
	// Emit one entry per interface graph, tagging the kind with the interface name so callers can
	// tell which interface it came from ("Interface (BPI_HingedDoor)").
	for (const FBPInterfaceDescription& Intf : Blueprint->ImplementedInterfaces)
	{
		const FString IntfName = Intf.Interface ? Intf.Interface->GetName() : TEXT("Unknown");
		const FString IntfKind = FString::Printf(TEXT("Interface (%s)"), *IntfName);
		for (UEdGraph* Graph : Intf.Graphs)
		{
			AppendGraph(Graph, *IntfKind);
		}
	}

	// Match FindGraph's search universe. Nested graphs and Blueprint extensions are also
	// discoverable by explicit name and must not disappear from a complete graph inventory.
	TArray<UEdGraph*> AllGraphs;
	Blueprint->GetAllGraphs(AllGraphs);
	TSet<UEdGraph*> ChildGraphs;
	for (UEdGraph* Graph : AllGraphs)
	{
		if (!Graph) { continue; }
		TArray<UEdGraph*> Children;
		Graph->GetAllChildrenGraphs(Children);
		for (UEdGraph* Child : Children) { ChildGraphs.Add(Child); }
	}
	for (UEdGraph* Graph : AllGraphs)
	{
		AppendGraph(Graph, ChildGraphs.Contains(Graph) ? TEXT("Subgraph") : TEXT("Other"));
	}

	return Graphs;
}

bool UBlueprintService::OpenFunctionGraph(const FString& BlueprintPath, const FString& FunctionName)
{
	UBlueprint* Blueprint = LoadBlueprint(BlueprintPath);
	if (!Blueprint)
	{
		UE_LOG(LogTemp, Warning, TEXT("OpenFunctionGraph: Failed to load blueprint: %s"), *BlueprintPath);
		return false;
	}

	// Get the asset editor subsystem
	UAssetEditorSubsystem* AssetEditorSubsystem = GEditor->GetEditorSubsystem<UAssetEditorSubsystem>();
	if (!AssetEditorSubsystem)
	{
		UE_LOG(LogTemp, Warning, TEXT("OpenFunctionGraph: AssetEditorSubsystem not available"));
		return false;
	}

	// Open the blueprint in the editor
	if (!AssetEditorSubsystem->OpenEditorForAsset(Blueprint))
	{
		UE_LOG(LogTemp, Warning, TEXT("OpenFunctionGraph: Failed to open editor for blueprint"));
		return false;
	}

	// Get the blueprint editor instance
	IAssetEditorInstance* EditorInstance = AssetEditorSubsystem->FindEditorForAsset(Blueprint, false);
	FBlueprintEditor* BlueprintEditor = static_cast<FBlueprintEditor*>(EditorInstance);
	if (!BlueprintEditor)
	{
		UE_LOG(LogTemp, Warning, TEXT("OpenFunctionGraph: Could not get blueprint editor instance"));
		return false;
	}

	// Find the target graph
	UEdGraph* TargetGraph = nullptr;
	FString FunctionLower = FunctionName.ToLower();

	// Check if it's the EventGraph (uber graph)
	if (FunctionLower == TEXT("eventgraph") || FunctionLower == TEXT("event graph") || FunctionName.IsEmpty())
	{
		if (Blueprint->UbergraphPages.Num() > 0)
		{
			TargetGraph = Blueprint->UbergraphPages[0];
		}
	}
	else
	{
		// Search function graphs
		for (UEdGraph* Graph : Blueprint->FunctionGraphs)
		{
			if (Graph && Graph->GetName().Equals(FunctionName, ESearchCase::IgnoreCase))
			{
				TargetGraph = Graph;
				break;
			}
		}

		// If not found, also check uber graphs by name (some graphs might be there)
		if (!TargetGraph)
		{
			for (UEdGraph* Graph : Blueprint->UbergraphPages)
			{
				if (Graph && Graph->GetName().Equals(FunctionName, ESearchCase::IgnoreCase))
				{
					TargetGraph = Graph;
					break;
				}
			}
		}
	}

	if (!TargetGraph)
	{
		UE_LOG(LogTemp, Warning, TEXT("OpenFunctionGraph: Could not find graph '%s' in blueprint"), *FunctionName);
		return false;
	}

	// Open the graph in the editor
	BlueprintEditor->OpenDocument(TargetGraph, FDocumentTracker::OpenNewDocument);

	UE_LOG(LogTemp, Log, TEXT("OpenFunctionGraph: Opened graph '%s' in blueprint '%s'"), *TargetGraph->GetName(), *BlueprintPath);
	return true;
}

// The actual scene root is the first root-level scene component node that is not attached
// to an inherited/native parent. GetDefaultSceneRootNode() only returns the auto-generated
// DefaultSceneRoot, which is detached from the tree once a user scene component becomes root.
static USCS_Node* FindActualSceneRootNode(USimpleConstructionScript* SCS)
{
	for (USCS_Node* Node : SCS->GetRootNodes())
	{
		if (Node && Node->ComponentClass && Node->ComponentClass->IsChildOf<USceneComponent>()
			&& Node->ParentComponentOrVariableName == NAME_None)
		{
			return Node;
		}
	}
	return nullptr;
}

TArray<FBlueprintComponentInfo> UBlueprintService::ListComponents(const FString& BlueprintPath)
{
	TArray<FBlueprintComponentInfo> Components;

	UBlueprint* Blueprint = LoadBlueprint(BlueprintPath);
	if (!Blueprint)
	{
		return Components;
	}

	USimpleConstructionScript* SCS = Blueprint->SimpleConstructionScript;
	if (!SCS)
	{
		return Components;
	}

	USCS_Node* ActualRootNode = FindActualSceneRootNode(SCS);

	const TArray<USCS_Node*>& AllNodes = SCS->GetAllNodes();

	// Same-SCS attachment lives only in the parents' ChildNodes arrays (see AttachSameScsChild);
	// ParentComponentOrVariableName names inherited/native parents only. Map each node to its
	// same-SCS tree parent so AttachParent reports both kinds of attachment.
	TMap<USCS_Node*, USCS_Node*> SameScsParent;
	for (USCS_Node* Node : AllNodes)
	{
		if (!Node)
		{
			continue;
		}
		for (USCS_Node* ChildNode : Node->GetChildNodes())
		{
			SameScsParent.Add(ChildNode, Node);
		}
	}

	for (USCS_Node* Node : AllNodes)
	{
		if (!Node)
		{
			continue;
		}

		FBlueprintComponentInfo CompInfo;
		CompInfo.ComponentName = Node->GetVariableName().ToString();

		if (UClass* ComponentClass = Node->ComponentClass)
		{
			CompInfo.ComponentClass = ComponentClass->GetName();
			CompInfo.bIsSceneComponent = ComponentClass->IsChildOf<USceneComponent>();
		}

		if (Node->ParentComponentOrVariableName != NAME_None)
		{
			CompInfo.AttachParent = Node->ParentComponentOrVariableName.ToString();
		}
		else if (USCS_Node* const* TreeParent = SameScsParent.Find(Node))
		{
			CompInfo.AttachParent = (*TreeParent)->GetVariableName().ToString();
		}

		CompInfo.bIsRootComponent = (Node == ActualRootNode);

		// Get children
		for (USCS_Node* ChildNode : Node->GetChildNodes())
		{
			if (ChildNode)
			{
				CompInfo.Children.Add(ChildNode->GetVariableName().ToString());
			}
		}

		Components.Add(CompInfo);
	}

	// Also expose inherited/native components from the parent C++ class.
	// These are the "grayed out" components the Blueprint Editor shows but that are NOT SCS nodes.
	// The AI must know they exist; it cannot delete them — it should call set_root_component() instead.
	if (Blueprint->ParentClass)
	{
		UObject* ParentCDO = Blueprint->ParentClass->GetDefaultObject(false);
		if (AActor* ParentActor = Cast<AActor>(ParentCDO))
		{
			TArray<UActorComponent*> NativeComponents;
			ParentActor->GetComponents(NativeComponents, false);

			// Build a set of SCS component names to avoid duplicates
			TSet<FString> SCSNames;
			for (const FBlueprintComponentInfo& C : Components)
			{
				SCSNames.Add(C.ComponentName);
			}

			for (UActorComponent* NativeComp : NativeComponents)
			{
				if (!NativeComp)
				{
					continue;
				}

				FString NativeName = NativeComp->GetName();
				if (SCSNames.Contains(NativeName))
				{
					continue;
				}

				FBlueprintComponentInfo InheritedInfo;
				InheritedInfo.ComponentName  = NativeName;
				InheritedInfo.ComponentClass = NativeComp->GetClass()->GetName();
				InheritedInfo.bIsSceneComponent = NativeComp->IsA<USceneComponent>();
				InheritedInfo.bIsInherited   = true;

				if (USceneComponent* NativeSC = Cast<USceneComponent>(NativeComp))
				{
					if (ParentActor->GetRootComponent() == NativeSC)
					{
						InheritedInfo.bIsRootComponent = true;
					}
				}

				Components.Add(InheritedInfo);
			}
		}
	}

	return Components;
}

TArray<FBlueprintComponentInfo> UBlueprintService::GetComponentHierarchy(const FString& BlueprintPath)
{
	// For simplicity, return the same as ListComponents
	// Could be enhanced to build a proper hierarchy tree
	return ListComponents(BlueprintPath);
}

FString UBlueprintService::GetParentClass(const FString& BlueprintPath)
{
	UBlueprint* Blueprint = LoadBlueprint(BlueprintPath);
	if (!Blueprint || !Blueprint->ParentClass)
	{
		return FString();
	}

	return Blueprint->ParentClass->GetName();
}

bool UBlueprintService::IsWidgetBlueprint(const FString& BlueprintPath)
{
	UBlueprint* Blueprint = LoadBlueprint(BlueprintPath);
	if (!Blueprint)
	{
		return false;
	}

	return Blueprint->IsA<UWidgetBlueprint>();
}

// ============================================================================
// COMPONENT MANAGEMENT (manage_blueprint_component actions)
// ============================================================================

TArray<FComponentTypeInfo> UBlueprintService::GetAvailableComponents(const FString& SearchFilter, int32 MaxResults)
{
	TArray<FComponentTypeInfo> Results;
	
	for (TObjectIterator<UClass> ClassIt; ClassIt; ++ClassIt)
	{
		UClass* Class = *ClassIt;
		
		// Only include ActorComponent classes
		if (!Class->IsChildOf<UActorComponent>())
		{
			continue;
		}
		
		// Skip abstract, deprecated, hidden classes
		if (Class->HasAnyClassFlags(CLASS_Abstract | CLASS_Deprecated | CLASS_NewerVersionExists | CLASS_Hidden))
		{
			continue;
		}
		
		// Apply search filter
		if (!SearchFilter.IsEmpty())
		{
			FString ClassName = Class->GetName();
			FString DisplayName = Class->GetDisplayNameText().ToString();
			if (!ClassName.Contains(SearchFilter, ESearchCase::IgnoreCase) &&
				!DisplayName.Contains(SearchFilter, ESearchCase::IgnoreCase))
			{
				continue;
			}
		}
		
		FComponentTypeInfo Info;
		Info.Name = Class->GetName();
		Info.DisplayName = Class->GetDisplayNameText().ToString();
		Info.ClassPath = Class->GetPathName();
		Info.bIsSceneComponent = Class->IsChildOf<USceneComponent>();
		Info.bIsPrimitiveComponent = Class->IsChildOf<UPrimitiveComponent>();
		Info.bIsAbstract = Class->HasAnyClassFlags(CLASS_Abstract);
		
		// Get category from metadata. Component grouping shown in the editor's Add Component
		// menu lives in "ClassGroupNames" (e.g. "Lights"), not "Category".
		if (const FString* GroupMeta = Class->FindMetaData(TEXT("ClassGroupNames")))
		{
			Info.Category = *GroupMeta;
		}
		else if (const FString* CategoryMeta = Class->FindMetaData(TEXT("Category")))
		{
			Info.Category = *CategoryMeta;
		}
		else
		{
			Info.Category = TEXT("Miscellaneous");
		}
		
		// Get base class
		if (UClass* SuperClass = Class->GetSuperClass())
		{
			Info.BaseClass = SuperClass->GetName();
		}
		
		Results.Add(Info);
		
		// Limit results
		if (MaxResults > 0 && Results.Num() >= MaxResults)
		{
			break;
		}
	}
	
	// Sort by name
	Results.Sort([](const FComponentTypeInfo& A, const FComponentTypeInfo& B) {
		return A.Name < B.Name;
	});
	
	return Results;
}

bool UBlueprintService::GetComponentInfo(const FString& ComponentType, FComponentDetailedInfo& OutInfo)
{
	// Find the class
	UClass* ComponentClass = nullptr;
	
	// Try to find by exact name first
	for (TObjectIterator<UClass> ClassIt; ClassIt; ++ClassIt)
	{
		UClass* Class = *ClassIt;
		if (Class->IsChildOf<UActorComponent>())
		{
			if (Class->GetName() == ComponentType || Class->GetName() == ComponentType + TEXT("Component"))
			{
				ComponentClass = Class;
				break;
			}
		}
	}
	
	// Try by path
	if (!ComponentClass)
	{
		ComponentClass = FindObject<UClass>(nullptr, *ComponentType);
	}
	
	if (!ComponentClass)
	{
		UE_LOG(LogTemp, Warning, TEXT("GetComponentInfo: Component type not found: %s"), *ComponentType);
		return false;
	}
	
	OutInfo.Name = ComponentClass->GetName();
	OutInfo.DisplayName = ComponentClass->GetDisplayNameText().ToString();
	OutInfo.ClassPath = ComponentClass->GetPathName();
	OutInfo.bIsSceneComponent = ComponentClass->IsChildOf<USceneComponent>();
	OutInfo.bIsPrimitiveComponent = ComponentClass->IsChildOf<UPrimitiveComponent>();
	
	// Get category — prefer the editor's component grouping ("ClassGroupNames", e.g. "Lights")
	if (const FString* GroupMeta = ComponentClass->FindMetaData(TEXT("ClassGroupNames")))
	{
		OutInfo.Category = *GroupMeta;
	}
	else if (const FString* CategoryMeta = ComponentClass->FindMetaData(TEXT("Category")))
	{
		OutInfo.Category = *CategoryMeta;
	}
	
	// Get parent class
	if (UClass* SuperClass = ComponentClass->GetSuperClass())
	{
		OutInfo.ParentClass = SuperClass->GetName();
	}
	
	// Count properties and functions
	OutInfo.PropertyCount = 0;
	OutInfo.FunctionCount = 0;
	
	for (TFieldIterator<FProperty> PropIt(ComponentClass); PropIt; ++PropIt)
	{
		if (PropIt->HasAnyPropertyFlags(CPF_Edit | CPF_BlueprintVisible))
		{
			OutInfo.PropertyCount++;
		}
	}
	
	for (TFieldIterator<UFunction> FuncIt(ComponentClass); FuncIt; ++FuncIt)
	{
		if (FuncIt->HasAnyFunctionFlags(FUNC_BlueprintCallable))
		{
			OutInfo.FunctionCount++;
		}
	}
	
	return true;
}

/**
 * Attach Child under Parent within the SAME SimpleConstructionScript.
 * ParentComponentOrVariableName (+ ParentComponentOwnerClassName / bIsParentComponentNative)
 * is reserved for attachment to INHERITED (parent-class or native) components. When it names
 * the node's own-SCS parent, the Blueprint compiles and behaves normally, but the engine's
 * hierarchy fixup (FSceneHierarchyMapper::FixupParentage) fires the "possible cyclic linkage"
 * ensure on package load — which BuildCookRun counts as an error after every package has
 * already cooked (issues #371, #523). Same-SCS attachment is expressed by the parent's
 * ChildNodes array alone; USCS_Node::SetParent must only be used for genuinely inherited
 * parents. Clearing the fields here also heals nodes corrupted by earlier writes.
 */
static void AttachSameScsChild(USCS_Node* Parent, USCS_Node* Child)
{
	Parent->AddChildNode(Child);
	Child->Modify();
	Child->ParentComponentOrVariableName = NAME_None;
	Child->ParentComponentOwnerClassName = NAME_None;
	Child->bIsParentComponentNative = false;
}

bool UBlueprintService::AddComponent(
	const FString& BlueprintPath,
	const FString& ComponentType,
	const FString& ComponentName,
	const FString& ParentName)
{
	UBlueprint* Blueprint = LoadBlueprint(BlueprintPath);
	if (!Blueprint)
	{
		UE_LOG(LogTemp, Error, TEXT("AddComponent: Failed to load blueprint: %s"), *BlueprintPath);
		return false;
	}
	
	USimpleConstructionScript* SCS = Blueprint->SimpleConstructionScript;
	if (!SCS)
	{
		UE_LOG(LogTemp, Error, TEXT("AddComponent: Blueprint has no SCS: %s"), *BlueprintPath);
		return false;
	}
	
	// Find component class
	UClass* ComponentClass = nullptr;
	for (TObjectIterator<UClass> ClassIt; ClassIt; ++ClassIt)
	{
		UClass* Class = *ClassIt;
		if (Class->IsChildOf<UActorComponent>())
		{
			if (Class->GetName() == ComponentType || 
				Class->GetName() == ComponentType + TEXT("Component") ||
				Class->GetPathName() == ComponentType)
			{
				if (!Class->HasAnyClassFlags(CLASS_Abstract))
				{
					ComponentClass = Class;
					break;
				}
			}
		}
	}
	
	if (!ComponentClass)
	{
		UE_LOG(LogTemp, Error, TEXT("AddComponent: Component type not found or abstract: %s"), *ComponentType);
		return false;
	}
	
	// Check for duplicate name
	for (USCS_Node* Node : SCS->GetAllNodes())
	{
		if (Node && Node->GetVariableName().ToString() == ComponentName)
		{
			UE_LOG(LogTemp, Warning, TEXT("AddComponent: Component '%s' already exists"), *ComponentName);
			return false;
		}
	}
	
	// Create new SCS node
	USCS_Node* NewNode = SCS->CreateNode(ComponentClass, FName(*ComponentName));
	if (!NewNode)
	{
		UE_LOG(LogTemp, Error, TEXT("AddComponent: Failed to create SCS node for %s"), *ComponentType);
		return false;
	}
	
	// Attach to parent if specified
	if (!ParentName.IsEmpty())
	{
		USCS_Node* ParentNode = nullptr;
		for (USCS_Node* Node : SCS->GetAllNodes())
		{
			if (Node && Node->GetVariableName().ToString() == ParentName)
			{
				ParentNode = Node;
				break;
			}
		}
		
		if (ParentNode)
		{
			// ParentNode comes from this Blueprint's own SCS (the lookup above), so this must
			// NOT go through SetParent — see AttachSameScsChild (issue #523).
			AttachSameScsChild(ParentNode, NewNode);
		}
		else
		{
			UE_LOG(LogTemp, Warning, TEXT("AddComponent: Parent '%s' not found, adding to root"), *ParentName);
			SCS->AddNode(NewNode);
		}
	}
	else
	{
		// Add to root
		SCS->AddNode(NewNode);
	}
	
	// Mark blueprint as modified and recompile so the Blueprint Editor viewport refreshes immediately.
	FBlueprintEditorUtils::MarkBlueprintAsStructurallyModified(Blueprint);
	FKismetEditorUtilities::CompileBlueprint(Blueprint, EBlueprintCompileOptions::SkipSave);

	UE_LOG(LogTemp, Log, TEXT("AddComponent: Added '%s' of type '%s' to %s"), *ComponentName, *ComponentType, *BlueprintPath);
	return true;
}

bool UBlueprintService::RemoveComponent(
	const FString& BlueprintPath,
	const FString& ComponentName,
	bool bRemoveChildren)
{
	UBlueprint* Blueprint = LoadBlueprint(BlueprintPath);
	if (!Blueprint)
	{
		UE_LOG(LogTemp, Error, TEXT("RemoveComponent: Failed to load blueprint: %s"), *BlueprintPath);
		return false;
	}
	
	USimpleConstructionScript* SCS = Blueprint->SimpleConstructionScript;
	if (!SCS)
	{
		UE_LOG(LogTemp, Error, TEXT("RemoveComponent: Blueprint has no SCS: %s"), *BlueprintPath);
		return false;
	}
	
	// Find the node to remove
	USCS_Node* NodeToRemove = nullptr;
	for (USCS_Node* Node : SCS->GetAllNodes())
	{
		if (Node && Node->GetVariableName().ToString() == ComponentName)
		{
			NodeToRemove = Node;
			break;
		}
	}
	
	if (!NodeToRemove)
	{
		UE_LOG(LogTemp, Warning, TEXT("RemoveComponent: Component '%s' not found"), *ComponentName);
		return false;
	}
	
	// If removing children, recursively remove them first
	if (bRemoveChildren)
	{
		TArray<USCS_Node*> ChildNodes = NodeToRemove->GetChildNodes();
		for (USCS_Node* Child : ChildNodes)
		{
			if (Child)
			{
				FString ChildName = Child->GetVariableName().ToString();
				// Recursively remove each child with its descendants
				RemoveComponent(BlueprintPath, ChildName, true);
			}
		}
	}
	else
	{
		// If not removing children, reparent them first
		TArray<USCS_Node*> ChildNodes = NodeToRemove->GetChildNodes();
		USCS_Node* ParentNode = nullptr;
		
		// Find parent of the node being removed
		for (USCS_Node* Node : SCS->GetAllNodes())
		{
			if (Node)
			{
				for (USCS_Node* Child : Node->GetChildNodes())
				{
					if (Child == NodeToRemove)
					{
						ParentNode = Node;
						break;
					}
				}
			}
		}
		
		// Move children to parent or root
		for (USCS_Node* Child : ChildNodes)
		{
			NodeToRemove->RemoveChildNode(Child);
			if (ParentNode)
			{
				AttachSameScsChild(ParentNode, Child);
			}
			else
			{
				SCS->AddNode(Child);
			}
		}
	}
	
	// Remove the node
	SCS->RemoveNode(NodeToRemove);
	
	// Mark blueprint as modified
	FBlueprintEditorUtils::MarkBlueprintAsStructurallyModified(Blueprint);
	
	UE_LOG(LogTemp, Log, TEXT("RemoveComponent: Removed '%s' from %s"), *ComponentName, *BlueprintPath);
	return true;
}

// Helper to find component template in blueprint
static UActorComponent* FindComponentTemplate(UBlueprint* Blueprint, const FString& ComponentName)
{
	if (!Blueprint || !Blueprint->SimpleConstructionScript)
	{
		return nullptr;
	}
	
	for (USCS_Node* Node : Blueprint->SimpleConstructionScript->GetAllNodes())
	{
		if (Node && Node->GetVariableName().ToString() == ComponentName)
		{
			return Node->ComponentTemplate;
		}
	}
	
	return nullptr;
}

bool UBlueprintService::GetComponentProperty(
	const FString& BlueprintPath,
	const FString& ComponentName,
	const FString& PropertyName,
	FString& OutValue)
{
	UBlueprint* Blueprint = LoadBlueprint(BlueprintPath);
	if (!Blueprint)
	{
		UE_LOG(LogTemp, Error, TEXT("GetComponentProperty: Failed to load blueprint: %s"), *BlueprintPath);
		return false;
	}
	
	UActorComponent* Component = FindComponentTemplate(Blueprint, ComponentName);
	if (!Component)
	{
		UE_LOG(LogTemp, Warning, TEXT("GetComponentProperty: Component '%s' not found"), *ComponentName);
		return false;
	}
	
	// Find the property
	FProperty* Property = Component->GetClass()->FindPropertyByName(FName(*PropertyName));
	if (!Property)
	{
		UE_LOG(LogTemp, Warning, TEXT("GetComponentProperty: Property '%s' not found on component '%s'"), *PropertyName, *ComponentName);
		return false;
	}
	
	// Get value as string
	const void* ValuePtr = Property->ContainerPtrToValuePtr<void>(Component);
	Property->ExportTextItem_Direct(OutValue, ValuePtr, nullptr, Component, PPF_None);
	
	return true;
}

bool UBlueprintService::SetComponentProperty(
	const FString& BlueprintPath,
	const FString& ComponentName,
	const FString& PropertyName,
	const FString& PropertyValue)
{
	UBlueprint* Blueprint = LoadBlueprint(BlueprintPath);
	if (!Blueprint)
	{
		UE_LOG(LogTemp, Error, TEXT("SetComponentProperty: Failed to load blueprint: %s"), *BlueprintPath);
		return false;
	}
	
	UActorComponent* Component = FindComponentTemplate(Blueprint, ComponentName);
	if (!Component)
	{
		UE_LOG(LogTemp, Warning, TEXT("SetComponentProperty: Component '%s' not found"), *ComponentName);
		return false;
	}
	
	// Find the property
	FProperty* Property = Component->GetClass()->FindPropertyByName(FName(*PropertyName));
	if (!Property)
	{
		UE_LOG(LogTemp, Warning, TEXT("SetComponentProperty: Property '%s' not found on component '%s'"), *PropertyName, *ComponentName);
		return false;
	}
	
	// Set value from string
	void* ValuePtr = Property->ContainerPtrToValuePtr<void>(Component);

	// Mark component and blueprint as modified before making changes
	Component->PreEditChange(Property);
	Component->Modify();
	Blueprint->Modify();

	// Special handling: struct properties wrapping asset references (e.g. StateTreeReference).
	// When the value looks like an asset path ("/Game/..."), ImportText_Direct expects the full
	// struct-text format "(FieldName=Value)" and silently does nothing with a bare path.
	// Instead, find the first soft-object or object property inside the struct and set it directly.
	bool bHandledAsStruct = false;
	if (FStructProperty* StructProp = CastField<FStructProperty>(Property))
	{
		const bool bLooksLikePath = PropertyValue.StartsWith(TEXT("/"));
		if (bLooksLikePath)
		{
			for (TFieldIterator<FProperty> It(StructProp->Struct); It; ++It)
			{
				if (FSoftObjectProperty* SoftProp = CastField<FSoftObjectProperty>(*It))
				{
					void* InnerPtr = SoftProp->ContainerPtrToValuePtr<void>(ValuePtr);
					FSoftObjectPath SoftPath(PropertyValue);
					FSoftObjectPtr SoftRef(SoftPath);
					SoftProp->SetPropertyValue(InnerPtr, SoftRef);
					bHandledAsStruct = true;
					break;
				}
				if (FObjectProperty* ObjProp = CastField<FObjectProperty>(*It))
				{
					void* InnerPtr = ObjProp->ContainerPtrToValuePtr<void>(ValuePtr);
					UObject* Loaded = StaticLoadObject(ObjProp->PropertyClass, nullptr, *PropertyValue);
					if (Loaded)
					{
						ObjProp->SetObjectPropertyValue(InnerPtr, Loaded);
						bHandledAsStruct = true;
					}
					break;
				}
			}
			if (!bHandledAsStruct)
			{
				UE_LOG(LogTemp, Warning,
					TEXT("SetComponentProperty: No inner soft-object/object property found in struct '%s' for path '%s'. Falling back to ImportText."),
					*StructProp->Struct->GetName(), *PropertyValue);
			}
		}
	}

	if (!bHandledAsStruct)
	{
		if (!Property->ImportText_Direct(*PropertyValue, ValuePtr, Component, PPF_None))
		{
			UE_LOG(LogTemp, Error, TEXT("SetComponentProperty: Failed to set property '%s' to '%s'"), *PropertyName, *PropertyValue);
			return false;
		}

		// For object properties, verify the asset was actually loaded (not silently set to null).
		// This catches invalid paths like "/Engine/BasicShapes.Cube" that ImportText_Direct accepts
		// syntactically but which resolve to no asset, reporting a false success.
		if (FObjectPropertyBase* ObjProp = CastField<FObjectPropertyBase>(Property))
		{
			UObject* LoadedObj = ObjProp->GetObjectPropertyValue(ValuePtr);
			const bool bWasNoneIntent = PropertyValue.IsEmpty()
				|| PropertyValue.Equals(TEXT("None"), ESearchCase::IgnoreCase)
				|| PropertyValue.Equals(TEXT("null"),  ESearchCase::IgnoreCase);

			if (!LoadedObj && !bWasNoneIntent)
			{
				UE_LOG(LogTemp, Error,
					TEXT("SetComponentProperty: Object property '%s' resolved to null — path '%s' is invalid. "
					     "Use the full object path format: /Package/Folder/AssetName.AssetName"),
					*PropertyName, *PropertyValue);
				return false;
			}
		}
	}

	// Notify the component template that its property changed so the Blueprint Editor
	// Details panel and viewport refresh correctly.
	FPropertyChangedEvent PropertyChangedEvent(Property, EPropertyChangeType::ValueSet);
	Component->PostEditChangeProperty(PropertyChangedEvent);

	// Mark blueprint as structurally modified (covers mesh/component visual changes) and recompile.
	FBlueprintEditorUtils::MarkBlueprintAsStructurallyModified(Blueprint);
	FKismetEditorUtilities::CompileBlueprint(Blueprint, EBlueprintCompileOptions::SkipSave);

	UE_LOG(LogTemp, Log, TEXT("SetComponentProperty: Set '%s.%s' = '%s'"), *ComponentName, *PropertyName, *PropertyValue);
	return true;
}

TArray<FComponentPropertyInfo> UBlueprintService::GetAllComponentProperties(
	const FString& BlueprintPath,
	const FString& ComponentName,
	bool bIncludeInherited)
{
	TArray<FComponentPropertyInfo> Results;
	
	UBlueprint* Blueprint = LoadBlueprint(BlueprintPath);
	if (!Blueprint)
	{
		UE_LOG(LogTemp, Error, TEXT("GetAllComponentProperties: Failed to load blueprint: %s"), *BlueprintPath);
		return Results;
	}
	
	UActorComponent* Component = FindComponentTemplate(Blueprint, ComponentName);
	if (!Component)
	{
		UE_LOG(LogTemp, Warning, TEXT("GetAllComponentProperties: Component '%s' not found"), *ComponentName);
		return Results;
	}
	
	UClass* ComponentClass = Component->GetClass();
	
	for (TFieldIterator<FProperty> PropIt(ComponentClass); PropIt; ++PropIt)
	{
		FProperty* Property = *PropIt;
		
		// Skip if not including inherited
		if (!bIncludeInherited && Property->GetOwnerClass() != ComponentClass)
		{
			continue;
		}
		
		// Skip transient properties
		if (Property->HasAnyPropertyFlags(CPF_Transient | CPF_DuplicateTransient))
		{
			continue;
		}
		
		FComponentPropertyInfo Info;
		Info.PropertyName = Property->GetName();
		Info.PropertyType = Property->GetCPPType();
		Info.bIsEditable = Property->HasAnyPropertyFlags(CPF_Edit);
		Info.bIsInherited = (Property->GetOwnerClass() != ComponentClass);
		
		// Get category
		if (Property->HasMetaData(TEXT("Category")))
		{
			Info.Category = Property->GetMetaData(TEXT("Category"));
		}
		
		// Get current value
		const void* ValuePtr = Property->ContainerPtrToValuePtr<void>(Component);
		Property->ExportTextItem_Direct(Info.Value, ValuePtr, nullptr, Component, PPF_None);
		
		Results.Add(Info);
	}
	
	return Results;
}

TArray<FComponentPropertyInfo> UBlueprintService::ListComponentProperties(
	const FString& BlueprintPath,
	const FString& ComponentName,
	bool bIncludeInherited)
{
	// This is an alias for GetAllComponentProperties with a more intuitive name
	return GetAllComponentProperties(BlueprintPath, ComponentName, bIncludeInherited);
}

bool UBlueprintService::SetRootComponent(
	const FString& BlueprintPath,
	const FString& ComponentName)
{
	UBlueprint* Blueprint = LoadBlueprint(BlueprintPath);
	if (!Blueprint)
	{
		UE_LOG(LogTemp, Error, TEXT("SetRootComponent: Failed to load blueprint: %s"), *BlueprintPath);
		return false;
	}
	
	USimpleConstructionScript* SCS = Blueprint->SimpleConstructionScript;
	if (!SCS)
	{
		UE_LOG(LogTemp, Error, TEXT("SetRootComponent: Blueprint has no SCS: %s"), *BlueprintPath);
		return false;
	}
	
	// Find the component node to make root
	USCS_Node* NewRootNode = nullptr;
	USCS_Node* CurrentRootNode = FindActualSceneRootNode(SCS);
	
	for (USCS_Node* Node : SCS->GetAllNodes())
	{
		if (Node && Node->GetVariableName().ToString() == ComponentName)
		{
			NewRootNode = Node;
			break;
		}
	}
	
	if (!NewRootNode)
	{
		UE_LOG(LogTemp, Warning, TEXT("SetRootComponent: Component '%s' not found"), *ComponentName);
		return false;
	}
	
	// Check if it's already the root
	if (NewRootNode == CurrentRootNode)
	{
		UE_LOG(LogTemp, Log, TEXT("SetRootComponent: '%s' is already the root component"), *ComponentName);
		return true;
	}
	
	// Ensure the new root is a SceneComponent
	if (!NewRootNode->ComponentTemplate || !NewRootNode->ComponentTemplate->IsA<USceneComponent>())
	{
		UE_LOG(LogTemp, Error, TEXT("SetRootComponent: '%s' is not a SceneComponent and cannot be root"), *ComponentName);
		return false;
	}
	
	// Store children of the current root (if any) to reparent them
	TArray<USCS_Node*> ChildrenToReparent;
	if (CurrentRootNode)
	{
		ChildrenToReparent = CurrentRootNode->GetChildNodes();
	}
	
	// Find and remove the new root from its current parent
	USCS_Node* NewRootCurrentParent = nullptr;
	for (USCS_Node* Node : SCS->GetAllNodes())
	{
		if (Node)
		{
			for (USCS_Node* Child : Node->GetChildNodes())
			{
				if (Child == NewRootNode)
				{
					NewRootCurrentParent = Node;
					break;
				}
			}
			if (NewRootCurrentParent)
			{
				break;
			}
		}
	}
	
	// Mark blueprint as modifying
	Blueprint->Modify();
	
	// Remove new root from its current parent
	if (NewRootCurrentParent)
	{
		NewRootCurrentParent->RemoveChildNode(NewRootNode);
	}
	else
	{
		// It might be a root node itself, remove it from root nodes
		SCS->RemoveNode(NewRootNode);
	}

	// Add new root as a root node FIRST, so scene-root validation never resurrects
	// the auto-generated DefaultSceneRoot while the old root is being detached below.
	SCS->AddNode(NewRootNode);

	// RemoveChildNode/RemoveNode do NOT clear the serialized parent linkage. A root
	// node that still names a parent deserializes as attached — after save+reload the
	// SCS has no root and the cooker fires the cyclic-SCS ensure (issue #371).
	NewRootNode->ParentComponentOrVariableName = NAME_None;
	NewRootNode->ParentComponentOwnerClassName = NAME_None;
	NewRootNode->bIsParentComponentNative = false;

	// Attach a node as a same-SCS child of the new root (issue #371) — see AttachSameScsChild.
	auto AttachUnderNewRoot = [NewRootNode](USCS_Node* Child)
	{
		AttachSameScsChild(NewRootNode, Child);
	};

	// If there was a current root, we need to handle it
	if (CurrentRootNode && CurrentRootNode != NewRootNode)
	{
		// Remove children from current root first (we'll add them to new root)
		for (USCS_Node* Child : ChildrenToReparent)
		{
			if (Child && Child != NewRootNode)
			{
				CurrentRootNode->RemoveChildNode(Child);
			}
		}

		SCS->RemoveNode(CurrentRootNode);
		if (CurrentRootNode != SCS->GetDefaultSceneRootNode())
		{
			// Make the old user-created root a child of the new root
			AttachUnderNewRoot(CurrentRootNode);
		}
		// The auto-generated DefaultSceneRoot is dropped outright (matching the Blueprint
		// editor); the SCS recreates it automatically if the blueprint ever needs one again.
	}

	// Reparent the old children (except the new root) to the new root
	for (USCS_Node* Child : ChildrenToReparent)
	{
		if (Child && Child != NewRootNode && Child != CurrentRootNode)
		{
			AttachUnderNewRoot(Child);
		}
	}

	// An actor has exactly one scene root: fold any other floating root-level scene
	// components (e.g. siblings added at root level before this call) under the new root.
	TArray<USCS_Node*> OtherSceneRoots;
	for (USCS_Node* Node : SCS->GetRootNodes())
	{
		if (Node && Node != NewRootNode && Node != SCS->GetDefaultSceneRootNode()
			&& Node->ComponentClass && Node->ComponentClass->IsChildOf<USceneComponent>()
			&& Node->ParentComponentOrVariableName == NAME_None)
		{
			OtherSceneRoots.Add(Node);
		}
	}
	for (USCS_Node* Node : OtherSceneRoots)
	{
		SCS->RemoveNode(Node);
		AttachUnderNewRoot(Node);
	}

	// Let the SCS reconcile its RootNodes/default-root state before the compile —
	// this is what persists the root designation through save+reload (issue #371).
	SCS->ValidateSceneRootNodes();

	// Mark blueprint as structurally modified
	FBlueprintEditorUtils::MarkBlueprintAsStructurallyModified(Blueprint);

	// Verify the promoted node actually reads back as the scene root; report the
	// failure instead of claiming success (issue #352: no silent failures).
	if (FindActualSceneRootNode(SCS) != NewRootNode)
	{
		UE_LOG(LogTemp, Error, TEXT("SetRootComponent: '%s' did not persist as scene root of %s after validation"), *ComponentName, *BlueprintPath);
		return false;
	}

	UE_LOG(LogTemp, Log, TEXT("SetRootComponent: Set '%s' as root component in %s"), *ComponentName, *BlueprintPath);
	return true;
}

bool UBlueprintService::CompareComponents(
	const FString& BlueprintPathA,
	const FString& ComponentNameA,
	const FString& BlueprintPathB,
	const FString& ComponentNameB,
	FString& OutDifferences)
{
	// Get properties from both components
	TArray<FComponentPropertyInfo> PropsA = GetAllComponentProperties(BlueprintPathA, ComponentNameA, true);
	TArray<FComponentPropertyInfo> PropsB = GetAllComponentProperties(BlueprintPathB, ComponentNameB, true);
	
	if (PropsA.Num() == 0)
	{
		OutDifferences = FString::Printf(TEXT("Component '%s' not found in blueprint A or has no properties"), *ComponentNameA);
		return false;
	}
	
	if (PropsB.Num() == 0)
	{
		OutDifferences = FString::Printf(TEXT("Component '%s' not found in blueprint B or has no properties"), *ComponentNameB);
		return false;
	}
	
	TArray<FString> Differences;
	
	// Build map of properties from A
	TMap<FString, FComponentPropertyInfo> MapA;
	for (const FComponentPropertyInfo& Prop : PropsA)
	{
		MapA.Add(Prop.PropertyName, Prop);
	}
	
	// Build map of properties from B
	TMap<FString, FComponentPropertyInfo> MapB;
	for (const FComponentPropertyInfo& Prop : PropsB)
	{
		MapB.Add(Prop.PropertyName, Prop);
	}
	
	// Find properties only in A
	for (const auto& Pair : MapA)
	{
		if (!MapB.Contains(Pair.Key))
		{
			Differences.Add(FString::Printf(TEXT("Property '%s' only in A (%s)"), *Pair.Key, *Pair.Value.PropertyType));
		}
	}
	
	// Find properties only in B
	for (const auto& Pair : MapB)
	{
		if (!MapA.Contains(Pair.Key))
		{
			Differences.Add(FString::Printf(TEXT("Property '%s' only in B (%s)"), *Pair.Key, *Pair.Value.PropertyType));
		}
	}
	
	// Compare matching properties
	for (const auto& PairA : MapA)
	{
		if (MapB.Contains(PairA.Key))
		{
			const FComponentPropertyInfo& PropA = PairA.Value;
			const FComponentPropertyInfo& PropB = MapB[PairA.Key];
			
			// Check type difference
			if (PropA.PropertyType != PropB.PropertyType)
			{
				Differences.Add(FString::Printf(TEXT("Property '%s' type differs: '%s' vs '%s'"), 
					*PairA.Key, *PropA.PropertyType, *PropB.PropertyType));
			}
			// Check value difference (only for same types)
			else if (PropA.Value != PropB.Value)
			{
				// Truncate long values
				FString ValA = PropA.Value.Len() > 50 ? PropA.Value.Left(47) + TEXT("...") : PropA.Value;
				FString ValB = PropB.Value.Len() > 50 ? PropB.Value.Left(47) + TEXT("...") : PropB.Value;
				Differences.Add(FString::Printf(TEXT("Property '%s' value differs: '%s' vs '%s'"), 
					*PairA.Key, *ValA, *ValB));
			}
		}
	}
	
	if (Differences.Num() == 0)
	{
		OutDifferences = TEXT("Components are identical");
	}
	else
	{
		OutDifferences = FString::Join(Differences, TEXT("\n"));
	}
	
	return true;
}

bool UBlueprintService::ReparentComponent(
	const FString& BlueprintPath,
	const FString& ComponentName,
	const FString& NewParentName)
{
	UBlueprint* Blueprint = LoadBlueprint(BlueprintPath);
	if (!Blueprint)
	{
		UE_LOG(LogTemp, Error, TEXT("ReparentComponent: Failed to load blueprint: %s"), *BlueprintPath);
		return false;
	}
	
	USimpleConstructionScript* SCS = Blueprint->SimpleConstructionScript;
	if (!SCS)
	{
		UE_LOG(LogTemp, Error, TEXT("ReparentComponent: Blueprint has no SCS: %s"), *BlueprintPath);
		return false;
	}
	
	// Find the component to reparent
	USCS_Node* NodeToReparent = nullptr;
	USCS_Node* CurrentParent = nullptr;
	
	for (USCS_Node* Node : SCS->GetAllNodes())
	{
		if (Node)
		{
			if (Node->GetVariableName().ToString() == ComponentName)
			{
				NodeToReparent = Node;
			}
			
			// Check if this node is the current parent
			for (USCS_Node* Child : Node->GetChildNodes())
			{
				if (Child && Child->GetVariableName().ToString() == ComponentName)
				{
					CurrentParent = Node;
				}
			}
		}
	}
	
	if (!NodeToReparent)
	{
		UE_LOG(LogTemp, Warning, TEXT("ReparentComponent: Component '%s' not found"), *ComponentName);
		return false;
	}
	
	// Find new parent
	USCS_Node* NewParent = nullptr;
	for (USCS_Node* Node : SCS->GetAllNodes())
	{
		if (Node && Node->GetVariableName().ToString() == NewParentName)
		{
			NewParent = Node;
			break;
		}
	}
	
	if (!NewParent)
	{
		UE_LOG(LogTemp, Warning, TEXT("ReparentComponent: New parent '%s' not found"), *NewParentName);
		return false;
	}
	
	// Prevent circular parenting
	if (NodeToReparent == NewParent)
	{
		UE_LOG(LogTemp, Error, TEXT("ReparentComponent: Cannot parent component to itself"));
		return false;
	}
	
	// Check for circular reference (NewParent can't be a descendant of NodeToReparent)
	TArray<USCS_Node*> Descendants;
	TFunction<void(USCS_Node*)> CollectDescendants = [&](USCS_Node* Node) {
		for (USCS_Node* Child : Node->GetChildNodes())
		{
			if (Child)
			{
				Descendants.Add(Child);
				CollectDescendants(Child);
			}
		}
	};
	CollectDescendants(NodeToReparent);
	
	if (Descendants.Contains(NewParent))
	{
		UE_LOG(LogTemp, Error, TEXT("ReparentComponent: Circular reference - new parent is a descendant"));
		return false;
	}
	
	// Remove from current parent
	if (CurrentParent)
	{
		CurrentParent->RemoveChildNode(NodeToReparent);
	}
	else
	{
		// It's a root node
		SCS->RemoveNode(NodeToReparent);
	}
	
	// Add to new parent. NewParent comes from this Blueprint's own SCS (the lookup above),
	// so this must NOT go through SetParent — see AttachSameScsChild (issue #523).
	AttachSameScsChild(NewParent, NodeToReparent);
	
	// Mark blueprint as modified
	FBlueprintEditorUtils::MarkBlueprintAsStructurallyModified(Blueprint);
	
	UE_LOG(LogTemp, Log, TEXT("ReparentComponent: Moved '%s' to parent '%s'"), *ComponentName, *NewParentName);
	return true;
}

// ============================================================================
// VARIABLE MANAGEMENT (Phase 1)
// ============================================================================

bool UBlueprintService::AddMemberVariable(
	const FString& BlueprintPath,
	const FString& VariableName,
	const FString& VariableType,
	const FString& DefaultValue,
	bool bIsArray,
	const FString& ContainerType,
	bool bInstanceEditable)
{
	UBlueprint* Blueprint = LoadBlueprint(BlueprintPath);
	if (!Blueprint)
	{
		UE_LOG(LogTemp, Error, TEXT("AddMemberVariable: Failed to load blueprint: %s"), *BlueprintPath);
		return false;
	}

	for (const FBPVariableDescription& Var : Blueprint->NewVariables)
	{
		if (Var.VarName.ToString() == VariableName)
		{
			UE_LOG(LogTemp, Warning, TEXT("AddMemberVariable: Variable '%s' already exists in %s"), *VariableName, *BlueprintPath);
			return false;
		}
	}

	FEdGraphPinType PinType;
	FString ErrorMessage;
	if (!FBlueprintTypeParser::ParseTypeString(VariableType, PinType, bIsArray, ContainerType, ErrorMessage))
	{
		UE_LOG(LogTemp, Error, TEXT("AddMemberVariable: Failed to parse type '%s': %s"), *VariableType, *ErrorMessage);
		return false;
	}

	FBPVariableDescription NewVar;
	NewVar.VarName = FName(*VariableName);
	NewVar.VarGuid = FGuid::NewGuid();
	NewVar.VarType = PinType;
	NewVar.FriendlyName = VariableName;
	NewVar.Category = FText::FromString(TEXT("Default"));
	NewVar.DefaultValue = DefaultValue;
	// CPF_DisableEditOnInstance keeps the variable blueprint-only (not editable per placed instance).
	// Only set it when the caller did NOT ask for instance-editable, so bInstanceEditable=true yields
	// a variable that the Details panel of a placed actor can edit.
	NewVar.PropertyFlags = CPF_Edit | CPF_BlueprintVisible;
	if (!bInstanceEditable)
	{
		NewVar.PropertyFlags |= CPF_DisableEditOnInstance;
	}

	Blueprint->NewVariables.Add(NewVar);
	FBlueprintEditorUtils::MarkBlueprintAsStructurallyModified(Blueprint);

	UE_LOG(LogTemp, Log, TEXT("AddMemberVariable: Added variable '%s' of type '%s' to %s (instance_editable=%s)"), *VariableName, *VariableType, *BlueprintPath, bInstanceEditable ? TEXT("true") : TEXT("false"));
	return true;
}

bool UBlueprintService::SetVariableInstanceEditable(
	const FString& BlueprintPath,
	const FString& VariableName,
	bool bInstanceEditable)
{
	UBlueprint* Blueprint = LoadBlueprint(BlueprintPath);
	if (!Blueprint)
	{
		UE_LOG(LogTemp, Error, TEXT("SetVariableInstanceEditable: Failed to load blueprint: %s"), *BlueprintPath);
		return false;
	}

	const FName VarFName(*VariableName);
	if (FBlueprintEditorUtils::FindNewVariableIndex(Blueprint, VarFName) == INDEX_NONE)
	{
		UE_LOG(LogTemp, Warning, TEXT("SetVariableInstanceEditable: Variable '%s' not found in %s (must be one of this Blueprint's own variables)"), *VariableName, *BlueprintPath);
		return false;
	}

	// SetBlueprintOnlyEditableFlag toggles CPF_DisableEditOnInstance and marks the Blueprint
	// structurally modified. "Blueprint-only" is the inverse of "instance editable".
	FBlueprintEditorUtils::SetBlueprintOnlyEditableFlag(Blueprint, VarFName, /*bNewBlueprintOnly*/ !bInstanceEditable);

	UE_LOG(LogTemp, Log, TEXT("SetVariableInstanceEditable: '%s' on %s instance_editable=%s"), *VariableName, *BlueprintPath, bInstanceEditable ? TEXT("true") : TEXT("false"));
	return true;
}

bool UBlueprintService::RemoveMemberVariable(
	const FString& BlueprintPath,
	const FString& VariableName,
	bool bForce)
{
	UBlueprint* Blueprint = LoadBlueprint(BlueprintPath);
	if (!Blueprint)
	{
		UE_LOG(LogTemp, Warning, TEXT("RemoveMemberVariable: could not load blueprint: %s"), *BlueprintPath);
		return false;
	}

	const FName VarFName(*VariableName);

	// A component created through the Simple Construction Script surfaces as a variable too, but it is
	// NOT in NewVariables — removing it must go through the component API, not this call.
	if (Blueprint->SimpleConstructionScript)
	{
		for (const USCS_Node* Node : Blueprint->SimpleConstructionScript->GetAllNodes())
		{
			if (Node && Node->GetVariableName() == VarFName)
			{
				UE_LOG(LogTemp, Warning, TEXT("RemoveMemberVariable: '%s' is a component on %s — remove it with the component API (remove_component), not remove_member_variable."), *VariableName, *BlueprintPath);
				return false;
			}
		}
	}

	// The variable must be a real member variable (present in NewVariables).
	bool bExists = false;
	for (const FBPVariableDescription& Var : Blueprint->NewVariables)
	{
		if (Var.VarName == VarFName)
		{
			bExists = true;
			break;
		}
	}
	if (!bExists)
	{
		UE_LOG(LogTemp, Warning, TEXT("RemoveMemberVariable: variable '%s' not found in %s"), *VariableName, *BlueprintPath);
		return false;
	}

	// Count references across ALL graphs: Get/Set nodes for THIS blueprint's own member variable.
	// Require self-context and non-local scope so a same-named variable on another class (A8) or a
	// same-named function-local variable is not counted.
	TArray<UEdGraph*> Graphs;
	Blueprint->GetAllGraphs(Graphs);
	int32 TotalRefs = 0;
	TArray<FString> ReferencingGraphs;
	for (UEdGraph* Graph : Graphs)
	{
		if (!Graph)
		{
			continue;
		}
		int32 GraphRefs = 0;
		for (UEdGraphNode* Node : Graph->Nodes)
		{
			const UK2Node_Variable* VarNode = Cast<UK2Node_Variable>(Node);
			if (VarNode
				&& VarNode->VariableReference.IsSelfContext()
				&& !VarNode->VariableReference.IsLocalScope()
				&& VarNode->GetVarName() == VarFName)
			{
				++GraphRefs;
			}
		}
		if (GraphRefs > 0)
		{
			TotalRefs += GraphRefs;
			ReferencingGraphs.Add(FString::Printf(TEXT("%s (%d)"), *Graph->GetName(), GraphRefs));
		}
	}

	if (TotalRefs > 0 && !bForce)
	{
		UE_LOG(LogTemp, Warning, TEXT("RemoveMemberVariable: '%s' is referenced by %d node(s) in %s: %s. Pass force=True to remove the variable and its referencing nodes."),
			*VariableName, TotalRefs, *BlueprintPath, *FString::Join(ReferencingGraphs, TEXT(", ")));
		return false;
	}

	// FBlueprintEditorUtils::RemoveMemberVariable removes the referencing Get/Set nodes as well.
	FBlueprintEditorUtils::RemoveMemberVariable(Blueprint, VarFName);
	FBlueprintEditorUtils::MarkBlueprintAsStructurallyModified(Blueprint);

	// Verify by readback — return true only when the variable is actually gone.
	for (const FBPVariableDescription& Var : Blueprint->NewVariables)
	{
		if (Var.VarName == VarFName)
		{
			UE_LOG(LogTemp, Error, TEXT("RemoveMemberVariable: '%s' is still present after removal in %s"), *VariableName, *BlueprintPath);
			return false;
		}
	}

	UE_LOG(LogTemp, Log, TEXT("RemoveMemberVariable: removed '%s' from %s (%d reference node(s) removed)"), *VariableName, *BlueprintPath, TotalRefs);
	return true;
}

bool UBlueprintService::SetVariableDefaultValue(
	const FString& BlueprintPath,
	const FString& VariableName,
	const FString& DefaultValue)
{
	UBlueprint* Blueprint = LoadBlueprint(BlueprintPath);
	if (!Blueprint)
	{
		UE_LOG(LogTemp, Error, TEXT("SetVariableDefaultValue: Failed to load blueprint: %s"), *BlueprintPath);
		return false;
	}

	// Find the variable among this Blueprint's OWN variables first — the fast path stores the
	// default directly on the FBPVariableDescription.
	for (FBPVariableDescription& Var : Blueprint->NewVariables)
	{
		if (Var.VarName.ToString() == VariableName)
		{
			Var.DefaultValue = DefaultValue;
			FBlueprintEditorUtils::MarkBlueprintAsModified(Blueprint);
			UE_LOG(LogTemp, Log, TEXT("SetVariableDefaultValue: Set '%s' default to '%s'"), *VariableName, *DefaultValue);
			return true;
		}
	}

	// Not one of our own variables — it may be inherited from a parent Blueprint/class. Inherited
	// variables are not in NewVariables; their per-class default lives on the CDO. Resolve the
	// FProperty on the generated class (which walks the whole class chain) and write the value
	// straight into the CDO so the child's instances read it back.
	UClass* GenClass = Blueprint->GeneratedClass;
	FProperty* Property = GenClass ? GenClass->FindPropertyByName(FName(*VariableName)) : nullptr;
	if (Property)
	{
		UObject* CDO = GenClass->GetDefaultObject();
		if (!CDO)
		{
			UE_LOG(LogTemp, Error, TEXT("SetVariableDefaultValue: '%s' resolved on %s but the class has no CDO"), *VariableName, *BlueprintPath);
			return false;
		}

		uint8* ValuePtr = Property->ContainerPtrToValuePtr<uint8>(CDO);
		if (!FBlueprintEditorUtils::PropertyValueFromString(Property, DefaultValue, reinterpret_cast<uint8*>(CDO), CDO))
		{
			UE_LOG(LogTemp, Warning, TEXT("SetVariableDefaultValue: could not parse '%s' into inherited variable '%s' (type %s) on %s"),
				*DefaultValue, *VariableName, *Property->GetCPPType(), *BlueprintPath);
			return false;
		}

		FBlueprintEditorUtils::MarkBlueprintAsModified(Blueprint);
		FString ReadBack;
		Property->ExportTextItem_Direct(ReadBack, ValuePtr, ValuePtr, CDO, PPF_None);
		UE_LOG(LogTemp, Log, TEXT("SetVariableDefaultValue: Set inherited '%s' CDO default to '%s' (readback '%s') on %s"),
			*VariableName, *DefaultValue, *ReadBack, *BlueprintPath);
		return true;
	}

	UE_LOG(LogTemp, Warning, TEXT("SetVariableDefaultValue: Variable '%s' not found in %s (neither an own variable nor an inherited property)"), *VariableName, *BlueprintPath);
	return false;
}

bool UBlueprintService::GetVariableInfo(
	const FString& BlueprintPath,
	const FString& VariableName,
	FBlueprintVariableDetailedInfo& OutInfo)
{
	UBlueprint* Blueprint = LoadBlueprint(BlueprintPath);
	if (!Blueprint)
	{
		UE_LOG(LogTemp, Error, TEXT("GetVariableInfo: Failed to load blueprint: %s"), *BlueprintPath);
		return false;
	}

	// Find the variable
	for (const FBPVariableDescription& VarDesc : Blueprint->NewVariables)
	{
		if (VarDesc.VarName.ToString() == VariableName)
		{
			OutInfo.VariableName = VarDesc.VarName.ToString();
			OutInfo.VariableType = FBlueprintTypeParser::GetFriendlyTypeName(VarDesc.VarType);
			OutInfo.MapTypeDescriptor.Reset();
			if (VarDesc.VarType.IsMap())
			{
				FEdGraphPinType::StaticStruct()->ExportText(OutInfo.MapTypeDescriptor, &VarDesc.VarType, nullptr, nullptr, PPF_None, nullptr);
			}
			OutInfo.Category = VarDesc.Category.ToString();
			OutInfo.DefaultValue = VarDesc.DefaultValue;

			// Get tooltip from metadata
			if (VarDesc.HasMetaData(TEXT("tooltip")))
			{
				OutInfo.Tooltip = VarDesc.GetMetaData(TEXT("tooltip"));
			}

			// Build type path from pin type
			if (VarDesc.VarType.PinSubCategoryObject.IsValid())
			{
				const UObject* TypeObj = VarDesc.VarType.PinSubCategoryObject.Get();
				if (TypeObj)
				{
					OutInfo.TypePath = TypeObj->GetPathName();
				}
			}
			else
			{
				// Primitive types
				OutInfo.TypePath = FString::Printf(TEXT("/Script/CoreUObject.%sProperty"), *VarDesc.VarType.PinCategory.ToString());
			}

			// Property flags
			OutInfo.bIsInstanceEditable = (VarDesc.PropertyFlags & CPF_DisableEditOnInstance) == 0;
			// BlueprintEditorLibrary authors metadata; compilation adds the flag to the generated property.
			OutInfo.bIsExposeOnSpawn = VarDesc.HasMetaData(FBlueprintMetadata::MD_ExposeOnSpawn)
				|| (VarDesc.PropertyFlags & CPF_ExposeOnSpawn) != 0;
			OutInfo.bIsPrivate = VarDesc.HasMetaData(FBlueprintMetadata::MD_Private) && VarDesc.GetMetaData(FBlueprintMetadata::MD_Private).Equals(TEXT("true"), ESearchCase::IgnoreCase);
			OutInfo.bIsBlueprintReadOnly = (VarDesc.PropertyFlags & CPF_BlueprintReadOnly) != 0;
			OutInfo.bIsExposeToCinematics = (VarDesc.PropertyFlags & CPF_Interp) != 0;

			// Container type
			OutInfo.bIsArray = (VarDesc.VarType.ContainerType == EPinContainerType::Array);
			OutInfo.bIsSet = (VarDesc.VarType.ContainerType == EPinContainerType::Set);
			OutInfo.bIsMap = (VarDesc.VarType.ContainerType == EPinContainerType::Map);

			// Replication
			if (VarDesc.RepNotifyFunc != NAME_None)
			{
				OutInfo.ReplicationCondition = TEXT("RepNotify");
			}
			else if (VarDesc.PropertyFlags & CPF_Net)
			{
				OutInfo.ReplicationCondition = TEXT("Replicated");
			}
			else
			{
				OutInfo.ReplicationCondition = TEXT("None");
			}

			UE_LOG(LogTemp, Log, TEXT("GetVariableInfo: Got info for '%s' in %s"), *VariableName, *BlueprintPath);
			return true;
		}
	}

	UE_LOG(LogTemp, Warning, TEXT("GetVariableInfo: Variable '%s' not found in %s"), *VariableName, *BlueprintPath);
	return false;
}

TArray<FVariableTypeInfo> UBlueprintService::SearchVariableTypes(
	const FString& SearchTerm,
	const FString& Category,
	int32 MaxResults)
{
	TArray<FVariableTypeInfo> Results;

	// Pre-defined basic types (always available)
	struct FBuiltInType
	{
		FString TypeName;
		FString TypePath;
		FString Category;
		FString Description;
	};

	TArray<FBuiltInType> BuiltInTypes = {
		// Basic types
		{ TEXT("Boolean"), TEXT("bool"), TEXT("Basic"), TEXT("True or false value") },
		{ TEXT("Byte"), TEXT("byte"), TEXT("Basic"), TEXT("8-bit unsigned integer (0-255)") },
		{ TEXT("Integer"), TEXT("int"), TEXT("Basic"), TEXT("32-bit signed integer") },
		{ TEXT("Integer64"), TEXT("int64"), TEXT("Basic"), TEXT("64-bit signed integer") },
		{ TEXT("Float"), TEXT("float"), TEXT("Basic"), TEXT("Single precision floating point (32-bit)") },
		{ TEXT("Double"), TEXT("double"), TEXT("Basic"), TEXT("Double precision floating point (64-bit)") },
		{ TEXT("Name"), TEXT("FName"), TEXT("Basic"), TEXT("Unique identifier name") },
		{ TEXT("String"), TEXT("FString"), TEXT("Basic"), TEXT("Text string") },
		{ TEXT("Text"), TEXT("FText"), TEXT("Basic"), TEXT("Localizable text") },

		// Common structures
		{ TEXT("Vector"), TEXT("FVector"), TEXT("Structure"), TEXT("3D vector (X, Y, Z)") },
		{ TEXT("Vector2D"), TEXT("FVector2D"), TEXT("Structure"), TEXT("2D vector (X, Y)") },
		{ TEXT("Vector4"), TEXT("FVector4"), TEXT("Structure"), TEXT("4D vector (X, Y, Z, W)") },
		{ TEXT("Rotator"), TEXT("FRotator"), TEXT("Structure"), TEXT("Rotation in 3D space (Pitch, Yaw, Roll)") },
		{ TEXT("Transform"), TEXT("FTransform"), TEXT("Structure"), TEXT("Location, rotation, and scale") },
		{ TEXT("Quat"), TEXT("FQuat"), TEXT("Structure"), TEXT("Quaternion rotation") },
		{ TEXT("Color"), TEXT("FColor"), TEXT("Structure"), TEXT("RGBA color (0-255)") },
		{ TEXT("LinearColor"), TEXT("FLinearColor"), TEXT("Structure"), TEXT("Linear RGBA color (0.0-1.0)") },
		{ TEXT("DateTime"), TEXT("FDateTime"), TEXT("Structure"), TEXT("Date and time") },
		{ TEXT("Timespan"), TEXT("FTimespan"), TEXT("Structure"), TEXT("Time duration") },
		{ TEXT("Guid"), TEXT("FGuid"), TEXT("Structure"), TEXT("Globally unique identifier") },
		{ TEXT("IntPoint"), TEXT("FIntPoint"), TEXT("Structure"), TEXT("2D integer point") },
		{ TEXT("IntVector"), TEXT("FIntVector"), TEXT("Structure"), TEXT("3D integer vector") },
		{ TEXT("Box"), TEXT("FBox"), TEXT("Structure"), TEXT("3D axis-aligned bounding box") },
		{ TEXT("Box2D"), TEXT("FBox2D"), TEXT("Structure"), TEXT("2D axis-aligned bounding box") },

		// Common object types
		{ TEXT("Object"), TEXT("UObject"), TEXT("Object"), TEXT("Base Unreal object reference") },
		{ TEXT("Actor"), TEXT("AActor"), TEXT("Object"), TEXT("Actor reference") },
		{ TEXT("Pawn"), TEXT("APawn"), TEXT("Object"), TEXT("Pawn reference") },
		{ TEXT("Character"), TEXT("ACharacter"), TEXT("Object"), TEXT("Character reference") },
		{ TEXT("PlayerController"), TEXT("APlayerController"), TEXT("Object"), TEXT("Player controller reference") },
		{ TEXT("ActorComponent"), TEXT("UActorComponent"), TEXT("Object"), TEXT("Actor component reference") },
		{ TEXT("SceneComponent"), TEXT("USceneComponent"), TEXT("Object"), TEXT("Scene component reference") },
		{ TEXT("StaticMeshComponent"), TEXT("UStaticMeshComponent"), TEXT("Object"), TEXT("Static mesh component") },
		{ TEXT("SkeletalMeshComponent"), TEXT("USkeletalMeshComponent"), TEXT("Object"), TEXT("Skeletal mesh component") },
		{ TEXT("Texture2D"), TEXT("UTexture2D"), TEXT("Object"), TEXT("2D texture reference") },
		{ TEXT("Material"), TEXT("UMaterialInterface"), TEXT("Object"), TEXT("Material reference") },
		{ TEXT("SoundBase"), TEXT("USoundBase"), TEXT("Object"), TEXT("Sound reference") },
		{ TEXT("ParticleSystem"), TEXT("UParticleSystem"), TEXT("Object"), TEXT("Particle system reference") },
		{ TEXT("DataTable"), TEXT("UDataTable"), TEXT("Object"), TEXT("Data table reference") },
		{ TEXT("CurveFloat"), TEXT("UCurveFloat"), TEXT("Object"), TEXT("Float curve reference") },
		{ TEXT("AnimMontage"), TEXT("UAnimMontage"), TEXT("Object"), TEXT("Animation montage reference") },
		{ TEXT("AnimSequence"), TEXT("UAnimSequence"), TEXT("Object"), TEXT("Animation sequence reference") },
		{ TEXT("Blueprint"), TEXT("UBlueprint"), TEXT("Object"), TEXT("Blueprint asset reference") },
		{ TEXT("UserWidget"), TEXT("UUserWidget"), TEXT("Object"), TEXT("User widget reference") },
		{ TEXT("World"), TEXT("UWorld"), TEXT("Object"), TEXT("World reference") },
	};

	// Filter and add matching types
	for (const FBuiltInType& Type : BuiltInTypes)
	{
		// Check category filter
		if (!Category.IsEmpty() && !Type.Category.Equals(Category, ESearchCase::IgnoreCase))
		{
			continue;
		}

		// Check search term
		if (!SearchTerm.IsEmpty())
		{
			if (!Type.TypeName.Contains(SearchTerm, ESearchCase::IgnoreCase) &&
				!Type.TypePath.Contains(SearchTerm, ESearchCase::IgnoreCase) &&
				!Type.Description.Contains(SearchTerm, ESearchCase::IgnoreCase))
			{
				continue;
			}
		}

		FVariableTypeInfo Info;
		Info.TypeName = Type.TypeName;
		Info.TypePath = Type.TypePath;
		Info.Category = Type.Category;
		Info.Description = Type.Description;
		Results.Add(Info);

		if (MaxResults > 0 && Results.Num() >= MaxResults)
		{
			break;
		}
	}

	UE_LOG(LogTemp, Log, TEXT("SearchVariableTypes: Found %d types matching '%s' (category: '%s')"),
		Results.Num(), *SearchTerm, *Category);

	return Results;
}

// ============================================================================
// EVENT DISPATCHER MANAGEMENT
// ============================================================================

namespace
{
	// Locate a delegate signature graph by name on a blueprint.
	static UEdGraph* FindDelegateSignatureGraph(UBlueprint* Blueprint, const FString& DispatcherName)
	{
		if (!Blueprint)
		{
			return nullptr;
		}
		for (UEdGraph* Graph : Blueprint->DelegateSignatureGraphs)
		{
			if (Graph && Graph->GetName().Equals(DispatcherName, ESearchCase::IgnoreCase))
			{
				return Graph;
			}
		}
		return nullptr;
	}

	// Resolve a multicast delegate property from the blueprint's skeleton or generated class.
	static FMulticastDelegateProperty* FindDispatcherProperty(UBlueprint* Blueprint, const FString& DispatcherName)
	{
		if (!Blueprint)
		{
			return nullptr;
		}
		const FName DispatcherFName(*DispatcherName);
		auto FindOn = [&DispatcherName, &DispatcherFName](UClass* Class) -> FMulticastDelegateProperty*
		{
			if (!Class)
			{
				return nullptr;
			}
			for (TFieldIterator<FMulticastDelegateProperty> It(Class); It; ++It)
			{
				if (It->GetFName() == DispatcherFName || It->GetName().Equals(DispatcherName, ESearchCase::IgnoreCase))
				{
					return *It;
				}
			}
			return nullptr;
		};
		if (FMulticastDelegateProperty* P = FindOn(Blueprint->SkeletonGeneratedClass)) { return P; }
		return FindOn(Blueprint->GeneratedClass);
	}
}

bool UBlueprintService::AddEventDispatcher(
	const FString& BlueprintPath,
	const FString& DispatcherName)
{
	UBlueprint* Blueprint = LoadBlueprint(BlueprintPath);
	if (!Blueprint)
	{
		UE_LOG(LogTemp, Error, TEXT("AddEventDispatcher: Failed to load blueprint: %s"), *BlueprintPath);
		return false;
	}

	if (DispatcherName.IsEmpty())
	{
		UE_LOG(LogTemp, Error, TEXT("AddEventDispatcher: DispatcherName is empty"));
		return false;
	}

	// Idempotency check — fail if a variable, signature graph, or any other Kismet member with this name already exists.
	for (const FBPVariableDescription& Var : Blueprint->NewVariables)
	{
		if (Var.VarName.ToString().Equals(DispatcherName, ESearchCase::IgnoreCase))
		{
			UE_LOG(LogTemp, Warning, TEXT("AddEventDispatcher: A variable named '%s' already exists in %s"), *DispatcherName, *BlueprintPath);
			return false;
		}
	}
	if (FindDelegateSignatureGraph(Blueprint, DispatcherName))
	{
		UE_LOG(LogTemp, Warning, TEXT("AddEventDispatcher: A signature graph named '%s' already exists in %s"), *DispatcherName, *BlueprintPath);
		return false;
	}

	const FScopedTransaction Transaction(NSLOCTEXT("VibeUE", "AddEventDispatcher", "Add Event Dispatcher"));
	Blueprint->Modify();

	const FName DispatcherFName(*DispatcherName);
	const UEdGraphSchema_K2* K2Schema = GetDefault<UEdGraphSchema_K2>();
	check(K2Schema);

	// 1. Add the multicast delegate member variable
	FEdGraphPinType DelegateType;
	DelegateType.PinCategory = UEdGraphSchema_K2::PC_MCDelegate;
	if (!FBlueprintEditorUtils::AddMemberVariable(Blueprint, DispatcherFName, DelegateType))
	{
		UE_LOG(LogTemp, Error, TEXT("AddEventDispatcher: AddMemberVariable failed for '%s' on %s"), *DispatcherName, *BlueprintPath);
		return false;
	}

	// 2. Create the signature graph
	UEdGraph* NewGraph = FBlueprintEditorUtils::CreateNewGraph(
		Blueprint, DispatcherFName, UEdGraph::StaticClass(), UEdGraphSchema_K2::StaticClass());
	if (!NewGraph)
	{
		FBlueprintEditorUtils::RemoveMemberVariable(Blueprint, DispatcherFName);
		UE_LOG(LogTemp, Error, TEXT("AddEventDispatcher: CreateNewGraph failed for '%s' on %s"), *DispatcherName, *BlueprintPath);
		return false;
	}
	NewGraph->bEditable = false;

	// 3. Configure the signature graph: default nodes + function entry as multicast delegate signature
	K2Schema->CreateDefaultNodesForGraph(*NewGraph);
	K2Schema->CreateFunctionGraphTerminators(*NewGraph, static_cast<UClass*>(nullptr));
	K2Schema->AddExtraFunctionFlags(NewGraph, (FUNC_BlueprintCallable | FUNC_BlueprintEvent | FUNC_Public));
	K2Schema->MarkFunctionEntryAsEditable(NewGraph, true);

	Blueprint->DelegateSignatureGraphs.Add(NewGraph);

	// 4. Trigger skeleton recompile so the FMulticastDelegateProperty is available immediately
	FBlueprintEditorUtils::MarkBlueprintAsStructurallyModified(Blueprint);

	UE_LOG(LogTemp, Log, TEXT("AddEventDispatcher: Added '%s' to %s"), *DispatcherName, *BlueprintPath);
	return true;
}

bool UBlueprintService::RemoveEventDispatcher(
	const FString& BlueprintPath,
	const FString& DispatcherName)
{
	UBlueprint* Blueprint = LoadBlueprint(BlueprintPath);
	if (!Blueprint)
	{
		UE_LOG(LogTemp, Error, TEXT("RemoveEventDispatcher: Failed to load blueprint: %s"), *BlueprintPath);
		return false;
	}

	UEdGraph* SignatureGraph = FindDelegateSignatureGraph(Blueprint, DispatcherName);
	bool bHadVariable = false;
	for (const FBPVariableDescription& Var : Blueprint->NewVariables)
	{
		if (Var.VarName.ToString().Equals(DispatcherName, ESearchCase::IgnoreCase))
		{
			bHadVariable = true;
			break;
		}
	}

	if (!SignatureGraph && !bHadVariable)
	{
		UE_LOG(LogTemp, Warning, TEXT("RemoveEventDispatcher: '%s' not found on %s"), *DispatcherName, *BlueprintPath);
		return false;
	}

	const FScopedTransaction Transaction(NSLOCTEXT("VibeUE", "RemoveEventDispatcher", "Remove Event Dispatcher"));
	Blueprint->Modify();

	if (SignatureGraph)
	{
		Blueprint->DelegateSignatureGraphs.Remove(SignatureGraph);
		FBlueprintEditorUtils::RemoveGraph(Blueprint, SignatureGraph, EGraphRemoveFlags::Recompile);
	}

	if (bHadVariable)
	{
		FBlueprintEditorUtils::RemoveMemberVariable(Blueprint, FName(*DispatcherName));
	}

	FBlueprintEditorUtils::MarkBlueprintAsStructurallyModified(Blueprint);

	UE_LOG(LogTemp, Log, TEXT("RemoveEventDispatcher: Removed '%s' from %s"), *DispatcherName, *BlueprintPath);
	return true;
}

bool UBlueprintService::AddEventDispatcherParameter(
	const FString& BlueprintPath,
	const FString& DispatcherName,
	const FString& ParameterName,
	const FString& ParameterType,
	bool bIsArray,
	const FString& ContainerType)
{
	UBlueprint* Blueprint = LoadBlueprint(BlueprintPath);
	if (!Blueprint)
	{
		UE_LOG(LogTemp, Error, TEXT("AddEventDispatcherParameter: Failed to load blueprint: %s"), *BlueprintPath);
		return false;
	}

	UEdGraph* SignatureGraph = FindDelegateSignatureGraph(Blueprint, DispatcherName);
	if (!SignatureGraph)
	{
		UE_LOG(LogTemp, Error, TEXT("AddEventDispatcherParameter: Dispatcher '%s' not found on %s"), *DispatcherName, *BlueprintPath);
		return false;
	}

	FEdGraphPinType PinType;
	FString ErrorMessage;
	if (!FBlueprintTypeParser::ParseTypeString(ParameterType, PinType, bIsArray, ContainerType, ErrorMessage))
	{
		UE_LOG(LogTemp, Error, TEXT("AddEventDispatcherParameter: Failed to parse type '%s': %s"), *ParameterType, *ErrorMessage);
		return false;
	}

	TArray<UK2Node_FunctionEntry*> EntryNodes;
	SignatureGraph->GetNodesOfClass(EntryNodes);
	if (EntryNodes.Num() == 0 || !EntryNodes[0])
	{
		UE_LOG(LogTemp, Error, TEXT("AddEventDispatcherParameter: No entry node found in signature graph '%s'"), *DispatcherName);
		return false;
	}

	const FScopedTransaction Transaction(NSLOCTEXT("VibeUE", "AddEventDispatcherParam", "Add Event Dispatcher Parameter"));
	Blueprint->Modify();

	EntryNodes[0]->CreateUserDefinedPin(FName(*ParameterName), PinType, EGPD_Output);

	FBlueprintEditorUtils::MarkBlueprintAsStructurallyModified(Blueprint);
	UE_LOG(LogTemp, Log, TEXT("AddEventDispatcherParameter: Added '%s' (%s) to dispatcher '%s' on %s"),
		*ParameterName, *ParameterType, *DispatcherName, *BlueprintPath);
	return true;
}

FString UBlueprintService::AddCallDelegateNode(
	const FString& BlueprintPath,
	const FString& GraphName,
	const FString& DispatcherName,
	float PosX,
	float PosY)
{
	UBlueprint* Blueprint = LoadBlueprint(BlueprintPath);
	if (!Blueprint)
	{
		UE_LOG(LogTemp, Error, TEXT("AddCallDelegateNode: Failed to load blueprint: %s"), *BlueprintPath);
		return FString();
	}

	UEdGraph* Graph = FindGraph(Blueprint, GraphName);
	if (!Graph)
	{
		UE_LOG(LogTemp, Error, TEXT("AddCallDelegateNode: Graph '%s' not found in %s"), *GraphName, *BlueprintPath);
		return FString();
	}

	FMulticastDelegateProperty* DelegateProp = FindDispatcherProperty(Blueprint, DispatcherName);
	if (!DelegateProp)
	{
		UE_LOG(LogTemp, Error, TEXT("AddCallDelegateNode: Dispatcher '%s' not found on %s (compile the blueprint after add_event_dispatcher if you haven't)"),
			*DispatcherName, *BlueprintPath);
		return FString();
	}

	UK2Node_CallDelegate* CallNode = NewObject<UK2Node_CallDelegate>(Graph);
	CallNode->SetFromProperty(DelegateProp, /*bSelfContext=*/true, Blueprint->SkeletonGeneratedClass ? Blueprint->SkeletonGeneratedClass : Blueprint->GeneratedClass);

	Graph->AddNode(CallNode, false, false);
	CallNode->CreateNewGuid();
	CallNode->PostPlacedNewNode();
	CallNode->AllocateDefaultPins();

	CallNode->NodePosX = PosX;
	CallNode->NodePosY = PosY;

	FBlueprintEditorUtils::MarkBlueprintAsModified(Blueprint);
	UE_LOG(LogTemp, Log, TEXT("AddCallDelegateNode: Added Call %s in %s on %s"),
		*DispatcherName, *GraphName, *BlueprintPath);

	return CallNode->NodeGuid.ToString();
}

// ============================================================================
// FUNCTION MANAGEMENT (Phase 2)
// ============================================================================

bool UBlueprintService::CreateMacroGraph(const FString& BlueprintPath, const FString& MacroName)
{
	UBlueprint* Blueprint = LoadBlueprint(BlueprintPath);
	if (!Blueprint)
	{
		UE_LOG(LogTemp, Error, TEXT("CreateMacroGraph: Failed to load blueprint: %s"), *BlueprintPath);
		return false;
	}

	// Idempotent — return true if the macro graph already exists
	for (UEdGraph* Graph : Blueprint->MacroGraphs)
	{
		if (Graph && Graph->GetName() == MacroName)
		{
			UE_LOG(LogTemp, Warning, TEXT("CreateMacroGraph: Macro '%s' already exists in %s"), *MacroName, *BlueprintPath);
			return true;
		}
	}

	UEdGraph* NewGraph = FBlueprintEditorUtils::CreateNewGraph(
		Blueprint,
		FName(*MacroName),
		UEdGraph::StaticClass(),
		UEdGraphSchema_K2::StaticClass()
	);

	if (!NewGraph)
	{
		UE_LOG(LogTemp, Error, TEXT("CreateMacroGraph: Failed to create graph '%s' in %s"), *MacroName, *BlueprintPath);
		return false;
	}

	NewGraph->bEditable = true;
	FBlueprintEditorUtils::AddMacroGraph(Blueprint, NewGraph, /*bIsUserCreated=*/true, /*SignatureFromClass=*/nullptr);
	FBlueprintEditorUtils::MarkBlueprintAsStructurallyModified(Blueprint);

	UE_LOG(LogTemp, Log, TEXT("CreateMacroGraph: Created macro '%s' in %s"), *MacroName, *BlueprintPath);
	return true;
}

// Mirrors the editor's FBaseBlueprintGraphActionDetails::OnParamsChanged: rebuild the edited entry/result node from its
// signature, then let the schema reconstruct every call site of the function (FParamsChangedHelper). Without this,
// existing call nodes keep the old pin list until they are refreshed by hand ("Could not find a pin" on connect).
static void ApplyFunctionSignatureChange(UK2Node_EditablePinBase* Node)
{
	const bool bCurDisableOrphanSaving = Node->bDisableOrphanPinSaving;
	Node->bDisableOrphanPinSaving = true;
	Node->ReconstructNode();
	Node->bDisableOrphanPinSaving = bCurDisableOrphanSaving;

	GetDefault<UEdGraphSchema_K2>()->HandleParameterDefaultValueChanged(Node);
}

bool UBlueprintService::AddFunctionParameter(
	const FString& BlueprintPath,
	const FString& FunctionName,
	const FString& ParameterName,
	const FString& ParameterType,
	bool bIsOutput,
	bool bIsReference,
	const FString& DefaultValue,
	bool bIsArray,
	const FString& ContainerType)
{
	UBlueprint* Blueprint = LoadBlueprint(BlueprintPath);
	if (!Blueprint)
	{
		UE_LOG(LogTemp, Error, TEXT("AddFunctionParameter: Failed to load blueprint: %s"), *BlueprintPath);
		return false;
	}

	// Find the function graph
	UEdGraph* FunctionGraph = nullptr;
	TArray<UEdGraph*> Graphs;
	Blueprint->GetAllGraphs(Graphs);
	for (UEdGraph* Graph : Graphs)
	{
		if (Graph && Graph->GetName() == FunctionName)
		{
			FunctionGraph = Graph;
			break;
		}
	}

	if (!FunctionGraph)
	{
		UE_LOG(LogTemp, Error, TEXT("AddFunctionParameter: Function '%s' not found in %s"), *FunctionName, *BlueprintPath);
		return false;
	}

	// Parse the type string
	FEdGraphPinType PinType;
	FString ErrorMessage;
	if (!FBlueprintTypeParser::ParseTypeString(ParameterType, PinType, bIsArray, ContainerType, ErrorMessage))
	{
		UE_LOG(LogTemp, Error, TEXT("AddFunctionParameter: Failed to parse type '%s': %s"), *ParameterType, *ErrorMessage);
		return false;
	}

	// Set reference flag
	if (bIsReference)
	{
		PinType.bIsReference = true;
	}

	// Edited nodes: the entry node for inputs; for outputs every result node, since each return node carries its own copy
	// of the signature (the editor's OnAddNewOutputClicked adds the pin to all of them).
	TArray<UK2Node_EditablePinBase*> TargetNodes;
	if (bIsOutput)
	{
		TArray<UK2Node_FunctionResult*> ResultNodes;
		FunctionGraph->GetNodesOfClass(ResultNodes);

		if (ResultNodes.Num() == 0)
		{
			// PostPlacedNewNode can already allocate pins while syncing the entry.
			// The canonical creator allocates only when that hook left no pins.
			FGraphNodeCreator<UK2Node_FunctionResult> Creator(*FunctionGraph);
			UK2Node_FunctionResult* ResultNode = Creator.CreateNode(false);
			Creator.Finalize();
			ResultNodes.Add(ResultNode);
		}

		for (UK2Node_FunctionResult* ResultNode : ResultNodes)
		{
			if (ResultNode)
			{
				TargetNodes.Add(ResultNode);
			}
		}
	}
	else
	{
		TArray<UK2Node_FunctionEntry*> EntryNodes;
		FunctionGraph->GetNodesOfClass(EntryNodes);

		if (EntryNodes.Num() > 0 && EntryNodes[0])
		{
			TargetNodes.Add(EntryNodes[0]);
		}
		else
		{
			UE_LOG(LogTemp, Error, TEXT("AddFunctionParameter: No entry node found in function '%s'"), *FunctionName);
			return false;
		}
	}

	// One name for all result nodes, or their signatures would diverge when the requested name is taken.
	const FName PinName = TargetNodes.Num() > 0 ? TargetNodes[0]->CreateUniquePinName(FName(*ParameterName)) : FName(*ParameterName);
	for (UK2Node_EditablePinBase* Node : TargetNodes)
	{
		Node->Modify();
		if (!Node->CreateUserDefinedPin(PinName, PinType, bIsOutput ? EGPD_Input : EGPD_Output, false))
		{
			UE_LOG(LogTemp, Error, TEXT("AddFunctionParameter: Could not create pin '%s' in function '%s'"), *PinName.ToString(), *FunctionName);
			return false;
		}

		if (!DefaultValue.IsEmpty())
		{
			for (const TSharedPtr<FUserPinInfo>& PinInfo : Node->UserDefinedPins)
			{
				if (PinInfo.IsValid() && PinInfo->PinName == PinName)
				{
					Node->ModifyUserDefinedPinDefaultValue(PinInfo, DefaultValue);
					break;
				}
			}
		}

		ApplyFunctionSignatureChange(Node);
	}

	FBlueprintEditorUtils::MarkBlueprintAsStructurallyModified(Blueprint);
	UE_LOG(LogTemp, Log, TEXT("AddFunctionParameter: Added parameter '%s' (%s) to function '%s'"), *ParameterName, bIsOutput ? TEXT("output") : TEXT("input"), *FunctionName);
	return true;
}

bool UBlueprintService::AddFunctionLocalVariable(
	const FString& BlueprintPath,
	const FString& FunctionName,
	const FString& VariableName,
	const FString& VariableType,
	const FString& DefaultValue,
	bool bIsArray,
	const FString& ContainerType)
{
	UBlueprint* Blueprint = LoadBlueprint(BlueprintPath);
	if (!Blueprint)
	{
		UE_LOG(LogTemp, Error, TEXT("AddFunctionLocalVariable: Failed to load blueprint: %s"), *BlueprintPath);
		return false;
	}

	// Find the function graph
	UEdGraph* FunctionGraph = nullptr;
	TArray<UEdGraph*> Graphs;
	Blueprint->GetAllGraphs(Graphs);
	for (UEdGraph* Graph : Graphs)
	{
		if (Graph && Graph->GetName() == FunctionName)
		{
			FunctionGraph = Graph;
			break;
		}
	}

	if (!FunctionGraph)
	{
		UE_LOG(LogTemp, Error, TEXT("AddFunctionLocalVariable: Function '%s' not found in %s"), *FunctionName, *BlueprintPath);
		return false;
	}

	// Parse the type string
	FEdGraphPinType PinType;
	FString ErrorMessage;
	if (!FBlueprintTypeParser::ParseTypeString(VariableType, PinType, bIsArray, ContainerType, ErrorMessage))
	{
		UE_LOG(LogTemp, Error, TEXT("AddFunctionLocalVariable: Failed to parse type '%s': %s"), *VariableType, *ErrorMessage);
		return false;
	}

	// Find the function entry node
	TArray<UK2Node_FunctionEntry*> EntryNodes;
	FunctionGraph->GetNodesOfClass(EntryNodes);

	if (EntryNodes.Num() == 0 || !EntryNodes[0])
	{
		UE_LOG(LogTemp, Error, TEXT("AddFunctionLocalVariable: No entry node found in function '%s'"), *FunctionName);
		return false;
	}

	UK2Node_FunctionEntry* EntryNode = EntryNodes[0];

	// Create local variable description
	FBPVariableDescription LocalVar;
	LocalVar.VarName = FName(*VariableName);
	LocalVar.VarGuid = FGuid::NewGuid();
	LocalVar.VarType = PinType;
	// Match FBlueprintEditorUtils::AddLocalVariable: graph locals must be writable by Blueprint nodes.
	LocalVar.PropertyFlags |= CPF_BlueprintVisible;
	LocalVar.FriendlyName = VariableName;
	LocalVar.DefaultValue = DefaultValue;
	LocalVar.Category = FText::FromString(TEXT("Local Variables"));

	// Add to entry node's local variables
	EntryNode->LocalVariables.Add(LocalVar);

	FBlueprintEditorUtils::MarkBlueprintAsStructurallyModified(Blueprint);
	UE_LOG(LogTemp, Log, TEXT("AddFunctionLocalVariable: Added local variable '%s' to function '%s'"), *VariableName, *FunctionName);
	return true;
}

TArray<FBlueprintFunctionParameterInfo> UBlueprintService::GetFunctionParameters(
	const FString& BlueprintPath,
	const FString& FunctionName)
{
	TArray<FBlueprintFunctionParameterInfo> Parameters;

	UBlueprint* Blueprint = LoadBlueprint(BlueprintPath);
	if (!Blueprint)
	{
		return Parameters;
	}

	// Find the function graph
	UEdGraph* FunctionGraph = nullptr;
	TArray<UEdGraph*> Graphs;
	Blueprint->GetAllGraphs(Graphs);
	for (UEdGraph* Graph : Graphs)
	{
		if (Graph && Graph->GetName() == FunctionName)
		{
			FunctionGraph = Graph;
			break;
		}
	}

	if (!FunctionGraph)
	{
		return Parameters;
	}

	// Get parameters from entry node
	TArray<UK2Node_FunctionEntry*> EntryNodes;
	FunctionGraph->GetNodesOfClass(EntryNodes);

	if (EntryNodes.Num() > 0 && EntryNodes[0])
	{
		UK2Node_FunctionEntry* EntryNode = EntryNodes[0];
		for (UEdGraphPin* Pin : EntryNode->Pins)
		{
			if (Pin && Pin->Direction == EGPD_Output && Pin->PinName != UEdGraphSchema_K2::PN_Then)
			{
				FBlueprintFunctionParameterInfo ParamInfo;
				ParamInfo.ParameterName = Pin->PinName.ToString();
				ParamInfo.ParameterType = FBlueprintTypeParser::GetFriendlyTypeName(Pin->PinType);
				ParamInfo.bIsOutput = false;
				ParamInfo.bIsReference = Pin->PinType.bIsReference;
				ParamInfo.DefaultValue = Pin->DefaultValue;
				Parameters.Add(ParamInfo);
			}
		}
	}

	// Get output parameters from result node
	TArray<UK2Node_FunctionResult*> ResultNodes;
	FunctionGraph->GetNodesOfClass(ResultNodes);

	if (ResultNodes.Num() > 0 && ResultNodes[0])
	{
		UK2Node_FunctionResult* ResultNode = ResultNodes[0];
		for (UEdGraphPin* Pin : ResultNode->Pins)
		{
			if (Pin && Pin->Direction == EGPD_Input && Pin->PinName != UEdGraphSchema_K2::PN_Execute)
			{
				FBlueprintFunctionParameterInfo ParamInfo;
				ParamInfo.ParameterName = Pin->PinName.ToString();
				ParamInfo.ParameterType = FBlueprintTypeParser::GetFriendlyTypeName(Pin->PinType);
				ParamInfo.bIsOutput = true;
				ParamInfo.bIsReference = Pin->PinType.bIsReference;
				ParamInfo.DefaultValue = Pin->DefaultValue;
				Parameters.Add(ParamInfo);
			}
		}
	}

	return Parameters;
}

bool UBlueprintService::GetFunctionInfo(
	const FString& BlueprintPath,
	const FString& FunctionName,
	FBlueprintFunctionDetailedInfo& OutInfo)
{
	UBlueprint* Blueprint = LoadBlueprint(BlueprintPath);
	if (!Blueprint)
	{
		UE_LOG(LogTemp, Error, TEXT("GetFunctionInfo: Failed to load blueprint: %s"), *BlueprintPath);
		return false;
	}

	// Find the function graph
	UEdGraph* FunctionGraph = nullptr;
	for (UEdGraph* Graph : Blueprint->FunctionGraphs)
	{
		if (Graph && Graph->GetName().Equals(FunctionName, ESearchCase::IgnoreCase))
		{
			FunctionGraph = Graph;
			break;
		}
	}

	if (!FunctionGraph)
	{
		UE_LOG(LogTemp, Warning, TEXT("GetFunctionInfo: Function '%s' not found in %s"), *FunctionName, *BlueprintPath);
		return false;
	}

	OutInfo.FunctionName = FunctionGraph->GetName();
	OutInfo.GraphGuid = FunctionGraph->GraphGuid.ToString();
	OutInfo.NodeCount = FunctionGraph->Nodes.Num();

	// Get entry node for parameters and local variables
	TArray<UK2Node_FunctionEntry*> EntryNodes;
	FunctionGraph->GetNodesOfClass(EntryNodes);

	if (EntryNodes.Num() > 0 && EntryNodes[0])
	{
		UK2Node_FunctionEntry* EntryNode = EntryNodes[0];

		// Check if pure
		OutInfo.bIsPure = EntryNode->HasAnyExtraFlags(FUNC_BlueprintPure);

		// Get input parameters
		for (UEdGraphPin* Pin : EntryNode->Pins)
		{
			if (Pin && Pin->Direction == EGPD_Output && Pin->PinName != UEdGraphSchema_K2::PN_Then)
			{
				FBlueprintFunctionParameterInfo ParamInfo;
				ParamInfo.ParameterName = Pin->PinName.ToString();
				ParamInfo.ParameterType = FBlueprintTypeParser::GetFriendlyTypeName(Pin->PinType);
				ParamInfo.bIsOutput = false;
				ParamInfo.bIsReference = Pin->PinType.bIsReference;
				ParamInfo.DefaultValue = Pin->DefaultValue;
				OutInfo.InputParameters.Add(ParamInfo);
			}
		}

		// Get local variables
		for (const FBPVariableDescription& VarDesc : EntryNode->LocalVariables)
		{
			FBlueprintLocalVariableInfo LocalInfo;
			LocalInfo.VariableName = VarDesc.VarName.ToString();
			LocalInfo.FriendlyName = VarDesc.FriendlyName;
			LocalInfo.VariableType = FBlueprintTypeParser::GetFriendlyTypeName(VarDesc.VarType);
			LocalInfo.DisplayType = UEdGraphSchema_K2::TypeToText(VarDesc.VarType).ToString();
			LocalInfo.DefaultValue = VarDesc.DefaultValue;
			LocalInfo.Category = VarDesc.Category.ToString();
			LocalInfo.Guid = VarDesc.VarGuid.ToString();
			LocalInfo.bIsConst = VarDesc.VarType.bIsConst || ((VarDesc.PropertyFlags & CPF_BlueprintReadOnly) != 0);
			LocalInfo.bIsReference = VarDesc.VarType.bIsReference;
			LocalInfo.bIsArray = (VarDesc.VarType.ContainerType == EPinContainerType::Array);
			LocalInfo.bIsSet = (VarDesc.VarType.ContainerType == EPinContainerType::Set);
			LocalInfo.bIsMap = (VarDesc.VarType.ContainerType == EPinContainerType::Map);
			OutInfo.LocalVariables.Add(LocalInfo);
		}
	}

	// Get output parameters from result node
	TArray<UK2Node_FunctionResult*> ResultNodes;
	FunctionGraph->GetNodesOfClass(ResultNodes);

	if (ResultNodes.Num() > 0 && ResultNodes[0])
	{
		UK2Node_FunctionResult* ResultNode = ResultNodes[0];
		for (UEdGraphPin* Pin : ResultNode->Pins)
		{
			if (Pin && Pin->Direction == EGPD_Input && Pin->PinName != UEdGraphSchema_K2::PN_Execute)
			{
				FBlueprintFunctionParameterInfo ParamInfo;
				ParamInfo.ParameterName = Pin->PinName.ToString();
				ParamInfo.ParameterType = FBlueprintTypeParser::GetFriendlyTypeName(Pin->PinType);
				ParamInfo.bIsOutput = true;
				ParamInfo.bIsReference = Pin->PinType.bIsReference;
				ParamInfo.DefaultValue = Pin->DefaultValue;
				OutInfo.OutputParameters.Add(ParamInfo);
			}
		}
	}

	// Check if this is an override
	if (Blueprint->GeneratedClass)
	{
		UFunction* Function = Blueprint->GeneratedClass->FindFunctionByName(FName(*FunctionName));
		if (Function)
		{
			OutInfo.bIsOverride = (Function->GetSuperFunction() != nullptr);
		}
	}

	UE_LOG(LogTemp, Log, TEXT("GetFunctionInfo: Got info for function '%s' in %s"), *FunctionName, *BlueprintPath);
	return true;
}

bool UBlueprintService::RemoveFunctionParameter(
	const FString& BlueprintPath,
	const FString& FunctionName,
	const FString& ParameterName,
	bool bIsOutput)
{
	UBlueprint* Blueprint = LoadBlueprint(BlueprintPath);
	if (!Blueprint)
	{
		UE_LOG(LogTemp, Error, TEXT("RemoveFunctionParameter: Failed to load blueprint: %s"), *BlueprintPath);
		return false;
	}

	// Find the function graph
	UEdGraph* FunctionGraph = nullptr;
	for (UEdGraph* Graph : Blueprint->FunctionGraphs)
	{
		if (Graph && Graph->GetName().Equals(FunctionName, ESearchCase::IgnoreCase))
		{
			FunctionGraph = Graph;
			break;
		}
	}

	if (!FunctionGraph)
	{
		UE_LOG(LogTemp, Error, TEXT("RemoveFunctionParameter: Function '%s' not found in %s"), *FunctionName, *BlueprintPath);
		return false;
	}

	bool bFound = false;

	// Remove the parameter from the node's UserDefinedPins (the function signature) as well as its live pin.
	// Removing only the pin is undone on the next load, because the pin is rebuilt from UserDefinedPins.
	auto RemoveFromEditableNode = [&ParameterName](UK2Node_EditablePinBase* Node) -> bool
	{
		for (const TSharedPtr<FUserPinInfo>& PinInfo : Node->UserDefinedPins)
		{
			if (PinInfo.IsValid() && PinInfo->PinName.ToString().Equals(ParameterName, ESearchCase::IgnoreCase))
			{
				const FName PinName = PinInfo->PinName;
				Node->Modify();
				if (UEdGraphPin* Pin = Node->FindPin(PinName))
				{
					Pin->BreakAllPinLinks();
				}
				Node->RemoveUserDefinedPinByName(PinName);
				ApplyFunctionSignatureChange(Node);
				return true;
			}
		}
		return false;
	};

	if (!bIsOutput)
	{
		// Remove from entry node (input parameters)
		TArray<UK2Node_FunctionEntry*> EntryNodes;
		FunctionGraph->GetNodesOfClass(EntryNodes);

		if (EntryNodes.Num() > 0 && EntryNodes[0])
		{
			bFound = RemoveFromEditableNode(EntryNodes[0]);
		}
	}
	else
	{
		// Remove from every result node (output parameters): each return node carries its own copy of the signature
		TArray<UK2Node_FunctionResult*> ResultNodes;
		FunctionGraph->GetNodesOfClass(ResultNodes);

		for (UK2Node_FunctionResult* ResultNode : ResultNodes)
		{
			if (ResultNode && RemoveFromEditableNode(ResultNode))
			{
				bFound = true;
			}
		}
	}

	if (!bFound)
	{
		UE_LOG(LogTemp, Warning, TEXT("RemoveFunctionParameter: Parameter '%s' not found in function '%s'"), *ParameterName, *FunctionName);
		return false;
	}

	FBlueprintEditorUtils::MarkBlueprintAsStructurallyModified(Blueprint);
	FKismetEditorUtilities::CompileBlueprint(Blueprint, EBlueprintCompileOptions::SkipSave);

	UE_LOG(LogTemp, Log, TEXT("RemoveFunctionParameter: Removed parameter '%s' from function '%s'"), *ParameterName, *FunctionName);
	return true;
}

bool UBlueprintService::RemoveFunctionLocalVariable(
	const FString& BlueprintPath,
	const FString& FunctionName,
	const FString& VariableName)
{
	UBlueprint* Blueprint = LoadBlueprint(BlueprintPath);
	if (!Blueprint)
	{
		UE_LOG(LogTemp, Error, TEXT("RemoveFunctionLocalVariable: Failed to load blueprint: %s"), *BlueprintPath);
		return false;
	}

	// Find the function graph
	UEdGraph* FunctionGraph = nullptr;
	for (UEdGraph* Graph : Blueprint->FunctionGraphs)
	{
		if (Graph && Graph->GetName().Equals(FunctionName, ESearchCase::IgnoreCase))
		{
			FunctionGraph = Graph;
			break;
		}
	}

	if (!FunctionGraph)
	{
		UE_LOG(LogTemp, Error, TEXT("RemoveFunctionLocalVariable: Function '%s' not found in %s"), *FunctionName, *BlueprintPath);
		return false;
	}

	FName VarFName(*VariableName);

	// Try to find and remove the local variable
	UK2Node_FunctionEntry* EntryNode = nullptr;
	TArray<UK2Node_FunctionEntry*> EntryNodes;
	FunctionGraph->GetNodesOfClass(EntryNodes);

	if (EntryNodes.Num() > 0)
	{
		EntryNode = EntryNodes[0];
	}

	if (!EntryNode)
	{
		UE_LOG(LogTemp, Error, TEXT("RemoveFunctionLocalVariable: No entry node found in function '%s'"), *FunctionName);
		return false;
	}

	// Find the local variable
	bool bFound = false;
	for (int32 Index = 0; Index < EntryNode->LocalVariables.Num(); ++Index)
	{
		if (EntryNode->LocalVariables[Index].VarName == VarFName)
		{
			EntryNode->LocalVariables.RemoveAt(Index);
			bFound = true;
			break;
		}
	}

	if (!bFound)
	{
		UE_LOG(LogTemp, Warning, TEXT("RemoveFunctionLocalVariable: Local variable '%s' not found in function '%s'"), *VariableName, *FunctionName);
		return false;
	}

	// Remove any variable nodes referencing this local
	FBlueprintEditorUtils::RemoveVariableNodes(Blueprint, VarFName, true, FunctionGraph);
	FBlueprintEditorUtils::MarkBlueprintAsStructurallyModified(Blueprint);
	FKismetEditorUtilities::CompileBlueprint(Blueprint, EBlueprintCompileOptions::SkipSave);

	UE_LOG(LogTemp, Log, TEXT("RemoveFunctionLocalVariable: Removed local variable '%s' from function '%s'"), *VariableName, *FunctionName);
	return true;
}

bool UBlueprintService::UpdateFunctionLocalVariable(
	const FString& BlueprintPath,
	const FString& FunctionName,
	const FString& VariableName,
	const FString& NewName,
	const FString& NewType,
	const FString& NewDefaultValue)
{
	UBlueprint* Blueprint = LoadBlueprint(BlueprintPath);
	if (!Blueprint)
	{
		UE_LOG(LogTemp, Error, TEXT("UpdateFunctionLocalVariable: Failed to load blueprint: %s"), *BlueprintPath);
		return false;
	}

	// Find the function graph
	UEdGraph* FunctionGraph = nullptr;
	for (UEdGraph* Graph : Blueprint->FunctionGraphs)
	{
		if (Graph && Graph->GetName().Equals(FunctionName, ESearchCase::IgnoreCase))
		{
			FunctionGraph = Graph;
			break;
		}
	}

	if (!FunctionGraph)
	{
		UE_LOG(LogTemp, Error, TEXT("UpdateFunctionLocalVariable: Function '%s' not found in %s"), *FunctionName, *BlueprintPath);
		return false;
	}

	// Get entry node
	TArray<UK2Node_FunctionEntry*> EntryNodes;
	FunctionGraph->GetNodesOfClass(EntryNodes);

	if (EntryNodes.Num() == 0 || !EntryNodes[0])
	{
		UE_LOG(LogTemp, Error, TEXT("UpdateFunctionLocalVariable: No entry node found in function '%s'"), *FunctionName);
		return false;
	}

	UK2Node_FunctionEntry* EntryNode = EntryNodes[0];

	// Find the local variable
	FBPVariableDescription* VarDesc = nullptr;
	for (FBPVariableDescription& Var : EntryNode->LocalVariables)
	{
		if (Var.VarName.ToString().Equals(VariableName, ESearchCase::IgnoreCase))
		{
			VarDesc = &Var;
			break;
		}
	}

	if (!VarDesc)
	{
		UE_LOG(LogTemp, Warning, TEXT("UpdateFunctionLocalVariable: Local variable '%s' not found in function '%s'"), *VariableName, *FunctionName);
		return false;
	}

	bool bModified = false;

	// Update type if specified
	if (!NewType.IsEmpty())
	{
		FEdGraphPinType NewPinType;
		FString ErrorMessage;
		if (FBlueprintTypeParser::ParseTypeString(NewType, NewPinType, false, TEXT(""), ErrorMessage))
		{
			VarDesc->VarType = NewPinType;
			VarDesc->DefaultValue.Empty(); // Clear default when type changes
			bModified = true;
		}
		else
		{
			UE_LOG(LogTemp, Warning, TEXT("UpdateFunctionLocalVariable: Failed to parse type '%s': %s"), *NewType, *ErrorMessage);
		}
	}

	// Update default value if specified
	if (!NewDefaultValue.IsEmpty())
	{
		VarDesc->DefaultValue = NewDefaultValue;
		bModified = true;
	}

	// Update name if specified
	if (!NewName.IsEmpty() && !NewName.Equals(VariableName, ESearchCase::CaseSensitive))
	{
		VarDesc->VarName = FName(*NewName);
		VarDesc->FriendlyName = FName::NameToDisplayString(NewName, VarDesc->VarType.PinCategory == UEdGraphSchema_K2::PC_Boolean);
		bModified = true;
	}

	if (bModified)
	{
		FBlueprintEditorUtils::MarkBlueprintAsStructurallyModified(Blueprint);
		FKismetEditorUtilities::CompileBlueprint(Blueprint, EBlueprintCompileOptions::SkipSave);
		UE_LOG(LogTemp, Log, TEXT("UpdateFunctionLocalVariable: Updated local variable '%s' in function '%s'"), *VariableName, *FunctionName);
	}

	return true;
}

TArray<FBlueprintLocalVariableInfo> UBlueprintService::ListFunctionLocalVariables(
	const FString& BlueprintPath,
	const FString& FunctionName)
{
	TArray<FBlueprintLocalVariableInfo> LocalVariables;

	UBlueprint* Blueprint = LoadBlueprint(BlueprintPath);
	if (!Blueprint)
	{
		return LocalVariables;
	}

	// Find the function graph
	UEdGraph* FunctionGraph = nullptr;
	for (UEdGraph* Graph : Blueprint->FunctionGraphs)
	{
		if (Graph && Graph->GetName().Equals(FunctionName, ESearchCase::IgnoreCase))
		{
			FunctionGraph = Graph;
			break;
		}
	}

	if (!FunctionGraph)
	{
		return LocalVariables;
	}

	// Get entry node
	TArray<UK2Node_FunctionEntry*> EntryNodes;
	FunctionGraph->GetNodesOfClass(EntryNodes);

	if (EntryNodes.Num() > 0 && EntryNodes[0])
	{
		UK2Node_FunctionEntry* EntryNode = EntryNodes[0];

		for (const FBPVariableDescription& VarDesc : EntryNode->LocalVariables)
		{
			FBlueprintLocalVariableInfo LocalInfo;
			LocalInfo.VariableName = VarDesc.VarName.ToString();
			LocalInfo.FriendlyName = VarDesc.FriendlyName;
			LocalInfo.VariableType = FBlueprintTypeParser::GetFriendlyTypeName(VarDesc.VarType);
			LocalInfo.DisplayType = UEdGraphSchema_K2::TypeToText(VarDesc.VarType).ToString();
			LocalInfo.DefaultValue = VarDesc.DefaultValue;
			LocalInfo.Category = VarDesc.Category.ToString();
			LocalInfo.Guid = VarDesc.VarGuid.ToString();
			LocalInfo.bIsConst = VarDesc.VarType.bIsConst || ((VarDesc.PropertyFlags & CPF_BlueprintReadOnly) != 0);
			LocalInfo.bIsReference = VarDesc.VarType.bIsReference;
			LocalInfo.bIsArray = (VarDesc.VarType.ContainerType == EPinContainerType::Array);
			LocalInfo.bIsSet = (VarDesc.VarType.ContainerType == EPinContainerType::Set);
			LocalInfo.bIsMap = (VarDesc.VarType.ContainerType == EPinContainerType::Map);
			LocalVariables.Add(LocalInfo);
		}
	}

	return LocalVariables;
}

// ============================================================================
// NODE MANAGEMENT (Phase 3)
// ============================================================================

UEdGraph* UBlueprintService::FindGraph(UBlueprint* Blueprint, const FString& GraphName)
{
	if (!Blueprint)
	{
		return nullptr;
	}

	TArray<UEdGraph*> Graphs;
	Blueprint->GetAllGraphs(Graphs);

	// Disambiguator 1: a full graph object path (Graph->GetPathName()) is unique even when
	// several graphs share a short name — list_graphs reports it in FBlueprintGraphInfo.GraphPath.
	for (UEdGraph* Graph : Graphs)
	{
		if (Graph && Graph->GetPathName() == GraphName)
		{
			return Graph;
		}
	}

	// Exact short-name match — the common case. Count duplicates so an ambiguous name warns
	// rather than silently aliasing to whichever graph happens to come first.
	UEdGraph* FirstMatch = nullptr;
	int32 MatchCount = 0;
	for (UEdGraph* Graph : Graphs)
	{
		if (Graph && Graph->GetName() == GraphName)
		{
			if (!FirstMatch)
			{
				FirstMatch = Graph;
			}
			++MatchCount;
		}
	}

	if (FirstMatch)
	{
		if (MatchCount > 1)
		{
			UE_LOG(LogTemp, Warning,
				TEXT("FindGraph: %d graphs are named '%s' in blueprint '%s'; returning the first. ")
				TEXT("Disambiguate by passing the graph object path (see list_graphs' graph_path) or '%s#<index>' (0-based, in GetAllGraphs order)."),
				MatchCount, *GraphName, *Blueprint->GetName(), *GraphName);
		}
		return FirstMatch;
	}

	// Disambiguator 2: "Name#<index>" — 0-based index among same-named graphs in GetAllGraphs
	// order. Only consulted when no graph literally matches GraphName, so a graph genuinely
	// named "Foo#2" is still found by the exact match above.
	int32 HashIdx = INDEX_NONE;
	if (GraphName.FindLastChar(TEXT('#'), HashIdx) && HashIdx > 0)
	{
		const FString BaseName = GraphName.Left(HashIdx);
		const FString IndexStr = GraphName.Mid(HashIdx + 1);
		if (!IndexStr.IsEmpty() && IndexStr.IsNumeric())
		{
			const int32 WantIndex = FCString::Atoi(*IndexStr);
			int32 Seen = 0;
			for (UEdGraph* Graph : Graphs)
			{
				if (Graph && Graph->GetName() == BaseName)
				{
					if (Seen == WantIndex)
					{
						return Graph;
					}
					++Seen;
				}
			}
			UE_LOG(LogTemp, Warning,
				TEXT("FindGraph: index %d is out of range for graph name '%s' (%d match(es)) in blueprint '%s'"),
				WantIndex, *BaseName, Seen, *Blueprint->GetName());
		}
	}

	return nullptr;
}

UEdGraphNode* UBlueprintService::FindNodeById(UEdGraph* Graph, const FString& NodeId)
{
	if (!Graph)
	{
		return nullptr;
	}

	FGuid SearchGuid;
	if (!FGuid::Parse(NodeId, SearchGuid))
	{
		return nullptr;
	}

	for (UEdGraphNode* Node : Graph->Nodes)
	{
		if (Node && Node->NodeGuid == SearchGuid)
		{
			return Node;
		}
	}

	return nullptr;
}

FString UBlueprintService::AddCustomEventNode(
	const FString& BlueprintPath,
	const FString& GraphName,
	const FString& EventName,
	float PosX,
	float PosY)
{
	UBlueprint* Blueprint = LoadBlueprint(BlueprintPath);
	if (!Blueprint)
	{
		UE_LOG(LogTemp, Error, TEXT("AddCustomEventNode: Failed to load blueprint: %s"), *BlueprintPath);
		return FString();
	}

	UEdGraph* Graph = ResolveBlueprintGraph(Blueprint, GraphName);
	if (!Graph)
	{
		UE_LOG(LogTemp, Error, TEXT("AddCustomEventNode: Graph '%s' not found in %s"), *GraphName, *BlueprintPath);
		return FString();
	}

	const FName CustomEventName = EventName.IsEmpty() ? NAME_None : FName(*EventName);
	UBlueprintEventNodeSpawner* EventSpawner = UBlueprintEventNodeSpawner::Create(UK2Node_CustomEvent::StaticClass(), CustomEventName);
	if (!EventSpawner)
	{
		UE_LOG(LogTemp, Error, TEXT("AddCustomEventNode: Failed to create event spawner for '%s'"), *EventName);
		return FString();
	}

	UEdGraphNode* SpawnedNode = EventSpawner->Invoke(Graph, IBlueprintNodeBinder::FBindingSet(), FVector2D(PosX, PosY));
	if (!SpawnedNode)
	{
		UE_LOG(LogTemp, Error, TEXT("AddCustomEventNode: Failed to spawn custom event '%s'"), *EventName);
		return FString();
	}

	FBlueprintEditorUtils::MarkBlueprintAsModified(Blueprint);
	UE_LOG(LogTemp, Log, TEXT("AddCustomEventNode: Added custom event '%s' in %s"), *EventName, *GraphName);

	return SpawnedNode->NodeGuid.ToString();
}

FString UBlueprintService::CreateComponentBoundEvent(
	const FString& BlueprintPath,
	const FString& GraphName,
	const FString& ComponentName,
	const FString& DelegateName,
	float PosX,
	float PosY)
{
	UBlueprint* Blueprint = LoadBlueprint(BlueprintPath);
	if (!Blueprint)
	{
		UE_LOG(LogTemp, Error, TEXT("CreateComponentBoundEvent: Failed to load blueprint: %s"), *BlueprintPath);
		return FString();
	}

	UEdGraph* Graph = ResolveBlueprintGraph(Blueprint, GraphName);
	if (!Graph)
	{
		UE_LOG(LogTemp, Error, TEXT("CreateComponentBoundEvent: Graph '%s' not found in %s"), *GraphName, *BlueprintPath);
		return FString();
	}
	if (!Blueprint->UbergraphPages.Contains(Graph))
	{
		UE_LOG(LogTemp, Error, TEXT("CreateComponentBoundEvent: Graph '%s' is not an event graph — bound events only live in ubergraphs"), *GraphName);
		return FString();
	}

	// The component variable is a property on the (skeleton) generated class.
	UClass* OwnerClass = Blueprint->SkeletonGeneratedClass ? Blueprint->SkeletonGeneratedClass : Blueprint->GeneratedClass;
	if (!OwnerClass)
	{
		UE_LOG(LogTemp, Error, TEXT("CreateComponentBoundEvent: %s has no generated class — compile the blueprint first"), *BlueprintPath);
		return FString();
	}

	FObjectProperty* ComponentProperty = FindFProperty<FObjectProperty>(OwnerClass, *ComponentName);
	if (!ComponentProperty)
	{
		UE_LOG(LogTemp, Error, TEXT("CreateComponentBoundEvent: Component variable '%s' not found on %s (is it marked as a variable?)"), *ComponentName, *OwnerClass->GetName());
		return FString();
	}

	const FMulticastDelegateProperty* DelegateProperty = FindFProperty<FMulticastDelegateProperty>(ComponentProperty->PropertyClass, *DelegateName);
	if (!DelegateProperty)
	{
		UE_LOG(LogTemp, Error, TEXT("CreateComponentBoundEvent: Delegate '%s' not found on component class %s"), *DelegateName, *ComponentProperty->PropertyClass->GetName());
		return FString();
	}

	// Idempotent: a component+delegate pair can only have one bound event in a
	// blueprint — reuse it rather than creating a dead duplicate.
	if (const UK2Node_ComponentBoundEvent* Existing = FKismetEditorUtilities::FindBoundEventForComponent(Blueprint, DelegateProperty->GetFName(), ComponentProperty->GetFName()))
	{
		UE_LOG(LogTemp, Log, TEXT("CreateComponentBoundEvent: Bound event for %s.%s already exists — returning existing node"), *ComponentName, *DelegateName);
		return Existing->NodeGuid.ToString();
	}

	// Same path as the Designer's green "+": spawn the node and atomically
	// initialize the binding params (ComponentPropertyName, DelegatePropertyName,
	// EventReference, and the generated CustomFunctionName the compiler registers
	// the runtime handler under). See FKismetEditorUtilities::CreateNewBoundEventForClass.
	UK2Node_ComponentBoundEvent* NewNode = FEdGraphSchemaAction_K2NewNode::SpawnNode<UK2Node_ComponentBoundEvent>(
		Graph,
		FVector2D(PosX, PosY),
		EK2NewNodeFlags::None,
		[ComponentProperty, DelegateProperty](UK2Node_ComponentBoundEvent* NewInstance)
		{
			NewInstance->InitializeComponentBoundEventParams(ComponentProperty, DelegateProperty);
		});
	if (!NewNode)
	{
		UE_LOG(LogTemp, Error, TEXT("CreateComponentBoundEvent: Failed to spawn bound event node for %s.%s"), *ComponentName, *DelegateName);
		return FString();
	}

	FBlueprintEditorUtils::MarkBlueprintAsStructurallyModified(Blueprint);
	UE_LOG(LogTemp, Log, TEXT("CreateComponentBoundEvent: Created bound event %s.%s in %s"), *ComponentName, *DelegateName, *GraphName);

	return NewNode->NodeGuid.ToString();
}

// Returns true if the editable-pin node already has a user-defined pin with this name.
// (Avoids UK2Node_EditablePinBase::UserDefinedPinExists, which isn't exported from BlueprintGraph.)
static bool VibeUE_HasUserDefinedPin(const UK2Node_EditablePinBase* Node, const FName PinName)
{
	if (!Node)
	{
		return false;
	}
	for (const TSharedPtr<FUserPinInfo>& Info : Node->UserDefinedPins)
	{
		if (Info.IsValid() && Info->PinName == PinName)
		{
			return true;
		}
	}
	return false;
}

UK2Node_CustomEvent* UBlueprintService::ResolveCustomEventNode(
	const FString& BlueprintPath,
	const FString& GraphName,
	const FString& NodeId,
	UBlueprint*& OutBlueprint,
	FString& OutError)
{
	OutBlueprint = LoadBlueprint(BlueprintPath);
	if (!OutBlueprint)
	{
		OutError = FString::Printf(TEXT("Failed to load blueprint: %s"), *BlueprintPath);
		return nullptr;
	}

	UEdGraph* Graph = ResolveBlueprintGraph(OutBlueprint, GraphName);
	if (!Graph)
	{
		OutError = FString::Printf(TEXT("Graph '%s' not found in %s"), *GraphName, *BlueprintPath);
		return nullptr;
	}

	UEdGraphNode* Node = FindNodeById(Graph, NodeId);
	if (!Node)
	{
		OutError = FString::Printf(TEXT("Node '%s' not found in graph '%s'"), *NodeId, *GraphName);
		return nullptr;
	}

	UK2Node_CustomEvent* CustomEvent = Cast<UK2Node_CustomEvent>(Node);
	if (!CustomEvent)
	{
		OutError = FString::Printf(TEXT("Node '%s' is a %s, not a Custom Event"), *NodeId, *Node->GetClass()->GetName());
		return nullptr;
	}

	return CustomEvent;
}

bool UBlueprintService::AddCustomEventInput(
	const FString& BlueprintPath,
	const FString& GraphName,
	const FString& NodeId,
	const FString& ParameterName,
	const FString& ParameterType,
	bool bIsArray,
	const FString& ContainerType)
{
	UBlueprint* Blueprint = nullptr;
	FString Error;
	UK2Node_CustomEvent* CustomEvent = ResolveCustomEventNode(BlueprintPath, GraphName, NodeId, Blueprint, Error);
	if (!CustomEvent)
	{
		UE_LOG(LogTemp, Error, TEXT("AddCustomEventInput: %s"), *Error);
		return false;
	}

	if (ParameterName.IsEmpty())
	{
		UE_LOG(LogTemp, Error, TEXT("AddCustomEventInput: ParameterName is empty"));
		return false;
	}

	if (VibeUE_HasUserDefinedPin(CustomEvent, FName(*ParameterName)))
	{
		UE_LOG(LogTemp, Error, TEXT("AddCustomEventInput: Input '%s' already exists on node %s"), *ParameterName, *NodeId);
		return false;
	}

	FEdGraphPinType PinType;
	FString ParseError;
	if (!FBlueprintTypeParser::ParseTypeString(ParameterType, PinType, bIsArray, ContainerType, ParseError))
	{
		UE_LOG(LogTemp, Error, TEXT("AddCustomEventInput: Failed to parse type '%s': %s"), *ParameterType, *ParseError);
		return false;
	}

	CustomEvent->Modify();
	UEdGraphPin* NewPin = CustomEvent->CreateUserDefinedPin(FName(*ParameterName), PinType, EGPD_Output);
	if (!NewPin)
	{
		UE_LOG(LogTemp, Error, TEXT("AddCustomEventInput: CreateUserDefinedPin failed for '%s'"), *ParameterName);
		return false;
	}

	FBlueprintEditorUtils::MarkBlueprintAsStructurallyModified(Blueprint);
	UE_LOG(LogTemp, Log, TEXT("AddCustomEventInput: Added input '%s' (%s) to custom event %s"), *ParameterName, *ParameterType, *NodeId);
	return true;
}

bool UBlueprintService::RemoveCustomEventInput(
	const FString& BlueprintPath,
	const FString& GraphName,
	const FString& NodeId,
	const FString& ParameterName)
{
	UBlueprint* Blueprint = nullptr;
	FString Error;
	UK2Node_CustomEvent* CustomEvent = ResolveCustomEventNode(BlueprintPath, GraphName, NodeId, Blueprint, Error);
	if (!CustomEvent)
	{
		UE_LOG(LogTemp, Error, TEXT("RemoveCustomEventInput: %s"), *Error);
		return false;
	}

	if (!VibeUE_HasUserDefinedPin(CustomEvent, FName(*ParameterName)))
	{
		UE_LOG(LogTemp, Error, TEXT("RemoveCustomEventInput: Input '%s' not found on node %s"), *ParameterName, *NodeId);
		return false;
	}

	CustomEvent->Modify();
	CustomEvent->RemoveUserDefinedPinByName(FName(*ParameterName));

	FBlueprintEditorUtils::MarkBlueprintAsStructurallyModified(Blueprint);
	UE_LOG(LogTemp, Log, TEXT("RemoveCustomEventInput: Removed input '%s' from custom event %s"), *ParameterName, *NodeId);
	return true;
}

bool UBlueprintService::ModifyCustomEventInput(
	const FString& BlueprintPath,
	const FString& GraphName,
	const FString& NodeId,
	const FString& ParameterName,
	const FString& NewName,
	const FString& NewType,
	bool bIsArray,
	const FString& ContainerType)
{
	UBlueprint* Blueprint = nullptr;
	FString Error;
	UK2Node_CustomEvent* CustomEvent = ResolveCustomEventNode(BlueprintPath, GraphName, NodeId, Blueprint, Error);
	if (!CustomEvent)
	{
		UE_LOG(LogTemp, Error, TEXT("ModifyCustomEventInput: %s"), *Error);
		return false;
	}

	const FName OldName(*ParameterName);
	TSharedPtr<FUserPinInfo>* FoundPinInfo = CustomEvent->UserDefinedPins.FindByPredicate(
		[OldName](const TSharedPtr<FUserPinInfo>& Info) { return Info.IsValid() && Info->PinName == OldName; });
	if (!FoundPinInfo)
	{
		UE_LOG(LogTemp, Error, TEXT("ModifyCustomEventInput: Input '%s' not found on node %s"), *ParameterName, *NodeId);
		return false;
	}
	TSharedPtr<FUserPinInfo> PinInfo = *FoundPinInfo;

	const bool bWantsRename = !NewName.IsEmpty() && FName(*NewName) != OldName;
	const bool bWantsRetype = !NewType.IsEmpty();
	if (!bWantsRename && !bWantsRetype)
	{
		UE_LOG(LogTemp, Warning, TEXT("ModifyCustomEventInput: Nothing to change for '%s' (provide NewName and/or NewType)"), *ParameterName);
		return false;
	}

	FEdGraphPinType NewPinType;
	if (bWantsRetype)
	{
		FString ParseError;
		if (!FBlueprintTypeParser::ParseTypeString(NewType, NewPinType, bIsArray, ContainerType, ParseError))
		{
			UE_LOG(LogTemp, Error, TEXT("ModifyCustomEventInput: Failed to parse type '%s': %s"), *NewType, *ParseError);
			return false;
		}
	}

	if (bWantsRename && VibeUE_HasUserDefinedPin(CustomEvent, FName(*NewName)))
	{
		UE_LOG(LogTemp, Error, TEXT("ModifyCustomEventInput: An input named '%s' already exists on node %s"), *NewName, *NodeId);
		return false;
	}

	CustomEvent->Modify();

	// Update the live pin first so ReconstructNode() can carry connections across to the rebuilt pin.
	if (UEdGraphPin* LivePin = CustomEvent->FindPin(OldName, EGPD_Output))
	{
		LivePin->Modify();
		if (bWantsRename)
		{
			LivePin->PinName = FName(*NewName);
		}
		if (bWantsRetype)
		{
			LivePin->PinType = NewPinType;
		}
	}

	if (bWantsRename)
	{
		PinInfo->PinName = FName(*NewName);
	}
	if (bWantsRetype)
	{
		PinInfo->PinType = NewPinType;
	}

	CustomEvent->ReconstructNode();
	FBlueprintEditorUtils::MarkBlueprintAsStructurallyModified(Blueprint);
	UE_LOG(LogTemp, Log, TEXT("ModifyCustomEventInput: Modified input '%s' on custom event %s (rename=%d retype=%d)"),
		*ParameterName, *NodeId, bWantsRename ? 1 : 0, bWantsRetype ? 1 : 0);
	return true;
}

TArray<FBlueprintFunctionParameterInfo> UBlueprintService::GetCustomEventInputs(
	const FString& BlueprintPath,
	const FString& GraphName,
	const FString& NodeId)
{
	TArray<FBlueprintFunctionParameterInfo> Result;

	UBlueprint* Blueprint = nullptr;
	FString Error;
	UK2Node_CustomEvent* CustomEvent = ResolveCustomEventNode(BlueprintPath, GraphName, NodeId, Blueprint, Error);
	if (!CustomEvent)
	{
		UE_LOG(LogTemp, Error, TEXT("GetCustomEventInputs: %s"), *Error);
		return Result;
	}

	for (const TSharedPtr<FUserPinInfo>& PinInfo : CustomEvent->UserDefinedPins)
	{
		if (!PinInfo.IsValid())
		{
			continue;
		}
		FBlueprintFunctionParameterInfo Info;
		Info.ParameterName = PinInfo->PinName.ToString();
		Info.ParameterType = FBlueprintTypeParser::GetFriendlyTypeName(PinInfo->PinType);
		Info.bIsOutput = false;
		Info.bIsReference = PinInfo->PinType.bIsReference;
		Info.DefaultValue = PinInfo->PinDefaultValue;
		Result.Add(Info);
	}

	return Result;
}

// ── Timelines ──

// Resolve a timeline template on a blueprint by variable name.
static UTimelineTemplate* VibeUE_ResolveTimeline(UBlueprint* Blueprint, const FString& TimelineName, FString& OutError)
{
	if (!Blueprint)
	{
		OutError = TEXT("Blueprint is null");
		return nullptr;
	}
	UTimelineTemplate* Template = Blueprint->FindTimelineTemplateByVariableName(FName(*TimelineName));
	if (!Template)
	{
		OutError = FString::Printf(TEXT("Timeline '%s' not found on %s"), *TimelineName, *Blueprint->GetName());
	}
	return Template;
}

// Find a float track on a timeline template by name.
static FTTFloatTrack* VibeUE_FindFloatTrack(UTimelineTemplate* Template, const FString& TrackName)
{
	if (!Template)
	{
		return nullptr;
	}
	const FName Wanted(*TrackName);
	return Template->FloatTracks.FindByPredicate([Wanted](const FTTFloatTrack& Track) { return Track.GetTrackName() == Wanted; });
}

// Find a track of any type on the timeline by name. Returns the base pointer and fills the type + index.
static FTTTrackBase* VibeUE_FindAnyTrack(UTimelineTemplate* Template, const FName Name, FTTTrackBase::ETrackType& OutType, int32& OutIndex)
{
	if (!Template)
	{
		return nullptr;
	}
	for (int32 i = 0; i < Template->FloatTracks.Num(); ++i)
	{
		if (Template->FloatTracks[i].GetTrackName() == Name) { OutType = FTTTrackBase::TT_FloatInterp; OutIndex = i; return &Template->FloatTracks[i]; }
	}
	for (int32 i = 0; i < Template->VectorTracks.Num(); ++i)
	{
		if (Template->VectorTracks[i].GetTrackName() == Name) { OutType = FTTTrackBase::TT_VectorInterp; OutIndex = i; return &Template->VectorTracks[i]; }
	}
	for (int32 i = 0; i < Template->LinearColorTracks.Num(); ++i)
	{
		if (Template->LinearColorTracks[i].GetTrackName() == Name) { OutType = FTTTrackBase::TT_LinearColorInterp; OutIndex = i; return &Template->LinearColorTracks[i]; }
	}
	for (int32 i = 0; i < Template->EventTracks.Num(); ++i)
	{
		if (Template->EventTracks[i].GetTrackName() == Name) { OutType = FTTTrackBase::TT_Event; OutIndex = i; return &Template->EventTracks[i]; }
	}
	return nullptr;
}

// Collect the FRichCurve(s) backing a track (1 for float/event, 3 for vector, 4 for linear color).
static void VibeUE_TrackCurves(FTTTrackBase* Track, FTTTrackBase::ETrackType Type, TArray<FRichCurve*>& OutCurves)
{
	if (!Track)
	{
		return;
	}
	switch (Type)
	{
	case FTTTrackBase::TT_FloatInterp:
		if (UCurveFloat* C = static_cast<FTTFloatTrack*>(Track)->CurveFloat) { OutCurves.Add(&C->FloatCurve); }
		break;
	case FTTTrackBase::TT_VectorInterp:
		if (UCurveVector* C = static_cast<FTTVectorTrack*>(Track)->CurveVector) { for (int32 i = 0; i < 3; ++i) { OutCurves.Add(&C->FloatCurves[i]); } }
		break;
	case FTTTrackBase::TT_LinearColorInterp:
		if (UCurveLinearColor* C = static_cast<FTTLinearColorTrack*>(Track)->CurveLinearColor) { for (int32 i = 0; i < 4; ++i) { OutCurves.Add(&C->FloatCurves[i]); } }
		break;
	case FTTTrackBase::TT_Event:
		if (UCurveFloat* C = static_cast<FTTEventTrack*>(Track)->CurveKeys) { OutCurves.Add(&C->FloatCurve); }
		break;
	}
}

// Return the UObject curve(s) of a track (so callers can Modify() them).
static void VibeUE_TrackCurveObjects(FTTTrackBase* Track, FTTTrackBase::ETrackType Type, TArray<UCurveBase*>& OutCurves)
{
	if (!Track)
	{
		return;
	}
	switch (Type)
	{
	case FTTTrackBase::TT_FloatInterp:
		if (UCurveFloat* C = static_cast<FTTFloatTrack*>(Track)->CurveFloat) { OutCurves.Add(C); }
		break;
	case FTTTrackBase::TT_VectorInterp:
		if (UCurveVector* C = static_cast<FTTVectorTrack*>(Track)->CurveVector) { OutCurves.Add(C); }
		break;
	case FTTTrackBase::TT_LinearColorInterp:
		if (UCurveLinearColor* C = static_cast<FTTLinearColorTrack*>(Track)->CurveLinearColor) { OutCurves.Add(C); }
		break;
	case FTTTrackBase::TT_Event:
		if (UCurveFloat* C = static_cast<FTTEventTrack*>(Track)->CurveKeys) { OutCurves.Add(C); }
		break;
	}
}

static void VibeUE_ParseInterp(const FString& InMode, ERichCurveInterpMode& OutInterp, ERichCurveTangentMode& OutTangent)
{
	OutInterp = RCIM_Cubic;
	OutTangent = RCTM_Auto;
	const FString Mode = InMode.TrimStartAndEnd();
	if (Mode.Equals(TEXT("Linear"), ESearchCase::IgnoreCase)) { OutInterp = RCIM_Linear; }
	else if (Mode.Equals(TEXT("Constant"), ESearchCase::IgnoreCase)) { OutInterp = RCIM_Constant; }
	else if (Mode.Equals(TEXT("CubicUser"), ESearchCase::IgnoreCase)) { OutInterp = RCIM_Cubic; OutTangent = RCTM_User; }
	// "Auto" / "CubicAuto" / anything else → cubic + auto tangents (smooth)
}

static void VibeUE_AddCurveKey(FRichCurve& Curve, float Time, float Value, ERichCurveInterpMode Interp, ERichCurveTangentMode Tangent)
{
	const FKeyHandle KeyHandle = Curve.AddKey(Time, Value, /*bUnwindRotation*/false, FKeyHandle());
	Curve.SetKeyInterpMode(KeyHandle, Interp);
	Curve.SetKeyTangentMode(KeyHandle, Tangent);
	Curve.AutoSetTangents();
}

// Find the display index of a (type,index) track. Returns INDEX_NONE if not present.
static int32 VibeUE_FindDisplayIndex(UTimelineTemplate* Template, FTTTrackBase::ETrackType Type, int32 TrackIndex)
{
	const int32 Num = Template->GetNumDisplayTracks();
	for (int32 i = 0; i < Num; ++i)
	{
		const FTTTrackId Id = Template->GetDisplayTrackId(i);
		if (Id.TrackType == static_cast<int32>(Type) && Id.TrackIndex == TrackIndex)
		{
			return i;
		}
	}
	return INDEX_NONE;
}

FString UBlueprintService::AddTimeline(
	const FString& BlueprintPath,
	const FString& GraphName,
	const FString& TimelineName,
	float Length,
	bool bUseLastKeyFrame,
	bool bAutoPlay,
	bool bLoop,
	float PosX,
	float PosY,
	bool bReplaceExisting)
{
	UBlueprint* Blueprint = LoadBlueprint(BlueprintPath);
	if (!Blueprint)
	{
		UE_LOG(LogTemp, Error, TEXT("AddTimeline: Failed to load blueprint: %s"), *BlueprintPath);
		return FString();
	}

	if (!FBlueprintEditorUtils::DoesSupportTimelines(Blueprint))
	{
		UE_LOG(LogTemp, Error, TEXT("AddTimeline: Blueprint %s does not support timelines"), *BlueprintPath);
		return FString();
	}

	UEdGraph* Graph = ResolveBlueprintGraph(Blueprint, GraphName);
	if (!Graph)
	{
		UE_LOG(LogTemp, Error, TEXT("AddTimeline: Graph '%s' not found in %s"), *GraphName, *BlueprintPath);
		return FString();
	}

	const FName DesiredName = TimelineName.IsEmpty() ? FBlueprintEditorUtils::FindUniqueTimelineName(Blueprint) : FName(*TimelineName);
	if (Blueprint->FindTimelineTemplateByVariableName(DesiredName))
	{
		// A leftover UTimelineTemplate (e.g. its Timeline node was deleted but the template stayed)
		// blocks re-adding the same name. Previously this returned an empty string and logged only
		// to UE_LOG, invisible from Python. Now: replace on request, otherwise return a visible
		// "ERROR:" sentinel that says how to proceed.
		if (bReplaceExisting)
		{
			if (!RemoveTimeline(BlueprintPath, DesiredName.ToString()))
			{
				const FString Sentinel = FString::Printf(TEXT("ERROR: Timeline '%s' already exists on %s and could not be removed for replacement"), *DesiredName.ToString(), *BlueprintPath);
				UE_LOG(LogTemp, Error, TEXT("AddTimeline: %s"), *Sentinel);
				return Sentinel;
			}
			// Re-resolve the graph: RemoveTimeline recompiles, which can invalidate the pointer.
			Graph = ResolveBlueprintGraph(Blueprint, GraphName);
			if (!Graph)
			{
				const FString Sentinel = FString::Printf(TEXT("ERROR: Graph '%s' not found in %s after removing timeline '%s'"), *GraphName, *BlueprintPath, *DesiredName.ToString());
				UE_LOG(LogTemp, Error, TEXT("AddTimeline: %s"), *Sentinel);
				return Sentinel;
			}
		}
		else
		{
			const FString Sentinel = FString::Printf(TEXT("ERROR: Timeline '%s' already exists on %s (a deleted Timeline node can leave its template behind). Call remove_timeline first, or pass replace_existing=true."), *DesiredName.ToString(), *BlueprintPath);
			UE_LOG(LogTemp, Error, TEXT("AddTimeline: %s"), *Sentinel);
			return Sentinel;
		}
	}

	// Create the Timeline node.
	UK2Node_Timeline* TimelineNode = NewObject<UK2Node_Timeline>(Graph);
	Graph->AddNode(TimelineNode, false, false);
	TimelineNode->CreateNewGuid();
	TimelineNode->PostPlacedNewNode();
	TimelineNode->NodePosX = PosX;
	TimelineNode->NodePosY = PosY;
	TimelineNode->TimelineName = DesiredName;
	TimelineNode->bAutoPlay = bAutoPlay;
	TimelineNode->bLoop = bLoop;

	// Create the backing template (links to the node by name).
	UTimelineTemplate* Template = FBlueprintEditorUtils::AddNewTimeline(Blueprint, DesiredName);
	if (!Template)
	{
		FBlueprintEditorUtils::RemoveNode(Blueprint, TimelineNode, /*bDontRecompile*/true);
		UE_LOG(LogTemp, Error, TEXT("AddTimeline: AddNewTimeline failed for '%s'"), *DesiredName.ToString());
		return FString();
	}
	Template->bAutoPlay = bAutoPlay;
	Template->bLoop = bLoop;
	if (bUseLastKeyFrame)
	{
		Template->LengthMode = ETimelineLengthMode::TL_LastKeyFrame;
	}
	else
	{
		Template->LengthMode = ETimelineLengthMode::TL_TimelineLength;
		Template->TimelineLength = Length;
	}

	TimelineNode->AllocateDefaultPins();
	FBlueprintEditorUtils::MarkBlueprintAsStructurallyModified(Blueprint);
	UE_LOG(LogTemp, Log, TEXT("AddTimeline: Added timeline '%s' in %s"), *DesiredName.ToString(), *GraphName);
	return TimelineNode->NodeGuid.ToString();
}

bool UBlueprintService::AddTimelineFloatTrack(
	const FString& BlueprintPath,
	const FString& TimelineName,
	const FString& TrackName)
{
	UBlueprint* Blueprint = LoadBlueprint(BlueprintPath);
	if (!Blueprint)
	{
		UE_LOG(LogTemp, Error, TEXT("AddTimelineFloatTrack: Failed to load blueprint: %s"), *BlueprintPath);
		return false;
	}

	FString Error;
	UTimelineTemplate* Template = VibeUE_ResolveTimeline(Blueprint, TimelineName, Error);
	if (!Template)
	{
		UE_LOG(LogTemp, Error, TEXT("AddTimelineFloatTrack: %s"), *Error);
		return false;
	}

	if (TrackName.IsEmpty())
	{
		UE_LOG(LogTemp, Error, TEXT("AddTimelineFloatTrack: TrackName is empty"));
		return false;
	}
	const FName TrackFName(*TrackName);
	if (!Template->IsNewTrackNameValid(TrackFName))
	{
		UE_LOG(LogTemp, Error, TEXT("AddTimelineFloatTrack: Track name '%s' is not valid/unique on timeline '%s'"), *TrackName, *TimelineName);
		return false;
	}

	UK2Node_Timeline* TimelineNode = FBlueprintEditorUtils::FindNodeForTimeline(Blueprint, Template);
	if (!TimelineNode)
	{
		UE_LOG(LogTemp, Error, TEXT("AddTimelineFloatTrack: No Timeline node found for '%s'"), *TimelineName);
		return false;
	}

	UClass* OwnerClass = Blueprint->GeneratedClass;
	if (!OwnerClass)
	{
		UE_LOG(LogTemp, Error, TEXT("AddTimelineFloatTrack: Blueprint has no GeneratedClass"));
		return false;
	}

	TimelineNode->Modify();
	Template->Modify();

	FTTFloatTrack NewTrack;
	NewTrack.SetTrackName(TrackFName, Template);
	NewTrack.CurveFloat = NewObject<UCurveFloat>(OwnerClass, NAME_None, RF_Public | RF_Transactional);
	const int32 NewIndex = Template->FloatTracks.Add(NewTrack);

	FTTTrackId NewTrackId;
	NewTrackId.TrackType = FTTTrackBase::TT_FloatInterp;
	NewTrackId.TrackIndex = NewIndex;
	Template->AddDisplayTrack(NewTrackId);

	TimelineNode->ReconstructNode();
	FBlueprintEditorUtils::MarkBlueprintAsStructurallyModified(Blueprint);
	UE_LOG(LogTemp, Log, TEXT("AddTimelineFloatTrack: Added float track '%s' to timeline '%s'"), *TrackName, *TimelineName);
	return true;
}

bool UBlueprintService::AddTimelineFloatKey(
	const FString& BlueprintPath,
	const FString& TimelineName,
	const FString& TrackName,
	float Time,
	float Value,
	const FString& InterpMode)
{
	UBlueprint* Blueprint = LoadBlueprint(BlueprintPath);
	if (!Blueprint)
	{
		UE_LOG(LogTemp, Error, TEXT("AddTimelineFloatKey: Failed to load blueprint: %s"), *BlueprintPath);
		return false;
	}

	FString Error;
	UTimelineTemplate* Template = VibeUE_ResolveTimeline(Blueprint, TimelineName, Error);
	if (!Template)
	{
		UE_LOG(LogTemp, Error, TEXT("AddTimelineFloatKey: %s"), *Error);
		return false;
	}

	FTTFloatTrack* Track = VibeUE_FindFloatTrack(Template, TrackName);
	if (!Track || !Track->CurveFloat)
	{
		UE_LOG(LogTemp, Error, TEXT("AddTimelineFloatKey: Float track '%s' not found (or has no curve) on timeline '%s'"), *TrackName, *TimelineName);
		return false;
	}

	ERichCurveInterpMode CurveInterp = RCIM_Cubic;
	ERichCurveTangentMode CurveTangent = RCTM_Auto;
	const FString Mode = InterpMode.TrimStartAndEnd();
	if (Mode.Equals(TEXT("Linear"), ESearchCase::IgnoreCase))
	{
		CurveInterp = RCIM_Linear;
	}
	else if (Mode.Equals(TEXT("Constant"), ESearchCase::IgnoreCase))
	{
		CurveInterp = RCIM_Constant;
	}
	else if (Mode.Equals(TEXT("CubicUser"), ESearchCase::IgnoreCase))
	{
		CurveInterp = RCIM_Cubic;
		CurveTangent = RCTM_User;
	}
	// "Auto" / "CubicAuto" / anything else → cubic + auto tangents (smooth)

	UCurveFloat* Curve = Track->CurveFloat;
	Curve->Modify();
	FRichCurve& RichCurve = Curve->FloatCurve;
	const FKeyHandle KeyHandle = RichCurve.AddKey(Time, Value, /*bUnwindRotation*/false, FKeyHandle());
	RichCurve.SetKeyInterpMode(KeyHandle, CurveInterp);
	RichCurve.SetKeyTangentMode(KeyHandle, CurveTangent);
	RichCurve.AutoSetTangents();

	if (UK2Node_Timeline* TimelineNode = FBlueprintEditorUtils::FindNodeForTimeline(Blueprint, Template))
	{
		// Length may follow the last keyframe — refresh the node so any length-dependent state updates.
		TimelineNode->ReconstructNode();
	}
	FBlueprintEditorUtils::MarkBlueprintAsModified(Blueprint);
	UE_LOG(LogTemp, Log, TEXT("AddTimelineFloatKey: Added key (t=%.4f v=%.4f mode=%s) to '%s.%s'"), Time, Value, *Mode, *TimelineName, *TrackName);
	return true;
}

TArray<FBlueprintTimelineInfo> UBlueprintService::GetTimelines(const FString& BlueprintPath)
{
	TArray<FBlueprintTimelineInfo> Result;
	UBlueprint* Blueprint = LoadBlueprint(BlueprintPath);
	if (!Blueprint)
	{
		UE_LOG(LogTemp, Error, TEXT("GetTimelines: Failed to load blueprint: %s"), *BlueprintPath);
		return Result;
	}

	for (const UTimelineTemplate* Template : Blueprint->Timelines)
	{
		if (!Template)
		{
			continue;
		}
		FBlueprintTimelineInfo Info;
		Info.TimelineName = Template->GetVariableName().ToString();
		Info.TrackCount = Template->FloatTracks.Num() + Template->VectorTracks.Num()
			+ Template->LinearColorTracks.Num() + Template->EventTracks.Num();
		Info.Length = Template->TimelineLength;
		Info.bLoop = Template->bLoop;
		Info.bAutoPlay = Template->bAutoPlay;
		Result.Add(Info);
	}
	return Result;
}

// Validate a new track add. Returns the template + node and the new-track FName, or nullptr on failure.
static UTimelineTemplate* VibeUE_PrepareTrackAdd(const TCHAR* FnName, UBlueprint* Blueprint, const FString& TimelineName, const FString& TrackName,
	FName& OutTrackFName, UK2Node_Timeline*& OutNode)
{
	OutNode = nullptr;
	FString Error;
	UTimelineTemplate* Template = VibeUE_ResolveTimeline(Blueprint, TimelineName, Error);
	if (!Template) { UE_LOG(LogTemp, Error, TEXT("%s: %s"), FnName, *Error); return nullptr; }
	if (TrackName.IsEmpty()) { UE_LOG(LogTemp, Error, TEXT("%s: TrackName is empty"), FnName); return nullptr; }
	OutTrackFName = FName(*TrackName);
	if (!Template->IsNewTrackNameValid(OutTrackFName))
	{
		UE_LOG(LogTemp, Error, TEXT("%s: Track name '%s' is not valid/unique on timeline '%s'"), FnName, *TrackName, *TimelineName);
		return nullptr;
	}
	OutNode = FBlueprintEditorUtils::FindNodeForTimeline(Blueprint, Template);
	if (!OutNode) { UE_LOG(LogTemp, Error, TEXT("%s: No Timeline node found for '%s'"), FnName, *TimelineName); return nullptr; }
	if (!Blueprint->GeneratedClass) { UE_LOG(LogTemp, Error, TEXT("%s: Blueprint has no GeneratedClass"), FnName); return nullptr; }
	return Template;
}

static void VibeUE_FinishTrackAdd(UBlueprint* Blueprint, UTimelineTemplate* Template, UK2Node_Timeline* Node, FTTTrackBase::ETrackType Type, int32 NewIndex)
{
	FTTTrackId NewTrackId;
	NewTrackId.TrackType = static_cast<int32>(Type);
	NewTrackId.TrackIndex = NewIndex;
	Template->AddDisplayTrack(NewTrackId);
	Node->ReconstructNode();
	FBlueprintEditorUtils::MarkBlueprintAsStructurallyModified(Blueprint);
}

bool UBlueprintService::AddTimelineVectorTrack(const FString& BlueprintPath, const FString& TimelineName, const FString& TrackName)
{
	UBlueprint* Blueprint = LoadBlueprint(BlueprintPath);
	if (!Blueprint) { UE_LOG(LogTemp, Error, TEXT("AddTimelineVectorTrack: Failed to load blueprint: %s"), *BlueprintPath); return false; }
	FName TrackFName; UK2Node_Timeline* Node = nullptr;
	UTimelineTemplate* Template = VibeUE_PrepareTrackAdd(TEXT("AddTimelineVectorTrack"), Blueprint, TimelineName, TrackName, TrackFName, Node);
	if (!Template) { return false; }
	Node->Modify(); Template->Modify();
	FTTVectorTrack NewTrack;
	NewTrack.SetTrackName(TrackFName, Template);
	NewTrack.CurveVector = NewObject<UCurveVector>(Blueprint->GeneratedClass, NAME_None, RF_Public | RF_Transactional);
	const int32 NewIndex = Template->VectorTracks.Add(NewTrack);
	VibeUE_FinishTrackAdd(Blueprint, Template, Node, FTTTrackBase::TT_VectorInterp, NewIndex);
	UE_LOG(LogTemp, Log, TEXT("AddTimelineVectorTrack: Added vector track '%s' to timeline '%s'"), *TrackName, *TimelineName);
	return true;
}

bool UBlueprintService::AddTimelineColorTrack(const FString& BlueprintPath, const FString& TimelineName, const FString& TrackName)
{
	UBlueprint* Blueprint = LoadBlueprint(BlueprintPath);
	if (!Blueprint) { UE_LOG(LogTemp, Error, TEXT("AddTimelineColorTrack: Failed to load blueprint: %s"), *BlueprintPath); return false; }
	FName TrackFName; UK2Node_Timeline* Node = nullptr;
	UTimelineTemplate* Template = VibeUE_PrepareTrackAdd(TEXT("AddTimelineColorTrack"), Blueprint, TimelineName, TrackName, TrackFName, Node);
	if (!Template) { return false; }
	Node->Modify(); Template->Modify();
	FTTLinearColorTrack NewTrack;
	NewTrack.SetTrackName(TrackFName, Template);
	NewTrack.CurveLinearColor = NewObject<UCurveLinearColor>(Blueprint->GeneratedClass, NAME_None, RF_Public | RF_Transactional);
	const int32 NewIndex = Template->LinearColorTracks.Add(NewTrack);
	VibeUE_FinishTrackAdd(Blueprint, Template, Node, FTTTrackBase::TT_LinearColorInterp, NewIndex);
	UE_LOG(LogTemp, Log, TEXT("AddTimelineColorTrack: Added color track '%s' to timeline '%s'"), *TrackName, *TimelineName);
	return true;
}

bool UBlueprintService::AddTimelineEventTrack(const FString& BlueprintPath, const FString& TimelineName, const FString& TrackName)
{
	UBlueprint* Blueprint = LoadBlueprint(BlueprintPath);
	if (!Blueprint) { UE_LOG(LogTemp, Error, TEXT("AddTimelineEventTrack: Failed to load blueprint: %s"), *BlueprintPath); return false; }
	FName TrackFName; UK2Node_Timeline* Node = nullptr;
	UTimelineTemplate* Template = VibeUE_PrepareTrackAdd(TEXT("AddTimelineEventTrack"), Blueprint, TimelineName, TrackName, TrackFName, Node);
	if (!Template) { return false; }
	Node->Modify(); Template->Modify();
	FTTEventTrack NewTrack;
	NewTrack.SetTrackName(TrackFName, Template);
	NewTrack.CurveKeys = NewObject<UCurveFloat>(Blueprint->GeneratedClass, NAME_None, RF_Public | RF_Transactional);
	NewTrack.CurveKeys->bIsEventCurve = true;
	const int32 NewIndex = Template->EventTracks.Add(NewTrack);
	VibeUE_FinishTrackAdd(Blueprint, Template, Node, FTTTrackBase::TT_Event, NewIndex);
	UE_LOG(LogTemp, Log, TEXT("AddTimelineEventTrack: Added event track '%s' to timeline '%s'"), *TrackName, *TimelineName);
	return true;
}

bool UBlueprintService::RemoveTimelineTrack(const FString& BlueprintPath, const FString& TimelineName, const FString& TrackName)
{
	UBlueprint* Blueprint = LoadBlueprint(BlueprintPath);
	if (!Blueprint) { UE_LOG(LogTemp, Error, TEXT("RemoveTimelineTrack: Failed to load blueprint: %s"), *BlueprintPath); return false; }
	FString Error;
	UTimelineTemplate* Template = VibeUE_ResolveTimeline(Blueprint, TimelineName, Error);
	if (!Template) { UE_LOG(LogTemp, Error, TEXT("RemoveTimelineTrack: %s"), *Error); return false; }

	FTTTrackBase::ETrackType Type; int32 Index;
	if (!VibeUE_FindAnyTrack(Template, FName(*TrackName), Type, Index))
	{
		UE_LOG(LogTemp, Error, TEXT("RemoveTimelineTrack: Track '%s' not found on timeline '%s'"), *TrackName, *TimelineName);
		return false;
	}
	UK2Node_Timeline* TimelineNode = FBlueprintEditorUtils::FindNodeForTimeline(Blueprint, Template);
	if (!TimelineNode) { UE_LOG(LogTemp, Error, TEXT("RemoveTimelineTrack: No Timeline node for '%s'"), *TimelineName); return false; }

	TimelineNode->Modify();
	Template->Modify();

	const int32 DisplayIdx = VibeUE_FindDisplayIndex(Template, Type, Index);
	if (DisplayIdx != INDEX_NONE)
	{
		Template->RemoveDisplayTrack(DisplayIdx);
	}
	switch (Type)
	{
	case FTTTrackBase::TT_FloatInterp: Template->FloatTracks.RemoveAt(Index); break;
	case FTTTrackBase::TT_VectorInterp: Template->VectorTracks.RemoveAt(Index); break;
	case FTTTrackBase::TT_LinearColorInterp: Template->LinearColorTracks.RemoveAt(Index); break;
	case FTTTrackBase::TT_Event: Template->EventTracks.RemoveAt(Index); break;
	}

	TimelineNode->ReconstructNode();
	FBlueprintEditorUtils::MarkBlueprintAsStructurallyModified(Blueprint);
	UE_LOG(LogTemp, Log, TEXT("RemoveTimelineTrack: Removed track '%s' from timeline '%s'"), *TrackName, *TimelineName);
	return true;
}

bool UBlueprintService::RenameTimelineTrack(const FString& BlueprintPath, const FString& TimelineName, const FString& OldTrackName, const FString& NewTrackName)
{
	UBlueprint* Blueprint = LoadBlueprint(BlueprintPath);
	if (!Blueprint) { UE_LOG(LogTemp, Error, TEXT("RenameTimelineTrack: Failed to load blueprint: %s"), *BlueprintPath); return false; }
	FString Error;
	UTimelineTemplate* Template = VibeUE_ResolveTimeline(Blueprint, TimelineName, Error);
	if (!Template) { UE_LOG(LogTemp, Error, TEXT("RenameTimelineTrack: %s"), *Error); return false; }

	const FName OldName(*OldTrackName);
	const FName NewName(*NewTrackName);
	FTTTrackBase::ETrackType Type; int32 Index;
	FTTTrackBase* Track = VibeUE_FindAnyTrack(Template, OldName, Type, Index);
	if (!Track)
	{
		UE_LOG(LogTemp, Error, TEXT("RenameTimelineTrack: Track '%s' not found on timeline '%s'"), *OldTrackName, *TimelineName);
		return false;
	}
	if (NewTrackName.IsEmpty() || !Template->IsNewTrackNameValid(NewName))
	{
		UE_LOG(LogTemp, Error, TEXT("RenameTimelineTrack: New name '%s' is not valid/unique on timeline '%s'"), *NewTrackName, *TimelineName);
		return false;
	}
	UK2Node_Timeline* TimelineNode = FBlueprintEditorUtils::FindNodeForTimeline(Blueprint, Template);
	if (!TimelineNode) { UE_LOG(LogTemp, Error, TEXT("RenameTimelineTrack: No Timeline node for '%s'"), *TimelineName); return false; }

	TimelineNode->Modify();
	Template->Modify();

	for (UEdGraphPin* Pin : TimelineNode->Pins)
	{
		if (Pin && Pin->PinName == OldName)
		{
			Pin->Modify();
			Pin->PinName = NewName;
			break;
		}
	}
	Track->SetTrackName(NewName, Template);

	FBlueprintEditorUtils::MarkBlueprintAsStructurallyModified(Blueprint);
	UE_LOG(LogTemp, Log, TEXT("RenameTimelineTrack: Renamed '%s' -> '%s' on timeline '%s'"), *OldTrackName, *NewTrackName, *TimelineName);
	return true;
}

bool UBlueprintService::AddTimelineVectorKey(const FString& BlueprintPath, const FString& TimelineName, const FString& TrackName, float Time, float X, float Y, float Z, const FString& InterpMode)
{
	UBlueprint* Blueprint = LoadBlueprint(BlueprintPath);
	if (!Blueprint) { UE_LOG(LogTemp, Error, TEXT("AddTimelineVectorKey: Failed to load blueprint: %s"), *BlueprintPath); return false; }
	FString Error;
	UTimelineTemplate* Template = VibeUE_ResolveTimeline(Blueprint, TimelineName, Error);
	if (!Template) { UE_LOG(LogTemp, Error, TEXT("AddTimelineVectorKey: %s"), *Error); return false; }
	FTTTrackBase::ETrackType Type; int32 Index;
	FTTTrackBase* Track = VibeUE_FindAnyTrack(Template, FName(*TrackName), Type, Index);
	if (!Track || Type != FTTTrackBase::TT_VectorInterp)
	{
		UE_LOG(LogTemp, Error, TEXT("AddTimelineVectorKey: Vector track '%s' not found on timeline '%s'"), *TrackName, *TimelineName);
		return false;
	}
	UCurveVector* Curve = static_cast<FTTVectorTrack*>(Track)->CurveVector;
	if (!Curve) { UE_LOG(LogTemp, Error, TEXT("AddTimelineVectorKey: track '%s' has no curve"), *TrackName); return false; }
	ERichCurveInterpMode I; ERichCurveTangentMode Tn; VibeUE_ParseInterp(InterpMode, I, Tn);
	Curve->Modify();
	const float V[3] = { X, Y, Z };
	for (int32 i = 0; i < 3; ++i) { VibeUE_AddCurveKey(Curve->FloatCurves[i], Time, V[i], I, Tn); }
	FBlueprintEditorUtils::MarkBlueprintAsModified(Blueprint);
	UE_LOG(LogTemp, Log, TEXT("AddTimelineVectorKey: Added key (t=%.4f) to '%s.%s'"), Time, *TimelineName, *TrackName);
	return true;
}

bool UBlueprintService::AddTimelineColorKey(const FString& BlueprintPath, const FString& TimelineName, const FString& TrackName, float Time, float R, float G, float B, float A, const FString& InterpMode)
{
	UBlueprint* Blueprint = LoadBlueprint(BlueprintPath);
	if (!Blueprint) { UE_LOG(LogTemp, Error, TEXT("AddTimelineColorKey: Failed to load blueprint: %s"), *BlueprintPath); return false; }
	FString Error;
	UTimelineTemplate* Template = VibeUE_ResolveTimeline(Blueprint, TimelineName, Error);
	if (!Template) { UE_LOG(LogTemp, Error, TEXT("AddTimelineColorKey: %s"), *Error); return false; }
	FTTTrackBase::ETrackType Type; int32 Index;
	FTTTrackBase* Track = VibeUE_FindAnyTrack(Template, FName(*TrackName), Type, Index);
	if (!Track || Type != FTTTrackBase::TT_LinearColorInterp)
	{
		UE_LOG(LogTemp, Error, TEXT("AddTimelineColorKey: Color track '%s' not found on timeline '%s'"), *TrackName, *TimelineName);
		return false;
	}
	UCurveLinearColor* Curve = static_cast<FTTLinearColorTrack*>(Track)->CurveLinearColor;
	if (!Curve) { UE_LOG(LogTemp, Error, TEXT("AddTimelineColorKey: track '%s' has no curve"), *TrackName); return false; }
	ERichCurveInterpMode I; ERichCurveTangentMode Tn; VibeUE_ParseInterp(InterpMode, I, Tn);
	Curve->Modify();
	const float V[4] = { R, G, B, A };
	for (int32 i = 0; i < 4; ++i) { VibeUE_AddCurveKey(Curve->FloatCurves[i], Time, V[i], I, Tn); }
	FBlueprintEditorUtils::MarkBlueprintAsModified(Blueprint);
	UE_LOG(LogTemp, Log, TEXT("AddTimelineColorKey: Added key (t=%.4f) to '%s.%s'"), Time, *TimelineName, *TrackName);
	return true;
}

bool UBlueprintService::AddTimelineEventKey(const FString& BlueprintPath, const FString& TimelineName, const FString& TrackName, float Time)
{
	UBlueprint* Blueprint = LoadBlueprint(BlueprintPath);
	if (!Blueprint) { UE_LOG(LogTemp, Error, TEXT("AddTimelineEventKey: Failed to load blueprint: %s"), *BlueprintPath); return false; }
	FString Error;
	UTimelineTemplate* Template = VibeUE_ResolveTimeline(Blueprint, TimelineName, Error);
	if (!Template) { UE_LOG(LogTemp, Error, TEXT("AddTimelineEventKey: %s"), *Error); return false; }
	FTTTrackBase::ETrackType Type; int32 Index;
	FTTTrackBase* Track = VibeUE_FindAnyTrack(Template, FName(*TrackName), Type, Index);
	if (!Track || Type != FTTTrackBase::TT_Event)
	{
		UE_LOG(LogTemp, Error, TEXT("AddTimelineEventKey: Event track '%s' not found on timeline '%s'"), *TrackName, *TimelineName);
		return false;
	}
	UCurveFloat* Curve = static_cast<FTTEventTrack*>(Track)->CurveKeys;
	if (!Curve) { UE_LOG(LogTemp, Error, TEXT("AddTimelineEventKey: track '%s' has no curve"), *TrackName); return false; }
	Curve->Modify();
	// Event keys are constant-interp markers; value is irrelevant.
	VibeUE_AddCurveKey(Curve->FloatCurve, Time, 1.0f, RCIM_Constant, RCTM_Auto);
	FBlueprintEditorUtils::MarkBlueprintAsModified(Blueprint);
	UE_LOG(LogTemp, Log, TEXT("AddTimelineEventKey: Added event key (t=%.4f) to '%s.%s'"), Time, *TimelineName, *TrackName);
	return true;
}

bool UBlueprintService::RemoveTimelineKey(const FString& BlueprintPath, const FString& TimelineName, const FString& TrackName, float Time, float Tolerance)
{
	UBlueprint* Blueprint = LoadBlueprint(BlueprintPath);
	if (!Blueprint) { UE_LOG(LogTemp, Error, TEXT("RemoveTimelineKey: Failed to load blueprint: %s"), *BlueprintPath); return false; }
	FString Error;
	UTimelineTemplate* Template = VibeUE_ResolveTimeline(Blueprint, TimelineName, Error);
	if (!Template) { UE_LOG(LogTemp, Error, TEXT("RemoveTimelineKey: %s"), *Error); return false; }
	FTTTrackBase::ETrackType Type; int32 Index;
	FTTTrackBase* Track = VibeUE_FindAnyTrack(Template, FName(*TrackName), Type, Index);
	if (!Track) { UE_LOG(LogTemp, Error, TEXT("RemoveTimelineKey: Track '%s' not found on timeline '%s'"), *TrackName, *TimelineName); return false; }

	TArray<UCurveBase*> CurveObjs; VibeUE_TrackCurveObjects(Track, Type, CurveObjs);
	TArray<FRichCurve*> Curves; VibeUE_TrackCurves(Track, Type, Curves);
	for (UCurveBase* C : CurveObjs) { C->Modify(); }

	int32 Removed = 0;
	for (FRichCurve* Curve : Curves)
	{
		FKeyHandle KH = Curve->FindKey(Time, Tolerance);
		while (Curve->IsKeyHandleValid(KH))
		{
			Curve->DeleteKey(KH);
			++Removed;
			KH = Curve->FindKey(Time, Tolerance);
		}
	}
	if (Removed == 0)
	{
		UE_LOG(LogTemp, Warning, TEXT("RemoveTimelineKey: No key near t=%.4f on '%s.%s'"), Time, *TimelineName, *TrackName);
		return false;
	}
	FBlueprintEditorUtils::MarkBlueprintAsModified(Blueprint);
	UE_LOG(LogTemp, Log, TEXT("RemoveTimelineKey: Removed %d key(s) near t=%.4f from '%s.%s'"), Removed, Time, *TimelineName, *TrackName);
	return true;
}

bool UBlueprintService::ClearTimelineTrackKeys(const FString& BlueprintPath, const FString& TimelineName, const FString& TrackName)
{
	UBlueprint* Blueprint = LoadBlueprint(BlueprintPath);
	if (!Blueprint) { UE_LOG(LogTemp, Error, TEXT("ClearTimelineTrackKeys: Failed to load blueprint: %s"), *BlueprintPath); return false; }
	FString Error;
	UTimelineTemplate* Template = VibeUE_ResolveTimeline(Blueprint, TimelineName, Error);
	if (!Template) { UE_LOG(LogTemp, Error, TEXT("ClearTimelineTrackKeys: %s"), *Error); return false; }
	FTTTrackBase::ETrackType Type; int32 Index;
	FTTTrackBase* Track = VibeUE_FindAnyTrack(Template, FName(*TrackName), Type, Index);
	if (!Track) { UE_LOG(LogTemp, Error, TEXT("ClearTimelineTrackKeys: Track '%s' not found on timeline '%s'"), *TrackName, *TimelineName); return false; }

	TArray<UCurveBase*> CurveObjs; VibeUE_TrackCurveObjects(Track, Type, CurveObjs);
	TArray<FRichCurve*> Curves; VibeUE_TrackCurves(Track, Type, Curves);
	for (UCurveBase* C : CurveObjs) { C->Modify(); }
	for (FRichCurve* Curve : Curves) { Curve->Reset(); }
	FBlueprintEditorUtils::MarkBlueprintAsModified(Blueprint);
	UE_LOG(LogTemp, Log, TEXT("ClearTimelineTrackKeys: Cleared all keys on '%s.%s'"), *TimelineName, *TrackName);
	return true;
}

bool UBlueprintService::ModifyTimeline(const FString& BlueprintPath, const FString& TimelineName, const FString& NewName,
	float Length, int32 UseLastKeyFrame, int32 AutoPlay, int32 Loop, int32 Replicated, int32 IgnoreTimeDilation)
{
	UBlueprint* Blueprint = LoadBlueprint(BlueprintPath);
	if (!Blueprint) { UE_LOG(LogTemp, Error, TEXT("ModifyTimeline: Failed to load blueprint: %s"), *BlueprintPath); return false; }
	FString Error;
	UTimelineTemplate* Template = VibeUE_ResolveTimeline(Blueprint, TimelineName, Error);
	if (!Template) { UE_LOG(LogTemp, Error, TEXT("ModifyTimeline: %s"), *Error); return false; }
	UK2Node_Timeline* TimelineNode = FBlueprintEditorUtils::FindNodeForTimeline(Blueprint, Template);

	bool bChanged = false;

	if (!NewName.IsEmpty())
	{
		const FName Old = Template->GetVariableName();
		const FName New(*NewName);
		if (Old != New)
		{
			if (!FBlueprintEditorUtils::RenameTimeline(Blueprint, Old, New))
			{
				UE_LOG(LogTemp, Error, TEXT("ModifyTimeline: RenameTimeline '%s' -> '%s' failed"), *Old.ToString(), *NewName);
				return false;
			}
			bChanged = true;
			// Re-resolve under the new name for any further changes.
			Template = Blueprint->FindTimelineTemplateByVariableName(New);
			TimelineNode = Template ? FBlueprintEditorUtils::FindNodeForTimeline(Blueprint, Template) : nullptr;
			if (!Template) { return bChanged; }
		}
	}

	Template->Modify();
	if (TimelineNode) { TimelineNode->Modify(); }

	if (UseLastKeyFrame >= 0)
	{
		Template->LengthMode = (UseLastKeyFrame != 0) ? ETimelineLengthMode::TL_LastKeyFrame : ETimelineLengthMode::TL_TimelineLength;
		bChanged = true;
	}
	if (Length >= 0.0f)
	{
		Template->TimelineLength = Length;
		if (UseLastKeyFrame < 0) { Template->LengthMode = ETimelineLengthMode::TL_TimelineLength; }
		bChanged = true;
	}
	if (AutoPlay >= 0) { Template->bAutoPlay = (AutoPlay != 0); if (TimelineNode) { TimelineNode->bAutoPlay = (AutoPlay != 0); } bChanged = true; }
	if (Loop >= 0) { Template->bLoop = (Loop != 0); if (TimelineNode) { TimelineNode->bLoop = (Loop != 0); } bChanged = true; }
	if (Replicated >= 0) { Template->bReplicated = (Replicated != 0); if (TimelineNode) { TimelineNode->bReplicated = (Replicated != 0); } bChanged = true; }
	if (IgnoreTimeDilation >= 0) { Template->bIgnoreTimeDilation = (IgnoreTimeDilation != 0); if (TimelineNode) { TimelineNode->bIgnoreTimeDilation = (IgnoreTimeDilation != 0); } bChanged = true; }

	if (!bChanged)
	{
		UE_LOG(LogTemp, Warning, TEXT("ModifyTimeline: nothing to change for '%s'"), *TimelineName);
		return false;
	}
	if (TimelineNode) { TimelineNode->ReconstructNode(); }
	FBlueprintEditorUtils::MarkBlueprintAsStructurallyModified(Blueprint);
	UE_LOG(LogTemp, Log, TEXT("ModifyTimeline: updated timeline '%s'"), *TimelineName);
	return true;
}

bool UBlueprintService::RemoveTimeline(const FString& BlueprintPath, const FString& TimelineName)
{
	UBlueprint* Blueprint = LoadBlueprint(BlueprintPath);
	if (!Blueprint) { UE_LOG(LogTemp, Error, TEXT("RemoveTimeline: Failed to load blueprint: %s"), *BlueprintPath); return false; }
	FString Error;
	UTimelineTemplate* Template = VibeUE_ResolveTimeline(Blueprint, TimelineName, Error);
	if (!Template) { UE_LOG(LogTemp, Error, TEXT("RemoveTimeline: %s"), *Error); return false; }

	if (UK2Node_Timeline* TimelineNode = FBlueprintEditorUtils::FindNodeForTimeline(Blueprint, Template))
	{
		FBlueprintEditorUtils::RemoveNode(Blueprint, TimelineNode, /*bDontRecompile*/true);
	}
	FBlueprintEditorUtils::RemoveTimeline(Blueprint, Template, /*bDontRecompile*/false);
	UE_LOG(LogTemp, Log, TEXT("RemoveTimeline: Removed timeline '%s' from %s"), *TimelineName, *BlueprintPath);
	return true;
}

FString UBlueprintService::AddCreateEventNode(
	const FString& BlueprintPath,
	const FString& GraphName,
	const FString& FunctionName,
	float PosX,
	float PosY)
{
	UBlueprint* Blueprint = LoadBlueprint(BlueprintPath);
	if (!Blueprint)
	{
		UE_LOG(LogTemp, Error, TEXT("AddCreateEventNode: Failed to load blueprint: %s"), *BlueprintPath);
		return FString();
	}

	UEdGraph* Graph = ResolveBlueprintGraph(Blueprint, GraphName);
	if (!Graph)
	{
		UE_LOG(LogTemp, Error, TEXT("AddCreateEventNode: Graph '%s' not found in %s"), *GraphName, *BlueprintPath);
		return FString();
	}

	UK2Node_CreateDelegate* CreateDelegateNode = NewObject<UK2Node_CreateDelegate>(Graph);

	Graph->AddNode(CreateDelegateNode, false, false);
	CreateDelegateNode->CreateNewGuid();
	CreateDelegateNode->PostPlacedNewNode();
	CreateDelegateNode->AllocateDefaultPins();

	if (!FunctionName.IsEmpty())
	{
		CreateDelegateNode->SetFunction(FName(*FunctionName));
	}

	CreateDelegateNode->NodePosX = PosX;
	CreateDelegateNode->NodePosY = PosY;

	FBlueprintEditorUtils::MarkBlueprintAsModified(Blueprint);
	UE_LOG(LogTemp, Log, TEXT("AddCreateEventNode: Added create event node for '%s' in %s"), *FunctionName, *GraphName);

	return CreateDelegateNode->NodeGuid.ToString();
}


namespace
{
	// Estimate a node's size for bounding-box math when NodeWidth/NodeHeight haven't been
	// computed yet (Slate widget hasn't run). The defaults are intentionally generous so
	// the comment box doesn't visually clip the wrapped nodes.
	static void EstimateNodeBounds(UEdGraphNode* Node, float& OutMinX, float& OutMinY, float& OutMaxX, float& OutMaxY)
	{
		const float DefaultWidth = 256.0f;
		const float DefaultHeight = 128.0f;

		const float W = (Node && Node->NodeWidth  > 0.0f) ? Node->NodeWidth  : DefaultWidth;
		const float H = (Node && Node->NodeHeight > 0.0f) ? Node->NodeHeight : DefaultHeight;

		OutMinX = Node ? Node->NodePosX : 0.0f;
		OutMinY = Node ? Node->NodePosY : 0.0f;
		OutMaxX = OutMinX + W;
		OutMaxY = OutMinY + H;
	}

	static UEdGraphNode_Comment* SpawnCommentNode(
		UEdGraph* Graph,
		const FString& CommentText,
		float PosX, float PosY,
		float Width, float Height,
		float R, float G, float B, float A)
	{
		if (!Graph)
		{
			return nullptr;
		}

		UEdGraphNode_Comment* CommentNode = NewObject<UEdGraphNode_Comment>(Graph);
		Graph->AddNode(CommentNode, /*bFromUI=*/false, /*bSelectNewNode=*/false);
		CommentNode->CreateNewGuid();
		CommentNode->PostPlacedNewNode();
		CommentNode->AllocateDefaultPins();

		CommentNode->NodePosX  = PosX;
		CommentNode->NodePosY  = PosY;
		CommentNode->NodeWidth  = FMath::Max(64.0f, Width);
		CommentNode->NodeHeight = FMath::Max(64.0f, Height);
		CommentNode->NodeComment = CommentText;
		CommentNode->CommentColor = FLinearColor(R, G, B, A);

		return CommentNode;
	}
}

FString UBlueprintService::AddCommentNode(
	const FString& BlueprintPath,
	const FString& GraphName,
	const FString& CommentText,
	float PosX,
	float PosY,
	float Width,
	float Height,
	float R, float G, float B, float A)
{
	UBlueprint* Blueprint = LoadBlueprint(BlueprintPath);
	if (!Blueprint)
	{
		UE_LOG(LogTemp, Error, TEXT("AddCommentNode: Failed to load blueprint: %s"), *BlueprintPath);
		return FString();
	}

	UEdGraph* Graph = ResolveBlueprintGraph(Blueprint, GraphName);
	if (!Graph)
	{
		UE_LOG(LogTemp, Error, TEXT("AddCommentNode: Graph '%s' not found in %s"), *GraphName, *BlueprintPath);
		return FString();
	}

	const FScopedTransaction Transaction(NSLOCTEXT("VibeUE", "AddCommentNode", "Add Comment Node"));
	Graph->Modify();

	UEdGraphNode_Comment* CommentNode = SpawnCommentNode(Graph, CommentText, PosX, PosY, Width, Height, R, G, B, A);
	if (!CommentNode)
	{
		UE_LOG(LogTemp, Error, TEXT("AddCommentNode: Failed to spawn comment node in graph '%s'"), *GraphName);
		return FString();
	}

	FBlueprintEditorUtils::MarkBlueprintAsModified(Blueprint);
	UE_LOG(LogTemp, Log, TEXT("AddCommentNode: Added comment '%s' in %s at (%.0f, %.0f) size (%.0f x %.0f)"),
		*CommentText, *GraphName, PosX, PosY, Width, Height);

	return CommentNode->NodeGuid.ToString();
}

FString UBlueprintService::AddCommentAroundNodes(
	const FString& BlueprintPath,
	const FString& GraphName,
	const FString& CommentText,
	const TArray<FString>& NodeIds,
	float Padding,
	float R, float G, float B, float A)
{
	UBlueprint* Blueprint = LoadBlueprint(BlueprintPath);
	if (!Blueprint)
	{
		UE_LOG(LogTemp, Error, TEXT("AddCommentAroundNodes: Failed to load blueprint: %s"), *BlueprintPath);
		return FString();
	}

	UEdGraph* Graph = ResolveBlueprintGraph(Blueprint, GraphName);
	if (!Graph)
	{
		UE_LOG(LogTemp, Error, TEXT("AddCommentAroundNodes: Graph '%s' not found in %s"), *GraphName, *BlueprintPath);
		return FString();
	}

	if (NodeIds.Num() == 0)
	{
		UE_LOG(LogTemp, Warning, TEXT("AddCommentAroundNodes: No node IDs provided"));
		return FString();
	}

	// Resolve node IDs to actual nodes, ignoring (and warning about) unknown IDs.
	TArray<UEdGraphNode*> Nodes;
	Nodes.Reserve(NodeIds.Num());
	for (const FString& Id : NodeIds)
	{
		if (UEdGraphNode* Node = FindNodeById(Graph, Id))
		{
			Nodes.Add(Node);
		}
		else
		{
			UE_LOG(LogTemp, Warning, TEXT("AddCommentAroundNodes: Node id '%s' not found in graph '%s' (skipped)"),
				*Id, *GraphName);
		}
	}

	if (Nodes.Num() == 0)
	{
		UE_LOG(LogTemp, Error, TEXT("AddCommentAroundNodes: None of the supplied node IDs were found in graph '%s'"), *GraphName);
		return FString();
	}

	// Compute the bounding box.
	float MinX = TNumericLimits<float>::Max();
	float MinY = TNumericLimits<float>::Max();
	float MaxX = TNumericLimits<float>::Lowest();
	float MaxY = TNumericLimits<float>::Lowest();

	for (UEdGraphNode* Node : Nodes)
	{
		float nMinX, nMinY, nMaxX, nMaxY;
		EstimateNodeBounds(Node, nMinX, nMinY, nMaxX, nMaxY);
		MinX = FMath::Min(MinX, nMinX);
		MinY = FMath::Min(MinY, nMinY);
		MaxX = FMath::Max(MaxX, nMaxX);
		MaxY = FMath::Max(MaxY, nMaxY);
	}

	// Apply padding. The top edge needs a bit of extra room so the comment title bar
	// doesn't overlap the wrapped nodes (~32px is the title bar in the editor).
	const float TitleBar = 32.0f;
	const float CommentX = MinX - Padding;
	const float CommentY = MinY - Padding - TitleBar;
	const float CommentW = (MaxX - MinX) + (Padding * 2.0f);
	const float CommentH = (MaxY - MinY) + (Padding * 2.0f) + TitleBar;

	const FScopedTransaction Transaction(NSLOCTEXT("VibeUE", "AddCommentAroundNodes", "Add Comment Around Nodes"));
	Graph->Modify();

	UEdGraphNode_Comment* CommentNode = SpawnCommentNode(Graph, CommentText, CommentX, CommentY, CommentW, CommentH, R, G, B, A);
	if (!CommentNode)
	{
		UE_LOG(LogTemp, Error, TEXT("AddCommentAroundNodes: Failed to spawn comment node in graph '%s'"), *GraphName);
		return FString();
	}

	FBlueprintEditorUtils::MarkBlueprintAsModified(Blueprint);
	UE_LOG(LogTemp, Log, TEXT("AddCommentAroundNodes: Wrapped %d node(s) in graph '%s' with comment '%s'"),
		Nodes.Num(), *GraphName, *CommentText);

	return CommentNode->NodeGuid.ToString();
}

bool UBlueprintService::ConnectNodes(
	const FString& BlueprintPath,
	const FString& GraphName,
	const FString& SourceNodeId,
	const FString& SourcePinName,
	const FString& TargetNodeId,
	const FString& TargetPinName)
{
	UBlueprint* Blueprint = LoadBlueprint(BlueprintPath);
	if (!Blueprint)
	{
		UE_LOG(LogTemp, Error, TEXT("ConnectNodes: Failed to load blueprint: %s"), *BlueprintPath);
		return false;
	}

	UEdGraph* Graph = FindGraph(Blueprint, GraphName);
	if (!Graph)
	{
		UE_LOG(LogTemp, Error, TEXT("ConnectNodes: Graph '%s' not found in %s"), *GraphName, *BlueprintPath);
		return false;
	}

	// Find source node
	UEdGraphNode* SourceNode = FindNodeById(Graph, SourceNodeId);
	if (!SourceNode)
	{
		UE_LOG(LogTemp, Error, TEXT("ConnectNodes: Source node '%s' not found"), *SourceNodeId);
		return false;
	}

	// Find target node
	UEdGraphNode* TargetNode = FindNodeById(Graph, TargetNodeId);
	if (!TargetNode)
	{
		UE_LOG(LogTemp, Error, TEXT("ConnectNodes: Target node '%s' not found"), *TargetNodeId);
		return false;
	}

	// Ensure pins are allocated — default auto-placed K2Node_Event nodes (BeginPlay, Tick)
	// may have an empty Pins array until AllocateDefaultPins() is called explicitly.
	if (SourceNode->Pins.Num() == 0)
	{
		SourceNode->AllocateDefaultPins();
	}
	if (TargetNode->Pins.Num() == 0)
	{
		TargetNode->AllocateDefaultPins();
	}

	// Normalise Branch node pin name aliases: editor shows True/False, internal names are then/else.
	auto NormalisePinName = [](const FString& Name) -> FString
	{
		if (Name.Equals(TEXT("True"), ESearchCase::IgnoreCase))  return TEXT("then");
		if (Name.Equals(TEXT("False"), ESearchCase::IgnoreCase)) return TEXT("else");
		return Name;
	};
	const FString ResolvedSourcePin = NormalisePinName(SourcePinName);
	const FString ResolvedTargetPin = NormalisePinName(TargetPinName);

	// Find source pin (output)
	UEdGraphPin* SourcePin = nullptr;
	for (UEdGraphPin* Pin : SourceNode->Pins)
	{
		if (Pin && Pin->Direction == EGPD_Output &&
			(Pin->PinName.ToString().Equals(ResolvedSourcePin, ESearchCase::IgnoreCase) ||
			 Pin->PinName == FName(*ResolvedSourcePin)))
		{
			SourcePin = Pin;
			break;
		}
	}

	if (!SourcePin)
	{
		UE_LOG(LogTemp, Error, TEXT("ConnectNodes: Source pin '%s' not found on node '%s'"), *SourcePinName, *SourceNodeId);
		return false;
	}

	// Find target pin (input)
	UEdGraphPin* TargetPin = nullptr;
	for (UEdGraphPin* Pin : TargetNode->Pins)
	{
		if (Pin && Pin->Direction == EGPD_Input &&
			(Pin->PinName.ToString().Equals(ResolvedTargetPin, ESearchCase::IgnoreCase) ||
			 Pin->PinName == FName(*ResolvedTargetPin)))
		{
			TargetPin = Pin;
			break;
		}
	}

	if (!TargetPin)
	{
		UE_LOG(LogTemp, Error, TEXT("ConnectNodes: Target pin '%s' not found on node '%s'"), *TargetPinName, *TargetNodeId);
		return false;
	}

	// Make the connection
	const UEdGraphSchema_K2* Schema = Cast<UEdGraphSchema_K2>(Graph->GetSchema());
	if (Schema)
	{
		bool bConnected = Schema->TryCreateConnection(SourcePin, TargetPin);
		if (bConnected)
		{
			FBlueprintEditorUtils::MarkBlueprintAsModified(Blueprint);
			UE_LOG(LogTemp, Log, TEXT("ConnectNodes: Connected '%s'.'%s' to '%s'.'%s'"),
				*SourceNodeId, *SourcePinName, *TargetNodeId, *TargetPinName);
			return true;
		}
		else
		{
			UE_LOG(LogTemp, Warning, TEXT("ConnectNodes: TryCreateConnection failed for '%s'.'%s' -> '%s'.'%s' (type mismatch or incompatible pins)"),
				*SourceNodeId, *SourcePinName, *TargetNodeId, *TargetPinName);
			return false;
		}
	}

	UE_LOG(LogTemp, Error, TEXT("ConnectNodes: Failed to get schema for graph '%s'"), *GraphName);
	return false;
}

TArray<FBlueprintNodeInfo> UBlueprintService::GetNodesInGraph(
	const FString& BlueprintPath,
	const FString& GraphName,
	int32 MaxNodes,
	const FString& NameFilter,
	bool bIncludePins)
{
	TArray<FBlueprintNodeInfo> NodeInfos;

	UBlueprint* Blueprint = LoadBlueprint(BlueprintPath);
	if (!Blueprint)
	{
		return NodeInfos;
	}

	UEdGraph* Graph = FindGraph(Blueprint, GraphName);
	if (!Graph)
	{
		return NodeInfos;
	}

	for (UEdGraphNode* Node : Graph->Nodes)
	{
		if (!Node)
		{
			continue;
		}

		FBlueprintNodeInfo NodeInfo;
		NodeInfo.NodeId = Node->NodeGuid.ToString();
		NodeInfo.NodeType = Node->GetClass()->GetName();
		NodeInfo.NodeTitle = Node->GetNodeTitle(ENodeTitleType::FullTitle).ToString();
		NodeInfo.PosX = Node->NodePosX;
		NodeInfo.PosY = Node->NodePosY;

		if (!NameFilter.IsEmpty()
			&& !NodeInfo.NodeTitle.Contains(NameFilter)
			&& !NodeInfo.NodeType.Contains(NameFilter)
			&& !NodeInfo.NodeId.Contains(NameFilter))
		{
			continue;
		}

		if (bIncludePins)
		{
			// Get pin names (for quick reference)
			for (UEdGraphPin* Pin : Node->Pins)
			{
				if (Pin)
				{
					NodeInfo.PinNames.Add(Pin->PinName.ToString());

					// Also add detailed pin info
					FBlueprintPinInfo PinInfo;
					PinInfo.PinName = Pin->PinName.ToString();
					PinInfo.PinType = Pin->PinType.PinCategory.ToString();
					PinInfo.bIsInput = (Pin->Direction == EGPD_Input);
					PinInfo.bIsConnected = Pin->LinkedTo.Num() > 0;
					PinInfo.DefaultValue = Pin->GetDefaultAsString();
					PinInfo.DefaultObject = GetPinDefaultObjectPath(Pin);
					NodeInfo.Pins.Add(PinInfo);
				}
			}
		}

		NodeInfos.Add(NodeInfo);

		if (MaxNodes > 0 && NodeInfos.Num() >= MaxNodes)
		{
			break;
		}
	}

	return NodeInfos;
}

bool UBlueprintService::GetGraphSummary(
	const FString& BlueprintPath,
	const FString& GraphName,
	FBlueprintGraphSummary& OutSummary)
{
	UBlueprint* Blueprint = LoadBlueprint(BlueprintPath);
	if (!Blueprint)
	{
		UE_LOG(LogTemp, Warning, TEXT("GetGraphSummary: Failed to load blueprint: %s"), *BlueprintPath);
		return false;
	}

	UEdGraph* Graph = FindGraph(Blueprint, GraphName);
	if (!Graph)
	{
		UE_LOG(LogTemp, Warning, TEXT("GetGraphSummary: Graph '%s' not found in %s"), *GraphName, *BlueprintPath);
		return false;
	}

	OutSummary.GraphName = Graph->GetName();

	OutSummary.GraphKind = TEXT("Ubergraph");
	if (Blueprint->FunctionGraphs.Contains(Graph)) { OutSummary.GraphKind = TEXT("Function"); }
	else if (Blueprint->MacroGraphs.Contains(Graph)) { OutSummary.GraphKind = TEXT("Macro"); }
	else if (Blueprint->DelegateSignatureGraphs.Contains(Graph)) { OutSummary.GraphKind = TEXT("DelegateSignature"); }

	switch (Blueprint->Status)
	{
	case BS_UpToDate:             OutSummary.CompileStatus = TEXT("UpToDate"); break;
	case BS_UpToDateWithWarnings: OutSummary.CompileStatus = TEXT("UpToDateWithWarnings"); break;
	case BS_Dirty:                OutSummary.CompileStatus = TEXT("Dirty"); break;
	case BS_Error:                OutSummary.CompileStatus = TEXT("Error"); break;
	default:                      OutSummary.CompileStatus = TEXT("Unknown"); break;
	}

	OutSummary.NodeCount = 0;
	OutSummary.ConnectionCount = 0;
	TMap<FString, int32> TypeCounts;
	for (UEdGraphNode* Node : Graph->Nodes)
	{
		if (!Node)
		{
			continue;
		}
		OutSummary.NodeCount++;
		TypeCounts.FindOrAdd(Node->GetClass()->GetName())++;

		for (UEdGraphPin* Pin : Node->Pins)
		{
			// Count each link once, from its output side.
			if (Pin && Pin->Direction == EGPD_Output)
			{
				OutSummary.ConnectionCount += Pin->LinkedTo.Num();
			}
		}

		if (Node->IsA<UK2Node_Event>() || Node->IsA<UK2Node_FunctionEntry>())
		{
			OutSummary.EntryPoints.Add(FString::Printf(TEXT("%s|%s"),
				*Node->GetNodeTitle(ENodeTitleType::ListView).ToString(),
				*Node->NodeGuid.ToString()));
		}
	}

	TypeCounts.ValueSort([](int32 A, int32 B) { return A > B; });
	for (const TPair<FString, int32>& Pair : TypeCounts)
	{
		OutSummary.NodeTypeCounts.Add(FString::Printf(TEXT("%s x%d"), *Pair.Key, Pair.Value));
	}

	return true;
}

namespace
{
	// Helper: convert a UEdGraphNode into the FBlueprintNodeInfo struct used by
	// GetNodesInGraph / GetSelectedNodes. Mirrors the body of the GetNodesInGraph
	// loop so both APIs produce identical shapes.
	static FBlueprintNodeInfo MakeBlueprintNodeInfoFromNode(UEdGraphNode* Node)
	{
		FBlueprintNodeInfo NodeInfo;
		if (!Node)
		{
			return NodeInfo;
		}

		NodeInfo.NodeId = Node->NodeGuid.ToString();
		NodeInfo.NodeType = Node->GetClass()->GetName();
		NodeInfo.NodeTitle = Node->GetNodeTitle(ENodeTitleType::FullTitle).ToString();
		NodeInfo.PosX = Node->NodePosX;
		NodeInfo.PosY = Node->NodePosY;

		for (UEdGraphPin* Pin : Node->Pins)
		{
			if (!Pin)
			{
				continue;
			}

			NodeInfo.PinNames.Add(Pin->PinName.ToString());

			FBlueprintPinInfo PinInfo;
			PinInfo.PinName = Pin->PinName.ToString();
			PinInfo.PinType = Pin->PinType.PinCategory.ToString();
			PinInfo.bIsInput = (Pin->Direction == EGPD_Input);
			PinInfo.bIsConnected = Pin->LinkedTo.Num() > 0;
			PinInfo.DefaultValue = Pin->GetDefaultAsString();
			PinInfo.DefaultObject = GetPinDefaultObjectPath(Pin);
			NodeInfo.Pins.Add(PinInfo);
		}

		return NodeInfo;
	}
}

TArray<FBlueprintNodeInfo> UBlueprintService::GetSelectedNodes(const FString& BlueprintPath)
{
	TArray<FBlueprintNodeInfo> NodeInfos;

	UAssetEditorSubsystem* AssetEditorSubsystem = GEditor ? GEditor->GetEditorSubsystem<UAssetEditorSubsystem>() : nullptr;
	if (!AssetEditorSubsystem)
	{
		UE_LOG(LogTemp, Warning, TEXT("GetSelectedNodes: AssetEditorSubsystem not available"));
		return NodeInfos;
	}

	// Helper lambda: gather the selected graph nodes from one Blueprint editor.
	auto CollectFromEditor = [&NodeInfos](FBlueprintEditor* BlueprintEditor) -> bool
	{
		if (!BlueprintEditor)
		{
			return false;
		}

		const FGraphPanelSelectionSet Selection = BlueprintEditor->GetSelectedNodes();
		if (Selection.Num() == 0)
		{
			return false;
		}

		for (UObject* SelectedObject : Selection)
		{
			if (UEdGraphNode* GraphNode = Cast<UEdGraphNode>(SelectedObject))
			{
				NodeInfos.Add(MakeBlueprintNodeInfoFromNode(GraphNode));
			}
		}
		return NodeInfos.Num() > 0;
	};

	if (!BlueprintPath.IsEmpty())
	{
		// Caller specified the Blueprint — only inspect that one editor.
		UBlueprint* Blueprint = LoadBlueprint(BlueprintPath);
		if (!Blueprint)
		{
			UE_LOG(LogTemp, Warning, TEXT("GetSelectedNodes: Failed to load blueprint: %s"), *BlueprintPath);
			return NodeInfos;
		}

		IAssetEditorInstance* EditorInstance = AssetEditorSubsystem->FindEditorForAsset(Blueprint, /*bFocusIfOpen=*/false);
		if (!EditorInstance)
		{
			UE_LOG(LogTemp, Warning, TEXT("GetSelectedNodes: Blueprint '%s' is not open in the editor (selection state only exists for open assets)"), *BlueprintPath);
			return NodeInfos;
		}

		// Blueprint editors all derive from FBlueprintEditor (incl. WidgetBlueprintEditor, AnimBlueprintEditor, etc.).
		// We rely on the editor name guard to avoid an unsafe static_cast on unrelated editor types.
		if (EditorInstance->GetEditorName() != FName(TEXT("BlueprintEditor"))
			&& EditorInstance->GetEditorName() != FName(TEXT("WidgetBlueprintEditor"))
			&& EditorInstance->GetEditorName() != FName(TEXT("AnimationBlueprintEditor")))
		{
			UE_LOG(LogTemp, Warning, TEXT("GetSelectedNodes: Editor for '%s' is not a Blueprint editor (got '%s')"),
				*BlueprintPath, *EditorInstance->GetEditorName().ToString());
			return NodeInfos;
		}

		FBlueprintEditor* BlueprintEditor = static_cast<FBlueprintEditor*>(EditorInstance);
		CollectFromEditor(BlueprintEditor);
		return NodeInfos;
	}

	// No Blueprint specified — scan all open editors and return the first
	// Blueprint editor that has a non-empty graph selection.
	const TArray<UObject*> OpenAssets = AssetEditorSubsystem->GetAllEditedAssets();
	for (UObject* Asset : OpenAssets)
	{
		UBlueprint* Blueprint = Cast<UBlueprint>(Asset);
		if (!Blueprint)
		{
			continue;
		}

		IAssetEditorInstance* EditorInstance = AssetEditorSubsystem->FindEditorForAsset(Blueprint, /*bFocusIfOpen=*/false);
		if (!EditorInstance)
		{
			continue;
		}

		if (EditorInstance->GetEditorName() != FName(TEXT("BlueprintEditor"))
			&& EditorInstance->GetEditorName() != FName(TEXT("WidgetBlueprintEditor"))
			&& EditorInstance->GetEditorName() != FName(TEXT("AnimationBlueprintEditor")))
		{
			continue;
		}

		FBlueprintEditor* BlueprintEditor = static_cast<FBlueprintEditor*>(EditorInstance);
		if (CollectFromEditor(BlueprintEditor))
		{
			UE_LOG(LogTemp, Verbose, TEXT("GetSelectedNodes: Returning selection from blueprint '%s'"),
				*Blueprint->GetPathName());
			return NodeInfos;
		}
	}

	return NodeInfos;
}


FBlueprintFocusContext UBlueprintService::GetFocusedGraphContext()
{
	FBlueprintFocusContext Context;

	UAssetEditorSubsystem* AssetEditorSubsystem = GEditor ? GEditor->GetEditorSubsystem<UAssetEditorSubsystem>() : nullptr;
	if (!AssetEditorSubsystem)
	{
		UE_LOG(LogTemp, Warning, TEXT("GetFocusedGraphContext: AssetEditorSubsystem not available"));
		return Context;
	}

	// Anchor on the globally-active dock tab so we report the editor the user is
	// actually looking at. Epic's FAIAssistantDockContext walks up from the AI
	// assistant's own docked widget; VibeUE is an external MCP agent with no
	// widget of its own, so the active tab is our closest equivalent signal.
	TSharedPtr<FTabManager> ActiveTabManager;
	if (TSharedPtr<SDockTab> ActiveTab = FGlobalTabmanager::Get()->GetActiveTab())
	{
		ActiveTabManager = ActiveTab->GetTabManagerPtr();
	}

	// Resolve and fill the context from one open asset editor. Handles both the
	// Blueprint family (FBlueprintEditor::GetFocusedGraph) and the Material editor
	// (IMaterialEditor + UMaterial::MaterialGraph), mirroring the two branches of
	// Epic's UAIAssistantToolset::GetDockedContext(). The editor-name guards avoid
	// an unsafe static_cast onto unrelated editor types. Returns false if the asset
	// isn't a supported graph editor or has no focused/built graph.
	auto TryFill = [&Context](UObject* Asset, IAssetEditorInstance* EditorInstance) -> bool
	{
		if (!Asset || !EditorInstance)
		{
			return false;
		}

		const FName EditorName = EditorInstance->GetEditorName();

		// --- Blueprint family (Blueprint / Widget / AnimBlueprint editors) ---
		if (UBlueprint* Blueprint = Cast<UBlueprint>(Asset))
		{
			if (EditorName != FName(TEXT("BlueprintEditor"))
				&& EditorName != FName(TEXT("WidgetBlueprintEditor"))
				&& EditorName != FName(TEXT("AnimationBlueprintEditor")))
			{
				return false;
			}

			FBlueprintEditor* BlueprintEditor = static_cast<FBlueprintEditor*>(EditorInstance);
			UEdGraph* FocusedGraph = BlueprintEditor->GetFocusedGraph();
			if (!FocusedGraph)
			{
				return false;
			}

			Context.bFound = true;
			Context.AssetPath = Blueprint->GetPathName();
			Context.AssetName = Blueprint->GetName();
			Context.EditorType = EditorName.ToString();
			Context.GraphName = FocusedGraph->GetName();
			Context.GraphNodeCount = FocusedGraph->Nodes.Num();

			if (Blueprint->UbergraphPages.Contains(FocusedGraph))
			{
				Context.GraphKind = TEXT("Ubergraph");
			}
			else if (Blueprint->FunctionGraphs.Contains(FocusedGraph))
			{
				Context.GraphKind = TEXT("Function");
			}
			else if (Blueprint->MacroGraphs.Contains(FocusedGraph))
			{
				Context.GraphKind = TEXT("Macro");
			}
			else if (Blueprint->DelegateSignatureGraphs.Contains(FocusedGraph))
			{
				Context.GraphKind = TEXT("DelegateSignature");
			}
			else
			{
				// Collapsed/composite sub-graphs aren't in the top-level arrays.
				Context.GraphKind = TEXT("Other");
			}

			for (UObject* SelectedObject : BlueprintEditor->GetSelectedNodes())
			{
				if (UEdGraphNode* GraphNode = Cast<UEdGraphNode>(SelectedObject))
				{
					Context.SelectedNodes.Add(MakeBlueprintNodeInfoFromNode(GraphNode));
				}
			}
			return true;
		}

		// --- Material editor (mirrors Epic's GetDockedContext UMaterial branch) ---
		if (UMaterial* Material = Cast<UMaterial>(Asset))
		{
			if (EditorName != FName(TEXT("MaterialEditor")))
			{
				return false;
			}

			// MaterialGraph is built by the editor and stays null until it exists.
			UMaterialGraph* MaterialGraph = Material->MaterialGraph;
			if (!MaterialGraph)
			{
				return false;
			}

			IMaterialEditor* MaterialEditor = static_cast<IMaterialEditor*>(EditorInstance);

			// The material editor edits a transient preview duplicate, so the live
			// UMaterial's path is "/Engine/Transient.<Name>" — useless for round-trips.
			// Recover the original /Game asset by name from the AssetRegistry so the
			// path feeds MaterialNodeService. Ambiguous (duplicate-named) or unfound
			// cases fall back to the working-copy path; AssetName is always correct.
			FString ResolvedPath = Material->GetPathName();
			if (Material->GetPackage() == GetTransientPackage())
			{
				const FAssetRegistryModule& ARModule =
					FModuleManager::LoadModuleChecked<FAssetRegistryModule>(TEXT("AssetRegistry"));
				FARFilter Filter;
				Filter.ClassPaths.Add(UMaterial::StaticClass()->GetClassPathName());
				Filter.bRecursiveClasses = false;
				TArray<FAssetData> Candidates;
				ARModule.Get().GetAssets(Filter, Candidates);

				const FName MaterialName = Material->GetFName();
				int32 MatchCount = 0;
				FString FirstMatch;
				for (const FAssetData& Candidate : Candidates)
				{
					if (Candidate.AssetName == MaterialName)
					{
						if (MatchCount == 0)
						{
							FirstMatch = Candidate.GetObjectPathString();
						}
						++MatchCount;
					}
				}
				if (MatchCount == 1)
				{
					ResolvedPath = FirstMatch;  // unambiguous original asset
				}
			}

			Context.bFound = true;
			Context.AssetPath = ResolvedPath;
			Context.AssetName = Material->GetName();
			Context.EditorType = EditorName.ToString();
			Context.GraphName = MaterialGraph->GetName();
			Context.GraphKind = TEXT("Material");
			Context.GraphNodeCount = MaterialGraph->Nodes.Num();

			// Material expression nodes are UEdGraphNode subclasses, so the same
			// FBlueprintNodeInfo projection used for K2 nodes applies cleanly.
			for (UObject* SelectedObject : MaterialEditor->GetSelectedNodes())
			{
				if (UEdGraphNode* GraphNode = Cast<UEdGraphNode>(SelectedObject))
				{
					Context.SelectedNodes.Add(MakeBlueprintNodeInfoFromNode(GraphNode));
				}
			}
			return true;
		}

		return false;
	};

	// Single pass over open assets: prefer the editor whose tab manager owns the
	// active tab; otherwise remember the first supported editor as a fallback.
	UObject* FallbackAsset = nullptr;
	IAssetEditorInstance* FallbackEditor = nullptr;

	for (UObject* Asset : AssetEditorSubsystem->GetAllEditedAssets())
	{
		if (!Asset || !(Asset->IsA<UBlueprint>() || Asset->IsA<UMaterial>()))
		{
			continue;
		}

		IAssetEditorInstance* EditorInstance = AssetEditorSubsystem->FindEditorForAsset(Asset, /*bFocusIfOpen=*/false);
		if (!EditorInstance)
		{
			continue;
		}

		if (ActiveTabManager.IsValid() && EditorInstance->GetAssociatedTabManager() == ActiveTabManager)
		{
			// The editor the user is actively focused on — use it directly.
			if (TryFill(Asset, EditorInstance))
			{
				return Context;
			}
		}

		if (!FallbackEditor)
		{
			FallbackAsset = Asset;
			FallbackEditor = EditorInstance;
		}
	}

	// No active-tab match (e.g. focus is on the Content Browser); fall back to the
	// first open supported editor so the agent still gets useful context.
	if (FallbackEditor)
	{
		TryFill(FallbackAsset, FallbackEditor);
	}

	return Context;
}


// ============================================================================
// ADVANCED NODE OPERATIONS (Phase 4)
// ============================================================================

FString UBlueprintService::AddMacroInstanceNode(
	const FString& BlueprintPath,
	const FString& GraphName,
	const FString& MacroPath,
	float PosX,
	float PosY)
{
	UBlueprint* Blueprint = LoadBlueprint(BlueprintPath);
	if (!Blueprint)
	{
		UE_LOG(LogTemp, Error, TEXT("AddMacroInstanceNode: Failed to load blueprint: %s"), *BlueprintPath);
		return FString();
	}

	UEdGraph* Graph = FindGraph(Blueprint, GraphName);
	if (!Graph)
	{
		UE_LOG(LogTemp, Error, TEXT("AddMacroInstanceNode: Graph '%s' not found in %s"), *GraphName, *BlueprintPath);
		return FString();
	}

	// Resolve shorthand names to full asset:graph paths for the Standard Macros library
	static const TMap<FString, FString> StandardMacroShorthands = {
		{TEXT("ForEachLoop"),          TEXT("/Engine/EditorBlueprintResources/StandardMacros.StandardMacros:ForEachLoop")},
		{TEXT("ForEachLoopWithBreak"), TEXT("/Engine/EditorBlueprintResources/StandardMacros.StandardMacros:ForEachLoopWithBreak")},
		{TEXT("ReverseForEachLoop"),   TEXT("/Engine/EditorBlueprintResources/StandardMacros.StandardMacros:ReverseForEachLoop")},
		{TEXT("ForLoop"),              TEXT("/Engine/EditorBlueprintResources/StandardMacros.StandardMacros:ForLoop")},
		{TEXT("ForLoopWithBreak"),     TEXT("/Engine/EditorBlueprintResources/StandardMacros.StandardMacros:ForLoopWithBreak")},
		{TEXT("WhileLoop"),            TEXT("/Engine/EditorBlueprintResources/StandardMacros.StandardMacros:WhileLoop")},
		{TEXT("IsValid"),              TEXT("/Engine/EditorBlueprintResources/StandardMacros.StandardMacros:IsValid")},
		{TEXT("Gate"),                 TEXT("/Engine/EditorBlueprintResources/StandardMacros.StandardMacros:Gate")},
		{TEXT("DoOnce"),               TEXT("/Engine/EditorBlueprintResources/StandardMacros.StandardMacros:DoOnce")},
		{TEXT("DoN"),                  TEXT("/Engine/EditorBlueprintResources/StandardMacros.StandardMacros:Do N")},
		{TEXT("FlipFlop"),             TEXT("/Engine/EditorBlueprintResources/StandardMacros.StandardMacros:FlipFlop")},
	};

	FString FullPath = MacroPath;
	if (const FString* Resolved = StandardMacroShorthands.Find(MacroPath))
	{
		FullPath = *Resolved;
	}

	// Parse "AssetPath.AssetName:MacroGraphName"
	FString AssetPath;
	FString MacroGraphName;
	if (!FullPath.Split(TEXT(":"), &AssetPath, &MacroGraphName))
	{
		UE_LOG(LogTemp, Error, TEXT("AddMacroInstanceNode: MacroPath must be a shorthand or 'AssetPath:GraphName'. Got: %s"), *MacroPath);
		return FString();
	}

	// Load the blueprint that contains the macro graphs
	UBlueprint* MacroBP = Cast<UBlueprint>(StaticLoadObject(UBlueprint::StaticClass(), nullptr, *AssetPath));
	if (!MacroBP)
	{
		UE_LOG(LogTemp, Error, TEXT("AddMacroInstanceNode: Failed to load macro blueprint: %s"), *AssetPath);
		return FString();
	}

	// Find the named macro graph
	UEdGraph* MacroGraph = nullptr;
	for (UEdGraph* Candidate : MacroBP->MacroGraphs)
	{
		if (Candidate && Candidate->GetFName() == FName(*MacroGraphName))
		{
			MacroGraph = Candidate;
			break;
		}
	}

	if (!MacroGraph)
	{
		TArray<FString> Available;
		for (UEdGraph* Candidate : MacroBP->MacroGraphs)
		{
			if (Candidate) Available.Add(Candidate->GetName());
		}
		UE_LOG(LogTemp, Error, TEXT("AddMacroInstanceNode: Macro graph '%s' not found in %s. Available: [%s]"),
			*MacroGraphName, *AssetPath, *FString::Join(Available, TEXT(", ")));
		return FString();
	}

	UK2Node_MacroInstance* MacroNode = NewObject<UK2Node_MacroInstance>(Graph);
	MacroNode->SetMacroGraph(MacroGraph);
	Graph->AddNode(MacroNode, false, false);
	MacroNode->CreateNewGuid();
	MacroNode->PostPlacedNewNode();
	MacroNode->AllocateDefaultPins();
	MacroNode->NodePosX = PosX;
	MacroNode->NodePosY = PosY;
	FBlueprintEditorUtils::MarkBlueprintAsModified(Blueprint);

	UE_LOG(LogTemp, Log, TEXT("AddMacroInstanceNode: Created '%s' node (id: %s) in %s/%s"),
		*MacroGraphName, *MacroNode->NodeGuid.ToString(), *BlueprintPath, *GraphName);

	return MacroNode->NodeGuid.ToString();
}

FString UBlueprintService::AddFunctionCallOnVariable(
	const FString& BlueprintPath,
	const FString& GraphName,
	const FString& VariableName,
	const FString& FunctionName,
	float PosX,
	float PosY)
{
	UBlueprint* Blueprint = LoadBlueprint(BlueprintPath);
	if (!Blueprint)
	{
		UE_LOG(LogTemp, Error, TEXT("AddFunctionCallOnVariable: Failed to load blueprint: %s"), *BlueprintPath);
		return FString();
	}

	UEdGraph* Graph = FindGraph(Blueprint, GraphName);
	if (!Graph)
	{
		UE_LOG(LogTemp, Error, TEXT("AddFunctionCallOnVariable: Graph '%s' not found in %s"), *GraphName, *BlueprintPath);
		return FString();
	}

	if (!Blueprint->GeneratedClass)
	{
		UE_LOG(LogTemp, Error, TEXT("AddFunctionCallOnVariable: Blueprint '%s' has no GeneratedClass — compile it first"), *BlueprintPath);
		return FString();
	}

	// Resolve the variable's owner class via its property on the GeneratedClass.
	// This handles inherited variables and avoids parsing FBPVariableDescription.VarType.
	FProperty* VarProperty = Blueprint->GeneratedClass->FindPropertyByName(FName(*VariableName));
	if (!VarProperty)
	{
		UE_LOG(LogTemp, Error, TEXT("AddFunctionCallOnVariable: Variable '%s' not found on %s"), *VariableName, *BlueprintPath);
		return FString();
	}

	UClass* OwnerClass = nullptr;
	if (FObjectProperty* ObjProp = CastField<FObjectProperty>(VarProperty))
	{
		OwnerClass = ObjProp->PropertyClass;
	}
	else if (FClassProperty* ClassProp = CastField<FClassProperty>(VarProperty))
	{
		OwnerClass = ClassProp->MetaClass;
	}

	if (!OwnerClass)
	{
		UE_LOG(LogTemp, Error, TEXT("AddFunctionCallOnVariable: Variable '%s' is not an object reference — cannot call a function on it"), *VariableName);
		return FString();
	}

	// Find the function on the variable's class (or any parent).
	UFunction* Function = OwnerClass->FindFunctionByName(FName(*FunctionName));
	UEdGraphNode* SpawnedCallNode = nullptr;
	if (!Function)
	{
		if (UBlueprintFunctionNodeSpawner* Spawner = FindBestFunctionSpawner(Blueprint, Graph, OwnerClass, FunctionName))
		{
			SpawnedCallNode = Spawner->Invoke(Graph, IBlueprintNodeBinder::FBindingSet(), FVector2D(PosX, PosY));
			if (!SpawnedCallNode)
			{
				UE_LOG(LogTemp, Error, TEXT("AddFunctionCallOnVariable: Spawner fallback matched '%s' on '%s' but failed to invoke"), *FunctionName, *OwnerClass->GetName());
				return FString();
			}
			if (const UFunction* Resolved = Spawner->GetFunction())
			{
				Function = const_cast<UFunction*>(Resolved);
			}
		}
		else
		{
			UE_LOG(LogTemp, Error, TEXT("AddFunctionCallOnVariable: Function '%s' not found on '%s'"), *FunctionName, *OwnerClass->GetName());
			return FString();
		}
	}

	// Build the function call node (unless the spawner already produced one).
	UK2Node_CallFunction* CallNode = Cast<UK2Node_CallFunction>(SpawnedCallNode);
	if (!CallNode)
	{
		CallNode = NewObject<UK2Node_CallFunction>(Graph);
		CallNode->SetFromFunction(Function);
		Graph->AddNode(CallNode, false, false);
		CallNode->CreateNewGuid();
		CallNode->PostPlacedNewNode();
		CallNode->AllocateDefaultPins();
		CallNode->NodePosX = PosX;
		CallNode->NodePosY = PosY;
	}

	// Build a self getter for the variable (offset to the left of the call node).
	UK2Node_VariableGet* GetterNode = NewObject<UK2Node_VariableGet>(Graph);
	GetterNode->VariableReference.SetSelfMember(FName(*VariableName));
	Graph->AddNode(GetterNode, false, false);
	GetterNode->CreateNewGuid();
	GetterNode->PostPlacedNewNode();
	GetterNode->AllocateDefaultPins();
	GetterNode->NodePosX = PosX - 250.0f;
	GetterNode->NodePosY = PosY + 16.0f;

	// Wire variable output -> function call's self pin.
	UEdGraphPin* VarOutPin = nullptr;
	for (UEdGraphPin* Pin : GetterNode->Pins)
	{
		if (Pin && Pin->Direction == EGPD_Output)
		{
			VarOutPin = Pin;
			break;
		}
	}

	UEdGraphPin* SelfPin = CallNode->FindPin(UEdGraphSchema_K2::PN_Self, EGPD_Input);
	if (!SelfPin)
	{
		// Some K2_* compact nodes use the function's first parameter as the self/target pin
		// under a different display name. Fall back to the first input object pin.
		for (UEdGraphPin* Pin : CallNode->Pins)
		{
			if (Pin && Pin->Direction == EGPD_Input && Pin->PinType.PinCategory == UEdGraphSchema_K2::PC_Object)
			{
				SelfPin = Pin;
				break;
			}
		}
	}

	if (VarOutPin && SelfPin)
	{
		const UEdGraphSchema* Schema = Graph->GetSchema();
		Schema->TryCreateConnection(VarOutPin, SelfPin);
	}
	else
	{
		UE_LOG(LogTemp, Warning, TEXT("AddFunctionCallOnVariable: Created nodes but could not auto-wire self pin for '%s::%s' (var pin: %s, self pin: %s)"),
			*OwnerClass->GetName(), *FunctionName,
			VarOutPin ? TEXT("ok") : TEXT("missing"),
			SelfPin ? TEXT("ok") : TEXT("missing"));
	}

	FBlueprintEditorUtils::MarkBlueprintAsModified(Blueprint);
	UE_LOG(LogTemp, Log, TEXT("AddFunctionCallOnVariable: %s.%s() in %s — call=%s, getter=%s"),
		*VariableName, *FunctionName, *GraphName,
		*CallNode->NodeGuid.ToString(), *GetterNode->NodeGuid.ToString());

	return CallNode->NodeGuid.ToString();
}

TArray<FBlueprintConnectionInfo> UBlueprintService::GetConnections(
	const FString& BlueprintPath,
	const FString& GraphName)
{
	TArray<FBlueprintConnectionInfo> Connections;

	UBlueprint* Blueprint = LoadBlueprint(BlueprintPath);
	if (!Blueprint)
	{
		return Connections;
	}

	UEdGraph* Graph = FindGraph(Blueprint, GraphName);
	if (!Graph)
	{
		return Connections;
	}

	// Track which connections we've already added to avoid duplicates
	TSet<FString> AddedConnections;

	for (UEdGraphNode* Node : Graph->Nodes)
	{
		if (!Node)
		{
			continue;
		}

		for (UEdGraphPin* Pin : Node->Pins)
		{
			if (!Pin || Pin->Direction != EGPD_Output)
			{
				continue;
			}

			for (UEdGraphPin* LinkedPin : Pin->LinkedTo)
			{
				if (!LinkedPin || !LinkedPin->GetOwningNode())
				{
					continue;
				}

				// Create a unique key for this connection to avoid duplicates
				FString ConnectionKey = FString::Printf(TEXT("%s.%s->%s.%s"),
					*Node->NodeGuid.ToString(),
					*Pin->PinName.ToString(),
					*LinkedPin->GetOwningNode()->NodeGuid.ToString(),
					*LinkedPin->PinName.ToString());

				if (AddedConnections.Contains(ConnectionKey))
				{
					continue;
				}
				AddedConnections.Add(ConnectionKey);

				FBlueprintConnectionInfo Connection;
				Connection.SourceNodeId = Node->NodeGuid.ToString();
				Connection.SourceNodeTitle = Node->GetNodeTitle(ENodeTitleType::FullTitle).ToString();
				Connection.SourcePinName = Pin->PinName.ToString();
				Connection.TargetNodeId = LinkedPin->GetOwningNode()->NodeGuid.ToString();
				Connection.TargetNodeTitle = LinkedPin->GetOwningNode()->GetNodeTitle(ENodeTitleType::FullTitle).ToString();
				Connection.TargetPinName = LinkedPin->PinName.ToString();

				Connections.Add(Connection);
			}
		}
	}

	return Connections;
}

TArray<FBlueprintPinInfo> UBlueprintService::GetNodePins(
	const FString& BlueprintPath,
	const FString& GraphName,
	const FString& NodeId)
{
	TArray<FBlueprintPinInfo> PinInfos;

	UBlueprint* Blueprint = LoadBlueprint(BlueprintPath);
	if (!Blueprint)
	{
		return PinInfos;
	}

	UEdGraph* Graph = FindGraph(Blueprint, GraphName);
	if (!Graph)
	{
		return PinInfos;
	}

	UEdGraphNode* Node = FindNodeById(Graph, NodeId);
	if (!Node)
	{
		UE_LOG(LogTemp, Error, TEXT("GetNodePins: Node '%s' not found"), *NodeId);
		return PinInfos;
	}

	// Default auto-placed event nodes may have an empty Pins array — allocate if needed.
	if (Node->Pins.Num() == 0)
	{
		Node->AllocateDefaultPins();
	}

	for (UEdGraphPin* Pin : Node->Pins)
	{
		if (!Pin)
		{
			continue;
		}

		FBlueprintPinInfo PinInfo;
		PinInfo.PinName = Pin->PinName.ToString();
		PinInfo.PinType = Pin->PinType.PinCategory.ToString();
		PinInfo.bIsInput = (Pin->Direction == EGPD_Input);
		PinInfo.bIsConnected = Pin->LinkedTo.Num() > 0;
		PinInfo.DefaultValue = Pin->GetDefaultAsString();
		PinInfo.DefaultObject = GetPinDefaultObjectPath(Pin);

		PinInfos.Add(PinInfo);
	}

	return PinInfos;
}

bool UBlueprintService::DisconnectPin(
	const FString& BlueprintPath,
	const FString& GraphName,
	const FString& NodeId,
	const FString& PinName)
{
	UBlueprint* Blueprint = LoadBlueprint(BlueprintPath);
	if (!Blueprint)
	{
		UE_LOG(LogTemp, Error, TEXT("DisconnectPin: Failed to load blueprint: %s"), *BlueprintPath);
		return false;
	}

	UEdGraph* Graph = FindGraph(Blueprint, GraphName);
	if (!Graph)
	{
		UE_LOG(LogTemp, Error, TEXT("DisconnectPin: Graph '%s' not found"), *GraphName);
		return false;
	}

	UEdGraphNode* Node = FindNodeById(Graph, NodeId);
	if (!Node)
	{
		UE_LOG(LogTemp, Error, TEXT("DisconnectPin: Node '%s' not found"), *NodeId);
		return false;
	}

	// Find the pin
	UEdGraphPin* TargetPin = nullptr;
	for (UEdGraphPin* Pin : Node->Pins)
	{
		if (Pin && Pin->PinName.ToString().Equals(PinName, ESearchCase::IgnoreCase))
		{
			TargetPin = Pin;
			break;
		}
	}

	if (!TargetPin)
	{
		UE_LOG(LogTemp, Error, TEXT("DisconnectPin: Pin '%s' not found on node '%s'"), *PinName, *NodeId);
		return false;
	}

	if (TargetPin->LinkedTo.Num() == 0)
	{
		return true; // Already disconnected
	}

	// Break all connections
	TargetPin->BreakAllPinLinks();
	FBlueprintEditorUtils::MarkBlueprintAsModified(Blueprint);

	UE_LOG(LogTemp, Log, TEXT("DisconnectPin: Disconnected pin '%s' on node '%s'"), *PinName, *NodeId);
	return true;
}

bool UBlueprintService::DeleteNode(
	const FString& BlueprintPath,
	const FString& GraphName,
	const FString& NodeId)
{
	UBlueprint* Blueprint = LoadBlueprint(BlueprintPath);
	if (!Blueprint)
	{
		UE_LOG(LogTemp, Error, TEXT("DeleteNode: Failed to load blueprint: %s"), *BlueprintPath);
		return false;
	}

	UEdGraph* Graph = FindGraph(Blueprint, GraphName);
	if (!Graph)
	{
		UE_LOG(LogTemp, Error, TEXT("DeleteNode: Graph '%s' not found"), *GraphName);
		return false;
	}

	UEdGraphNode* Node = FindNodeById(Graph, NodeId);
	if (!Node)
	{
		UE_LOG(LogTemp, Error, TEXT("DeleteNode: Node '%s' not found"), *NodeId);
		return false;
	}

	// Never delete a function entry node — the graph cannot exist without one.
	if (Node->IsA<UK2Node_FunctionEntry>())
	{
		UE_LOG(LogTemp, Error, TEXT("DeleteNode: Cannot delete a function entry node ('%s')"), *NodeId);
		return false;
	}

	// Result nodes follow the engine's own rule (UK2Node_FunctionResult::CanUserDeleteNode): an
	// editable result can always go, and a fixed-signature one only while another result remains.
	// Refusing every result node left an extra, unreachable "return" node impossible to remove.
	const bool bIsResultNode = Node->IsA<UK2Node_FunctionResult>();
	if (bIsResultNode && !Node->CanUserDeleteNode())
	{
		UE_LOG(LogTemp, Error,
			TEXT("DeleteNode: Cannot delete function result node '%s' — it is the only result node of a fixed-signature function (CanUserDeleteNode is false)"),
			*NodeId);
		return false;
	}

	// The editor lets the user delete the ONLY result node of an editable function, and so does this
	// call — but that removes the function's outputs with it, and every caller wired to them stops
	// compiling. Note it now so the warning below can say so.
	bool bRemovesLastResult = false;
	int32 RemovedOutputCount = 0;
	if (const UK2Node_FunctionResult* ResultNode = Cast<UK2Node_FunctionResult>(Node))
	{
		bRemovesLastResult = true;
		for (const UEdGraphNode* Other : Graph->Nodes)
		{
			if (Other && Other != Node && Other->IsA<UK2Node_FunctionResult>())
			{
				bRemovesLastResult = false;
				break;
			}
		}
		RemovedOutputCount = ResultNode->UserDefinedPins.Num();
	}

	// Break all connections first
	for (UEdGraphPin* Pin : Node->Pins)
	{
		if (Pin)
		{
			Pin->BreakAllPinLinks();
		}
	}

	// Remove the node
	Graph->RemoveNode(Node);
	if (bIsResultNode)
	{
		// A result node carries the function's output pins (UserDefinedPins); removing the last one
		// changes the signature, so callers must be reconstructed. The editor's own delete
		// (FBlueprintEditor::DeleteSelectedNodes) applies the same structural mark for any node whose
		// NodeCausesStructuralBlueprintChange() is true, which every function terminator's is.
		FBlueprintEditorUtils::MarkBlueprintAsStructurallyModified(Blueprint);
	}
	else
	{
		FBlueprintEditorUtils::MarkBlueprintAsModified(Blueprint);
	}

	if (bRemovesLastResult)
	{
		UE_LOG(LogTemp, Warning,
			TEXT("DeleteNode: '%s' was the last result node of function '%s' — the function now has no result node and its %d output(s) are gone; callers that use those outputs will fail to compile until a result node with the outputs is added back"),
			*NodeId, *Graph->GetName(), RemovedOutputCount);
	}

	UE_LOG(LogTemp, Log, TEXT("DeleteNode: Deleted node '%s' from graph '%s'"), *NodeId, *GraphName);
	return true;
}

bool UBlueprintService::SetNodePosition(
	const FString& BlueprintPath,
	const FString& GraphName,
	const FString& NodeId,
	float PosX,
	float PosY)
{
	UBlueprint* Blueprint = LoadBlueprint(BlueprintPath);
	if (!Blueprint)
	{
		UE_LOG(LogTemp, Error, TEXT("SetNodePosition: Failed to load blueprint: %s"), *BlueprintPath);
		return false;
	}

	UEdGraph* Graph = FindGraph(Blueprint, GraphName);
	if (!Graph)
	{
		UE_LOG(LogTemp, Error, TEXT("SetNodePosition: Graph '%s' not found"), *GraphName);
		return false;
	}

	UEdGraphNode* Node = FindNodeById(Graph, NodeId);
	if (!Node)
	{
		UE_LOG(LogTemp, Error, TEXT("SetNodePosition: Node '%s' not found"), *NodeId);
		return false;
	}

	// Set the position
	Node->NodePosX = static_cast<int32>(PosX);
	Node->NodePosY = static_cast<int32>(PosY);
	
	FBlueprintEditorUtils::MarkBlueprintAsModified(Blueprint);

	UE_LOG(LogTemp, Log, TEXT("SetNodePosition: Moved node '%s' to (%d, %d)"), *NodeId, Node->NodePosX, Node->NodePosY);
	return true;
}

bool UBlueprintService::GetProperty(
	const FString& BlueprintPath,
	const FString& PropertyName,
	FString& OutValue)
{
	UBlueprint* Blueprint = LoadBlueprint(BlueprintPath);
	if (!Blueprint)
	{
		UE_LOG(LogTemp, Error, TEXT("GetProperty: Failed to load blueprint: %s"), *BlueprintPath);
		return false;
	}

	UClass* GeneratedClass = Blueprint->GeneratedClass;
	if (!GeneratedClass)
	{
		UE_LOG(LogTemp, Error, TEXT("GetProperty: Blueprint has no generated class"));
		return false;
	}

	UObject* CDO = GeneratedClass->GetDefaultObject();
	if (!CDO)
	{
		UE_LOG(LogTemp, Error, TEXT("GetProperty: Failed to get CDO"));
		return false;
	}

	// Find property
	FProperty* Property = GeneratedClass->FindPropertyByName(*PropertyName);
	if (!Property)
	{
		UE_LOG(LogTemp, Error, TEXT("GetProperty: Property '%s' not found"), *PropertyName);
		return false;
	}

	// Export property value to string
	const void* PropertyValue = Property->ContainerPtrToValuePtr<void>(CDO);
	Property->ExportTextItem_Direct(OutValue, PropertyValue, nullptr, nullptr, PPF_None);

	UE_LOG(LogTemp, Log, TEXT("GetProperty: Got property '%s' = '%s'"), *PropertyName, *OutValue);
	return true;
}

bool UBlueprintService::SetProperty(
	const FString& BlueprintPath,
	const FString& PropertyName,
	const FString& PropertyValue)
{
	UBlueprint* Blueprint = LoadBlueprint(BlueprintPath);
	if (!Blueprint)
	{
		UE_LOG(LogTemp, Error, TEXT("SetProperty: Failed to load blueprint: %s"), *BlueprintPath);
		return false;
	}

	UClass* GeneratedClass = Blueprint->GeneratedClass;
	if (!GeneratedClass)
	{
		UE_LOG(LogTemp, Error, TEXT("SetProperty: Blueprint has no generated class"));
		return false;
	}

	UObject* CDO = GeneratedClass->GetDefaultObject();
	if (!CDO)
	{
		UE_LOG(LogTemp, Error, TEXT("SetProperty: Failed to get CDO"));
		return false;
	}

	// Find property
	FProperty* Property = GeneratedClass->FindPropertyByName(*PropertyName);
	if (!Property)
	{
		UE_LOG(LogTemp, Error, TEXT("SetProperty: Property '%s' not found"), *PropertyName);
		return false;
	}

	// Import property value from string. ImportText returns null on parse failure —
	// report it instead of saving an unchanged asset and claiming success (issue #352).
	void* PropertyAddr = Property->ContainerPtrToValuePtr<void>(CDO);
	FScopedVibePropertyValue OriginalValue(Property);
	Property->CopyCompleteValue(OriginalValue.GetData(), PropertyAddr);

	FScopedVibePropertyValue ParsedValue(Property);
	if (!ParsedValue || !Property->ImportText_Direct(*PropertyValue, ParsedValue.GetData(), CDO, PPF_None))
	{
		UE_LOG(LogTemp, Error, TEXT("SetProperty: Failed to parse '%s' for property '%s' (%s) — value rejected by ImportText"),
			*PropertyValue, *PropertyName, *Property->GetClass()->GetName());
		return false;
	}

	FString ExpectedValue;
	Property->ExportTextItem_Direct(ExpectedValue, ParsedValue.GetData(), nullptr, CDO, PPF_None);
	Property->CopyCompleteValue(PropertyAddr, ParsedValue.GetData());

	bool bHandledGameplayEffectCompatibilityProperty = false;
	if (!TrySetGameplayEffectTagCompatibilityProperty(
		CDO,
		PropertyName,
		PropertyValue,
		bHandledGameplayEffectCompatibilityProperty,
		ExpectedValue))
	{
		Property->CopyCompleteValue(PropertyAddr, OriginalValue.GetData());
		return false;
	}

	FBlueprintEditorUtils::MarkBlueprintAsModified(Blueprint);
	if (!UEditorAssetLibrary::SaveAsset(BlueprintPath, false))
	{
		UE_LOG(LogTemp, Error, TEXT("SetProperty: Failed to save blueprint: %s"), *BlueprintPath);
		return false;
	}

	// A successful parse is not a successful write when PreSave or another engine callback
	// replaces the value. Re-read the persisted CDO and report that case instead of returning a
	// false positive (issue #539).
	UBlueprint* SavedBlueprint = LoadBlueprint(BlueprintPath);
	UClass* SavedClass = SavedBlueprint ? SavedBlueprint->GeneratedClass : nullptr;
	UObject* SavedCDO = SavedClass ? SavedClass->GetDefaultObject() : nullptr;
	FProperty* SavedProperty = SavedClass ? SavedClass->FindPropertyByName(*PropertyName) : nullptr;
	if (!SavedCDO || !SavedProperty)
	{
		UE_LOG(LogTemp, Error, TEXT("SetProperty: Could not verify saved property '%s' on '%s'"),
			*PropertyName, *BlueprintPath);
		return false;
	}

	FString ActualValue;
	const void* SavedPropertyAddr = SavedProperty->ContainerPtrToValuePtr<void>(SavedCDO);
	SavedProperty->ExportTextItem_Direct(ActualValue, SavedPropertyAddr, nullptr, SavedCDO, PPF_None);
	if (ActualValue != ExpectedValue)
	{
		UE_LOG(LogTemp, Error,
			TEXT("SetProperty: Property '%s' was written as '%s' but the asset saved '%s'. An engine callback rewrote the value."),
			*PropertyName, *ExpectedValue, *ActualValue);
		return false;
	}

	UE_LOG(LogTemp, Log, TEXT("SetProperty: Set property '%s' = '%s'%s"),
		*PropertyName,
		*ActualValue,
		bHandledGameplayEffectCompatibilityProperty ? TEXT(" through its GameplayEffect component") : TEXT(""));
	return true;
}

bool UBlueprintService::DiffBlueprints(
	const FString& BlueprintPathA,
	const FString& BlueprintPathB,
	FString& OutDifferences)
{
	UBlueprint* BlueprintA = LoadBlueprint(BlueprintPathA);
	UBlueprint* BlueprintB = LoadBlueprint(BlueprintPathB);

	if (!BlueprintA || !BlueprintB)
	{
		UE_LOG(LogTemp, Error, TEXT("DiffBlueprints: Failed to load one or both blueprints"));
		return false;
	}

	TArray<FString> Differences;

	// Compare parent classes
	FString ParentA = BlueprintA->ParentClass ? BlueprintA->ParentClass->GetName() : TEXT("None");
	FString ParentB = BlueprintB->ParentClass ? BlueprintB->ParentClass->GetName() : TEXT("None");
	if (ParentA != ParentB)
	{
		Differences.Add(FString::Printf(TEXT("Parent Class: '%s' vs '%s'"), *ParentA, *ParentB));
	}

	// Compare variables
	TSet<FName> VarsA, VarsB;
	for (const FBPVariableDescription& Var : BlueprintA->NewVariables)
	{
		VarsA.Add(Var.VarName);
	}
	for (const FBPVariableDescription& Var : BlueprintB->NewVariables)
	{
		VarsB.Add(Var.VarName);
	}

	TSet<FName> OnlyInA = VarsA.Difference(VarsB);
	TSet<FName> OnlyInB = VarsB.Difference(VarsA);

	if (OnlyInA.Num() > 0)
	{
		TArray<FString> VarNames;
		for (FName VarName : OnlyInA)
		{
			VarNames.Add(VarName.ToString());
		}
		Differences.Add(FString::Printf(TEXT("Variables only in A: %s"), *FString::Join(VarNames, TEXT(", "))));
	}

	if (OnlyInB.Num() > 0)
	{
		TArray<FString> VarNames;
		for (FName VarName : OnlyInB)
		{
			VarNames.Add(VarName.ToString());
		}
		Differences.Add(FString::Printf(TEXT("Variables only in B: %s"), *FString::Join(VarNames, TEXT(", "))));
	}

	// Compare components
	TArray<FBlueprintComponentInfo> CompsA = ListComponents(BlueprintPathA);
	TArray<FBlueprintComponentInfo> CompsB = ListComponents(BlueprintPathB);

	if (CompsA.Num() != CompsB.Num())
	{
		Differences.Add(FString::Printf(TEXT("Component count: %d vs %d"), CompsA.Num(), CompsB.Num()));
	}

	// Build output
	if (Differences.Num() == 0)
	{
		OutDifferences = TEXT("Blueprints are identical");
		return true; // Return true even when identical so Python gets the output string
	}

	OutDifferences = FString::Join(Differences, TEXT("\n"));
	return true; // Has differences
}

// ============================================================================
// NODE MANAGEMENT - Advanced Operations
// ============================================================================

TArray<FBlueprintNodeTypeInfo> UBlueprintService::DiscoverNodes(
	const FString& BlueprintPath,
	const FString& SearchTerm,
	const FString& Category,
	int32 MaxResults)
{
	TArray<FBlueprintNodeTypeInfo> Results;

	UBlueprint* Blueprint = LoadBlueprint(BlueprintPath);
	if (!Blueprint)
	{
		UE_LOG(LogTemp, Error, TEXT("DiscoverNodes: Failed to load blueprint: %s"), *BlueprintPath);
		return Results;
	}

	FString SearchLower = SearchTerm.ToLower();
	FString CategoryLower = Category.ToLower();
	
	// Track seen spawner keys to avoid duplicates
	TSet<FString> SeenSpawnerKeys;
	
	// Helper lambda to add a function to results
	auto AddFunctionToResults = [&](UFunction* Func, const FString& InCategory, const FString& OwnerClassName) -> bool
	{
		if (!Func || Results.Num() >= MaxResults)
		{
			return false;
		}
		
		// Only include BlueprintCallable functions
		if (!Func->HasAnyFunctionFlags(FUNC_BlueprintCallable))
		{
			return false;
		}
		
		// Skip hidden/internal functions
		if (Func->HasMetaData(TEXT("BlueprintInternalUseOnly")))
		{
			return false;
		}
		
		FString FuncName = Func->GetName();
		FString DisplayName = Func->GetDisplayNameText().ToString();
		if (DisplayName.IsEmpty())
		{
			DisplayName = FuncName;
		}
		
		// Filter by category if specified
		if (!CategoryLower.IsEmpty())
		{
			if (!InCategory.ToLower().Contains(CategoryLower))
			{
				return false;
			}
		}
		
		// Filter by search term
		if (!SearchLower.IsEmpty())
		{
			bool bMatches = DisplayName.ToLower().Contains(SearchLower) ||
			                FuncName.ToLower().Contains(SearchLower);
			
			// Also check keywords
			FString Keywords = Func->GetMetaData(TEXT("Keywords"));
			if (!Keywords.IsEmpty())
			{
				bMatches = bMatches || Keywords.ToLower().Contains(SearchLower);
			}
			
			if (!bMatches)
			{
				return false;
			}
		}
		
		// A Blueprint's own functions can arrive owned by the transient skeleton class
		// (SKEL_<BP>_C), whose name create_node_by_key cannot resolve. Emit the persistent
		// generated-class name ("<BP>_C") so the key round-trips.
		FString ResolvableOwner = OwnerClassName;
		ResolvableOwner.RemoveFromStart(TEXT("SKEL_"), ESearchCase::CaseSensitive);
		FString SpawnerKey = FString::Printf(TEXT("FUNC %s::%s"), *ResolvableOwner, *FuncName);
		if (SeenSpawnerKeys.Contains(SpawnerKey))
		{
			return false;
		}
		SeenSpawnerKeys.Add(SpawnerKey);
		
		FBlueprintNodeTypeInfo Info;
		Info.DisplayName = DisplayName;
		Info.Category = InCategory;
		Info.NodeClass = TEXT("K2Node_CallFunction");
		Info.SpawnerKey = SpawnerKey;
		Info.bIsPure = Func->HasAnyFunctionFlags(FUNC_BlueprintPure);
		Info.bIsLatent = Func->HasMetaData(TEXT("Latent"));
		Info.Tooltip = Func->GetMetaData(TEXT("ToolTip"));
		
		// Get keywords
		FString Keywords = Func->GetMetaData(TEXT("Keywords"));
		if (!Keywords.IsEmpty())
		{
			Keywords.ParseIntoArray(Info.Keywords, TEXT(","), true);
		}
		
		Results.Add(Info);
		return true;
	};

	// Surfaces ANY spawner from the Blueprint action database — events, functions,
	// variable get/set, macros, and template/custom K2 nodes (Get Subsystem, Spawn
	// Actor From Class, …). Function/event spawners get the round-trippable FUNC/EVENT
	// keys; everything else gets a faithful "SPAWN <NodeClass>|<MenuName>" key that
	// CreateNodeByKey resolves back to this exact spawner and Invokes (so the node is
	// created fully bound, e.g. Get Subsystem's CustomClass / a variable's member ref).
	auto AddNodeSpawnerToResults = [&](UBlueprintNodeSpawner* NodeSpawner) -> bool
	{
		if (!NodeSpawner || Results.Num() >= MaxResults)
		{
			return false;
		}

		UClass* SpawnNodeClass = NodeSpawner->NodeClass;
		// Prime the DEFAULT (context-less) UI spec — pass nullptr, NEVER a real graph.
		// Passing a TargetGraph makes the node-template cache run FindCompatibleGraph and
		// check(TargetGraph != nullptr) (BlueprintNodeTemplateCache.cpp), which fatally
		// asserts for any spawner whose node isn't compatible with that graph (function-
		// only nodes, anim nodes, …). nullptr skips that whole branch and yields the same
		// menu name the editor shows context-lessly.
		const FBlueprintActionUiSpec& UiSpec = NodeSpawner->PrimeDefaultUiSpec(nullptr);
		const FString DisplayName = UiSpec.MenuName.ToString();
		if (DisplayName.IsEmpty())
		{
			return false;
		}
		const FString MenuCategory = UiSpec.Category.ToString();
		const FString Keywords = UiSpec.Keywords.ToString();

		FString SpawnerKey;
		bool bIsPure = false;
		bool bIsLatent = false;

		if (UBlueprintEventNodeSpawner* EventSpawner = Cast<UBlueprintEventNodeSpawner>(NodeSpawner))
		{
			if (EventSpawner->IsForCustomEvent())
			{
				return false; // surfaced separately as "Add Custom Event..."
			}

			const UFunction* EventFunction = EventSpawner->GetEventFunction();
			if (EventFunction)
			{
				UClass* OwnerClass = EventFunction->GetOwnerClass();
				if (!OwnerClass || !Blueprint->ParentClass || !Blueprint->ParentClass->IsChildOf(OwnerClass))
				{
					return false; // only events this Blueprint can actually implement
				}
			}

			SpawnerKey = BuildEventSpawnerKey(EventSpawner);
		}
		else if (UBlueprintFunctionNodeSpawner* FunctionSpawner = Cast<UBlueprintFunctionNodeSpawner>(NodeSpawner))
		{
			// Async / latent action nodes (Create/Find/Join/Destroy Session, AI MoveTo, …)
			// register a UBlueprintFunctionNodeSpawner but OVERRIDE NodeClass to the async
			// node — see UK2Node_AsyncAction::GetMenuActions — and point GetFunction() at a
			// proxy *factory* marked BlueprintInternalUseOnly. Treating those as functions
			// would (a) reject them on the internal-use check below and (b) even if kept,
			// emit a "FUNC <Proxy>::<Factory>" key that CreateNodeByKey turns into a plain
			// Call Function node, NOT the async node. Detect the node-class override and emit
			// the "SPAWN <NodeClass>|<MenuName>" key that CreateNodeByKey re-resolves back to
			// THIS spawner and Invokes — giving discovery <-> creation parity for async nodes.
			if (SpawnNodeClass && !SpawnNodeClass->IsChildOf(UK2Node_CallFunction::StaticClass()))
			{
				SpawnerKey = FString::Printf(TEXT("SPAWN %s|%s"), *SpawnNodeClass->GetName(), *DisplayName);
				bIsLatent = true;
			}
			else
			{
				const UFunction* Func = FunctionSpawner->GetFunction();
				if (!Func || !Func->GetOwnerClass() || Func->HasMetaData(TEXT("BlueprintInternalUseOnly")))
				{
					return false;
				}
				// Blueprint functions are owned by the transient skeleton class (SKEL_<BP>_C);
				// emit the persistent generated-class name so create_node_by_key can resolve it.
				SpawnerKey = FString::Printf(TEXT("FUNC %s::%s"), *GetResolvableClassName(Func->GetOwnerClass()), *Func->GetName());
				bIsPure = Func->HasAnyFunctionFlags(FUNC_BlueprintPure);
			}
		}
		else
		{
			if (!SpawnNodeClass)
			{
				return false;
			}
			// CreateNodeByKey splits on the FIRST '|', so the node class name (which
			// never contains '|') is always recovered even if a menu name does.
			SpawnerKey = FString::Printf(TEXT("SPAWN %s|%s"), *SpawnNodeClass->GetName(), *DisplayName);
		}

		if (SpawnerKey.IsEmpty() || SeenSpawnerKeys.Contains(SpawnerKey))
		{
			return false;
		}

		if (!CategoryLower.IsEmpty() && !MenuCategory.ToLower().Contains(CategoryLower))
		{
			return false;
		}

		if (!SearchLower.IsEmpty())
		{
			const bool bMatches = DisplayName.ToLower().Contains(SearchLower) ||
				Keywords.ToLower().Contains(SearchLower) ||
				SpawnerKey.ToLower().Contains(SearchLower);
			if (!bMatches)
			{
				return false;
			}
		}

		SeenSpawnerKeys.Add(SpawnerKey);

		FBlueprintNodeTypeInfo Info;
		Info.DisplayName = DisplayName;
		Info.Category = MenuCategory.IsEmpty() ? TEXT("Other") : MenuCategory;
		Info.NodeClass = SpawnNodeClass ? SpawnNodeClass->GetName() : TEXT("K2Node_Event");
		Info.SpawnerKey = SpawnerKey;
		Info.bIsPure = bIsPure;
		Info.bIsLatent = bIsLatent;
		Info.Tooltip = UiSpec.Tooltip.ToString();

		TArray<FString> ParsedKeywords;
		Keywords.ParseIntoArrayWS(ParsedKeywords);
		Info.Keywords = MoveTemp(ParsedKeywords);

		Results.Add(Info);
		return true;
	};
	
	// 1. Add blueprint's own functions (Self functions)
	if (UBlueprintGeneratedClass* GenClass = Cast<UBlueprintGeneratedClass>(Blueprint->GeneratedClass))
	{
		for (TFieldIterator<UFunction> It(GenClass, EFieldIteratorFlags::ExcludeSuper); It; ++It)
		{
			if (Results.Num() >= MaxResults) break;
			AddFunctionToResults(*It, TEXT("Self Functions"), TEXT("Self"));
		}
	}
	
	// 2. Add parent class functions by walking the entire class hierarchy
	// This ensures we get Character, Pawn, Actor functions etc.
	UClass* CurrentClass = Blueprint->ParentClass;
	while (CurrentClass && Results.Num() < MaxResults)
	{
		FString ClassName = CurrentClass->GetName();
		FString CategoryStr = FString::Printf(TEXT("Parent: %s"), *ClassName);
		
		// Only get functions defined directly on this class (not inherited)
		for (TFieldIterator<UFunction> It(CurrentClass, EFieldIteratorFlags::ExcludeSuper); It; ++It)
		{
			if (Results.Num() >= MaxResults) break;
			AddFunctionToResults(*It, CategoryStr, ClassName);
		}
		
		// Move up the hierarchy
		CurrentClass = CurrentClass->GetSuperClass();
		
		// Stop at UObject
		if (CurrentClass && CurrentClass->GetName() == TEXT("Object"))
		{
			break;
		}
	}

	// 2.5 Add event spawners from the Blueprint action database.
	{
		const FBlueprintActionDatabase::FActionRegistry& ActionRegistry = FBlueprintActionDatabase::Get().GetAllActions();
		for (const TPair<FObjectKey, FBlueprintActionDatabase::FActionList>& Entry : ActionRegistry)
		{
			if (Results.Num() >= MaxResults)
			{
				break;
			}

			for (UBlueprintNodeSpawner* NodeSpawner : Entry.Value)
			{
				if (Results.Num() >= MaxResults)
				{
					break;
				}

				AddNodeSpawnerToResults(NodeSpawner);
			}
		}
	}

	// 2.6 Surface Add Custom Event with a stable key.
	{
		const FString DisplayName = TEXT("Add Custom Event...");
		const FString Keywords = TEXT("Custom Event Add Event Delegate");
		const FString SpawnerKey = TEXT("EVENT CUSTOM");
		const FString EventCategory = TEXT("Add Event");

		const bool bCategoryMatches = CategoryLower.IsEmpty() || EventCategory.ToLower().Contains(CategoryLower);
		const bool bSearchMatches = SearchLower.IsEmpty() || DisplayName.ToLower().Contains(SearchLower) || Keywords.ToLower().Contains(SearchLower);

		if (bCategoryMatches && bSearchMatches && !SeenSpawnerKeys.Contains(SpawnerKey) && Results.Num() < MaxResults)
		{
			SeenSpawnerKeys.Add(SpawnerKey);

			FBlueprintNodeTypeInfo Info;
			Info.DisplayName = DisplayName;
			Info.Category = EventCategory;
			Info.NodeClass = TEXT("K2Node_CustomEvent");
			Info.SpawnerKey = SpawnerKey;
			Info.bIsPure = false;
			Info.bIsLatent = false;
			Info.Tooltip = TEXT("Add a new custom event entry point to the graph.");
			Info.Keywords = { TEXT("Custom"), TEXT("Event"), TEXT("Delegate") };

			Results.Add(Info);
		}
	}

	// 2.7 Surface Create Event / Create Delegate for delegate workflows.
	{
		const FString DisplayName = TEXT("Create Event");
		const FString Keywords = TEXT("Create Delegate Delegate Event");
		const FString SpawnerKey = TEXT("NODE K2Node_CreateDelegate");
		const FString DelegateCategory = TEXT("Delegates");

		const bool bCategoryMatches = CategoryLower.IsEmpty() || DelegateCategory.ToLower().Contains(CategoryLower);
		const bool bSearchMatches = SearchLower.IsEmpty() || DisplayName.ToLower().Contains(SearchLower) || Keywords.ToLower().Contains(SearchLower);

		if (bCategoryMatches && bSearchMatches && !SeenSpawnerKeys.Contains(SpawnerKey) && Results.Num() < MaxResults)
		{
			SeenSpawnerKeys.Add(SpawnerKey);

			FBlueprintNodeTypeInfo Info;
			Info.DisplayName = DisplayName;
			Info.Category = DelegateCategory;
			Info.NodeClass = TEXT("K2Node_CreateDelegate");
			Info.SpawnerKey = SpawnerKey;
			Info.bIsPure = true;
			Info.bIsLatent = false;
			Info.Tooltip = TEXT("Create a delegate value from a function reference.");
			Info.Keywords = { TEXT("Create"), TEXT("Delegate"), TEXT("Event") };

			Results.Add(Info);
		}
	}
	
	// 3. Add common library functions - use static list for performance
	// These are the most commonly used blueprint function libraries
	// (Avoiding TObjectIterator which is slow and caused lockups)
	TArray<TPair<UClass*, FString>> FunctionLibraries;
	FunctionLibraries.Add({UKismetMathLibrary::StaticClass(), TEXT("Math")});
	FunctionLibraries.Add({UKismetSystemLibrary::StaticClass(), TEXT("Utilities")});
	FunctionLibraries.Add({UKismetStringLibrary::StaticClass(), TEXT("String")});
	FunctionLibraries.Add({UKismetArrayLibrary::StaticClass(), TEXT("Array")});
	FunctionLibraries.Add({UGameplayStatics::StaticClass(), TEXT("Game")});
	
	// Add more commonly needed libraries
	if (UClass* TextLibrary = FindObject<UClass>(nullptr, TEXT("/Script/Engine.KismetTextLibrary")))
	{
		FunctionLibraries.Add({TextLibrary, TEXT("Text")});
	}
	if (UClass* InputLibrary = FindObject<UClass>(nullptr, TEXT("/Script/Engine.KismetInputLibrary")))
	{
		FunctionLibraries.Add({InputLibrary, TEXT("Input")});
	}
	if (UClass* RenderingLibrary = FindObject<UClass>(nullptr, TEXT("/Script/Engine.KismetRenderingLibrary")))
	{
		FunctionLibraries.Add({RenderingLibrary, TEXT("Rendering")});
	}
	if (UClass* MaterialLibrary = FindObject<UClass>(nullptr, TEXT("/Script/Engine.KismetMaterialLibrary")))
	{
		FunctionLibraries.Add({MaterialLibrary, TEXT("Material")});
	}
	if (UClass* AILibrary = FindObject<UClass>(nullptr, TEXT("/Script/AIModule.AIBlueprintHelperLibrary")))
	{
		FunctionLibraries.Add({AILibrary, TEXT("AI")});
	}
	if (UClass* NavLibrary = FindObject<UClass>(nullptr, TEXT("/Script/NavigationSystem.NavigationSystemV1")))
	{
		FunctionLibraries.Add({NavLibrary, TEXT("Navigation")});
	}
	if (UClass* WidgetLibrary = FindObject<UClass>(nullptr, TEXT("/Script/UMG.WidgetBlueprintLibrary")))
	{
		FunctionLibraries.Add({WidgetLibrary, TEXT("Widget")});
	}
	if (UClass* SlateBPLibrary = FindObject<UClass>(nullptr, TEXT("/Script/UMG.SlateBlueprintLibrary")))
	{
		FunctionLibraries.Add({SlateBPLibrary, TEXT("Slate")});
	}
	
	// Iterate through all function libraries
	for (const auto& LibPair : FunctionLibraries)
	{
		if (Results.Num() >= MaxResults) break;
		
		UClass* LibClass = LibPair.Key;
		const FString& LibCategory = LibPair.Value;
		
		if (!LibClass) continue;
		
		for (TFieldIterator<UFunction> It(LibClass, EFieldIteratorFlags::ExcludeSuper); It; ++It)
		{
			if (Results.Num() >= MaxResults) break;
			AddFunctionToResults(*It, LibCategory, LibClass->GetName());
		}
	}
	
	// 4. Add component-related functions from common component types
	TArray<UClass*> ComponentClasses = {
		UActorComponent::StaticClass(),
		USceneComponent::StaticClass(),
		UPrimitiveComponent::StaticClass()
	};
	
	for (UClass* CompClass : ComponentClasses)
	{
		if (!CompClass || Results.Num() >= MaxResults) continue;
		
		for (TFieldIterator<UFunction> It(CompClass, EFieldIteratorFlags::ExcludeSuper); It; ++It)
		{
			if (Results.Num() >= MaxResults) break;
			FString CompCategory = FString::Printf(TEXT("Component: %s"), *CompClass->GetName());
			AddFunctionToResults(*It, CompCategory, CompClass->GetName());
		}
	}
	
	// 5. For Widget Blueprints: scan the widget tree and add functions from each widget class
	if (UWidgetBlueprint* WidgetBP = Cast<UWidgetBlueprint>(Blueprint))
	{
		if (WidgetBP->WidgetTree)
		{
			TSet<UClass*> SeenWidgetClasses;
			WidgetBP->WidgetTree->ForEachWidget([&](UWidget* Widget)
			{
				if (!Widget || Results.Num() >= MaxResults) return;

				UClass* WidgetClass = Widget->GetClass();
				if (!WidgetClass || SeenWidgetClasses.Contains(WidgetClass)) return;
				SeenWidgetClasses.Add(WidgetClass);

				FString WidgetCategory = FString::Printf(TEXT("Widget: %s"), *WidgetClass->GetName());

				// Walk the widget class hierarchy (stop at UWidget/UObject)
				UClass* WalkClass = WidgetClass;
				while (WalkClass && Results.Num() < MaxResults)
				{
					FString WalkCategory = FString::Printf(TEXT("Widget: %s"), *WalkClass->GetName());
					for (TFieldIterator<UFunction> It(WalkClass, EFieldIteratorFlags::ExcludeSuper); It; ++It)
					{
						if (Results.Num() >= MaxResults) break;
						AddFunctionToResults(*It, WalkCategory, WalkClass->GetName());
					}
					WalkClass = WalkClass->GetSuperClass();
					if (WalkClass && (WalkClass->GetName() == TEXT("Widget") || WalkClass->GetName() == TEXT("Object")))
						break;
				}
			});
		}
	}

	UE_LOG(LogTemp, Log, TEXT("DiscoverNodes: Found %d nodes matching '%s' in category '%s'"),
		Results.Num(), *SearchTerm, *Category);

	return Results;
}

bool UBlueprintService::GetNodeDetails(
	const FString& BlueprintPath,
	const FString& GraphName,
	const FString& NodeId,
	FBlueprintNodeDetailedInfo& OutInfo)
{
	// Callers may reuse the output; replace the prior snapshot rather than append pins.
	OutInfo = FBlueprintNodeDetailedInfo{};
	UBlueprint* Blueprint = LoadBlueprint(BlueprintPath);
	if (!Blueprint)
	{
		UE_LOG(LogTemp, Error, TEXT("GetNodeDetails: Failed to load blueprint: %s"), *BlueprintPath);
		return false;
	}

	UEdGraph* Graph = FindGraph(Blueprint, GraphName);
	if (!Graph)
	{
		UE_LOG(LogTemp, Error, TEXT("GetNodeDetails: Graph '%s' not found"), *GraphName);
		return false;
	}

	UEdGraphNode* Node = FindNodeById(Graph, NodeId);
	if (!Node)
	{
		UE_LOG(LogTemp, Error, TEXT("GetNodeDetails: Node '%s' not found"), *NodeId);
		return false;
	}

	// Basic info
	OutInfo.NodeId = Node->NodeGuid.ToString();
	OutInfo.NodeClass = Node->GetClass()->GetName();
	OutInfo.NodeTitle = Node->GetNodeTitle(ENodeTitleType::ListView).ToString();
	OutInfo.FullTitle = Node->GetNodeTitle(ENodeTitleType::FullTitle).ToString();
	OutInfo.GraphName = Graph->GetName();
	OutInfo.Tooltip = Node->GetTooltipText().ToString();
	OutInfo.PosX = Node->NodePosX;
	OutInfo.PosY = Node->NodePosY;

	// Determine graph scope
	if (Blueprint->UbergraphPages.Contains(Graph))
	{
		OutInfo.GraphScope = TEXT("event");
	}
	else if (Blueprint->FunctionGraphs.Contains(Graph))
	{
		OutInfo.GraphScope = TEXT("function");
	}
	else if (Blueprint->MacroGraphs.Contains(Graph))
	{
		OutInfo.GraphScope = TEXT("macro");
	}
	else
	{
		OutInfo.GraphScope = TEXT("unknown");
	}

	// Check if pure (K2Node has this)
	if (UK2Node* K2Node = Cast<UK2Node>(Node))
	{
		OutInfo.bIsPure = K2Node->IsNodePure();
	}

	// Function call specific info
	if (UK2Node_CallFunction* FuncNode = Cast<UK2Node_CallFunction>(Node))
	{
		if (UFunction* Func = FuncNode->GetTargetFunction())
		{
			OutInfo.FunctionName = Func->GetName();
			OutInfo.FunctionClass = Func->GetOuterUClass()->GetName();
			OutInfo.bIsLatent = Func->HasMetaData(TEXT("Latent"));
		}
	}

	// Variable node specific info
	if (UK2Node_VariableGet* VarGetNode = Cast<UK2Node_VariableGet>(Node))
	{
		OutInfo.VariableName = VarGetNode->GetVarName().ToString();
	}
	else if (UK2Node_VariableSet* VarSetNode = Cast<UK2Node_VariableSet>(Node))
	{
		OutInfo.VariableName = VarSetNode->GetVarName().ToString();
	}

	// Get the schema for pin operations
	const UEdGraphSchema_K2* Schema = Cast<const UEdGraphSchema_K2>(Graph->GetSchema());

	// Process pins
	for (UEdGraphPin* Pin : Node->Pins)
	{
		if (!Pin || Pin->bHidden)
		{
			continue;
		}

		FBlueprintPinDetailedInfo PinInfo;
		PinInfo.PinName = Pin->PinName.ToString();
		PinInfo.DisplayName = Pin->GetDisplayName().ToString();
		PinInfo.PinCategory = Pin->PinType.PinCategory.ToString();
		PinInfo.PinSubCategory = Pin->PinType.PinSubCategory.ToString();
		
		if (Pin->PinType.PinSubCategoryObject.IsValid())
		{
			PinInfo.TypePath = Pin->PinType.PinSubCategoryObject->GetPathName();
		}
		
		PinInfo.bIsInput = (Pin->Direction == EGPD_Input);
		PinInfo.bIsConnected = Pin->LinkedTo.Num() > 0;
		PinInfo.bIsHidden = Pin->bHidden;
		PinInfo.bIsArray = Pin->PinType.ContainerType == EPinContainerType::Array;
		PinInfo.bIsReference = Pin->PinType.bIsReference;
		PinInfo.DefaultValue = Pin->GetDefaultAsString();
		PinInfo.Tooltip = Pin->PinToolTip;

		// Check if can split
		if (Schema && Pin)
		{
			PinInfo.bCanSplit = Schema->CanSplitStructPin(*Pin);
			PinInfo.bIsSplit = Pin->SubPins.Num() > 0;
		}

		// Get connections
		for (UEdGraphPin* LinkedPin : Pin->LinkedTo)
		{
			if (LinkedPin && LinkedPin->GetOwningNode())
			{
				FString Connection = FString::Printf(TEXT("%s:%s"),
					*LinkedPin->GetOwningNode()->NodeGuid.ToString(),
					*LinkedPin->PinName.ToString());
				PinInfo.Connections.Add(Connection);
			}
		}

		if (PinInfo.bIsInput)
		{
			OutInfo.InputPins.Add(PinInfo);
		}
		else
		{
			OutInfo.OutputPins.Add(PinInfo);
		}
	}

	UE_LOG(LogTemp, Log, TEXT("GetNodeDetails: Got details for node '%s' (%s)"), *NodeId, *OutInfo.NodeTitle);
	return true;
}

bool UBlueprintService::SetNodePinValue(
	const FString& BlueprintPath,
	const FString& GraphName,
	const FString& NodeId,
	const FString& PinName,
	const FString& Value)
{
	UBlueprint* Blueprint = LoadBlueprint(BlueprintPath);
	if (!Blueprint)
	{
		UE_LOG(LogTemp, Error, TEXT("SetNodePinValue: Failed to load blueprint: %s"), *BlueprintPath);
		return false;
	}

	UEdGraph* Graph = FindGraph(Blueprint, GraphName);
	if (!Graph)
	{
		UE_LOG(LogTemp, Error, TEXT("SetNodePinValue: Graph '%s' not found"), *GraphName);
		return false;
	}

	UEdGraphNode* Node = FindNodeById(Graph, NodeId);
	if (!Node)
	{
		UE_LOG(LogTemp, Error, TEXT("SetNodePinValue: Node '%s' not found"), *NodeId);
		return false;
	}

	// Find the pin
	UEdGraphPin* Pin = nullptr;
	for (UEdGraphPin* TestPin : Node->Pins)
	{
		if (TestPin && TestPin->PinName.ToString().Equals(PinName, ESearchCase::IgnoreCase))
		{
			Pin = TestPin;
			break;
		}
	}

	if (!Pin)
	{
		// Try display name
		for (UEdGraphPin* TestPin : Node->Pins)
		{
			if (TestPin && TestPin->GetDisplayName().ToString().Equals(PinName, ESearchCase::IgnoreCase))
			{
				Pin = TestPin;
				break;
			}
		}
	}

	if (!Pin)
	{
		UE_LOG(LogTemp, Error, TEXT("SetNodePinValue: Pin '%s' not found on node"), *PinName);
		return false;
	}

	if (Pin->Direction != EGPD_Input)
	{
		UE_LOG(LogTemp, Error, TEXT("SetNodePinValue: Pin '%s' is not an input pin"), *PinName);
		return false;
	}

	// Set the default value. Class/object reference pins live in Pin->DefaultObject and go through
	// the shared ApplyPinDefault helper (also used by BuildGraph). Everything else uses the schema
	// string path below.
	const UEdGraphSchema* Schema = Graph->GetSchema();
	const FName PinCategory = Pin->PinType.PinCategory;

	// ApplyPinDefault cannot clear a reference pin ("None" or empty fails to load).
	const bool bReferencePin = PinCategory == UEdGraphSchema_K2::PC_Class || PinCategory == UEdGraphSchema_K2::PC_SoftClass
		|| PinCategory == UEdGraphSchema_K2::PC_Object || PinCategory == UEdGraphSchema_K2::PC_SoftObject;
	if (bReferencePin && (Value.IsEmpty() || Value.Equals(TEXT("None"), ESearchCase::IgnoreCase)))
	{
		if (!Schema)
		{
			UE_LOG(LogTemp, Error, TEXT("SetNodePinValue: Cannot clear reference pin '%s' without a schema"), *PinName);
			return false;
		}
		const FName ActualPinName = Pin->PinName;
		Schema->TrySetDefaultObject(*Pin, nullptr);
		// A class change can reconstruct the node's pins; never read the old pin pointer.
		Node = FindNodeById(Graph, NodeId);
		Pin = Node ? Node->FindPin(ActualPinName, EGPD_Input) : nullptr;
		if (!Pin || Pin->DefaultObject || !Pin->GetDefaultAsString().IsEmpty())
		{
			UE_LOG(LogTemp, Error, TEXT("SetNodePinValue: Schema did not clear reference pin '%s' on node '%s'"), *PinName, *NodeId);
			return false;
		}
		FBlueprintEditorUtils::MarkBlueprintAsModified(Blueprint);
		UE_LOG(LogTemp, Log, TEXT("SetNodePinValue: Cleared reference pin '%s' on node '%s'"), *PinName, *NodeId);
		return true;
	}

	{
		FString PinDefaultError;
		const EApplyPinDefaultResult ClassObjResult = ApplyPinDefault(Pin, Value, PinDefaultError);
		if (ClassObjResult == EApplyPinDefaultResult::Failed)
		{
			UE_LOG(LogTemp, Warning, TEXT("SetNodePinValue: %s on node '%s'; pin left unchanged"), *PinDefaultError, *NodeId);
			return false;
		}
		if (ClassObjResult == EApplyPinDefaultResult::Applied)
		{
			FBlueprintEditorUtils::MarkBlueprintAsModified(Blueprint);
			UE_LOG(LogTemp, Log, TEXT("SetNodePinValue: Set pin '%s' on node '%s' to '%s'"), *PinName, *NodeId, *Value);
			return true;
		}
		// NotApplicable — fall through to the wildcard/byte/plain string paths below.
	}

	if (PinCategory == UEdGraphSchema_K2::PC_Wildcard)
	{
		// BUG-2 fix (issue #373): wildcard pins (e.g. K2Node_Select case pins
		// "NewEnumerator0..N" before the enum index resolves them) cannot store a
		// literal default value. The schema silently drops the assignment, but
		// SetNodePinValue used to claim success. Refuse with a diagnostic so
		// callers know to either (a) configure the parent node so the pin
		// resolves to a concrete type, or (b) wire a typed source like
		// MakeLiteralName / MakeLiteralByte / MakeLiteralInt into the pin.
		UE_LOG(LogTemp, Error,
			TEXT("SetNodePinValue: Pin '%s' on node '%s' is a wildcard pin and cannot hold a literal default value. ")
			TEXT("Resolve the wildcard first (e.g. configure the node's enum/type, or wire a MakeLiteral* source into the pin)."),
			*PinName, *NodeId);
		return false;
	}
	else if (PinCategory == UEdGraphSchema_K2::PC_Byte)
	{
		// BUG-1 fix (issue #373): some byte pins store the enum case name
		// directly as a string (e.g. K2Node_EnumLiteral's "Enum" pin), while
		// others — like the B pin of KismetMathLibrary::EqualEqual_ByteByte
		// when typed against an enum-source — only accept the numeric byte
		// value and silently drop case names. Try the value verbatim first; if
		// the schema rejects it AND the pin is enum-typed, fall back to the
		// numeric byte value of the named case before returning a hard failure.
		const FString PreviousDefault = Pin->DefaultValue;
		if (Schema)
			Schema->TrySetDefaultValue(*Pin, Value);
		else
			Pin->DefaultValue = Value;

		const bool bSchemaAccepted = Pin->DefaultValue.Equals(Value)
			|| !Pin->DefaultValue.Equals(PreviousDefault);

		if (!bSchemaAccepted)
		{
			UEnum* PinEnum = Cast<UEnum>(Pin->PinType.PinSubCategoryObject.Get());
			const bool bIsNumeric = !Value.IsEmpty() && Value.IsNumeric();
			if (PinEnum && !bIsNumeric)
			{
				int32 EnumIndex = PinEnum->GetIndexByNameString(Value);
				if (EnumIndex == INDEX_NONE)
				{
					const FString PrefixedName = FString::Printf(TEXT("%s::%s"), *PinEnum->GetName(), *Value);
					EnumIndex = PinEnum->GetIndexByNameString(PrefixedName);
				}
				if (EnumIndex == INDEX_NONE)
				{
					UE_LOG(LogTemp, Error,
						TEXT("SetNodePinValue: Value '%s' is not a valid case of enum '%s' for byte pin '%s' on node '%s'"),
						*Value, *PinEnum->GetName(), *PinName, *NodeId);
					return false;
				}

				const int64 NumericValue = PinEnum->GetValueByIndex(EnumIndex);
				const FString NumericString = FString::Printf(TEXT("%lld"), NumericValue);
				if (Schema)
					Schema->TrySetDefaultValue(*Pin, NumericString);
				else
					Pin->DefaultValue = NumericString;

				if (!Pin->DefaultValue.Equals(NumericString) && Pin->DefaultValue.Equals(PreviousDefault))
				{
					UE_LOG(LogTemp, Error,
						TEXT("SetNodePinValue: Schema silently dropped enum case '%s' (numeric '%s') on byte pin '%s' on node '%s'"),
						*Value, *NumericString, *PinName, *NodeId);
					return false;
				}

				UE_LOG(LogTemp, Verbose,
					TEXT("SetNodePinValue: Resolved enum case '%s' on enum '%s' to byte value '%s' for pin '%s'"),
					*Value, *PinEnum->GetName(), *NumericString, *PinName);
			}
			else
			{
				UE_LOG(LogTemp, Error,
					TEXT("SetNodePinValue: Schema silently dropped value '%s' on byte pin '%s' on node '%s' (stored value remains '%s')"),
					*Value, *PinName, *NodeId, *Pin->DefaultValue);
				return false;
			}
		}
	}
	else
	{
		// Primitive/string/enum/struct — use schema string path
		const FString PreviousDefault = Pin->DefaultValue;
		if (Schema)
			Schema->TrySetDefaultValue(*Pin, Value);
		else
			Pin->DefaultValue = Value;

		// Silent-drop guard (issue #373): if the schema rejected the value but
		// the pin allows non-empty defaults, surface a hard failure rather than
		// returning true with no mutation. We compare against both the requested
		// value and the prior value so a schema-normalized value (e.g. trimmed
		// whitespace, canonical numeric form) still counts as success.
		if (!Pin->DefaultValue.Equals(Value) && Pin->DefaultValue.Equals(PreviousDefault) && !Value.IsEmpty())
		{
			UE_LOG(LogTemp, Error,
				TEXT("SetNodePinValue: Schema silently dropped value '%s' on pin '%s' (category '%s'); stored value remains '%s'"),
				*Value, *PinName, *PinCategory.ToString(), *Pin->DefaultValue);
			return false;
		}
	}

	FBlueprintEditorUtils::MarkBlueprintAsModified(Blueprint);

	UE_LOG(LogTemp, Log, TEXT("SetNodePinValue: Set pin '%s' on node '%s' to '%s'"), *PinName, *NodeId, *Value);
	return true;
}

bool UBlueprintService::SplitPin(
	const FString& BlueprintPath,
	const FString& GraphName,
	const FString& NodeId,
	const FString& PinName)
{
	UBlueprint* Blueprint = LoadBlueprint(BlueprintPath);
	if (!Blueprint)
	{
		UE_LOG(LogTemp, Error, TEXT("SplitPin: Failed to load blueprint: %s"), *BlueprintPath);
		return false;
	}

	UEdGraph* Graph = FindGraph(Blueprint, GraphName);
	if (!Graph)
	{
		UE_LOG(LogTemp, Error, TEXT("SplitPin: Graph '%s' not found"), *GraphName);
		return false;
	}

	UEdGraphNode* Node = FindNodeById(Graph, NodeId);
	if (!Node)
	{
		UE_LOG(LogTemp, Error, TEXT("SplitPin: Node '%s' not found"), *NodeId);
		return false;
	}

	// Find the pin
	UEdGraphPin* Pin = nullptr;
	for (UEdGraphPin* TestPin : Node->Pins)
	{
		if (TestPin && TestPin->PinName.ToString().Equals(PinName, ESearchCase::IgnoreCase))
		{
			Pin = TestPin;
			break;
		}
	}

	if (!Pin)
	{
		UE_LOG(LogTemp, Error, TEXT("SplitPin: Pin '%s' not found on node"), *PinName);
		return false;
	}

	// Get schema
	const UEdGraphSchema_K2* Schema = Cast<const UEdGraphSchema_K2>(Graph->GetSchema());
	if (!Schema)
	{
		UE_LOG(LogTemp, Error, TEXT("SplitPin: Failed to get K2 schema"));
		return false;
	}

	// Check if can split
	if (!Schema->CanSplitStructPin(*Pin))
	{
		UE_LOG(LogTemp, Error, TEXT("SplitPin: Pin '%s' cannot be split (not a splittable struct type)"), *PinName);
		return false;
	}

	// Already split?
	if (Pin->SubPins.Num() > 0)
	{
		UE_LOG(LogTemp, Warning, TEXT("SplitPin: Pin '%s' is already split"), *PinName);
		return true; // Already in desired state
	}

	// Perform split
	Schema->SplitPin(Pin);
	FBlueprintEditorUtils::MarkBlueprintAsStructurallyModified(Blueprint);

	UE_LOG(LogTemp, Log, TEXT("SplitPin: Split pin '%s' on node '%s'"), *PinName, *NodeId);
	return true;
}

bool UBlueprintService::RecombinePin(
	const FString& BlueprintPath,
	const FString& GraphName,
	const FString& NodeId,
	const FString& PinName)
{
	UBlueprint* Blueprint = LoadBlueprint(BlueprintPath);
	if (!Blueprint)
	{
		UE_LOG(LogTemp, Error, TEXT("RecombinePin: Failed to load blueprint: %s"), *BlueprintPath);
		return false;
	}

	UEdGraph* Graph = FindGraph(Blueprint, GraphName);
	if (!Graph)
	{
		UE_LOG(LogTemp, Error, TEXT("RecombinePin: Graph '%s' not found"), *GraphName);
		return false;
	}

	UEdGraphNode* Node = FindNodeById(Graph, NodeId);
	if (!Node)
	{
		UE_LOG(LogTemp, Error, TEXT("RecombinePin: Node '%s' not found"), *NodeId);
		return false;
	}

	// Find the pin (or its parent if already split)
	UEdGraphPin* Pin = nullptr;
	for (UEdGraphPin* TestPin : Node->Pins)
	{
		if (TestPin && TestPin->PinName.ToString().Equals(PinName, ESearchCase::IgnoreCase))
		{
			Pin = TestPin;
			break;
		}
	}

	// Check parent if pin is a sub-pin (e.g., ReturnValue_X -> ReturnValue)
	if (!Pin)
	{
		for (UEdGraphPin* TestPin : Node->Pins)
		{
			if (TestPin && TestPin->ParentPin)
			{
				if (TestPin->ParentPin->PinName.ToString().Equals(PinName, ESearchCase::IgnoreCase))
				{
					Pin = TestPin->ParentPin;
					break;
				}
			}
		}
	}

	if (!Pin)
	{
		UE_LOG(LogTemp, Error, TEXT("RecombinePin: Pin '%s' not found on node"), *PinName);
		return false;
	}

	// Make sure we have the parent pin
	if (Pin->ParentPin)
	{
		Pin = Pin->ParentPin;
	}

	// Check if already recombined
	if (Pin->SubPins.Num() == 0)
	{
		UE_LOG(LogTemp, Warning, TEXT("RecombinePin: Pin '%s' is already recombined"), *PinName);
		return true;
	}

	// Get schema
	const UEdGraphSchema_K2* Schema = Cast<const UEdGraphSchema_K2>(Graph->GetSchema());
	if (!Schema)
	{
		UE_LOG(LogTemp, Error, TEXT("RecombinePin: Failed to get K2 schema"));
		return false;
	}

	// Perform recombine
	Schema->RecombinePin(Pin);
	FBlueprintEditorUtils::MarkBlueprintAsStructurallyModified(Blueprint);

	UE_LOG(LogTemp, Log, TEXT("RecombinePin: Recombined pin '%s' on node '%s'"), *PinName, *NodeId);
	return true;
}

bool UBlueprintService::RefreshNode(
	const FString& BlueprintPath,
	const FString& GraphName,
	const FString& NodeId,
	bool bCompile)
{
	UBlueprint* Blueprint = LoadBlueprint(BlueprintPath);
	if (!Blueprint)
	{
		UE_LOG(LogTemp, Error, TEXT("RefreshNode: Failed to load blueprint: %s"), *BlueprintPath);
		return false;
	}

	UEdGraph* Graph = FindGraph(Blueprint, GraphName);
	if (!Graph)
	{
		UE_LOG(LogTemp, Error, TEXT("RefreshNode: Graph '%s' not found"), *GraphName);
		return false;
	}

	UEdGraphNode* Node = FindNodeById(Graph, NodeId);
	if (!Node)
	{
		UE_LOG(LogTemp, Error, TEXT("RefreshNode: Node '%s' not found"), *NodeId);
		return false;
	}

	// Reconstruct the node (refreshes pins based on current function signature)
	Node->ReconstructNode();
	
	// Mark as modified
	FBlueprintEditorUtils::MarkBlueprintAsStructurallyModified(Blueprint);

	// Compile if requested
	if (bCompile)
	{
		FKismetEditorUtilities::CompileBlueprint(Blueprint, EBlueprintCompileOptions::SkipSave);
	}

	UE_LOG(LogTemp, Log, TEXT("RefreshNode: Refreshed node '%s' in graph '%s'"), *NodeId, *GraphName);
	return true;
}

bool UBlueprintService::ConfigureNode(
	const FString& BlueprintPath,
	const FString& GraphName,
	const FString& NodeId,
	const FString& PropertyName,
	const FString& Value)
{
	UBlueprint* Blueprint = LoadBlueprint(BlueprintPath);
	if (!Blueprint)
	{
		UE_LOG(LogTemp, Error, TEXT("ConfigureNode: Failed to load blueprint: %s"), *BlueprintPath);
		return false;
	}

	UEdGraph* Graph = FindGraph(Blueprint, GraphName);
	if (!Graph)
	{
		UE_LOG(LogTemp, Error, TEXT("ConfigureNode: Graph '%s' not found"), *GraphName);
		return false;
	}

	UEdGraphNode* Node = FindNodeById(Graph, NodeId);
	if (!Node)
	{
		UE_LOG(LogTemp, Error, TEXT("ConfigureNode: Node '%s' not found"), *NodeId);
		return false;
	}

	// Find the property on the node
	FProperty* Property = Node->GetClass()->FindPropertyByName(*PropertyName);
	if (!Property)
	{
		UE_LOG(LogTemp, Error, TEXT("ConfigureNode: Property '%s' not found on node"), *PropertyName);
		return false;
	}

	// Try to set the property value
	void* PropertyAddr = Property->ContainerPtrToValuePtr<void>(Node);
	
	// Handle special cases for class/object references
	if (FClassProperty* ClassProp = CastField<FClassProperty>(Property))
	{
		// Resolve with full path first, then native names (U/A prefix fallbacks) and Blueprint
		// short names of any Blueprint type via ResolveClassByName.
		UClass* LoadedClass = LoadObject<UClass>(nullptr, *Value);
		if (!LoadedClass)
			LoadedClass = ResolveClassByName(Value);

		if (LoadedClass)
		{
			ClassProp->SetPropertyValue(PropertyAddr, LoadedClass);
		}
		else
		{
			UE_LOG(LogTemp, Error, TEXT("ConfigureNode: Failed to load class '%s'"), *Value);
			return false;
		}
	}
	else
	{
		// Generic import (soft class refs included). ImportText returns null when the
		// value fails to parse (e.g. a bare string handed to a struct property) — a
		// silent no-op unless we surface it (issue #386).
		const TCHAR* ImportResult = Property->ImportText_Direct(*Value, PropertyAddr, nullptr, PPF_None);
		if (!ImportResult)
		{
			UE_LOG(LogTemp, Error, TEXT("ConfigureNode: Failed to parse '%s' for property '%s' (%s) on node '%s' — value rejected by ImportText"),
				*Value, *PropertyName, *Property->GetClass()->GetName(), *NodeId);
			return false;
		}
	}

	// Reconstruct node to apply changes
	Node->ReconstructNode();
	FBlueprintEditorUtils::MarkBlueprintAsModified(Blueprint);

	UE_LOG(LogTemp, Log, TEXT("ConfigureNode: Set property '%s' = '%s' on node '%s'"), *PropertyName, *Value, *NodeId);
	return true;
}

FString UBlueprintService::CreateNodeByKey(
	const FString& BlueprintPath,
	const FString& GraphName,
	const FString& SpawnerKey,
	float PosX,
	float PosY)
{
	UBlueprint* Blueprint = LoadBlueprint(BlueprintPath);
	if (!Blueprint)
	{
		UE_LOG(LogTemp, Error, TEXT("CreateNodeByKey: Failed to load blueprint: %s"), *BlueprintPath);
		return FString();
	}

	UEdGraph* Graph = FindGraph(Blueprint, GraphName);
	if (!Graph)
	{
		UE_LOG(LogTemp, Error, TEXT("CreateNodeByKey: Graph '%s' not found"), *GraphName);
		return FString();
	}

	// Parse spawner key - format: "FUNC ClassName::FunctionName", "NODE NodeClassName", or "EVENT ClassName::FunctionName"
	FString KeyType, KeyValue;
	if (!SpawnerKey.Split(TEXT(" "), &KeyType, &KeyValue))
	{
		UE_LOG(LogTemp, Error, TEXT("CreateNodeByKey: Invalid spawner key format: %s"), *SpawnerKey);
		return FString();
	}

	UEdGraphNode* NewNode = nullptr;

	if (KeyType.Equals(TEXT("FUNC"), ESearchCase::IgnoreCase))
	{
		// Function call node
		FString ClassName, FunctionName;
		if (!KeyValue.Split(TEXT("::"), &ClassName, &FunctionName))
		{
			UE_LOG(LogTemp, Error, TEXT("CreateNodeByKey: Invalid function key format: %s"), *KeyValue);
			return FString();
		}

		// Find the function
		UClass* OwnerClass = ResolveClassByName(ClassName);

		if (!OwnerClass)
		{
			UE_LOG(LogTemp, Error, TEXT("CreateNodeByKey: Class '%s' not found"), *ClassName);
			return FString();
		}

		UFunction* Function = OwnerClass->FindFunctionByName(*FunctionName);
		if (!Function)
		{
			UE_LOG(LogTemp, Error, TEXT("CreateNodeByKey: Function '%s' not found in class '%s'"), *FunctionName, *ClassName);
			return FString();
		}

		// Create the function call node - use the correct subclass for array functions
		// Array library functions need UK2Node_CallArrayFunction for wildcard pin type propagation
		bool bHasArrayPointerParms = Function->HasMetaData(FBlueprintMetadata::MD_ArrayParam);

		UK2Node_CallFunction* FuncNode;
		if (bHasArrayPointerParms)
		{
			FuncNode = NewObject<UK2Node_CallArrayFunction>(Graph);
			UE_LOG(LogTemp, Log, TEXT("CreateNodeByKey: Creating array function node for '%s' (has ArrayParm metadata)"), *FunctionName);
		}
		else
		{
			FuncNode = NewObject<UK2Node_CallFunction>(Graph);
		}
		FuncNode->SetFromFunction(Function);
		FuncNode->NodePosX = PosX;
		FuncNode->NodePosY = PosY;
		Graph->AddNode(FuncNode, false, false);
		FuncNode->CreateNewGuid();
		FuncNode->PostPlacedNewNode();
		FuncNode->AllocateDefaultPins();
		NewNode = FuncNode;
	}
	else if (KeyType.Equals(TEXT("EVENT"), ESearchCase::IgnoreCase))
	{
		UBlueprintEventNodeSpawner* EventSpawner = nullptr;

		if (KeyValue.Equals(TEXT("CUSTOM"), ESearchCase::IgnoreCase) || KeyValue.StartsWith(TEXT("CUSTOM::"), ESearchCase::IgnoreCase))
		{
			FName CustomEventName = NAME_None;
			if (KeyValue.StartsWith(TEXT("CUSTOM::"), ESearchCase::IgnoreCase))
			{
				const FString RequestedName = KeyValue.RightChop(8);
				if (!RequestedName.IsEmpty())
				{
					CustomEventName = FName(*RequestedName);
				}
			}

			// Idempotent: a named custom event already in the blueprint is returned
			// instead of duplicated — a second same-named event is a compile error.
			if (!CustomEventName.IsNone())
			{
				if (UK2Node_Event* Existing = FBlueprintEditorUtils::FindCustomEventNode(Blueprint, CustomEventName))
				{
					UE_LOG(LogTemp, Log, TEXT("CreateNodeByKey: Custom event '%s' already exists — returning existing node"), *CustomEventName.ToString());
					return Existing->NodeGuid.ToString();
				}
			}

			EventSpawner = UBlueprintEventNodeSpawner::Create(UK2Node_CustomEvent::StaticClass(), CustomEventName);
		}
		else
		{
			FString ClassName;
			FString FunctionName;
			if (!KeyValue.Split(TEXT("::"), &ClassName, &FunctionName))
			{
				UE_LOG(LogTemp, Error, TEXT("CreateNodeByKey: Invalid event key format: %s"), *KeyValue);
				return FString();
			}

			UClass* OwnerClass = ResolveClassByName(ClassName);
			if (!OwnerClass)
			{
				UE_LOG(LogTemp, Error, TEXT("CreateNodeByKey: Event class '%s' not found"), *ClassName);
				return FString();
			}

			UFunction* EventFunction = OwnerClass->FindFunctionByName(*FunctionName);
			if (!EventFunction)
			{
				UE_LOG(LogTemp, Error, TEXT("CreateNodeByKey: Event function '%s' not found in class '%s'"), *FunctionName, *ClassName);
				return FString();
			}

			// Idempotent: an override event (BeginPlay/Tick/overlap/...) can exist only
			// once per blueprint. Creating a second one yields two same-named event nodes
			// that both error out ("found more than one function with the same name") and
			// the graph looks "not connected" (issue #349). Do what the editor does on
			// double-click: return the existing node.
			if (UK2Node_Event* Existing = FBlueprintEditorUtils::FindOverrideForFunction(Blueprint, EventFunction->GetOwnerClass(), EventFunction->GetFName()))
			{
				UE_LOG(LogTemp, Log, TEXT("CreateNodeByKey: Override event '%s' already exists in %s — returning existing node"), *FunctionName, *BlueprintPath);
				return Existing->NodeGuid.ToString();
			}

			EventSpawner = UBlueprintEventNodeSpawner::Create(EventFunction);
		}

		if (!EventSpawner)
		{
			UE_LOG(LogTemp, Error, TEXT("CreateNodeByKey: Failed to create event spawner for key '%s'"), *SpawnerKey);
			return FString();
		}

		NewNode = EventSpawner->Invoke(Graph, IBlueprintNodeBinder::FBindingSet(), FVector2D(PosX, PosY));
	}
	else if (KeyType.Equals(TEXT("NODE"), ESearchCase::IgnoreCase))
	{
		// Generic node creation - find the node class
		UClass* NodeClass = FindFirstObject<UClass>(*KeyValue, EFindFirstObjectOptions::ExactClass);
		if (!NodeClass || !NodeClass->IsChildOf(UEdGraphNode::StaticClass()))
		{
			UE_LOG(LogTemp, Error, TEXT("CreateNodeByKey: Node class '%s' not found"), *KeyValue);
			return FString();
		}

		NewNode = NewObject<UEdGraphNode>(Graph, NodeClass);
		Graph->AddNode(NewNode, false, false);
		NewNode->CreateNewGuid();
		NewNode->AllocateDefaultPins();
		// Match UBlueprintNodeSpawner: placement callbacks may require allocated pins.
		NewNode->PostPlacedNewNode();
		NewNode->NodePosX = PosX;
		NewNode->NodePosY = PosY;
	}
	else if (KeyType.Equals(TEXT("SPAWN"), ESearchCase::IgnoreCase))
	{
		// SPAWN <NodeClassName>|<MenuName>[|<OwnerClass>] — re-find the exact action-database spawner
		// (matched by node class + primed menu name) and Invoke it, so template /
		// variable / custom nodes are created fully bound exactly as the editor's
		// Add-Node menu would (e.g. Get Subsystem's CustomClass, a variable's member
		// reference). Split on the FIRST '|' only — node class names never contain it.
		//
		// The OPTIONAL third component is the qualified-key form (issue #610). The foreign-variable
		// refusal below used to tell callers to "pass a fully qualified key" while no such syntax
		// existed, leaving a legitimate cross-class variable getter (another class's property wired
		// through the node's Target pin) unreachable. Naming the owning class explicitly states the
		// intent, so the ownership heuristic is skipped for that call only.
		FString NodeClassName, MenuName;
		if (!KeyValue.Split(TEXT("|"), &NodeClassName, &MenuName))
		{
			UE_LOG(LogTemp, Error, TEXT("CreateNodeByKey: Invalid SPAWN key format: %s"), *KeyValue);
			return FString();
		}

		FString ExplicitOwnerName;
		{
			FString MenuOnly, OwnerPart;
			if (MenuName.Split(TEXT("|"), &MenuOnly, &OwnerPart))
			{
				MenuName = MenuOnly.TrimStartAndEnd();
				ExplicitOwnerName = OwnerPart.TrimStartAndEnd();
			}
		}

		// A friendly menu name (e.g. "Get Inventory Component") is NOT unique across Blueprints:
		// every Blueprint that declares a same-named variable registers a spawner with the same
		// node class + menu name, so the first match may bind a variable that belongs to an
		// UNRELATED Blueprint ("uses an invalid target" + a bogus cast error). Collect ALL matches
		// so a variable get/set can be scoped to the target Blueprint's own class hierarchy.
		const FBlueprintActionDatabase::FActionRegistry& ActionRegistry = FBlueprintActionDatabase::Get().GetAllActions();
		TArray<UBlueprintNodeSpawner*> Matches;
		for (const TPair<FObjectKey, FBlueprintActionDatabase::FActionList>& Entry : ActionRegistry)
		{
			for (UBlueprintNodeSpawner* Candidate : Entry.Value)
			{
				if (!Candidate || !Candidate->NodeClass || Candidate->NodeClass->GetName() != NodeClassName)
				{
					continue;
				}
				// Context-less prime (nullptr) — must match discovery, and avoids the
				// node-template-cache assert for graph-incompatible spawners.
				const FBlueprintActionUiSpec& CandidateUi = Candidate->PrimeDefaultUiSpec(nullptr);
				if (CandidateUi.MenuName.ToString() == MenuName)
				{
					Matches.Add(Candidate);
				}
			}
		}

		UBlueprintNodeSpawner* MatchSpawner = nullptr;
		const bool bIsVariableNode = NodeClassName == TEXT("K2Node_VariableGet") || NodeClassName == TEXT("K2Node_VariableSet");

		// Build a variable get/set node bound to an already-resolved member. OwnerClass == nullptr
		// means "self member" (this Blueprint or its hierarchy); a non-null OwnerClass produces the
		// external-member form, which carries a Target pin the caller wires up.
		auto MakeVariableNode = [&](FName MemberName, UClass* OwnerClass) -> UEdGraphNode*
		{
			UK2Node_Variable* VarNode = (NodeClassName == TEXT("K2Node_VariableGet"))
				? static_cast<UK2Node_Variable*>(NewObject<UK2Node_VariableGet>(Graph))
				: static_cast<UK2Node_Variable*>(NewObject<UK2Node_VariableSet>(Graph));

			if (OwnerClass)
			{
				VarNode->VariableReference.SetExternalMember(MemberName, OwnerClass);
			}
			else
			{
				VarNode->VariableReference.SetSelfMember(MemberName);
			}

			Graph->AddNode(VarNode, false, false);
			VarNode->CreateNewGuid();
			VarNode->PostPlacedNewNode();
			VarNode->AllocateDefaultPins();
			VarNode->NodePosX = PosX;
			VarNode->NodePosY = PosY;
			return VarNode;
		};

		// Qualified key (issue #610): the caller named the owning class explicitly, so this is a
		// deliberate cross-class get/set. Bind it and skip the ownership heuristic entirely — the
		// whole point of the syntax is to say "yes, I mean that other class's property".
		if (bIsVariableNode && !ExplicitOwnerName.IsEmpty())
		{
			UClass* OwnerClass = nullptr;
			const FName OwnedVar = ResolveExplicitOwnerVariable(ExplicitOwnerName, MenuName, OwnerClass);
			if (OwnedVar.IsNone())
			{
				UE_LOG(LogTemp, Error,
					TEXT("CreateNodeByKey: qualified SPAWN key '%s' — %s. Expected '<NodeClass>|<MenuName>|<OwnerClass>', e.g. 'K2Node_VariableGet|Get Jump Max Count|Character'."),
					*KeyValue,
					OwnerClass ? TEXT("the class resolved but has no such property") : TEXT("the owner class could not be resolved"));
				return FString();
			}

			// A self-owned variable does not need (and should not get) a Target pin: if the target
			// Blueprint is actually a child of the named owner, bind it as a self member instead.
			UClass* TargetClass = GetAuthoritativeClass(Blueprint->GeneratedClass ? Blueprint->GeneratedClass : Blueprint->ParentClass);
			UClass* AuthoritativeOwner = GetAuthoritativeClass(OwnerClass);
			const bool bIsSelf = TargetClass && AuthoritativeOwner && TargetClass->IsChildOf(AuthoritativeOwner);

			NewNode = MakeVariableNode(OwnedVar, bIsSelf ? nullptr : OwnerClass);
			UE_LOG(LogTemp, Log,
				TEXT("CreateNodeByKey: Bound %s variable '%s' on '%s' via qualified SPAWN key '%s'"),
				bIsSelf ? TEXT("self") : TEXT("external"), *OwnedVar.ToString(), *GetNameSafe(OwnerClass), *KeyValue);
		}

		// Item 16: a get/set for one of the target Blueprint's OWN SCS or inherited component
		// variables binds directly, bypassing the action database. The action DB does not reliably
		// register a spawner for SCS component variables (so this key returned an empty id and fell
		// through below), and any same-named spawner it does surface may belong to another Blueprint.
		// Resolve the member fully BEFORE adding a node so no failure path can leave an orphan.
		if (!NewNode && bIsVariableNode)
		{
			const FName ComponentVar = ResolveSelfComponentVariable(Blueprint, MenuName);
			if (!ComponentVar.IsNone())
			{
				NewNode = MakeVariableNode(ComponentVar, nullptr);
				UE_LOG(LogTemp, Log, TEXT("CreateNodeByKey: Bound self component variable '%s' directly for SPAWN key '%s'"), *ComponentVar.ToString(), *KeyValue);
			}
		}

		if (!NewNode)
		{
			// Item 4: the owner check applies to the single-match case too — a lone match that belongs
			// to an unrelated Blueprint must be refused, not silently bound (it was only guarded for
			// Matches.Num() > 1 before).
			if (bIsVariableNode && Matches.Num() >= 1)
			{
				// Prefer the variable whose owning class is the target Blueprint's own class or one of
				// its parents. Variable spawners are registered against the SKELETON class, so compare
				// both sides through their authoritative (persistent generated) class.
				UClass* TargetClass = GetAuthoritativeClass(Blueprint->GeneratedClass ? Blueprint->GeneratedClass : Blueprint->ParentClass);
				TArray<FString> CandidateOwners;
				for (UBlueprintNodeSpawner* Candidate : Matches)
				{
					UClass* VarOwner = nullptr;
					if (UBlueprintVariableNodeSpawner* VarSpawner = Cast<UBlueprintVariableNodeSpawner>(Candidate))
					{
						if (const FProperty* VarProp = VarSpawner->GetVarProperty())
						{
							VarOwner = VarProp->GetOwnerClass();
						}
					}
					CandidateOwners.AddUnique(VarOwner ? VarOwner->GetName() : TEXT("<local/unknown>"));

					UClass* AuthoritativeOwner = GetAuthoritativeClass(VarOwner);
					if (TargetClass && AuthoritativeOwner && TargetClass->IsChildOf(AuthoritativeOwner))
					{
						MatchSpawner = Candidate;
						break;
					}
				}

				if (!MatchSpawner)
				{
					// Issue #610: name the syntax that actually exists. This used to say "pass a fully
					// qualified key" while the key parser accepted only two components, so the advice
					// could not be followed and there was no way to express a deliberate cross-class get/set.
					UE_LOG(LogTemp, Warning,
						TEXT("CreateNodeByKey: SPAWN key '%s' matched %d variable spawner(s), none owned by '%s' or a parent (candidate owners: %s). ")
						TEXT("Refusing to bind an unrelated Blueprint's variable. Use a variable that exists on this Blueprint or its parents, or — if you ")
						TEXT("deliberately want another class's property wired through a Target pin — qualify the key with its owning class: '%s|%s|<OwnerClass>' ")
						TEXT("(e.g. '%s|%s|%s')."),
						*KeyValue, Matches.Num(), *GetNameSafe(TargetClass), *FString::Join(CandidateOwners, TEXT(", ")),
						*NodeClassName, *MenuName,
						*NodeClassName, *MenuName, CandidateOwners.Num() > 0 ? *CandidateOwners[0] : TEXT("Character"));
					return FString();
				}
			}
			else if (Matches.Num() > 0)
			{
				MatchSpawner = Matches[0];
			}

			if (!MatchSpawner)
			{
				// Issue #609: the action database has no spawner for a variable that was added moments
				// ago (add_member_variable then create_node_by_key), so the natural two-step flow failed
				// here with an empty id. Fall back to binding the Blueprint's OWN member directly — the
				// same escape the component resolver above already provides. Only reached when NOTHING
				// matched, so it cannot loosen the foreign-variable refusal, which returns above.
				if (bIsVariableNode)
				{
					const FName SelfVar = ResolveSelfMemberVariable(Blueprint, MenuName);
					if (!SelfVar.IsNone())
					{
						NewNode = MakeVariableNode(SelfVar, nullptr);
						UE_LOG(LogTemp, Log,
							TEXT("CreateNodeByKey: Bound self member variable '%s' directly for SPAWN key '%s' (no action-database spawner yet)"),
							*SelfVar.ToString(), *KeyValue);
					}
				}

				if (!NewNode)
				{
					UE_LOG(LogTemp, Error, TEXT("CreateNodeByKey: No action-database spawner matched SPAWN key '%s'"), *KeyValue);
					return FString();
				}
			}

			// MatchSpawner is null when the self-member fallback above already built the node.
			if (MatchSpawner)
			{
				NewNode = MatchSpawner->Invoke(Graph, IBlueprintNodeBinder::FBindingSet(), FVector2D(PosX, PosY));
			}
		}
	}
	else if (KeyType.Equals(TEXT("STRUCT"), ESearchCase::IgnoreCase))
	{
		// STRUCT <path> — creates a K2Node_MakeStruct typed to the given struct.
		// Accepts "/Game/X/Foo.Foo", "/Game/X/Foo" (auto-suffix), or "/Script/Engine.HitResult".
		UScriptStruct* StructType = LoadStructByPath(KeyValue);
		if (!StructType)
		{
			UE_LOG(LogTemp, Error, TEXT("CreateNodeByKey: Struct type '%s' not found"), *KeyValue);
			return FString();
		}

		UClass* MakeStructClass = FindFirstObject<UClass>(TEXT("K2Node_MakeStruct"), EFindFirstObjectOptions::ExactClass);
		if (!MakeStructClass)
		{
			UE_LOG(LogTemp, Error, TEXT("CreateNodeByKey: K2Node_MakeStruct class not found"));
			return FString();
		}

		UK2Node_MakeStruct* MakeStructNode = NewObject<UK2Node_MakeStruct>(Graph, MakeStructClass);
		MakeStructNode->StructType = StructType;
		MakeStructNode->NodePosX = PosX;
		MakeStructNode->NodePosY = PosY;
		Graph->AddNode(MakeStructNode, false, false);
		MakeStructNode->CreateNewGuid();
		MakeStructNode->PostPlacedNewNode();
		MakeStructNode->AllocateDefaultPins();
		NewNode = MakeStructNode;
	}
	else if (KeyType.Equals(TEXT("INSTANCED_STRUCT"), ESearchCase::IgnoreCase))
	{
		// INSTANCED_STRUCT <struct_path> — creates a MakeInstancedStruct function call node
		// with the wildcard Value pin pre-typed to the given struct.
		UClass* LibClass = ResolveClassByName(TEXT("BlueprintInstancedStructLibrary"));
		if (!LibClass)
		{
			UE_LOG(LogTemp, Error, TEXT("CreateNodeByKey: BlueprintInstancedStructLibrary not found"));
			return FString();
		}

		UFunction* MakeFunc = LibClass->FindFunctionByName(TEXT("MakeInstancedStruct"));
		if (!MakeFunc)
		{
			UE_LOG(LogTemp, Error, TEXT("CreateNodeByKey: MakeInstancedStruct function not found"));
			return FString();
		}

		UK2Node_CallFunction* FuncNode = NewObject<UK2Node_CallFunction>(Graph);
		FuncNode->SetFromFunction(MakeFunc);
		FuncNode->NodePosX = PosX;
		FuncNode->NodePosY = PosY;
		Graph->AddNode(FuncNode, false, false);
		FuncNode->CreateNewGuid();
		FuncNode->PostPlacedNewNode();
		FuncNode->AllocateDefaultPins();

		// Pre-type the wildcard Value pin if a struct path is provided
		if (!KeyValue.IsEmpty())
		{
			if (UScriptStruct* StructType = LoadStructByPath(KeyValue))
			{
				if (UEdGraphPin* ValuePin = FuncNode->FindPin(TEXT("Value")))
				{
					ValuePin->PinType.PinCategory = UEdGraphSchema_K2::PC_Struct;
					ValuePin->PinType.PinSubCategoryObject = StructType;
					FuncNode->ReconstructNode();
				}
			}
		}

		NewNode = FuncNode;
	}
	else
	{
		UE_LOG(LogTemp, Error, TEXT("CreateNodeByKey: Unknown key type: %s"), *KeyType);
		return FString();
	}

	if (NewNode)
	{
		FBlueprintEditorUtils::MarkBlueprintAsModified(Blueprint);
		UE_LOG(LogTemp, Log, TEXT("CreateNodeByKey: Created node with key '%s' at (%f, %f)"), *SpawnerKey, PosX, PosY);
		return NewNode->NodeGuid.ToString();
	}

	return FString();
}

// ============================================================================
// EXISTENCE CHECKS - Fast boolean checks before creation (Idempotency)
// ============================================================================

bool UBlueprintService::BlueprintExists(const FString& BlueprintPath)
{
	if (BlueprintPath.IsEmpty())
	{
		return false;
	}

	// Fast path: use DoesAssetExist which doesn't load the asset
	return UEditorAssetLibrary::DoesAssetExist(BlueprintPath);
}

bool UBlueprintService::VariableExists(const FString& BlueprintPath, const FString& VariableName)
{
	if (VariableName.IsEmpty())
	{
		return false;
	}

	UBlueprint* Blueprint = LoadBlueprint(BlueprintPath);
	if (!Blueprint)
	{
		return false;
	}

	for (const FBPVariableDescription& Var : Blueprint->NewVariables)
	{
		if (Var.VarName.ToString().Equals(VariableName, ESearchCase::IgnoreCase))
		{
			return true;
		}
	}

	return false;
}

bool UBlueprintService::FunctionExists(const FString& BlueprintPath, const FString& FunctionName)
{
	if (FunctionName.IsEmpty())
	{
		return false;
	}

	UBlueprint* Blueprint = LoadBlueprint(BlueprintPath);
	if (!Blueprint)
	{
		return false;
	}

	// Check function graphs
	for (UEdGraph* Graph : Blueprint->FunctionGraphs)
	{
		if (Graph && Graph->GetFName().ToString().Equals(FunctionName, ESearchCase::IgnoreCase))
		{
			return true;
		}
	}

	// Also check generated class for functions (including inherited/overridden)
	if (UClass* GeneratedClass = Blueprint->GeneratedClass)
	{
		if (GeneratedClass->FindFunctionByName(FName(*FunctionName)))
		{
			return true;
		}
	}

	return false;
}

bool UBlueprintService::ComponentExists(const FString& BlueprintPath, const FString& ComponentName)
{
	if (ComponentName.IsEmpty())
	{
		return false;
	}

	UBlueprint* Blueprint = LoadBlueprint(BlueprintPath);
	if (!Blueprint)
	{
		return false;
	}

	USimpleConstructionScript* SCS = Blueprint->SimpleConstructionScript;
	if (!SCS)
	{
		return false;
	}

	const TArray<USCS_Node*>& AllNodes = SCS->GetAllNodes();
	for (USCS_Node* Node : AllNodes)
	{
		if (Node && Node->GetVariableName().ToString().Equals(ComponentName, ESearchCase::IgnoreCase))
		{
			return true;
		}
	}

	return false;
}

bool UBlueprintService::LocalVariableExists(
	const FString& BlueprintPath,
	const FString& FunctionName,
	const FString& VariableName)
{
	if (FunctionName.IsEmpty() || VariableName.IsEmpty())
	{
		return false;
	}

	UBlueprint* Blueprint = LoadBlueprint(BlueprintPath);
	if (!Blueprint)
	{
		return false;
	}

	// Find the function graph
	UEdGraph* FunctionGraph = nullptr;
	for (UEdGraph* Graph : Blueprint->FunctionGraphs)
	{
		if (Graph && Graph->GetFName().ToString().Equals(FunctionName, ESearchCase::IgnoreCase))
		{
			FunctionGraph = Graph;
			break;
		}
	}

	if (!FunctionGraph)
	{
		return false;
	}

	// Get the entry node which contains local variables
	for (UEdGraphNode* Node : FunctionGraph->Nodes)
	{
		if (UK2Node_FunctionEntry* EntryNode = Cast<UK2Node_FunctionEntry>(Node))
		{
			for (const FBPVariableDescription& LocalVar : EntryNode->LocalVariables)
			{
				if (LocalVar.VarName.ToString().Equals(VariableName, ESearchCase::IgnoreCase))
				{
					return true;
				}
			}
			break;
		}
	}

	return false;
}

bool UBlueprintService::NodeExists(
	const FString& BlueprintPath,
	const FString& GraphName,
	const FString& NodeTitle)
{
	if (GraphName.IsEmpty() || NodeTitle.IsEmpty())
	{
		return false;
	}

	UBlueprint* Blueprint = LoadBlueprint(BlueprintPath);
	if (!Blueprint)
	{
		return false;
	}

	UEdGraph* Graph = FindGraph(Blueprint, GraphName);
	if (!Graph)
	{
		return false;
	}

	for (UEdGraphNode* Node : Graph->Nodes)
	{
		if (!Node)
		{
			continue;
		}

		// Check full title
		FString FullTitle = Node->GetNodeTitle(ENodeTitleType::FullTitle).ToString();
		if (FullTitle.Equals(NodeTitle, ESearchCase::IgnoreCase))
		{
			return true;
		}

		// Also check compact title (shorter version)
		FString CompactTitle = Node->GetNodeTitle(ENodeTitleType::ListView).ToString();
		if (CompactTitle.Equals(NodeTitle, ESearchCase::IgnoreCase))
		{
			return true;
		}
	}

	return false;
}

bool UBlueprintService::FunctionCallExists(
	const FString& BlueprintPath,
	const FString& GraphName,
	const FString& FunctionName)
{
	if (GraphName.IsEmpty() || FunctionName.IsEmpty())
	{
		return false;
	}

	UBlueprint* Blueprint = LoadBlueprint(BlueprintPath);
	if (!Blueprint)
	{
		return false;
	}

	UEdGraph* Graph = FindGraph(Blueprint, GraphName);
	if (!Graph)
	{
		return false;
	}

	for (UEdGraphNode* Node : Graph->Nodes)
	{
		if (UK2Node_CallFunction* CallNode = Cast<UK2Node_CallFunction>(Node))
		{
			FName FuncName = CallNode->FunctionReference.GetMemberName();
			if (FuncName.ToString().Equals(FunctionName, ESearchCase::IgnoreCase))
			{
				return true;
			}
		}
	}

	return false;
}

FString UBlueprintService::AddDelegateBindNode(
	const FString& BlueprintPath,
	const FString& GraphName,
	const FString& TargetClass,
	const FString& DelegateName,
	float PosX,
	float PosY)
{
	UBlueprint* Blueprint = LoadBlueprint(BlueprintPath);
	if (!Blueprint)
	{
		UE_LOG(LogTemp, Error, TEXT("AddDelegateBindNode: Failed to load blueprint: %s"), *BlueprintPath);
		return FString();
	}

	UEdGraph* Graph = FindGraph(Blueprint, GraphName);
	if (!Graph)
	{
		UE_LOG(LogTemp, Error, TEXT("AddDelegateBindNode: Graph '%s' not found in %s"), *GraphName, *BlueprintPath);
		return FString();
	}

	UClass* OwnerClass = nullptr;
	bool bSelfContext = false;

	if (TargetClass.IsEmpty() || TargetClass.Equals(TEXT("Self"), ESearchCase::IgnoreCase))
	{
		OwnerClass = Blueprint->GeneratedClass;
		bSelfContext = true;
	}
	else
	{
		OwnerClass = ResolveClassByName(TargetClass);
	}

	if (!OwnerClass)
	{
		UE_LOG(LogTemp, Error, TEXT("AddDelegateBindNode: Class '%s' not found"), *TargetClass);
		return FString();
	}

	FMulticastDelegateProperty* DelegateProp = nullptr;
	for (TFieldIterator<FMulticastDelegateProperty> PropIt(OwnerClass); PropIt; ++PropIt)
	{
		if (PropIt->GetName().Equals(DelegateName, ESearchCase::IgnoreCase))
		{
			DelegateProp = *PropIt;
			break;
		}
	}

	if (!DelegateProp)
	{
		UE_LOG(LogTemp, Error, TEXT("AddDelegateBindNode: Delegate '%s' not found on class '%s'"), *DelegateName, *OwnerClass->GetName());
		return FString();
	}

	UK2Node_AddDelegate* DelegateNode = NewObject<UK2Node_AddDelegate>(Graph);
	DelegateNode->SetFromProperty(DelegateProp, bSelfContext, OwnerClass);

	Graph->AddNode(DelegateNode, false, false);
	DelegateNode->CreateNewGuid();
	DelegateNode->PostPlacedNewNode();
	DelegateNode->AllocateDefaultPins();

	DelegateNode->NodePosX = PosX;
	DelegateNode->NodePosY = PosY;

	FBlueprintEditorUtils::MarkBlueprintAsModified(Blueprint);
	UE_LOG(LogTemp, Log, TEXT("AddDelegateBindNode: Added bind node for %s::%s in %s"), *OwnerClass->GetName(), *DelegateName, *GraphName);

	return DelegateNode->NodeGuid.ToString();
}

FString UBlueprintService::AddDelegateBindOnVariable(
	const FString& BlueprintPath,
	const FString& GraphName,
	const FString& VariableName,
	const FString& DelegateName,
	float PosX,
	float PosY)
{
	UBlueprint* Blueprint = LoadBlueprint(BlueprintPath);
	if (!Blueprint)
	{
		UE_LOG(LogTemp, Error, TEXT("AddDelegateBindOnVariable: Failed to load blueprint: %s"), *BlueprintPath);
		return FString();
	}

	UEdGraph* Graph = FindGraph(Blueprint, GraphName);
	if (!Graph)
	{
		UE_LOG(LogTemp, Error, TEXT("AddDelegateBindOnVariable: Graph '%s' not found in %s"), *GraphName, *BlueprintPath);
		return FString();
	}

	if (!Blueprint->GeneratedClass)
	{
		UE_LOG(LogTemp, Error, TEXT("AddDelegateBindOnVariable: Blueprint '%s' has no GeneratedClass — compile it first"), *BlueprintPath);
		return FString();
	}

	// Resolve the variable's owner class via its property on the GeneratedClass.
	FProperty* VarProperty = Blueprint->GeneratedClass->FindPropertyByName(FName(*VariableName));
	if (!VarProperty)
	{
		UE_LOG(LogTemp, Error, TEXT("AddDelegateBindOnVariable: Variable '%s' not found on %s"), *VariableName, *BlueprintPath);
		return FString();
	}

	UClass* OwnerClass = nullptr;
	if (FObjectProperty* ObjProp = CastField<FObjectProperty>(VarProperty))
	{
		OwnerClass = ObjProp->PropertyClass;
	}
	else if (FClassProperty* ClassProp = CastField<FClassProperty>(VarProperty))
	{
		OwnerClass = ClassProp->MetaClass;
	}

	if (!OwnerClass)
	{
		UE_LOG(LogTemp, Error, TEXT("AddDelegateBindOnVariable: Variable '%s' is not an object reference — cannot bind to a delegate on it"), *VariableName);
		return FString();
	}

	// Find the multicast delegate on the owner class (case-insensitive).
	FMulticastDelegateProperty* DelegateProp = nullptr;
	for (TFieldIterator<FMulticastDelegateProperty> PropIt(OwnerClass); PropIt; ++PropIt)
	{
		if (PropIt->GetName().Equals(DelegateName, ESearchCase::IgnoreCase))
		{
			DelegateProp = *PropIt;
			break;
		}
	}

	if (!DelegateProp)
	{
		UE_LOG(LogTemp, Error, TEXT("AddDelegateBindOnVariable: Delegate '%s' not found on class '%s' (from variable '%s')"), *DelegateName, *OwnerClass->GetName(), *VariableName);
		return FString();
	}

	// Create the bind node (Target is NOT self — it's the variable's class).
	UK2Node_AddDelegate* DelegateNode = NewObject<UK2Node_AddDelegate>(Graph);
	DelegateNode->SetFromProperty(DelegateProp, /*bSelfContext=*/false, OwnerClass);
	Graph->AddNode(DelegateNode, false, false);
	DelegateNode->CreateNewGuid();
	DelegateNode->PostPlacedNewNode();
	DelegateNode->AllocateDefaultPins();
	DelegateNode->NodePosX = PosX;
	DelegateNode->NodePosY = PosY;

	// Create a Get node for the variable to the left of the bind node.
	UK2Node_VariableGet* GetterNode = NewObject<UK2Node_VariableGet>(Graph);
	GetterNode->VariableReference.SetSelfMember(FName(*VariableName));
	Graph->AddNode(GetterNode, false, false);
	GetterNode->CreateNewGuid();
	GetterNode->PostPlacedNewNode();
	GetterNode->AllocateDefaultPins();
	GetterNode->NodePosX = PosX - 250.0f;
	GetterNode->NodePosY = PosY + 16.0f;

	// Wire variable output -> bind node's Target (self) pin.
	UEdGraphPin* VarOutPin = nullptr;
	for (UEdGraphPin* Pin : GetterNode->Pins)
	{
		if (Pin && Pin->Direction == EGPD_Output)
		{
			VarOutPin = Pin;
			break;
		}
	}

	UEdGraphPin* SelfPin = DelegateNode->FindPin(UEdGraphSchema_K2::PN_Self, EGPD_Input);
	if (!SelfPin)
	{
		// Fallback: first input object pin (some delegate node variants name it differently).
		for (UEdGraphPin* Pin : DelegateNode->Pins)
		{
			if (Pin && Pin->Direction == EGPD_Input && Pin->PinType.PinCategory == UEdGraphSchema_K2::PC_Object)
			{
				SelfPin = Pin;
				break;
			}
		}
	}

	if (VarOutPin && SelfPin)
	{
		const UEdGraphSchema* Schema = Graph->GetSchema();
		Schema->TryCreateConnection(VarOutPin, SelfPin);
	}
	else
	{
		UE_LOG(LogTemp, Warning, TEXT("AddDelegateBindOnVariable: Created nodes but could not auto-wire Target pin for %s::%s (var pin: %s, self pin: %s)"),
			*OwnerClass->GetName(), *DelegateName,
			VarOutPin ? TEXT("ok") : TEXT("missing"),
			SelfPin ? TEXT("ok") : TEXT("missing"));
	}

	FBlueprintEditorUtils::MarkBlueprintAsModified(Blueprint);
	UE_LOG(LogTemp, Log, TEXT("AddDelegateBindOnVariable: %s::%s bound via variable '%s' in %s — bind=%s, getter=%s"),
		*OwnerClass->GetName(), *DelegateName, *VariableName, *GraphName,
		*DelegateNode->NodeGuid.ToString(), *GetterNode->NodeGuid.ToString());

	return DelegateNode->NodeGuid.ToString();
}

FString UBlueprintService::AddCreateDelegateNode(
	const FString& BlueprintPath,
	const FString& GraphName,
	const FString& FunctionName,
	float PosX,
	float PosY)
{
	UBlueprint* Blueprint = LoadBlueprint(BlueprintPath);
	if (!Blueprint)
	{
		UE_LOG(LogTemp, Error, TEXT("AddCreateDelegateNode: Failed to load blueprint: %s"), *BlueprintPath);
		return FString();
	}

	UEdGraph* Graph = FindGraph(Blueprint, GraphName);
	if (!Graph)
	{
		UE_LOG(LogTemp, Error, TEXT("AddCreateDelegateNode: Graph '%s' not found in %s"), *GraphName, *BlueprintPath);
		return FString();
	}

	UK2Node_CreateDelegate* Node = NewObject<UK2Node_CreateDelegate>(Graph);
	Node->SelectedFunctionName = FName(*FunctionName);

	Graph->AddNode(Node, false, false);
	Node->CreateNewGuid();
	Node->PostPlacedNewNode();
	Node->AllocateDefaultPins();

	Node->NodePosX = PosX;
	Node->NodePosY = PosY;

	FBlueprintEditorUtils::MarkBlueprintAsModified(Blueprint);
	UE_LOG(LogTemp, Log, TEXT("AddCreateDelegateNode: Created delegate node for function '%s' in %s"), *FunctionName, *GraphName);

	return Node->NodeGuid.ToString();
}

// ============================================================================
// FUNCTION OVERRIDES
// ============================================================================

TArray<FOverridableFunctionInfo> UBlueprintService::ListOverridableFunctions(const FString& BlueprintPath)
{
	TArray<FOverridableFunctionInfo> Result;

	UBlueprint* Blueprint = LoadBlueprint(BlueprintPath);
	if (!Blueprint || !Blueprint->ParentClass)
	{
		return Result;
	}

	TSet<FName> ExistingGraphNames;
	for (UEdGraph* Graph : Blueprint->FunctionGraphs)
	{
		if (Graph)
		{
			ExistingGraphNames.Add(Graph->GetFName());
		}
	}

	for (UClass* Class = Blueprint->ParentClass; Class && Class != UObject::StaticClass(); Class = Class->GetSuperClass())
	{
		for (TFieldIterator<UFunction> FuncIt(Class, EFieldIterationFlags::None); FuncIt; ++FuncIt)
		{
			UFunction* Func = *FuncIt;
			if (!Func)
			{
				continue;
			}

			if (Func->GetOwnerClass() != Class)
			{
				continue;
			}

			if (!Func->HasAnyFunctionFlags(FUNC_BlueprintEvent))
			{
				continue;
			}

			const bool bIsNativeEvent = Func->HasAnyFunctionFlags(FUNC_Native);
			FProperty* RetProp = Func->GetReturnProperty();
			const bool bHasReturnValue = (RetProp != nullptr);
			const bool bIsEventStyle = !bHasReturnValue && Func->HasAnyFunctionFlags(FUNC_Event);

			bool bAlreadyOverridden = ExistingGraphNames.Contains(Func->GetFName());
			if (!bAlreadyOverridden && bIsEventStyle)
			{
				for (UEdGraph* UberGraph : Blueprint->UbergraphPages)
				{
					if (!UberGraph)
					{
						continue;
					}

					for (UEdGraphNode* Node : UberGraph->Nodes)
					{
						if (UK2Node_Event* EventNode = Cast<UK2Node_Event>(Node))
						{
							if (EventNode->EventReference.GetMemberName() == Func->GetFName())
							{
								bAlreadyOverridden = true;
								break;
							}
						}
					}

					if (bAlreadyOverridden)
					{
						break;
					}
				}
			}

			FOverridableFunctionInfo Info;
			Info.FunctionName = Func->GetName();
			Info.OwnerClass = Class->GetName();
			Info.bIsNativeEvent = bIsNativeEvent;
			Info.bIsEventStyle = bIsEventStyle;
			Info.bAlreadyOverridden = bAlreadyOverridden;
			Info.ReturnType = RetProp ? RetProp->GetCPPType() : TEXT("void");

			for (TFieldIterator<FProperty> PropIt(Func); PropIt && PropIt->HasAnyPropertyFlags(CPF_Parm); ++PropIt)
			{
				if (PropIt->HasAnyPropertyFlags(CPF_ReturnParm))
				{
					continue;
				}

				Info.Parameters.Add(FString::Printf(TEXT("%s:%s"), *PropIt->GetName(), *PropIt->GetCPPType()));
			}

			Result.Add(Info);
		}
	}

	return Result;
}

bool UBlueprintService::OverrideFunction(const FString& BlueprintPath, const FString& FunctionName)
{
	if (FunctionName.IsEmpty())
	{
		UE_LOG(LogTemp, Error, TEXT("OverrideFunction: FunctionName is empty"));
		return false;
	}

	UBlueprint* Blueprint = LoadBlueprint(BlueprintPath);
	if (!Blueprint || !Blueprint->ParentClass)
	{
		UE_LOG(LogTemp, Error, TEXT("OverrideFunction: Failed to load blueprint or no parent class: %s"), *BlueprintPath);
		return false;
	}

	for (UEdGraph* Graph : Blueprint->FunctionGraphs)
	{
		if (Graph && Graph->GetName().Equals(FunctionName, ESearchCase::IgnoreCase))
		{
			UE_LOG(LogTemp, Log, TEXT("OverrideFunction: '%s' already overridden in %s"), *FunctionName, *BlueprintPath);
			return true;
		}
	}

	UFunction* TargetFunc = nullptr;
	UClass* FuncOwnerClass = nullptr;
	for (UClass* Class = Blueprint->ParentClass; Class && Class != UObject::StaticClass(); Class = Class->GetSuperClass())
	{
		UFunction* Found = Class->FindFunctionByName(FName(*FunctionName), EIncludeSuperFlag::ExcludeSuper);
		if (Found)
		{
			TargetFunc = Found;
			FuncOwnerClass = Class;
			break;
		}
	}

	// Interface functions live in ImplementedInterfaces, not the parent-class chain. Scan the
	// implemented interfaces so a function declared on an interface the Blueprint implements can be
	// overridden the same way an inherited event/function is.
	const FBPInterfaceDescription* InterfaceDesc = nullptr;
	if (!TargetFunc)
	{
		for (const FBPInterfaceDescription& Intf : Blueprint->ImplementedInterfaces)
		{
			if (!Intf.Interface)
			{
				continue;
			}
			if (UFunction* Found = Intf.Interface->FindFunctionByName(FName(*FunctionName), EIncludeSuperFlag::IncludeSuper))
			{
				TargetFunc = Found;
				FuncOwnerClass = Intf.Interface;
				InterfaceDesc = &Intf;
				break;
			}
		}
	}

	if (!TargetFunc)
	{
		UE_LOG(LogTemp, Error, TEXT("OverrideFunction: '%s' not found in parent hierarchy or implemented interfaces of %s"), *FunctionName, *BlueprintPath);
		return false;
	}

	// Interface functions take a dedicated path: a void one is an event node in the EventGraph
	// (exactly like create_node_by_key's "EVENT <Iface>_C::<Fn>"), a return-valued one is
	// materialised as a function graph when the interface is added, so we surface that existing graph.
	// The FUNC_BlueprintEvent gate below does not apply to interface functions.
	if (InterfaceDesc)
	{
		const FString FallbackKey = FString::Printf(TEXT("EVENT %s::%s"), *FuncOwnerClass->GetName(), *FunctionName);
		const bool bInterfaceHasReturn = (TargetFunc->GetReturnProperty() != nullptr);

		if (!bInterfaceHasReturn)
		{
			UEdGraph* EventGraph = FindGraph(Blueprint, TEXT("EventGraph"));
			if (!EventGraph && Blueprint->UbergraphPages.Num() > 0)
			{
				EventGraph = Blueprint->UbergraphPages[0];
			}
			if (!EventGraph)
			{
				UE_LOG(LogTemp, Error, TEXT("OverrideFunction: EventGraph not found in %s (fallback: create_node_by_key with key '%s')"), *BlueprintPath, *FallbackKey);
				return false;
			}

			// Idempotent — an interface event can exist only once.
			for (UEdGraphNode* Node : EventGraph->Nodes)
			{
				if (UK2Node_Event* EventNode = Cast<UK2Node_Event>(Node))
				{
					if (EventNode->EventReference.GetMemberName().ToString().Equals(FunctionName, ESearchCase::IgnoreCase))
					{
						UE_LOG(LogTemp, Log, TEXT("OverrideFunction: Interface event '%s' already exists in EventGraph of %s"), *FunctionName, *BlueprintPath);
						return true;
					}
				}
			}

			UK2Node_Event* EventNode = NewObject<UK2Node_Event>(EventGraph);
			EventNode->EventReference.SetExternalMember(FName(*FunctionName), FuncOwnerClass);
			EventNode->bOverrideFunction = true;
			EventGraph->AddNode(EventNode, false, false);
			EventNode->CreateNewGuid();
			EventNode->PostPlacedNewNode();
			EventNode->AllocateDefaultPins();
			FBlueprintEditorUtils::MarkBlueprintAsStructurallyModified(Blueprint);
			UE_LOG(LogTemp, Log, TEXT("OverrideFunction: Added interface event node '%s' (%s) to EventGraph of %s"), *FunctionName, *FuncOwnerClass->GetName(), *BlueprintPath);
			return true;
		}

		// Return-valued interface function: its implementation graph is auto-materialised in
		// ImplementedInterfaces[i].Graphs when the interface is added. Return it if present.
		for (UEdGraph* Graph : InterfaceDesc->Graphs)
		{
			if (Graph && Graph->GetName().Equals(FunctionName, ESearchCase::IgnoreCase))
			{
				UE_LOG(LogTemp, Log, TEXT("OverrideFunction: Interface function graph '%s' is available on %s"), *FunctionName, *BlueprintPath);
				return true;
			}
		}

		UE_LOG(LogTemp, Error, TEXT("OverrideFunction: return-valued interface function '%s' has no materialised graph on %s (re-add the interface, or drive the event directly with key '%s')"), *FunctionName, *BlueprintPath, *FallbackKey);
		return false;
	}

	if (!TargetFunc->HasAnyFunctionFlags(FUNC_BlueprintEvent))
	{
		UE_LOG(LogTemp, Error, TEXT("OverrideFunction: '%s' is not a BlueprintEvent (not overridable)"), *FunctionName);
		return false;
	}

	const bool bHasReturnValue = (TargetFunc->GetReturnProperty() != nullptr);
	if (!bHasReturnValue && TargetFunc->HasAnyFunctionFlags(FUNC_Event))
	{
		UEdGraph* EventGraph = FindGraph(Blueprint, TEXT("EventGraph"));
		if (!EventGraph && Blueprint->UbergraphPages.Num() > 0)
		{
			EventGraph = Blueprint->UbergraphPages[0];
		}

		if (!EventGraph)
		{
			UE_LOG(LogTemp, Error, TEXT("OverrideFunction: EventGraph not found in %s"), *BlueprintPath);
			return false;
		}

		for (UEdGraphNode* Node : EventGraph->Nodes)
		{
			if (UK2Node_Event* EventNode = Cast<UK2Node_Event>(Node))
			{
				if (EventNode->EventReference.GetMemberName().ToString().Equals(FunctionName, ESearchCase::IgnoreCase))
				{
					UE_LOG(LogTemp, Log, TEXT("OverrideFunction: Event node '%s' already exists in EventGraph of %s"), *FunctionName, *BlueprintPath);
					return true;
				}
			}
		}

		UK2Node_Event* EventNode = NewObject<UK2Node_Event>(EventGraph);
		EventNode->EventReference.SetExternalMember(FName(*FunctionName), FuncOwnerClass);
		EventNode->bOverrideFunction = true;

		EventGraph->AddNode(EventNode, false, false);
		EventNode->CreateNewGuid();
		EventNode->PostPlacedNewNode();
		EventNode->AllocateDefaultPins();

		FBlueprintEditorUtils::MarkBlueprintAsStructurallyModified(Blueprint);
		UE_LOG(LogTemp, Log, TEXT("OverrideFunction: Added event node '%s' to EventGraph of %s"), *FunctionName, *BlueprintPath);
		return true;
	}

	UEdGraph* NewGraph = FBlueprintEditorUtils::CreateNewGraph(
		Blueprint,
		FName(*FunctionName),
		UEdGraph::StaticClass(),
		UEdGraphSchema_K2::StaticClass()
	);

	if (!NewGraph)
	{
		UE_LOG(LogTemp, Error, TEXT("OverrideFunction: Failed to create graph for '%s'"), *FunctionName);
		return false;
	}

	FBlueprintEditorUtils::AddFunctionGraph<UClass>(Blueprint, NewGraph, false, FuncOwnerClass);
	FBlueprintEditorUtils::MarkBlueprintAsStructurallyModified(Blueprint);

	UE_LOG(LogTemp, Log, TEXT("OverrideFunction: Created override function graph '%s' in %s"), *FunctionName, *BlueprintPath);
	return true;
}

FString UBlueprintService::CreateFunctionGraph(const FString& BlueprintPath, const FString& FunctionName, bool bIsPure)
{
	// Issue #607: nothing exposed function-graph CREATION — override_function could only override an
	// EXISTING inherited/interface function, so a Blueprint Interface (which is defined entirely by
	// its function graphs) could never be authored from Python at all, and a plain Blueprint could
	// not gain a new function. The engine call used below is the same one OverrideFunction and the
	// plugin's own test fixtures already use; this just makes it reachable.
	UBlueprint* Blueprint = LoadBlueprint(BlueprintPath);
	if (!Blueprint)
	{
		UE_LOG(LogTemp, Error, TEXT("CreateFunctionGraph: Failed to load blueprint: %s"), *BlueprintPath);
		return FString();
	}

	const FString Trimmed = FunctionName.TrimStartAndEnd();
	if (Trimmed.IsEmpty())
	{
		UE_LOG(LogTemp, Error, TEXT("CreateFunctionGraph: function name is empty (%s)"), *BlueprintPath);
		return FString();
	}

	// Refuse anything that is not a plain identifier — a name with spaces or punctuation produces a
	// graph the compiler cannot emit a function for, which fails later and far from the cause.
	for (int32 i = 0; i < Trimmed.Len(); ++i)
	{
		const TCHAR Ch = Trimmed[i];
		const bool bValid = FChar::IsAlpha(Ch) || Ch == TEXT('_') || (i > 0 && FChar::IsDigit(Ch));
		if (!bValid)
		{
			UE_LOG(LogTemp, Error,
				TEXT("CreateFunctionGraph: '%s' is not a valid function name — use letters, digits and underscore, starting with a letter or underscore"),
				*Trimmed);
			return FString();
		}
	}

	// Don't collide with an existing graph of any kind (function, macro, event graph, interface).
	if (ResolveBlueprintGraph(Blueprint, Trimmed))
	{
		UE_LOG(LogTemp, Error, TEXT("CreateFunctionGraph: a graph named '%s' already exists in %s"), *Trimmed, *BlueprintPath);
		return FString();
	}

	// Nor with a function the Blueprint already inherits — that is override_function's job, and
	// creating a same-named new graph would shadow it and produce a duplicate-function compile error.
	if (UClass* ParentClass = Blueprint->ParentClass)
	{
		if (ParentClass->FindFunctionByName(FName(*Trimmed), EIncludeSuperFlag::IncludeSuper))
		{
			UE_LOG(LogTemp, Error,
				TEXT("CreateFunctionGraph: '%s' already exists on the parent hierarchy of %s — use override_function instead"),
				*Trimmed, *BlueprintPath);
			return FString();
		}
	}

	UEdGraph* NewGraph = FBlueprintEditorUtils::CreateNewGraph(
		Blueprint,
		FName(*Trimmed),
		UEdGraph::StaticClass(),
		UEdGraphSchema_K2::StaticClass()
	);

	if (!NewGraph)
	{
		UE_LOG(LogTemp, Error, TEXT("CreateFunctionGraph: Failed to create graph '%s' in %s"), *Trimmed, *BlueprintPath);
		return FString();
	}

	// bIsUserCreated=true gives the graph the user-function treatment (entry node, editable
	// signature); the null owner class means "this Blueprint's own function", not an override.
	FBlueprintEditorUtils::AddFunctionGraph<UClass>(Blueprint, NewGraph, /*bIsUserCreated*/ true, (UClass*)nullptr);

	if (bIsPure)
	{
		// Pure is a flag on the entry node, which AddFunctionGraph has just created.
		TArray<UK2Node_FunctionEntry*> EntryNodes;
		NewGraph->GetNodesOfClass<UK2Node_FunctionEntry>(EntryNodes);
		if (EntryNodes.Num() > 0 && EntryNodes[0])
		{
			EntryNodes[0]->AddExtraFlags(FUNC_BlueprintPure);
		}
		else
		{
			UE_LOG(LogTemp, Warning,
				TEXT("CreateFunctionGraph: created '%s' but found no entry node to mark pure; it is an impure function"),
				*Trimmed);
		}
	}

	FBlueprintEditorUtils::MarkBlueprintAsStructurallyModified(Blueprint);

	UE_LOG(LogTemp, Log, TEXT("CreateFunctionGraph: created %s function graph '%s' in %s"),
		bIsPure ? TEXT("pure") : TEXT("impure"), *Trimmed, *BlueprintPath);
	return NewGraph->GetName();
}

bool UBlueprintService::RefreshBlueprintEditor(const FString& BlueprintPath)
{
	UBlueprint* Blueprint = LoadBlueprint(BlueprintPath);
	if (!Blueprint)
	{
		UE_LOG(LogTemp, Error, TEXT("RefreshBlueprintEditor: Failed to load blueprint: %s"), *BlueprintPath);
		return false;
	}

	UAssetEditorSubsystem* AssetEditorSubsystem = GEditor ? GEditor->GetEditorSubsystem<UAssetEditorSubsystem>() : nullptr;
	if (!AssetEditorSubsystem)
	{
		UE_LOG(LogTemp, Warning, TEXT("RefreshBlueprintEditor: AssetEditorSubsystem not available"));
		return false;
	}

	IAssetEditorInstance* EditorInstance = AssetEditorSubsystem->FindEditorForAsset(Blueprint, /*bFocusIfOpen=*/false);
	if (!EditorInstance)
	{
		UE_LOG(LogTemp, Log, TEXT("RefreshBlueprintEditor: Blueprint '%s' has no editor open — nothing to refresh"), *BlueprintPath);
		return false;
	}

	// Rebuild node state on the Blueprint itself, then ask the open editor to redraw so the SCS
	// viewport re-runs the construction script.
	FBlueprintEditorUtils::RefreshAllNodes(Blueprint);

	if (EditorInstance->GetEditorName() == FName(TEXT("BlueprintEditor"))
		|| EditorInstance->GetEditorName() == FName(TEXT("WidgetBlueprintEditor"))
		|| EditorInstance->GetEditorName() == FName(TEXT("AnimationBlueprintEditor")))
	{
		FBlueprintEditor* BlueprintEditor = static_cast<FBlueprintEditor*>(EditorInstance);
		BlueprintEditor->RefreshEditors();
	}

	UE_LOG(LogTemp, Log, TEXT("RefreshBlueprintEditor: refreshed open editor for '%s'"), *BlueprintPath);
	return true;
}

namespace
{
	// The channels a Blueprint component may name: the 8 engine channels and the 18 game channels.
	// ECC_EngineTraceChannel1..6 are reserved for the engine and never offered.
	bool IsUserFacingCollisionChannel(int32 Index)
	{
		return (Index >= static_cast<int32>(ECC_WorldStatic) && Index <= static_cast<int32>(ECC_Destructible))
			|| (Index >= static_cast<int32>(ECC_GameTraceChannel1) && Index <= static_cast<int32>(ECC_GameTraceChannel18));
	}

	// The name the project knows a channel by: the configured Name for a custom channel
	// (DefaultEngine.ini +DefaultChannelResponses=(...,Name="Weapon")), else the enum name without
	// its ECC_ prefix (an unconfigured custom channel reads "GameTraceChannel4").
	FString CollisionChannelDisplayName(int32 Index)
	{
		if (const UCollisionProfile* Profile = UCollisionProfile::Get())
		{
			const FName Name = Profile->ReturnChannelNameFromContainerIndex(Index);
			if (!Name.IsNone())
			{
				return Name.ToString();
			}
		}
		FString EnumName = StaticEnum<ECollisionChannel>()->GetNameStringByValue(Index);
		EnumName.RemoveFromStart(TEXT("ECC_"));
		return EnumName;
	}

	// Resolve a collision channel name for set_collision_settings (ChannelResponses keys and
	// ObjectType). Case-insensitive. Accepts the engine channel names ("WorldStatic".."Destructible"),
	// a project's configured custom channel names (read from UCollisionProfile at call time, with or
	// without spaces or an "ECC_" prefix), and the raw enum names "ECC_WorldStatic".."ECC_Destructible"
	// and "ECC_GameTraceChannel1".."ECC_GameTraceChannel18".
	bool ResolveCollisionChannel(const FString& InName, ECollisionChannel& OutChannel)
	{
		FString Name = InName.TrimStartAndEnd();
		if (Name.IsEmpty())
		{
			return false;
		}

		// Raw enum spelling: ECC_WorldStatic, ECC_GameTraceChannel4, ...
		if (const UEnum* ChannelEnum = StaticEnum<ECollisionChannel>())
		{
			for (int32 EnumIndex = 0; EnumIndex < ChannelEnum->NumEnums(); ++EnumIndex)
			{
				const int32 Value = static_cast<int32>(ChannelEnum->GetValueByIndex(EnumIndex));
				if (IsUserFacingCollisionChannel(Value)
					&& ChannelEnum->GetNameStringByIndex(EnumIndex).Equals(Name, ESearchCase::IgnoreCase))
				{
					OutChannel = static_cast<ECollisionChannel>(Value);
					return true;
				}
			}
		}

		// Display / configured names, with or without spaces and with or without an ECC_ prefix
		// (the engine's script name for a custom channel is "ECC_" + the name with spaces removed).
		Name.RemoveFromStart(TEXT("ECC_"), ESearchCase::IgnoreCase);
		const FString Compact = Name.Replace(TEXT(" "), TEXT(""));
		for (int32 Index = 0; Index <= static_cast<int32>(ECC_GameTraceChannel18); ++Index)
		{
			if (!IsUserFacingCollisionChannel(Index))
			{
				continue;
			}
			const FString DisplayName = CollisionChannelDisplayName(Index);
			if (DisplayName.Equals(Name, ESearchCase::IgnoreCase)
				|| DisplayName.Replace(TEXT(" "), TEXT("")).Equals(Compact, ESearchCase::IgnoreCase))
			{
				OutChannel = static_cast<ECollisionChannel>(Index);
				return true;
			}
		}
		return false;
	}

	// Every accepted channel name, for the refusal message.
	FString DescribeValidCollisionChannels()
	{
		TArray<FString> Names;
		for (int32 Index = 0; Index <= static_cast<int32>(ECC_GameTraceChannel18); ++Index)
		{
			if (IsUserFacingCollisionChannel(Index))
			{
				Names.Add(CollisionChannelDisplayName(Index));
			}
		}
		return FString::Join(Names, TEXT(", ")) + TEXT(" (or the raw enum names ECC_WorldStatic..ECC_Destructible, ECC_GameTraceChannel1..18)");
	}
}

bool UBlueprintService::SetCollisionSettings(
	const FString& BlueprintPath,
	const FString& ComponentName,
	const FString& CollisionEnabled,
	const FString& ObjectType,
	const FString& CollisionProfile,
	const TMap<FString, FString>& ChannelResponses)
{
	UBlueprint* Blueprint = LoadBlueprint(BlueprintPath);
	if (!Blueprint)
	{
		UE_LOG(LogTemp, Error, TEXT("SetCollisionSettings: Failed to load blueprint: %s"), *BlueprintPath);
		return false;
	}

	UActorComponent* Component = FindComponentTemplate(Blueprint, ComponentName);
	if (!Component)
	{
		UE_LOG(LogTemp, Warning, TEXT("SetCollisionSettings: Component '%s' not found in %s"), *ComponentName, *BlueprintPath);
		return false;
	}

	UPrimitiveComponent* PrimComp = Cast<UPrimitiveComponent>(Component);
	if (!PrimComp)
	{
		UE_LOG(LogTemp, Error, TEXT("SetCollisionSettings: '%s' is not a UPrimitiveComponent (type: %s)"),
			*ComponentName, *Component->GetClass()->GetName());
		return false;
	}

	// Channel names resolve through UCollisionProfile, so a project's custom channel names
	// ("Weapon", "Projectile") and the raw ECC_GameTraceChannelN spellings work alongside the
	// engine names. Validate every input BEFORE touching the template: an unknown channel, response
	// or CollisionEnabled value is a refusal with nothing written, never a silent default (which the
	// propagation below would then copy onto every untouched placed actor).
	ECollisionChannel ParsedObjectType = ECC_WorldStatic;
	if (!ObjectType.IsEmpty() && !ResolveCollisionChannel(ObjectType, ParsedObjectType))
	{
		UE_LOG(LogTemp, Error, TEXT("SetCollisionSettings: Unknown ObjectType '%s'. Valid channels: %s"),
			*ObjectType, *DescribeValidCollisionChannels());
		return false;
	}

	// Response string -> ECollisionResponse; false for anything but Ignore/Overlap/Block.
	auto ParseResponse = [](const FString& S, ECollisionResponse& Out) -> bool
	{
		if (S.Equals(TEXT("Ignore"),  ESearchCase::IgnoreCase)) { Out = ECR_Ignore;  return true; }
		if (S.Equals(TEXT("Overlap"), ESearchCase::IgnoreCase)) { Out = ECR_Overlap; return true; }
		if (S.Equals(TEXT("Block"),   ESearchCase::IgnoreCase)) { Out = ECR_Block;   return true; }
		return false;
	};

	TArray<TTuple<ECollisionChannel, FString, ECollisionResponse>> ParsedChannels;
	for (const TPair<FString, FString>& Pair : ChannelResponses)
	{
		ECollisionChannel Channel = ECC_WorldStatic;
		if (!ResolveCollisionChannel(Pair.Key, Channel))
		{
			UE_LOG(LogTemp, Error, TEXT("SetCollisionSettings: Unknown channel '%s'. Valid channels: %s"),
				*Pair.Key, *DescribeValidCollisionChannels());
			return false;
		}
		ECollisionResponse Response = ECR_Ignore;
		if (!ParseResponse(Pair.Value, Response))
		{
			UE_LOG(LogTemp, Error, TEXT("SetCollisionSettings: Unknown response '%s' for channel '%s', expected Ignore/Overlap/Block"),
				*Pair.Value, *Pair.Key);
			return false;
		}
		ParsedChannels.Emplace(Channel, Pair.Key, Response);
	}

	ECollisionEnabled::Type ParsedEnabled = ECollisionEnabled::QueryAndPhysics;
	if (!CollisionEnabled.IsEmpty())
	{
		if      (CollisionEnabled.Equals(TEXT("NoCollision"),     ESearchCase::IgnoreCase)) ParsedEnabled = ECollisionEnabled::NoCollision;
		else if (CollisionEnabled.Equals(TEXT("QueryOnly"),       ESearchCase::IgnoreCase)) ParsedEnabled = ECollisionEnabled::QueryOnly;
		else if (CollisionEnabled.Equals(TEXT("PhysicsOnly"),     ESearchCase::IgnoreCase)) ParsedEnabled = ECollisionEnabled::PhysicsOnly;
		else if (CollisionEnabled.Equals(TEXT("QueryAndPhysics"), ESearchCase::IgnoreCase)) ParsedEnabled = ECollisionEnabled::QueryAndPhysics;
		else
		{
			UE_LOG(LogTemp, Error, TEXT("SetCollisionSettings: Unknown CollisionEnabled value '%s', expected NoCollision/QueryOnly/PhysicsOnly/QueryAndPhysics"), *CollisionEnabled);
			return false;
		}
	}

	// The template's collision state before this call. Placed instances still holding exactly
	// these values have not overridden them, and get the new values below (the details panel's
	// rule, FComponentEditorUtils::PropagateDefaultValueChange).
	const FName OldProfileName = PrimComp->BodyInstance.GetCollisionProfileName();
	const ECollisionEnabled::Type OldEnabled = PrimComp->BodyInstance.GetCollisionEnabled(/*bCheckOwner*/ false);
	const ECollisionChannel OldObjectType = PrimComp->BodyInstance.GetObjectType();
	const FCollisionResponseContainer OldResponses = PrimComp->BodyInstance.GetResponseToChannels();

	Blueprint->Modify();
	PrimComp->Modify();

	// Set collision profile first — this resets the response table according to the profile.
	// Set it before individual channel overrides so "Custom" + per-channel responses works correctly.
	if (!CollisionProfile.IsEmpty())
	{
		PrimComp->BodyInstance.SetCollisionProfileName(FName(*CollisionProfile));
		UE_LOG(LogTemp, Log, TEXT("SetCollisionSettings: '%s' CollisionProfile = '%s'"), *ComponentName, *CollisionProfile);
	}

	// Set collision enabled type
	if (!CollisionEnabled.IsEmpty())
	{
		PrimComp->BodyInstance.SetCollisionEnabled(ParsedEnabled);
		UE_LOG(LogTemp, Log, TEXT("SetCollisionSettings: '%s' CollisionEnabled = '%s'"), *ComponentName, *CollisionEnabled);
	}

	// Set object type (what collision channel this component occupies)
	if (!ObjectType.IsEmpty())
	{
		PrimComp->BodyInstance.SetObjectType(ParsedObjectType);
		UE_LOG(LogTemp, Log, TEXT("SetCollisionSettings: '%s' ObjectType = '%s'"), *ComponentName, *ObjectType);
	}

	// Set per-channel collision responses
	for (const TTuple<ECollisionChannel, FString, ECollisionResponse>& Parsed : ParsedChannels)
	{
		PrimComp->BodyInstance.SetResponseToChannel(Parsed.Get<0>(), Parsed.Get<2>());
		UE_LOG(LogTemp, Log, TEXT("SetCollisionSettings: '%s' channel '%s' = '%s'"), *ComponentName, *Parsed.Get<1>(), *ChannelResponses.FindChecked(Parsed.Get<1>()));
	}

	// Propagate to archetype instances (components of placed actors, child-Blueprint templates)
	// that have not overridden the old value. Without this the compile below reinstances placed
	// actors with their OLD collision: the instance-data cache serializes each component against
	// its (already updated) archetype, so the stale value reads as a per-instance override.
	{
		const FName NewProfileName = PrimComp->BodyInstance.GetCollisionProfileName();
		const ECollisionEnabled::Type NewEnabled = PrimComp->BodyInstance.GetCollisionEnabled(/*bCheckOwner*/ false);
		const ECollisionChannel NewObjectType = PrimComp->BodyInstance.GetObjectType();
		const FCollisionResponseContainer NewResponses = PrimComp->BodyInstance.GetResponseToChannels();

		int32 NumPropagated = 0;
		if (PrimComp->HasAnyFlags(RF_ArchetypeObject))
		{
			TArray<UObject*> ArchetypeInstances;
			PrimComp->GetArchetypeInstances(ArchetypeInstances);
			for (UObject* InstanceObject : ArchetypeInstances)
			{
				UPrimitiveComponent* Instance = Cast<UPrimitiveComponent>(InstanceObject);
				if (!IsValid(Instance))
				{
					continue;
				}

				// Compare every field against the OLD template value before writing any of them:
				// a profile write rewrites the other three on the instance.
				const bool bProfileMatches = Instance->BodyInstance.GetCollisionProfileName() == OldProfileName;
				const bool bEnabledMatches = Instance->BodyInstance.GetCollisionEnabled(/*bCheckOwner*/ false) == OldEnabled;
				const bool bObjectTypeMatches = Instance->BodyInstance.GetObjectType() == OldObjectType;
				const bool bResponsesMatch = Instance->BodyInstance.GetResponseToChannels() == OldResponses;

				// "Custom" is never written directly: on an instance it rebuilds the response table
				// from the instance's stale custom-response array. The response write below sets it.
				const bool bWriteProfile = bProfileMatches && NewProfileName != OldProfileName
					&& NewProfileName != UCollisionProfile::CustomCollisionProfileName;
				const bool bWriteEnabled = bEnabledMatches && NewEnabled != OldEnabled;
				const bool bWriteObjectType = bObjectTypeMatches && NewObjectType != OldObjectType;
				const bool bWriteResponses = bResponsesMatch && NewResponses != OldResponses;
				if (!bWriteProfile && !bWriteEnabled && !bWriteObjectType && !bWriteResponses)
				{
					continue;
				}

				Instance->Modify();
				if (AActor* Owner = Instance->GetOwner())
				{
					Owner->Modify();
				}
				// Profile first, without overlap updates (no Blueprint overlap handlers run on editor
				// actors). A profile write already loads enabled / object type / responses from the
				// profile, so each later field is written only if the instance still differs:
				// FBodyInstance::SetObjectType and SetResponseToChannels reset the profile name to
				// "Custom" even for an unchanged value, which would turn an untouched instance into a
				// permanent override.
				if (bWriteProfile)
				{
					Instance->SetCollisionProfileName(NewProfileName, /*bUpdateOverlaps*/ false);
				}
				// Raw BodyInstance writes, not the component setters: UPrimitiveComponent's
				// SetCollisionEnabled compares against GetCollisionEnabled(bCheckOwner=true), which
				// reads NoCollision on an actor with collision disabled, and would skip the write.
				bool bWroteBody = false;
				if (bWriteEnabled && Instance->BodyInstance.GetCollisionEnabled(/*bCheckOwner*/ false) != NewEnabled)
				{
					Instance->BodyInstance.SetCollisionEnabled(NewEnabled);
					bWroteBody = true;
				}
				if (bWriteObjectType && Instance->BodyInstance.GetObjectType() != NewObjectType)
				{
					Instance->BodyInstance.SetObjectType(NewObjectType);
					bWroteBody = true;
				}
				if (bWriteResponses && Instance->BodyInstance.GetResponseToChannels() != NewResponses)
				{
					Instance->BodyInstance.SetResponseToChannels(NewResponses);
					bWroteBody = true;
				}
				if (bWroteBody && Instance->IsRegistered())
				{
					Instance->RecreatePhysicsState();
				}
				++NumPropagated;
			}
		}
		UE_LOG(LogTemp, Log, TEXT("SetCollisionSettings: propagated '%s' collision to %d instance(s) that had not overridden it"), *ComponentName, NumPropagated);
	}

	// Notify the editor so the Details panel and viewport refresh
	FPropertyChangedEvent PropertyChangedEvent(nullptr, EPropertyChangeType::ValueSet);
	PrimComp->PostEditChangeProperty(PropertyChangedEvent);
	FBlueprintEditorUtils::MarkBlueprintAsStructurallyModified(Blueprint);
	FKismetEditorUtilities::CompileBlueprint(Blueprint, EBlueprintCompileOptions::SkipSave);

	UE_LOG(LogTemp, Log, TEXT("SetCollisionSettings: Updated collision on '%s' in %s"), *ComponentName, *BlueprintPath);
	return true;
}

// ============================================================================
// BATCH GRAPH BUILDER
// ============================================================================

UEdGraphPin* UBlueprintService::ResolvePinByName(
	UEdGraphNode* Node,
	const FString& PinName,
	EEdGraphPinDirection PreferredDirection)
{
	if (!Node || PinName.IsEmpty())
	{
		return nullptr;
	}

	// Ensure pins are allocated
	if (Node->Pins.Num() == 0)
	{
		Node->AllocateDefaultPins();
	}

	// Normalise Branch node pin name aliases
	FString ResolvedName = PinName;
	if (PinName.Equals(TEXT("True"), ESearchCase::IgnoreCase))
	{
		ResolvedName = TEXT("then");
	}
	else if (PinName.Equals(TEXT("False"), ESearchCase::IgnoreCase))
	{
		ResolvedName = TEXT("else");
	}

	// 1. Exact match (case-insensitive)
	for (UEdGraphPin* Pin : Node->Pins)
	{
		if (Pin && Pin->PinName.ToString().Equals(ResolvedName, ESearchCase::IgnoreCase))
		{
			if (PreferredDirection == EGPD_MAX || Pin->Direction == PreferredDirection)
			{
				return Pin;
			}
		}
	}

	// 1b. Exact match without direction preference (if direction didn't match above)
	if (PreferredDirection != EGPD_MAX)
	{
		for (UEdGraphPin* Pin : Node->Pins)
		{
			if (Pin && Pin->PinName.ToString().Equals(ResolvedName, ESearchCase::IgnoreCase))
			{
				return Pin;
			}
		}
	}

	// 2. Alias resolution
	if (PinName.Equals(TEXT("execute"), ESearchCase::IgnoreCase) || PinName.Equals(TEXT("exec"), ESearchCase::IgnoreCase))
	{
		// First exec input pin
		for (UEdGraphPin* Pin : Node->Pins)
		{
			if (Pin && Pin->PinType.PinCategory == UEdGraphSchema_K2::PC_Exec && Pin->Direction == EGPD_Input)
			{
				return Pin;
			}
		}
	}
	else if (PinName.Equals(TEXT("then"), ESearchCase::IgnoreCase) || PinName.Equals(TEXT("output"), ESearchCase::IgnoreCase))
	{
		// First exec output pin
		for (UEdGraphPin* Pin : Node->Pins)
		{
			if (Pin && Pin->PinType.PinCategory == UEdGraphSchema_K2::PC_Exec && Pin->Direction == EGPD_Output)
			{
				return Pin;
			}
		}
	}
	else if (PinName.Equals(TEXT("value"), ESearchCase::IgnoreCase) || PinName.Equals(TEXT("result"), ESearchCase::IgnoreCase))
	{
		// First non-exec output pin
		for (UEdGraphPin* Pin : Node->Pins)
		{
			if (Pin && Pin->PinType.PinCategory != UEdGraphSchema_K2::PC_Exec && Pin->Direction == EGPD_Output)
			{
				return Pin;
			}
		}
	}

	// 3. Try display name
	for (UEdGraphPin* Pin : Node->Pins)
	{
		if (Pin && Pin->GetDisplayName().ToString().Equals(PinName, ESearchCase::IgnoreCase))
		{
			if (PreferredDirection == EGPD_MAX || Pin->Direction == PreferredDirection)
			{
				return Pin;
			}
		}
	}

	return nullptr;
}

FString UBlueprintService::GetAvailablePinNames(UEdGraphNode* Node, EEdGraphPinDirection Direction)
{
	TArray<FString> Names;
	if (Node)
	{
		for (UEdGraphPin* Pin : Node->Pins)
		{
			if (Pin && Pin->Direction == Direction)
			{
				Names.Add(Pin->PinName.ToString());
			}
		}
	}
	return FString::Join(Names, TEXT(", "));
}

UEdGraphNode* UBlueprintService::CreateNodeFromDesc(
	UBlueprint* Blueprint,
	UEdGraph* Graph,
	const FGraphNodeDesc& Desc,
	float PosX, float PosY,
	FString& OutError)
{
	const FString& Type = Desc.Type;

	// ── function_call ──
	if (Type.Equals(TEXT("function_call"), ESearchCase::IgnoreCase))
	{
		const FString* ClassName = Desc.Params.Find(TEXT("class"));
		const FString* FunctionName = Desc.Params.Find(TEXT("function"));
		if (!ClassName || !FunctionName)
		{
			OutError = FString::Printf(TEXT("Node '%s': function_call requires 'class' and 'function' params"), *Desc.Ref);
			return nullptr;
		}

		UClass* OwnerClass = ResolveClassByName(*ClassName);
		if (!OwnerClass)
		{
			OutError = FString::Printf(TEXT("Node '%s': Class '%s' not found"), *Desc.Ref, **ClassName);
			return nullptr;
		}

		UFunction* Function = OwnerClass->FindFunctionByName(**FunctionName);
		if (!Function)
		{
			// Fallback: try spawner-based resolution for display-name matching
			FBlueprintActionDatabase& ActionDB = FBlueprintActionDatabase::Get();
			const FBlueprintActionDatabase::FActionRegistry& ActionRegistry = ActionDB.GetAllActions();
			for (auto It = ActionRegistry.CreateConstIterator(); It; ++It)
			{
				if (!It->Key.ResolveObjectPtr())
				{
					continue;
				}
				for (UBlueprintNodeSpawner* Spawner : It->Value)
				{
					if (UBlueprintFunctionNodeSpawner* FuncSpawner = Cast<UBlueprintFunctionNodeSpawner>(Spawner))
					{
						const UFunction* SpawnerFunc = FuncSpawner->GetFunction();
						if (SpawnerFunc && SpawnerFunc->GetOwnerClass()->IsChildOf(OwnerClass) &&
							SpawnerFunc->GetName().Equals(*FunctionName, ESearchCase::IgnoreCase))
						{
							Function = const_cast<UFunction*>(SpawnerFunc);
							break;
						}
					}
				}
				if (Function) break;
			}
		}

		if (!Function)
		{
			OutError = FString::Printf(TEXT("Node '%s': Function '%s' not found in class '%s'"), *Desc.Ref, **FunctionName, **ClassName);
			return nullptr;
		}

		// Use correct subclass for array functions (wildcard pin type propagation)
		UK2Node_CallFunction* FuncNode;
		if (Function->HasMetaData(FBlueprintMetadata::MD_ArrayParam))
		{
			FuncNode = NewObject<UK2Node_CallArrayFunction>(Graph);
		}
		else
		{
			FuncNode = NewObject<UK2Node_CallFunction>(Graph);
		}
		FuncNode->SetFromFunction(Function);
		FuncNode->NodePosX = PosX;
		FuncNode->NodePosY = PosY;
		Graph->AddNode(FuncNode, false, false);
		FuncNode->CreateNewGuid();
		FuncNode->PostPlacedNewNode();
		FuncNode->AllocateDefaultPins();
		return FuncNode;
	}

	// ── spawner_key ──
	if (Type.Equals(TEXT("spawner_key"), ESearchCase::IgnoreCase))
	{
		const FString* Key = Desc.Params.Find(TEXT("key"));
		if (!Key)
		{
			OutError = FString::Printf(TEXT("Node '%s': spawner_key requires 'key' param"), *Desc.Ref);
			return nullptr;
		}

		FString KeyType, KeyValue;
		if (!Key->Split(TEXT(" "), &KeyType, &KeyValue))
		{
			OutError = FString::Printf(TEXT("Node '%s': Invalid spawner key format '%s'"), *Desc.Ref, **Key);
			return nullptr;
		}

		if (KeyType.Equals(TEXT("FUNC"), ESearchCase::IgnoreCase))
		{
			FString ClassName, FunctionName;
			if (!KeyValue.Split(TEXT("::"), &ClassName, &FunctionName))
			{
				OutError = FString::Printf(TEXT("Node '%s': Invalid function key format '%s'"), *Desc.Ref, *KeyValue);
				return nullptr;
			}

			UClass* OwnerClass = ResolveClassByName(ClassName);
			if (!OwnerClass)
			{
				OutError = FString::Printf(TEXT("Node '%s': Class '%s' not found"), *Desc.Ref, *ClassName);
				return nullptr;
			}

			UFunction* Function = OwnerClass->FindFunctionByName(*FunctionName);
			if (!Function)
			{
				OutError = FString::Printf(TEXT("Node '%s': Function '%s' not found in '%s'"), *Desc.Ref, *FunctionName, *ClassName);
				return nullptr;
			}

			// Use correct subclass for array functions (wildcard pin type propagation)
			UK2Node_CallFunction* FuncNode;
			if (Function->HasMetaData(FBlueprintMetadata::MD_ArrayParam))
			{
				FuncNode = NewObject<UK2Node_CallArrayFunction>(Graph);
			}
			else
			{
				FuncNode = NewObject<UK2Node_CallFunction>(Graph);
			}
			FuncNode->SetFromFunction(Function);
			FuncNode->NodePosX = PosX;
			FuncNode->NodePosY = PosY;
			Graph->AddNode(FuncNode, false, false);
			FuncNode->CreateNewGuid();
			FuncNode->PostPlacedNewNode();
			FuncNode->AllocateDefaultPins();
			return FuncNode;
		}
		else if (KeyType.Equals(TEXT("EVENT"), ESearchCase::IgnoreCase))
		{
			UBlueprintEventNodeSpawner* EventSpawner = nullptr;

			if (KeyValue.Equals(TEXT("CUSTOM"), ESearchCase::IgnoreCase) || KeyValue.StartsWith(TEXT("CUSTOM::"), ESearchCase::IgnoreCase))
			{
				FName CustomEventName = NAME_None;
				if (KeyValue.StartsWith(TEXT("CUSTOM::"), ESearchCase::IgnoreCase))
				{
					CustomEventName = FName(*KeyValue.RightChop(8));
				}
				EventSpawner = UBlueprintEventNodeSpawner::Create(UK2Node_CustomEvent::StaticClass(), CustomEventName);
			}
			else
			{
				FString ClassName, FuncName;
				if (!KeyValue.Split(TEXT("::"), &ClassName, &FuncName))
				{
					OutError = FString::Printf(TEXT("Node '%s': Invalid event key format '%s'"), *Desc.Ref, *KeyValue);
					return nullptr;
				}

				UClass* OwnerClass = ResolveClassByName(ClassName);
				if (!OwnerClass)
				{
					OutError = FString::Printf(TEXT("Node '%s': Event class '%s' not found"), *Desc.Ref, *ClassName);
					return nullptr;
				}

				UFunction* EventFunc = OwnerClass->FindFunctionByName(*FuncName);
				if (!EventFunc)
				{
					OutError = FString::Printf(TEXT("Node '%s': Event function '%s' not found in '%s'"), *Desc.Ref, *FuncName, *ClassName);
					return nullptr;
				}

				EventSpawner = UBlueprintEventNodeSpawner::Create(EventFunc);
			}

			if (!EventSpawner)
			{
				OutError = FString::Printf(TEXT("Node '%s': Failed to create event spawner"), *Desc.Ref);
				return nullptr;
			}

			UEdGraphNode* NewNode = EventSpawner->Invoke(Graph, IBlueprintNodeBinder::FBindingSet(), FVector2D(PosX, PosY));
			if (!NewNode)
			{
				OutError = FString::Printf(TEXT("Node '%s': Event spawner invoke failed"), *Desc.Ref);
			}
			return NewNode;
		}
		else if (KeyType.Equals(TEXT("NODE"), ESearchCase::IgnoreCase))
		{
			UClass* NodeClass = FindFirstObject<UClass>(*KeyValue, EFindFirstObjectOptions::ExactClass);
			if (!NodeClass || !NodeClass->IsChildOf(UEdGraphNode::StaticClass()))
			{
				OutError = FString::Printf(TEXT("Node '%s': Node class '%s' not found"), *Desc.Ref, *KeyValue);
				return nullptr;
			}

			UEdGraphNode* NewNode = NewObject<UEdGraphNode>(Graph, NodeClass);
			NewNode->NodePosX = PosX;
			NewNode->NodePosY = PosY;
			Graph->AddNode(NewNode, false, false);
			NewNode->CreateNewGuid();
			NewNode->AllocateDefaultPins();
			// Match UBlueprintNodeSpawner: placement callbacks may require allocated pins.
			NewNode->PostPlacedNewNode();
			return NewNode;
		}
		else if (KeyType.Equals(TEXT("STRUCT"), ESearchCase::IgnoreCase))
		{
			UScriptStruct* StructType = LoadStructByPath(KeyValue);
			if (!StructType)
			{
				OutError = FString::Printf(TEXT("Node '%s': Struct type '%s' not found"), *Desc.Ref, *KeyValue);
				return nullptr;
			}

			UClass* MakeStructClass = FindFirstObject<UClass>(TEXT("K2Node_MakeStruct"), EFindFirstObjectOptions::ExactClass);
			if (!MakeStructClass)
			{
				OutError = FString::Printf(TEXT("Node '%s': K2Node_MakeStruct class not found"), *Desc.Ref);
				return nullptr;
			}

			UK2Node_MakeStruct* MakeStructNode = NewObject<UK2Node_MakeStruct>(Graph, MakeStructClass);
			MakeStructNode->StructType = StructType;
			MakeStructNode->NodePosX = PosX;
			MakeStructNode->NodePosY = PosY;
			Graph->AddNode(MakeStructNode, false, false);
			MakeStructNode->CreateNewGuid();
			MakeStructNode->PostPlacedNewNode();
			MakeStructNode->AllocateDefaultPins();
			return MakeStructNode;
		}
		else if (KeyType.Equals(TEXT("INSTANCED_STRUCT"), ESearchCase::IgnoreCase))
		{
			UClass* LibClass = ResolveClassByName(TEXT("BlueprintInstancedStructLibrary"));
			UFunction* MakeFunc = LibClass ? LibClass->FindFunctionByName(TEXT("MakeInstancedStruct")) : nullptr;
			if (!MakeFunc)
			{
				OutError = FString::Printf(TEXT("Node '%s': MakeInstancedStruct not found"), *Desc.Ref);
				return nullptr;
			}

			UK2Node_CallFunction* FuncNode = NewObject<UK2Node_CallFunction>(Graph);
			FuncNode->SetFromFunction(MakeFunc);
			FuncNode->NodePosX = PosX;
			FuncNode->NodePosY = PosY;
			Graph->AddNode(FuncNode, false, false);
			FuncNode->CreateNewGuid();
			FuncNode->PostPlacedNewNode();
			FuncNode->AllocateDefaultPins();

			if (!KeyValue.IsEmpty())
			{
				if (UScriptStruct* StructType = LoadStructByPath(KeyValue))
				{
					if (UEdGraphPin* ValuePin = FuncNode->FindPin(TEXT("Value")))
					{
						ValuePin->PinType.PinCategory = UEdGraphSchema_K2::PC_Struct;
						ValuePin->PinType.PinSubCategoryObject = StructType;
						FuncNode->ReconstructNode();
					}
				}
			}

			return FuncNode;
		}

		OutError = FString::Printf(TEXT("Node '%s': Unknown spawner key type '%s'"), *Desc.Ref, *KeyType);
		return nullptr;
	}

	// ── variable_get ──
	if (Type.Equals(TEXT("variable_get"), ESearchCase::IgnoreCase))
	{
		const FString* VarName = Desc.Params.Find(TEXT("variable"));
		if (!VarName)
		{
			OutError = FString::Printf(TEXT("Node '%s': variable_get requires 'variable' param"), *Desc.Ref);
			return nullptr;
		}

		UK2Node_VariableGet* GetNode = NewObject<UK2Node_VariableGet>(Graph);
		GetNode->VariableReference.SetSelfMember(FName(**VarName));
		GetNode->NodePosX = PosX;
		GetNode->NodePosY = PosY;
		Graph->AddNode(GetNode, false, false);
		GetNode->CreateNewGuid();
		GetNode->PostPlacedNewNode();
		GetNode->AllocateDefaultPins();
		return GetNode;
	}

	// ── variable_set ──
	if (Type.Equals(TEXT("variable_set"), ESearchCase::IgnoreCase))
	{
		const FString* VarName = Desc.Params.Find(TEXT("variable"));
		if (!VarName)
		{
			OutError = FString::Printf(TEXT("Node '%s': variable_set requires 'variable' param"), *Desc.Ref);
			return nullptr;
		}

		UK2Node_VariableSet* SetNode = NewObject<UK2Node_VariableSet>(Graph);
		SetNode->VariableReference.SetSelfMember(FName(**VarName));
		SetNode->NodePosX = PosX;
		SetNode->NodePosY = PosY;
		Graph->AddNode(SetNode, false, false);
		SetNode->CreateNewGuid();
		SetNode->PostPlacedNewNode();
		SetNode->AllocateDefaultPins();
		return SetNode;
	}

	// ── make_struct ──
	// Creates a K2Node_MakeStruct typed to a specific struct.
	// Params: struct = "/Game/X/Foo.Foo" or "/Game/X/Foo" or "/Script/Engine.HitResult"
	if (Type.Equals(TEXT("make_struct"), ESearchCase::IgnoreCase))
	{
		const FString* StructPath = Desc.Params.Find(TEXT("struct"));
		if (!StructPath)
		{
			OutError = FString::Printf(TEXT("Node '%s': make_struct requires 'struct' param"), *Desc.Ref);
			return nullptr;
		}

		UScriptStruct* StructType = LoadStructByPath(*StructPath);
		if (!StructType)
		{
			OutError = FString::Printf(TEXT("Node '%s': Struct type '%s' not found"), *Desc.Ref, **StructPath);
			return nullptr;
		}

		UClass* MakeStructClass = FindFirstObject<UClass>(TEXT("K2Node_MakeStruct"), EFindFirstObjectOptions::ExactClass);
		if (!MakeStructClass)
		{
			OutError = FString::Printf(TEXT("Node '%s': K2Node_MakeStruct class not found"), *Desc.Ref);
			return nullptr;
		}

		UK2Node_MakeStruct* MakeStructNode = NewObject<UK2Node_MakeStruct>(Graph, MakeStructClass);
		MakeStructNode->StructType = StructType;
		MakeStructNode->NodePosX = PosX;
		MakeStructNode->NodePosY = PosY;
		Graph->AddNode(MakeStructNode, false, false);
		MakeStructNode->CreateNewGuid();
		MakeStructNode->PostPlacedNewNode();
		MakeStructNode->AllocateDefaultPins();
		return MakeStructNode;
	}

	// ── instanced_struct ──
	// Creates a MakeInstancedStruct function call node (wraps any struct in FInstancedStruct).
	// Params: struct = "/Game/X/Foo" (optional — pre-types the wildcard Value pin)
	if (Type.Equals(TEXT("instanced_struct"), ESearchCase::IgnoreCase))
	{
		UClass* LibClass = ResolveClassByName(TEXT("BlueprintInstancedStructLibrary"));
		UFunction* MakeFunc = LibClass ? LibClass->FindFunctionByName(TEXT("MakeInstancedStruct")) : nullptr;
		if (!MakeFunc)
		{
			OutError = FString::Printf(TEXT("Node '%s': MakeInstancedStruct not found — ensure Engine module is loaded"), *Desc.Ref);
			return nullptr;
		}

		UK2Node_CallFunction* FuncNode = NewObject<UK2Node_CallFunction>(Graph);
		FuncNode->SetFromFunction(MakeFunc);
		FuncNode->NodePosX = PosX;
		FuncNode->NodePosY = PosY;
		Graph->AddNode(FuncNode, false, false);
		FuncNode->CreateNewGuid();
		FuncNode->PostPlacedNewNode();
		FuncNode->AllocateDefaultPins();

		// If a struct path is provided, pre-type the wildcard Value pin
		const FString* StructPath = Desc.Params.Find(TEXT("struct"));
		if (StructPath)
		{
			if (UScriptStruct* StructType = LoadStructByPath(*StructPath))
			{
				if (UEdGraphPin* ValuePin = FuncNode->FindPin(TEXT("Value")))
				{
					ValuePin->PinType.PinCategory = UEdGraphSchema_K2::PC_Struct;
					ValuePin->PinType.PinSubCategoryObject = StructType;
					FuncNode->ReconstructNode();
				}
			}
		}

		return FuncNode;
	}

	// ── event ──
	if (Type.Equals(TEXT("event"), ESearchCase::IgnoreCase))
	{
		const FString* EventName = Desc.Params.Find(TEXT("event"));
		if (!EventName)
		{
			OutError = FString::Printf(TEXT("Node '%s': event requires 'event' param"), *Desc.Ref);
			return nullptr;
		}

		if (!Blueprint->ParentClass)
		{
			OutError = FString::Printf(TEXT("Node '%s': Blueprint has no parent class"), *Desc.Ref);
			return nullptr;
		}

		UFunction* EventFunction = Blueprint->ParentClass->FindFunctionByName(FName(**EventName));
		if (!EventFunction)
		{
			OutError = FString::Printf(TEXT("Node '%s': Event '%s' not found in parent class '%s'"), *Desc.Ref, **EventName, *Blueprint->ParentClass->GetName());
			return nullptr;
		}

		// An override event (BeginPlay, Tick, overlaps, ...) can exist only once per Blueprint, and
		// subclass templates ship ghost nodes for the common ones — adopt the existing node instead
		// of stacking a duplicate (issue #551). Same contract as CreateNodeByKey (issue #349).
		UClass* EventOwnerClass = EventFunction->GetOwnerClass();
		UK2Node_Event* ExistingEvent = FBlueprintEditorUtils::FindOverrideForFunction(Blueprint, EventOwnerClass, EventFunction->GetFName());
		if (!ExistingEvent)
		{
			// Ghost nodes can record the Blueprint's immediate parent rather than the declaring
			// class as the member parent — match by name like OverrideFunction does.
			for (UEdGraphNode* Node : Graph->Nodes)
			{
				UK2Node_Event* Candidate = Cast<UK2Node_Event>(Node);
				if (Candidate && Candidate->bOverrideFunction &&
					Candidate->EventReference.GetMemberName().ToString().Equals(*EventName, ESearchCase::IgnoreCase))
				{
					ExistingEvent = Candidate;
					break;
				}
			}
		}
		if (ExistingEvent)
		{
			if (ExistingEvent->GetGraph() != Graph)
			{
				OutError = FString::Printf(TEXT("Node '%s': Event '%s' is already placed in graph '%s' — an override event can exist only once per Blueprint"),
					*Desc.Ref, **EventName, *GetNameSafe(ExistingEvent->GetGraph()));
				return nullptr;
			}
			ExistingEvent->Modify();
			if (ExistingEvent->GetDesiredEnabledState() != ENodeEnabledState::Enabled)
			{
				// Ghost nodes ship disabled; adopting one for a build means the caller wants it live.
				ExistingEvent->SetEnabledState(ENodeEnabledState::Enabled, /*bUserAction=*/false);
			}
			if (ExistingEvent->Pins.Num() == 0)
			{
				ExistingEvent->AllocateDefaultPins();
			}
			return ExistingEvent;
		}

		UK2Node_Event* EventNode = NewObject<UK2Node_Event>(Graph);
		// Bind to the declaring class, not the immediate parent — a subclass parent class here made
		// the reference miss the engine's existing-override comparison (issue #551).
		EventNode->EventReference.SetExternalMember(FName(**EventName), EventOwnerClass);
		EventNode->bOverrideFunction = true;
		EventNode->NodePosX = PosX;
		EventNode->NodePosY = PosY;
		Graph->AddNode(EventNode, false, false);
		EventNode->CreateNewGuid();
		EventNode->PostPlacedNewNode();
		EventNode->AllocateDefaultPins();
		return EventNode;
	}

	// ── custom_event ──
	if (Type.Equals(TEXT("custom_event"), ESearchCase::IgnoreCase))
	{
		const FString* EventName = Desc.Params.Find(TEXT("name"));
		FName CustomEventName = EventName && !EventName->IsEmpty() ? FName(**EventName) : NAME_None;

		// Custom event names are unique per Blueprint — adopt an existing node instead of stacking
		// a duplicate, matching CreateNodeByKey's contract (issue #551).
		if (CustomEventName != NAME_None)
		{
			if (UK2Node_Event* ExistingCustom = FBlueprintEditorUtils::FindCustomEventNode(Blueprint, CustomEventName))
			{
				if (ExistingCustom->GetGraph() != Graph)
				{
					OutError = FString::Printf(TEXT("Node '%s': Custom event '%s' already exists in graph '%s'"),
						*Desc.Ref, *CustomEventName.ToString(), *GetNameSafe(ExistingCustom->GetGraph()));
					return nullptr;
				}
				return ExistingCustom;
			}
		}

		UBlueprintEventNodeSpawner* EventSpawner = UBlueprintEventNodeSpawner::Create(UK2Node_CustomEvent::StaticClass(), CustomEventName);
		if (!EventSpawner)
		{
			OutError = FString::Printf(TEXT("Node '%s': Failed to create event spawner"), *Desc.Ref);
			return nullptr;
		}

		UEdGraphNode* SpawnedNode = EventSpawner->Invoke(Graph, IBlueprintNodeBinder::FBindingSet(), FVector2D(PosX, PosY));
		if (!SpawnedNode)
		{
			OutError = FString::Printf(TEXT("Node '%s': Failed to spawn custom event"), *Desc.Ref);
		}
		return SpawnedNode;
	}

	// ── branch ──
	if (Type.Equals(TEXT("branch"), ESearchCase::IgnoreCase))
	{
		UK2Node_IfThenElse* BranchNode = NewObject<UK2Node_IfThenElse>(Graph);
		BranchNode->NodePosX = PosX;
		BranchNode->NodePosY = PosY;
		Graph->AddNode(BranchNode, false, false);
		BranchNode->CreateNewGuid();
		BranchNode->PostPlacedNewNode();
		BranchNode->AllocateDefaultPins();
		return BranchNode;
	}

	// ── cast ──
	if (Type.Equals(TEXT("cast"), ESearchCase::IgnoreCase))
	{
		const FString* TargetClass = Desc.Params.Find(TEXT("target_class"));
		if (!TargetClass)
		{
			OutError = FString::Printf(TEXT("Node '%s': cast requires 'target_class' param"), *Desc.Ref);
			return nullptr;
		}

		// ResolveClassByName handles "BP_Foo", "BP_Foo_C", and "/Game/..." forms and loads unloaded
		// Blueprints — the bare FindFirstObject needed an exact, already-loaded "_C" name (issue #552).
		UClass* TargetUClass = ResolveClassByName(**TargetClass);
		if (!TargetUClass)
		{
			TargetUClass = FindFirstObject<UClass>(**TargetClass, EFindFirstObjectOptions::None, ELogVerbosity::Warning, TEXT("BuildGraph"));
		}
		if (!TargetUClass)
		{
			OutError = FString::Printf(TEXT("Node '%s': Cast target class '%s' not found"), *Desc.Ref, **TargetClass);
			return nullptr;
		}

		UK2Node_DynamicCast* CastNode = NewObject<UK2Node_DynamicCast>(Graph);
		CastNode->TargetType = TargetUClass;
		CastNode->NodePosX = PosX;
		CastNode->NodePosY = PosY;
		Graph->AddNode(CastNode, false, false);
		CastNode->CreateNewGuid();
		CastNode->PostPlacedNewNode();
		CastNode->AllocateDefaultPins();
		return CastNode;
	}

	// ── print_string ──
	if (Type.Equals(TEXT("print_string"), ESearchCase::IgnoreCase))
	{
		UK2Node_CallFunction* PrintNode = NewObject<UK2Node_CallFunction>(Graph);
		UFunction* PrintFunc = UKismetSystemLibrary::StaticClass()->FindFunctionByName(GET_FUNCTION_NAME_CHECKED(UKismetSystemLibrary, PrintString));
		if (PrintFunc)
		{
			PrintNode->SetFromFunction(PrintFunc);
		}
		PrintNode->NodePosX = PosX;
		PrintNode->NodePosY = PosY;
		Graph->AddNode(PrintNode, false, false);
		PrintNode->CreateNewGuid();
		PrintNode->PostPlacedNewNode();
		PrintNode->AllocateDefaultPins();
		return PrintNode;
	}

	// ── input_action ──
	if (Type.Equals(TEXT("input_action"), ESearchCase::IgnoreCase))
	{
		const FString* ActionPath = Desc.Params.Find(TEXT("action"));
		if (!ActionPath)
		{
			OutError = FString::Printf(TEXT("Node '%s': input_action requires 'action' param"), *Desc.Ref);
			return nullptr;
		}

		UInputAction* InputAction = Cast<UInputAction>(UEditorAssetLibrary::LoadAsset(*ActionPath));
		if (!InputAction)
		{
			OutError = FString::Printf(TEXT("Node '%s': Failed to load Input Action '%s'"), *Desc.Ref, **ActionPath);
			return nullptr;
		}

		UK2Node_EnhancedInputAction* ActionNode = NewObject<UK2Node_EnhancedInputAction>(Graph);
		ActionNode->InputAction = InputAction;
		ActionNode->NodePosX = PosX;
		ActionNode->NodePosY = PosY;
		Graph->AddNode(ActionNode, false, false);
		ActionNode->CreateNewGuid();
		ActionNode->PostPlacedNewNode();
		ActionNode->AllocateDefaultPins();
		return ActionNode;
	}

	// ── math ──
	if (Type.Equals(TEXT("math"), ESearchCase::IgnoreCase))
	{
		const FString* Operation = Desc.Params.Find(TEXT("operation"));
		const FString* OperandType = Desc.Params.Find(TEXT("operand_type"));
		if (!Operation || !OperandType)
		{
			OutError = FString::Printf(TEXT("Node '%s': math requires 'operation' and 'operand_type' params"), *Desc.Ref);
			return nullptr;
		}

		// Normalize Float → Double for UE 5.7
		FString NType = *OperandType;
		if (NType.Equals(TEXT("Float"), ESearchCase::IgnoreCase))
		{
			NType = TEXT("Double");
		}

		FString FunctionName;
		if (Operation->Equals(TEXT("Add"), ESearchCase::IgnoreCase))
			FunctionName = FString::Printf(TEXT("Add_%s%s"), *NType, *NType);
		else if (Operation->Equals(TEXT("Subtract"), ESearchCase::IgnoreCase))
			FunctionName = FString::Printf(TEXT("Subtract_%s%s"), *NType, *NType);
		else if (Operation->Equals(TEXT("Multiply"), ESearchCase::IgnoreCase))
			FunctionName = FString::Printf(TEXT("Multiply_%s%s"), *NType, *NType);
		else if (Operation->Equals(TEXT("Divide"), ESearchCase::IgnoreCase))
			FunctionName = FString::Printf(TEXT("Divide_%s%s"), *NType, *NType);
		else if (Operation->Equals(TEXT("Clamp"), ESearchCase::IgnoreCase))
			FunctionName = NType.Equals(TEXT("Int"), ESearchCase::IgnoreCase) ? TEXT("Clamp") : TEXT("FClamp");
		else if (Operation->Equals(TEXT("Abs"), ESearchCase::IgnoreCase))
			FunctionName = TEXT("Abs");
		else
		{
			OutError = FString::Printf(TEXT("Node '%s': Unknown math operation '%s'"), *Desc.Ref, **Operation);
			return nullptr;
		}

		UFunction* MathFunc = UKismetMathLibrary::StaticClass()->FindFunctionByName(*FunctionName);
		if (!MathFunc)
		{
			OutError = FString::Printf(TEXT("Node '%s': Math function '%s' not found"), *Desc.Ref, *FunctionName);
			return nullptr;
		}

		UK2Node_CallFunction* MathNode = NewObject<UK2Node_CallFunction>(Graph);
		MathNode->SetFromFunction(MathFunc);
		MathNode->NodePosX = PosX;
		MathNode->NodePosY = PosY;
		Graph->AddNode(MathNode, false, false);
		MathNode->CreateNewGuid();
		MathNode->PostPlacedNewNode();
		MathNode->AllocateDefaultPins();
		return MathNode;
	}

	// ── comparison ──
	if (Type.Equals(TEXT("comparison"), ESearchCase::IgnoreCase))
	{
		const FString* Operation = Desc.Params.Find(TEXT("operation"));
		const FString* OperandType = Desc.Params.Find(TEXT("operand_type"));
		if (!Operation || !OperandType)
		{
			OutError = FString::Printf(TEXT("Node '%s': comparison requires 'operation' and 'operand_type' params"), *Desc.Ref);
			return nullptr;
		}

		FString NType = *OperandType;
		if (NType.Equals(TEXT("Float"), ESearchCase::IgnoreCase))
		{
			NType = TEXT("Double");
		}

		FString FunctionName;
		if (Operation->Equals(TEXT("Greater"), ESearchCase::IgnoreCase))
			FunctionName = FString::Printf(TEXT("Greater_%s%s"), *NType, *NType);
		else if (Operation->Equals(TEXT("Less"), ESearchCase::IgnoreCase))
			FunctionName = FString::Printf(TEXT("Less_%s%s"), *NType, *NType);
		else if (Operation->Equals(TEXT("GreaterEqual"), ESearchCase::IgnoreCase))
			FunctionName = FString::Printf(TEXT("GreaterEqual_%s%s"), *NType, *NType);
		else if (Operation->Equals(TEXT("LessEqual"), ESearchCase::IgnoreCase))
			FunctionName = FString::Printf(TEXT("LessEqual_%s%s"), *NType, *NType);
		else if (Operation->Equals(TEXT("Equal"), ESearchCase::IgnoreCase))
			FunctionName = FString::Printf(TEXT("EqualEqual_%s%s"), *NType, *NType);
		else if (Operation->Equals(TEXT("NotEqual"), ESearchCase::IgnoreCase))
			FunctionName = FString::Printf(TEXT("NotEqual_%s%s"), *NType, *NType);
		else
		{
			OutError = FString::Printf(TEXT("Node '%s': Unknown comparison '%s'"), *Desc.Ref, **Operation);
			return nullptr;
		}

		UFunction* CmpFunc = UKismetMathLibrary::StaticClass()->FindFunctionByName(*FunctionName);
		if (!CmpFunc)
		{
			OutError = FString::Printf(TEXT("Node '%s': Comparison function '%s' not found"), *Desc.Ref, *FunctionName);
			return nullptr;
		}

		UK2Node_CallFunction* CmpNode = NewObject<UK2Node_CallFunction>(Graph);
		CmpNode->SetFromFunction(CmpFunc);
		CmpNode->NodePosX = PosX;
		CmpNode->NodePosY = PosY;
		Graph->AddNode(CmpNode, false, false);
		CmpNode->CreateNewGuid();
		CmpNode->PostPlacedNewNode();
		CmpNode->AllocateDefaultPins();
		return CmpNode;
	}

	// ── delegate_bind ──
	if (Type.Equals(TEXT("delegate_bind"), ESearchCase::IgnoreCase))
	{
		const FString* DelegateName = Desc.Params.Find(TEXT("delegate"));
		const FString* ComponentName = Desc.Params.Find(TEXT("component"));
		if (!DelegateName)
		{
			OutError = FString::Printf(TEXT("Node '%s': delegate_bind requires 'delegate' param"), *Desc.Ref);
			return nullptr;
		}

		const FString TargetClassName = ComponentName ? *ComponentName : TEXT("Self");
		UClass* OwnerClass = nullptr;
		bool bSelfContext = false;
		if (TargetClassName.IsEmpty() || TargetClassName.Equals(TEXT("Self"), ESearchCase::IgnoreCase))
		{
			OwnerClass = Blueprint->GeneratedClass;
			bSelfContext = true;
		}
		else
		{
			OwnerClass = ResolveClassByName(TargetClassName);
		}

		if (!OwnerClass)
		{
			OutError = FString::Printf(TEXT("Node '%s': Class '%s' not found"), *Desc.Ref, *TargetClassName);
			return nullptr;
		}

		FMulticastDelegateProperty* DelegateProp = nullptr;
		for (TFieldIterator<FMulticastDelegateProperty> PropIt(OwnerClass); PropIt; ++PropIt)
		{
			if (PropIt->GetName().Equals(*DelegateName, ESearchCase::IgnoreCase))
			{
				DelegateProp = *PropIt;
				break;
			}
		}

		if (!DelegateProp)
		{
			OutError = FString::Printf(TEXT("Node '%s': Delegate '%s' not found on '%s'"), *Desc.Ref, **DelegateName, *OwnerClass->GetName());
			return nullptr;
		}

		UK2Node_AddDelegate* DelegateNode = NewObject<UK2Node_AddDelegate>(Graph);
		DelegateNode->SetFromProperty(DelegateProp, bSelfContext, OwnerClass);
		DelegateNode->NodePosX = PosX;
		DelegateNode->NodePosY = PosY;
		Graph->AddNode(DelegateNode, false, false);
		DelegateNode->CreateNewGuid();
		DelegateNode->PostPlacedNewNode();
		DelegateNode->AllocateDefaultPins();
		return DelegateNode;
	}

	// ── create_event ──
	if (Type.Equals(TEXT("create_event"), ESearchCase::IgnoreCase))
	{
		const FString* FunctionName = Desc.Params.Find(TEXT("function"));
		if (!FunctionName)
		{
			OutError = FString::Printf(TEXT("Node '%s': create_event requires 'function' param"), *Desc.Ref);
			return nullptr;
		}

		UK2Node_CreateDelegate* Node = NewObject<UK2Node_CreateDelegate>(Graph);
		if (!FunctionName->IsEmpty())
		{
			Node->SetFunction(FName(**FunctionName));
		}
		Node->NodePosX = PosX;
		Node->NodePosY = PosY;
		Graph->AddNode(Node, false, false);
		Node->CreateNewGuid();
		Node->PostPlacedNewNode();
		Node->AllocateDefaultPins();
		return Node;
	}

	// ── validated_get ──
	if (Type.Equals(TEXT("validated_get"), ESearchCase::IgnoreCase))
	{
		const FString* VarName = Desc.Params.Find(TEXT("variable"));
		if (!VarName)
		{
			OutError = FString::Printf(TEXT("Node '%s': validated_get requires 'variable' param"), *Desc.Ref);
			return nullptr;
		}

		UK2Node_VariableGet* GetNode = NewObject<UK2Node_VariableGet>(Graph);
		GetNode->VariableReference.SetSelfMember(FName(**VarName));

		// Set to ValidatedObject variation for impure (with exec pins)
		if (FEnumProperty* VariationProp = FindFProperty<FEnumProperty>(UK2Node_VariableGet::StaticClass(), TEXT("CurrentVariation")))
		{
			FNumericProperty* UnderlyingProp = VariationProp->GetUnderlyingProperty();
			void* PropContainer = VariationProp->ContainerPtrToValuePtr<void>(GetNode);
			UnderlyingProp->SetIntPropertyValue(PropContainer, (int64)EGetNodeVariation::ValidatedObject);
		}

		GetNode->NodePosX = PosX;
		GetNode->NodePosY = PosY;
		Graph->AddNode(GetNode, false, false);
		GetNode->CreateNewGuid();
		GetNode->PostPlacedNewNode();
		GetNode->AllocateDefaultPins();
		return GetNode;
	}

	// ── member_get ──
	if (Type.Equals(TEXT("member_get"), ESearchCase::IgnoreCase))
	{
		const FString* MemberName = Desc.Params.Find(TEXT("member"));
		const FString* ClassName = Desc.Params.Find(TEXT("class"));
		if (!MemberName || !ClassName)
		{
			OutError = FString::Printf(TEXT("Node '%s': member_get requires 'member' and 'class' params"), *Desc.Ref);
			return nullptr;
		}

		// ResolveClassByName accepts "BP_Foo", "BP_Foo_C", and "/Game/..." forms and loads unloaded
		// Blueprints; the raw iterator needed an exact, already-loaded class name (issue #552).
		UClass* OwnerClass = ResolveClassByName(*ClassName);
		if (!OwnerClass)
		{
			for (TObjectIterator<UClass> It; It; ++It)
			{
				if (It->GetName() == *ClassName)
				{
					OwnerClass = *It;
					break;
				}
			}
		}

		if (!OwnerClass)
		{
			OutError = FString::Printf(TEXT("Node '%s': Class '%s' not found"), *Desc.Ref, **ClassName);
			return nullptr;
		}

		FProperty* MemberProp = FindFProperty<FProperty>(OwnerClass, FName(**MemberName));
		if (!MemberProp)
		{
			OutError = FString::Printf(TEXT("Node '%s': Member '%s' not found on '%s'"), *Desc.Ref, **MemberName, **ClassName);
			return nullptr;
		}

		UK2Node_VariableGet* GetNode = NewObject<UK2Node_VariableGet>(Graph);
		GetNode->VariableReference.SetExternalMember(FName(**MemberName), OwnerClass);
		GetNode->NodePosX = PosX;
		GetNode->NodePosY = PosY;
		Graph->AddNode(GetNode, false, false);
		GetNode->CreateNewGuid();
		GetNode->PostPlacedNewNode();
		GetNode->AllocateDefaultPins();
		return GetNode;
	}

	// ── member_set ──
	// Symmetric to member_get: SET a property that belongs to ANOTHER class (e.g. a
	// component's property like UCharacterMovementComponent::MaxWalkSpeed). Produces a
	// K2Node_VariableSet with bSelfContext=false, exposing the value pin plus a typed
	// "self"/Target pin to wire the owning object (e.g. a Get CharacterMovement node).
	// Use plain variable_set for properties on the Blueprint itself.
	// Params: member = property name, class = owning class name (e.g. "CharacterMovementComponent").
	if (Type.Equals(TEXT("member_set"), ESearchCase::IgnoreCase))
	{
		const FString* MemberName = Desc.Params.Find(TEXT("member"));
		const FString* ClassName = Desc.Params.Find(TEXT("class"));
		if (!MemberName || !ClassName)
		{
			OutError = FString::Printf(TEXT("Node '%s': member_set requires 'member' and 'class' params"), *Desc.Ref);
			return nullptr;
		}

		// ResolveClassByName accepts "BP_Foo", "BP_Foo_C", and "/Game/..." forms and loads unloaded
		// Blueprints; the raw iterator needed an exact, already-loaded class name (issue #552).
		UClass* OwnerClass = ResolveClassByName(*ClassName);
		if (!OwnerClass)
		{
			for (TObjectIterator<UClass> It; It; ++It)
			{
				if (It->GetName() == *ClassName)
				{
					OwnerClass = *It;
					break;
				}
			}
		}

		if (!OwnerClass)
		{
			OutError = FString::Printf(TEXT("Node '%s': Class '%s' not found"), *Desc.Ref, **ClassName);
			return nullptr;
		}

		FProperty* MemberProp = FindFProperty<FProperty>(OwnerClass, FName(**MemberName));
		if (!MemberProp)
		{
			OutError = FString::Printf(TEXT("Node '%s': Member '%s' not found on '%s'"), *Desc.Ref, **MemberName, **ClassName);
			return nullptr;
		}

		UK2Node_VariableSet* SetNode = NewObject<UK2Node_VariableSet>(Graph);
		SetNode->VariableReference.SetExternalMember(FName(**MemberName), OwnerClass);
		SetNode->NodePosX = PosX;
		SetNode->NodePosY = PosY;
		Graph->AddNode(SetNode, false, false);
		SetNode->CreateNewGuid();
		SetNode->PostPlacedNewNode();
		SetNode->AllocateDefaultPins();
		return SetNode;
	}

	// ── create_delegate ──
	if (Type.Equals(TEXT("create_delegate"), ESearchCase::IgnoreCase))
	{
		const FString* FunctionName = Desc.Params.Find(TEXT("function"));
		if (!FunctionName)
		{
			OutError = FString::Printf(TEXT("Node '%s': create_delegate requires 'function' param"), *Desc.Ref);
			return nullptr;
		}

		UK2Node_CreateDelegate* Node = NewObject<UK2Node_CreateDelegate>(Graph);
		Node->SelectedFunctionName = FName(**FunctionName);
		Node->NodePosX = PosX;
		Node->NodePosY = PosY;
		Graph->AddNode(Node, false, false);
		Node->CreateNewGuid();
		Node->PostPlacedNewNode();
		Node->AllocateDefaultPins();
		return Node;
	}

	OutError = FString::Printf(TEXT("Node '%s': Unknown type '%s'"), *Desc.Ref, *Type);
	return nullptr;
}

// ────────────────────────────────────────────────────────────────
// BuildGraph
// ────────────────────────────────────────────────────────────────

// Defined with the layout algorithm further down; declared here because BuildGraph's
// comment-box phase needs the same estimated node geometry.
namespace VibeUELayout
{
	static float EstimateNodeHeight(const UEdGraphNode* Node);
	static float EstimateNodeWidth(const UEdGraphNode* Node);
}

FBuildGraphResult UBlueprintService::BuildGraph(
	const FString& BlueprintPath,
	const FString& GraphName,
	const TArray<FGraphNodeDesc>& Nodes,
	const TArray<FGraphConnectionDesc>& Connections,
	const TArray<FGraphPinDefaultDesc>& PinDefaults,
	bool bAutoLayout,
	bool bCompileAfter)
{
	// Returned by value on every path — a bool + out-param made UE's Python binding hand the
	// caller None on failure, throwing the diagnostics away (issue #552).
	FBuildGraphResult OutResult;

	UBlueprint* Blueprint = LoadBlueprint(BlueprintPath);
	if (!Blueprint)
	{
		OutResult.Errors.Add(FString::Printf(TEXT("Failed to load blueprint: %s"), *BlueprintPath));
		UE_LOG(LogTemp, Error, TEXT("BuildGraph: Failed to load blueprint: %s"), *BlueprintPath);
		return OutResult;
	}

	UEdGraph* Graph = ResolveBlueprintGraph(Blueprint, GraphName);
	if (!Graph)
	{
		Graph = FindGraph(Blueprint, GraphName);
	}
	if (!Graph)
	{
		OutResult.Errors.Add(FString::Printf(TEXT("Graph '%s' not found in %s"), *GraphName, *BlueprintPath));
		UE_LOG(LogTemp, Error, TEXT("BuildGraph: Graph '%s' not found in %s"), *GraphName, *BlueprintPath);
		return OutResult;
	}

	// Wrap entire operation in a scoped transaction for Ctrl+Z undo
	FScopedTransaction Transaction(NSLOCTEXT("BlueprintService", "BuildGraph", "Build Graph (Batch)"));

	// Map from local ref → created node pointer
	TMap<FString, UEdGraphNode*> RefToNode;

	// Optional "group":"<title>" param on any node descriptor → members of a comment box
	// created after layout (Phase 4.5). Insertion-ordered so box creation is deterministic.
	TMap<FString, TArray<UEdGraphNode*>> GroupMembers;

	// ── Phase 1: Create Nodes ──
	UE_LOG(LogTemp, Log, TEXT("BuildGraph: Creating %d nodes in %s::%s"), Nodes.Num(), *BlueprintPath, *GraphName);

	// Position layout: spread nodes out if auto-layout will run later
	float CurrentX = 0.0f;
	float CurrentY = 0.0f;
	const float SpacingX = 400.0f;
	const float SpacingY = 200.0f;

	for (int32 i = 0; i < Nodes.Num(); i++)
	{
		const FGraphNodeDesc& Desc = Nodes[i];

		if (Desc.Ref.IsEmpty())
		{
			OutResult.Errors.Add(FString::Printf(TEXT("Node at index %d has empty ref"), i));
			OutResult.NodesFailed++;
			continue;
		}

		if (RefToNode.Contains(Desc.Ref))
		{
			OutResult.Errors.Add(FString::Printf(TEXT("Duplicate ref '%s' at index %d"), *Desc.Ref, i));
			OutResult.NodesFailed++;
			continue;
		}

		// "existing":"true" descriptors (function_entry / function_result from GetGraphDefinition)
		// are BOUND to the node already in the graph, not created — this is what lets a dumped
		// function graph round-trip with its parameter/return wiring intact.
		if (const FString* ExistingFlag = Desc.Params.Find(TEXT("existing")))
		{
			if (ExistingFlag->Equals(TEXT("true"), ESearchCase::IgnoreCase))
			{
				UEdGraphNode* Bound = nullptr;
				if (Desc.Type.Equals(TEXT("function_entry"), ESearchCase::IgnoreCase))
				{
					for (UEdGraphNode* N : Graph->Nodes)
					{
						if (N && N->IsA<UK2Node_FunctionEntry>()) { Bound = N; break; }
					}
				}
				else if (Desc.Type.Equals(TEXT("function_result"), ESearchCase::IgnoreCase))
				{
					// Ref is "result" (index 0) or "result_N" (index N-1).
					int32 WantIndex = 0;
					if (!Desc.Ref.Equals(TEXT("result"), ESearchCase::IgnoreCase))
					{
						FString NumPart;
						if (Desc.Ref.Split(TEXT("_"), nullptr, &NumPart))
						{
							WantIndex = FMath::Max(0, FCString::Atoi(*NumPart) - 1);
						}
					}
					int32 Seen = 0;
					for (UEdGraphNode* N : Graph->Nodes)
					{
						if (N && N->IsA<UK2Node_FunctionResult>())
						{
							if (Seen == WantIndex) { Bound = N; break; }
							++Seen;
						}
					}
				}
				else
				{
					OutResult.Warnings.Add(FString::Printf(TEXT("Node '%s': 'existing' is only supported for function_entry/function_result (got type '%s')"), *Desc.Ref, *Desc.Type));
					OutResult.NodesFailed++;
					continue;
				}

				if (Bound)
				{
					RefToNode.Add(Desc.Ref, Bound);
					OutResult.RefToNodeId.Add(Desc.Ref, Bound->NodeGuid.ToString());
					UE_LOG(LogTemp, Log, TEXT("BuildGraph: Bound existing %s node → ref '%s' (%s)"), *Desc.Type, *Desc.Ref, *Bound->NodeGuid.ToString());
				}
				else
				{
					OutResult.Warnings.Add(FString::Printf(TEXT("Node '%s': no existing %s node found in graph to bind"), *Desc.Ref, *Desc.Type));
					OutResult.NodesFailed++;
				}
				continue;
			}
		}

		// Place in a grid if auto-layout is on (positions will be overwritten)
		float PosX = bAutoLayout ? (float)(i % 5) * SpacingX : (float)(i % 5) * SpacingX;
		float PosY = bAutoLayout ? (float)(i / 5) * SpacingY : (float)(i / 5) * SpacingY;

		FString Error;
		UEdGraphNode* NewNode = CreateNodeFromDesc(Blueprint, Graph, Desc, PosX, PosY, Error);

		if (NewNode)
		{
			RefToNode.Add(Desc.Ref, NewNode);
			OutResult.RefToNodeId.Add(Desc.Ref, NewNode->NodeGuid.ToString());
			OutResult.NodesCreated++;
			if (const FString* Group = Desc.Params.Find(TEXT("group")))
			{
				if (!Group->IsEmpty())
				{
					GroupMembers.FindOrAdd(*Group).Add(NewNode);
				}
			}
			UE_LOG(LogTemp, Log, TEXT("BuildGraph: Created node '%s' (%s) → %s"), *Desc.Ref, *Desc.Type, *NewNode->NodeGuid.ToString());
		}
		else
		{
			OutResult.Errors.Add(Error);
			OutResult.NodesFailed++;
			UE_LOG(LogTemp, Warning, TEXT("BuildGraph: %s"), *Error);
		}
	}

	// ── Phase 2: Wire Connections ──
	UE_LOG(LogTemp, Log, TEXT("BuildGraph: Wiring %d connections"), Connections.Num());

	const UEdGraphSchema_K2* Schema = Cast<UEdGraphSchema_K2>(Graph->GetSchema());

	// Helper: resolve a ref string to a node — tries local refs first, then existing GUIDs in the graph
	auto ResolveNodeRef = [&](const FString& Ref) -> UEdGraphNode*
	{
		// 1. Local ref from nodes created in this build_graph call
		if (UEdGraphNode** Found = RefToNode.Find(Ref))
		{
			return *Found;
		}
		// 2. Existing node GUID already in the graph (32-char hex with no hyphens)
		if (Ref.Len() == 32)
		{
			FGuid ParsedGuid;
			FGuid::Parse(Ref, ParsedGuid);
			if (ParsedGuid.IsValid())
			{
				for (UEdGraphNode* Node : Graph->Nodes)
				{
					if (Node && Node->NodeGuid == ParsedGuid)
					{
						return Node;
					}
				}
			}
		}
		return nullptr;
	};

	for (int32 i = 0; i < Connections.Num(); i++)
	{
		const FGraphConnectionDesc& Conn = Connections[i];

		// Parse "Ref.PinName" format
		FString FromRef, FromPinName, ToRef, ToPinName;

		if (!Conn.From.Split(TEXT("."), &FromRef, &FromPinName))
		{
			OutResult.Warnings.Add(FString::Printf(TEXT("Connection %d: Invalid 'from' format '%s' (expected 'Ref.PinName')"), i, *Conn.From));
			OutResult.ConnectionsFailed++;
			continue;
		}
		if (!Conn.To.Split(TEXT("."), &ToRef, &ToPinName))
		{
			OutResult.Warnings.Add(FString::Printf(TEXT("Connection %d: Invalid 'to' format '%s' (expected 'Ref.PinName')"), i, *Conn.To));
			OutResult.ConnectionsFailed++;
			continue;
		}

		UEdGraphNode* FromNode = ResolveNodeRef(FromRef);
		if (!FromNode)
		{
			OutResult.Warnings.Add(FString::Printf(TEXT("Connection %d: Source ref '%s' not found (not a local ref or existing GUID)"), i, *FromRef));
			OutResult.ConnectionsFailed++;
			continue;
		}
		UEdGraphNode** FromNodePtr = &FromNode;

		UEdGraphNode* ToNode = ResolveNodeRef(ToRef);
		if (!ToNode)
		{
			OutResult.Warnings.Add(FString::Printf(TEXT("Connection %d: Target ref '%s' not found (not a local ref or existing GUID)"), i, *ToRef));
			OutResult.ConnectionsFailed++;
			continue;
		}
		UEdGraphNode** ToNodePtr = &ToNode;

		UEdGraphPin* SourcePin = ResolvePinByName(*FromNodePtr, FromPinName, EGPD_Output);
		if (!SourcePin)
		{
			OutResult.Warnings.Add(FString::Printf(TEXT("Connection %d: Output pin '%s' not found on '%s'. Available outputs: [%s]"),
				i, *FromPinName, *FromRef, *GetAvailablePinNames(*FromNodePtr, EGPD_Output)));
			OutResult.ConnectionsFailed++;
			continue;
		}

		UEdGraphPin* TargetPin = ResolvePinByName(*ToNodePtr, ToPinName, EGPD_Input);
		if (!TargetPin)
		{
			OutResult.Warnings.Add(FString::Printf(TEXT("Connection %d: Input pin '%s' not found on '%s'. Available inputs: [%s]"),
				i, *ToPinName, *ToRef, *GetAvailablePinNames(*ToNodePtr, EGPD_Input)));
			OutResult.ConnectionsFailed++;
			continue;
		}

		bool bConnected = Schema ? Schema->TryCreateConnection(SourcePin, TargetPin) : false;
		if (bConnected)
		{
			OutResult.ConnectionsMade++;
		}
		else
		{
			OutResult.Warnings.Add(FString::Printf(TEXT("Connection %d: Schema rejected '%s.%s' → '%s.%s' (type mismatch?)"),
				i, *FromRef, *FromPinName, *ToRef, *ToPinName));
			OutResult.ConnectionsFailed++;
		}
	}

	// ── Phase 3: Set Pin Defaults ──
	UE_LOG(LogTemp, Log, TEXT("BuildGraph: Setting %d pin defaults"), PinDefaults.Num());

	for (int32 i = 0; i < PinDefaults.Num(); i++)
	{
		const FGraphPinDefaultDesc& PinDefault = PinDefaults[i];

		UEdGraphNode* ResolvedNode = ResolveNodeRef(PinDefault.NodeRef);
		if (!ResolvedNode)
		{
			OutResult.Warnings.Add(FString::Printf(TEXT("PinDefault %d: Node ref '%s' not found (not a local ref or existing GUID)"), i, *PinDefault.NodeRef));
			OutResult.DefaultsFailed++;
			continue;
		}
		UEdGraphNode** NodePtr = &ResolvedNode;

		UEdGraphPin* Pin = ResolvePinByName(*NodePtr, PinDefault.PinName, EGPD_Input);
		if (!Pin)
		{
			OutResult.Warnings.Add(FString::Printf(TEXT("PinDefault %d: Pin '%s' not found on '%s'. Available inputs: [%s]"),
				i, *PinDefault.PinName, *PinDefault.NodeRef, *GetAvailablePinNames(*NodePtr, EGPD_Input)));
			OutResult.DefaultsFailed++;
			continue;
		}

		// Class/object reference pins store their default in Pin->DefaultObject, which
		// TrySetDefaultValue cannot write — route them through the shared ApplyPinDefault helper
		// (same path SetNodePinValue uses) so a default like {"ActorClass":"/Script/Engine.StaticMeshActor"}
		// or a Blueprint class path actually lands (issue #552 follow-up).
		FString PinDefaultError;
		const EApplyPinDefaultResult ClassObjResult = ApplyPinDefault(Pin, PinDefault.Value, PinDefaultError);
		if (ClassObjResult == EApplyPinDefaultResult::Failed)
		{
			OutResult.Warnings.Add(FString::Printf(TEXT("PinDefault %d: %s (pin '%s' on '%s')"),
				i, *PinDefaultError, *PinDefault.PinName, *PinDefault.NodeRef));
			OutResult.DefaultsFailed++;
			continue;
		}
		if (ClassObjResult == EApplyPinDefaultResult::NotApplicable)
		{
			if (Schema)
			{
				// Silent-drop guard (issue #373 pattern, applied to batch defaults for issue #552):
				// TrySetDefaultValue can refuse a value without returning false through this path, so
				// verify the write landed instead of counting it as set.
				const FString PreviousDefault = Pin->DefaultValue;
				Schema->TrySetDefaultValue(*Pin, PinDefault.Value);
				if (Pin->DefaultValue == PreviousDefault && Pin->DefaultValue != PinDefault.Value && !PinDefault.Value.IsEmpty())
				{
					OutResult.Warnings.Add(FString::Printf(TEXT("PinDefault %d: Schema dropped value '%s' for pin '%s' on '%s' (type mismatch?)"),
						i, *PinDefault.Value, *PinDefault.PinName, *PinDefault.NodeRef));
					OutResult.DefaultsFailed++;
					continue;
				}
			}
			else
			{
				Pin->DefaultValue = PinDefault.Value;
			}
		}

		OutResult.DefaultsSet++;
	}

	// ── Phase 4: Auto-Layout ──
	if (bAutoLayout)
	{
		FString LayoutError;
		AutoLayoutGraph(BlueprintPath, GraphName, LayoutError);
		if (!LayoutError.IsEmpty())
		{
			OutResult.Warnings.Add(FString::Printf(TEXT("Auto-layout warning: %s"), *LayoutError));
		}
	}

	// ── Phase 4.5: Comment boxes for "group" hints ──
	// Runs after layout so each box wraps its members' final positions. The comment's
	// GUID is surfaced in RefToNodeId under "group:<title>".
	for (const TPair<FString, TArray<UEdGraphNode*>>& Group : GroupMembers)
	{
		float MinX = FLT_MAX, MinY = FLT_MAX, MaxX = -FLT_MAX, MaxY = -FLT_MAX;
		for (UEdGraphNode* N : Group.Value)
		{
			MinX = FMath::Min(MinX, (float)N->NodePosX);
			MinY = FMath::Min(MinY, (float)N->NodePosY);
			MaxX = FMath::Max(MaxX, (float)N->NodePosX + VibeUELayout::EstimateNodeWidth(N));
			MaxY = FMath::Max(MaxY, (float)N->NodePosY + VibeUELayout::EstimateNodeHeight(N));
		}
		UEdGraphNode_Comment* CommentNode = NewObject<UEdGraphNode_Comment>(Graph);
		CommentNode->NodePosX = (int32)(MinX - 32.0f);
		CommentNode->NodePosY = (int32)(MinY - 56.0f);
		CommentNode->NodeWidth = (int32)((MaxX - MinX) + 64.0f);
		CommentNode->NodeHeight = (int32)((MaxY - MinY) + 96.0f);
		CommentNode->NodeComment = Group.Key;
		Graph->AddNode(CommentNode, false, false);
		CommentNode->CreateNewGuid();
		CommentNode->PostPlacedNewNode();
		OutResult.RefToNodeId.Add(FString::Printf(TEXT("group:%s"), *Group.Key), CommentNode->NodeGuid.ToString());
		UE_LOG(LogTemp, Log, TEXT("BuildGraph: Created comment box '%s' around %d nodes"), *Group.Key, Group.Value.Num());
	}

	FBlueprintEditorUtils::MarkBlueprintAsModified(Blueprint);

	// ── Phase 5: Compile ──
	if (bCompileAfter)
	{
		FCompilerResultsLog CompileResults;
		CompileResults.bSilentMode = false;
		CompileResults.bLogInfoOnly = false;
		FKismetEditorUtilities::CompileBlueprint(Blueprint, EBlueprintCompileOptions::SkipSave, &CompileResults);

		OutResult.bCompiled = true;
		OutResult.CompileErrors = CompileResults.NumErrors;
		OutResult.CompileWarnings = CompileResults.NumWarnings;

		HarvestCompilerMessages(CompileResults, TEXT("Compile: "), OutResult.Errors, OutResult.Warnings);
	}

	// Connection/default failures count too now that the full result always reaches the caller —
	// success means "everything you asked for happened" (issue #552).
	OutResult.bSuccess = (OutResult.NodesFailed == 0 && OutResult.ConnectionsFailed == 0 &&
		OutResult.DefaultsFailed == 0 && OutResult.CompileErrors == 0);

	UE_LOG(LogTemp, Log, TEXT("BuildGraph: Complete — %d/%d nodes, %d/%d connections, %d/%d defaults. Success: %s"),
		OutResult.NodesCreated, Nodes.Num(),
		OutResult.ConnectionsMade, Connections.Num(),
		OutResult.DefaultsSet, PinDefaults.Num(),
		OutResult.bSuccess ? TEXT("true") : TEXT("false"));

	return OutResult;
}

// ────────────────────────────────────────────────────────────────
// CompileBlueprint — compile and return the harvested error/warning text (issue: no compile API
// returned the compiler's messages; FBlueprintCompileResult was declared but never used).
// ────────────────────────────────────────────────────────────────
FBlueprintCompileResult UBlueprintService::CompileBlueprint(const FString& BlueprintPath)
{
	FBlueprintCompileResult Result;

	UBlueprint* Blueprint = LoadBlueprint(BlueprintPath);
	if (!Blueprint)
	{
		Result.bSuccess = false;
		Result.NumErrors = 1;
		Result.Errors.Add(FString::Printf(TEXT("Failed to load blueprint: %s"), *BlueprintPath));
		UE_LOG(LogTemp, Error, TEXT("CompileBlueprint: Failed to load blueprint: %s"), *BlueprintPath);
		return Result;
	}

	FCompilerResultsLog CompileResults;
	CompileResults.bSilentMode = false;
	CompileResults.bLogInfoOnly = false;
	FKismetEditorUtilities::CompileBlueprint(Blueprint, EBlueprintCompileOptions::SkipSave, &CompileResults);

	Result.NumErrors = CompileResults.NumErrors;
	Result.NumWarnings = CompileResults.NumWarnings;
	HarvestCompilerMessages(CompileResults, FString(), Result.Errors, Result.Warnings);
	Result.bSuccess = (CompileResults.NumErrors == 0);

	UE_LOG(LogTemp, Log, TEXT("CompileBlueprint: %s — %d error(s), %d warning(s). Success: %s"),
		*BlueprintPath, Result.NumErrors, Result.NumWarnings, Result.bSuccess ? TEXT("true") : TEXT("false"));

	return Result;
}

// ────────────────────────────────────────────────────────────────
// AutoLayoutGraph
// ────────────────────────────────────────────────────────────────

// ────────────────────────────────────────────────────────────────
// Shared layered graph layout used by AutoLayoutGraph + AutoLayoutSelectedNodes.
// Columns by dependency depth (longest path over BOTH exec and data edges, so
// deep data chains step rightward instead of collapsing into one column),
// independent components stacked into non-overlapping horizontal bands, wire
// crossings reduced with median ordering sweeps, and rows spaced by node size.
// ────────────────────────────────────────────────────────────────
namespace VibeUELayout
{
	static float EstimateNodeHeight(const UEdGraphNode* Node)
	{
		int32 In = 0, Out = 0;
		for (const UEdGraphPin* P : Node->Pins)
		{
			if (!P || P->bHidden) continue;
			if (P->Direction == EGPD_Input) ++In; else ++Out;
		}
		const int32 Rows = FMath::Max3(In, Out, 1);
		return 72.0f + (float)Rows * 26.0f;
	}

	static float EstimateNodeWidth(const UEdGraphNode* Node)
	{
		// Approximate the rendered widget: header sized by title, body sized by the
		// longest input + output pin label pair (~7 px/char at 1:1 zoom).
		const FString Title = Node->GetNodeTitle(ENodeTitleType::ListView).ToString();
		int32 MaxIn = 0, MaxOut = 0;
		for (const UEdGraphPin* P : Node->Pins)
		{
			if (!P || P->bHidden) continue;
			const int32 Len = (P->PinFriendlyName.IsEmpty() ? P->PinName.ToString() : P->PinFriendlyName.ToString()).Len();
			if (P->Direction == EGPD_Input) { MaxIn = FMath::Max(MaxIn, Len); }
			else { MaxOut = FMath::Max(MaxOut, Len); }
		}
		const float TitleW = 48.0f + (float)Title.Len() * 7.0f;
		const float PinsW = 64.0f + (float)(MaxIn + MaxOut) * 7.0f;
		return FMath::Clamp(FMath::Max(TitleW, PinsW), 140.0f, 560.0f);
	}

	// Center-Y offset of a pin's row within its node, using the same geometry model as
	// EstimateNodeHeight (header ≈46 px, then 26 px per visible pin row per direction).
	static float PinRowCenterY(const UEdGraphNode* Node, const UEdGraphPin* Pin)
	{
		int32 Row = 0;
		for (const UEdGraphPin* P : Node->Pins)
		{
			if (!P || P->bHidden || P->Direction != Pin->Direction) continue;
			if (P == Pin) break;
			++Row;
		}
		return 46.0f + (float)Row * 26.0f;
	}

	// Strict segment intersection (shared endpoints / collinear touches don't count).
	static bool SegmentsIntersect(const FVector2D& A, const FVector2D& B, const FVector2D& C, const FVector2D& D)
	{
		auto Cross = [](const FVector2D& O, const FVector2D& P, const FVector2D& Q)
		{
			return (P.X - O.X) * (Q.Y - O.Y) - (P.Y - O.Y) * (Q.X - O.X);
		};
		const double d1 = Cross(C, D, A), d2 = Cross(C, D, B), d3 = Cross(A, B, C), d4 = Cross(A, B, D);
		return ((d1 > 0 && d2 < 0) || (d1 < 0 && d2 > 0)) && ((d3 > 0 && d4 < 0) || (d3 < 0 && d4 > 0));
	}

	// Lay out Nodes left-to-right anchored at (OriginX, OriginY). Returns component count.
	static int32 LayeredLayout(const TArray<UEdGraphNode*>& Nodes, float OriginX, float OriginY)
	{
		if (Nodes.Num() == 0)
		{
			return 0;
		}

		TSet<UEdGraphNode*> InSet(Nodes);

		// Precedence edges (source -> target) for every link (exec AND data) within the set.
		TMap<UEdGraphNode*, TArray<UEdGraphNode*>> Succ;
		TMap<UEdGraphNode*, TArray<UEdGraphNode*>> Pred;
		TMap<UEdGraphNode*, TArray<UEdGraphNode*>> ExecSucc;
		TMap<UEdGraphNode*, TArray<UEdGraphNode*>> ExecPred;
		for (UEdGraphNode* N : Nodes)
		{
			for (UEdGraphPin* P : N->Pins)
			{
				if (!P || P->Direction != EGPD_Output)
				{
					continue;
				}
				for (UEdGraphPin* L : P->LinkedTo)
				{
					UEdGraphNode* T = L ? L->GetOwningNode() : nullptr;
					if (!T || T == N || !InSet.Contains(T))
					{
						continue;
					}
					Succ.FindOrAdd(N).AddUnique(T);
					Pred.FindOrAdd(T).AddUnique(N);
					if (P->PinType.PinCategory == UEdGraphSchema_K2::PC_Exec)
					{
						ExecSucc.FindOrAdd(N).AddUnique(T);
						ExecPred.FindOrAdd(T).AddUnique(N);
					}
				}
			}
		}

		// Break cycles for layering: classify edges with an iterative DFS and drop
		// back-edges (edges pointing at a node still on the DFS stack). The remaining
		// edges form a DAG, so longest-path layering is well-defined and a cycle (a loop
		// body wired back to its loop, recursion, etc.) can never inflate columns. The
		// back-edge is still drawn as a wire; it just doesn't drive column assignment.
		TMap<UEdGraphNode*, int32> VisitRank; // DFS pre-order rank (pin-ordered) for stable within-layer seeding
		TMap<UEdGraphNode*, TArray<UEdGraphNode*>> LayerSucc;
		TMap<UEdGraphNode*, TArray<UEdGraphNode*>> LayerPred;
		{
			TSet<UEdGraphNode*> Visited;
			TSet<UEdGraphNode*> OnStack;
			// Seed DFS from exec entry points (events) first, then other roots (no
			// predecessors), then everything else — so the dropped edge is the genuine
			// loop-back rather than an arbitrary forward edge, and loop bodies still flow L->R.
			TArray<UEdGraphNode*> SeedOrder;
			// Primary events (BeginPlay/Tick/input/overrides) seed before custom events so
			// the main event chain gets the earliest visit ranks (issue #354).
			for (UEdGraphNode* SN : Nodes)
			{
				if (SN->IsA<UK2Node_Event>() && !SN->IsA<UK2Node_CustomEvent>()) { SeedOrder.AddUnique(SN); }
			}
			for (UEdGraphNode* SN : Nodes)
			{
				if (SN->IsA<UK2Node_CustomEvent>()) { SeedOrder.AddUnique(SN); }
			}
			for (UEdGraphNode* SN : Nodes)
			{
				const TArray<UEdGraphNode*>* PP = Pred.Find(SN);
				if (!PP || PP->Num() == 0) { SeedOrder.AddUnique(SN); }
			}
			for (UEdGraphNode* SN : Nodes) { SeedOrder.AddUnique(SN); }

			for (UEdGraphNode* Seed : SeedOrder)
			{
				if (Visited.Contains(Seed))
				{
					continue;
				}
				TArray<TPair<UEdGraphNode*, int32>> Stack;
				Stack.Push(TPair<UEdGraphNode*, int32>(Seed, 0));
				OnStack.Add(Seed);
					VisitRank.Add(Seed, VisitRank.Num());
				while (Stack.Num() > 0)
				{
					const int32 TopIdx = Stack.Num() - 1;
					UEdGraphNode* U = Stack[TopIdx].Key;
					const int32 ChildI = Stack[TopIdx].Value;
					const TArray<UEdGraphNode*>* Children = Succ.Find(U);
					if (Children && ChildI < Children->Num())
					{
						Stack[TopIdx].Value = ChildI + 1;
						UEdGraphNode* V = (*Children)[ChildI];
						if (OnStack.Contains(V))
						{
							continue; // back-edge: skip for layering
						}
						LayerSucc.FindOrAdd(U).AddUnique(V);
						LayerPred.FindOrAdd(V).AddUnique(U);
						if (!Visited.Contains(V))
						{
							OnStack.Add(V);
								VisitRank.Add(V, VisitRank.Num());
							Stack.Push(TPair<UEdGraphNode*, int32>(V, 0));
						}
					}
					else
					{
						OnStack.Remove(U);
						Visited.Add(U);
						Stack.Pop();
					}
				}
			}
		}

		// Layer = longest path over the acyclic edge set (Kahn topological order).
		TMap<UEdGraphNode*, int32> Layer;
		TMap<UEdGraphNode*, int32> Deg;
		for (UEdGraphNode* N : Nodes)
		{
			Layer.Add(N, 0);
			Deg.Add(N, 0);
		}
		for (const TPair<UEdGraphNode*, TArray<UEdGraphNode*>>& Pair : LayerPred)
		{
			Deg[Pair.Key] = Pair.Value.Num();
		}

		TQueue<UEdGraphNode*> Q;
		for (UEdGraphNode* N : Nodes)
		{
			if (Deg[N] == 0)
			{
				Q.Enqueue(N);
			}
		}
		while (!Q.IsEmpty())
		{
			UEdGraphNode* C = nullptr;
			Q.Dequeue(C);
			if (const TArray<UEdGraphNode*>* S = LayerSucc.Find(C))
			{
				for (UEdGraphNode* T : *S)
				{
					Layer[T] = FMath::Max(Layer[T], Layer[C] + 1);
					if (--Deg[T] <= 0)
					{
						Q.Enqueue(T);
					}
				}
			}
		}

		// Pull pure (exec-less) nodes rightward toward their consumers (ALAP): longest-path
		// layering from roots drops a getter that feeds a column-7 node into column 0,
		// producing a wire that spans the whole graph (issue #427). Relax each pure node up
		// to just left of its nearest consumer so data feeders sit adjacent to their users;
		// pure chains ripple right over successive passes.
		{
			auto IsPure = [](const UEdGraphNode* N)
			{
				for (const UEdGraphPin* P : N->Pins)
				{
					if (P && P->PinType.PinCategory == UEdGraphSchema_K2::PC_Exec) { return false; }
				}
				return true;
			};
			bool bChanged = true;
			for (int32 Guard = 0; bChanged && Guard <= Nodes.Num(); ++Guard)
			{
				bChanged = false;
				for (UEdGraphNode* N : Nodes)
				{
					const TArray<UEdGraphNode*>* S = LayerSucc.Find(N);
					if (!S || S->Num() == 0 || !IsPure(N)) { continue; }
					int32 MinSucc = MAX_int32;
					for (UEdGraphNode* T : *S) { MinSucc = FMath::Min(MinSucc, Layer[T]); }
					if (MinSucc != MAX_int32 && MinSucc - 1 > Layer[N])
					{
						Layer[N] = MinSucc - 1;
						bChanged = true;
					}
				}
			}
		}

		// Components via undirected flood fill (for vertical band separation).
		TMap<UEdGraphNode*, int32> Comp;
		int32 NumComp = 0;
		for (UEdGraphNode* Start : Nodes)
		{
			if (Comp.Contains(Start))
			{
				continue;
			}
			const int32 Id = NumComp++;
			TQueue<UEdGraphNode*> BQ;
			BQ.Enqueue(Start);
			Comp.Add(Start, Id);
			while (!BQ.IsEmpty())
			{
				UEdGraphNode* Cur = nullptr;
				BQ.Dequeue(Cur);
				auto Visit = [&](UEdGraphNode* M)
				{
					if (M && !Comp.Contains(M))
					{
						Comp.Add(M, Id);
						BQ.Enqueue(M);
					}
				};
				if (const TArray<UEdGraphNode*>* S = Succ.Find(Cur)) { for (UEdGraphNode* M : *S) Visit(M); }
				if (const TArray<UEdGraphNode*>* Pp = Pred.Find(Cur)) { for (UEdGraphNode* M : *Pp) Visit(M); }
			}
		}

		// Rank components: those containing primary events (BeginPlay/Tick/input — real
		// entry points) first, then any-event components, then larger ones. A timer
		// callback Custom Event lives in its own component (the timer links by function
		// name, not a wire), and without the primary-event key a large callback body
		// out-ranked the small BeginPlay chain and was drawn above it (issue #354).
		TArray<int32> CompNodeCount;
		TArray<int32> CompEventCount;
		TArray<int32> CompPrimaryEventCount;
		CompNodeCount.Init(0, NumComp);
		CompEventCount.Init(0, NumComp);
		CompPrimaryEventCount.Init(0, NumComp);
		for (const TPair<UEdGraphNode*, int32>& Pair : Comp)
		{
			CompNodeCount[Pair.Value]++;
			if (Pair.Key->IsA<UK2Node_Event>() || Pair.Key->IsA<UK2Node_CustomEvent>())
			{
				CompEventCount[Pair.Value]++;
				if (!Pair.Key->IsA<UK2Node_CustomEvent>())
				{
					CompPrimaryEventCount[Pair.Value]++;
				}
			}
		}
		TArray<int32> CompOrder;
		for (int32 i = 0; i < NumComp; ++i)
		{
			CompOrder.Add(i);
		}
		CompOrder.Sort([&](int32 A, int32 B)
		{
			if (CompPrimaryEventCount[A] != CompPrimaryEventCount[B]) return CompPrimaryEventCount[A] > CompPrimaryEventCount[B];
			if (CompEventCount[A] != CompEventCount[B]) return CompEventCount[A] > CompEventCount[B];
			return CompNodeCount[A] > CompNodeCount[B];
		});
		TArray<int32> CompRank;
		CompRank.Init(0, NumComp);
		for (int32 i = 0; i < CompOrder.Num(); ++i)
		{
			CompRank[CompOrder[i]] = i;
		}

		// rank -> layer -> nodes, seeded in current visual order for determinism.
		TMap<int32, TMap<int32, TArray<UEdGraphNode*>>> Grid;
		for (UEdGraphNode* N : Nodes)
		{
			Grid.FindOrAdd(CompRank[Comp[N]]).FindOrAdd(Layer[N]).Add(N);
		}
		for (TPair<int32, TMap<int32, TArray<UEdGraphNode*>>>& RankPair : Grid)
		{
			for (TPair<int32, TArray<UEdGraphNode*>>& LayerPair : RankPair.Value)
			{
				LayerPair.Value.Sort([&VisitRank](const UEdGraphNode& A, const UEdGraphNode& B)
				{
					const int32* RA = VisitRank.Find(const_cast<UEdGraphNode*>(&A));
					const int32* RB = VisitRank.Find(const_cast<UEdGraphNode*>(&B));
					const int32 VA = RA ? *RA : MAX_int32;
					const int32 VB = RB ? *RB : MAX_int32;
					if (VA != VB) return VA < VB;
					return A.NodePosY < B.NodePosY;
				});
			}
		}

		// Index of each node within its layer.
		TMap<UEdGraphNode*, int32> Idx;
		for (TPair<int32, TMap<int32, TArray<UEdGraphNode*>>>& RankPair : Grid)
		{
			for (TPair<int32, TArray<UEdGraphNode*>>& LayerPair : RankPair.Value)
			{
				for (int32 i = 0; i < LayerPair.Value.Num(); ++i)
				{
					Idx.Add(LayerPair.Value[i], i);
				}
			}
		}

		// Median ordering sweeps (down by predecessors, up by successors) to cut crossings.
		for (int32 Sweep = 0; Sweep < 4; ++Sweep)
		{
			const bool bDown = (Sweep % 2) == 0;
			for (TPair<int32, TMap<int32, TArray<UEdGraphNode*>>>& RankPair : Grid)
			{
				TArray<int32> LayerKeys;
				RankPair.Value.GetKeys(LayerKeys);
				LayerKeys.Sort();
				if (!bDown)
				{
					for (int32 a = 0, b = LayerKeys.Num() - 1; a < b; ++a, --b) { LayerKeys.Swap(a, b); }
				}
				for (int32 LK : LayerKeys)
				{
					TArray<UEdGraphNode*>& LayerNodes = RankPair.Value[LK];
					TArray<TPair<float, UEdGraphNode*>> Keyed;
					Keyed.Reserve(LayerNodes.Num());
					for (UEdGraphNode* N : LayerNodes)
					{
						const TArray<UEdGraphNode*>* Adj = bDown ? Pred.Find(N) : Succ.Find(N);
						float Median = (float)Idx[N];
						if (Adj && Adj->Num() > 0)
						{
							TArray<int32> Positions;
							for (UEdGraphNode* M : *Adj)
							{
								if (const int32* PIdx = Idx.Find(M)) { Positions.Add(*PIdx); }
							}
							if (Positions.Num() > 0)
							{
								Positions.Sort();
								Median = (float)Positions[Positions.Num() / 2];
							}
						}
						Keyed.Add(TPair<float, UEdGraphNode*>(Median, N));
					}
					Keyed.StableSort([](const TPair<float, UEdGraphNode*>& A, const TPair<float, UEdGraphNode*>& B)
					{
						return A.Key < B.Key;
					});
					for (int32 i = 0; i < Keyed.Num(); ++i)
					{
						LayerNodes[i] = Keyed[i].Value;
						Idx[LayerNodes[i]] = i;
					}
				}
			}
		}

		// Assign positions: X by layer; Y straightened by aligning each node to the
		// median center of its connected neighbors (priority method) so chains and the
		// exec backbone stay horizontal instead of sloping. Independent components are
		// placed in stacked, non-overlapping bands.
		const float ColumnGap = 140.0f;      // clearance between a column's widest node and the next column
		const float MinColumnWidth = 280.0f; // floor so sparse columns don't collapse
		const float RowGap = 56.0f;
		const float ComponentGap = 160.0f;

		// Column X by cumulative measured widths (widest node per layer, across all bands so
		// bands stay column-aligned) instead of a fixed 420 px stride: skinny getter columns
		// pack tight, wide SpawnActor/Timeline columns get the room they render at (issue #427).
		TMap<int32, float> LayerMaxW;
		for (UEdGraphNode* N : Nodes)
		{
			float& W = LayerMaxW.FindOrAdd(Layer[N], MinColumnWidth);
			W = FMath::Max(W, EstimateNodeWidth(N));
		}
		TMap<int32, float> LayerX;
		{
			TArray<int32> AllLayers;
			LayerMaxW.GetKeys(AllLayers);
			AllLayers.Sort();
			float X = OriginX;
			for (int32 LK : AllLayers)
			{
				LayerX.Add(LK, X);
				X += LayerMaxW[LK] + ColumnGap;
			}
		}

		TArray<int32> Ranks;
		Grid.GetKeys(Ranks);
		Ranks.Sort();

		float BandTop = OriginY;
		for (int32 Rank : Ranks)
		{
			TMap<int32, TArray<UEdGraphNode*>>& Layers = Grid[Rank];

			TArray<int32> LayerKeys;
			Layers.GetKeys(LayerKeys);
			LayerKeys.Sort();

			// Band-relative Y, seeded by a simple top-aligned stack per column.
			TMap<UEdGraphNode*, float> Y;
			for (int32 LK : LayerKeys)
			{
				float Cursor = 0.0f;
				for (UEdGraphNode* N : Layers[LK])
				{
					Y.Add(N, Cursor);
					Cursor += EstimateNodeHeight(N) + RowGap;
				}
			}

			// Alignment sweeps: pull each node toward the median center-Y of its neighbors
			// on the already-placed side, then resolve overlaps in column order. Alternating
			// L->R / R->L converges to straight chains without a systematic downward drift.
			for (int32 Iter = 0; Iter < 6; ++Iter)
			{
				const bool bLeftToRight = (Iter % 2) == 0;
				TArray<int32> Order = LayerKeys;
				if (!bLeftToRight)
				{
					for (int32 a = 0, b = Order.Num() - 1; a < b; ++a, --b) { Order.Swap(a, b); }
				}
				for (int32 LK : Order)
				{
					TArray<UEdGraphNode*>& LayerNodes = Layers[LK];
					float Cursor = -FLT_MAX;
					for (UEdGraphNode* N : LayerNodes)
					{
						const float H = EstimateNodeHeight(N);
						// Align to the median center-Y of ALL neighbors (both sides) so leaf nodes
							// (e.g. a loop's Completed output) snap next to their single neighbor.
							TArray<float> Centers;
							// Prefer EXEC neighbors so the execution backbone stays straight; fall back
							// to data neighbors only for pure (exec-less) nodes like math/getters.
							auto Gather = [&](const TMap<UEdGraphNode*, TArray<UEdGraphNode*>>& AdjMap)
							{
								if (const TArray<UEdGraphNode*>* A = AdjMap.Find(N))
								{
									for (UEdGraphNode* M : *A)
									{
										if (const float* MY = Y.Find(M)) { Centers.Add(*MY + EstimateNodeHeight(M) * 0.5f); }
									}
								}
							};
							Gather(ExecPred);
							Gather(ExecSucc);
							if (Centers.Num() == 0) { Gather(Pred); Gather(Succ); }
							float DesiredTop = Y[N];
							if (Centers.Num() > 0)
							{
								Centers.Sort();
								DesiredTop = Centers[Centers.Num() / 2] - H * 0.5f;
							}
							const float Target = FMath::Max(DesiredTop, Cursor);
						Y[N] = Target;
						Cursor = Target + H + RowGap;
					}
				}
			}

			// Shift the band so its top sits at BandTop, commit positions, advance.
			float MinY = FLT_MAX;
			float MaxY = -FLT_MAX;
			for (const TPair<UEdGraphNode*, float>& YPair : Y)
			{
				MinY = FMath::Min(MinY, YPair.Value);
				MaxY = FMath::Max(MaxY, YPair.Value + EstimateNodeHeight(YPair.Key));
			}
			const float Shift = BandTop - MinY;
			for (int32 LK : LayerKeys)
			{
				for (UEdGraphNode* N : Layers[LK])
				{
					N->Modify();
					N->NodePosX = (int32)LayerX[LK];
					N->NodePosY = (int32)(Y[N] + Shift);
				}
			}

			BandTop += (MaxY - MinY) + ComponentGap;
		}

		return NumComp;
	}
} // namespace VibeUELayout

bool UBlueprintService::AutoLayoutGraph(
	const FString& BlueprintPath,
	const FString& GraphName,
	FString& OutError)
{
	UBlueprint* Blueprint = LoadBlueprint(BlueprintPath);
	if (!Blueprint)
	{
		OutError = FString::Printf(TEXT("Failed to load blueprint: %s"), *BlueprintPath);
		return false;
	}

	UEdGraph* Graph = ResolveBlueprintGraph(Blueprint, GraphName);
	if (!Graph)
	{
		Graph = FindGraph(Blueprint, GraphName);
	}
	if (!Graph)
	{
		OutError = FString::Printf(TEXT("Graph '%s' not found"), *GraphName);
		return false;
	}

	// Lay out every real node; comment boxes are decoration — exclude them from the
	// layered layout, remember which nodes each one contained, and re-fit it around
	// those members' new positions afterwards so clusters survive re-layout (issue #427).
	TArray<UEdGraphNode*> LayoutNodes;
	TArray<UEdGraphNode_Comment*> CommentNodes;
	for (UEdGraphNode* Node : Graph->Nodes)
	{
		if (!Node)
		{
			continue;
		}
		if (UEdGraphNode_Comment* CommentNode = Cast<UEdGraphNode_Comment>(Node))
		{
			CommentNodes.Add(CommentNode);
		}
		else
		{
			LayoutNodes.Add(Node);
		}
	}

	if (LayoutNodes.Num() == 0)
	{
		return true; // Nothing to layout
	}

	TMap<UEdGraphNode_Comment*, TArray<UEdGraphNode*>> CommentMembers;
	for (UEdGraphNode_Comment* CommentNode : CommentNodes)
	{
		const float CX0 = (float)CommentNode->NodePosX;
		const float CY0 = (float)CommentNode->NodePosY;
		const float CX1 = CX0 + (float)CommentNode->NodeWidth;
		const float CY1 = CY0 + (float)CommentNode->NodeHeight;
		for (UEdGraphNode* N : LayoutNodes)
		{
			const float NCX = (float)N->NodePosX + VibeUELayout::EstimateNodeWidth(N) * 0.5f;
			const float NCY = (float)N->NodePosY + VibeUELayout::EstimateNodeHeight(N) * 0.5f;
			if (NCX >= CX0 && NCX <= CX1 && NCY >= CY0 && NCY <= CY1)
			{
				CommentMembers.FindOrAdd(CommentNode).Add(N);
			}
		}
	}

	FScopedTransaction Transaction(NSLOCTEXT("BlueprintService", "AutoLayout", "Auto-Layout Graph"));
	const int32 NumChains = VibeUELayout::LayeredLayout(LayoutNodes, 100.0f, 100.0f);

	for (const TPair<UEdGraphNode_Comment*, TArray<UEdGraphNode*>>& Pair : CommentMembers)
	{
		float MinX = FLT_MAX, MinY = FLT_MAX, MaxX = -FLT_MAX, MaxY = -FLT_MAX;
		for (UEdGraphNode* N : Pair.Value)
		{
			MinX = FMath::Min(MinX, (float)N->NodePosX);
			MinY = FMath::Min(MinY, (float)N->NodePosY);
			MaxX = FMath::Max(MaxX, (float)N->NodePosX + VibeUELayout::EstimateNodeWidth(N));
			MaxY = FMath::Max(MaxY, (float)N->NodePosY + VibeUELayout::EstimateNodeHeight(N));
		}
		UEdGraphNode_Comment* CommentNode = Pair.Key;
		CommentNode->Modify();
		CommentNode->NodePosX = (int32)(MinX - 32.0f);
		CommentNode->NodePosY = (int32)(MinY - 56.0f);
		CommentNode->NodeWidth = (int32)((MaxX - MinX) + 64.0f);
		CommentNode->NodeHeight = (int32)((MaxY - MinY) + 96.0f);
	}

	FBlueprintEditorUtils::MarkBlueprintAsModified(Blueprint);

	UE_LOG(LogTemp, Log, TEXT("AutoLayoutGraph: Laid out %d nodes in %d components (%d comment boxes re-fitted) in %s::%s"),
		LayoutNodes.Num(), NumChains, CommentMembers.Num(), *BlueprintPath, *GraphName);

	return true;
}

// ────────────────────────────────────────────────────────────────
// AutoLayoutSelectedNodes
// ────────────────────────────────────────────────────────────────

bool UBlueprintService::AutoLayoutSelectedNodes(
	const FString& BlueprintPath,
	const FString& GraphName,
	const TArray<FString>& NodeIds,
	FString& OutError)
{
	if (NodeIds.Num() == 0)
	{
		OutError = TEXT("NodeIds is empty — nothing to layout");
		return false;
	}

	UBlueprint* Blueprint = LoadBlueprint(BlueprintPath);
	if (!Blueprint)
	{
		OutError = FString::Printf(TEXT("Failed to load blueprint: %s"), *BlueprintPath);
		return false;
	}

	UEdGraph* Graph = ResolveBlueprintGraph(Blueprint, GraphName);
	if (!Graph)
	{
		Graph = FindGraph(Blueprint, GraphName);
	}
	if (!Graph)
	{
		OutError = FString::Printf(TEXT("Graph '%s' not found"), *GraphName);
		return false;
	}

	// Build a lookup set from the requested GUIDs
	TSet<FString> IdSet(NodeIds);

	// Collect only the requested nodes (comment boxes are decoration — never layered)
	TArray<UEdGraphNode*> LayoutNodes;
	for (UEdGraphNode* Node : Graph->Nodes)
	{
		if (Node && !Node->IsA<UEdGraphNode_Comment>() && IdSet.Contains(Node->NodeGuid.ToString()))
		{
			LayoutNodes.Add(Node);
		}
	}

	if (LayoutNodes.Num() == 0)
	{
		OutError = TEXT("None of the provided NodeIds matched any nodes in the graph");
		return false;
	}

	// Anchor the layout at the top-left of the current selection so it stays put.
	float OriginX = (float)LayoutNodes[0]->NodePosX;
	float OriginY = (float)LayoutNodes[0]->NodePosY;
	for (UEdGraphNode* Node : LayoutNodes)
	{
		OriginX = FMath::Min(OriginX, (float)Node->NodePosX);
		OriginY = FMath::Min(OriginY, (float)Node->NodePosY);
	}

	FScopedTransaction Transaction(NSLOCTEXT("BlueprintService", "AutoLayoutSelected", "Auto-Layout Selected Nodes"));
	const int32 NumChains = VibeUELayout::LayeredLayout(LayoutNodes, OriginX, OriginY);
	FBlueprintEditorUtils::MarkBlueprintAsModified(Blueprint);

	UE_LOG(LogTemp, Log, TEXT("AutoLayoutSelectedNodes: Laid out %d/%d requested nodes in %d components in %s::%s"),
		LayoutNodes.Num(), NodeIds.Num(), NumChains, *BlueprintPath, *GraphName);

	return true;
}

// ────────────────────────────────────────────────────────────────
// AnalyzeGraphLayout
// ────────────────────────────────────────────────────────────────

bool UBlueprintService::AnalyzeGraphLayout(
	const FString& BlueprintPath,
	const FString& GraphName,
	FString& OutReportJson,
	FString& OutError)
{
	OutReportJson.Empty();

	UBlueprint* Blueprint = LoadBlueprint(BlueprintPath);
	if (!Blueprint)
	{
		OutError = FString::Printf(TEXT("Failed to load blueprint: %s"), *BlueprintPath);
		return false;
	}

	UEdGraph* Graph = ResolveBlueprintGraph(Blueprint, GraphName);
	if (!Graph)
	{
		Graph = FindGraph(Blueprint, GraphName);
	}
	if (!Graph)
	{
		OutError = FString::Printf(TEXT("Graph '%s' not found"), *GraphName);
		return false;
	}

	// Real nodes only — comment boxes are decoration, not graph structure.
	TArray<UEdGraphNode*> GNodes;
	for (UEdGraphNode* N : Graph->Nodes)
	{
		if (N && !N->IsA<UEdGraphNode_Comment>())
		{
			GNodes.Add(N);
		}
	}

	struct FNodeBox { float X, Y, W, H; };
	TMap<UEdGraphNode*, FNodeBox> Boxes;
	for (UEdGraphNode* N : GNodes)
	{
		Boxes.Add(N, { (float)N->NodePosX, (float)N->NodePosY,
			VibeUELayout::EstimateNodeWidth(N), VibeUELayout::EstimateNodeHeight(N) });
	}

	// Wires: one entry per link, walked from output pins only (no double counting).
	// Endpoints use the same estimated geometry model as the layout itself.
	struct FWire { UEdGraphNode* From; UEdGraphNode* To; FVector2D A; FVector2D B; bool bExec; };
	TArray<FWire> Wires;
	for (UEdGraphNode* N : GNodes)
	{
		for (UEdGraphPin* P : N->Pins)
		{
			if (!P || P->Direction != EGPD_Output)
			{
				continue;
			}
			for (UEdGraphPin* L : P->LinkedTo)
			{
				UEdGraphNode* T = L ? L->GetOwningNode() : nullptr;
				if (!T || T == N || !Boxes.Contains(T))
				{
					continue;
				}
				const FNodeBox& SB = Boxes[N];
				const FNodeBox& TB = Boxes[T];
				FWire W;
				W.From = N;
				W.To = T;
				W.A = FVector2D(SB.X + SB.W, SB.Y + VibeUELayout::PinRowCenterY(N, P));
				W.B = FVector2D(TB.X, TB.Y + VibeUELayout::PinRowCenterY(T, L));
				W.bExec = (P->PinType.PinCategory == UEdGraphSchema_K2::PC_Exec);
				Wires.Add(W);
			}
		}
	}

	auto NodeLabel = [](const UEdGraphNode* N)
	{
		return N->GetNodeTitle(ENodeTitleType::ListView).ToString();
	};

	// Node overlaps (boxes shrunk 2 px so mere edge-touching doesn't count).
	int32 OverlapCount = 0;
	TArray<TSharedPtr<FJsonValue>> OverlapList;
	for (int32 i = 0; i < GNodes.Num(); ++i)
	{
		const FNodeBox& A = Boxes[GNodes[i]];
		for (int32 j = i + 1; j < GNodes.Num(); ++j)
		{
			const FNodeBox& B = Boxes[GNodes[j]];
			const bool bOverlap =
				A.X + 2.0f < B.X + B.W - 2.0f && B.X + 2.0f < A.X + A.W - 2.0f &&
				A.Y + 2.0f < B.Y + B.H - 2.0f && B.Y + 2.0f < A.Y + A.H - 2.0f;
			if (bOverlap)
			{
				++OverlapCount;
				if (OverlapList.Num() < 50)
				{
					OverlapList.Add(MakeShared<FJsonValueString>(FString::Printf(TEXT("%s <-> %s"),
						*NodeLabel(GNodes[i]), *NodeLabel(GNodes[j]))));
				}
			}
		}
	}

	// Wire crossings — straight-line approximation; wires sharing a node are excluded
	// (fan-out from one pin always "touches" at the source and is not a readability defect).
	int32 Crossings = 0;
	for (int32 i = 0; i < Wires.Num(); ++i)
	{
		for (int32 j = i + 1; j < Wires.Num(); ++j)
		{
			const FWire& W1 = Wires[i];
			const FWire& W2 = Wires[j];
			if (W1.From == W2.From || W1.From == W2.To || W1.To == W2.From || W1.To == W2.To)
			{
				continue;
			}
			if (VibeUELayout::SegmentsIntersect(W1.A, W1.B, W2.A, W2.B))
			{
				++Crossings;
			}
		}
	}

	// Backward wires, lengths, exec straightness.
	int32 ExecWireCount = 0;
	int32 BackwardExec = 0;
	TArray<TSharedPtr<FJsonValue>> BackwardList;
	TArray<TSharedPtr<FJsonValue>> LongWireList;
	double TotalLen = 0.0;
	double ExecAbsDy = 0.0;
	int32 LongWires = 0;
	for (const FWire& W : Wires)
	{
		const double Len = FVector2D::Distance(W.A, W.B);
		TotalLen += Len;
		if (Len > 1500.0)
		{
			++LongWires;
			if (LongWireList.Num() < 50)
			{
				LongWireList.Add(MakeShared<FJsonValueString>(FString::Printf(TEXT("%s -> %s (%d px)"),
					*NodeLabel(W.From), *NodeLabel(W.To), (int32)Len)));
			}
		}
		if (W.bExec)
		{
			++ExecWireCount;
			ExecAbsDy += FMath::Abs(W.B.Y - W.A.Y);
			if (W.B.X < W.A.X)
			{
				++BackwardExec;
				if (BackwardList.Num() < 50)
				{
					BackwardList.Add(MakeShared<FJsonValueString>(FString::Printf(TEXT("%s -> %s"),
						*NodeLabel(W.From), *NodeLabel(W.To))));
				}
			}
		}
	}

	// Graph bounds.
	float MinX = 0.0f, MinY = 0.0f, MaxX = 0.0f, MaxY = 0.0f;
	bool bFirst = true;
	for (const TPair<UEdGraphNode*, FNodeBox>& Pair : Boxes)
	{
		const FNodeBox& B = Pair.Value;
		MinX = bFirst ? B.X : FMath::Min(MinX, B.X);
		MinY = bFirst ? B.Y : FMath::Min(MinY, B.Y);
		MaxX = bFirst ? B.X + B.W : FMath::Max(MaxX, B.X + B.W);
		MaxY = bFirst ? B.Y + B.H : FMath::Max(MaxY, B.Y + B.H);
		bFirst = false;
	}

	// Human/agent-readable issue summary — empty array means the layout looks clean.
	TArray<TSharedPtr<FJsonValue>> Issues;
	if (OverlapCount > 0)
	{
		Issues.Add(MakeShared<FJsonValueString>(FString::Printf(TEXT("%d overlapping node pair(s)"), OverlapCount)));
	}
	if (BackwardExec > 0)
	{
		Issues.Add(MakeShared<FJsonValueString>(FString::Printf(TEXT("%d backward exec wire(s) — execution flows right-to-left somewhere"), BackwardExec)));
	}
	if (Wires.Num() > 0 && Crossings > Wires.Num())
	{
		Issues.Add(MakeShared<FJsonValueString>(FString::Printf(TEXT("wire crossings (%d) exceed wire count (%d) — graph is hard to trace"), Crossings, Wires.Num())));
	}
	if (LongWires > 0)
	{
		Issues.Add(MakeShared<FJsonValueString>(FString::Printf(TEXT("%d wire(s) longer than 1500 px — consider moving producers next to consumers"), LongWires)));
	}

	// Per-node bounding boxes for model auditing.
	TArray<TSharedPtr<FJsonValue>> NodeArr;
	for (UEdGraphNode* N : GNodes)
	{
		const FNodeBox& B = Boxes[N];
		TSharedPtr<FJsonObject> NObj = MakeShared<FJsonObject>();
		NObj->SetStringField(TEXT("id"), N->NodeGuid.ToString());
		NObj->SetStringField(TEXT("title"), NodeLabel(N));
		NObj->SetNumberField(TEXT("x"), B.X);
		NObj->SetNumberField(TEXT("y"), B.Y);
		NObj->SetNumberField(TEXT("width"), B.W);
		NObj->SetNumberField(TEXT("height"), B.H);
		NodeArr.Add(MakeShared<FJsonValueObject>(NObj));
	}

	TSharedPtr<FJsonObject> Root = MakeShared<FJsonObject>();
	Root->SetNumberField(TEXT("nodeCount"), GNodes.Num());
	Root->SetNumberField(TEXT("wireCount"), Wires.Num());
	Root->SetNumberField(TEXT("execWireCount"), ExecWireCount);
	Root->SetNumberField(TEXT("nodeOverlaps"), OverlapCount);
	Root->SetArrayField(TEXT("overlappingPairs"), OverlapList);
	Root->SetNumberField(TEXT("wireCrossings"), Crossings);
	Root->SetNumberField(TEXT("backwardExecWires"), BackwardExec);
	Root->SetArrayField(TEXT("backwardExecWireList"), BackwardList);
	Root->SetNumberField(TEXT("longWires"), LongWires);
	Root->SetArrayField(TEXT("longWireList"), LongWireList);
	Root->SetNumberField(TEXT("totalWireLength"), FMath::RoundToDouble(TotalLen));
	Root->SetNumberField(TEXT("avgWireLength"), Wires.Num() > 0 ? FMath::RoundToDouble(TotalLen / Wires.Num()) : 0.0);
	Root->SetNumberField(TEXT("execWireMeanAbsDeltaY"), ExecWireCount > 0 ? FMath::RoundToDouble(ExecAbsDy / ExecWireCount) : 0.0);
	{
		TSharedPtr<FJsonObject> BoundsObj = MakeShared<FJsonObject>();
		BoundsObj->SetNumberField(TEXT("minX"), MinX);
		BoundsObj->SetNumberField(TEXT("minY"), MinY);
		BoundsObj->SetNumberField(TEXT("maxX"), MaxX);
		BoundsObj->SetNumberField(TEXT("maxY"), MaxY);
		Root->SetObjectField(TEXT("bounds"), BoundsObj);
	}
	Root->SetArrayField(TEXT("issues"), Issues);
	Root->SetArrayField(TEXT("nodes"), NodeArr);
	Root->SetStringField(TEXT("note"), TEXT("Sizes are estimated widget dimensions (same model auto-layout uses); crossings use straight-line wire approximation."));

	const TSharedRef<TJsonWriter<TCHAR, TCondensedJsonPrintPolicy<TCHAR>>> Writer =
		TJsonWriterFactory<TCHAR, TCondensedJsonPrintPolicy<TCHAR>>::Create(&OutReportJson);
	FJsonSerializer::Serialize(Root.ToSharedRef(), Writer);

	return true;
}

// ────────────────────────────────────────────────────────────────
// GetGraphDefinition
// ────────────────────────────────────────────────────────────────

bool UBlueprintService::GetGraphDefinition(
	const FString& BlueprintPath,
	const FString& GraphName,
	TArray<FGraphNodeDesc>& OutNodes,
	TArray<FGraphConnectionDesc>& OutConnections,
	TArray<FGraphPinDefaultDesc>& OutPinDefaults,
	FString& OutError)
{
	OutNodes.Empty();
	OutConnections.Empty();
	OutPinDefaults.Empty();

	UBlueprint* Blueprint = LoadBlueprint(BlueprintPath);
	if (!Blueprint)
	{
		OutError = FString::Printf(TEXT("Failed to load blueprint: %s"), *BlueprintPath);
		return false;
	}

	UEdGraph* Graph = ResolveBlueprintGraph(Blueprint, GraphName);
	if (!Graph)
	{
		Graph = FindGraph(Blueprint, GraphName);
	}
	if (!Graph)
	{
		OutError = FString::Printf(TEXT("Graph '%s' not found"), *GraphName);
		return false;
	}

	// Build node → ref map
	TMap<UEdGraphNode*, FString> NodeToRef;
	int32 UnnamedIdx = 0;
	int32 ResultIdx = 0; // distinguishes multiple UK2Node_FunctionResult nodes: result, result_2, ...

	for (UEdGraphNode* Node : Graph->Nodes)
	{
		if (!Node) continue;

		FGraphNodeDesc Desc;

		// Determine type and params by inspecting the node class
		if (UK2Node_CallFunction* FuncNode = Cast<UK2Node_CallFunction>(Node))
		{
			const UFunction* Function = FuncNode->GetTargetFunction();
			if (Function)
			{
				Desc.Type = TEXT("function_call");
				Desc.Params.Add(TEXT("class"), Function->GetOwnerClass()->GetName());
				Desc.Params.Add(TEXT("function"), Function->GetName());

				// Generate a readable ref from function name
				Desc.Ref = FString::Printf(TEXT("%s_%d"), *Function->GetName(), UnnamedIdx++);
			}
			else
			{
				Desc.Type = TEXT("spawner_key");
				Desc.Params.Add(TEXT("key"), FString::Printf(TEXT("FUNC %s"), *FuncNode->FunctionReference.GetMemberName().ToString()));
				Desc.Ref = FString::Printf(TEXT("Node_%d"), UnnamedIdx++);
			}
		}
		else if (UK2Node_VariableGet* GetNode = Cast<UK2Node_VariableGet>(Node))
		{
			// Check if it's a member get (external reference) or self variable get
			if (GetNode->VariableReference.IsLocalScope() || GetNode->VariableReference.IsSelfContext())
			{
				Desc.Type = TEXT("variable_get");
				Desc.Params.Add(TEXT("variable"), GetNode->VariableReference.GetMemberName().ToString());
			}
			else
			{
				Desc.Type = TEXT("member_get");
				Desc.Params.Add(TEXT("member"), GetNode->VariableReference.GetMemberName().ToString());
				if (UClass* MemberParent = GetNode->VariableReference.GetMemberParentClass())
				{
					Desc.Params.Add(TEXT("class"), MemberParent->GetName());
				}
			}
			Desc.Ref = FString::Printf(TEXT("Get_%s_%d"), *GetNode->VariableReference.GetMemberName().ToString(), UnnamedIdx++);
		}
		else if (UK2Node_VariableSet* SetNode = Cast<UK2Node_VariableSet>(Node))
		{
			// Mirror member_get: a set on an external class member (e.g. a component
			// property) round-trips as member_set so the class binding is preserved.
			if (SetNode->VariableReference.IsLocalScope() || SetNode->VariableReference.IsSelfContext())
			{
				Desc.Type = TEXT("variable_set");
				Desc.Params.Add(TEXT("variable"), SetNode->VariableReference.GetMemberName().ToString());
			}
			else
			{
				Desc.Type = TEXT("member_set");
				Desc.Params.Add(TEXT("member"), SetNode->VariableReference.GetMemberName().ToString());
				if (UClass* MemberParent = SetNode->VariableReference.GetMemberParentClass())
				{
					Desc.Params.Add(TEXT("class"), MemberParent->GetName());
				}
			}
			Desc.Ref = FString::Printf(TEXT("Set_%s_%d"), *SetNode->VariableReference.GetMemberName().ToString(), UnnamedIdx++);
		}
		else if (UK2Node_IfThenElse* BranchNode = Cast<UK2Node_IfThenElse>(Node))
		{
			Desc.Type = TEXT("branch");
			Desc.Ref = FString::Printf(TEXT("Branch_%d"), UnnamedIdx++);
		}
		else if (UK2Node_DynamicCast* CastNode = Cast<UK2Node_DynamicCast>(Node))
		{
			Desc.Type = TEXT("cast");
			if (CastNode->TargetType)
			{
				Desc.Params.Add(TEXT("target_class"), CastNode->TargetType->GetName());
			}
			Desc.Ref = FString::Printf(TEXT("Cast_%d"), UnnamedIdx++);
		}
		else if (UK2Node_CustomEvent* CustomEventNode = Cast<UK2Node_CustomEvent>(Node))
		{
			Desc.Type = TEXT("custom_event");
			Desc.Params.Add(TEXT("name"), CustomEventNode->CustomFunctionName.ToString());
			Desc.Ref = FString::Printf(TEXT("CE_%s"), *CustomEventNode->CustomFunctionName.ToString());
		}
		else if (UK2Node_Event* EventNode = Cast<UK2Node_Event>(Node))
		{
			Desc.Type = TEXT("event");
			Desc.Params.Add(TEXT("event"), EventNode->EventReference.GetMemberName().ToString());
			Desc.Ref = EventNode->EventReference.GetMemberName().ToString();
		}
		else if (UK2Node_EnhancedInputAction* InputNode = Cast<UK2Node_EnhancedInputAction>(Node))
		{
			Desc.Type = TEXT("input_action");
			if (InputNode->InputAction)
			{
				Desc.Params.Add(TEXT("action"), InputNode->InputAction->GetPathName());
			}
			Desc.Ref = FString::Printf(TEXT("Input_%d"), UnnamedIdx++);
		}
		else if (UK2Node_AddDelegate* DelegateNode = Cast<UK2Node_AddDelegate>(Node))
		{
			Desc.Type = TEXT("delegate_bind");
			Desc.Params.Add(TEXT("delegate"), DelegateNode->GetPropertyName().ToString());
			Desc.Ref = FString::Printf(TEXT("Bind_%d"), UnnamedIdx++);
		}
		else if (UK2Node_CreateDelegate* CreateDelegateNode = Cast<UK2Node_CreateDelegate>(Node))
		{
			Desc.Type = TEXT("create_delegate");
			Desc.Params.Add(TEXT("function"), CreateDelegateNode->SelectedFunctionName.ToString());
			Desc.Ref = FString::Printf(TEXT("CreateDelegate_%d"), UnnamedIdx++);
		}
		else if (Node->IsA<UK2Node_FunctionEntry>())
		{
			// Emit the function entry as an EXISTING node (build_graph binds it, does not create it),
			// so a dumped function graph keeps its parameter wiring and can round-trip as a rollback.
			Desc.Type = TEXT("function_entry");
			Desc.Params.Add(TEXT("existing"), TEXT("true"));
			Desc.Ref = TEXT("entry");
		}
		else if (Node->IsA<UK2Node_FunctionResult>())
		{
			// Emit the function result node(s) as EXISTING nodes. Reserved refs: "result", then
			// "result_2", "result_3", ... when a graph has more than one result terminal.
			Desc.Type = TEXT("function_result");
			Desc.Params.Add(TEXT("existing"), TEXT("true"));
			Desc.Ref = (ResultIdx == 0) ? FString(TEXT("result")) : FString::Printf(TEXT("result_%d"), ResultIdx + 1);
			++ResultIdx;
		}
		else
		{
			// Generic fallback: use spawner_key with NODE prefix
			Desc.Type = TEXT("spawner_key");
			Desc.Params.Add(TEXT("key"), FString::Printf(TEXT("NODE %s"), *Node->GetClass()->GetName()));
			Desc.Ref = FString::Printf(TEXT("Node_%d"), UnnamedIdx++);
		}

		NodeToRef.Add(Node, Desc.Ref);
		OutNodes.Add(Desc);

		// Collect non-default pin values
		for (UEdGraphPin* Pin : Node->Pins)
		{
			if (Pin && Pin->Direction == EGPD_Input &&
				!Pin->DefaultValue.IsEmpty() &&
				Pin->PinType.PinCategory != UEdGraphSchema_K2::PC_Exec &&
				Pin->LinkedTo.Num() == 0)
			{
				FGraphPinDefaultDesc PinDefault;
				PinDefault.NodeRef = Desc.Ref;
				PinDefault.PinName = Pin->PinName.ToString();
				PinDefault.Value = Pin->DefaultValue;
				OutPinDefaults.Add(PinDefault);
			}
		}
	}

	// Build connections
	TSet<FString> SeenConnections; // Prevent duplicates
	for (UEdGraphNode* Node : Graph->Nodes)
	{
		if (!Node || !NodeToRef.Contains(Node)) continue;

		const FString& SourceRef = NodeToRef[Node];

		for (UEdGraphPin* Pin : Node->Pins)
		{
			if (!Pin || Pin->Direction != EGPD_Output) continue;

			for (UEdGraphPin* LinkedPin : Pin->LinkedTo)
			{
				if (!LinkedPin) continue;
				UEdGraphNode* TargetNode = LinkedPin->GetOwningNode();
				if (!TargetNode || !NodeToRef.Contains(TargetNode)) continue;

				const FString& TargetRef = NodeToRef[TargetNode];
				FString ConnKey = FString::Printf(TEXT("%s.%s→%s.%s"),
					*SourceRef, *Pin->PinName.ToString(),
					*TargetRef, *LinkedPin->PinName.ToString());

				if (SeenConnections.Contains(ConnKey)) continue;
				SeenConnections.Add(ConnKey);

				FGraphConnectionDesc Conn;
				Conn.From = FString::Printf(TEXT("%s.%s"), *SourceRef, *Pin->PinName.ToString());
				Conn.To = FString::Printf(TEXT("%s.%s"), *TargetRef, *LinkedPin->PinName.ToString());
				OutConnections.Add(Conn);
			}
		}
	}

	UE_LOG(LogTemp, Log, TEXT("GetGraphDefinition: Exported %d nodes, %d connections, %d pin defaults from %s::%s"),
		OutNodes.Num(), OutConnections.Num(), OutPinDefaults.Num(), *BlueprintPath, *GraphName);

	return true;
}

bool UBlueprintService::AddInterface(
	const FString& BlueprintPath,
	const FString& InterfacePath)
{
	UBlueprint* Blueprint = LoadBlueprint(BlueprintPath);
	if (!Blueprint)
	{
		UE_LOG(LogTemp, Error, TEXT("AddInterface: Failed to load blueprint: %s"), *BlueprintPath);
		return false;
	}

	if (InterfacePath.IsEmpty())
	{
		UE_LOG(LogTemp, Error, TEXT("AddInterface: Interface path is empty"));
		return false;
	}

	// Resolve interface class - try multiple strategies
	UClass* InterfaceClass = nullptr;
	// Native interfaces (/Script/...) are classes, not Blueprint assets; load them directly.
	if (InterfacePath.StartsWith(TEXT("/Script/")))
	{
		InterfaceClass = LoadClass<UInterface>(nullptr, *InterfacePath);
	}

	// Strategy 1: Try loading as a Blueprint asset path
	UBlueprint* InterfaceBP = InterfaceClass ? nullptr : Cast<UBlueprint>(StaticLoadObject(UBlueprint::StaticClass(), nullptr, *InterfacePath));
	if (InterfaceBP)
	{
		InterfaceClass = InterfaceBP->GeneratedClass;
	}

	// Strategy 2: Try with _C suffix as a class path
	if (!InterfaceClass)
	{
		FString ClassPath = InterfacePath;
		if (!ClassPath.EndsWith(TEXT("_C")))
		{
			ClassPath = InterfacePath + TEXT(".") + FPaths::GetCleanFilename(InterfacePath) + TEXT("_C");
		}
		InterfaceClass = LoadClass<UObject>(nullptr, *ClassPath);
	}

	// Strategy 3: Search by short name across all loaded Blueprint assets
	if (!InterfaceClass)
	{
		for (TObjectIterator<UBlueprint> It; It; ++It)
		{
			if (It->GetName().Equals(InterfacePath, ESearchCase::IgnoreCase) ||
				It->GetName().Equals(InterfacePath.Replace(TEXT("/"), TEXT("")), ESearchCase::IgnoreCase))
			{
				if (It->BlueprintType == BPTYPE_Interface)
				{
					InterfaceClass = It->GeneratedClass;
					UE_LOG(LogTemp, Log, TEXT("AddInterface: Resolved interface '%s' via object search to '%s'"), *InterfacePath, *It->GetPathName());
					break;
				}
			}
		}
	}

	if (!InterfaceClass)
	{
		UE_LOG(LogTemp, Error, TEXT("AddInterface: Interface '%s' not found. Provide the full asset path (e.g., /Game/interface/BPI_TestInterface)"), *InterfacePath);
		return false;
	}

	// The resolved class must actually be an interface. Implementing a non-interface
	// class and then compiling trips an engine assertion in the Kismet compiler
	// (Interface->HasAnyClassFlags(CLASS_Interface)), which crashes the editor.
	// Reject it here instead.
	if (!InterfaceClass->HasAnyClassFlags(CLASS_Interface))
	{
		UE_LOG(LogTemp, Error, TEXT("AddInterface: '%s' resolves to '%s', which is not a Blueprint Interface. Provide a Blueprint Interface asset."),
			*InterfacePath, *InterfaceClass->GetName());
		return false;
	}

	// Check if interface is already implemented
	for (const FBPInterfaceDescription& Desc : Blueprint->ImplementedInterfaces)
	{
		if (Desc.Interface == InterfaceClass)
		{
			UE_LOG(LogTemp, Log, TEXT("AddInterface: Interface '%s' is already implemented on '%s'"), *InterfaceClass->GetName(), *Blueprint->GetName());
			return true;
		}
	}

	// Add the interface
	FTopLevelAssetPath InterfaceAssetPath = InterfaceClass->GetClassPathName();
	FBlueprintEditorUtils::ImplementNewInterface(Blueprint, InterfaceAssetPath);

	FBlueprintEditorUtils::MarkBlueprintAsStructurallyModified(Blueprint);
	FKismetEditorUtilities::CompileBlueprint(Blueprint, EBlueprintCompileOptions::SkipSave);

	UE_LOG(LogTemp, Log, TEXT("AddInterface: Added interface '%s' to '%s'"),
		*InterfaceClass->GetName(), *Blueprint->GetName());

	return true;
}

bool UBlueprintService::RemoveInterface(
	const FString& BlueprintPath,
	const FString& InterfacePath)
{
	UBlueprint* Blueprint = LoadBlueprint(BlueprintPath);
	if (!Blueprint)
	{
		UE_LOG(LogTemp, Error, TEXT("RemoveInterface: Failed to load blueprint: %s"), *BlueprintPath);
		return false;
	}

	if (InterfacePath.IsEmpty())
	{
		UE_LOG(LogTemp, Error, TEXT("RemoveInterface: Interface path is empty"));
		return false;
	}

	// Find the interface in the implemented list
	UClass* InterfaceClass = nullptr;
	int32 FoundIndex = INDEX_NONE;

	for (int32 i = 0; i < Blueprint->ImplementedInterfaces.Num(); ++i)
	{
		const FBPInterfaceDescription& Desc = Blueprint->ImplementedInterfaces[i];
		if (Desc.Interface)
		{
			FString InterfaceName = Desc.Interface->GetName();
			FString InterfacePkgPath = Desc.Interface->GetPathName();

			if (InterfaceName.Equals(InterfacePath, ESearchCase::IgnoreCase) ||
				InterfaceName.Equals(InterfacePath + TEXT("_C"), ESearchCase::IgnoreCase) ||
				InterfacePkgPath.Contains(InterfacePath))
			{
				InterfaceClass = Desc.Interface;
				FoundIndex = i;
				break;
			}
		}
	}

	if (FoundIndex == INDEX_NONE)
	{
		UE_LOG(LogTemp, Error, TEXT("RemoveInterface: Interface '%s' not found on blueprint '%s'"), *InterfacePath, *Blueprint->GetName());
		return false;
	}

	// Remove the interface
	FTopLevelAssetPath InterfaceAssetPath = InterfaceClass->GetClassPathName();
	FBlueprintEditorUtils::RemoveInterface(Blueprint, InterfaceAssetPath);

	FBlueprintEditorUtils::MarkBlueprintAsStructurallyModified(Blueprint);
	FKismetEditorUtilities::CompileBlueprint(Blueprint, EBlueprintCompileOptions::SkipSave);

	UE_LOG(LogTemp, Log, TEXT("RemoveInterface: Removed interface '%s' from '%s'"),
		*InterfaceClass->GetName(), *Blueprint->GetName());

	return true;
}
