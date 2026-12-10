// Copyright Buckley Builds LLC 2026 All Rights Reserved.

#pragma once

#include "CoreMinimal.h"
#include "ToolsetRegistry/ToolsetDefinition.h"
#include "UAnimGraphService.generated.h"

/**
 * Result of validating a state machine for common authoring mistakes.
 */
USTRUCT(BlueprintType)
struct FAnimStateMachineValidationResult
{
	GENERATED_BODY()

	/** True when there are no blocking errors (warnings may still be present) */
	UPROPERTY(BlueprintReadWrite, Category = "Animation")
	bool bIsValid = false;

	/** Number of states found (excludes entry/conduit) */
	UPROPERTY(BlueprintReadWrite, Category = "Animation")
	int32 StateCount = 0;

	/** Number of transitions found */
	UPROPERTY(BlueprintReadWrite, Category = "Animation")
	int32 TransitionCount = 0;

	/** Blocking problems that make the machine non-functional (e.g. inert transitions, no entry state) */
	UPROPERTY(BlueprintReadWrite, Category = "Animation")
	TArray<FString> Errors;

	/** Non-blocking issues worth attention (e.g. unreachable states, states with no animation) */
	UPROPERTY(BlueprintReadWrite, Category = "Animation")
	TArray<FString> Warnings;
};

/**
 * Information about an animation sequence reference in an AnimBP
 */
USTRUCT(BlueprintType)
struct FAnimSequenceUsageInfo
{
	GENERATED_BODY()

	/** Asset path of the animation sequence */
	UPROPERTY(BlueprintReadWrite, Category = "Animation")
	FString SequencePath;

	/** Display name of the sequence */
	UPROPERTY(BlueprintReadWrite, Category = "Animation")
	FString SequenceName;

	/** Graph where this sequence is used */
	UPROPERTY(BlueprintReadWrite, Category = "Animation")
	FString UsedInGraph;

	/** Node that uses this sequence */
	UPROPERTY(BlueprintReadWrite, Category = "Animation")
	FString UsedByNode;
};

/**
 * Animation Blueprint checks that the engine's own tools do not give.
 *
 * Reading and writing an Animation Blueprint's graphs (the AnimGraph, state machines, states,
 * conduits, transitions and their rules, asset players, blends, cached poses, skeletal controls) is
 * the engine's AnimBlueprintToolset.AnimBlueprintDslToolset since UE 5.9.0: Read, Write, Edit, Docs
 * and Schema. This service used to hold 35 tools for that and no longer does. Opening a graph, a
 * state or a node in the editor is BlueprintToolsets.BlueprintToolset.ListGraphs / GetGraph /
 * FindNodes followed by EditorToolset.EditorAppToolset.ShowObject.
 *
 * What is left here has no engine equivalent:
 *   - ValidateStateMachine: a lint for a machine that compiles but does not work (no entry state,
 *     transitions that never fire, states with no pose, unreachable states).
 *   - GetUsedAnimSequences: every sequence the blueprint's players reference, in one call.
 *   - GetSkeleton / GetPreviewMesh: ObjectToolset.GetProperties on a Blueprint reads its class
 *     default object, not the UAnimBlueprint asset, so it cannot return these.
 *   - IsAnimBlueprint: a yes/no answer; AssetToolset.GetAssetClass returns the generated class name.
 *   - OpenTransition: every transition rule graph is named "Transition", so the engine's
 *     GetGraph cannot address one by name.
 *
 * Python Usage:
 *   import unreal
 *
 *   report = unreal.AnimGraphService.validate_state_machine("/Game/ABP_Character", "Locomotion")
 *   if not report.is_valid:
 *       for err in report.errors:
 *           print(err)
 *
 * @note All methods are static
 *
 * **C++ Source:**
 *
 * - **Plugin**: VibeUE
 * - **Module**: VibeUE
 * - **File**: UAnimGraphService.h
 */
UCLASS(BlueprintType)
class VIBEUE_API UAnimGraphService : public UToolsetDefinition
{
	GENERATED_BODY()

public:
	// ============================================================================
	// GRAPH NAVIGATION
	// ============================================================================

	/**
	 * Open a transition rule between two states in the editor.
	 *
	 * The engine's ShowObject opens any graph it is handed, but all transition rule graphs share
	 * the name "Transition", so this is the way to open one by its two state names.
	 *
	 * @param AnimBlueprintPath - Full path to the Animation Blueprint
	 * @param StateMachineName - Name of the state machine containing the transition
	 * @param SourceStateName - Name of the source state
	 * @param DestStateName - Name of the destination state
	 * @return True if the transition was opened successfully
	 *
	 * Example:
	 *   unreal.AnimGraphService.open_transition("/Game/ABP_Character", "Locomotion", "Idle", "Walk")
	 */
	UFUNCTION(BlueprintCallable, meta = (AICallable), Category = "VibeUE|Animation|Navigation")
	static bool OpenTransition(
		const FString& AnimBlueprintPath,
		const FString& StateMachineName,
		const FString& SourceStateName,
		const FString& DestStateName);

