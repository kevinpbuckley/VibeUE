// Copyright Buckley Builds LLC 2026 All Rights Reserved.

#pragma once

#include "CoreMinimal.h"
#include "ToolsetRegistry/ToolsetDefinition.h"
#include "UMaterialNodeService.generated.h"

class UMaterial;
class UMaterialInstance;
class UMaterialExpression;
class UMaterialFunction;
struct FExpressionInput;




/**
 * Information about a material expression (node) in the material graph
 */
USTRUCT(BlueprintType)
struct FMaterialExpressionInfo
{
	GENERATED_BODY()

	/** Session-specific id ("<Class>_<pointer>"). Stable within one editor session but NOT across
	 *  restarts — persist ObjectPath if you need a durable reference. Accepted by the id-based lookups. */
	UPROPERTY(BlueprintReadWrite, Category = "MaterialNode")
	FString Id;

	/** Full object path of this expression (e.g. "/Game/M.M:MaterialExpressionConstant3Vector_0").
	 *  Session-independent; also accepted anywhere an ExpressionId is taken. */
	UPROPERTY(BlueprintReadWrite, Category = "MaterialNode")
	FString ObjectPath;

	UPROPERTY(BlueprintReadWrite, Category = "MaterialNode")
	FString ClassName;

	UPROPERTY(BlueprintReadWrite, Category = "MaterialNode")
	FString DisplayName;

	UPROPERTY(BlueprintReadWrite, Category = "MaterialNode")
	FString Category;

	UPROPERTY(BlueprintReadWrite, Category = "MaterialNode")
	int32 PosX = 0;

	UPROPERTY(BlueprintReadWrite, Category = "MaterialNode")
	int32 PosY = 0;

	UPROPERTY(BlueprintReadWrite, Category = "MaterialNode")
	FString Description;

	UPROPERTY(BlueprintReadWrite, Category = "MaterialNode")
	bool bIsParameter = false;

	UPROPERTY(BlueprintReadWrite, Category = "MaterialNode")
	FString ParameterName;

	UPROPERTY(BlueprintReadWrite, Category = "MaterialNode")
	TArray<FString> InputNames;

	UPROPERTY(BlueprintReadWrite, Category = "MaterialNode")
	TArray<FString> OutputNames;
};







/**
 * One parameter a material instance overrides, with the value it would inherit from its parent beside it
 */
USTRUCT(BlueprintType)
struct FVibeUEMaterialParameterOverride
{
	GENERATED_BODY()

	/** Parameter name; a layered parameter adds its layer or blend: "Roughness [layer 1]" */
	UPROPERTY(BlueprintReadWrite, Category = "MaterialNode")
	FString Name;

	/** Scalar, Vector, DoubleVector, Texture, TextureCollection, Font, RuntimeVirtualTexture, SparseVolumeTexture,
	 *  StaticSwitch or StaticComponentMask */
	UPROPERTY(BlueprintReadWrite, Category = "MaterialNode")
	FString Type;

	/** The instance's value as text: "0.35", "0.2, 0.4, 1, 1" (R, G, B, A), an object path, "true", "RG" (mask channels) */
	UPROPERTY(BlueprintReadWrite, Category = "MaterialNode")
	FString Value;

	/** What the parent gives for the same parameter (its own value, override or default), same format */
	UPROPERTY(BlueprintReadWrite, Category = "MaterialNode")
	FString ParentValue;
};

/**
 * Whether a material or material instance compiled for this editor's shader platform, and whether meshes using it
 * draw the engine default material instead (for a surface material, the grey WorldGridMaterial checker)
 */
USTRUCT(BlueprintType)
struct FVibeUEMaterialCompileStatus
{
	GENERATED_BODY()

	/** Object path of the material or material instance asked about */
	UPROPERTY(BlueprintReadWrite, Category = "MaterialNode")
	FString Material;

	/** Object path of the base material at the root of the chain; empty when the chain is broken (NoParent) */
	UPROPERTY(BlueprintReadWrite, Category = "MaterialNode")
	FString BaseMaterial;

	/** Object path of the material or instance whose shader map this one draws with: the first instance up the chain
	 *  with its own static permutation (e.g. a static switch override), else the base material. Empty for NoParent */
	UPROPERTY(BlueprintReadWrite, Category = "MaterialNode")
	FString ShaderMapOwner;

	/** The shader platform checked: the editor's maximum (GMaxRHIShaderPlatform, e.g. PCD3D_SM6); a viewport
	 *  previewing another feature level draws with that level's platform instead */
	UPROPERTY(BlueprintReadWrite, Category = "MaterialNode")
	FString ShaderPlatform;

	/** Compiled: a complete shader map with no errors for the checked platform. Failed: compile errors, or no
	 *  shader map after compiling. NoParent: an instance anywhere up the chain has no parent, or the chain loops.
	 *  NoRenderer: this editor has no renderer (-nullrhi), so nothing is compiled. NoResource: no material resource
	 *  for this shader platform. Incomplete: the shader map is still incomplete after waiting. Only Compiled is a
	 *  pass */
	UPROPERTY(BlueprintReadWrite, Category = "MaterialNode")
	FString Status;

