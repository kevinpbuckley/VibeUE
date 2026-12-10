// Copyright Buckley Builds LLC 2026 All Rights Reserved.

#include "PythonAPI/UBlackboardService.h"

#include "BehaviorTree/BehaviorTree.h"
#include "BehaviorTree/BTCompositeNode.h"
#include "BehaviorTree/BTDecorator.h"
#include "BehaviorTree/BTService.h"
#include "BehaviorTree/BTTaskNode.h"
#include "BehaviorTree/BehaviorTreeTypes.h"
#include "BehaviorTree/BlackboardData.h"
#include "BehaviorTreeServiceInternal.h"

#include "Misc/PackageName.h"
#include "UObject/UnrealType.h"

namespace
{
	UBlackboardData* LoadBlackboard(const FString& AssetPath)
	{
		// LOAD_NoWarn | LOAD_Quiet: "not found" is a value returned to the caller, not an incident
		// worth engine warnings in the log — same rationale as the BT service's loads.
		return LoadObject<UBlackboardData>(nullptr, *AssetPath, nullptr, LOAD_NoWarn | LOAD_Quiet);
	}

	/** Human-readable, unique-within-tree label for a BT node, used in the affected-reference report. */
	FString DescribeBTNode(const UObject* Node)
	{
		return Node ? Node->GetName() : FString(TEXT("<node>"));
	}

	/** If StructType/StructPtr is exactly FBlackboardKeySelector, record it when it matches KeyName. */
	void CheckSelectorMatch(const UStruct* StructType, const void* StructPtr, const FName& KeyName,
		const FString& BTPath, const FString& NodePath, const FString& QualifiedName,
		TArray<FString>& OutReferences)
	{
		if (StructType != FBlackboardKeySelector::StaticStruct())
		{
			return;
		}
		const FBlackboardKeySelector* Selector = static_cast<const FBlackboardKeySelector*>(StructPtr);
		if (Selector->SelectedKeyName == KeyName)
		{
			OutReferences.Add(FString::Printf(TEXT("%s:%s.%s"), *BTPath, *NodePath, *QualifiedName));
		}
	}

	/**
	 * Recursively find every FBlackboardKeySelector property on Object — including ones nested in
	 * other struct properties, and ones inside a TArray<FBlackboardKeySelector> (or an array of a
	 * struct that itself nests one) — whose SelectedKeyName matches KeyName.
	 */
	void FindKeySelectorReferencesInStruct(const UStruct* StructType, const void* StructPtr,
		const FName& KeyName, const FString& BTPath, const FString& NodePath, const FString& PropertyPrefix,
		TArray<FString>& OutReferences, int32 Depth = 0)
	{
		// Guard against runaway recursion through self-referential struct types.
		if (!StructType || !StructPtr || Depth > 3)
		{
			return;
		}

		for (TFieldIterator<FProperty> It(StructType); It; ++It)
		{
			FProperty* Property = *It;
			const FString QualifiedName = PropertyPrefix.IsEmpty()
				? Property->GetName()
				: PropertyPrefix + TEXT(".") + Property->GetName();

			if (FStructProperty* StructProp = CastField<FStructProperty>(Property))
			{
				const void* ValuePtr = StructProp->ContainerPtrToValuePtr<void>(StructPtr);
				if (StructProp->Struct == FBlackboardKeySelector::StaticStruct())
				{
					CheckSelectorMatch(StructProp->Struct, ValuePtr, KeyName, BTPath, NodePath, QualifiedName,
						OutReferences);
				}
				else
				{
					FindKeySelectorReferencesInStruct(StructProp->Struct, ValuePtr, KeyName, BTPath, NodePath,
						QualifiedName, OutReferences, Depth + 1);
				}
			}
			else if (FArrayProperty* ArrayProp = CastField<FArrayProperty>(Property))
			{
				FStructProperty* InnerStructProp = CastField<FStructProperty>(ArrayProp->Inner);
				if (!InnerStructProp)
				{
					continue;
				}

				const void* ArrayValuePtr = ArrayProp->ContainerPtrToValuePtr<void>(StructPtr);
				FScriptArrayHelper ArrayHelper(ArrayProp, ArrayValuePtr);
				for (int32 ElementIndex = 0; ElementIndex < ArrayHelper.Num(); ++ElementIndex)
				{
					const void* ElementPtr = ArrayHelper.GetRawPtr(ElementIndex);
					const FString ElementName = FString::Printf(TEXT("%s[%d]"), *QualifiedName, ElementIndex);

					if (InnerStructProp->Struct == FBlackboardKeySelector::StaticStruct())
					{
						CheckSelectorMatch(InnerStructProp->Struct, ElementPtr, KeyName, BTPath, NodePath,
							ElementName, OutReferences);
					}
					else
					{
						FindKeySelectorReferencesInStruct(InnerStructProp->Struct, ElementPtr, KeyName, BTPath,
							NodePath, ElementName, OutReferences, Depth + 1);
					}
				}
			}
		}
	}

