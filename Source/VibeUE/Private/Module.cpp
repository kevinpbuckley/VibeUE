// Copyright Buckley Builds LLC 2026 All Rights Reserved.

#include "Module.h"
#include "Modules/ModuleManager.h"
#include "IImageWrapperModule.h"
#include "EditorSubsystem.h"
#include "Editor.h"
#if WITH_EDITOR
#include "UObject/ObjectSaveContext.h"
#endif
#include "Core/ToolRegistry.h"
#include "HAL/IConsoleManager.h"
#include "HAL/PlatformProcess.h"
#include "HAL/PlatformFileManager.h"
#include "HAL/FileManager.h"
#include "Tools/PythonTools.h"
#include "ToolsetRegistry/UToolsetRegistry.h"
#include "ToolsetRegistry/ToolsetDefinition.h"
#include "Core/VibeUEMCPToolBridge.h"
#include "IModelContextProtocolModule.h"
#include "UObject/UObjectHash.h"
#include "UObject/UObjectIterator.h"
#include "Utils/VibeUEPaths.h"
#include "Utils/VibeUEReadinessSignal.h"
#include "Utils/VibeUEHealthSignal.h"
#include "Misc/Paths.h"
#include "Misc/FileHelper.h"
#include "PythonAPI/BehaviorTreeServiceInternal.h"
#include "PythonAPI/UWorkflowService.h"
#include "PythonAPI/UPIEActorService.h"
#include "PythonAPI/UInputService.h"
#include "PythonAPI/UPerformanceService.h"
#include "PythonAPI/UTransactionService.h"
#include "Misc/CoreDelegates.h"
#include "CoreGlobals.h"
#if WITH_VIBEUE_EQS
#include "PythonAPI/EnvQueryServiceInternal.h"
#endif

#define LOCTEXT_NAMESPACE "FModule"

// Console command to list all registered tools
static void ListVibeUETools()
{
	FToolRegistry& Registry = FToolRegistry::Get();
	if (!Registry.IsInitialized())
	{
		UE_LOG(LogTemp, Warning, TEXT("Tool Registry not initialized"));
		return;
	}

	const TArray<FToolMetadata>& Tools = Registry.GetAllTools();
	UE_LOG(LogTemp, Display, TEXT("=== VibeUE Tool Registry ==="));
	UE_LOG(LogTemp, Display, TEXT("Total tools: %d"), Tools.Num());
	
	for (const FToolMetadata& Tool : Tools)
	{
		UE_LOG(LogTemp, Display, TEXT("  Tool: %s"), *Tool.Name);
		UE_LOG(LogTemp, Display, TEXT("    Category: %s"), *Tool.Category);
		UE_LOG(LogTemp, Display, TEXT("    Description: %s"), *Tool.Description);
		UE_LOG(LogTemp, Display, TEXT("    Parameters: %d"), Tool.Parameters.Num());
		for (const FToolParameter& Param : Tool.Parameters)
		{
			UE_LOG(LogTemp, Display, TEXT("      - %s (%s, %s)"), 
				*Param.Name, 
				*Param.Type, 
				Param.bRequired ? TEXT("required") : TEXT("optional"));
		}
	}
}

// Console command to test a tool
static void TestVibeUETool(const TArray<FString>& Args, FOutputDevice& Ar)
{
	if (Args.Num() < 1)
	{
		Ar.Log(TEXT("Usage: VibeUE.TestTool <ToolName> [ParamName=Value ...]"));
		return;
	}

	FToolRegistry& Registry = FToolRegistry::Get();
	if (!Registry.IsInitialized())
	{
		Ar.Log(TEXT("Tool Registry not initialized"));
		return;
	}

	FString ToolName = Args[0];
	TMap<FString, FString> Parameters;

	// Parse parameters
	for (int32 i = 1; i < Args.Num(); ++i)
	{
		FString Arg = Args[i];
		int32 EqualsIndex;
		if (Arg.FindChar(TEXT('='), EqualsIndex))
		{
			FString ParamName = Arg.Left(EqualsIndex);
			FString ParamValue = Arg.Mid(EqualsIndex + 1);
			Parameters.Add(ParamName, ParamValue);
		}
	}

	Ar.Logf(TEXT("Executing tool: %s"), *ToolName);
	FString Result = Registry.ExecuteTool(ToolName, Parameters);
	Ar.Logf(TEXT("Result: %s"), *Result);
}

static FAutoConsoleCommand ListToolsCommand(
	TEXT("VibeUE.ListTools"),
	TEXT("List all registered VibeUE tools"),
	FConsoleCommandDelegate::CreateStatic(ListVibeUETools)
);

