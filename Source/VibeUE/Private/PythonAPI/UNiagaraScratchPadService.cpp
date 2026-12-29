// Copyright Buckley Builds LLC 2026 All Rights Reserved.

#include "PythonAPI/UNiagaraScratchPadService.h"
#include "Utils/VibeUEPIEGuard.h"

#include "EditorAssetLibrary.h"
#include "EdGraph/EdGraph.h"
#include "EdGraph/EdGraphPin.h"
#include "EdGraph/EdGraphSchema.h"
#include "UObject/UObjectGlobals.h"
#include "Misc/Guid.h"

// Niagara runtime
#include "NiagaraCommon.h"
#include "NiagaraEmitter.h"
#include "NiagaraEmitterHandle.h"
#include "NiagaraModule.h"
#include "NiagaraScratchPadContainer.h"
#include "NiagaraScript.h"
#include "NiagaraScriptSourceBase.h"
#include "NiagaraShared.h"
#include "NiagaraSystem.h"
#include "NiagaraTypes.h"
#include "ShaderCompilerCore.h"

// Niagara data interfaces (for typed pins / module inputs)
#include "NiagaraDataInterfaceArrayFloat.h"
#include "NiagaraDataInterfaceArrayInt.h"
#include "NiagaraDataInterfaceGrid2DCollection.h"
#include "NiagaraDataInterfaceRenderTarget2D.h"

// Niagara editor.
// NOTE: MapGet, MapSet, and If node headers live in NiagaraEditor's Private/ folder,
// so we cannot include them from a dependent plugin. We instead operate on those nodes
// through the public UNiagaraNodeWithDynamicPins base class and instantiate them via
// runtime class lookup (FindObject<UClass> on /Script/NiagaraEditor.NiagaraNode...).
#include "EdGraphSchema_Niagara.h"
#include "NiagaraEditorModule.h"
#include "NiagaraEditorSettings.h"
#include "NiagaraGraph.h"
#include "NiagaraNodeCustomHlsl.h"
#include "NiagaraNodeFunctionCall.h"
#include "NiagaraNodeInput.h"
#include "NiagaraNodeOp.h"
#include "NiagaraNodeOutput.h"
#include "NiagaraNodeWithDynamicPins.h"
#include "NiagaraScriptSource.h"
#include "ViewModels/Stack/NiagaraStackGraphUtilities.h"

#define LOCTEXT_NAMESPACE "NiagaraScratchPadService"

// =====================================================================
// File-static helpers
// =====================================================================

namespace
{
	UNiagaraSystem* LoadSystem(const FString& SystemPath)
	{
		if (SystemPath.IsEmpty())
		{
			return nullptr;
		}
		UObject* Loaded = VibeUE::LoadAssetAnyState(SystemPath);
		return Cast<UNiagaraSystem>(Loaded);
	}

	FNiagaraEmitterHandle* FindEmitterHandle(UNiagaraSystem* System, const FString& EmitterName)
	{
		if (!System)
		{
			return nullptr;
		}
		for (FNiagaraEmitterHandle& Handle : System->GetEmitterHandles())
		{
			if (Handle.GetName().ToString().Equals(EmitterName, ESearchCase::IgnoreCase))
			{
				return &Handle;
			}
		}
		return nullptr;
	}

	ENiagaraScriptUsage StageToUsage(const FString& Stage)
	{
		if (Stage.Equals(TEXT("ParticleSpawn"),  ESearchCase::IgnoreCase)) return ENiagaraScriptUsage::ParticleSpawnScript;
		if (Stage.Equals(TEXT("ParticleUpdate"), ESearchCase::IgnoreCase)) return ENiagaraScriptUsage::ParticleUpdateScript;
		if (Stage.Equals(TEXT("EmitterSpawn"),   ESearchCase::IgnoreCase)) return ENiagaraScriptUsage::EmitterSpawnScript;
		if (Stage.Equals(TEXT("EmitterUpdate"),  ESearchCase::IgnoreCase)) return ENiagaraScriptUsage::EmitterUpdateScript;
		// Default to particle update - matches the prior service's default
		return ENiagaraScriptUsage::ParticleUpdateScript;
	}

	UNiagaraScript* GetStageScript(FVersionedNiagaraEmitterData* EmitterData, ENiagaraScriptUsage Usage)
	{
		if (!EmitterData) return nullptr;
		switch (Usage)
		{
			case ENiagaraScriptUsage::ParticleSpawnScript:  return EmitterData->SpawnScriptProps.Script;
			case ENiagaraScriptUsage::ParticleUpdateScript: return EmitterData->UpdateScriptProps.Script;
#if WITH_EDITORONLY_DATA
			case ENiagaraScriptUsage::EmitterSpawnScript:   return EmitterData->EmitterSpawnScriptProps.Script;
			case ENiagaraScriptUsage::EmitterUpdateScript:  return EmitterData->EmitterUpdateScriptProps.Script;
#endif
			default: return EmitterData->UpdateScriptProps.Script;
		}
	}

	UNiagaraGraph* GetEmitterGraph(FVersionedNiagaraEmitterData* EmitterData)
	{
		if (!EmitterData) return nullptr;
		if (auto* Src = Cast<UNiagaraScriptSource>(EmitterData->GraphSource))
		{
			return Src->NodeGraph;
		}
		return nullptr;
	}

	/** Pick a name for a new scratch script that is unique within its outer. */
	FName GetUniqueScriptName(UObject* Outer, const TCHAR* Base)
	{
		FName Candidate(Base);
		int32 N = 0;
		while (FindObjectFast<UNiagaraScript>(Outer, Candidate) != nullptr)
		{
			++N;
			Candidate = FName(*FString::Printf(TEXT("%s_%d"), Base, N));
		}
		return Candidate;
	}

	/** Resolve a "Module.Foo" or "Output.X" namespaced name; bare names get a sensible namespace. */
	FString NormalizeNamespacedName(const FString& InName, const FString& DefaultNamespace)
	{
		if (InName.Contains(TEXT(".")))
		{
			return InName;
		}
		if (DefaultNamespace.IsEmpty())
		{
			return InName;
		}
		return DefaultNamespace + TEXT(".") + InName;
	}

	bool ResolveType(const FString& TypeName, FNiagaraTypeDefinition& OutType)
	{
		const FString N = TypeName.TrimStartAndEnd();
		if (N.IsEmpty()) return false;

		// Scalars / vectors / common
		if (N.Equals(TEXT("float"),  ESearchCase::IgnoreCase)) { OutType = FNiagaraTypeDefinition::GetFloatDef();    return true; }
		if (N.Equals(TEXT("int"),    ESearchCase::IgnoreCase) ||
		    N.Equals(TEXT("int32"),  ESearchCase::IgnoreCase)) { OutType = FNiagaraTypeDefinition::GetIntDef();      return true; }
		if (N.Equals(TEXT("bool"),   ESearchCase::IgnoreCase)) { OutType = FNiagaraTypeDefinition::GetBoolDef();     return true; }
		if (N.Equals(TEXT("vec2"),   ESearchCase::IgnoreCase) ||
		    N.Equals(TEXT("vector2"),ESearchCase::IgnoreCase)) { OutType = FNiagaraTypeDefinition::GetVec2Def();     return true; }
		if (N.Equals(TEXT("vec3"),   ESearchCase::IgnoreCase) ||
		    N.Equals(TEXT("vector"), ESearchCase::IgnoreCase) ||
		    N.Equals(TEXT("vector3"),ESearchCase::IgnoreCase)) { OutType = FNiagaraTypeDefinition::GetVec3Def();     return true; }
		if (N.Equals(TEXT("vec4"),   ESearchCase::IgnoreCase) ||
		    N.Equals(TEXT("vector4"),ESearchCase::IgnoreCase)) { OutType = FNiagaraTypeDefinition::GetVec4Def();     return true; }
		if (N.Equals(TEXT("position"),ESearchCase::IgnoreCase)){ OutType = FNiagaraTypeDefinition::GetPositionDef(); return true; }
		if (N.Equals(TEXT("color"),  ESearchCase::IgnoreCase) ||
		    N.Equals(TEXT("LinearColor"), ESearchCase::IgnoreCase)) { OutType = FNiagaraTypeDefinition::GetColorDef(); return true; }

		// Data-interface array types (used to pass arrays from Blueprints into Niagara)
		if (N.Equals(TEXT("ArrayFloat"),    ESearchCase::IgnoreCase)) { OutType = FNiagaraTypeDefinition(UNiagaraDataInterfaceArrayFloat::StaticClass());    return true; }
		if (N.Equals(TEXT("ArrayFloat2"),   ESearchCase::IgnoreCase) ||
		    N.Equals(TEXT("ArrayVec2"),     ESearchCase::IgnoreCase)) { OutType = FNiagaraTypeDefinition(UNiagaraDataInterfaceArrayFloat2::StaticClass());   return true; }
		if (N.Equals(TEXT("ArrayVector"),   ESearchCase::IgnoreCase) ||
		    N.Equals(TEXT("ArrayFloat3"),   ESearchCase::IgnoreCase) ||
		    N.Equals(TEXT("ArrayVec3"),     ESearchCase::IgnoreCase)) { OutType = FNiagaraTypeDefinition(UNiagaraDataInterfaceArrayFloat3::StaticClass());   return true; }
		if (N.Equals(TEXT("ArrayFloat4"),   ESearchCase::IgnoreCase) ||
		    N.Equals(TEXT("ArrayVec4"),     ESearchCase::IgnoreCase)) { OutType = FNiagaraTypeDefinition(UNiagaraDataInterfaceArrayFloat4::StaticClass());   return true; }
		if (N.Equals(TEXT("ArrayPosition"), ESearchCase::IgnoreCase)) { OutType = FNiagaraTypeDefinition(UNiagaraDataInterfaceArrayPosition::StaticClass()); return true; }
		if (N.Equals(TEXT("ArrayInt"),      ESearchCase::IgnoreCase) ||
		    N.Equals(TEXT("ArrayInt32"),    ESearchCase::IgnoreCase)) { OutType = FNiagaraTypeDefinition(UNiagaraDataInterfaceArrayInt32::StaticClass());    return true; }
		if (N.Equals(TEXT("Grid2D"),        ESearchCase::IgnoreCase) ||
		    N.Equals(TEXT("Grid2DCollection"), ESearchCase::IgnoreCase)) { OutType = FNiagaraTypeDefinition(UNiagaraDataInterfaceGrid2DCollection::StaticClass()); return true; }
		if (N.Equals(TEXT("RenderTarget2D"), ESearchCase::IgnoreCase) ||
		    N.Equals(TEXT("DynamicRT"),      ESearchCase::IgnoreCase)) { OutType = FNiagaraTypeDefinition(UNiagaraDataInterfaceRenderTarget2D::StaticClass()); return true; }

		return false;
	}

