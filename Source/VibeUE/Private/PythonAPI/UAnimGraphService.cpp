// Copyright Buckley Builds LLC 2026 All Rights Reserved.

#include "PythonAPI/UAnimGraphService.h"
#include "Utils/VibeUEPIEGuard.h"

#include "Animation/AnimBlueprint.h"
#include "Animation/AnimSequenceBase.h"
#include "Animation/Skeleton.h"
#include "Engine/SkeletalMesh.h"
#include "AnimGraphNode_StateMachine.h"
#include "AnimGraphNode_SequencePlayer.h"
#include "AnimGraphNode_StateResult.h"
#include "AnimGraphNode_TransitionResult.h"
#include "AnimStateNode.h"
#include "AnimStateNodeBase.h"
#include "AnimStateEntryNode.h"
#include "AnimStateTransitionNode.h"
#include "AnimationStateMachineGraph.h"
#include "AnimationTransitionGraph.h"
#include "EdGraph/EdGraph.h"
#include "EdGraph/EdGraphNode.h"
#include "EdGraph/EdGraphPin.h"
#include "Editor.h"
#include "Subsystems/AssetEditorSubsystem.h"
#include "IAnimationBlueprintEditor.h"
#include "Kismet2/KismetEditorUtilities.h"

// ============================================================================
// PRIVATE HELPERS
// ============================================================================

UAnimBlueprint* UAnimGraphService::LoadAnimBlueprint(const FString& AnimBlueprintPath)
{
	if (AnimBlueprintPath.IsEmpty())
	{
		UE_LOG(LogTemp, Warning, TEXT("UAnimGraphService::LoadAnimBlueprint: Path is empty"));
		return nullptr;
	}

	UObject* LoadedObject = VibeUE::LoadAssetAnyState(AnimBlueprintPath);
	if (!LoadedObject)
	{
		UE_LOG(LogTemp, Warning, TEXT("UAnimGraphService::LoadAnimBlueprint: Failed to load: %s"), *AnimBlueprintPath);
		return nullptr;
	}

	UAnimBlueprint* AnimBlueprint = Cast<UAnimBlueprint>(LoadedObject);
	if (!AnimBlueprint)
	{
		UE_LOG(LogTemp, Warning, TEXT("UAnimGraphService::LoadAnimBlueprint: Not an AnimBlueprint: %s"), *AnimBlueprintPath);
		return nullptr;
	}

	return AnimBlueprint;
}

UAnimGraphNode_StateMachine* UAnimGraphService::FindStateMachineNode(UAnimBlueprint* AnimBlueprint, const FString& MachineName)
{
	if (!AnimBlueprint)
	{
		return nullptr;
	}

	TArray<UEdGraph*> Graphs;
	AnimBlueprint->GetAllGraphs(Graphs);

	for (UEdGraph* Graph : Graphs)
	{
		if (!Graph)
		{
			continue;
		}

		for (UEdGraphNode* Node : Graph->Nodes)
		{
			UAnimGraphNode_StateMachine* StateMachineNode = Cast<UAnimGraphNode_StateMachine>(Node);
			if (StateMachineNode)
			{
				FString NodeTitle = StateMachineNode->GetNodeTitle(ENodeTitleType::FullTitle).ToString();
				if (NodeTitle.Equals(MachineName, ESearchCase::IgnoreCase) ||
					StateMachineNode->EditorStateMachineGraph->GetName().Equals(MachineName, ESearchCase::IgnoreCase))
				{
					return StateMachineNode;
				}
			}
		}
	}

	return nullptr;
}

UAnimStateTransitionNode* UAnimGraphService::FindTransitionNode(UEdGraph* StateMachineGraph, const FString& SourceState, const FString& DestState)
{
	if (!StateMachineGraph)
	{
		return nullptr;
	}

	for (UEdGraphNode* Node : StateMachineGraph->Nodes)
	{
		UAnimStateTransitionNode* TransitionNode = Cast<UAnimStateTransitionNode>(Node);
		if (TransitionNode)
		{
			UAnimStateNodeBase* PrevState = TransitionNode->GetPreviousState();
			UAnimStateNodeBase* NextState = TransitionNode->GetNextState();

			if (PrevState && NextState)
			{
				FString PrevName = PrevState->GetStateName();
				FString NextName = NextState->GetStateName();

				if (PrevName.Equals(SourceState, ESearchCase::IgnoreCase) &&
					NextName.Equals(DestState, ESearchCase::IgnoreCase))
				{
					return TransitionNode;
				}
			}
		}
	}

	return nullptr;
}