// Console command to refresh tool registry
static void RefreshVibeUETools()
{
	FToolRegistry& Registry = FToolRegistry::Get();
	Registry.Refresh();
	UE_LOG(LogTemp, Display, TEXT("Tool Registry refreshed. Total tools: %d"), Registry.GetAllTools().Num());
}

static FAutoConsoleCommand RefreshToolsCommand(
	TEXT("VibeUE.RefreshTools"),
	TEXT("Refresh the VibeUE tool registry"),
	FConsoleCommandDelegate::CreateStatic(RefreshVibeUETools)
);

static FAutoConsoleCommandWithArgsAndOutputDevice TestToolCommand(
	TEXT("VibeUE.TestTool"),
	TEXT("Test a VibeUE tool: VibeUE.TestTool <ToolName> [ParamName=Value ...]"),
	FConsoleCommandWithArgsAndOutputDeviceDelegate::CreateStatic(TestVibeUETool)
);

// Console command to write the VibeUE agent guide to the project root from the bundled
// sample — mirrors Epic's ModelContextProtocol.GenerateClientConfig.
//
// Resolves the plugin location via FVibeUEPaths so it works whether VibeUE was installed
// from FAB (Engine/Plugins/Marketplace) or Git (Project/Plugins) — the install-dependent
// path is the whole reason this command exists.
//
// Agent memory files are loaded into EVERY session of the agent, so the default writes a short
// brief (Content/samples/AGENTS.brief.md.sample, about 1 KB) that points at the full guide
// (AGENTS.md.sample) for the agent to read on demand. "full" copies the whole guide in instead;
// "import" writes a one-line `@<full guide path>` for the agents that resolve imports (Claude
// Code, Gemini CLI; note they still load the whole guide at startup), others get the brief.
// Copilot also reads AGENTS.md/CLAUDE.md/GEMINI.md, so "All" covers it.
static void GenerateVibeUEAgentConfig(const TArray<FString>& Args, FOutputDevice& Ar)
{
	const FString Client = (Args.Num() > 0) ? Args[0].ToLower() : TEXT("all");

	bool bImportRequested = false;
	bool bFullRequested = false;
	for (int32 i = 1; i < Args.Num(); ++i)
	{
		const FString A = Args[i].ToLower();
		if (A == TEXT("import") || A == TEXT("link") || A == TEXT("-import") || A == TEXT("--import"))
		{
			bImportRequested = true;
		}
		else if (A == TEXT("full") || A == TEXT("-full") || A == TEXT("--full"))
		{
			bFullRequested = true;
		}
	}

	const FString ContentDir = FVibeUEPaths::GetPluginContentDir();
	if (ContentDir.IsEmpty())
	{
		Ar.Log(TEXT("VibeUE.GenerateAgentConfig: ERROR — could not locate the VibeUE plugin."));
		return;
	}

	// Absolute path — used both to load the sample and (in import mode) as the @import
	// target. Must be absolute: with a FAB install the plugin lives outside the project,
	// so a relative path from the project root would be long and CWD-fragile.
	const FString SamplePath = FPaths::ConvertRelativePathToFull(
		FPaths::Combine(ContentDir, TEXT("samples"), TEXT("AGENTS.md.sample")));
	FString SampleContent;
	if (!FFileHelper::LoadFileToString(SampleContent, *SamplePath))
	{
		Ar.Logf(TEXT("VibeUE.GenerateAgentConfig: ERROR — could not read sample at %s"), *SamplePath);
		return;
	}

	const FString ProjectRoot = FPaths::ConvertRelativePathToFull(FPaths::ProjectDir());

	// The brief names the full guide by a project-relative path when the plugin lives inside
	// the project (Git install), else by its absolute path (FAB install under the engine).
	FString BriefContent;
	if (!bFullRequested)
	{
		const FString BriefPath = FPaths::ConvertRelativePathToFull(
			FPaths::Combine(ContentDir, TEXT("samples"), TEXT("AGENTS.brief.md.sample")));
		if (FFileHelper::LoadFileToString(BriefContent, *BriefPath))
		{
			FString GuideRef = SamplePath;
			if (!FPaths::MakePathRelativeTo(GuideRef, *ProjectRoot) || GuideRef.StartsWith(TEXT("..")))
			{
				GuideRef = SamplePath;
			}
			BriefContent.ReplaceInline(TEXT("{GUIDE_PATH}"), *GuideRef, ESearchCase::CaseSensitive);
		}
		else
		{
			Ar.Logf(TEXT("VibeUE.GenerateAgentConfig: no brief at %s — copying the full guide in."), *BriefPath);
			BriefContent.Reset();
		}
	}

	// Target file per agent, and whether that agent resolves @-imports.
	TArray<TPair<FString, bool>> Targets; // (filename relative to project root, bSupportsImport)
	if (Client == TEXT("claude") || Client == TEXT("claudecode"))
	{
		Targets.Add(TPair<FString, bool>(TEXT("CLAUDE.md"), true));
	}
	else if (Client == TEXT("gemini"))
	{
		Targets.Add(TPair<FString, bool>(TEXT("GEMINI.md"), true));
	}
	else if (Client == TEXT("copilot"))
	{
		Targets.Add(TPair<FString, bool>(TEXT(".github/copilot-instructions.md"), false));
	}
	else if (Client == TEXT("codex") || Client == TEXT("hermes") || Client == TEXT("cursor") || Client == TEXT("agents") || Client == TEXT("agent"))
	{
		Targets.Add(TPair<FString, bool>(TEXT("AGENTS.md"), false));
	}
	else if (Client == TEXT("all"))
	{
		Targets.Add(TPair<FString, bool>(TEXT("CLAUDE.md"), true));   // Claude Code
		Targets.Add(TPair<FString, bool>(TEXT("GEMINI.md"), true));   // Gemini CLI
		Targets.Add(TPair<FString, bool>(TEXT("AGENTS.md"), false));  // Codex, Hermes, Cursor (and Copilot reads it too)
	}
	else
	{
		Ar.Logf(TEXT("VibeUE.GenerateAgentConfig: unknown client '%s'. Use: ClaudeCode | Gemini | Codex | Hermes | Cursor | Copilot | All."), *Client);
		return;
	}

	// VibeUE-managed block. The markers make re-runs idempotent and let the command refresh
	// only its own section without disturbing the user's own content in the file.
	const FString Version = FVibeUEPaths::GetPluginVersionName();
	const FString BeginMarker = FString::Printf(
		TEXT("<!-- BEGIN VibeUE (v%s) — generated by VibeUE.GenerateAgentConfig; re-run to refresh -->"), *Version);
	const FString EndMarker = TEXT("<!-- END VibeUE -->");

	IFileManager& FileManager = IFileManager::Get();

	for (const TPair<FString, bool>& Target : Targets)
	{
		const FString& FileName = Target.Key;
		const bool bSupportsImport = Target.Value;
		const bool bUseImport = bImportRequested && bSupportsImport;
		if (bImportRequested && !bSupportsImport)
		{
			Ar.Logf(TEXT("VibeUE.GenerateAgentConfig: %s does not resolve @-imports — writing the brief instead."), *FileName);
		}

		FString Body;
		if (bUseImport)
		{
			Body = FString::Printf(TEXT("@%s\n"), *SamplePath);
		}
		else
		{
			Body = BriefContent.IsEmpty() ? SampleContent : BriefContent;
			if (!Body.EndsWith(TEXT("\n")))
			{
				Body += TEXT("\n");
			}
		}
		const FString Block = BeginMarker + TEXT("\n") + Body + EndMarker + TEXT("\n");

		const FString FullPath = FPaths::Combine(ProjectRoot, FileName);

		FString NewContent;
		FString Existing;
		if (FFileHelper::LoadFileToString(Existing, *FullPath))
		{
			const int32 BeginIdx = Existing.Find(TEXT("<!-- BEGIN VibeUE"), ESearchCase::IgnoreCase, ESearchDir::FromStart);
			if (BeginIdx != INDEX_NONE)
			{
				int32 EndIdx = Existing.Find(*EndMarker, ESearchCase::IgnoreCase, ESearchDir::FromStart, BeginIdx);
				if (EndIdx != INDEX_NONE)
				{
					EndIdx += EndMarker.Len();
					// Swallow one trailing newline so repeated runs don't accrete blank lines.
					if (EndIdx < Existing.Len() && Existing[EndIdx] == TEXT('\n'))
					{
						++EndIdx;
					}
					NewContent = Existing.Left(BeginIdx) + Block + Existing.RightChop(EndIdx);
				}
				else
				{
					// Begin marker but no end marker (hand-edited / truncated) — replace to EOF.
					NewContent = Existing.Left(BeginIdx) + Block;
				}
				Ar.Logf(TEXT("VibeUE.GenerateAgentConfig: refreshed VibeUE block in %s"), *FullPath);
			}
			else
			{
				NewContent = Existing;
				if (!NewContent.EndsWith(TEXT("\n")))
				{
					NewContent += TEXT("\n");
				}
				NewContent += TEXT("\n") + Block;
				Ar.Logf(TEXT("VibeUE.GenerateAgentConfig: appended VibeUE block to existing %s"), *FullPath);
			}
		}
		else
		{
			NewContent = Block;
			Ar.Logf(TEXT("VibeUE.GenerateAgentConfig: created %s (%s)"), *FullPath,
				bUseImport ? TEXT("import") : (BriefContent.IsEmpty() ? TEXT("full guide") : TEXT("brief")));
		}

		// Ensure the parent directory exists (e.g. .github/ for Copilot).
		FileManager.MakeDirectory(*FPaths::GetPath(FullPath), /*Tree=*/true);

		// Force UTF-8 (no BOM) — markdown agent files must be UTF-8; the default
		// AutoDetect writes UTF-16 when the guide contains non-ASCII (em dashes, etc.).
		if (!FFileHelper::SaveStringToFile(NewContent, *FullPath, FFileHelper::EEncodingOptions::ForceUTF8WithoutBOM))
		{
			Ar.Logf(TEXT("VibeUE.GenerateAgentConfig: ERROR — failed to write %s"), *FullPath);
		}
	}

	const FString McpConfigClient = (Client == TEXT("hermes")) ? TEXT("Codex") : ((Args.Num() > 0) ? Args[0] : TEXT("All"));
	Ar.Logf(TEXT("VibeUE.GenerateAgentConfig: done (source: %s). Tip: also run 'ModelContextProtocol.GenerateClientConfig %s' to write .mcp.json."),
		*SamplePath, *McpConfigClient);
}