	/** Look up a NiagaraEditor node class by its short name. The result is cached per call site. */
	UClass* GetNiagaraEditorClass(const TCHAR* ShortName)
	{
		const FString FullPath = FString::Printf(TEXT("/Script/NiagaraEditor.%s"), ShortName);
		return FindObject<UClass>(nullptr, *FullPath);
	}

	UClass* GetMapGetClass()  { static UClass* C = GetNiagaraEditorClass(TEXT("NiagaraNodeParameterMapGet")); return C; }
	UClass* GetMapSetClass()  { static UClass* C = GetNiagaraEditorClass(TEXT("NiagaraNodeParameterMapSet")); return C; }
	UClass* GetIfClass()      { static UClass* C = GetNiagaraEditorClass(TEXT("NiagaraNodeIf"));              return C; }

	bool IsMapGet(const UEdGraphNode* N) { UClass* C = GetMapGetClass(); return N && C && N->IsA(C); }
	bool IsMapSet(const UEdGraphNode* N) { UClass* C = GetMapSetClass(); return N && C && N->IsA(C); }
	bool IsIfNode(const UEdGraphNode* N) { UClass* C = GetIfClass();     return N && C && N->IsA(C); }

	FString GetNodeTypeLabel(UEdGraphNode* Node)
	{
		if (!Node) return TEXT("");
		if (Node->IsA<UNiagaraNodeCustomHlsl>())        return TEXT("CustomHlsl");
		if (IsMapGet(Node))                             return TEXT("MapGet");
		if (IsMapSet(Node))                             return TEXT("MapSet");
		if (Node->IsA<UNiagaraNodeOp>())                return TEXT("Op");
		if (IsIfNode(Node))                             return TEXT("If");
		if (Node->IsA<UNiagaraNodeInput>())             return TEXT("Input");
		if (Node->IsA<UNiagaraNodeOutput>())            return TEXT("Output");
		if (Node->IsA<UNiagaraNodeFunctionCall>())      return TEXT("FunctionCall");
		return Node->GetClass()->GetName();
	}

	// ---- Cross-module workarounds for non-exported NiagaraEditor APIs ----
	// UNiagaraNodeCustomHlsl::Set/GetCustomHlsl and UNiagaraNodeWithDynamicPins::AddParameterPin /
	// RequestNewTypedPin are declared in public headers but NOT marked NIAGARAEDITOR_API, so the
	// symbols are not exported from the engine DLL. We reach the same behavior via:
	//   * FProperty reflection on the UPROPERTY-backed `CustomHlsl` field, plus PostEditChangeProperty
	//     to trigger the node's internal RebuildSignatureFromPins.
	//   * UEdGraphSchema_Niagara::TypeDefinitionToPinType (NIAGARAEDITOR_API) + UEdGraphNode::CreatePin
	//     (Engine module, exported) for pin creation. Pin names for parameter-map nodes are the
	//     fully-namespaced variable names, which the Niagara compiler reads directly.

	struct FDynamicPinHookAccess : UNiagaraNodeWithDynamicPins
	{
		// Taking the inherited member pointer avoids a downcast or a fake UObject.
		static auto GetHook() { return &FDynamicPinHookAccess::OnNewTypedPinAdded; }
	};

	// Parameter-map nodes need their default-pin bookkeeping and trailing Add pin.
	// Raw CreatePin alone produces a graph that can assert when stack inputs are read.
	// The public helper is not DLL-exported, but its node hook is virtual.
	UEdGraphPin* AddMapParameterPin(UNiagaraNodeWithDynamicPins* Node, EEdGraphPinDirection Direction,
		const FEdGraphPinType& Type, FName Name)
	{
		for (UEdGraphPin* Pin : Node->Pins)
		{
			if (Pin && Pin->Direction == Direction && Pin->PinName == TEXT("Add"))
			{
				const FEdGraphPinType AddType = Pin->PinType;
				Pin->Modify();
				Pin->PinType = Type;
				Pin->PinName = Name;
				Node->CreatePin(Direction, AddType, TEXT("Add"));
				(Node->*FDynamicPinHookAccess::GetHook())(Pin);
				return Pin;
			}
		}
		return nullptr;
	}

	// Reverse AddMapParameterPin after the node's hook has run: the pin goes back to being the node's Add
	// pin, in its old place, and the Add pin appended after it is removed. The pins' names, types,
	// directions and order are then as they were before the call.
	void UndoAddMapParameterPin(UEdGraphNode* Node, UEdGraphPin* Pin)
	{
		static const FName AddPinSubCategory(TEXT("DynamicAddPin"));
		for (int32 Index = Node->Pins.Num() - 1; Index >= 0; --Index)
		{
			UEdGraphPin* AddPin = Node->Pins[Index];
			if (AddPin && AddPin != Pin && AddPin->Direction == Pin->Direction
				&& AddPin->PinType.PinCategory == UEdGraphSchema_Niagara::PinCategoryMisc
				&& AddPin->PinType.PinSubCategory == AddPinSubCategory)
			{
				Pin->PinType = AddPin->PinType;
				Pin->PinName = AddPin->PinName;
				Node->RemovePin(AddPin);
				return;
			}
		}
	}

	FProperty* FindCustomHlslProperty(UEdGraphNode* Node)
	{
		return Node ? Node->GetClass()->FindPropertyByName(TEXT("CustomHlsl")) : nullptr;
	}

	void SetCustomHlslReflected(UEdGraphNode* HlslNode, const FString& Code)
	{
		if (!HlslNode) return;
		FProperty* Prop = FindCustomHlslProperty(HlslNode);
		if (auto* StrProp = CastField<FStrProperty>(Prop))
		{
			HlslNode->Modify();
			StrProp->SetPropertyValue_InContainer(HlslNode, Code);
			FPropertyChangedEvent Evt(Prop, EPropertyChangeType::ValueSet);
			HlslNode->PostEditChangeProperty(Evt);
		}
	}

	FString GetCustomHlslReflected(UEdGraphNode* HlslNode)
	{
		FProperty* Prop = FindCustomHlslProperty(HlslNode);
		if (auto* StrProp = CastField<FStrProperty>(Prop))
		{
			return StrProp->GetPropertyValue_InContainer(HlslNode);
		}
		return FString();
	}

	/**
	 * Replicate UNiagaraNodeCustomHlsl::RebuildSignatureFromPins (which is protected and not
	 * exported across modules). We rebuild the function signature from the current pin set
	 * using the exported Schema->PinToNiagaraVariable helper and the public Signature UPROPERTY
	 * on UNiagaraNodeFunctionCall. This is the ONLY way to make a freshly-added Custom HLSL
	 * pin survive a subsequent compile: the alternative (triggering PostEditChangeProperty)
	 * runs RefreshFromExternalChanges → ReallocatePins(false), which rebuilds pins from the
	 * stale signature and silently wipes any pin that isn't in it yet.
	 *
	 * UNiagaraNodeWithDynamicPins::IsAddPin is also unexported, so we open-code the same check
	 * (Misc category, "DynamicAddPin" subcategory) from NiagaraNodeWithDynamicPins.cpp.
	 */
	void RebuildCustomHlslSignatureFromPins(UEdGraphNode* HlslNode)
	{
		auto* FnCall = Cast<UNiagaraNodeFunctionCall>(HlslNode);
		if (!FnCall) return;
		const UEdGraphSchema_Niagara* Schema = Cast<UEdGraphSchema_Niagara>(HlslNode->GetSchema());
		if (!Schema) return;

		HlslNode->Modify();
		FNiagaraFunctionSignature& Sig = FnCall->Signature;
		Sig.Inputs.Empty();
		Sig.Outputs.Empty();

		static const FName AddPinSubCategory(TEXT("DynamicAddPin"));

		for (UEdGraphPin* Pin : HlslNode->Pins)
		{
			if (!Pin) continue;
			// Skip "Add" placeholder pins (the "+" buttons on each side of the node).
			if (Pin->PinType.PinCategory == UEdGraphSchema_Niagara::PinCategoryMisc
				&& Pin->PinType.PinSubCategory == AddPinSubCategory)
			{
				continue;
			}
			if (Pin->Direction == EGPD_Input)
			{
				Sig.Inputs.Add(Schema->PinToNiagaraVariable(Pin, /*bNeedsValue*/true));
			}
			else
			{
				Sig.Outputs.Add(Schema->PinToNiagaraVariable(Pin, /*bNeedsValue*/false));
			}
		}
	}