	void FindKeySelectorReferences(const UObject* Node, const FName& KeyName, const FString& BTPath,
		TArray<FString>& OutReferences)
	{
		if (!Node)
		{
			return;
		}
		FindKeySelectorReferencesInStruct(Node->GetClass(), Node, KeyName, BTPath, DescribeBTNode(Node),
			FString(), OutReferences);
	}

	/**
	 * Walk a BT subtree — composite + its children, decorators, services and tasks — for
	 * selector references. Reads Children directly (rather than GetChildNode(), which only
	 * exposes the child node and drops FBTCompositeChild::Decorators) because decorators are
	 * where a Blackboard-based selector most commonly lives. Depth-bounded like every tree walk.
	 */
	void CollectBTNodeSelectorRefs(UBTCompositeNode* Composite, const FName& KeyName, const FString& BTPath,
		TArray<FString>& OutReferences, int32 Depth = 0)
	{
		if (!Composite || Depth > VibeBT::MaxTreeDepth)
		{
			return;
		}

		FindKeySelectorReferences(Composite, KeyName, BTPath, OutReferences);
		for (const UBTService* Service : Composite->Services)
		{
			FindKeySelectorReferences(Service, KeyName, BTPath, OutReferences);
		}

		for (const FBTCompositeChild& Child : Composite->Children)
		{
			for (const UBTDecorator* Decorator : Child.Decorators)
			{
				FindKeySelectorReferences(Decorator, KeyName, BTPath, OutReferences);
			}

			if (Child.ChildComposite)
			{
				CollectBTNodeSelectorRefs(Child.ChildComposite, KeyName, BTPath, OutReferences, Depth + 1);
			}
			else if (Child.ChildTask)
			{
				FindKeySelectorReferences(Child.ChildTask, KeyName, BTPath, OutReferences);
				for (const UBTService* Service : Child.ChildTask->Services)
				{
					FindKeySelectorReferences(Service, KeyName, BTPath, OutReferences);
				}
			}
		}
	}

	/**
	 * Every content root worth sweeping for Behavior Trees: /Game and every mounted plugin root,
	 * minus /Engine (engine content does not reference project blackboards) and the non-asset
	 * roots. Trailing slashes stripped to the "/Game" form the asset-registry filter takes.
	 */
	TArray<FString> SweepRoots()
	{
		TArray<FString> Roots;
		FPackageName::QueryRootContentPaths(Roots);
		Roots.RemoveAll([](const FString& Root)
			{
				return Root.StartsWith(TEXT("/Engine")) || Root.StartsWith(TEXT("/Script"))
					|| Root.StartsWith(TEXT("/Temp")) || Root.StartsWith(TEXT("/Memory"));
			});
		for (FString& Root : Roots)
		{
			Root.RemoveFromEnd(TEXT("/"));
		}
		return Roots;
	}

	/**
	 * Every BT selector bound to KeyName across every Behavior Tree that reads Board — directly,
	 * or via a child blackboard that inherits the key. Swept over the runtime tree: RootNode, its
	 * composites' children/decorators/services, AND UBehaviorTree::RootDecorators — root-level
	 * decorators live on the ASSET, not inside RootNode, and a sweep that misses them reports a
	 * clean bill for exactly the decorator most likely to carry a Blackboard condition.
	 */
	TArray<FString> SweepKeyReferences(UBlackboardData* Board, const FName& KeyName)
	{
		TArray<FString> References;
		for (const FString& Root : SweepRoots())
		{
			for (const FString& TreePath : VibeBT::ListAssetsOfClass(UBehaviorTree::StaticClass(), Root))
			{
				UBehaviorTree* Tree = LoadObject<UBehaviorTree>(nullptr, *TreePath, nullptr,
					LOAD_NoWarn | LOAD_Quiet);
				if (!Tree || !Tree->BlackboardAsset)
				{
					continue;
				}

				const bool bUsesBoard =
					Tree->BlackboardAsset == Board || Tree->BlackboardAsset->IsChildOf(*Board);
				if (!bUsesBoard)
				{
					continue;
				}

				for (const UBTDecorator* RootDecorator : Tree->RootDecorators)
				{
					FindKeySelectorReferences(RootDecorator, KeyName, TreePath, References);
				}
				CollectBTNodeSelectorRefs(Tree->RootNode, KeyName, TreePath, References);
			}
		}
		return References;
	}
}

TArray<FString> UBlackboardService::FindBlackboardKeyReferences(const FString& AssetPath,
	const FString& KeyName)
{
	// A failure is one "ERROR: " entry, which a
	// real reference — always "<btPath>:<node>.<property>" with btPath under a content root —
	// can never look like.
	if (KeyName.IsEmpty())
	{
		return { TEXT("ERROR: KeyName is empty") };
	}
	const FString LengthError = VibeBT::CheckNameLength(KeyName, TEXT("KeyName"));
	if (!LengthError.IsEmpty())
	{
		return { FString::Printf(TEXT("ERROR: %s"), *LengthError) };
	}

	UBlackboardData* Board = LoadBlackboard(AssetPath);
	if (!Board)
	{
		return { FString::Printf(TEXT("ERROR: Blackboard not found: %s"), *AssetPath) };
	}

	return SweepKeyReferences(Board, FName(*KeyName));
}