static FAutoConsoleCommandWithArgsAndOutputDevice GenerateAgentConfigCommand(
	TEXT("VibeUE.GenerateAgentConfig"),
	TEXT("Write the VibeUE agent guide to the project root from the bundled sample. ")
	TEXT("Usage: VibeUE.GenerateAgentConfig [ClaudeCode|Gemini|Codex|Hermes|Cursor|Copilot|All] [full|import]. ")
	TEXT("Default All -> CLAUDE.md + GEMINI.md + AGENTS.md, each with a ~1 KB brief that points at the full guide. ")
	TEXT("'full' copies the whole guide in; 'import' writes a one-line @import of it for Claude/Gemini."),
	FConsoleCommandWithArgsAndOutputDeviceDelegate::CreateStatic(GenerateVibeUEAgentConfig)
);


void FModule::StartupModule()
{
	UE_LOG(LogTemp, Display, TEXT("VibeUE Module has started"));

	// Skip all interactive services when running as a commandlet (e.g. -run=Cook).
	// The MCP HTTP server and Python services keep threads alive that prevent
	// UnrealEditor-Cmd.exe from exiting cleanly, causing UAT cook timeouts.
	// A headless script (-run=pythonscript) still gets the service toolsets, which start no threads.
	if (IsRunningCommandlet())
	{
		if (!IsRunningCookCommandlet())
		{
			FCoreDelegates::GetOnPostEngineInit().AddRaw(this, &FModule::RegisterHeadlessToolsets);
		}
		return;
	}

	// Ortho tile decoding runs on MCP workers. Modules must first load on the game thread.
	FModuleManager::LoadModuleChecked<IImageWrapperModule>(TEXT("ImageWrapper"));
	bServicesInitialized = true;
	UWorkflowService::InitializeJournal();

	// Clear screenshots directory from previous sessions to save disk space
	FVibeUEPaths::ClearScreenshotsDir();

	// Initialize Tool Registry (reflection-based tools)
	FToolRegistry::Get().Initialize();

	// Register PreExit callback to cleanup Python references before Unreal GC
	FCoreDelegates::OnPreExit.AddRaw(this, &FModule::OnPreExit);

	// A forced exit skips OnPreExit and ShutdownModule; clean the signal files on WillTerminate too.
	RegisterWillTerminateHook();

	// Expose VibeUE service toolsets on UE 5.8's native ToolsetRegistry / MCP endpoint.
	// The registry needs GEditor; register now if it's already up (late/hot-reload load),
	// otherwise defer to PostEngineInit. Branch on GEditor directly to avoid the registry's
	// "Editor is not available" warning during normal startup.
	if (GEditor)
	{
		RegisterToolsets();
	}
	else
	{
		FCoreDelegates::GetOnPostEngineInit().AddRaw(this, &FModule::RegisterToolsets);
	}
}