	// ============================================================================
	// ANIMATION ASSET ANALYSIS
	// ============================================================================

	/**
	 * Get all animation sequences used in an Animation Blueprint.
	 *
	 * @param AnimBlueprintPath - Full path to the Animation Blueprint
	 * @return Array of animation sequence usage information
	 *
	 * Example:
	 *   sequences = unreal.AnimGraphService.get_used_anim_sequences("/Game/ABP_Character")
	 *   for seq in sequences:
	 *       print(f"{seq.sequence_name} used in {seq.used_in_graph}")
	 */
	UFUNCTION(BlueprintCallable, meta = (AICallable), Category = "VibeUE|Animation|Assets")
	static TArray<FAnimSequenceUsageInfo> GetUsedAnimSequences(const FString& AnimBlueprintPath);

	/**
	 * Get the skeleton used by an Animation Blueprint.
	 *
	 * @param AnimBlueprintPath - Full path to the Animation Blueprint
	 * @return Path to the skeleton asset, or empty string if not found
	 *
	 * Example:
	 *   skeleton_path = unreal.AnimGraphService.get_skeleton("/Game/ABP_Character")
	 */
	UFUNCTION(BlueprintCallable, meta = (AICallable), Category = "VibeUE|Animation|Assets")
	static FString GetSkeleton(const FString& AnimBlueprintPath);

	/**
	 * Get the preview mesh used by an Animation Blueprint.
	 *
	 * @param AnimBlueprintPath - Full path to the Animation Blueprint
	 * @return Path to the preview skeletal mesh, or empty string if not found
	 *
	 * Example:
	 *   mesh_path = unreal.AnimGraphService.get_preview_mesh("/Game/ABP_Character")
	 */
	UFUNCTION(BlueprintCallable, meta = (AICallable), Category = "VibeUE|Animation|Assets")
	static FString GetPreviewMesh(const FString& AnimBlueprintPath);

	// ============================================================================
	// UTILITY
	// ============================================================================

	/**
	 * Check if an asset is an Animation Blueprint.
	 *
	 * @param AssetPath - Full path to the asset
	 * @return True if the asset is an Animation Blueprint
	 *
	 * Example:
	 *   if unreal.AnimGraphService.is_anim_blueprint("/Game/ABP_Character"):
	 *       print("It's an AnimBP!")
	 */
	UFUNCTION(BlueprintCallable, meta = (AICallable), Category = "VibeUE|Animation|Utility")
	static bool IsAnimBlueprint(const FString& AssetPath);

	// ============================================================================
	// VALIDATION
	// ============================================================================

	/**
	 * Validate a state machine for the most common authoring mistakes and return a structured report.
	 * Flags: no entry state, inert transitions (rule graph drives nothing -> never fires),
	 * states with no animation wired to Output Pose, and unreachable states.
	 *
	 * Run it after writing a state machine with the engine's AnimBlueprintDslToolset: a machine with
	 * an inert transition still compiles (with a warning at most), and this names the transition.
	 *
	 * @param AnimBlueprintPath - Full path to the Animation Blueprint
	 * @param StateMachineName - Name of the state machine
	 * @return Validation result with errors/warnings
	 *
	 * Example:
	 *   result = unreal.AnimGraphService.validate_state_machine("/Game/ABP_Character", "Locomotion")
	 *   if not result.is_valid:
	 *       for err in result.errors: print(err)
	 */
	UFUNCTION(BlueprintCallable, meta = (AICallable), Category = "VibeUE|Animation|StateAuthoring")
	static FAnimStateMachineValidationResult ValidateStateMachine(
		const FString& AnimBlueprintPath,
		const FString& StateMachineName);

private:
	/** Helper to load an Animation Blueprint from path */
	static class UAnimBlueprint* LoadAnimBlueprint(const FString& AnimBlueprintPath);

	/** Helper to find a state machine node by name */
	static class UAnimGraphNode_StateMachine* FindStateMachineNode(class UAnimBlueprint* AnimBlueprint, const FString& MachineName);

	/** Helper to find a transition between two states */
	static class UAnimStateTransitionNode* FindTransitionNode(class UEdGraph* StateMachineGraph, const FString& SourceState, const FString& DestState);

	/** Helper to get the Animation Blueprint editor, opening it when needed */
	static class IAnimationBlueprintEditor* GetAnimBlueprintEditor(class UAnimBlueprint* AnimBlueprint);

	/** Helper to get a transition's result node (the node whose bCanEnterTransition pin is the rule) */
	static class UAnimGraphNode_TransitionResult* GetTransitionResultNode(class UAnimStateTransitionNode* Transition);

	/** True when a transition can fire: an automatic rule, a wired rule pin, or a literal true */
	static bool TransitionHasRule(class UAnimStateTransitionNode* Transition);
};