IAnimationBlueprintEditor* UAnimGraphService::GetAnimBlueprintEditor(UAnimBlueprint* AnimBlueprint)
{
	if (!AnimBlueprint || !GEditor)
	{
		return nullptr;
	}

	UAssetEditorSubsystem* AssetEditorSubsystem = GEditor->GetEditorSubsystem<UAssetEditorSubsystem>();
	if (!AssetEditorSubsystem)
	{
		return nullptr;
	}

	// Try to get existing editor first
	IAssetEditorInstance* ExistingEditor = AssetEditorSubsystem->FindEditorForAsset(AnimBlueprint, false);
	if (!ExistingEditor)
	{
		// Open the editor
		if (!AssetEditorSubsystem->OpenEditorForAsset(AnimBlueprint))
		{
			UE_LOG(LogTemp, Error, TEXT("UAnimGraphService: Failed to open editor for AnimBlueprint"));
			return nullptr;
		}
		ExistingEditor = AssetEditorSubsystem->FindEditorForAsset(AnimBlueprint, false);
	}

	if (!ExistingEditor)
	{
		return nullptr;
	}

	// Cast to the animation blueprint editor interface
	return static_cast<IAnimationBlueprintEditor*>(ExistingEditor);
}

UAnimGraphNode_TransitionResult* UAnimGraphService::GetTransitionResultNode(UAnimStateTransitionNode* Transition)
{
	if (!Transition)
	{
		return nullptr;
	}
	UAnimationTransitionGraph* TransitionGraph = Cast<UAnimationTransitionGraph>(Transition->BoundGraph);
	if (!TransitionGraph)
	{
		return nullptr;
	}
	return TransitionGraph->GetResultNode();
}

bool UAnimGraphService::TransitionHasRule(UAnimStateTransitionNode* Transition)
{
	if (!Transition)
	{
		return false;
	}

	if (Transition->bAutomaticRuleBasedOnSequencePlayerInState)
	{
		return true;
	}

	UAnimGraphNode_TransitionResult* ResultNode = GetTransitionResultNode(Transition);
	if (!ResultNode)
	{
		return false;
	}
	UEdGraphPin* CanEnterPin = ResultNode->FindPin(TEXT("bCanEnterTransition"), EGPD_Input);
	if (!CanEnterPin)
	{
		return false;
	}

	// A wired pin is a rule; an unwired one fires only when its literal is true.
	return CanEnterPin->LinkedTo.Num() > 0 || CanEnterPin->DefaultValue.ToLower() == TEXT("true");
}

// ============================================================================
// GRAPH NAVIGATION
// ============================================================================

bool UAnimGraphService::OpenTransition(const FString& AnimBlueprintPath, const FString& StateMachineName, const FString& SourceStateName, const FString& DestStateName)
{
	UAnimBlueprint* AnimBlueprint = LoadAnimBlueprint(AnimBlueprintPath);
	if (!AnimBlueprint)
	{
		return false;
	}

	UAnimGraphNode_StateMachine* StateMachineNode = FindStateMachineNode(AnimBlueprint, StateMachineName);
	if (!StateMachineNode)
	{
		UE_LOG(LogTemp, Warning, TEXT("UAnimGraphService::OpenTransition: State machine '%s' not found"), *StateMachineName);
		return false;
	}

	UEdGraph* StateMachineGraph = StateMachineNode->EditorStateMachineGraph;
	if (!StateMachineGraph)
	{
		return false;
	}

	UAnimStateTransitionNode* TransitionNode = FindTransitionNode(StateMachineGraph, SourceStateName, DestStateName);
	if (!TransitionNode)
	{
		UE_LOG(LogTemp, Warning, TEXT("UAnimGraphService::OpenTransition: Transition from '%s' to '%s' not found"), *SourceStateName, *DestStateName);
		return false;
	}

	IAnimationBlueprintEditor* Editor = GetAnimBlueprintEditor(AnimBlueprint);
	if (!Editor)
	{
		return false;
	}

	// Focus on the transition node
	FKismetEditorUtilities::BringKismetToFocusAttentionOnObject(TransitionNode, false);

	// Open the transition's bound graph (the transition rule)
	if (TransitionNode->BoundGraph)
	{
		FKismetEditorUtilities::BringKismetToFocusAttentionOnObject(TransitionNode->BoundGraph, false);
	}

	UE_LOG(LogTemp, Log, TEXT("UAnimGraphService::OpenTransition: Opened transition '%s' -> '%s'"), *SourceStateName, *DestStateName);
	return true;
}