	/** Build an FEdGraphPinType for a Niagara type using the exported schema helper. */
	FEdGraphPinType MakeNiagaraPinType(const FNiagaraTypeDefinition& Type)
	{
		return UEdGraphSchema_Niagara::TypeDefinitionToPinType(Type);
	}

	/**
	 * Instantiate a NiagaraEditor node by its UClass and add it to the graph, mirroring what
	 * FGraphNodeCreator<T>::Finalize() does. Used when the concrete class header is private.
	 */
	UEdGraphNode* SpawnNodeByClass(UNiagaraGraph* Graph, UClass* NodeClass, int32 PosX, int32 PosY)
	{
		if (!Graph || !NodeClass) return nullptr;
		UEdGraphNode* Node = NewObject<UEdGraphNode>(Graph, NodeClass, NAME_None, RF_Transactional);
		if (!Node) return nullptr;
		Graph->AddNode(Node, /*bFromUI*/false, /*bSelectNewNode*/false);
		Node->CreateNewGuid();
		Node->PostPlacedNewNode();
		Node->AllocateDefaultPins();
		Node->NodePosX = PosX;
		Node->NodePosY = PosY;
		return Node;
	}

	UEdGraphNode* FindNodeByGuid(UNiagaraGraph* Graph, const FString& NodeId)
	{
		if (!Graph) return nullptr;
		FGuid Guid;
		if (!FGuid::Parse(NodeId, Guid)) return nullptr;
		for (UEdGraphNode* Node : Graph->Nodes)
		{
			if (Node && Node->NodeGuid == Guid) return Node;
		}
		return nullptr;
	}

	UEdGraphPin* FindPinByName(UEdGraphNode* Node, const FString& PinName, EEdGraphPinDirection Direction, bool bConstrainDirection)
	{
		if (!Node) return nullptr;
		for (UEdGraphPin* Pin : Node->Pins)
		{
			if (!Pin) continue;
			if (bConstrainDirection && Pin->Direction != Direction) continue;
			if (Pin->PinName.ToString().Equals(PinName, ESearchCase::IgnoreCase) ||
			    Pin->GetDisplayName().ToString().Equals(PinName, ESearchCase::IgnoreCase))
			{
				return Pin;
			}
		}
		return nullptr;
	}

	/** Find the function-call (stack module) node by display name across all stage graphs of an emitter. */
	UNiagaraNodeFunctionCall* FindModuleNodeOnEmitter(FVersionedNiagaraEmitterData* EmitterData, const FString& ModuleName)
	{
		UNiagaraGraph* Graph = GetEmitterGraph(EmitterData);
		if (!Graph) return nullptr;
		TArray<UNiagaraNodeFunctionCall*> Calls;
		Graph->GetNodesOfClass<UNiagaraNodeFunctionCall>(Calls);
		for (UNiagaraNodeFunctionCall* Call : Calls)
		{
			if (!Call) continue;
			if (Call->GetFunctionName().Equals(ModuleName, ESearchCase::IgnoreCase))
			{
				return Call;
			}
			if (Call->FunctionScript && Call->FunctionScript->GetName().Equals(ModuleName, ESearchCase::IgnoreCase))
			{
				return Call;
			}
		}
		return nullptr;
	}

	UNiagaraGraph* GetScratchGraphFromCall(UNiagaraNodeFunctionCall* Call)
	{
		if (!Call || !Call->FunctionScript) return nullptr;
		auto* Src = Cast<UNiagaraScriptSource>(Call->FunctionScript->GetLatestSource());
		return Src ? Src->NodeGraph : nullptr;
	}

	/** Walk an emitter -> its scratch-pad scripts container, return the container even when null-on-disk. */
	UNiagaraScratchPadContainer* GetOrCreateScratchContainer(FNiagaraEmitterHandle* Handle, FVersionedNiagaraEmitterData* EmitterData)
	{
		if (!Handle || !EmitterData) return nullptr;
		if (EmitterData->ScratchPads)
		{
			return EmitterData->ScratchPads;
		}
		UNiagaraEmitter* OuterEmitter = Handle->GetInstance().Emitter;
		if (!OuterEmitter) return nullptr;
		UNiagaraScratchPadContainer* Container = NewObject<UNiagaraScratchPadContainer>(OuterEmitter, NAME_None, RF_Transactional);
		EmitterData->ScratchPads = Container;
		return Container;
	}

	UNiagaraNodeOutput* FindStageOutputNode(UNiagaraGraph* Graph, ENiagaraScriptUsage Usage, UNiagaraScript* StageScript)
	{
		if (!Graph) return nullptr;
		UNiagaraNodeOutput* Out = Graph->FindEquivalentOutputNode(Usage, StageScript ? StageScript->GetUsageId() : FGuid());
		if (Out) return Out;
		TArray<UNiagaraNodeOutput*> All;
		Graph->GetNodesOfClass<UNiagaraNodeOutput>(All);
		for (UNiagaraNodeOutput* O : All)
		{
			if (O && O->GetUsage() == Usage) return O;
		}
		return nullptr;
	}
} // anonymous namespace

// =====================================================================
// Lifecycle
// =====================================================================

FNiagaraScratchResult UNiagaraScratchPadService::CreateScratchModule(
	const FString& SystemPath,
	const FString& EmitterName,
	const FString& Stage,
	const FString& DesiredName)
{
	VIBEUE_REFUSE_ASSET_WRITE_DURING_PIE("NiagaraScratchPadService.create_scratch_module");
	FNiagaraScratchResult Result;
	UNiagaraSystem* System = LoadSystem(SystemPath);
	if (!System) { Result.Message = TEXT("System not found"); return Result; }

	FNiagaraEmitterHandle* Handle = FindEmitterHandle(System, EmitterName);
	if (!Handle) { Result.Message = TEXT("Emitter not found"); return Result; }

	FVersionedNiagaraEmitterData* EmitterData = Handle->GetEmitterData();
	if (!EmitterData) { Result.Message = TEXT("Emitter has no editable data"); return Result; }

	UNiagaraScratchPadContainer* Container = GetOrCreateScratchContainer(Handle, EmitterData);
	if (!Container) { Result.Message = TEXT("Could not access scratch-pad container"); return Result; }

	const ENiagaraScriptUsage TargetUsage = StageToUsage(Stage);
	UNiagaraScript* StageScript = GetStageScript(EmitterData, TargetUsage);
	UNiagaraGraph* EmitterGraph = GetEmitterGraph(EmitterData);
	if (!StageScript || !EmitterGraph) { Result.Message = TEXT("Emitter stage graph unavailable"); return Result; }

	UNiagaraNodeOutput* OutputNode = FindStageOutputNode(EmitterGraph, TargetUsage, StageScript);
	if (!OutputNode) { Result.Message = TEXT("No output node for the target stage"); return Result; }

	// Build the scratch UNiagaraScript by duplicating the engine's default module template,
	// matching what UNiagaraScratchPadViewModel::CreateNewScript does for Module-usage scripts.
	UObject* ScriptOuter = Container;
	if (!ScriptOuter->HasAnyFlags(RF_Transactional))
	{
		ScriptOuter->SetFlags(RF_Transactional);
	}
	ScriptOuter->Modify();

	const TCHAR* BaseName = DesiredName.IsEmpty() ? TEXT("ScratchModule") : *DesiredName;
	const FName UniqueName = GetUniqueScriptName(ScriptOuter, BaseName);

	// Duplicate the engine's DefaultModuleScript template (this is exactly what
	// UNiagaraScratchPadViewModel::CreateNewScript does for Module-usage scripts). We do not
	// fall back to UNiagaraScriptFactoryNew::InitializeScript: it is not exported across
	// modules in stock 5.7. The default template is always present in Niagara-enabled projects.
	UNiagaraScript* DefaultModule = Cast<UNiagaraScript>(GetDefault<UNiagaraEditorSettings>()->DefaultModuleScript.TryLoad());
	if (!DefaultModule
		|| Cast<UNiagaraScriptSource>(DefaultModule->GetLatestSource()) == nullptr
		|| Cast<UNiagaraScriptSource>(DefaultModule->GetLatestSource())->NodeGraph == nullptr)
	{
		Result.Message = TEXT("UNiagaraEditorSettings::DefaultModuleScript is missing or invalid - cannot create scratch module");
		return Result;
	}
	UNiagaraScript* NewScript = CastChecked<UNiagaraScript>(StaticDuplicateObject(DefaultModule, ScriptOuter, UniqueName));

	if (!NewScript) { Result.Message = TEXT("Failed to duplicate default module script"); return Result; }

	NewScript->ClearFlags(RF_Public | RF_Standalone);
	Container->Scripts.Add(NewScript);

	// Allow the script to live on the target stage's stack
	if (FVersionedNiagaraScriptData* ScriptData = NewScript->GetLatestScriptData())
	{
		ScriptData->ModuleUsageBitmask |= (1 << (int32)TargetUsage);
	}

	// Insert as a stack module at the end of the stage
	EmitterGraph->Modify();
	UNiagaraNodeFunctionCall* ModuleNode = FNiagaraStackGraphUtilities::AddScriptModuleToStack(
		NewScript, *OutputNode, INDEX_NONE, BaseName, FGuid());

	if (!ModuleNode)
	{
		// Rollback - leave the script in the container but report failure cleanly
		Result.Message = FString::Printf(TEXT("AddScriptModuleToStack returned null for %s/%s"), *EmitterName, *Stage);
		return Result;
	}

	System->MarkPackageDirty();
	System->RequestCompile(false);
	System->WaitForCompilationComplete();

	Result.bSuccess  = true;
	Result.Message   = TEXT("Scratch module created");
	Result.ModuleName = ModuleNode->GetFunctionName();
	Result.ScriptPath = NewScript->GetPathName();
	Result.NodeId    = ModuleNode->NodeGuid.ToString();
	return Result;
}