// Collect every non-abstract UToolsetDefinition subclass defined in this module (/Script/VibeUE)
// that exposes at least one AICallable tool. Reflection-based so new services are picked up
// automatically without editing this file.
static void GatherVibeUEToolsetClasses(TArray<UClass*>& OutClasses)
{
	TArray<UClass*> Derived;
	GetDerivedClasses(UToolsetDefinition::StaticClass(), Derived, /*bRecursive*/ true);

	const UPackage* VibeUEPackage = FindPackage(nullptr, TEXT("/Script/VibeUE"));
	for (UClass* Class : Derived)
	{
		if (!Class || Class->HasAnyClassFlags(CLASS_Abstract) || Class->GetOutermost() != VibeUEPackage)
		{
			continue;
		}

		// Skip toolsets with no AICallable functions (e.g. instance-only services) — they'd
		// register as an empty toolset.
		bool bHasAICallable = false;
		for (TFieldIterator<UFunction> It(Class); It && !bHasAICallable; ++It)
		{
			const TValueOrError<bool, FString> Result = UToolsetDefinition::IsFunctionAICallable(*It);
			bHasAICallable = Result.HasValue() && Result.GetValue();
		}
		if (bHasAICallable)
		{
			OutClasses.Add(Class);
		}
	}
}

// A tool must hand its result back as its return value. ToolsetRegistry publishes an output reference parameter
// (FString& OutX, FInfo& OutInfo) as a required INPUT of the MCP tool and returns only the return value, so such a
// tool cannot be called the natural way and loses its data when it is called (issue #687: 44 tools shipped like
// that). Name every offender in the log at startup, as an Error, so the next one is caught on the first launch.
static int32 ReportToolsWithOutputParameters(const TArray<UClass*>& ToolsetClasses)
{
	int32 NumOffenders = 0;
	for (UClass* Class : ToolsetClasses)
	{
		for (TFieldIterator<UFunction> FuncIt(Class); FuncIt; ++FuncIt)
		{
			const TValueOrError<bool, FString> Callable = UToolsetDefinition::IsFunctionAICallable(*FuncIt);
			if (!Callable.HasValue() || !Callable.GetValue())
			{
				continue;
			}

			TArray<FString> OutputParams;
			for (TFieldIterator<FProperty> ParamIt(*FuncIt); ParamIt; ++ParamIt)
			{
				// T& is OutParm alone; a const T& input adds ConstParm | ReferenceParm, UPARAM(ref) adds ReferenceParm.
				if (ParamIt->HasAllPropertyFlags(CPF_Parm | CPF_OutParm)
					&& !ParamIt->HasAnyPropertyFlags(CPF_ReturnParm | CPF_ConstParm | CPF_ReferenceParm))
				{
					OutputParams.Add(ParamIt->GetName());
				}
			}
			if (OutputParams.Num() > 0)
			{
				++NumOffenders;
				UE_LOG(LogTemp, Error,
					TEXT("VibeUE: tool %s.%s returns through output parameter(s) [%s]. Over MCP they are required inputs and their ")
					TEXT("values are dropped: return the value instead (see Private/Utils/VibeUEToolError.h)."),
					*Class->GetName(), *FuncIt->GetName(), *FString::Join(OutputParams, TEXT(", ")));
			}
		}
	}
	return NumOffenders;
}