// ============================================================================
// ANIMATION ASSET ANALYSIS
// ============================================================================

TArray<FAnimSequenceUsageInfo> UAnimGraphService::GetUsedAnimSequences(const FString& AnimBlueprintPath)
{
	TArray<FAnimSequenceUsageInfo> Sequences;

	UAnimBlueprint* AnimBlueprint = LoadAnimBlueprint(AnimBlueprintPath);
	if (!AnimBlueprint)
	{
		return Sequences;
	}

	TArray<UEdGraph*> Graphs;
	AnimBlueprint->GetAllGraphs(Graphs);

	for (UEdGraph* Graph : Graphs)
	{
		if (!Graph)
		{
			continue;
		}

		for (UEdGraphNode* Node : Graph->Nodes)
		{
			// Check for sequence player nodes
			UAnimGraphNode_SequencePlayer* SeqPlayer = Cast<UAnimGraphNode_SequencePlayer>(Node);
			if (SeqPlayer)
			{
				// Get the sequence from the node
				UAnimSequenceBase* Sequence = SeqPlayer->Node.GetSequence();
				if (Sequence)
				{
					FAnimSequenceUsageInfo Info;
					Info.SequencePath = Sequence->GetPathName();
					Info.SequenceName = Sequence->GetName();
					Info.UsedInGraph = Graph->GetName();
					Info.UsedByNode = Node->GetNodeTitle(ENodeTitleType::FullTitle).ToString();

					// Avoid duplicates
					bool bAlreadyAdded = false;
					for (const FAnimSequenceUsageInfo& Existing : Sequences)
					{
						if (Existing.SequencePath == Info.SequencePath && Existing.UsedInGraph == Info.UsedInGraph)
						{
							bAlreadyAdded = true;
							break;
						}
					}

					if (!bAlreadyAdded)
					{
						Sequences.Add(Info);
					}
				}
			}
		}
	}

	return Sequences;
}

FString UAnimGraphService::GetSkeleton(const FString& AnimBlueprintPath)
{
	UAnimBlueprint* AnimBlueprint = LoadAnimBlueprint(AnimBlueprintPath);
	if (!AnimBlueprint)
	{
		return FString();
	}

	if (AnimBlueprint->TargetSkeleton)
	{
		return AnimBlueprint->TargetSkeleton->GetPathName();
	}

	return FString();
}

FString UAnimGraphService::GetPreviewMesh(const FString& AnimBlueprintPath)
{
	UAnimBlueprint* AnimBlueprint = LoadAnimBlueprint(AnimBlueprintPath);
	if (!AnimBlueprint)
	{
		return FString();
	}

	USkeletalMesh* PreviewMesh = AnimBlueprint->GetPreviewMesh();
	if (PreviewMesh)
	{
		return PreviewMesh->GetPathName();
	}

	return FString();
}

// ============================================================================
// UTILITY
// ============================================================================

bool UAnimGraphService::IsAnimBlueprint(const FString& AssetPath)
{
	if (AssetPath.IsEmpty())
	{
		return false;
	}

	UObject* LoadedObject = VibeUE::LoadAssetAnyState(AssetPath);
	return Cast<UAnimBlueprint>(LoadedObject) != nullptr;
}

// ============================================================================
// VALIDATION
// ============================================================================