TArray<FString> UNiagaraScratchPadService::ListScratchModules(
	const FString& SystemPath,
	const FString& EmitterName)
{
	TArray<FString> Out;
	UNiagaraSystem* System = LoadSystem(SystemPath);
	if (!System) return Out;
	FNiagaraEmitterHandle* Handle = FindEmitterHandle(System, EmitterName);
	if (!Handle) return Out;
	FVersionedNiagaraEmitterData* EmitterData = Handle->GetEmitterData();
	if (!EmitterData || !EmitterData->ScratchPads) return Out;

	UNiagaraGraph* Graph = GetEmitterGraph(EmitterData);
	if (!Graph) return Out;

	TSet<UNiagaraScript*> ScratchScripts(EmitterData->ScratchPads->Scripts);

	TArray<UNiagaraNodeFunctionCall*> Calls;
	Graph->GetNodesOfClass<UNiagaraNodeFunctionCall>(Calls);
	for (UNiagaraNodeFunctionCall* Call : Calls)
	{
		if (Call && Call->FunctionScript && ScratchScripts.Contains(Call->FunctionScript))
		{
			Out.Add(Call->GetFunctionName());
		}
	}
	return Out;
}

// =====================================================================
// Inspection
// =====================================================================

TArray<FNiagaraScratchNodeInfo> UNiagaraScratchPadService::ListNodes(
	const FString& SystemPath,
	const FString& EmitterName,
	const FString& ModuleName)
{
	TArray<FNiagaraScratchNodeInfo> Out;
	UNiagaraSystem* System = LoadSystem(SystemPath);
	if (!System) return Out;
	FNiagaraEmitterHandle* Handle = FindEmitterHandle(System, EmitterName);
	if (!Handle) return Out;
	UNiagaraNodeFunctionCall* Call = FindModuleNodeOnEmitter(Handle->GetEmitterData(), ModuleName);
	UNiagaraGraph* Graph = GetScratchGraphFromCall(Call);
	if (!Graph) return Out;

	for (UEdGraphNode* Node : Graph->Nodes)
	{
		if (!Node) continue;
		FNiagaraScratchNodeInfo Info;
		Info.NodeId    = Node->NodeGuid.ToString();
		Info.NodeType  = GetNodeTypeLabel(Node);
		Info.Title     = Node->GetNodeTitle(ENodeTitleType::ListView).ToString();
		Info.PosX      = Node->NodePosX;
		Info.PosY      = Node->NodePosY;
		// UNiagaraNode exposes IsNodeEnabled but the base UEdGraphNode has EnabledState; both work.
		Info.bIsEnabled = (Node->GetDesiredEnabledState() == ENodeEnabledState::Enabled);
		Out.Add(Info);
	}
	return Out;
}

TArray<FNiagaraScratchPinInfo> UNiagaraScratchPadService::GetNodePins(
	const FString& SystemPath,
	const FString& EmitterName,
	const FString& ModuleName,
	const FString& NodeId)
{
	TArray<FNiagaraScratchPinInfo> Out;
	UNiagaraSystem* System = LoadSystem(SystemPath);
	if (!System) return Out;
	FNiagaraEmitterHandle* Handle = FindEmitterHandle(System, EmitterName);
	if (!Handle) return Out;
	UNiagaraNodeFunctionCall* Call = FindModuleNodeOnEmitter(Handle->GetEmitterData(), ModuleName);
	UNiagaraGraph* Graph = GetScratchGraphFromCall(Call);
	UEdGraphNode* Node  = FindNodeByGuid(Graph, NodeId);
	if (!Node) return Out;

	for (UEdGraphPin* Pin : Node->Pins)
	{
		if (!Pin) continue;
		FNiagaraScratchPinInfo Info;
		Info.PinName     = Pin->PinName.ToString();
		Info.Direction   = (Pin->Direction == EGPD_Input) ? TEXT("Input") : TEXT("Output");
		Info.TypeName    = Pin->PinType.PinSubCategoryObject.IsValid()
		                       ? Pin->PinType.PinSubCategoryObject->GetName()
		                       : Pin->PinType.PinCategory.ToString();
		Info.bIsConnected = Pin->LinkedTo.Num() > 0;
		Info.DefaultValue = Pin->DefaultValue;
		Info.PinId       = Pin->PinId.ToString();
		Out.Add(Info);
	}
	return Out;
}

TArray<FNiagaraScratchConnectionInfo> UNiagaraScratchPadService::ListConnections(
	const FString& SystemPath,
	const FString& EmitterName,
	const FString& ModuleName)
{
	TArray<FNiagaraScratchConnectionInfo> Out;
	UNiagaraSystem* System = LoadSystem(SystemPath);
	if (!System) return Out;
	FNiagaraEmitterHandle* Handle = FindEmitterHandle(System, EmitterName);
	if (!Handle) return Out;
	UNiagaraNodeFunctionCall* Call = FindModuleNodeOnEmitter(Handle->GetEmitterData(), ModuleName);
	UNiagaraGraph* Graph = GetScratchGraphFromCall(Call);
	if (!Graph) return Out;

	// Each link is reported once (from the OUTPUT side).
	for (UEdGraphNode* Node : Graph->Nodes)
	{
		if (!Node) continue;
		for (UEdGraphPin* Pin : Node->Pins)
		{
			if (!Pin || Pin->Direction != EGPD_Output) continue;
			for (UEdGraphPin* Linked : Pin->LinkedTo)
			{
				if (!Linked || !Linked->GetOwningNode()) continue;
				FNiagaraScratchConnectionInfo C;
				C.FromNodeId = Node->NodeGuid.ToString();
				C.FromPin    = Pin->PinName.ToString();
				C.ToNodeId   = Linked->GetOwningNode()->NodeGuid.ToString();
				C.ToPin      = Linked->PinName.ToString();
				Out.Add(C);
			}
		}
	}
	return Out;
}

// =====================================================================
// Node authoring
// =====================================================================

FNiagaraScratchResult UNiagaraScratchPadService::AddNode(
	const FString& SystemPath,
	const FString& EmitterName,
	const FString& ModuleName,
	const FString& NodeType,
	int32 PosX,
	int32 PosY)
{
	VIBEUE_REFUSE_ASSET_WRITE_DURING_PIE("NiagaraScratchPadService.add_node");
	FNiagaraScratchResult R;
	UNiagaraSystem* System = LoadSystem(SystemPath);
	if (!System) { R.Message = TEXT("System not found"); return R; }
	FNiagaraEmitterHandle* Handle = FindEmitterHandle(System, EmitterName);
	if (!Handle) { R.Message = TEXT("Emitter not found"); return R; }
	UNiagaraNodeFunctionCall* Call = FindModuleNodeOnEmitter(Handle->GetEmitterData(), ModuleName);
	UNiagaraGraph* Graph = GetScratchGraphFromCall(Call);
	if (!Graph) { R.Message = TEXT("Scratch module not found"); return R; }

	Graph->Modify();

	UEdGraphNode* New = nullptr;
	if (NodeType.Equals(TEXT("MapGet"), ESearchCase::IgnoreCase))
	{
		UClass* C = GetMapGetClass();
		if (!C) { R.Message = TEXT("NiagaraNodeParameterMapGet class not loaded"); return R; }
		New = SpawnNodeByClass(Graph, C, PosX, PosY);
	}
	else if (NodeType.Equals(TEXT("MapSet"), ESearchCase::IgnoreCase))
	{
		UClass* C = GetMapSetClass();
		if (!C) { R.Message = TEXT("NiagaraNodeParameterMapSet class not loaded"); return R; }
		New = SpawnNodeByClass(Graph, C, PosX, PosY);
	}
	else if (NodeType.Equals(TEXT("If"), ESearchCase::IgnoreCase))
	{
		UClass* C = GetIfClass();
		if (!C) { R.Message = TEXT("NiagaraNodeIf class not loaded"); return R; }
		New = SpawnNodeByClass(Graph, C, PosX, PosY);
	}
	else if (NodeType.Equals(TEXT("Input"), ESearchCase::IgnoreCase))
	{
		FGraphNodeCreator<UNiagaraNodeInput> Creator(*Graph);
		UNiagaraNodeInput* N = Creator.CreateNode();
		N->NodePosX = PosX; N->NodePosY = PosY;
		// Caller can use add_pin with a typed parameter; leave Input.Variable unset for now.
		Creator.Finalize();
		New = N;
	}
	else
	{
		R.Message = FString::Printf(TEXT("Unknown NodeType '%s' - use MapGet, MapSet, If, Input, or call add_op_node / add_custom_hlsl_node"), *NodeType);
		return R;
	}

	if (!New) { R.Message = TEXT("Node creation returned null"); return R; }
	Graph->NotifyGraphChanged();
	System->MarkPackageDirty();

	R.bSuccess = true;
	R.Message  = TEXT("Node added");
	R.NodeId   = New->NodeGuid.ToString();
	return R;
}

