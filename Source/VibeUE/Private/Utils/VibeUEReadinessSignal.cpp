// Copyright Buckley Builds LLC 2026 All Rights Reserved.

#include "Utils/VibeUEReadinessSignal.h"
#include "Utils/VibeUEPaths.h"
#include "Utils/VibeUEEnvironment.h"
#include "Utils/VibeUEMcpStatus.h"
#include "CoreGlobals.h"
#if WITH_EDITOR
#include "Editor.h"
#include "Engine/World.h"
#include "UObject/Package.h"
#endif
#include "HAL/FileManager.h"
#include "HAL/PlatformProcess.h"
#include "HAL/PlatformTime.h"
#include "Containers/Ticker.h"
#include "Misc/FileHelper.h"
#include "Misc/PackageName.h"
#include "Misc/Paths.h"
#include "Serialization/JsonSerializer.h"
#include "Serialization/JsonWriter.h"

DEFINE_LOG_CATEGORY_STATIC(LogVibeUESignal, Log, All);

namespace
{
	// Process state behind mapOpenedSinceStart and editorInitialized; set and read on the game thread.
	bool bReadinessMapOpenedSinceStart = false;
	bool bReadinessEditorInitialized = false;
	// Last currentMap written by a successful Publish(), so PostSaveWorld republishes only on package rename.
	FString LastPublishedCurrentMap;
	bool bHasPublishedCurrentMap = false;
	// One pending next-tick re-read of the editor world after a save; Remove() cancels it.
	FTSTicker::FDelegateHandle PendingMapReconcileHandle;
}

void FVibeUEReadinessSignal::NoteMapOpened()
{
	check(IsInGameThread());
	bReadinessMapOpenedSinceStart = true;
}

void FVibeUEReadinessSignal::NoteEditorInitialized()
{
	check(IsInGameThread());
	bReadinessEditorInitialized = true;
}

void FVibeUEReadinessSignal::PublishIfCurrentMapChanged()
{
	check(IsInGameThread());
	if (!bHasPublishedCurrentMap || GetCurrentMapPackageName() != LastPublishedCurrentMap)
	{
		Publish();
	}
}

void FVibeUEReadinessSignal::SchedulePublishIfCurrentMapChanged()
{
	check(IsInGameThread());
	if (PendingMapReconcileHandle.IsValid())
	{
		return;
	}
	// The core ticker runs from FEngineLoop::Tick, never inside the synchronous save that scheduled this.
	PendingMapReconcileHandle = FTSTicker::GetCoreTicker().AddTicker(FTickerDelegate::CreateLambda([](float)
	{
		PendingMapReconcileHandle.Reset();
		PublishIfCurrentMapChanged();
		return false;
	}));
}

FString FVibeUEReadinessSignal::GetSignalPathForPid(uint32 ProcessId)
{
	// Deliberately not FVibeUEPaths::GetSignalsDir() — that creates the directory, and callers such as
	// Remove() must be able to name the file without touching the filesystem.
	return FPaths::Combine(
		FPaths::ProjectSavedDir(),
		TEXT("VibeUE"),
		TEXT("Signals"),
		FString::Printf(TEXT("editor-%u-true.json"), ProcessId));
}

FString FVibeUEReadinessSignal::GetSignalPath()
{
	return GetSignalPathForPid(FPlatformProcess::GetCurrentProcessId());
}

FDateTime FVibeUEReadinessSignal::GetSessionStartUtc()
{
	// GStartTime is FPlatformTime::Seconds() sampled at engine start, so the delta from "now" gives
	// this process's age. Wall-clock start time is what lets an agent reject a stale signal left by a
	// crashed editor whose PID was reused.
	const double SecondsSinceStart = FMath::Max(0.0, FPlatformTime::Seconds() - GStartTime);
	return FDateTime::UtcNow() - FTimespan::FromSeconds(SecondsSinceStart);
}