void FModule::RegisterToolsets()
{
	// A reused process ID must not inherit a stale signal from an unclean Editor exit. This runs late
	// in startup, so BuildAndLaunchGame also clears the file right after launch — see the script.
	FVibeUEReadinessSignal::Remove();

	// Service layer -> Epic's ToolsetRegistry (AICallable tools).
	if (UToolsetRegistry::IsAvailable())
	{
		TArray<UClass*> ToolsetClasses;
		GatherVibeUEToolsetClasses(ToolsetClasses);
		for (UClass* Class : ToolsetClasses)
		{
			UToolsetRegistry::RegisterToolsetClass(Class);
		}
		const int32 NumOutputParamTools = ReportToolsWithOutputParameters(ToolsetClasses);
		UE_LOG(LogTemp, Display, TEXT("VibeUE: registered %d service toolset(s) with ToolsetRegistry (%d tool(s) with output parameters)."),
			ToolsetClasses.Num(), NumOutputParamTools);
	}
	else
	{
		UE_LOG(LogTemp, Warning, TEXT("VibeUE: ToolsetRegistry not available; service toolsets not registered."));
	}

	// Dynamic FToolRegistry tools -> Epic's MCP endpoint (independent of ToolsetRegistry).
	VibeUEMCPToolBridge::RegisterAll();

	// ModelContextProtocol.RefreshTools drops every registered MCP tool and broadcasts
	// OnRefreshTools for providers to re-add themselves (Epic's editor module does this for
	// ToolsetRegistry adapters, so the service toolsets above survive on their own). Without
	// this subscription the bridged tools stay gone until the next editor restart.
	if (IModelContextProtocolModule* MCPModule = IModelContextProtocolModule::Get();
		MCPModule && !OnRefreshToolsHandle.IsValid())
	{
		OnRefreshToolsHandle = MCPModule->OnRefreshTools().AddRaw(this, &FModule::HandleMCPRefreshTools);
	}

#if WITH_EDITOR
	// A late load (StartupModule found GEditor up) comes after OnEditorInitialized, which the editor broadcasts
	// once per process at the end of FUnrealEdMisc::OnInit, before the first FEngineLoop::Tick; that tick is the
	// first to increment GFrameCounter. So a non-zero frame counter here means start-up is already over.
	// Exclusion: a late load during frame 0 (e.g. via -ExecCmds deferred commands on tick 1) leaves it false.
	if (GFrameCounter > 0)
	{
		FVibeUEReadinessSignal::NoteEditorInitialized();
	}
#endif

	// Reaching the end of RegisterToolsets is the complete readiness contract.
	FVibeUEReadinessSignal::Publish();

	// Out-of-band liveness for agents: Epic's MCP endpoint runs on the game thread with no request
	// timeout, so a wedged editor hangs clients for their full timeout. The heartbeat file lets an
	// agent tell dead / wedged / healthy apart from the filesystem (issue #555).
	FVibeUEHealthSignal::Start();

	// Record who began each transaction (user input or a script), for vibeue.editor_state() (#701).
	UTransactionService::StartOriginTracking();

#if WITH_EDITOR
	// The signal's currentMap field must track map changes, not just the map loaded at startup —
	// agents gate world edits on it after a relaunch (issue #554).
	if (!OnMapOpenedHandle.IsValid())
	{
		OnMapOpenedHandle = FEditorDelegates::OnMapOpened.AddLambda([](const FString&, bool)
		{
			FVibeUEReadinessSignal::NoteMapOpened();
			FVibeUEReadinessSignal::Publish();
		});
	}
	// editorInitialized: the editor broadcasts this after its startup-map step, so a watcher can tell the
	// start-up world (/Temp/Untitled_0) that precedes the startup map from a temp map the editor stays on.
	if (!OnEditorInitializedHandle.IsValid())
	{
		OnEditorInitializedHandle = FEditorDelegates::OnEditorInitialized.AddLambda([](double)
		{
			FVibeUEReadinessSignal::NoteEditorInitialized();
			FVibeUEReadinessSignal::Publish();
		});
	}
	// File > New Level (UEditorEngine::NewMap) broadcasts only MapChange(NewMap), not OnMapOpened: re-publish so
	// currentMap follows it. A new level is not a map open, so mapOpenedSinceStart stays as it is. Map_Load
	// broadcasts MapChange(NewMap) before OnMapOpened, so a map load publishes twice: the first snapshot keeps
	// the previous mapOpenedSinceStart value.
	if (!OnMapChangeHandle.IsValid())
	{
		OnMapChangeHandle = FEditorDelegates::MapChange.AddLambda([](uint32 Flags)
		{
			if (Flags & MapChangeEventFlags::NewMap)
			{
				FVibeUEReadinessSignal::Publish();
			}
		});
	}
	// Saving a never-saved /Temp/ world (e.g. LevelEditorSubsystem::NewLevel or Save As to a new path) renames
	// its package in place and broadcasts PostSaveWorldWithContext, not OnMapOpened or MapChange(NewMap).
	// That broadcast comes from the world package's own save inside FileHelpers SaveWorld, which can still fail
	// a later step (external packages, map build data) and rename the package and world back, broadcasting
	// nothing more. So re-read the editor world on the next core tick, after SaveWorld returned, and re-publish
	// when its package name differs from the last publish.
	if (!OnPostSaveWorldHandle.IsValid())
	{
		OnPostSaveWorldHandle = FEditorDelegates::PostSaveWorldWithContext.AddLambda(
			[](UWorld* World, FObjectPostSaveContext ObjectSaveContext)
			{
				if (World && GEditor && World == GEditor->GetEditorWorldContext().World()
					&& ObjectSaveContext.SaveSucceeded()
					&& !ObjectSaveContext.IsFromAutoSave()
					&& !ObjectSaveContext.IsProceduralSave()
					&& !ObjectSaveContext.IsCooking())
				{
					FVibeUEReadinessSignal::SchedulePublishIfCurrentMapChanged();
				}
			});
	}
#endif
}