FNiagaraScratchResult UNiagaraScratchPadService::AddOpNode(
	const FString& SystemPath,
	const FString& EmitterName,
	const FString& ModuleName,
	const FString& OpName,
	int32 PosX,
	int32 PosY)
{
	VIBEUE_REFUSE_ASSET_WRITE_DURING_PIE("NiagaraScratchPadService.add_op_node");
	FNiagaraScratchResult R;
	UNiagaraSystem* System = LoadSystem(SystemPath);
	if (!System) { R.Message = TEXT("System not found"); return R; }
	FNiagaraEmitterHandle* Handle = FindEmitterHandle(System, EmitterName);
	if (!Handle) { R.Message = TEXT("Emitter not found"); return R; }
	UNiagaraNodeFunctionCall* Call = FindModuleNodeOnEmitter(Handle->GetEmitterData(), ModuleName);
	UNiagaraGraph* Graph = GetScratchGraphFromCall(Call);
	if (!Graph) { R.Message = TEXT("Scratch module not found"); return R; }

	Graph->Modify();
	FGraphNodeCreator<UNiagaraNodeOp> Creator(*Graph);
	UNiagaraNodeOp* N = Creator.CreateNode();

	// Accept either full "Namespace::Op" or a bare op name (try Numeric:: prefix).
	const FName Direct(*OpName);
	const FName Namespaced(*FString::Printf(TEXT("Numeric::%s"), *OpName));
	N->OpName = OpName.Contains(TEXT("::")) ? Direct : Namespaced;
	N->NodePosX = PosX; N->NodePosY = PosY;
	Creator.Finalize();

	Graph->NotifyGraphChanged();
	System->MarkPackageDirty();

	R.bSuccess = true;
	R.Message  = FString::Printf(TEXT("Op node added (%s)"), *N->OpName.ToString());
	R.NodeId   = N->NodeGuid.ToString();
	return R;
}

FNiagaraScratchResult UNiagaraScratchPadService::AddCustomHlslNode(
	const FString& SystemPath,
	const FString& EmitterName,
	const FString& ModuleName,
	const FString& Code,
	int32 PosX,
	int32 PosY)
{
	VIBEUE_REFUSE_ASSET_WRITE_DURING_PIE("NiagaraScratchPadService.add_custom_hlsl_node");
	FNiagaraScratchResult R;
	UNiagaraSystem* System = LoadSystem(SystemPath);
	if (!System) { R.Message = TEXT("System not found"); return R; }
	FNiagaraEmitterHandle* Handle = FindEmitterHandle(System, EmitterName);
	if (!Handle) { R.Message = TEXT("Emitter not found"); return R; }
	UNiagaraNodeFunctionCall* Call = FindModuleNodeOnEmitter(Handle->GetEmitterData(), ModuleName);
	UNiagaraGraph* Graph = GetScratchGraphFromCall(Call);
	if (!Graph) { R.Message = TEXT("Scratch module not found"); return R; }

	Graph->Modify();
	FGraphNodeCreator<UNiagaraNodeCustomHlsl> Creator(*Graph);
	UNiagaraNodeCustomHlsl* N = Creator.CreateNode();
	N->NodePosX = PosX; N->NodePosY = PosY;
	Creator.Finalize();
	SetCustomHlslReflected(N, Code);

	Graph->NotifyGraphChanged();
	System->MarkPackageDirty();

	R.bSuccess = true;
	R.Message  = TEXT("Custom HLSL node added");
	R.NodeId   = N->NodeGuid.ToString();
	return R;
}

bool UNiagaraScratchPadService::SetCustomHlslCode(
	const FString& SystemPath,
	const FString& EmitterName,
	const FString& ModuleName,
	const FString& NodeId,
	const FString& Code)
{
	VIBEUE_REFUSE_ASSET_WRITE_DURING_PIE("NiagaraScratchPadService.set_custom_hlsl_code");
	UNiagaraSystem* System = LoadSystem(SystemPath);
	if (!System) return false;
	FNiagaraEmitterHandle* Handle = FindEmitterHandle(System, EmitterName);
	if (!Handle) return false;
	UNiagaraNodeFunctionCall* Call = FindModuleNodeOnEmitter(Handle->GetEmitterData(), ModuleName);
	UNiagaraGraph* Graph = GetScratchGraphFromCall(Call);
	UEdGraphNode* Node = FindNodeByGuid(Graph, NodeId);
	auto* Hlsl = Cast<UNiagaraNodeCustomHlsl>(Node);
	if (!Hlsl) return false;
	SetCustomHlslReflected(Hlsl, Code);
	Graph->NotifyGraphChanged();
	System->MarkPackageDirty();
	return true;
}

FString UNiagaraScratchPadService::GetCustomHlslCode(
	const FString& SystemPath,
	const FString& EmitterName,
	const FString& ModuleName,
	const FString& NodeId)
{
	UNiagaraSystem* System = LoadSystem(SystemPath);
	if (!System) return FString();
	FNiagaraEmitterHandle* Handle = FindEmitterHandle(System, EmitterName);
	if (!Handle) return FString();
	UNiagaraNodeFunctionCall* Call = FindModuleNodeOnEmitter(Handle->GetEmitterData(), ModuleName);
	UNiagaraGraph* Graph = GetScratchGraphFromCall(Call);
	UEdGraphNode* Node = FindNodeByGuid(Graph, NodeId);
	if (auto* Hlsl = Cast<UNiagaraNodeCustomHlsl>(Node))
	{
		return GetCustomHlslReflected(Hlsl);
	}
	return FString();
}

