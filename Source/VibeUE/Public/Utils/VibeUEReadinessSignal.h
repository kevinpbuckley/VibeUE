// Copyright Buckley Builds LLC 2026 All Rights Reserved.

#pragma once

#include "CoreMinimal.h"

/**
 * Per-process readiness signal for MCP agents (PR #527).
 *
 * VibeUE writes Project/Saved/VibeUE/Signals/editor-<pid>-true.json when FModule::RegisterToolsets()
 * reaches its end, and deletes it on module shutdown / editor pre-exit / application will-terminate (the
 * last is the only one a forced exit such as the Automation "Quit" reaches). Agents that launch the editor
 * via BuildAndLaunchGame.ps1|sh read `Editor-PID=<pid>` from the script output and watch for that one
 * file instead of polling MCP.
 *
 * The signal means only "toolset registration finished for THIS process". Python, World and level
 * readiness remain separate checks.
 *
 * The file carries real JSON (pid, createdUtc, sessionStartUtc, pluginVersion, currentMap, mcpPort,
 * mcpListening) so a watcher can tell a fresh signal from one left behind by a crashed editor whose
 * PID the OS later reused: compare `sessionStartUtc` against the time you launched the process. It is
 * written to a .tmp sibling and moved into place via IFileManager::Move (which deletes an existing
 * destination before moving), so a watcher never observes a half-written file; a republish can briefly
 * leave the file absent, so retry on missing or unreadable reads (complete-file publication, not atomic
 * replacement).
 *
 * `mcpPort` is the MCP endpoint port and `mcpListening` is whether this process's MCP module reports
 * a running server (issue B6). A socket bind-probe cross-check runs at publish time and logs a loud
 * Error line when the port-8000 fight has left this editor without a listener.
 *
 * `currentMap` is the package name of the loaded editor map ("" when no world is up yet). The signal
 * is re-published on every map open (issue #554), so agents can gate world edits on the right level
 * from the filesystem; `sessionStartUtc` stays stable across re-publishes, `createdUtc` does not.
 * It is also re-published when the editor creates a new level (FEditorDelegates::MapChange with NewMap),
 * which opens no map, and after a successful non-autosave, non-procedural, non-cooking save of the current
 * editor world that changes its package name (FEditorDelegates::PostSaveWorldWithContext, e.g. saving a new
 * /Temp/ level or Save As to a new path). That check runs on the next core tick, once the whole level save
 * returned: a save that fails after the world package was written (external packages, map build data) and
 * renames the level back to its /Temp/ name leaves `currentMap` on that name. A map load sends
 * MapChange(NewMap) before OnMapOpened, so it
 * publishes twice: the first snapshot reports the new `currentMap` with the previous `mapOpenedSinceStart`
 * value and is not a map-load completion guarantee.
 *
 * The signal first appears before the editor opens its startup map: RegisterToolsets runs at PostEngineInit, and
 * the startup map opens later in FUnrealEdMisc::OnInit. Until then `currentMap` is the editor's never-saved
 * start-up world (/Temp/Untitled_0). Three fields tell that apart from a level the editor really sits on:
 * - `currentMapIsTemp`: `currentMap` is a /Temp/ package (FPackageName::IsTempPackage), i.e. a world that was
 *   never saved: the start-up world, a new level, or a map opened from a template.
 * - `mapOpenedSinceStart`: a map was opened (FEditorDelegates::OnMapOpened) since VibeUE loaded, the startup map
 *   included. A new level is not a map open and leaves it unchanged.
 * - `editorInitialized`: the editor finished starting up: FEditorDelegates::OnEditorInitialized fired (after the
 *   startup-map step; the signal is re-published then), or VibeUE loaded after the engine's first frame.
 *   Exclusion: a first-time late load during engine frame 0 (before the first FEngineLoop::Tick ends and
 *   increments GFrameCounter, e.g. via -ExecCmds deferred commands on tick 1) misses OnEditorInitialized while
 *   GFrameCounter is still 0, so `editorInitialized` remains false.
 *   While it is false, a temp `currentMap` may still be replaced by the startup map. Once it is true,
 *   `currentMapIsTemp` with `mapOpenedSinceStart` false means the editor sits on a never-saved world and no map
 *   was opened since VibeUE loaded (no startup map configured, a new level, or after a late load a template map
 *   that was already open before VibeUE loaded).
 * A missing field means an older VibeUE: fall back to treating a /Temp/ `currentMap` as not ready yet.
 * Every publish also logs these values on its "readiness signal published" line.
 */
class VIBEUE_API FVibeUEReadinessSignal
{
public:
	/** Signal file path for an arbitrary process id. Does not create anything. */
	static FString GetSignalPathForPid(uint32 ProcessId);

	/** Signal file path for the running editor process. */
	static FString GetSignalPath();

	/** Approximate UTC start time of this editor process, derived from GStartTime. */
	static FDateTime GetSessionStartUtc();

	/** Package name of the currently loaded editor map, or "" when unavailable (no GEditor/world). */
	static FString GetCurrentMapPackageName();

	/** Record that the editor opened a map (FEditorDelegates::OnMapOpened): `mapOpenedSinceStart`. Game thread. */
	static void NoteMapOpened();

	/** Record that the editor finished starting up: `editorInitialized`. Game thread. */
	static void NoteEditorInitialized();

	/** Re-publish if the editor world's package name changed since the last successful publish. Game thread. */
	static void PublishIfCurrentMapChanged();

	/** Run PublishIfCurrentMapChanged on the next core tick (one pending at a time; Remove() cancels). Game thread. */
	static void SchedulePublishIfCurrentMapChanged();

	/** Build the signal payload. Pure — split out so automation tests can verify it headlessly. */
	static FString BuildSignalJson(uint32 ProcessId, const FDateTime& SessionStartUtc, const FDateTime& CreatedUtc,
		const FString& CurrentMap, uint32 McpPort, bool bMcpListening, bool bMapOpenedSinceStart,
		bool bEditorInitialized);

	/** The earlier signature, kept for existing callers: the payload with `mapOpenedSinceStart` and
	 *  `editorInitialized` false. */
	static FString BuildSignalJson(uint32 ProcessId, const FDateTime& SessionStartUtc, const FDateTime& CreatedUtc,
		const FString& CurrentMap, uint32 McpPort, bool bMcpListening);

	/** Write the signal for this process. Returns false (and logs) if the directory or file write fails. */
	static bool Publish();

	/**
	 * Delete this process's signal. Safe to call when it does not exist. Callable from any thread: off the game
	 * thread it only deletes the files and leaves the MCP startup-grace ticker to the game thread.
	 */
	static void Remove();
};