void FModule::RegisterHeadlessToolsets()
{
	if (bHeadlessToolsetsRegistered)
	{
		return;
	}
	if (!UToolsetRegistry::IsAvailable())
	{
		UE_LOG(LogTemp, Display, TEXT("VibeUE: ToolsetRegistry not available in this commandlet; service toolsets not registered."));
		return;
	}

	TArray<UClass*> ToolsetClasses;
	GatherVibeUEToolsetClasses(ToolsetClasses);
	for (UClass* Class : ToolsetClasses)
	{
		UToolsetRegistry::RegisterToolsetClass(Class);
	}
	bHeadlessToolsetsRegistered = true;
	UE_LOG(LogTemp, Display, TEXT("VibeUE: registered %d service toolset(s) for a headless commandlet (no MCP bridge, signals or journal)."),
		ToolsetClasses.Num());
}

void FModule::HandleMCPRefreshTools()
{
	// RefreshTools already emptied the MCP module's tool list; UnregisterAll() only clears
	// the bridge's now-stale tracking list so RegisterAll() starts from a clean slate.
	VibeUEMCPToolBridge::UnregisterAll();
	VibeUEMCPToolBridge::RegisterAll();
}

void FModule::UnregisterToolsets()
{
#if WITH_EDITOR
	if (OnMapOpenedHandle.IsValid())
	{
		FEditorDelegates::OnMapOpened.Remove(OnMapOpenedHandle);
		OnMapOpenedHandle.Reset();
	}
	if (OnEditorInitializedHandle.IsValid())
	{
		FEditorDelegates::OnEditorInitialized.Remove(OnEditorInitializedHandle);
		OnEditorInitializedHandle.Reset();
	}
	if (OnMapChangeHandle.IsValid())
	{
		FEditorDelegates::MapChange.Remove(OnMapChangeHandle);
		OnMapChangeHandle.Reset();
	}
	if (OnPostSaveWorldHandle.IsValid())
	{
		FEditorDelegates::PostSaveWorldWithContext.Remove(OnPostSaveWorldHandle);
		OnPostSaveWorldHandle.Reset();
	}
#endif

	if (OnRefreshToolsHandle.IsValid())
	{
		if (IModelContextProtocolModule* MCPModule = IModelContextProtocolModule::Get())
		{
			MCPModule->OnRefreshTools().Remove(OnRefreshToolsHandle);
		}
		OnRefreshToolsHandle.Reset();
	}

	VibeUEMCPToolBridge::UnregisterAll();

	if (UToolsetRegistry::IsAvailable())
	{
		TArray<UClass*> ToolsetClasses;
		GatherVibeUEToolsetClasses(ToolsetClasses);
		for (UClass* Class : ToolsetClasses)
		{
			UToolsetRegistry::UnregisterToolsetClass(Class);
		}
	}
}