	/** True for Failed and NoParent: meshes using it draw the engine default material of its domain. False for
	 *  Compiled, and also for the states that cannot tell (NoRenderer, NoResource, Incomplete): there false means
	 *  unknown, not a pass */
	UPROPERTY(BlueprintReadWrite, Category = "MaterialNode")
	bool bFallsBackToDefaultMaterial = false;

	/** The compiler's error messages (Failed only) */
	UPROPERTY(BlueprintReadWrite, Category = "MaterialNode")
	TArray<FString> CompileErrors;

	/** Object path of the node each error belongs to, index-aligned with CompileErrors (empty for an error that has no
	 *  node). For an instance's own permutation these are nodes of the base material (or the function call node, for
	 *  an error inside a material function). Left empty when the engine's error and node lists differ in length:
	 *  errors from the shader compiler (e.g. Custom HLSL), rather than the graph translator, have no node */
	UPROPERTY(BlueprintReadWrite, Category = "MaterialNode")
	TArray<FString> ErrorExpressions;

	/** One line on what the status means */
	UPROPERTY(BlueprintReadWrite, Category = "MaterialNode")
	FString Note;
};

/**
 * The overrides of a material instance: only what it changes, not every inherited default
 */
USTRUCT(BlueprintType)
struct FVibeUEMaterialInstanceOverrides
{
	GENERATED_BODY()

	/** Object path of the material instance */
	UPROPERTY(BlueprintReadWrite, Category = "MaterialNode")
	FString Instance;

	/** Object path of its parent (material or material instance) */
	UPROPERTY(BlueprintReadWrite, Category = "MaterialNode")
	FString Parent;

	/** Object path of the base material at the root of the chain */
	UPROPERTY(BlueprintReadWrite, Category = "MaterialNode")
	FString BaseMaterial;

	/** Parameters this instance overrides itself (overrides made further up the chain are the parent's values) */
	UPROPERTY(BlueprintReadWrite, Category = "MaterialNode")
	TArray<FVibeUEMaterialParameterOverride> Overrides;
};

UCLASS()
class VIBEUE_API UMaterialNodeService : public UToolsetDefinition
{
	GENERATED_BODY()

public:


	// =================================================================
	// Discovery Actions
	// =================================================================

	/**
	 * The parameters a material instance overrides itself (scalar, vector, texture, font, virtual texture, static
	 * switch and static component mask), each with the parent's value beside it. Inherited defaults are left out, so
	 * the answer stays small (Epic's MaterialInstanceToolset.ListParameters lists every parameter name with no value
	 * and no override flag, and Get*Parameter is one call per parameter).
	 *
	 * @param MaterialInstancePath - Path of a MaterialInstanceConstant (or any material instance asset)
	 * @return Instance, parent, base material and the overrides. Raises a script error (Python exception, MCP tool
	 *         error) when the path is not a material instance.
	 *
	 * Example:
	 *   o = unreal.MaterialNodeService.material_instance_overrides("/Game/Foliage/MI_Oak_Leaves")
	 *   for p in o.overrides:
	 *       print(p.name, p.type, p.value, "parent:", p.parent_value)
	 */
	UFUNCTION(BlueprintCallable, meta = (AICallable), Category = "MaterialNode")
	static FVibeUEMaterialInstanceOverrides MaterialInstanceOverrides(const FString& MaterialInstancePath);



	// =================================================================
	// Specialized Creation Actions
	// =================================================================

	/**
	 * Create a MaterialFunctionCall expression referencing a material function asset.
	 * Maps to action="create_function_call"
	 *
	 * The function reference is loaded and set automatically, which creates the
	 * correct input/output pins matching the function's interface.
	 *
	 * @param MaterialPath Full path to the material
	 * @param FunctionPath Full path to the material function asset (e.g., "/Engine/Functions/Engine_MaterialFunctions03/Procedurals/NoiseFunctions")
	 * @param PosX X position in graph
	 * @param PosY Y position in graph
	 * @return Created expression info with function's inputs/outputs
	 *
	 * Example:
	 *   func = unreal.MaterialNodeService.create_function_call("/Game/M_Test", "/Game/MF_TerrainLayer", -500, 0)
	 */
	UFUNCTION(BlueprintCallable, meta = (AICallable), Category = "MaterialNode")
	static FMaterialExpressionInfo CreateFunctionCall(
		const FString& MaterialPath,
		const FString& FunctionPath,
		int32 PosX = 0,
		int32 PosY = 0);