FString FVibeUEReadinessSignal::GetCurrentMapPackageName()
{
#if WITH_EDITOR
	if (GEditor)
	{
		if (const UWorld* World = GEditor->GetEditorWorldContext().World())
		{
			if (const UPackage* Package = World->GetPackage())
			{
				// Unsaved worlds report their /Temp/ package — still tells a watcher "not your map".
				return Package->GetName();
			}
		}
	}
#endif
	return FString();
}

FString FVibeUEReadinessSignal::BuildSignalJson(uint32 ProcessId, const FDateTime& SessionStartUtc, const FDateTime& CreatedUtc,
	const FString& CurrentMap, uint32 McpPort, bool bMcpListening, bool bMapOpenedSinceStart,
	bool bEditorInitialized)
{
	const TSharedRef<FJsonObject> Root = MakeShared<FJsonObject>();
	Root->SetStringField(TEXT("signal"), TEXT("toolsets-registered"));
	// JSON has no integer type distinct from double; a PID fits exactly in a double, and writing it as
	// a number keeps `json.load(...)["pid"] == pid` working for agents.
	Root->SetNumberField(TEXT("pid"), static_cast<double>(ProcessId));
	Root->SetStringField(TEXT("createdUtc"), CreatedUtc.ToIso8601());
	Root->SetStringField(TEXT("sessionStartUtc"), SessionStartUtc.ToIso8601());
	Root->SetStringField(TEXT("pluginVersion"), FVibeUEPaths::GetPluginVersionName());
	Root->SetStringField(TEXT("currentMap"), CurrentMap);
	// A /Temp/ package was never saved: the start-up world (/Temp/Untitled_N), a new level or a template copy.
	Root->SetBoolField(TEXT("currentMapIsTemp"), FPackageName::IsTempPackage(CurrentMap));
	Root->SetBoolField(TEXT("mapOpenedSinceStart"), bMapOpenedSinceStart);
	Root->SetBoolField(TEXT("editorInitialized"), bEditorInitialized);
	// MCP endpoint status (issue B6): port and whether this process's MCP module reports it listening.
	Root->SetNumberField(TEXT("mcpPort"), static_cast<double>(McpPort));
	Root->SetBoolField(TEXT("mcpListening"), bMcpListening);
	Root->SetObjectField(TEXT("environment"), FVibeUEEnvironment::BuildObject());

	FString Payload;
	const TSharedRef<TJsonWriter<>> Writer = TJsonWriterFactory<>::Create(&Payload);
	FJsonSerializer::Serialize(Root, Writer);
	return Payload;
}

FString FVibeUEReadinessSignal::BuildSignalJson(uint32 ProcessId, const FDateTime& SessionStartUtc,
	const FDateTime& CreatedUtc, const FString& CurrentMap, uint32 McpPort, bool bMcpListening)
{
	return BuildSignalJson(ProcessId, SessionStartUtc, CreatedUtc, CurrentMap, McpPort, bMcpListening, false, false);
}