void FModule::ShutdownModule()
{
	// The forced-exit hook points at this module object; drop it before the cleanup it duplicates.
	UnregisterWillTerminateHook();

	UWorkflowService::ShutdownJournal();
	UTransactionService::StopOriginTracking();
	FVibeUEHealthSignal::Stop();
	FVibeUEReadinessSignal::Remove();

	// Unhook PIEActorService's EndPIE delegate. It is a raw static callback into this DLL, so it
	// must not outlive the module (same reason as the helper caches below).
	UPIEActorService::ShutdownEndPIEHook();

	// Same reason: InputService's held injections/keys (EndPIE handler, throttling entry, hold tickers) and
	// PerformanceService's background-throttling entry. At editor exit OnPreExit has already done both while
	// GEditor still existed; here they are no-ops then, or only reset handles if GEditor is gone.
	UInputService::ShutdownInjectionHooks();
	UPerformanceService::ShutdownThrottlingHook();

	// Release the BT node-class helper cache while FModuleManager / the asset registry still
	// exist — ~FGraphNodeClassHelper unhooks their delegates, which is UB at static teardown.
	VibeBT::ShutdownClassHelperCache();
#if WITH_VIBEUE_EQS
	// Same reason, same lifetime: the EQS service keeps its own FGraphNodeClassHelper cache.
	VibeEQS::ShutdownClassHelperCache();
#endif

	if (!bServicesInitialized)
	{
		// Commandlet: only the headless toolsets (if any) and the PostEngineInit binding to undo.
		FCoreDelegates::GetOnPostEngineInit().RemoveAll(this);
		if (bHeadlessToolsetsRegistered && UToolsetRegistry::IsAvailable())
		{
			TArray<UClass*> ToolsetClasses;
			GatherVibeUEToolsetClasses(ToolsetClasses);
			for (UClass* Class : ToolsetClasses)
			{
				UToolsetRegistry::UnregisterToolsetClass(Class);
			}
		}
		bHeadlessToolsetsRegistered = false;
		UE_LOG(LogTemp, Display, TEXT("VibeUE Module has shut down"));
		return;
	}

	// Unregister PreExit / PostEngineInit callbacks
	FCoreDelegates::OnPreExit.RemoveAll(this);
	FCoreDelegates::GetOnPostEngineInit().RemoveAll(this);

	// The MCP bridge's worker threads must not outlive this module (already done by OnPreExit at editor exit)
	VibeUEMCPToolBridge::CancelAllRunning();

	// Unregister service toolsets + MCP tools
	UnregisterToolsets();

	// Shutdown Tool Registry
	FToolRegistry::Get().Shutdown();

	UE_LOG(LogTemp, Display, TEXT("VibeUE Module has shut down"));
}

