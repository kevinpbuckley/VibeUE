// Copyright Buckley Builds LLC 2026 All Rights Reserved.
//
// The live preview of an animation asset in its Animation Editor (Persona), for the services that drive it.
//
// AnimSequenceService and AnimMontageService set_preview_time / play_preview / stop_preview / jump_to_section used to
// return true without touching the preview at all (they logged "Would set preview time..." or only opened the
// editor), so an agent told the viewport had moved when it had not. They now act on the UAnimPreviewInstance the
// editor plays the asset through, found the way the engine's own asset definition finds an open animation editor:
// an asset editor named "AnimationEditor", cast to IAnimationEditor, whose Persona preview mesh is playing the asset.
//
// Module-private (Private/, no VIBEUE_API).

#pragma once

#include "CoreMinimal.h"

class UAnimationAsset;
class UAnimPreviewInstance;

namespace VibeUE::AnimPreview
{
	/**
	 * The preview instance of the Animation Editor that is showing Asset, or null with OutError set.
	 * @param bOpenEditor Open (or switch an editor of the same skeleton to) Asset first when no editor shows it.
	 *                    Without it an asset no editor shows yields null and OutError says so.
	 */
	UAnimPreviewInstance* FindPreviewInstance(UAnimationAsset* Asset, bool bOpenEditor, FString& OutError);
}