FNiagaraScratchResult UNiagaraScratchPadService::AddPin(
	const FString& SystemPath,
	const FString& EmitterName,
	const FString& ModuleName,
	const FString& NodeId,
	const FString& Direction,
	const FString& TypeName,
	const FString& PinName)
{
	VIBEUE_REFUSE_ASSET_WRITE_DURING_PIE("NiagaraScratchPadService.add_pin");
	FNiagaraScratchResult R;
	UNiagaraSystem* System = LoadSystem(SystemPath);
	if (!System) { R.Message = TEXT("System not found"); return R; }
	FNiagaraEmitterHandle* Handle = FindEmitterHandle(System, EmitterName);
	if (!Handle) { R.Message = TEXT("Emitter not found"); return R; }
	UNiagaraNodeFunctionCall* Call = FindModuleNodeOnEmitter(Handle->GetEmitterData(), ModuleName);
	UNiagaraGraph* Graph = GetScratchGraphFromCall(Call);
	UEdGraphNode* Node = FindNodeByGuid(Graph, NodeId);
	if (!Node) { R.Message = TEXT("Node not found"); return R; }

	FNiagaraTypeDefinition Type;
	if (!ResolveType(TypeName, Type)) { R.Message = FString::Printf(TEXT("Unknown TypeName '%s'"), *TypeName); return R; }

	const EEdGraphPinDirection Dir = Direction.Equals(TEXT("Output"), ESearchCase::IgnoreCase) ? EGPD_Output : EGPD_Input;

	Node->Modify();

	// We bypass UNiagaraNodeWithDynamicPins::AddParameterPin / RequestNewTypedPin (declared in a
	// public header but not exported across modules) and call UEdGraphNode::CreatePin directly
	// with the pin type produced by UEdGraphSchema_Niagara::TypeDefinitionToPinType (exported).
	// For parameter-map nodes the pin name IS the variable name (already namespaced); for the
	// Custom HLSL node we trigger a signature rebuild via PostEditChangeProperty on CustomHlsl.
	const FEdGraphPinType PinType = MakeNiagaraPinType(Type);

	UEdGraphPin* NewPin = nullptr;
	if (IsMapGet(Node))
	{
		const FString Namespaced = NormalizeNamespacedName(PinName, TEXT("Module"));
		NewPin = AddMapParameterPin(Cast<UNiagaraNodeWithDynamicPins>(Node), EGPD_Output, PinType, FName(*Namespaced));
	}
	else if (IsMapSet(Node))
	{
		const FString Namespaced = NormalizeNamespacedName(PinName, TEXT("Output"));
		NewPin = AddMapParameterPin(Cast<UNiagaraNodeWithDynamicPins>(Node), EGPD_Input, PinType, FName(*Namespaced));
	}
	else if (Node->IsA<UNiagaraNodeCustomHlsl>())
	{
		UNiagaraNodeCustomHlsl* HlslNode = Cast<UNiagaraNodeCustomHlsl>(Node);
		const FNiagaraFunctionSignature SignatureBefore = HlslNode->Signature;
		NewPin = AddMapParameterPin(HlslNode, Dir, PinType, FName(*PinName));
		// The node's OnNewTypedPinAdded turns the name into a valid, unique HLSL symbol: a keyword becomes
		// <KEYWORD>_VAR ("Packed" -> "PACKED_VAR"), other characters ASC<code>, a name the node already
		// has gets a suffix. Connections and HLSL by the requested name would then miss the pin, so take
		// it back out and refuse. Case is ignored, as FindPinByName does.
		if (NewPin && !NewPin->PinName.ToString().Equals(PinName, ESearchCase::IgnoreCase))
		{
			const FString Renamed = NewPin->PinName.ToString();
			// The hook also marked the pin for an inline rename in the graph editor; clear that first.
			StaticCast<UNiagaraNode*>(HlslNode)->CancelEditablePinName(FText::GetEmpty(), NewPin);
			UndoAddMapParameterPin(Node, NewPin);
			HlslNode->Signature = SignatureBefore;
			R.Message = FString::Printf(TEXT("Pin name '%s' cannot be used on a Custom HLSL node: Niagara would ")
				TEXT("rename it to '%s' to make a valid, unique HLSL symbol (for example an HLSL keyword, a ")
				TEXT("character HLSL does not allow, or a name the node already has). No pin was added; choose ")
				TEXT("another name."), *PinName, *Renamed);
			return R;
		}
		// Rebuild the script signature so the new pin participates in compilation.
		// Must NOT route through PostEditChangeProperty - that calls RefreshFromExternalChanges
		// which calls ReallocatePins(false) which rebuilds pins from the stale signature
		// and wipes the new pin. We rebuild Signature directly from the current pin set.
		RebuildCustomHlslSignatureFromPins(Node);
	}
	else if (Cast<UNiagaraNodeWithDynamicPins>(Node) != nullptr)
	{
		// Generic dynamic-pin node (Op, If, etc.)
		NewPin = Node->CreatePin(Dir, PinType, FName(*PinName));
	}
	else
	{
		R.Message = TEXT("Node type does not support dynamic pins");
		return R;
	}

	if (!NewPin) { R.Message = TEXT("CreatePin returned null"); return R; }
	R.bSuccess = true; R.Message = NewPin->PinName.ToString(); R.NodeId = NodeId;

	Graph->NotifyGraphChanged();
	System->MarkPackageDirty();
	return R;
}

bool UNiagaraScratchPadService::DeleteNode(
	const FString& SystemPath,
	const FString& EmitterName,
	const FString& ModuleName,
	const FString& NodeId)
{
	VIBEUE_REFUSE_ASSET_WRITE_DURING_PIE("NiagaraScratchPadService.delete_node");
	UNiagaraSystem* System = LoadSystem(SystemPath);
	if (!System) return false;
	FNiagaraEmitterHandle* Handle = FindEmitterHandle(System, EmitterName);
	if (!Handle) return false;
	UNiagaraNodeFunctionCall* Call = FindModuleNodeOnEmitter(Handle->GetEmitterData(), ModuleName);
	UNiagaraGraph* Graph = GetScratchGraphFromCall(Call);
	UEdGraphNode* Node = FindNodeByGuid(Graph, NodeId);
	if (!Node) return false;
	Graph->Modify();
	Node->Modify();
	Node->BreakAllNodeLinks();
	Graph->RemoveNode(Node);
	Graph->NotifyGraphChanged();
	System->MarkPackageDirty();
	return true;
}

bool UNiagaraScratchPadService::SetNodePosition(
	const FString& SystemPath,
	const FString& EmitterName,
	const FString& ModuleName,
	const FString& NodeId,
	int32 PosX,
	int32 PosY)
{
	VIBEUE_REFUSE_ASSET_WRITE_DURING_PIE("NiagaraScratchPadService.set_node_position");
	UNiagaraSystem* System = LoadSystem(SystemPath);
	if (!System) return false;
	FNiagaraEmitterHandle* Handle = FindEmitterHandle(System, EmitterName);
	if (!Handle) return false;
	UNiagaraNodeFunctionCall* Call = FindModuleNodeOnEmitter(Handle->GetEmitterData(), ModuleName);
	UNiagaraGraph* Graph = GetScratchGraphFromCall(Call);
	UEdGraphNode* Node = FindNodeByGuid(Graph, NodeId);
	if (!Node) return false;
	Node->Modify();
	Node->NodePosX = PosX;
	Node->NodePosY = PosY;
	System->MarkPackageDirty();
	return true;
}

// =====================================================================
// Wiring
// =====================================================================

bool UNiagaraScratchPadService::ConnectPins(
	const FString& SystemPath,
	const FString& EmitterName,
	const FString& ModuleName,
	const FString& FromNodeId,
	const FString& FromPin,
	const FString& ToNodeId,
	const FString& ToPin)
{
	VIBEUE_REFUSE_ASSET_WRITE_DURING_PIE("NiagaraScratchPadService.connect_pins");
	UNiagaraSystem* System = LoadSystem(SystemPath);
	if (!System) return false;
	FNiagaraEmitterHandle* Handle = FindEmitterHandle(System, EmitterName);
	if (!Handle) return false;
	UNiagaraNodeFunctionCall* Call = FindModuleNodeOnEmitter(Handle->GetEmitterData(), ModuleName);
	UNiagaraGraph* Graph = GetScratchGraphFromCall(Call);
	if (!Graph) return false;

	UEdGraphNode* FromN = FindNodeByGuid(Graph, FromNodeId);
	UEdGraphNode* ToN   = FindNodeByGuid(Graph, ToNodeId);
	if (!FromN || !ToN) return false;

	UEdGraphPin* PinA = FindPinByName(FromN, FromPin, EGPD_Output, /*constrain*/true);
	UEdGraphPin* PinB = FindPinByName(ToN,   ToPin,   EGPD_Input,  /*constrain*/true);
	if (!PinA || !PinB) return false;

	const UEdGraphSchema* Schema = Graph->GetSchema();
	if (!Schema) return false;

	Graph->Modify();
	const bool bConnected = Schema->TryCreateConnection(PinA, PinB);
	if (bConnected)
	{
		Graph->NotifyGraphChanged();
		System->MarkPackageDirty();
	}
	return bConnected;
}

bool UNiagaraScratchPadService::DisconnectPin(
	const FString& SystemPath,
	const FString& EmitterName,
	const FString& ModuleName,
	const FString& NodeId,
	const FString& PinName)
{
	VIBEUE_REFUSE_ASSET_WRITE_DURING_PIE("NiagaraScratchPadService.disconnect_pin");
	UNiagaraSystem* System = LoadSystem(SystemPath);
	if (!System) return false;
	FNiagaraEmitterHandle* Handle = FindEmitterHandle(System, EmitterName);
	if (!Handle) return false;
	UNiagaraNodeFunctionCall* Call = FindModuleNodeOnEmitter(Handle->GetEmitterData(), ModuleName);
	UNiagaraGraph* Graph = GetScratchGraphFromCall(Call);
	UEdGraphNode* Node = FindNodeByGuid(Graph, NodeId);
	if (!Node) return false;
	UEdGraphPin* Pin = FindPinByName(Node, PinName, EGPD_Input, /*constrain*/false);
	if (!Pin) return false;

	Graph->Modify();
	Pin->BreakAllPinLinks();
	Graph->NotifyGraphChanged();
	System->MarkPackageDirty();
	return true;
}

// =====================================================================
// Module signature helpers
// =====================================================================

namespace
{
	/** Find any existing node of the given class in a graph (linear scan; graphs are small). */
	UEdGraphNode* FindFirstNodeOfClass(UNiagaraGraph* Graph, UClass* Cls)
	{
		if (!Graph || !Cls) return nullptr;
		for (UEdGraphNode* N : Graph->Nodes)
		{
			if (N && N->IsA(Cls)) return N;
		}
		return nullptr;
	}

	/** Return an existing Map Get node from the graph, or spawn one. Returned as the public base class. */
	UNiagaraNodeWithDynamicPins* GetOrCreateMapGet(UNiagaraGraph* Graph)
	{
		UClass* Cls = GetMapGetClass();
		if (!Graph || !Cls) return nullptr;
		if (UEdGraphNode* Existing = FindFirstNodeOfClass(Graph, Cls))
		{
			return Cast<UNiagaraNodeWithDynamicPins>(Existing);
		}
		Graph->Modify();
		return Cast<UNiagaraNodeWithDynamicPins>(SpawnNodeByClass(Graph, Cls, -200, 0));
	}

	UNiagaraNodeWithDynamicPins* GetOrCreateMapSet(UNiagaraGraph* Graph)
	{
		UClass* Cls = GetMapSetClass();
		if (!Graph || !Cls) return nullptr;
		if (UEdGraphNode* Existing = FindFirstNodeOfClass(Graph, Cls))
		{
			return Cast<UNiagaraNodeWithDynamicPins>(Existing);
		}
		Graph->Modify();
		return Cast<UNiagaraNodeWithDynamicPins>(SpawnNodeByClass(Graph, Cls, 400, 0));
	}
}