	/**
	 * Create a CollectionParameter expression referencing a MaterialParameterCollection.
	 * Maps to action="create_collection_parameter"
	 *
	 * @param MaterialPath Full path to the material
	 * @param CollectionPath Full path to the MaterialParameterCollection asset
	 * @param ParameterName Name of the parameter within the collection to use
	 * @param PosX X position in graph
	 * @param PosY Y position in graph
	 * @return Created expression info
	 *
	 * Example:
	 *   node = unreal.MaterialNodeService.create_collection_parameter("/Game/M_Test", "/Game/MPC_Weather", "WindStrength", -500, 0)
	 */
	UFUNCTION(BlueprintCallable, meta = (AICallable), Category = "MaterialNode")
	static FMaterialExpressionInfo CreateCollectionParameter(
		const FString& MaterialPath,
		const FString& CollectionPath,
		const FString& ParameterName,
		int32 PosX = 0,
		int32 PosY = 0);

	// =================================================================
	// Information Actions
	// =================================================================

	/**
	 * Whether a material or material instance compiled for this editor's shader platform, and whether meshes using it
	 * draw the engine default material instead.
	 *
	 * It does not edit the asset, call Recompile or mark any package dirty. It does finish the compile work the
	 * engine has already started or scheduled for the material (as MaterialToolset.GetStatistics does): after a cold
	 * load or an edit that can mean translating the graph and compiling its shaders, and the call blocks the editor
	 * until that is done (seconds, or minutes for a large material with nothing cached). So a material that is still
	 * compiling is reported with its final result, never as compiled early.
	 *
	 * An instance is judged by the shader map it draws with, which the parent's Recompile does not check: an
	 * instance that turns on a static switch has its own permutation, and that permutation can fail to compile while
	 * the parent compiles cleanly. An instance with no parent anywhere up its chain draws the default material
	 * without any compile error.
	 *
	 * @param MaterialPath - Path of a Material or a material instance ("/Game/M_Rock" or "/Game/M_Rock.M_Rock")
	 * @return Status (only "Compiled" is a pass), bFallsBackToDefaultMaterial, the compile errors with their nodes,
	 *         and the shader map owner. Raises a script error (Python exception, MCP tool error) when the path is
	 *         not a material or material instance.
	 *
	 * Example:
	 *   s = unreal.MaterialNodeService.get_compile_status("/Game/Rocks/MI_Rock_Moss")
	 *   if s.status != "Compiled":
	 *       print(s.status, s.falls_back_to_default_material, list(s.compile_errors), s.note)
	 */
	UFUNCTION(BlueprintCallable, meta = (AICallable), Category = "MaterialNode")
	static FVibeUEMaterialCompileStatus GetCompileStatus(const FString& MaterialPath);




	// =================================================================
	// Connection Actions
	// =================================================================


	// =================================================================
	// Property Actions
	// =================================================================




	// =================================================================
	// Parameter Actions
	// =================================================================




	// =================================================================
	// Material Output Actions
	// =================================================================





	// =================================================================
	// Batch Operations
	// =================================================================





	// =================================================================
	// Export Actions
	// =================================================================




	// =================================================================
	// Material Function Actions
	// =================================================================










	/**
	 * The single source of truth for the material outputs this service understands, as ordered
	 * (friendly name -> EMaterialProperty) pairs. Both the writers (StringToMaterialProperty, behind
	 * connect_expression_to_output / disconnect_output) and the reader (GetOutputConnections) are
	 * driven from it, so a property can never be writable but invisible again (issue #611).
	 * Not a UFUNCTION (TPair does not marshal); public so a regression test can assert that parity.
	 */
	static const TArray<TPair<FString, EMaterialProperty>>& GetMaterialOutputProperties();

	/** Strict material-property mapper, driven by GetMaterialOutputProperties(). Accepts friendly
	 *  ("BaseColor") and enum ("MP_BaseColor") spellings, case-insensitive. Returns false and leaves
	 *  OutProperty untouched for unknown names — a bad name must never silently rewire another output.
	 *  Not a UFUNCTION (EMaterialProperty out-param); public so the parity test can assert against it. */
	static bool StringToMaterialProperty(const FString& PropertyName, EMaterialProperty& OutProperty);

private:
	// Helper methods
	static UMaterial* LoadMaterialAsset(const FString& MaterialPath);
	static UMaterialFunction* LoadMaterialFunctionAsset(const FString& FunctionPath);
	static UMaterialExpression* FindExpressionById(UMaterial* Material, const FString& ExpressionId);
	static UMaterialExpression* FindExpressionInFunctionById(UMaterialFunction* Function, const FString& ExpressionId);
	static FString GetExpressionId(UMaterialExpression* Expression);
	static FExpressionInput* FindInputByName(UMaterialExpression* Expression, const FString& InputName);
	static int32 FindOutputIndexByName(UMaterialExpression* Expression, const FString& OutputName);
	static TArray<FString> GetExpressionInputNames(UMaterialExpression* Expression);
	static TArray<FString> GetExpressionOutputNames(UMaterialExpression* Expression);
	static UClass* ResolveExpressionClass(const FString& ClassName);
	static FMaterialExpressionInfo BuildExpressionInfo(UMaterialExpression* Expression);
	static void RefreshMaterialGraph(UMaterial* Material);
	static FString FunctionInputTypeToString(int32 InputType);
	static int32 StringToFunctionInputType(const FString& TypeName);
};
