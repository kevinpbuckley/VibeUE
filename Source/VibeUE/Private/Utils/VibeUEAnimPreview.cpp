// Copyright Buckley Builds LLC 2026 All Rights Reserved.

#include "Utils/VibeUEAnimPreview.h"

#include "Animation/AnimationAsset.h"
#include "Animation/DebugSkelMeshComponent.h"
#include "AnimPreviewInstance.h"
#include "Editor.h"
#include "IAnimationEditor.h"
#include "IPersonaToolkit.h"
#include "Subsystems/AssetEditorSubsystem.h"

namespace VibeUE::AnimPreview
{
	namespace
	{
		const FName AnimationEditorName(TEXT("AnimationEditor"));

		UAnimPreviewInstance* FindInOpenEditors(UAssetEditorSubsystem& Editors, UAnimationAsset* Asset)
		{
			for (IAssetEditorInstance* Editor : Editors.FindEditorsForAsset(Asset))
			{
				// The engine's own test before this cast (AssetDefinition_AnimationAsset.cpp): only the Animation
				// Editor names itself "AnimationEditor", and it is an IAnimationEditor.
				if (!Editor || Editor->GetEditorName() != AnimationEditorName)
				{
					continue;
				}
				const TSharedRef<IPersonaToolkit> Persona = static_cast<IAnimationEditor*>(Editor)->GetPersonaToolkit();
				UDebugSkelMeshComponent* PreviewMesh = Persona->GetPreviewMeshComponent();
				UAnimPreviewInstance* Preview = PreviewMesh ? PreviewMesh->PreviewInstance.Get() : nullptr;
				// An editor that has since switched to another asset of the same skeleton still lists Asset as edited.
				if (Preview && Preview->GetCurrentAsset() == Asset)
				{
					return Preview;
				}
			}
			return nullptr;
		}
	}

	UAnimPreviewInstance* FindPreviewInstance(UAnimationAsset* Asset, bool bOpenEditor, FString& OutError)
	{
		if (!Asset)
		{
			OutError = TEXT("no animation asset");
			return nullptr;
		}
		// A commandlet (run_isolated_editor.py --commandlet, -run=pythonscript) has no editor UI: no Animation
		// Editor shows anything there, and opening one would build Slate tabs with no application to host them.
		if (IsRunningCommandlet())
		{
			OutError = TEXT("no Animation Editor runs in a commandlet (the preview tools need the editor)");
			return nullptr;
		}
		UAssetEditorSubsystem* Editors = GEditor ? GEditor->GetEditorSubsystem<UAssetEditorSubsystem>() : nullptr;
		if (!Editors)
		{
			OutError = TEXT("the asset editor subsystem is not available");
			return nullptr;
		}

		if (UAnimPreviewInstance* Preview = FindInOpenEditors(*Editors, Asset))
		{
			return Preview;
		}
		if (!bOpenEditor)
		{
			OutError = FString::Printf(TEXT("no Animation Editor is showing '%s'"), *Asset->GetPathName());
			return nullptr;
		}

		// Opening is synchronous: the editor, its preview scene and its preview instance exist when this returns.
		Editors->OpenEditorForAsset(Asset);
		if (UAnimPreviewInstance* Preview = FindInOpenEditors(*Editors, Asset))
		{
			return Preview;
		}
		OutError = FString::Printf(TEXT("opened '%s' but found no Animation Editor preview playing it"), *Asset->GetPathName());
		return nullptr;
	}
}
