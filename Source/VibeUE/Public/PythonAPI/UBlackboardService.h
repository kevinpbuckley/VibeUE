// Copyright Buckley Builds LLC 2026 All Rights Reserved.

#pragma once

#include "CoreMinimal.h"
#include "ToolsetRegistry/ToolsetDefinition.h"
#include "UBlackboardService.generated.h"

/**
 * One read on Blackboard (UBlackboardData) assets that the engine's tools do not give: which
 * Behavior Tree nodes are bound to a key.
 *
 * Everything else about a blackboard is the engine's. Creating one, adding and removing keys and
 * binding node selectors are AIModuleToolset.BehaviorTreeToolset tools. Renaming a key is
 * unreal.BlackboardEditingSubsystem.rename_key(blackboard, old_name, new_name) from editor
 * Python (the subsystem is not an MCP toolset): it re-points every loaded Behavior Tree selector
 * bound to the key, which this service's own rename, removed for UE 5.9.0, never did.
 */
UCLASS(BlueprintType)
class VIBEUE_API UBlackboardService : public UToolsetDefinition
{
	GENERATED_BODY()

public:
	/**
	 * Every BT node key selector bound to KeyName, across every Behavior Tree whose blackboard is
	 * this asset or inherits from it, formatted "<btPath>:<node>.<property>". Read-only: answers
	 * "what uses this key" before a rename or a removal, and confirms afterwards that nothing is
	 * left on the old name. A failure returns a single entry prefixed "ERROR: ".
	 */
	UFUNCTION(BlueprintCallable, meta = (AICallable), Category = "VibeUE|Blackboard")
	static TArray<FString> FindBlackboardKeyReferences(const FString& AssetPath,
		const FString& KeyName);
};