bool FVibeUEReadinessSignal::Publish()
{
	const FString SignalsDir = FVibeUEPaths::GetSignalsDir();
	if (SignalsDir.IsEmpty())
	{
		UE_LOG(LogVibeUESignal, Error, TEXT("VibeUE: failed to create signal directory under %s"), *FPaths::ProjectSavedDir());
		return false;
	}

	const uint32 ProcessId = FPlatformProcess::GetCurrentProcessId();
	const FString SignalPath = GetSignalPathForPid(ProcessId);
	const FString TempPath = SignalPath + TEXT(".tmp");

	// MCP endpoint status for the signal (issue B6). Publish runs on the game thread (RegisterToolsets
	// / OnMapOpened), so it is safe to read the ModelContextProtocol module here. The bind-probe
	// cross-check happens after the write (below), where it can open a bounded startup-grace window
	// instead of logging a spurious error while the listener is still coming up.
	uint32 McpPort = 0;
	bool bMcpListening = false;
	FVibeUEMcpStatus::Query(McpPort, bMcpListening);

	const FString CurrentMap = GetCurrentMapPackageName();
	const FString Payload = BuildSignalJson(ProcessId, GetSessionStartUtc(), FDateTime::UtcNow(), CurrentMap, McpPort,
		bMcpListening, bReadinessMapOpenedSinceStart, bReadinessEditorInitialized);
	const bool bCurrentMapIsTemp = FPackageName::IsTempPackage(CurrentMap);

	// Write-then-move: prevents a watcher from seeing a partial file. IFileManager::Move deletes an existing
	// destination before moving, so a republish can briefly leave the file absent (not atomic replacement).
	if (!FFileHelper::SaveStringToFile(Payload, *TempPath, FFileHelper::EEncodingOptions::ForceUTF8WithoutBOM))
	{
		UE_LOG(LogVibeUESignal, Error, TEXT("VibeUE: failed to stage readiness signal: %s"), *TempPath);
		return false;
	}

	IFileManager& FileManager = IFileManager::Get();
	if (!FileManager.Move(*SignalPath, *TempPath, /*Replace=*/true, /*EvenIfReadOnly=*/true))
	{
		UE_LOG(LogVibeUESignal, Error, TEXT("VibeUE: failed to publish readiness signal: %s"), *SignalPath);
		FileManager.Delete(*TempPath, /*RequireExists=*/false, /*EvenIfReadOnly=*/true, /*Quiet=*/true);
		return false;
	}

	LastPublishedCurrentMap = CurrentMap;
	bHasPublishedCurrentMap = true;

	// The map state is logged too, so the start-up sequence of publishes can be read back from the log.
	UE_LOG(LogVibeUESignal, Display,
		TEXT("VibeUE: readiness signal published: %s currentMap=%s currentMapIsTemp=%s mapOpenedSinceStart=%s ")
		TEXT("editorInitialized=%s"),
		*SignalPath, *CurrentMap, bCurrentMapIsTemp ? TEXT("true") : TEXT("false"),
		bReadinessMapOpenedSinceStart ? TEXT("true") : TEXT("false"),
		bReadinessEditorInitialized ? TEXT("true") : TEXT("false"));

	// Cross-check MCP status now that the signal is on disk. During startup the listener has usually
	// not bound yet, so this opens a bounded grace window that republishes the signal (flipping
	// mcpListening to true) the moment the listener comes up, and only logs one error if the grace
	// expires with no local server. Idempotent across republishes (map-open).
	FVibeUEMcpStatus::OnReadinessPublished(McpPort, bMcpListening);
	return true;
}

void FVibeUEReadinessSignal::Remove()
{
	// Never leave a startup-grace ticker running past a Remove() (module shutdown / editor pre-exit):
	// its callback must not touch signal state after teardown. Safe no-op when none is pending.
	// The ticker handle is plain game-thread state: a forced exit can reach Remove() from another thread (the
	// console-control thread, a crashing worker), and then only the files are deleted. Such an exit either
	// TerminateProcess()es right after or comes back through OnPreExit, which cancels it on the game thread.
	if (IsInGameThread())
	{
		FVibeUEMcpStatus::CancelStartupGraceTicker();
		if (PendingMapReconcileHandle.IsValid())
		{
			FTSTicker::RemoveTicker(PendingMapReconcileHandle);
			PendingMapReconcileHandle.Reset();
		}
		LastPublishedCurrentMap.Empty();
		bHasPublishedCurrentMap = false;
	}

	IFileManager& FileManager = IFileManager::Get();
	const FString SignalPath = GetSignalPath();
	FileManager.Delete(*SignalPath, /*RequireExists=*/false, /*EvenReadOnly=*/true, /*Quiet=*/true);
	FileManager.Delete(*(SignalPath + TEXT(".tmp")), /*RequireExists=*/false, /*EvenReadOnly=*/true, /*Quiet=*/true);
}