FNiagaraScratchResult UNiagaraScratchPadService::AddModuleInput(
	const FString& SystemPath,
	const FString& EmitterName,
	const FString& ModuleName,
	const FString& InputName,
	const FString& TypeName)
{
	VIBEUE_REFUSE_ASSET_WRITE_DURING_PIE("NiagaraScratchPadService.add_module_input");
	FNiagaraScratchResult R;
	UNiagaraSystem* System = LoadSystem(SystemPath);
	if (!System) { R.Message = TEXT("System not found"); return R; }
	FNiagaraEmitterHandle* Handle = FindEmitterHandle(System, EmitterName);
	if (!Handle) { R.Message = TEXT("Emitter not found"); return R; }
	UNiagaraNodeFunctionCall* Call = FindModuleNodeOnEmitter(Handle->GetEmitterData(), ModuleName);
	UNiagaraGraph* Graph = GetScratchGraphFromCall(Call);
	if (!Graph) { R.Message = TEXT("Scratch module not found"); return R; }

	FNiagaraTypeDefinition Type;
	if (!ResolveType(TypeName, Type)) { R.Message = FString::Printf(TEXT("Unknown TypeName '%s'"), *TypeName); return R; }

	UNiagaraNodeWithDynamicPins* MapGet = GetOrCreateMapGet(Graph);
	if (!MapGet) { R.Message = TEXT("Could not find/create Map Get"); return R; }

	const FString Namespaced = NormalizeNamespacedName(InputName, TEXT("Module"));

	// Idempotent: a Module.<name> output pin may already exist (a repeated call, or a re-run of
	// the same setup). Reuse it instead of creating a second pin with the same name - duplicate
	// Map Get outputs corrupt the module signature and break compilation.
	for (UEdGraphPin* P : MapGet->Pins)
	{
		if (P && P->Direction == EGPD_Output && P->PinName == FName(*Namespaced))
		{
			R.bSuccess = true;
			R.Message  = P->PinName.ToString();
			R.NodeId   = MapGet->NodeGuid.ToString();
			return R;
		}
	}

	MapGet->Modify();
	const FEdGraphPinType PinType = MakeNiagaraPinType(Type);
	UEdGraphPin* NewPin = AddMapParameterPin(MapGet, EGPD_Output, PinType, FName(*Namespaced));
	if (!NewPin) { R.Message = TEXT("CreatePin returned null"); return R; }

	Graph->NotifyGraphChanged();
	System->MarkPackageDirty();

	R.bSuccess = true;
	R.Message  = NewPin->PinName.ToString();
	R.NodeId   = MapGet->NodeGuid.ToString();
	return R;
}

FNiagaraScratchResult UNiagaraScratchPadService::AddModuleOutput(
	const FString& SystemPath,
	const FString& EmitterName,
	const FString& ModuleName,
	const FString& OutputName,
	const FString& TypeName)
{
	VIBEUE_REFUSE_ASSET_WRITE_DURING_PIE("NiagaraScratchPadService.add_module_output");
	FNiagaraScratchResult R;
	UNiagaraSystem* System = LoadSystem(SystemPath);
	if (!System) { R.Message = TEXT("System not found"); return R; }
	FNiagaraEmitterHandle* Handle = FindEmitterHandle(System, EmitterName);
	if (!Handle) { R.Message = TEXT("Emitter not found"); return R; }
	UNiagaraNodeFunctionCall* Call = FindModuleNodeOnEmitter(Handle->GetEmitterData(), ModuleName);
	UNiagaraGraph* Graph = GetScratchGraphFromCall(Call);
	if (!Graph) { R.Message = TEXT("Scratch module not found"); return R; }

	FNiagaraTypeDefinition Type;
	if (!ResolveType(TypeName, Type)) { R.Message = FString::Printf(TEXT("Unknown TypeName '%s'"), *TypeName); return R; }

	UNiagaraNodeWithDynamicPins* MapSet = GetOrCreateMapSet(Graph);
	if (!MapSet) { R.Message = TEXT("Could not find/create Map Set"); return R; }

	const FString Namespaced = NormalizeNamespacedName(OutputName, TEXT("Output"));

	// Idempotent: a Particles.<name> (or Output.<name>) write pin may already exist. Reuse it
	// instead of adding a duplicate. Two input pins of the same name on the Map Set both wired
	// to a source produce duplicate writes to one attribute, which makes the compiled system
	// invalid ("System is invalid after compilation"). This is the single most common way a
	// caller corrupts the stack: calling add_module_output more than once for the same output.
	for (UEdGraphPin* P : MapSet->Pins)
	{
		if (P && P->Direction == EGPD_Input && P->PinName == FName(*Namespaced))
		{
			R.bSuccess = true;
			R.Message  = P->PinName.ToString();
			R.NodeId   = MapSet->NodeGuid.ToString();
			return R;
		}
	}

	MapSet->Modify();
	const FEdGraphPinType PinType = MakeNiagaraPinType(Type);
	UEdGraphPin* NewPin = AddMapParameterPin(MapSet, EGPD_Input, PinType, FName(*Namespaced));
	if (!NewPin) { R.Message = TEXT("CreatePin returned null"); return R; }

	Graph->NotifyGraphChanged();
	System->MarkPackageDirty();

	R.bSuccess = true;
	R.Message  = NewPin->PinName.ToString();
	R.NodeId   = MapSet->NodeGuid.ToString();
	return R;
}

// =====================================================================
// Apply
// =====================================================================

namespace
{
	// A scratch module left with duplicate same-named pins on a Map Get/Set node (the
	// pre-7bca8ce non-idempotency, or manual edits) makes ANY later system compile fire
	// a fatal "Array index out of bounds" assert inside ReallocatePins — taking down the
	// editor. Detect it up front so ApplyChanges can refuse with a clear error instead
	// (issue #432).
	bool ValidateScratchGraphsForCompile(UNiagaraSystem* System, FString& OutError)
	{
		for (const FNiagaraEmitterHandle& Handle : System->GetEmitterHandles())
		{
			const FVersionedNiagaraEmitterData* EmitterData = Handle.GetEmitterData();
			if (!EmitterData || !EmitterData->ScratchPads) continue;
			for (UNiagaraScript* Scratch : EmitterData->ScratchPads->Scripts)
			{
				if (!Scratch) continue;
				const auto* Src = Cast<UNiagaraScriptSource>(Scratch->GetLatestSource());
				if (!Src || !Src->NodeGraph) continue;

				for (UEdGraphNode* Node : Src->NodeGraph->Nodes)
				{
					if (!IsMapGet(Node) && !IsMapSet(Node)) continue;

					TSet<FName> InputNames;
					TSet<FName> OutputNames;
					for (const UEdGraphPin* Pin : Node->Pins)
					{
						if (!Pin) continue;
						// Engine-created Map Get defaults are unnamed input pins, one
						// per output. They are not duplicate parameter declarations.
						if (IsMapGet(Node) && Pin->Direction == EGPD_Input && Pin->PinName.IsNone()) continue;
						TSet<FName>& Names = (Pin->Direction == EGPD_Input) ? InputNames : OutputNames;
						bool bAlreadyThere = false;
						Names.Add(Pin->PinName, &bAlreadyThere);
						if (bAlreadyThere)
						{
							OutError = FString::Printf(
								TEXT("Scratch module '%s' (emitter '%s') has duplicate %s pins named '%s' on a %s node (%s) — compiling this graph would crash the editor. Remove the duplicate pin (remove_node_pin) before apply_changes."),
								*Scratch->GetName(), *Handle.GetName().ToString(),
								Pin->Direction == EGPD_Input ? TEXT("input") : TEXT("output"),
								*Pin->PinName.ToString(),
								IsMapGet(Node) ? TEXT("MapGet") : TEXT("MapSet"),
								*Node->NodeGuid.ToString());
							return false;
						}
					}
				}
			}
		}
		return true;
	}

	// True when a GPU shader that should exist does not, although nothing is waiting to compile: a failed compile can
	// leave no messages at all (seen on the per-script path, which queues two identical jobs). A missing shader is
	// expected when shader compiling is off, the translation failed (reported as such) or the platform skips it.
	bool IsGpuShaderMissing(const UNiagaraSystem& System, const UNiagaraScript& Script)
	{
#if WITH_EDITORONLY_DATA
		const FNiagaraVMExecutableData& VMData = Script.GetVMExecutableData();
		// The platform Niagara compiles for. Not the shader resource's: it has none until a compile reaches it, which
		// never happens for a shader the platform skips.
		const EShaderPlatform Platform = GShaderPlatformForFeatureLevel[UNiagaraScript::GetPreviewFeatureLevel()];
		return AllowShaderCompiling() && !System.HasOutstandingCompilationRequests()
			&& VMData.LastCompileStatus != ENiagaraScriptCompileStatus::NCS_Error
			&& !VMData.LastHlslTranslationGPU.IsEmpty() && Platform < SP_NumPlatforms && Script.ShouldCompile(Platform)
			&& !Script.DidScriptCompilationSucceed(/*bGPUScript=*/true);
#else
		return false;
#endif
	}