void FModule::OnPreExit()
{
	UE_LOG(LogTemp, Display, TEXT("VibeUE OnPreExit - cleaning up Python services"));
	// Wake the tool calls waiting off the game thread while HTTP still runs, and stop the bridge's worker threads
	VibeUEMCPToolBridge::CancelAllRunning();
	UWorkflowService::ShutdownJournal();
	UTransactionService::StopOriginTracking();
	FVibeUEHealthSignal::Stop();
	FVibeUEReadinessSignal::Remove();

	// GEditor still exists here (it is nulled in UEditorEngine::FinishDestroy, after this), so the throttling
	// entries come off its array for real; ShutdownModule repeats both as no-ops.
	UInputService::ShutdownInjectionHooks();
	UPerformanceService::ShutdownThrottlingHook();

	// Release all C++ Python service instances
	// This is safe because we're just clearing our own pointers
	
	// NOTE: We deliberately do NOT call into Python here.
	// During OnPreExit, the Python interpreter may already be partially shut down
	// or in an inconsistent state. Calling ExecPythonCommand can cause access
	// violations (reading address 0x28 = null pointer + offset).
	// The C++ cleanup above is sufficient - Python's own shutdown will handle
	// the rest of the garbage collection.
	
	UE_LOG(LogTemp, Display, TEXT("VibeUE OnPreExit - C++ cleanup complete"));
}

void FModule::RegisterWillTerminateHook()
{
	if (!OnWillTerminateHandle.IsValid())
	{
		OnWillTerminateHandle = FCoreDelegates::GetApplicationWillTerminateDelegate().AddRaw(this, &FModule::OnApplicationWillTerminate);
	}
}

void FModule::UnregisterWillTerminateHook()
{
	if (OnWillTerminateHandle.IsValid())
	{
		FCoreDelegates::GetApplicationWillTerminateDelegate().Remove(OnWillTerminateHandle);
		OnWillTerminateHandle.Reset();
	}
}

void FModule::OnApplicationWillTerminate()
{
	// FWindowsPlatformMisc::RequestExitWithStatus broadcasts this before TerminateProcess on a forced exit
	// (and before PostQuitMessage on a soft one, which later runs OnPreExit/ShutdownModule as well — every call
	// below is idempotent). Only the on-disk signals: the process is about to vanish, so nothing else matters
	// to an outside watcher, and a stale editor-<pid>-true.json is what headless runs used to leave behind.
	//
	// It is NOT always the game thread: ConsoleCtrlHandler broadcasts it on the console-control thread (Ctrl-C,
	// console close, logoff), and a crashing worker calls RequestExit(true) on itself — possibly the health
	// writer. A Join there is a self-join or races the game thread's later Stop(), so off the game thread, or
	// mid-crash, the writer is only flagged and woken; the game thread keeps ownership and joins it if it gets
	// that far. The Automation "Quit" runs on the game thread and takes the full path (unless tests failed,
	// which sets GIsCriticalError: the non-joining path deletes the same files).
	if (IsInGameThread() && !GIsCriticalError)
	{
		FVibeUEHealthSignal::Stop();
	}
	else
	{
		FVibeUEHealthSignal::RequestStopFromAnyThread();
	}
	// Thread-aware itself: off the game thread it deletes the files and leaves the grace ticker alone.
	FVibeUEReadinessSignal::Remove();
}

#undef LOCTEXT_NAMESPACE
	
IMPLEMENT_MODULE(FModule, VibeUE) 