FAnimStateMachineValidationResult UAnimGraphService::ValidateStateMachine(const FString& AnimBlueprintPath, const FString& StateMachineName)
{
	FAnimStateMachineValidationResult Result;

	UAnimBlueprint* AnimBlueprint = LoadAnimBlueprint(AnimBlueprintPath);
	if (!AnimBlueprint)
	{
		Result.Errors.Add(TEXT("Failed to load AnimBlueprint"));
		return Result;
	}

	UAnimGraphNode_StateMachine* StateMachineNode = FindStateMachineNode(AnimBlueprint, StateMachineName);
	if (!StateMachineNode || !StateMachineNode->EditorStateMachineGraph)
	{
		Result.Errors.Add(FString::Printf(TEXT("State machine '%s' not found"), *StateMachineName));
		return Result;
	}

	UAnimationStateMachineGraph* SMGraph = Cast<UAnimationStateMachineGraph>(StateMachineNode->EditorStateMachineGraph);
	if (!SMGraph)
	{
		Result.Errors.Add(TEXT("State machine graph is invalid"));
		return Result;
	}

	TArray<UAnimStateNode*> States;
	TArray<UAnimStateTransitionNode*> Transitions;
	for (UEdGraphNode* Node : SMGraph->Nodes)
	{
		if (UAnimStateNode* State = Cast<UAnimStateNode>(Node))
		{
			States.Add(State);
		}
		else if (UAnimStateTransitionNode* Transition = Cast<UAnimStateTransitionNode>(Node))
		{
			Transitions.Add(Transition);
		}
	}
	Result.StateCount = States.Num();
	Result.TransitionCount = Transitions.Num();

	// Entry state
	UAnimStateNodeBase* EntryTarget = nullptr;
	if (SMGraph->EntryNode)
	{
		if (UEdGraphPin* EntryOut = SMGraph->EntryNode->GetOutputPin())
		{
			if (EntryOut->LinkedTo.Num() > 0 && EntryOut->LinkedTo[0])
			{
				EntryTarget = Cast<UAnimStateNodeBase>(EntryOut->LinkedTo[0]->GetOwningNodeUnchecked());
			}
		}
	}
	if (!EntryTarget)
	{
		Result.Errors.Add(TEXT("No entry state set (state machine has no default state, will not run)"));
	}

	// States with no animation/pose
	for (UAnimStateNode* State : States)
	{
		bool bHasPose = false;
		if (UEdGraph* StateGraph = State->GetBoundGraph())
		{
			for (UEdGraphNode* Node : StateGraph->Nodes)
			{
				if (UAnimGraphNode_StateResult* ResultNode = Cast<UAnimGraphNode_StateResult>(Node))
				{
					for (UEdGraphPin* Pin : ResultNode->Pins)
					{
						if (Pin && Pin->Direction == EGPD_Input && Pin->LinkedTo.Num() > 0)
						{
							bHasPose = true;
							break;
						}
					}
				}
			}
		}
		if (!bHasPose)
		{
			Result.Warnings.Add(FString::Printf(TEXT("State '%s' has no animation connected to its Output Pose"), *State->GetStateName()));
		}
	}

	// Inert transitions
	for (UAnimStateTransitionNode* Transition : Transitions)
	{
		if (!TransitionHasRule(Transition))
		{
			UAnimStateNodeBase* Prev = Transition->GetPreviousState();
			UAnimStateNodeBase* Next = Transition->GetNextState();
			Result.Errors.Add(FString::Printf(TEXT("Transition '%s'->'%s' is inert (no rule) and will never fire"),
				Prev ? *Prev->GetStateName() : TEXT("?"), Next ? *Next->GetStateName() : TEXT("?")));
		}
	}

	// Reachability from entry
	if (EntryTarget)
	{
		TSet<UAnimStateNodeBase*> Reachable;
		TArray<UAnimStateNodeBase*> Stack;
		Reachable.Add(EntryTarget);
		Stack.Add(EntryTarget);
		while (Stack.Num() > 0)
		{
			UAnimStateNodeBase* Current = Stack.Pop();
			for (UAnimStateTransitionNode* Transition : Transitions)
			{
				if (Transition->GetPreviousState() == Current)
				{
					UAnimStateNodeBase* Next = Transition->GetNextState();
					if (Next && !Reachable.Contains(Next))
					{
						Reachable.Add(Next);
						Stack.Add(Next);
					}
				}
			}
		}
		for (UAnimStateNode* State : States)
		{
			if (!Reachable.Contains(State))
			{
				Result.Warnings.Add(FString::Printf(TEXT("State '%s' is unreachable from the entry state"), *State->GetStateName()));
			}
		}
	}

	Result.bIsValid = (Result.Errors.Num() == 0);
	return Result;
}