	// Collect the real Niagara compiler diagnostics from every script in the system.
	void CollectCompileMessages(UNiagaraSystem* System, bool bErrorsOnly, TArray<FString>& OutMessages)
	{
		TArray<TPair<FString, UNiagaraScript*>> Scripts;
		Scripts.Emplace(TEXT("SystemSpawn"), System->GetSystemSpawnScript());
		Scripts.Emplace(TEXT("SystemUpdate"), System->GetSystemUpdateScript());
		for (const FNiagaraEmitterHandle& Handle : System->GetEmitterHandles())
		{
			const FVersionedNiagaraEmitterData* EmitterData = Handle.GetEmitterData();
			// The system compile leaves disabled emitters out, so anything they still hold is not about this system.
			if (!EmitterData || !Handle.GetIsEnabled()) continue;
			TArray<UNiagaraScript*> EmitterScripts;
			EmitterData->GetScripts(EmitterScripts, /*bCompilableOnly=*/true);
			for (UNiagaraScript* Script : EmitterScripts)
			{
				Scripts.Emplace(Handle.GetName().ToString(), Script);
			}
		}

		for (const TPair<FString, UNiagaraScript*>& Entry : Scripts)
		{
			UNiagaraScript* Script = Entry.Value;
			if (!Script) continue;

#if WITH_EDITORONLY_DATA
			const FNiagaraVMExecutableData& VMData = Script->GetVMExecutableData();
			if (VMData.LastCompileStatus == ENiagaraScriptCompileStatus::NCS_Error)
			{
				if (!VMData.ErrorMsg.IsEmpty())
				{
					OutMessages.Add(FString::Printf(TEXT("Error: [%s/%s] %s"), *Entry.Key, *Script->GetName(), *VMData.ErrorMsg));
				}
				else if (!VMData.LastCompileEvents.ContainsByPredicate([](const FNiagaraCompileEvent& Event)
					{ return Event.Severity == FNiagaraCompileEventSeverity::Error; }))
				{
					OutMessages.Add(FString::Printf(TEXT("Error: [%s/%s] compile failed without a compiler message"),
						*Entry.Key, *Script->GetName()));
				}
			}
			for (const FNiagaraCompileEvent& Event : VMData.LastCompileEvents)
			{
				const bool bIsError = Event.Severity == FNiagaraCompileEventSeverity::Error;
				const bool bIsWarning = Event.Severity == FNiagaraCompileEventSeverity::Warning;
				if (!bIsError && (bErrorsOnly || !bIsWarning))
				{
					continue;
				}
				OutMessages.Add(FString::Printf(TEXT("%s: [%s/%s] %s%s"),
					bIsError ? TEXT("Error") : TEXT("Warning"),
					*Entry.Key, *Script->GetName(),
					*Event.Message,
					Event.NodeGuid.IsValid() ? *FString::Printf(TEXT(" (node %s)"), *Event.NodeGuid.ToString()) : TEXT("")));
			}

			// GPU sim HLSL can pass the Niagara translator and still fail in the shader compiler, whose messages
			// are on the compute script's shader resource, not in the VM data. Read them only once that compile has
			// finished, and split them as the Niagara editor does: "err0r" marks an error. GetScripts lists the
			// compute script only for GPU sim emitters, so a CPU emitter's leftover messages are never read.
			const FNiagaraShaderScript* Shader = Script->GetRenderThreadScript();
			if (Script->GetUsage() != ENiagaraScriptUsage::ParticleGPUComputeScript
				|| !Shader || Script->IsScriptCompilationPending(/*bGPUScript=*/true))
			{
				continue;
			}
			bool bHasShaderError = false;
			for (const FString& ShaderMessage : Shader->GetCompileErrors())
			{
				const bool bIsError = ShaderMessage.Contains(TEXT("err0r"));
				bHasShaderError |= bIsError;
				if (bIsError || !bErrorsOnly)
				{
					OutMessages.AddUnique(FString::Printf(TEXT("%s: [%s/%s] %s"),
						bIsError ? TEXT("Error") : TEXT("Warning"), *Entry.Key, *Script->GetName(), *ShaderMessage));
				}
			}

			if (!bHasShaderError && IsGpuShaderMissing(*System, *Script))
			{
				OutMessages.Add(FString::Printf(TEXT("Error: [%s/%s] the GPU shader did not compile; see the output log"),
					*Entry.Key, *Script->GetName()));
			}
#endif
		}
	}
}

bool UNiagaraScratchPadService::ApplyChanges(const FString& SystemPath)
{
	VIBEUE_REFUSE_ASSET_WRITE_DURING_PIE("NiagaraScratchPadService.apply_changes");
	UNiagaraSystem* System = LoadSystem(SystemPath);
	if (!System) return false;

	// Refuse to compile a corrupt scratch graph — the engine assert it would fire is fatal.
	FString ValidationError;
	if (!ValidateScratchGraphsForCompile(System, ValidationError))
	{
		UE_LOG(LogTemp, Error, TEXT("ApplyChanges: %s"), *ValidationError);
		return false;
	}

	// Broadcast the native scratch-apply event so existing stack views refresh their inputs.
	// Avoid RefreshFromExternalChanges: its pin reallocation can assert on signature changes.
	for (FNiagaraEmitterHandle& Handle : System->GetEmitterHandles())
	{
		FVersionedNiagaraEmitterData* EmitterData = Handle.GetEmitterData();
		if (!EmitterData || !EmitterData->ScratchPads) continue;
		for (UNiagaraScript* Scratch : EmitterData->ScratchPads->Scripts)
		{
			if (!Scratch) continue;
			if (auto* Src = Cast<UNiagaraScriptSource>(Scratch->GetLatestSource()))
			{
				if (Src->NodeGraph)
				{
					Src->NodeGraph->NotifyGraphChanged();
				}
			}
			Scratch->MarkPackageDirty();
			FNiagaraEditorModule::Get().ScriptApplied(Scratch, FGuid());
		}
	}

	System->MarkPackageDirty();
	System->RequestCompile(false);
	// Repeat until nothing is pending: a forced retry queues new shaders while the GPU wait runs, and the shader
	// manager finishes them in 10 s slices. Each round blocks on what it finds, so a slow compile does not use
	// rounds up; the limit only ends a compile that keeps coming back.
	INiagaraModule& NiagaraModule = FModuleManager::GetModuleChecked<INiagaraModule>(TEXT("Niagara"));
	bool bStillCompiling = true;
	for (int32 Round = 0; Round < 10 && bStillCompiling; ++Round)
	{
		System->WaitForCompilationComplete();
		// The wait above covers GPU shaders only when Niagara compiles them with the system. Otherwise
		// (fx.Niagara.GpuScriptsCompiledBySystem=0, or a compilation mode other than async tasks) they sit in a queue
		// the editor drains on its next tick, and waiting for a shader that is still queued returns at once.
		NiagaraModule.ProcessShaderCompilationQueue();
		System->WaitForCompilationComplete(/*bIncludingGPUShaders=*/true);
		bStillCompiling = System->HasOutstandingCompilationRequests(/*bIncludingGPUShaders=*/true);
	}

	// Surface the real compiler diagnostics instead of a bare true/false — a compile
	// with errors is a failure the caller must see (issues #432, #352). Save only after a
	// compile without errors: on failure the file on disk keeps the last saved version and
	// the edits stay in memory (package dirty) to fix and apply again, or to discard by reloading.
	TArray<FString> CompileErrors;
	CollectCompileMessages(System, /*bErrorsOnly=*/true, CompileErrors);
	if (CompileErrors.Num() > 0)
	{
		for (const FString& Msg : CompileErrors)
		{
			UE_LOG(LogTemp, Error, TEXT("ApplyChanges: %s"), *Msg);
		}
		return false;
	}
	if (bStillCompiling)
	{
		UE_LOG(LogTemp, Error, TEXT("ApplyChanges: '%s' is still compiling, so it was not saved. Call apply_changes again."),
			*SystemPath);
		return false;
	}
	if (!AllowShaderCompiling() && System->GetEmitterHandles().ContainsByPredicate([](const FNiagaraEmitterHandle& Handle)
		{
			const FVersionedNiagaraEmitterData* EmitterData = Handle.GetEmitterData();
			return Handle.GetIsEnabled() && EmitterData && EmitterData->SimTarget == ENiagaraSimTarget::GPUComputeSim;
		}))
	{
		UE_LOG(LogTemp, Warning, TEXT("ApplyChanges: shader compiling is off, so the GPU shaders of '%s' were not checked."),
			*SystemPath);
	}

	UEditorAssetLibrary::SaveLoadedAsset(System);
	return true;
}

TArray<FString> UNiagaraScratchPadService::GetCompileMessages(const FString& SystemPath, bool bErrorsOnly)
{
	TArray<FString> Messages;
	UNiagaraSystem* System = LoadSystem(SystemPath);
	if (!System)
	{
		Messages.Add(FString::Printf(TEXT("Error: failed to load Niagara system '%s'"), *SystemPath));
		return Messages;
	}
	CollectCompileMessages(System, bErrorsOnly, Messages);
	return Messages;
}

#undef LOCTEXT_NAMESPACE
