// Copyright Buckley Builds LLC 2026 All Rights Reserved.

#pragma once

#include "CoreMinimal.h"
#include "ToolsetRegistry/ToolsetDefinition.h"
#include "ULandscapeService.generated.h"

class ULandscapeLayerInfoObject;

USTRUCT(BlueprintType)
struct FLandscapeLayerInfoReplacementResult
{
	GENERATED_BODY()
	UPROPERTY(BlueprintReadOnly, Category = "Landscape")
	bool bSuccess = false;

	UPROPERTY(BlueprintReadOnly, Category = "Landscape")
	FString Message;
};

/**
 * Information about a landscape paint layer
 */
USTRUCT(BlueprintType)
struct FLandscapeLayerInfo_Custom
{
	GENERATED_BODY()

	UPROPERTY(BlueprintReadWrite, Category = "Landscape")
	FString LayerName;

	UPROPERTY(BlueprintReadWrite, Category = "Landscape")
	FString LayerInfoPath;

	UPROPERTY(BlueprintReadWrite, Category = "Landscape")
	bool bIsWeightBlended = true;
};

/**
 * Comprehensive landscape information
 */
USTRUCT(BlueprintType)
struct FLandscapeInfo_Custom
{
	GENERATED_BODY()

	UPROPERTY(BlueprintReadWrite, Category = "Landscape")
	FString ActorName;

	UPROPERTY(BlueprintReadWrite, Category = "Landscape")
	FString ActorLabel;

	UPROPERTY(BlueprintReadWrite, Category = "Landscape")
	FVector Location = FVector::ZeroVector;

	UPROPERTY(BlueprintReadWrite, Category = "Landscape")
	FRotator Rotation = FRotator::ZeroRotator;

	UPROPERTY(BlueprintReadWrite, Category = "Landscape")
	FVector Scale = FVector::OneVector;

	UPROPERTY(BlueprintReadWrite, Category = "Landscape")
	int32 ComponentSizeQuads = 0;

	UPROPERTY(BlueprintReadWrite, Category = "Landscape")
	int32 SubsectionSizeQuads = 0;

	UPROPERTY(BlueprintReadWrite, Category = "Landscape")
	int32 NumSubsections = 0;

	/** Components of the landscape that are loaded (under World Partition: all of them when UnloadedProxyCount is
	 *  0). For a streaming proxy's entry in ListLandscapes, its own components. */
	UPROPERTY(BlueprintReadWrite, Category = "Landscape")
	int32 NumComponents = 0;

	/** Vertices across the whole landscape, unloaded World Partition proxies included. While a proxy is unloaded
	 *  its whole grid cell counts, so a landscape whose edge cells are not full reads a little large until loaded. */
	UPROPERTY(BlueprintReadWrite, Category = "Landscape")
	int32 ResolutionX = 0;

	UPROPERTY(BlueprintReadWrite, Category = "Landscape")
	int32 ResolutionY = 0;

	/** World Partition streaming proxies of the landscape that are not loaded (0 outside World Partition, and for
	 *  a landscape in a level instance or sublevel). */
	UPROPERTY(BlueprintReadWrite, Category = "Landscape")
	int32 UnloadedProxyCount = 0;

	UPROPERTY(BlueprintReadWrite, Category = "Landscape")
	FString MaterialPath;

	UPROPERTY(BlueprintReadWrite, Category = "Landscape")
	TArray<FLandscapeLayerInfo_Custom> Layers;
};

/**
 * Result of landscape creation
 */
USTRUCT(BlueprintType)
struct FLandscapeCreateResult
{
	GENERATED_BODY()

	UPROPERTY(BlueprintReadWrite, Category = "Landscape")
	bool bSuccess = false;

	UPROPERTY(BlueprintReadWrite, Category = "Landscape")
	FString ActorLabel;

	UPROPERTY(BlueprintReadWrite, Category = "Landscape")
	FString ErrorMessage;
};

/**
 * Height sample at a world location
 */
USTRUCT(BlueprintType)
struct FLandscapeHeightSample
{
	GENERATED_BODY()

	UPROPERTY(BlueprintReadWrite, Category = "Landscape")
	float Height = 0.0f;

	UPROPERTY(BlueprintReadWrite, Category = "Landscape")
	FVector WorldLocation = FVector::ZeroVector;

	UPROPERTY(BlueprintReadWrite, Category = "Landscape")
	bool bValid = false;
};

/**
 * Layer weight at a world location
 */
USTRUCT(BlueprintType)
struct FLandscapeLayerWeightSample
{
	GENERATED_BODY()

	UPROPERTY(BlueprintReadWrite, Category = "Landscape")
	FString LayerName;

	UPROPERTY(BlueprintReadWrite, Category = "Landscape")
	float Weight = 0.0f;
};

/**
 * Result of applying noise to a landscape, including statistics about the operation.
 */
USTRUCT(BlueprintType)
struct FLandscapeNoiseResult
{
	GENERATED_BODY()

	/** Whether the noise was successfully applied */
	UPROPERTY(BlueprintReadWrite, Category = "Landscape")
	bool bSuccess = false;

	/** Minimum height delta applied in world units */
	UPROPERTY(BlueprintReadWrite, Category = "Landscape")
	float MinDeltaApplied = 0.0f;

	/** Maximum height delta applied in world units */
	UPROPERTY(BlueprintReadWrite, Category = "Landscape")
	float MaxDeltaApplied = 0.0f;

	/** Number of vertices that were modified */
	UPROPERTY(BlueprintReadWrite, Category = "Landscape")
	int32 VerticesModified = 0;

	/** Number of vertices that hit min/max height limit */
	UPROPERTY(BlueprintReadWrite, Category = "Landscape")
	int32 SaturatedVertices = 0;

	/** Error message if bSuccess is false */
	UPROPERTY(BlueprintReadWrite, Category = "Landscape")
	FString ErrorMessage;
};

// =========================================================================
// Spline Data Structs
// =========================================================================

/** Information about a single landscape spline control point */
USTRUCT(BlueprintType)
struct FLandscapeSplinePointInfo
{
	GENERATED_BODY()

	UPROPERTY(BlueprintReadWrite, Category = "Landscape")
	int32 PointIndex = 0;

	UPROPERTY(BlueprintReadWrite, Category = "Landscape")
	FVector Location = FVector::ZeroVector;

	UPROPERTY(BlueprintReadWrite, Category = "Landscape")
	FRotator Rotation = FRotator::ZeroRotator;

	UPROPERTY(BlueprintReadWrite, Category = "Landscape")
	float Width = 500.0f;

	UPROPERTY(BlueprintReadWrite, Category = "Landscape")
	float SideFalloff = 500.0f;

	UPROPERTY(BlueprintReadWrite, Category = "Landscape")
	float EndFalloff = 500.0f;

	UPROPERTY(BlueprintReadWrite, Category = "Landscape")
	FString LayerName;

	UPROPERTY(BlueprintReadWrite, Category = "Landscape")
	bool bRaiseTerrain = true;

	UPROPERTY(BlueprintReadWrite, Category = "Landscape")
	bool bLowerTerrain = true;

	/** Mesh placed at the control point (empty = none). Asset path string. */
	UPROPERTY(BlueprintReadWrite, Category = "Landscape")
	FString MeshPath;

	/** Scale of the control point mesh */
	UPROPERTY(BlueprintReadWrite, Category = "Landscape")
	FVector MeshScale = FVector(1.0f, 1.0f, 1.0f);

	/** Vertical offset of the spline segment mesh at this point */
	UPROPERTY(BlueprintReadWrite, Category = "Landscape")
	float SegmentMeshOffset = 0.0f;
};

/** Information about a single mesh entry used on a landscape spline segment */
USTRUCT(BlueprintType)
struct FLandscapeSplineMeshEntryInfo
{
	GENERATED_BODY()

	/** Asset path of the static mesh (e.g. "/Game/.../SM_River.SM_River") */
	UPROPERTY(BlueprintReadWrite, Category = "Landscape")
	FString MeshPath;

	/** Scale applied to the mesh (Z = forwards) */
	UPROPERTY(BlueprintReadWrite, Category = "Landscape")
	FVector Scale = FVector(1.0f, 1.0f, 1.0f);

	/** Whether the mesh scales to fit the spline width */
	UPROPERTY(BlueprintReadWrite, Category = "Landscape")
	bool bScaleToWidth = true;

	/** Material override asset paths (empty = use mesh defaults) */
	UPROPERTY(BlueprintReadWrite, Category = "Landscape")
	TArray<FString> MaterialOverridePaths;

	/** Center adjustment (XY tweak to center mesh on the spline) */
	UPROPERTY(BlueprintReadWrite, Category = "Landscape")
	FVector2D CenterAdjust = FVector2D::ZeroVector;

	/** Forward axis for the spline mesh orientation (0=X, 1=Y, 2=Z) */
	UPROPERTY(BlueprintReadWrite, Category = "Landscape")
	int32 ForwardAxis = 0;

	/** Up axis for the spline mesh orientation (0=X, 1=Y, 2=Z) */
	UPROPERTY(BlueprintReadWrite, Category = "Landscape")
	int32 UpAxis = 2;
};

/** Information about a single landscape spline segment */
USTRUCT(BlueprintType)
struct FLandscapeSplineSegmentInfo
{
	GENERATED_BODY()

	UPROPERTY(BlueprintReadWrite, Category = "Landscape")
	int32 SegmentIndex = 0;

	UPROPERTY(BlueprintReadWrite, Category = "Landscape")
	int32 StartPointIndex = 0;

	UPROPERTY(BlueprintReadWrite, Category = "Landscape")
	int32 EndPointIndex = 0;

	UPROPERTY(BlueprintReadWrite, Category = "Landscape")
	float StartTangentLength = 0.0f;

	UPROPERTY(BlueprintReadWrite, Category = "Landscape")
	float EndTangentLength = 0.0f;

	UPROPERTY(BlueprintReadWrite, Category = "Landscape")
	FString LayerName;

	UPROPERTY(BlueprintReadWrite, Category = "Landscape")
	bool bRaiseTerrain = true;

	UPROPERTY(BlueprintReadWrite, Category = "Landscape")
	bool bLowerTerrain = true;

	/** Meshes used along the spline segment (usually SM_River etc.) */
	UPROPERTY(BlueprintReadWrite, Category = "Landscape")
	TArray<FLandscapeSplineMeshEntryInfo> SplineMeshes;
};

/** Complete spline state on a landscape */
USTRUCT(BlueprintType)
struct FLandscapeSplineInfo
{
	GENERATED_BODY()

	UPROPERTY(BlueprintReadWrite, Category = "Landscape")
	bool bSuccess = false;

	UPROPERTY(BlueprintReadWrite, Category = "Landscape")
	int32 NumControlPoints = 0;

	UPROPERTY(BlueprintReadWrite, Category = "Landscape")
	int32 NumSegments = 0;

	UPROPERTY(BlueprintReadWrite, Category = "Landscape")
	TArray<FLandscapeSplinePointInfo> ControlPoints;

	UPROPERTY(BlueprintReadWrite, Category = "Landscape")
	TArray<FLandscapeSplineSegmentInfo> Segments;

	UPROPERTY(BlueprintReadWrite, Category = "Landscape")
	FString ErrorMessage;
};

/** Result of creating a spline control point */
USTRUCT(BlueprintType)
struct FSplineCreateResult
{
	GENERATED_BODY()

	UPROPERTY(BlueprintReadWrite, Category = "Landscape")
	bool bSuccess = false;

	UPROPERTY(BlueprintReadWrite, Category = "Landscape")
	int32 PointIndex = -1;

	UPROPERTY(BlueprintReadWrite, Category = "Landscape")
	FString ErrorMessage;
};

// =========================================================================
// Heightmap Import Data Structs
// =========================================================================

/** One landscape vertex whose height differs from a heightmap file */
USTRUCT(BlueprintType)
struct FHeightmapVertexDiff
{
	GENERATED_BODY()

	/** Landscape vertex index (as in get_height_in_region) */
	UPROPERTY(BlueprintReadWrite, Category = "Landscape")
	int32 X = 0;

	UPROPERTY(BlueprintReadWrite, Category = "Landscape")
	int32 Y = 0;

	/** 16-bit heights (0-65535, 32768 = landscape Z) in the landscape and in the file */
	UPROPERTY(BlueprintReadWrite, Category = "Landscape")
	int32 LandscapeValue = 0;

	UPROPERTY(BlueprintReadWrite, Category = "Landscape")
	int32 FileValue = 0;

	/** The same as world-space Z (cm) */
	UPROPERTY(BlueprintReadWrite, Category = "Landscape")
	float LandscapeHeight = 0.0f;

	UPROPERTY(BlueprintReadWrite, Category = "Landscape")
	float FileHeight = 0.0f;
};

/** Result of importing a heightmap */
USTRUCT(BlueprintType)
struct FHeightmapImportResult
{
	GENERATED_BODY()

	UPROPERTY(BlueprintReadWrite, Category = "Landscape")
	bool bSuccess = false;

	/** Resolution of the imported heightmap (e.g. "1081x1081") */
	UPROPERTY(BlueprintReadWrite, Category = "Landscape")
	FString Resolution;

	UPROPERTY(BlueprintReadWrite, Category = "Landscape")
	FString ErrorMessage;

	/** The rectangle written, in landscape vertex indices: "X1,Y1-X2,Y2" (inclusive). Empty when nothing was written. */
	UPROPERTY(BlueprintReadWrite, Category = "Landscape")
	FString Region;

	/** The edit layer the heights went into (or would have): the active editing layer, else the bottom layer. */
	UPROPERTY(BlueprintReadWrite, Category = "Landscape")
	FString EditLayer;

	/** True when ExpectedBaseline was given and the landscape differed from it, and nothing was written. */
	UPROPERTY(BlueprintReadWrite, Category = "Landscape")
	bool bRefused = false;

	/** With ExpectedBaseline: vertices inside the written rectangle whose height differs from the baseline (hand edits). */
	UPROPERTY(BlueprintReadWrite, Category = "Landscape")
	int32 NumHandEditedVertices = 0;

	/** Bounding box of those vertices (landscape vertex indices, inclusive); -1 when there are none. */
	UPROPERTY(BlueprintReadWrite, Category = "Landscape")
	int32 HandEditMinX = -1;

	UPROPERTY(BlueprintReadWrite, Category = "Landscape")
	int32 HandEditMinY = -1;

	UPROPERTY(BlueprintReadWrite, Category = "Landscape")
	int32 HandEditMaxX = -1;

	UPROPERTY(BlueprintReadWrite, Category = "Landscape")
	int32 HandEditMaxY = -1;

	/** The differing vertices, at most 1000 (see bHandEditsTruncated). */
	UPROPERTY(BlueprintReadWrite, Category = "Landscape")
	TArray<FHeightmapVertexDiff> HandEditedVertices;

	UPROPERTY(BlueprintReadWrite, Category = "Landscape")
	bool bHandEditsTruncated = false;

	/** With bKeepHandEdits: how many hand-edited vertices kept the landscape's height instead of the file's. */
	UPROPERTY(BlueprintReadWrite, Category = "Landscape")
	int32 NumHandEditsKept = 0;
};

/** Result of comparing a landscape's heights with a heightmap file (DiffHeightmap) */
USTRUCT(BlueprintType)
struct FHeightmapDiffResult
{
	GENERATED_BODY()

	UPROPERTY(BlueprintReadWrite, Category = "Landscape")
	bool bSuccess = false;

	UPROPERTY(BlueprintReadWrite, Category = "Landscape")
	FString ErrorMessage;

	/** Landscape (and file) resolution, e.g. "1009x1009" */
	UPROPERTY(BlueprintReadWrite, Category = "Landscape")
	FString Resolution;

	/** The edit layer compared: the one ImportHeightmap writes into (the active editing layer, else the bottom layer). */
	UPROPERTY(BlueprintReadWrite, Category = "Landscape")
	FString EditLayer;

	UPROPERTY(BlueprintReadWrite, Category = "Landscape")
	int32 NumVerticesCompared = 0;

	/** Vertices whose 16-bit height differs between the landscape and the file. 0 = identical. */
	UPROPERTY(BlueprintReadWrite, Category = "Landscape")
	int32 NumDifferent = 0;

	/** Bounding box of the differing vertices (landscape vertex indices, inclusive); -1 when there are none. */
	UPROPERTY(BlueprintReadWrite, Category = "Landscape")
	int32 MinX = -1;

	UPROPERTY(BlueprintReadWrite, Category = "Landscape")
	int32 MinY = -1;

	UPROPERTY(BlueprintReadWrite, Category = "Landscape")
	int32 MaxX = -1;

	UPROPERTY(BlueprintReadWrite, Category = "Landscape")
	int32 MaxY = -1;

	/** Largest |landscape - file| in world centimetres */
	UPROPERTY(BlueprintReadWrite, Category = "Landscape")
	float MaxAbsDeltaCm = 0.0f;

	/** The differing vertices in row order, at most MaxVertices (see bTruncated) */
	UPROPERTY(BlueprintReadWrite, Category = "Landscape")
	TArray<FHeightmapVertexDiff> Vertices;

	UPROPERTY(BlueprintReadWrite, Category = "Landscape")
	bool bTruncated = false;
};

/** What one landscape component draws with (GetRenderMaterials) */
USTRUCT(BlueprintType)
struct FLandscapeRenderComponentInfo
{
	GENERATED_BODY()

	UPROPERTY(BlueprintReadWrite, Category = "Landscape")
	FString ComponentName;

	/** The proxy (landscape or streaming proxy) actor label that owns the component */
	UPROPERTY(BlueprintReadWrite, Category = "Landscape")
	FString ProxyLabel;

	/** Section base in landscape vertex indices */
	UPROPERTY(BlueprintReadWrite, Category = "Landscape")
	int32 SectionBaseX = 0;

	UPROPERTY(BlueprintReadWrite, Category = "Landscape")
	int32 SectionBaseY = 0;

	/** The generated material instance LOD 0 draws with (MaterialInstances, protected in Python) */
	UPROPERTY(BlueprintReadWrite, Category = "Landscape")
	FString MaterialInstance;

	/** The UMaterial that instance chain ends in */
	UPROPERTY(BlueprintReadWrite, Category = "Landscape")
	FString BaseMaterial;

	/** The material the component is meant to draw (the landscape's material, or the component's override) */
	UPROPERTY(BlueprintReadWrite, Category = "Landscape")
	FString AssignedMaterial;

	/** The permutation (shared combination instance or material holding the shader map) this component uses */
	UPROPERTY(BlueprintReadWrite, Category = "Landscape")
	FString Permutation;

	/** Painted layers allocated on this component (final weightmaps), which choose the permutation */
	UPROPERTY(BlueprintReadWrite, Category = "Landscape")
	TArray<FString> PaintedLayers;

	/** Number of generated material instances (more than one with per-LOD materials) */
	UPROPERTY(BlueprintReadWrite, Category = "Landscape")
	int32 NumMaterialInstances = 0;

	/** True when the component draws the engine default material instead (see Note) */
	UPROPERTY(BlueprintReadWrite, Category = "Landscape")
	bool bFallsBackToDefaultMaterial = false;

	/** True when the instances were generated from another material than AssignedMaterial and were not rebuilt */
	UPROPERTY(BlueprintReadWrite, Category = "Landscape")
	bool bStaleInstances = false;

	UPROPERTY(BlueprintReadWrite, Category = "Landscape")
	FString Note;
};

/** One distinct material permutation a landscape renders with, and its shader statistics (GetRenderMaterials) */
USTRUCT(BlueprintType)
struct FLandscapeRenderPermutationInfo
{
	GENERATED_BODY()

	/** The object holding this permutation's shader map (a combination material instance, or the material itself) */
	UPROPERTY(BlueprintReadWrite, Category = "Landscape")
	FString Permutation;

	UPROPERTY(BlueprintReadWrite, Category = "Landscape")
	FString BaseMaterial;

	/** The painted layers of the components using it (the layer set that selects the permutation) */
	UPROPERTY(BlueprintReadWrite, Category = "Landscape")
	TArray<FString> PaintedLayers;

	/** Components drawing with this permutation; the counts of all permutations add up to NumComponents */
	UPROPERTY(BlueprintReadWrite, Category = "Landscape")
	int32 ComponentCount = 0;

	/** False when the shader map could not be had (no renderer, compile error); the counts are then 0 */
	UPROPERTY(BlueprintReadWrite, Category = "Landscape")
	bool bStatisticsAvailable = false;

	/** Instruction counts of the worst base pass pixel / vertex shader compiled for the landscape vertex factory */
	UPROPERTY(BlueprintReadWrite, Category = "Landscape")
	int32 NumPixelShaderInstructions = 0;

	UPROPERTY(BlueprintReadWrite, Category = "Landscape")
	int32 NumVertexShaderInstructions = 0;

	UPROPERTY(BlueprintReadWrite, Category = "Landscape")
	int32 NumPixelTextureSamples = 0;

	UPROPERTY(BlueprintReadWrite, Category = "Landscape")
	int32 NumVertexTextureSamples = 0;

	UPROPERTY(BlueprintReadWrite, Category = "Landscape")
	int32 NumVirtualTextureSamples = 0;

	UPROPERTY(BlueprintReadWrite, Category = "Landscape")
	int32 NumSamplers = 0;

	/** Shader compile errors; non-empty means the components using it draw the default material */
	UPROPERTY(BlueprintReadWrite, Category = "Landscape")
	TArray<FString> CompileErrors;

	UPROPERTY(BlueprintReadWrite, Category = "Landscape")
	bool bFallsBackToDefaultMaterial = false;

	UPROPERTY(BlueprintReadWrite, Category = "Landscape")
	FString Note;
};

/** What a landscape actually renders (GetRenderMaterials) */
USTRUCT(BlueprintType)
struct FLandscapeRenderMaterialsResult
{
	GENERATED_BODY()

	UPROPERTY(BlueprintReadWrite, Category = "Landscape")
	bool bSuccess = false;

	UPROPERTY(BlueprintReadWrite, Category = "Landscape")
	FString ErrorMessage;

	/** The landscape actor's LandscapeMaterial ("" when none is set) */
	UPROPERTY(BlueprintReadWrite, Category = "Landscape")
	FString LandscapeMaterial;

	/** The shader platform the statistics are for */
	UPROPERTY(BlueprintReadWrite, Category = "Landscape")
	FString ShaderPlatform;

	UPROPERTY(BlueprintReadWrite, Category = "Landscape")
	int32 NumComponents = 0;

	UPROPERTY(BlueprintReadWrite, Category = "Landscape")
	int32 NumComponentsFallingBack = 0;

	UPROPERTY(BlueprintReadWrite, Category = "Landscape")
	int32 NumComponentsStale = 0;

	UPROPERTY(BlueprintReadWrite, Category = "Landscape")
	TArray<FLandscapeRenderPermutationInfo> Permutations;

	/** Per component; empty when bIncludeComponents is false */
	UPROPERTY(BlueprintReadWrite, Category = "Landscape")
	TArray<FLandscapeRenderComponentInfo> Components;

	/** One line per problem found (fallbacks, stale instances, compile errors), empty when it renders as assigned */
	UPROPERTY(BlueprintReadWrite, Category = "Landscape")
	TArray<FString> Notes;
};

/** Dimensions of a heightmap file */
USTRUCT(BlueprintType)
struct FHeightmapDimensions
{
	GENERATED_BODY()

	UPROPERTY(BlueprintReadWrite, Category = "Landscape")
	bool bSuccess = false;

	UPROPERTY(BlueprintReadWrite, Category = "Landscape")
	int32 Width = 0;

	UPROPERTY(BlueprintReadWrite, Category = "Landscape")
	int32 Height = 0;

	UPROPERTY(BlueprintReadWrite, Category = "Landscape")
	int32 BitDepth = 0;

	UPROPERTY(BlueprintReadWrite, Category = "Landscape")
	FString ErrorMessage;
};

/** Result of resizing a heightmap file */
USTRUCT(BlueprintType)
struct FHeightmapResizeResult
{
	GENERATED_BODY()

	UPROPERTY(BlueprintReadWrite, Category = "Landscape")
	bool bSuccess = false;

	/** Original dimensions (e.g. "1081x1081") */
	UPROPERTY(BlueprintReadWrite, Category = "Landscape")
	FString OriginalDimensions;

	/** New dimensions after resize (e.g. "505x505") */
	UPROPERTY(BlueprintReadWrite, Category = "Landscape")
	FString NewDimensions;

	/** Path to the resized heightmap file */
	UPROPERTY(BlueprintReadWrite, Category = "Landscape")
	FString OutputFile;

	UPROPERTY(BlueprintReadWrite, Category = "Landscape")
	FString ErrorMessage;
};

/** Result of calculating landscape resolution */
USTRUCT(BlueprintType)
struct FLandscapeResolutionInfo
{
	GENERATED_BODY()

	UPROPERTY(BlueprintReadWrite, Category = "Landscape")
	int32 ResolutionX = 0;

	UPROPERTY(BlueprintReadWrite, Category = "Landscape")
	int32 ResolutionY = 0;

	UPROPERTY(BlueprintReadWrite, Category = "Landscape")
	int32 TotalVertices = 0;

	UPROPERTY(BlueprintReadWrite, Category = "Landscape")
	int32 TotalComponents = 0;

	/** Recommended landscape config string for display */
	UPROPERTY(BlueprintReadWrite, Category = "Landscape")
	FString Description;
};

// =========================================================================
// Weight Map Data Structs
// =========================================================================

/** Result of exporting a weight map */
USTRUCT(BlueprintType)
struct FWeightMapExportResult
{
	GENERATED_BODY()

	UPROPERTY(BlueprintReadWrite, Category = "Landscape")
	bool bSuccess = false;

	UPROPERTY(BlueprintReadWrite, Category = "Landscape")
	FString FilePath;

	UPROPERTY(BlueprintReadWrite, Category = "Landscape")
	int32 Width = 0;

	UPROPERTY(BlueprintReadWrite, Category = "Landscape")
	int32 Height = 0;

	UPROPERTY(BlueprintReadWrite, Category = "Landscape")
	FString ErrorMessage;
};

/** Result of importing a weight map */
USTRUCT(BlueprintType)
struct FWeightMapImportResult
{
	GENERATED_BODY()

	UPROPERTY(BlueprintReadWrite, Category = "Landscape")
	bool bSuccess = false;

	UPROPERTY(BlueprintReadWrite, Category = "Landscape")
	int32 VerticesModified = 0;

	UPROPERTY(BlueprintReadWrite, Category = "Landscape")
	FString ErrorMessage;
};

// =========================================================================
// Mesh Projection Data Structs
// =========================================================================

/** Result of projecting a static mesh actor's surface onto a landscape */
USTRUCT(BlueprintType)
struct FMeshProjectionResult
{
	GENERATED_BODY()

	UPROPERTY(BlueprintReadWrite, Category = "Landscape")
	bool bSuccess = false;

	/** Number of landscape vertices modified */
	UPROPERTY(BlueprintReadWrite, Category = "Landscape")
	int32 VerticesModified = 0;

	/** Bounding box min of the affected region (world space) */
	UPROPERTY(BlueprintReadWrite, Category = "Landscape")
	FVector BoundsMin = FVector::ZeroVector;

	/** Bounding box max of the affected region (world space) */
	UPROPERTY(BlueprintReadWrite, Category = "Landscape")
	FVector BoundsMax = FVector::ZeroVector;

	UPROPERTY(BlueprintReadWrite, Category = "Landscape")
	FString ErrorMessage;
};

// =========================================================================
// Terrain Analysis Data Structs
// =========================================================================

/** Comprehensive terrain statistics for a region */
USTRUCT(BlueprintType)
struct FTerrainAnalysis
{
	GENERATED_BODY()

	UPROPERTY(BlueprintReadWrite, Category = "Landscape")
	bool bSuccess = false;

	/** Minimum height in the region (world Z) */
	UPROPERTY(BlueprintReadWrite, Category = "Landscape")
	float MinHeight = 0.0f;

	/** Maximum height in the region (world Z) */
	UPROPERTY(BlueprintReadWrite, Category = "Landscape")
	float MaxHeight = 0.0f;

	/** Average height in the region (world Z) */
	UPROPERTY(BlueprintReadWrite, Category = "Landscape")
	float AverageHeight = 0.0f;

	/** Average slope in degrees */
	UPROPERTY(BlueprintReadWrite, Category = "Landscape")
	float AverageSlopeDegrees = 0.0f;

	/** Maximum slope in degrees */
	UPROPERTY(BlueprintReadWrite, Category = "Landscape")
	float MaxSlopeDegrees = 0.0f;

	/** Height standard deviation (roughness indicator) */
	UPROPERTY(BlueprintReadWrite, Category = "Landscape")
	float Roughness = 0.0f;

	/** Number of vertices analyzed */
	UPROPERTY(BlueprintReadWrite, Category = "Landscape")
	int32 VerticesAnalyzed = 0;

	UPROPERTY(BlueprintReadWrite, Category = "Landscape")
	FString ErrorMessage;
};

// =========================================================================
// Batch Line Trace Data Structs
// =========================================================================

/** Result of a single line trace */
USTRUCT(BlueprintType)
struct FLineTraceHit
{
	GENERATED_BODY()

	/** Whether the trace hit anything */
	UPROPERTY(BlueprintReadWrite, Category = "Landscape")
	bool bHit = false;

	/** World-space hit location */
	UPROPERTY(BlueprintReadWrite, Category = "Landscape")
	FVector HitLocation = FVector::ZeroVector;

	/** World-space surface normal at hit */
	UPROPERTY(BlueprintReadWrite, Category = "Landscape")
	FVector HitNormal = FVector::ZeroVector;

	/** Distance from trace start to hit */
	UPROPERTY(BlueprintReadWrite, Category = "Landscape")
	float Distance = 0.0f;

	/** Name of the hit actor (empty if no hit) */
	UPROPERTY(BlueprintReadWrite, Category = "Landscape")
	FString ActorName;
};

/**
 * Landscape service exposed directly to Python.
 *
 * Provides 68 landscape management actions:
 *
 * Discovery:
 * - list_landscapes: List all landscapes in the level
 * - get_landscape_info: Get detailed landscape information
 *
 * Lifecycle:
 * - create_landscape: Create a new landscape with configurable dimensions
 * - delete_landscape: Remove a landscape from the level
 * - resize_landscape: Resize an existing landscape to new dimensions
 *
 * Heightmap:
 * - import_heightmap: Import heightmap from PNG (preferred) or RAW file
 * - export_heightmap: Export heightmap to PNG (default) or RAW file
 * - get_height_at_location: Sample height at world position
 * - get_height_in_region: Read heights in a rectangular region (bulk read)
 * - set_height_in_region: Set heights in a rectangular region
 *
 * Sculpting:
 * - sculpt_at_location: Raise/lower terrain with brush (world-space height delta)
 * - flatten_at_location: Flatten terrain to target height
 * - smooth_at_location: Smooth terrain with brush
 * - raise_lower_region: Raise/lower a rectangular world-space region
 * - apply_noise: Apply procedural noise for natural terrain
 *
 * Layers:
 * - list_layers: List paint layers on landscape
 * - add_layer: Add a paint layer
 * - remove_layer: Remove a paint layer
 * - get_layer_weights_at_location: Get layer weights at position
 * - paint_layer_at_location: Paint a layer with brush
 *
 * Region Painting:
 * - paint_layer_in_region: Paint layer weights in a rectangular region (vertex coords)
 * - paint_layer_in_world_rect: Paint layer weights in a world-space rectangle
 *
 * Weight Maps:
 * - export_weight_map: Export layer weight map to file
 * - import_weight_map: Import layer weight map from file
 * - get_weights_in_region: Read weight values in a rectangular region
 * - set_weights_in_region: Set weight values in a rectangular region
 *
 * Holes:
 * - set_hole_at_location: Create/remove a hole at a world position
 * - set_hole_in_region: Create/remove holes in a rectangular region
 * - get_hole_at_location: Check if there is a hole at a world position
 *
 * Properties:
 * - get_landscape_property: Get a property value
 *   (set a property / the material: EditorToolset.ObjectToolset.SetProperties;
 *    set_landscape_material is Python-only, kept for resize_landscape)
 *
 * Visibility & Collision:
 * - set_landscape_collision: Enable/disable collision
 *   (show/hide: EditorToolset.LevelToolset.SetActorHidden)
 *
 * Existence:
 * - landscape_exists: Check if landscape exists
 * - layer_exists: Check if layer exists on landscape
 *
 * Splines:
 * - create_spline_point: Create a control point (param: world_location, NOT location)
 * - connect_spline_points: Connect two control points with a segment
 * - create_spline_from_points: Create a complete spline from an array of points
 * - get_spline_info: Get all spline control points and segments
 * - modify_spline_point: Modify a control point (param: world_location, NOT location)
 * - delete_spline_point: Delete a control point
 * - delete_all_splines: Remove all splines from a landscape
 * - rebuild_splines: Rebuild target spline meshes/collision and request spline-layer refresh
 * - split_spline_segment: Split a segment at an interior curve fraction
 * - apply_splines_to_landscape: Apply spline deformation to the terrain
 * - set_spline_segment_meshes: Assign meshes to a spline segment
 * - set_spline_point_mesh: Assign a mesh to a control point
 *
 * Mesh Projection (v3):
 * - project_mesh_to_landscape: Conform landscape to a mesh actor's surface
 * - project_multiple_meshes_to_landscape: Batch project multiple mesh actors
 * - sample_mesh_heights: Sample world-Z hits from a mesh actor's surface
 *
 * Terrain Analysis (v3):
 * - analyze_terrain: Get height range, slope, and roughness stats for a region
 * - get_slope_at_location: Get slope in degrees at a world position
 * - get_normal_at_location: Get surface normal vector at a world position
 * - get_slope_map: Get per-vertex slope values for a region
 * - find_flat_areas: Find world locations where slope is below a threshold
 *
 * Batch Geometry (v3):
 * - batch_line_trace: Multiple arbitrary line traces in one call
 * - batch_line_trace_grid: Downward grid of line traces over a world-space region
 *
 * Semantic Terrain Features (v3):
 * - create_mountain: Raise terrain with smooth radial falloff
 * - create_valley: Lower terrain with smooth radial falloff
 * - create_ridge: Raise terrain along a line with perpendicular falloff
 * - create_plateau: Create a flat-topped elevated area with smooth edges
 * - apply_erosion: Particle-based hydraulic erosion simulation
 * - create_crater: Bowl-shaped depression with optional rim
 * - create_terraces: Stepped horizontal terraces
 * - blend_terrain_features: Smooth and blend heights in a region
 *
 * Python Usage:
 *   import unreal
 *
 *   # Create a landscape
 *   result = unreal.LandscapeService.create_landscape(
 *       unreal.Vector(0, 0, 0), unreal.Rotator(0, 0, 0), unreal.Vector(100, 100, 100))
 *
 *   # List landscapes
 *   landscapes = unreal.LandscapeService.list_landscapes()
 *
 *   # Get height at location
 *   sample = unreal.LandscapeService.get_height_at_location("Landscape", 500.0, 500.0)
 *
 *   # Sculpt a mountain (raise by 5000 world units)
 *   unreal.LandscapeService.sculpt_at_location("Landscape", 0.0, 0.0, 5000.0, 5000.0, "Smooth")
 *
 *   # Create a spline point (use world_location=, NOT location=)
 *   svc = unreal.LandscapeService
 *   r = svc.create_spline_point("MyLandscape", world_location=unreal.Vector(0, 0, 500))
 *
 *   # Apply procedural noise for natural terrain
 *   unreal.LandscapeService.apply_noise("Landscape", 0.0, 0.0, 10000.0, 500.0, 0.005, 42)
 */

/**
 * Per-proxy record of what the last landscape height write did to one proxy package.
 * See FLandscapeWriteReport / get_last_landscape_write().
 */
USTRUCT(BlueprintType)
struct FLandscapeProxyWriteInfo
{
	GENERATED_BODY()

	/** Long package name of the proxy (or parent landscape) actor package. */
	UPROPERTY(BlueprintReadWrite, Category = "VibeUE|Landscape")
	FString PackageName;

	/** Absolute .uasset path on disk this package name resolves to (may not exist yet). */
	UPROPERTY(BlueprintReadWrite, Category = "VibeUE|Landscape")
	FString FilePath;

	/** UPackage::IsDirty() just before the edit-layer resolve. */
	UPROPERTY(BlueprintReadWrite, Category = "VibeUE|Landscape")
	bool bDirtyBefore = false;

	/** UPackage::IsDirty() just after the edit-layer resolve (the "dirty list" the editor shows). */
	UPROPERTY(BlueprintReadWrite, Category = "VibeUE|Landscape")
	bool bDirtyAfter = false;

	/**
	 * True if the .uasset file's on-disk timestamp changed across the write (or the file
	 * appeared where none existed) — i.e. the engine wrote it to disk during the call even
	 * though bDirtyAfter may be false. This is the honest signal; the dirty flag is not.
	 */
	UPROPERTY(BlueprintReadWrite, Category = "VibeUE|Landscape")
	bool bWrittenToDisk = false;

	/** Size of the on-disk file after the write (bytes), or -1 if it does not exist. */
	UPROPERTY(BlueprintReadWrite, Category = "VibeUE|Landscape")
	int64 FileSizeBytes = -1;
};

/**
 * Honest audit of the last landscape height write (get_last_landscape_write()).
 *
 * Populated by every height writer (flatten/sculpt/smooth/set_height_in_region/import/etc.)
 * via UpdateLandscapeAfterHeightEdit. Because a World Partition landscape uses
 * ELandscapeDirtyingMode (LandscapeSettings, default InLandscapeModeAndUserTriggeredChanges),
 * an edit made outside Landscape mode — which is every VibeUE/Python edit — is NOT marked
 * dirty; it is tracked in the engine's ULandscapeInfo modified-package list instead. So the
 * editor's dirty list can be EMPTY while the proxy packages were still written to disk during
 * the resolve. NumWrittenToDisk / bWrittenToDisk (an mtime comparison) is the reliable signal;
 * git status remains the ground-truth audit.
 *
 * Python: rep = unreal.LandscapeService.get_last_landscape_write()
 */
USTRUCT(BlueprintType)
struct FLandscapeWriteReport
{
	GENERATED_BODY()

	/** True once at least one landscape write has run this session. */
	UPROPERTY(BlueprintReadWrite, Category = "VibeUE|Landscape")
	bool bSuccess = false;

	/** Reason the report is empty/invalid (e.g. no write yet). */
	UPROPERTY(BlueprintReadWrite, Category = "VibeUE|Landscape")
	FString ErrorMessage;

	/** Actor label of the landscape the last write touched. */
	UPROPERTY(BlueprintReadWrite, Category = "VibeUE|Landscape")
	FString LandscapeLabel;

	/** Number of proxy packages whose components the write touched (the fan-out set). */
	UPROPERTY(BlueprintReadWrite, Category = "VibeUE|Landscape")
	int32 NumProxiesDirtied = 0;

	/** Number of those packages whose file was written to disk during the call (mtime changed). */
	UPROPERTY(BlueprintReadWrite, Category = "VibeUE|Landscape")
	int32 NumWrittenToDisk = 0;

	/** True if any package was written to disk during the call. */
	UPROPERTY(BlueprintReadWrite, Category = "VibeUE|Landscape")
	bool bAnyWrittenToDisk = false;

	/** Human-readable one-line summary (the same text logged by the writer). */
	UPROPERTY(BlueprintReadWrite, Category = "VibeUE|Landscape")
	FString Summary;

	/** Per-proxy detail. */
	UPROPERTY(BlueprintReadWrite, Category = "VibeUE|Landscape")
	TArray<FLandscapeProxyWriteInfo> Proxies;
};

/** Result of ULandscapeService::SetNaniteLandscape. */
USTRUCT(BlueprintType)
struct FLandscapeNaniteResult
{
	GENERATED_BODY()

	UPROPERTY(BlueprintReadWrite, Category = "VibeUE|Landscape")
	bool bSuccess = false;

	UPROPERTY(BlueprintReadWrite, Category = "VibeUE|Landscape")
	FString ErrorMessage;

	/** Whether the landscape is a Nanite landscape after the call. */
	UPROPERTY(BlueprintReadWrite, Category = "VibeUE|Landscape")
	bool bNaniteEnabled = false;

	/** Proxies (the landscape and its streaming proxies) whose Nanite mesh is up to date. */
	UPROPERTY(BlueprintReadWrite, Category = "VibeUE|Landscape")
	int32 UpToDateProxies = 0;

	UPROPERTY(BlueprintReadWrite, Category = "VibeUE|Landscape")
	int32 TotalProxies = 0;

	UPROPERTY(BlueprintReadWrite, Category = "VibeUE|Landscape")
	int32 NumNaniteComponents = 0;

	/** Triangles of the built Nanite meshes. */
	UPROPERTY(BlueprintReadWrite, Category = "VibeUE|Landscape")
	int64 NumNaniteTriangles = 0;

	UPROPERTY(BlueprintReadWrite, Category = "VibeUE|Landscape")
	double BuildSeconds = 0.0;
};

/**
 * Result of save_landscape(): the packages an explicit landscape save wrote to disk.
 */
USTRUCT(BlueprintType)
struct FLandscapeSaveResult
{
	GENERATED_BODY()

	UPROPERTY(BlueprintReadWrite, Category = "VibeUE|Landscape")
	bool bSuccess = false;

	UPROPERTY(BlueprintReadWrite, Category = "VibeUE|Landscape")
	FString ErrorMessage;

	UPROPERTY(BlueprintReadWrite, Category = "VibeUE|Landscape")
	FString LandscapeLabel;

	/** Number of packages passed to the save (parent + every proxy sharing the GUID). */
	UPROPERTY(BlueprintReadWrite, Category = "VibeUE|Landscape")
	int32 NumRequested = 0;

	/** Long package names that were saved. */
	UPROPERTY(BlueprintReadWrite, Category = "VibeUE|Landscape")
	TArray<FString> SavedPackages;
};

UCLASS(BlueprintType)
class VIBEUE_API ULandscapeService : public UToolsetDefinition
{
	GENERATED_BODY()

public:
	// =================================================================
	// Discovery Operations
	// =================================================================

	/**
	 * List all landscape actors in the current level.
	 * Maps to action="list_landscapes"
	 *
	 * @return Array of landscape information
	 */
	UFUNCTION(BlueprintCallable, meta = (AICallable), Category ="VibeUE|Landscape")
	static TArray<FLandscapeInfo_Custom> ListLandscapes();

	/**
	 * Get detailed information about a landscape.
	 * Maps to action="get_landscape_info"
	 *
	 * @param LandscapeNameOrLabel - Name or label of the landscape actor
	 * @return Structure containing landscape details. Raises a script error (a Python exception, an MCP tool error) when it cannot be read
	 */
	UFUNCTION(BlueprintCallable, meta = (AICallable), Category ="VibeUE|Landscape")
	static FLandscapeInfo_Custom GetLandscapeInfo(const FString& LandscapeNameOrLabel);

	/** C++ form of GetLandscapeInfo: false on failure, the result through the reference. Not reflected: an output reference
	 *  would become a required input of the MCP tool and its value would be dropped (#687). */
	static bool GetLandscapeInfo(const FString& LandscapeNameOrLabel, FLandscapeInfo_Custom& OutInfo);

	// =================================================================
	// Lifecycle Operations
	// =================================================================

	/**
	 * Create a new landscape with specified dimensions.
	 * Maps to action="create_landscape"
	 *
	 * @param Location - World location for the landscape
	 * @param Rotation - World rotation
	 * @param Scale - Scale (default 100,100,100 = 1m per unit)
	 * @param SectionsPerComponent - Sections per component (1 or 2)
	 * @param QuadsPerSection - Quads per section (7, 15, 31, 63, 127, or 255)
	 * @param ComponentCountX - Number of components in X direction
	 * @param ComponentCountY - Number of components in Y direction
	 * @param LandscapeLabel - Optional display label
	 * @param WorldPartitionGridSize - 0 (default) keeps the single monolithic
	 *        ALandscape. In a World Partition level, pass a grid size in components
	 *        (e.g. 2) to split the landscape into ALandscapeStreamingProxy actors —
	 *        the same as the editor's New Landscape tool in a WP world. Fails with
	 *        an error if the current level is not World Partition. Heightmap import
	 *        and all edit operations work across the proxies transparently.
	 *        0 is this service's value for one actor, not an engine grid size; a split
	 *        takes the editor's 1 to 16 components per proxy per axis (up to 256 per
	 *        proxy). Fails, creating nothing, below 0 or above 16.
	 * @return Create result with actor label
	 */
	UFUNCTION(BlueprintCallable, meta = (AICallable), Category ="VibeUE|Landscape")
	static FLandscapeCreateResult CreateLandscape(
		FVector Location,
		FRotator Rotation,
		FVector Scale,
		int32 SectionsPerComponent = 1,
		int32 QuadsPerSection = 63,
		int32 ComponentCountX = 8,
		int32 ComponentCountY = 8,
		const FString& LandscapeLabel = TEXT(""),
		int32 WorldPartitionGridSize = 0);

	/**
	 * Delete a landscape from the level.
	 * Maps to action="delete_landscape"
	 *
	 * On a World Partition landscape the terrain is split across ALandscapeStreamingProxy actors
	 * that share the parent's landscape GUID. With bIncludeProxies=true (default) those proxies are
	 * unregistered from the ULandscapeInfo and destroyed FIRST, then the ALandscape parent — the
	 * order the editor uses. Do NOT destroy proxies yourself with destroy_actor: destroying a proxy
	 * while the LandscapeInfo still references it crashes the editor (access violation in the
	 * Landscape module). Pass bIncludeProxies=false to remove only the parent actor.
	 *
	 * @param LandscapeNameOrLabel - Name or label of the landscape to delete
	 * @param bIncludeProxies - Also destroy every LandscapeStreamingProxy sharing this landscape's
	 *                          GUID (safely, through ULandscapeInfo). Default true.
	 * @return True if the landscape (and, when requested, all its proxies) were destroyed
	 */
	UFUNCTION(BlueprintCallable, meta = (AICallable), Category ="VibeUE|Landscape")
	static bool DeleteLandscape(const FString& LandscapeNameOrLabel, bool bIncludeProxies = true);

	// =================================================================
	// Save / Write Audit (issue B8)
	// =================================================================

	/**
	 * Return the honest audit of the LAST landscape height write of this session.
	 * Maps to action="get_last_landscape_write"
	 *
	 * Every height writer (flatten/sculpt/smooth/raise_lower/set_height_in_region/apply_noise/
	 * import_heightmap/...) records, for each proxy package it touched, whether that package is
	 * dirty and whether its .uasset file was actually written to disk during the call (an mtime
	 * comparison). On a World Partition landscape the engine's dirtying mode (see LandscapeSettings)
	 * does NOT mark Python edits dirty, so the editor's dirty list can be empty while the proxy
	 * files were still written — use bWrittenToDisk / NumWrittenToDisk, and git status, not the
	 * dirty flag, to audit what changed.
	 *
	 * @return The last write report; bSuccess is false with an ErrorMessage if nothing has run yet.
	 */
	UFUNCTION(BlueprintCallable, meta = (AICallable), Category ="VibeUE|Landscape")
	static FLandscapeWriteReport GetLastLandscapeWrite();

	/**
	 * Explicitly save a landscape and every proxy that shares its GUID to disk.
	 * Maps to action="save_landscape"
	 *
	 * import_heightmap dirties proxies but does NOT save them; brush/region ops may write proxies
	 * to disk during the resolve without ever marking them dirty. This is the deterministic way to
	 * flush a landscape to disk: it collects the parent ALandscape package plus every
	 * ALandscapeStreamingProxy sharing the landscape GUID and saves them all through
	 * UEditorLoadingAndSavingUtils::SavePackages(..., bOnlyDirty=false), so it saves regardless of
	 * the (unreliable) dirty flag.
	 *
	 * @param LandscapeNameOrLabel - Name or label of the landscape (parent or any proxy).
	 * @return FLandscapeSaveResult listing the package names that were saved.
	 */
	UFUNCTION(BlueprintCallable, meta = (AICallable), Category ="VibeUE|Landscape")
	static FLandscapeSaveResult SaveLandscape(const FString& LandscapeNameOrLabel);

	// =================================================================
	// Heightmap Operations
	// =================================================================

	/**
	 * Import a heightmap from a 16-bit PNG (preferred) or RAW file.
	 * Maps to action="import_heightmap"
	 *
	 * If the target landscape does not exist, this function will auto-create one
	 * at world origin with scale (100,100,100), using a valid component/quads/
	 * sections configuration that exactly matches the heightmap resolution.
	 *
	 * Resolution must still match exactly. This function does NOT resample; use
	 * ResizeHeightmap first when needed.
	 *
	 * Guard against losing hand sculpting: pass ExpectedBaseline = the file of the last import (or the
	 * export you started from). The landscape's heights are compared with it first; if any vertex differs
	 * (someone sculpted since), nothing is written and the result has bRefused, NumHandEditedVertices,
	 * the bounding box and the vertices. bKeepHandEdits = true imports anyway but keeps the landscape's
	 * height at exactly those vertices (a merge). The compare reads the edit layer the import writes into
	 * and never dirties the map. With no ExpectedBaseline the import behaves as it always did.
	 * For a landscape in the persistent level of a World Partition world, every streaming proxy must be loaded;
	 * otherwise it writes nothing and names how many are not.
	 *
	 * @param LandscapeNameOrLabel - Name or label of the landscape
	 * @param FilePath - Absolute path to the heightmap file
	 * @param ExpectedBaseline - Optional absolute path of a full-size heightmap the landscape should still match
	 * @param bKeepHandEdits - With ExpectedBaseline: keep differing vertices instead of refusing
	 * @return Result with success status, resolution, and error message if failed
	 */
	UFUNCTION(BlueprintCallable, meta = (AICallable), Category ="VibeUE|Landscape")
	static FHeightmapImportResult ImportHeightmap(
		const FString& LandscapeNameOrLabel,
		const FString& FilePath,
		const FString& ExpectedBaseline = TEXT(""),
		bool bKeepHandEdits = false);

	/**
	 * Import a heightmap file into a rectangle of an existing landscape; nothing outside it changes.
	 * Maps to action="import_heightmap_region"
	 *
	 * The file (16-bit PNG, or a RAW whose size is unambiguous) holds the rectangle's heights: its
	 * width x height in vertices is written with its first pixel at landscape vertex (StartX, StartY),
	 * the indices get_height_in_region uses. The rectangle must lie inside the landscape and, in World
	 * Partition (persistent level), every proxy it touches must be loaded (otherwise nothing is written); with
	 * an ExpectedBaseline, which is a whole-landscape file, every proxy of the landscape must be loaded.
	 * ExpectedBaseline / bKeepHandEdits work as in ImportHeightmap (the baseline is a FULL-size file;
	 * only the vertices inside the rectangle are compared, since nothing else is written).
	 *
	 * @param LandscapeNameOrLabel - Name or label of the landscape
	 * @param FilePath - Absolute path to the region's heightmap file
	 * @param StartX - Landscape vertex X of the file's first column
	 * @param StartY - Landscape vertex Y of the file's first row
	 * @param ExpectedBaseline - Optional absolute path of a full-size heightmap the landscape should still match
	 * @param bKeepHandEdits - With ExpectedBaseline: keep differing vertices instead of refusing
	 * @return Result; Region names the rectangle written
	 */
	UFUNCTION(BlueprintCallable, meta = (AICallable), Category ="VibeUE|Landscape")
	static FHeightmapImportResult ImportHeightmapRegion(
		const FString& LandscapeNameOrLabel,
		const FString& FilePath,
		int32 StartX,
		int32 StartY,
		const FString& ExpectedBaseline = TEXT(""),
		bool bKeepHandEdits = false);

	/**
	 * Compare a landscape's heights with a full-size heightmap file, vertex by vertex, without changing anything.
	 * Maps to action="diff_heightmap"
	 *
	 * Reads the edit layer ImportHeightmap writes into (the active editing layer, else the bottom layer) and
	 * reports every vertex whose 16-bit height differs from the file: count, bounding box, largest difference
	 * and the vertices themselves. Use it to see hand sculpting before an import. Read-only: does not dirty
	 * the map or add an undo entry.
	 * For a landscape in the persistent level of a World Partition world, every streaming proxy must be loaded;
	 * otherwise it fails and names how many are not.
	 *
	 * @param LandscapeNameOrLabel - Name or label of the landscape
	 * @param FilePath - Absolute path to a heightmap file of the landscape's resolution
	 * @param MaxVertices - Most vertices to list (the count and bounding box always cover all of them)
	 * @return The differences; NumDifferent 0 means identical
	 */
	UFUNCTION(BlueprintCallable, meta = (AICallable), Category ="VibeUE|Landscape")
	static FHeightmapDiffResult DiffHeightmap(
		const FString& LandscapeNameOrLabel,
		const FString& FilePath,
		int32 MaxVertices = 1000);

	/**
	 * Export a heightmap to a 16-bit PNG file by default (or RAW if a non-PNG extension is provided).
	 * Maps to action="export_heightmap"
	 * Read-only: does not dirty the map or add an undo entry.
	 * For a landscape in the persistent level of a World Partition world, every streaming proxy must be loaded;
	 * otherwise it returns false, writes no file and logs how many are not.
	 *
	 * @param LandscapeNameOrLabel - Name or label of the landscape
	 * @param OutputFilePath - Absolute path for the output file
	 * @return True if export succeeded
	 */
	UFUNCTION(BlueprintCallable, meta = (AICallable), Category ="VibeUE|Landscape")
	static bool ExportHeightmap(
		const FString& LandscapeNameOrLabel,
		const FString& OutputFilePath);

	/**
	 * Get the dimensions of a heightmap file (PNG or RAW).
	 *
	 * Use this to check if a heightmap file matches a landscape's resolution
	 * before importing. Returns width, height, and bit depth.
	 *
	 * @param FilePath - Absolute path to the heightmap file (PNG or RAW)
	 * @return Dimensions with width, height, bit depth
	 */
	UFUNCTION(BlueprintCallable, meta = (AICallable), Category ="VibeUE|Landscape")
	static FHeightmapDimensions GetHeightmapDimensions(const FString& FilePath);

	/**
	 * Resize a heightmap file to a target resolution.
	 *
	 * Reads a 16-bit grayscale PNG heightmap, resamples it to the target dimensions,
	 * and saves the result. Use this to match a heightmap to a landscape's resolution.
	 *
	 * Default interpolation is bicubic (Catmull-Rom): upsampling a low-res DEM with
	 * bilinear produces piecewise-planar facets that read as "blocky" terraces on
	 * flat plains; bicubic is C1-continuous so normals stay smooth.
	 *
	 * Workflow: generate_heightmap → GetHeightmapDimensions → ResizeHeightmap → ImportHeightmap
	 *
	 * @param SourcePath - Absolute path to the source heightmap PNG file
	 * @param TargetWidth - Desired output width in pixels (must match landscape resolution_x)
	 * @param TargetHeight - Desired output height in pixels (must match landscape resolution_y)
	 * @param OutputPath - Absolute path for the resized output file. If empty, appends "_resized" to source filename
	 * @param Interpolation - "bicubic" (default, smooth) or "bilinear" (legacy, faster)
	 * @return Result with success status, dimensions, output file path
	 */
	UFUNCTION(BlueprintCallable, meta = (AICallable), Category ="VibeUE|Landscape")
	static FHeightmapResizeResult ResizeHeightmap(
		const FString& SourcePath,
		int32 TargetWidth,
		int32 TargetHeight,
		const FString& OutputPath = TEXT(""),
		const FString& Interpolation = TEXT("bicubic"));

	/**
	 * Calculate the vertex resolution a landscape will have for given configuration parameters.
	 *
	 * Resolution = (ComponentCount * QuadsPerSection * SectionsPerComponent) + 1
	 *
	 * Use this to determine what heightmap resolution you need before creating a landscape
	 * or to find valid landscape parameters that match a known heightmap size.
	 *
	 * @param ComponentCountX - Number of components in X (e.g. 8)
	 * @param ComponentCountY - Number of components in Y (e.g. 8)
	 * @param QuadsPerSection - Quads per section: 7, 15, 31, 63, 127, or 255 (default: 63)
	 * @param SectionsPerComponent - Sections per component: 1 or 2 (default: 1)
	 * @return Resolution info with X, Y dimensions and total vertex count
	 */
	UFUNCTION(BlueprintCallable, meta = (AICallable), Category ="VibeUE|Landscape")
	static FLandscapeResolutionInfo CalculateLandscapeResolution(
		int32 ComponentCountX,
		int32 ComponentCountY,
		int32 QuadsPerSection = 63,
		int32 SectionsPerComponent = 1);

	/**
	 * Find the best landscape configuration that matches a target heightmap resolution.
	 *
	 * Given a heightmap size (e.g. 1081x1081), returns the landscape parameters
	 * (ComponentCount, QuadsPerSection, SectionsPerComponent) that produce the exact
	 * same resolution. Prefers configurations with fewer components to avoid timeouts.
	 *
	 * @param TargetWidth - Target resolution width (e.g. 1081)
	 * @param TargetHeight - Target resolution height (e.g. 1081)
	 * @return Resolution info with recommended landscape parameters, or empty if no valid config exists
	 */
	UFUNCTION(BlueprintCallable, meta = (AICallable), Category ="VibeUE|Landscape")
	static FLandscapeResolutionInfo FindLandscapeConfigForResolution(
		int32 TargetWidth,
		int32 TargetHeight);

	/**
	 * Get the height at a specific world XY location.
	 * Maps to action="get_height_at_location"
	 * Read-only: does not dirty the map or add an undo entry.
	 *
	 * World Partition: Valid is false, and the reason is logged, when a vertex it reads (the 2x2 vertices around
	 * the point) is not on a loaded landscape proxy (a vertex on an unloaded proxy's border counts). The engine
	 * would return made-up values there.
	 *
	 * @param LandscapeNameOrLabel - Name or label of the landscape
	 * @param WorldX - World X coordinate
	 * @param WorldY - World Y coordinate
	 * @return Height sample with value and validity
	 */
	UFUNCTION(BlueprintCallable, meta = (AICallable), Category ="VibeUE|Landscape")
	static FLandscapeHeightSample GetHeightAtLocation(
		const FString& LandscapeNameOrLabel,
		float WorldX, float WorldY);

	/**
	 * Get height values in a rectangular region using landscape-local vertex indices.
	 * Maps to action="get_height_in_region"
	 * Read-only: does not dirty the map or add an undo entry.
	 *
	 * Returns world-space Z heights for each vertex in the region.
	 * The array is row-major (SizeX values per row, SizeY rows).
	 *
	 * World Partition: returns an empty array, and logs why, when a vertex it reads is not on a loaded landscape
	 * proxy (a vertex on an unloaded proxy's border counts). The engine would return made-up values there.
	 *
	 * @param LandscapeNameOrLabel - Name or label of the landscape
	 * @param StartX - Start X vertex index
	 * @param StartY - Start Y vertex index
	 * @param SizeX - Width in vertices
	 * @param SizeY - Height in vertices
	 * @return Row-major array of world-space Z heights (size = SizeX * SizeY), empty on failure
	 */
	UFUNCTION(BlueprintCallable, meta = (AICallable), Category ="VibeUE|Landscape")
	static TArray<float> GetHeightInRegion(
		const FString& LandscapeNameOrLabel,
		int32 StartX, int32 StartY,
		int32 SizeX, int32 SizeY);

	/**
	 * Set height values in a rectangular region using landscape-local vertex indices.
	 * Maps to action="set_height_in_region"
	 *
	 * @param LandscapeNameOrLabel - Name or label of the landscape
	 * @param StartX - Start X vertex index
	 * @param StartY - Start Y vertex index
	 * @param SizeX - Width in vertices
	 * @param SizeY - Height in vertices
	 * @param Heights - Row-major array of height values (size must equal SizeX * SizeY)
	 * @return True if heights were set successfully
	 */
	UFUNCTION(BlueprintCallable, meta = (AICallable), Category ="VibeUE|Landscape")
	static bool SetHeightInRegion(
		const FString& LandscapeNameOrLabel,
		int32 StartX, int32 StartY,
		int32 SizeX, int32 SizeY,
		const TArray<float>& Heights);

	// =================================================================
	// Sculpting Operations
	// =================================================================

	/**
	 * Raise or lower terrain at a world location.
	 * Maps to action="sculpt_at_location"
	 *
	 * @param LandscapeNameOrLabel - Name or label of the landscape
	 * @param WorldX - World X coordinate
	 * @param WorldY - World Y coordinate
	 * @param BrushRadius - Brush radius in world units
	 * @param Strength - Height delta in world units (positive=raise, negative=lower). E.g. 500.0 raises by ~500 units at center.
	 * @param BrushFalloffType - Falloff type: "Linear", "Smooth", "Spherical", "Tip"
	 * @return True if sculpting succeeded
	 */
	UFUNCTION(BlueprintCallable, meta = (AICallable), Category ="VibeUE|Landscape")
	static bool SculptAtLocation(
		const FString& LandscapeNameOrLabel,
		float WorldX, float WorldY,
		float BrushRadius,
		float Strength,
		const FString& BrushFalloffType = TEXT("Linear"));

	/**
	 * Flatten terrain at a world location to a target height.
	 * Maps to action="flatten_at_location"
	 *
	 * @param LandscapeNameOrLabel - Name or label of the landscape
	 * @param WorldX - World X coordinate
	 * @param WorldY - World Y coordinate
	 * @param BrushRadius - Brush radius in world units
	 * @param TargetHeight - Height to flatten towards (world Z)
	 * @param Strength - Blend strength (0.0-1.0)
	 * @param BrushFalloffType - Falloff type: "Linear", "Smooth", "Spherical", "Tip"
	 * @return True if flatten succeeded
	 */
	UFUNCTION(BlueprintCallable, meta = (AICallable), Category ="VibeUE|Landscape")
	static bool FlattenAtLocation(
		const FString& LandscapeNameOrLabel,
		float WorldX, float WorldY,
		float BrushRadius,
		float TargetHeight,
		float Strength = 1.0f,
		const FString& BrushFalloffType = TEXT("Smooth"));

	/**
	 * Smooth terrain at a world location using adaptive Gaussian blur.
	 * Maps to action="smooth_at_location"
	 *
	 * Uses a variable-radius Gaussian kernel that scales with brush radius
	 * and strength. Larger brushes and higher strength produce stronger
	 * smoothing that can bridge cliffs and transition zones.
	 *
	 * @param LandscapeNameOrLabel - Name or label of the landscape
	 * @param WorldX - World X coordinate
	 * @param WorldY - World Y coordinate
	 * @param BrushRadius - Brush radius in world units
	 * @param Strength - Smoothing strength (0.0-1.0). Also controls kernel size.
	 * @param BrushFalloffType - Falloff type: "Linear", "Smooth", "Spherical", "Tip"
	 * @return True if smoothing succeeded
	 */
	UFUNCTION(BlueprintCallable, meta = (AICallable), Category ="VibeUE|Landscape")
	static bool SmoothAtLocation(
		const FString& LandscapeNameOrLabel,
		float WorldX, float WorldY,
		float BrushRadius,
		float Strength = 0.5f,
		const FString& BrushFalloffType = TEXT("Smooth"));

	/**
	 * Raise or lower all terrain in a world-space rectangular region by a height delta.
	 * Maps to action="raise_lower_region"
	 *
	 * Unlike sculpt_at_location (circular brush with falloff), this modifies
	 * every vertex in the rectangle. Use FalloffWidth for gradual edge transitions.
	 *
	 * @param LandscapeNameOrLabel - Name or label of the landscape
	 * @param WorldCenterX - Center X of the region in world units
	 * @param WorldCenterY - Center Y of the region in world units
	 * @param WorldWidth - Full width of the region in world units
	 * @param WorldHeight - Full height of the region in world units
	 * @param HeightDelta - Height change in world units (positive=raise, negative=lower)
	 * @param FalloffWidth - Width of the smooth falloff band at edges in world units (default 0 = hard edges)
	 * @return True if operation succeeded
	 */
	UFUNCTION(BlueprintCallable, meta = (AICallable), Category ="VibeUE|Landscape")
	static bool RaiseLowerRegion(
		const FString& LandscapeNameOrLabel,
		float WorldCenterX, float WorldCenterY,
		float WorldWidth, float WorldHeight,
		float HeightDelta,
		float FalloffWidth = 0.0f);

	/**
	 * Apply procedural noise to terrain for natural-looking variation.
	 * Maps to action="apply_noise"
	 *
	 * Generates Perlin-like noise and adds it to the existing heightmap
	 * within a circular region. Returns statistics about the operation
	 * including min/max deltas and saturation info.
	 *
	 * @param LandscapeNameOrLabel - Name or label of the landscape
	 * @param WorldCenterX - Center X of the noise region in world units
	 * @param WorldCenterY - Center Y of the noise region in world units
	 * @param WorldRadius - Radius of the affected region in world units
	 * @param Amplitude - Maximum height variation in world units (e.g. 500 = +/-250 variation)
	 * @param Frequency - Noise frequency. Higher = more detail. Typical: 0.001-0.01
	 * @param Seed - Random seed for reproducible results
	 * @param Octaves - Number of noise octaves (1-8). Higher = more detail. Default 4.
	 * @return Noise result with statistics (min/max delta, vertices modified, saturation count)
	 *
	 * Python Usage:
	 *   result = unreal.LandscapeService.apply_noise("Landscape", 0.0, 0.0, 10000.0, 500.0, 0.005, 42, 4)
	 *   print(f"Delta range: [{result.min_delta_applied}, {result.max_delta_applied}]")
	 *   print(f"Vertices: {result.vertices_modified}, Saturated: {result.saturated_vertices}")
	 */
	UFUNCTION(BlueprintCallable, meta = (AICallable), Category ="VibeUE|Landscape")
	static FLandscapeNoiseResult ApplyNoise(
		const FString& LandscapeNameOrLabel,
		float WorldCenterX, float WorldCenterY,
		float WorldRadius,
		float Amplitude,
		float Frequency = 0.005f,
		int32 Seed = 0,
		int32 Octaves = 4);

	// =================================================================
	// Paint Layer Operations
	// =================================================================

	/**
	 * List all paint layers on a landscape.
	 * Maps to action="list_layers"
	 *
	 * @param LandscapeNameOrLabel - Name or label of the landscape
	 * @return Array of layer information
	 */
	UFUNCTION(BlueprintCallable, meta = (AICallable), Category ="VibeUE|Landscape")
	static TArray<FLandscapeLayerInfo_Custom> ListLayers(
		const FString& LandscapeNameOrLabel);

	/**
	 * Add a paint layer to a landscape.
	 * Maps to action="add_layer"
	 *
	 * @param LandscapeNameOrLabel - Name or label of the landscape
	 * @param LayerInfoAssetPath - Path to the ULandscapeLayerInfoObject asset
	 * @return True if layer was added
	 */
	UFUNCTION(BlueprintCallable, meta = (AICallable), Category ="VibeUE|Landscape")
	static bool AddLayer(
		const FString& LandscapeNameOrLabel,
		const FString& LayerInfoAssetPath);

	/** Replace a same-name, same-blend paint LayerInfo through the native editor workflow.
	 * Both assets must also have the same blend group, physical material and collision relevance threshold.
	 * Requires all Landscape components to be loaded and registered. In non-World-Partition
	 * worlds all streaming levels must be loaded and visible; in World Partition the Landscape
	 * must be in the persistent level and its proxies must be loaded and registered. A new
	 * World Partition Landscape may need to be saved to establish its descriptor-backed extent.
	 * Rejects overlapping allocations, duplicate collision identities, and simultaneous source
	 * and destination blend references. For distinct assets, Landscapes containing custom edit layers
	 * or attached Landscape Blueprint brushes are rejected because their references may not be repaired.
	 * Agents should use ReplaceLayerInfoWithResult to receive the reason and choose an explicit opt-in.
	 * Undoable, target-Landscape only, no automatic save. Repeat calls remain subject to these checks.
	 */
	UFUNCTION(BlueprintCallable, meta = (AICallable), Category ="VibeUE|Landscape")
	static bool ReplaceLayerInfo(
		const FString& LandscapeNameOrLabel,
		ULandscapeLayerInfoObject* FromLayerInfo,
		ULandscapeLayerInfoObject* ToLayerInfo);

	/** Replace LayerInfo with caller-visible risk information. The same validation, loading,
	 * transaction and save rules as ReplaceLayerInfo apply. By default, brush and custom-layer
	 * risks are returned without changing anything. Obtain user approval before setting
	 * bAllowUnrepairedReferences: those references may remain unchanged. A successful result
	 * does not mean external references were verified or repaired. Inspect Message on every call. */
	UFUNCTION(BlueprintCallable, meta = (AICallable), Category = "VibeUE|Landscape")
	static FLandscapeLayerInfoReplacementResult ReplaceLayerInfoWithResult(
		const FString& LandscapeNameOrLabel,
		ULandscapeLayerInfoObject* FromLayerInfo,
		ULandscapeLayerInfoObject* ToLayerInfo,
		bool bAllowUnrepairedReferences = false);

private:
	static bool ReplaceLayerInfoInternal(const FString& LandscapeNameOrLabel,
		ULandscapeLayerInfoObject* FromLayerInfo, ULandscapeLayerInfoObject* ToLayerInfo,
		bool bAllowUnrepairedReferences, FString& OutMessage);

public:
	/**
	 * Remove a paint layer from a landscape.
	 * Maps to action="remove_layer"
	 *
	 * @param LandscapeNameOrLabel - Name or label of the landscape
	 * @param LayerName - Name of the layer to remove
	 * @return True if layer was removed
	 */
	UFUNCTION(BlueprintCallable, meta = (AICallable), Category ="VibeUE|Landscape")
	static bool RemoveLayer(
		const FString& LandscapeNameOrLabel,
		const FString& LayerName);

	/**
	 * Get layer weights at a world location.
	 * Maps to action="get_layer_weights_at_location"
	 * Read-only: does not dirty the map or add an undo entry.
	 *
	 * World Partition: returns an empty array, and logs why, when a vertex it reads (the nearest vertex) is not on
	 * a loaded landscape proxy (a vertex on an unloaded proxy's border counts). The engine would return made-up
	 * values there.
	 *
	 * @param LandscapeNameOrLabel - Name or label of the landscape
	 * @param WorldX - World X coordinate
	 * @param WorldY - World Y coordinate
	 * @return Array of layer weight samples
	 */
	UFUNCTION(BlueprintCallable, meta = (AICallable), Category ="VibeUE|Landscape")
	static TArray<FLandscapeLayerWeightSample> GetLayerWeightsAtLocation(
		const FString& LandscapeNameOrLabel,
		float WorldX, float WorldY);

	/**
	 * Paint a layer at a world location using a brush.
	 * Maps to action="paint_layer_at_location"
	 *
	 * @param LandscapeNameOrLabel - Name or label of the landscape
	 * @param LayerName - Name of the layer to paint
	 * @param WorldX - World X coordinate
	 * @param WorldY - World Y coordinate
	 * @param BrushRadius - Brush radius in world units
	 * @param Strength - Paint strength (0.0-1.0)
	 * @return True if painting succeeded
	 */
	UFUNCTION(BlueprintCallable, meta = (AICallable), Category ="VibeUE|Landscape")
	static bool PaintLayerAtLocation(
		const FString& LandscapeNameOrLabel,
		const FString& LayerName,
		float WorldX, float WorldY,
		float BrushRadius,
		float Strength = 1.0f);

	// =================================================================
	// Property Operations
	// =================================================================

	/**
	 * Set the material on a landscape.
	 * Demoted (not an AI tool): use EditorToolset.ObjectToolset.SetProperties ({"LandscapeMaterial": ...}) instead; kept because ResizeLandscape calls it.
	 * Unlike SetProperties it fires PostEditChangeProperty even when the value is unchanged, so it rebuilds stale material
	 * instances (GetRenderMaterials reports them); verify with GetRenderMaterials afterwards.
	 *
	 * @param LandscapeNameOrLabel - Name or label of the landscape
	 * @param MaterialPath - Full path to the material asset
	 * @return True if material was assigned
	 */
	UFUNCTION(BlueprintCallable, Category ="VibeUE|Landscape")
	static bool SetLandscapeMaterial(
		const FString& LandscapeNameOrLabel,
		const FString& MaterialPath);

	/**
	 * Get a landscape property value.
	 * Maps to action="get_landscape_property"
	 *
	 * @param LandscapeNameOrLabel - Name or label of the landscape
	 * @param PropertyName - Property name
	 * @return Property value as string
	 */
	UFUNCTION(BlueprintCallable, meta = (AICallable), Category ="VibeUE|Landscape")
	static FString GetLandscapeProperty(
		const FString& LandscapeNameOrLabel,
		const FString& PropertyName);

	/**
	 * Report what a landscape actually renders: the generated material instances, their permutations and shader cost.
	 * Maps to action="get_render_materials"
	 *
	 * Per component: the generated instance LOD 0 draws with (Component.MaterialInstances, protected in Python),
	 * the UMaterial its chain ends in, the material it should draw, its painted layers, and whether it draws the
	 * engine default material instead (no generated instance, a broken parent chain, a compile error) or still
	 * draws instances of a previous material (stale: the material was changed without PostEditChangeProperty).
	 * Per distinct permutation (the combination instance or material that holds the shader map): component count,
	 * the worst base pass pixel / vertex shader instruction counts of the landscape vertex factory, texture samples,
	 * samplers and compile errors. The component counts add up to NumComponents.
	 * Reads the editor world: a PIE landscape draws with the same instances. Needs a renderer for the statistics
	 * (not -nullrhi); compiles any missing shader map first, which can take a while on the first call.
	 * Change the material with EditorToolset.ObjectToolset.SetProperties ({"LandscapeMaterial": path}) and call this
	 * afterwards to verify; stale instances whose property already holds the new value are rebuilt by the Python
	 * call LandscapeService.set_landscape_material. Read-only.
	 *
	 * @param LandscapeNameOrLabel - Name or label of the landscape
	 * @param bIncludeComponents - List every component (false: the permutations and totals only)
	 * @param bIncludeStatistics - Compile and measure each permutation (false: skip shader statistics and compile errors)
	 * @return Components, permutations and notes; Notes is empty when the landscape draws what it is assigned
	 */
	UFUNCTION(BlueprintCallable, meta = (AICallable), Category ="VibeUE|Landscape")
	static FLandscapeRenderMaterialsResult GetRenderMaterials(
		const FString& LandscapeNameOrLabel,
		bool bIncludeComponents = true,
		bool bIncludeStatistics = true);

	// =================================================================
	// Collision
	// (set_landscape_property and set_landscape_visibility were cut: use
	//  EditorToolset.ObjectToolset.SetProperties and EditorToolset.LevelToolset.SetActorHidden)
	// =================================================================

	/**
	 * Enable or disable collision on a landscape.
	 * Maps to action="set_landscape_collision"
	 *
	 * @param LandscapeNameOrLabel - Name or label of the landscape
	 * @param bEnableCollision - Whether collision should be enabled
	 * @return True if collision setting was changed
	 */
	UFUNCTION(BlueprintCallable, meta = (AICallable), Category ="VibeUE|Landscape")
	static bool SetLandscapeCollision(
		const FString& LandscapeNameOrLabel,
		bool bEnableCollision);

	// =================================================================
	// Existence Checks
	// =================================================================

	/**
	 * Check if a loaded landscape exists with the given name or label.
	 * Returns true for ambiguous matches or matches in inactive levels; those cannot be edited
	 * by identifier until the name is unique and the level is active.
	 *
	 * @param LandscapeNameOrLabel - Name or label to search for
	 * @return True if landscape exists
	 */
	UFUNCTION(BlueprintCallable, meta = (AICallable), Category ="VibeUE|Landscape|Exists")
	static bool LandscapeExists(const FString& LandscapeNameOrLabel);

	/**
	 * Check if a layer exists on a landscape.
	 *
	 * @param LandscapeNameOrLabel - Name or label of the landscape
	 * @param LayerName - Layer name to check
	 * @return True if layer exists
	 */
	UFUNCTION(BlueprintCallable, meta = (AICallable), Category ="VibeUE|Landscape|Exists")
	static bool LayerExists(
		const FString& LandscapeNameOrLabel,
		const FString& LayerName);

	// =================================================================
	// Batch Painting Operations
	// =================================================================

	/**
	 * Paint a layer across a rectangular vertex-index region with uniform weight.
	 * Maps to action="paint_layer_in_region"
	 *
	 * Much faster than calling paint_layer_at_location in a loop. Uses bulk
	 * TAlphamapAccessor write — a single SetData+Flush covers the whole region.
	 *
	 * @param LandscapeNameOrLabel - Name or label of the landscape
	 * @param LayerName - Paint layer to write
	 * @param StartX - First vertex X index (inclusive)
	 * @param StartY - First vertex Y index (inclusive)
	 * @param SizeX - Region width in vertices
	 * @param SizeY - Region height in vertices
	 * @param Strength - Target weight (0.0–1.0). Each vertex is set to this value.
	 * @return True if successful
	 */
	UFUNCTION(BlueprintCallable, meta = (AICallable), Category ="VibeUE|Landscape|Painting")
	static bool PaintLayerInRegion(
		const FString& LandscapeNameOrLabel,
		const FString& LayerName,
		int32 StartX, int32 StartY,
		int32 SizeX, int32 SizeY,
		float Strength = 1.0f);

	/**
	 * Paint a layer across a world-space rectangular region with uniform weight.
	 * Maps to action="paint_layer_in_world_rect"
	 *
	 * Converts world coordinates to vertex indices and delegates to PaintLayerInRegion.
	 *
	 * @param LandscapeNameOrLabel - Name or label of the landscape
	 * @param LayerName - Paint layer to write
	 * @param WorldMinX - Minimum X world coordinate
	 * @param WorldMinY - Minimum Y world coordinate
	 * @param WorldMaxX - Maximum X world coordinate
	 * @param WorldMaxY - Maximum Y world coordinate
	 * @param Strength - Target weight (0.0–1.0)
	 * @return True if successful
	 */
	UFUNCTION(BlueprintCallable, meta = (AICallable), Category ="VibeUE|Landscape|Painting")
	static bool PaintLayerInWorldRect(
		const FString& LandscapeNameOrLabel,
		const FString& LayerName,
		float WorldMinX, float WorldMinY,
		float WorldMaxX, float WorldMaxY,
		float Strength = 1.0f);

	// =================================================================
	// Weight Map Import / Export
	// =================================================================

	/**
	 * Export a single paint layer's weight data as an 8-bit grayscale PNG.
	 * Maps to action="export_weight_map"
	 * For a landscape in the persistent level of a World Partition world, every streaming proxy must be loaded;
	 * otherwise it fails and names how many are not.
	 *
	 * @param LandscapeNameOrLabel - Name or label of the landscape
	 * @param LayerName - Layer to export (e.g. "L1")
	 * @param OutputFilePath - Absolute path for the output .png file
	 * @return Export result with dimensions and error info
	 */
	UFUNCTION(BlueprintCallable, meta = (AICallable), Category ="VibeUE|Landscape|Painting")
	static FWeightMapExportResult ExportWeightMap(
		const FString& LandscapeNameOrLabel,
		const FString& LayerName,
		const FString& OutputFilePath);

	/**
	 * Import layer weights from an 8-bit grayscale PNG (R channel is used).
	 * Maps to action="import_weight_map"
	 *
	 * Image dimensions must match the landscape vertex resolution exactly.
	 * For a landscape in the persistent level of a World Partition world, every streaming proxy must be loaded;
	 * otherwise it writes nothing and names how many are not.
	 *
	 * @param LandscapeNameOrLabel - Name or label of the landscape
	 * @param LayerName - Target paint layer
	 * @param FilePath - Absolute path to source PNG file
	 * @return Import result with vertex count and error info
	 */
	UFUNCTION(BlueprintCallable, meta = (AICallable), Category ="VibeUE|Landscape|Painting")
	static FWeightMapImportResult ImportWeightMap(
		const FString& LandscapeNameOrLabel,
		const FString& LayerName,
		const FString& FilePath);

	/**
	 * Bulk-read layer weights as a flat float array (0.0–1.0), row-major.
	 * Maps to action="get_weights_in_region"
	 *
	 * World Partition: returns an empty array, and logs why, when a vertex it reads is not on a loaded landscape
	 * proxy (a vertex on an unloaded proxy's border counts). The engine would return made-up values there.
	 *
	 * @param LandscapeNameOrLabel - Name or label of the landscape
	 * @param LayerName - Layer to read
	 * @param StartX - Start vertex X
	 * @param StartY - Start vertex Y
	 * @param SizeX - Width in vertices
	 * @param SizeY - Height in vertices
	 * @return Row-major float array (size = SizeX * SizeY), empty on failure
	 */
	UFUNCTION(BlueprintCallable, meta = (AICallable), Category ="VibeUE|Landscape|Painting")
	static TArray<float> GetWeightsInRegion(
		const FString& LandscapeNameOrLabel,
		const FString& LayerName,
		int32 StartX, int32 StartY,
		int32 SizeX, int32 SizeY);

	/**
	 * Bulk-write layer weights from a flat float array (0.0–1.0), row-major.
	 * Maps to action="set_weights_in_region"
	 *
	 * @param LandscapeNameOrLabel - Name or label of the landscape
	 * @param LayerName - Target paint layer
	 * @param StartX - Start vertex X
	 * @param StartY - Start vertex Y
	 * @param SizeX - Width in vertices
	 * @param SizeY - Height in vertices
	 * @param Weights - Values 0.0–1.0, size must equal SizeX * SizeY
	 * @return True if successful
	 */
	UFUNCTION(BlueprintCallable, meta = (AICallable), Category ="VibeUE|Landscape|Painting")
	static bool SetWeightsInRegion(
		const FString& LandscapeNameOrLabel,
		const FString& LayerName,
		int32 StartX, int32 StartY,
		int32 SizeX, int32 SizeY,
		const TArray<float>& Weights);

	// =================================================================
	// Landscape Holes (Visibility Mask)
	// =================================================================

	/**
	 * Punch or fill a circular hole at a world position.
	 * Maps to action="set_hole_at_location"
	 *
	 * Uses the landscape visibility layer (weight 255 = hole, 0 = solid).
	 *
	 * @param LandscapeNameOrLabel - Name or label of the landscape
	 * @param WorldX - Center X coordinate in world units
	 * @param WorldY - Center Y coordinate in world units
	 * @param BrushRadius - Radius of hole in world units
	 * @param bCreateHole - True to punch a hole, False to fill
	 * @return True if successful
	 */
	UFUNCTION(BlueprintCallable, meta = (AICallable), Category ="VibeUE|Landscape|Holes")
	static bool SetHoleAtLocation(
		const FString& LandscapeNameOrLabel,
		float WorldX, float WorldY,
		float BrushRadius,
		bool bCreateHole = true);

	/**
	 * Set hole visibility for a rectangular region of vertices.
	 * Maps to action="set_hole_in_region"
	 *
	 * @param LandscapeNameOrLabel - Name or label of the landscape
	 * @param StartX - Start vertex X
	 * @param StartY - Start vertex Y
	 * @param SizeX - Width in vertices
	 * @param SizeY - Height in vertices
	 * @param bCreateHole - True to punch a hole, False to fill
	 * @return True if successful
	 */
	UFUNCTION(BlueprintCallable, meta = (AICallable), Category ="VibeUE|Landscape|Holes")
	static bool SetHoleInRegion(
		const FString& LandscapeNameOrLabel,
		int32 StartX, int32 StartY,
		int32 SizeX, int32 SizeY,
		bool bCreateHole = true);

	/**
	 * Check if a world position is inside a hole.
	 * Maps to action="get_hole_at_location"
	 *
	 * World Partition: returns false, and logs why, when a vertex it reads (the nearest vertex) is not on a loaded
	 * landscape proxy (a vertex on an unloaded proxy's border counts). The engine would return made-up values
	 * there. A refusal looks like a real "no hole"; the log says which.
	 *
	 * @param LandscapeNameOrLabel - Name or label of the landscape
	 * @param WorldX - World X coordinate
	 * @param WorldY - World Y coordinate
	 * @return True if the vertex at that location is a hole
	 */
	UFUNCTION(BlueprintCallable, meta = (AICallable), Category ="VibeUE|Landscape|Holes")
	static bool GetHoleAtLocation(
		const FString& LandscapeNameOrLabel,
		float WorldX, float WorldY);

	// =================================================================
	// Landscape Splines
	// =================================================================

	/**
	 * Create a new spline control point on the landscape.
	 * Maps to action="create_spline_point"
	 *
	 * @param LandscapeNameOrLabel - Name or label of the landscape
	 * @param WorldLocation - World-space position for the control point
	 * @param Width - Half-width of the spline influence (world units)
	 * @param SideFalloff - Falloff at the sides (world units)
	 * @param EndFalloff - Falloff at start/end tips (world units)
	 * @param PaintLayerName - Paint layer applied under the spline (empty = none)
	 * @param bRaiseTerrain - Whether to raise terrain to spline level
	 * @param bLowerTerrain - Whether to lower terrain to spline level
	 * @return Create result with index of the new point
	 */
	UFUNCTION(BlueprintCallable, meta = (AICallable), Category ="VibeUE|Landscape|Splines")
	static FSplineCreateResult CreateSplinePoint(
		const FString& LandscapeNameOrLabel,
		FVector WorldLocation,
		float Width = 500.0f,
		float SideFalloff = 500.0f,
		float EndFalloff = 500.0f,
		const FString& PaintLayerName = TEXT(""),
		bool bRaiseTerrain = true,
		bool bLowerTerrain = true);

	/**
	 * Connect two existing control points with a spline segment.
	 * Maps to action="connect_spline_points"
	 *
	 * @param LandscapeNameOrLabel - Name or label of the landscape
	 * @param StartPointIndex - Index of the start control point
	 * @param EndPointIndex - Index of the end control point
	 * @param TangentLength - Start tangent arm length. 0.0 = auto-calculate from
	 *        point distance. Non-zero values (including NEGATIVE) are used as-is.
	 *        Negative tangents reverse the flow direction of spline meshes.
	 * @param EndTangentLength - End tangent arm length. 0.0 = auto (negates the
	 *        start tangent, which is the standard UE convention for proper mesh
	 *        flow direction). Non-zero values are used as-is.
	 * @param PaintLayerName - Layer painted under this segment
	 * @param bRaiseTerrain - Whether to raise terrain under segment
	 * @param bLowerTerrain - Whether to lower terrain under segment
	 * @return True if segment was created
	 */
	UFUNCTION(BlueprintCallable, meta = (AICallable), Category ="VibeUE|Landscape|Splines")
	static bool ConnectSplinePoints(
		const FString& LandscapeNameOrLabel,
		int32 StartPointIndex,
		int32 EndPointIndex,
		float TangentLength = 0.0f,
		float EndTangentLength = 0.0f,
		const FString& PaintLayerName = TEXT(""),
		bool bRaiseTerrain = true,
		bool bLowerTerrain = true);

	/**
	 * Create an entire spline path from an array of world locations.
	 * Maps to action="create_spline_from_points"
	 *
	 * Creates control points and connects them sequentially. This is the
	 * "just draw me a road" convenience action.
	 *
	 * @param LandscapeNameOrLabel - Name or label of the landscape
	 * @param WorldLocations - Ordered world-space positions along the path
	 * @param Width - Half-width for all control points
	 * @param SideFalloff - Side falloff for all control points
	 * @param EndFalloff - End falloff for all control points
	 * @param PaintLayerName - Layer painted under the entire spline
	 * @param bRaiseTerrain - Raise terrain along spline
	 * @param bLowerTerrain - Lower terrain along spline
	 * @param bClosedLoop - Whether to connect last point back to first
	 * @return Spline info describing all created points and segments
	 */
	UFUNCTION(BlueprintCallable, meta = (AICallable), Category ="VibeUE|Landscape|Splines")
	static FLandscapeSplineInfo CreateSplineFromPoints(
		const FString& LandscapeNameOrLabel,
		const TArray<FVector>& WorldLocations,
		float Width = 500.0f,
		float SideFalloff = 500.0f,
		float EndFalloff = 500.0f,
		const FString& PaintLayerName = TEXT(""),
		bool bRaiseTerrain = true,
		bool bLowerTerrain = true,
		bool bClosedLoop = false);

	/**
	 * Get all control points and segments on a landscape's spline component.
	 * Maps to action="get_spline_info"
	 *
	 * @param LandscapeNameOrLabel - Name or label of the landscape
	 * @return Spline info with all control points and segments
	 */
	UFUNCTION(BlueprintCallable, meta = (AICallable), Category ="VibeUE|Landscape|Splines")
	static FLandscapeSplineInfo GetSplineInfo(
		const FString& LandscapeNameOrLabel);

	/**
	 * Modify an existing control point's properties.
	 * Maps to action="modify_spline_point"
	 *
	 * Pass -1.0 for Width/SideFalloff/EndFalloff to leave them unchanged.
	 * Pass "__unchanged__" for PaintLayerName to leave it unchanged.
	 * When bAutoCalcRotation=true (default), rotation is recomputed from connected
	 * segments. Set bAutoCalcRotation=false and supply Rotation to set it explicitly.
	 *
	 * @param LandscapeNameOrLabel - Name or label of the landscape
	 * @param PointIndex - Index of the control point to modify
	 * @param WorldLocation - New world-space location
	 * @param Width - New half-width (-1 = unchanged)
	 * @param SideFalloff - New side falloff (-1 = unchanged)
	 * @param EndFalloff - New end falloff (-1 = unchanged)
	 * @param PaintLayerName - New paint layer name ("__unchanged__" = no change)
	 * @param Rotation - Explicit rotation to apply (only used if bAutoCalcRotation=false)
	 * @param bAutoCalcRotation - If true, auto-compute rotation from segments (default);
	 *        if false, apply the supplied Rotation directly
	 * @return True if modified successfully
	 */
	UFUNCTION(BlueprintCallable, meta = (AICallable), Category ="VibeUE|Landscape|Splines")
	static bool ModifySplinePoint(
		const FString& LandscapeNameOrLabel,
		int32 PointIndex,
		FVector WorldLocation,
		float Width = -1.0f,
		float SideFalloff = -1.0f,
		float EndFalloff = -1.0f,
		const FString& PaintLayerName = TEXT("__unchanged__"),
		FRotator Rotation = FRotator::ZeroRotator,
		bool bAutoCalcRotation = true);

	/**
	 * Remove a control point and all its connected segments.
	 * Maps to action="delete_spline_point"
	 *
	 * @param LandscapeNameOrLabel - Name or label of the landscape
	 * @param PointIndex - Index of the control point to remove
	 * @return True if deleted successfully
	 */
	UFUNCTION(BlueprintCallable, meta = (AICallable), Category ="VibeUE|Landscape|Splines")
	static bool DeleteSplinePoint(
		const FString& LandscapeNameOrLabel,
		int32 PointIndex);

	/**
	 * Clear all control points and segments from the landscape.
	 * Maps to action="delete_all_splines"
	 *
	 * @param LandscapeNameOrLabel - Name or label of the landscape
	 * @return True if cleared successfully
	 */
	UFUNCTION(BlueprintCallable, meta = (AICallable), Category ="VibeUE|Landscape|Splines")
	static bool DeleteAllSplines(
		const FString& LandscapeNameOrLabel);

	/** Rebuild only this Landscape's spline meshes/collision and request its procedural layer update.
	 * Does not stamp the active/base edit layer or create an Undo entry. Layer merging is deferred.
	 * Call after Undo/Redo when live collision needs explicit recovery, including after clear-all.
	 */
	UFUNCTION(BlueprintCallable, meta = (AICallable), Category ="VibeUE|Landscape|Splines")
	static bool RebuildSplines(const FString& LandscapeNameOrLabel);

	/** Ensure one native specialized Spline Edit Layer on this Landscape; return its index or -1.
	 * Reuses an existing spline layer without renaming it. Rejects a conflicting ordinary layer
	 * name, missing target, layer-count limit, or PIE. Preserves base data and active edit layer.
	 * Creation is undoable; merging is deferred. Does not save or stamp the base layer.
	 */
	UFUNCTION(BlueprintCallable, meta = (AICallable), Category ="VibeUE|Landscape|Splines")
	static int32 EnsureSplineEditLayer(const FString& LandscapeNameOrLabel, FName LayerName = TEXT("Splines"));

	/** Split an ordinary segment at a normalized interior Hermite-curve fraction (not distance).
	 * Returns the new control-point index; the second segment is appended. Existing indices stay valid.
	 * Preserves segment mesh/material, terrain, collision and render settings; interpolates point
	 * width/falloff/roll/mesh offset. The new point has no control-point mesh. Socket endpoints and
	 * degenerate tangents are rejected before mutation. Does not change endpoint transforms.
	 */
	UFUNCTION(BlueprintCallable, meta = (AICallable), Category ="VibeUE|Landscape|Splines")
	static FSplineCreateResult SplitSplineSegment(
		const FString& LandscapeNameOrLabel, int32 SegmentIndex, float SplitFraction);

	/**
	 * Apply terrain deformation and layer painting for all splines.
	 * Maps to action="apply_splines_to_landscape"
	 *
	 * Triggers UE's built-in spline → landscape rasterization, which raises/lowers
	 * terrain and paints weight layers under all spline segments.
	 * Uses the reserved Splines edit layer when present, rebuilding old contributions.
	 * Otherwise requires an explicitly set, unlocked editing layer and bakes into it.
	 * Returns false if no safe target exists; never falls back to the first edit layer.
	 *
	 * @param LandscapeNameOrLabel - Name or label of the landscape
	 * @return True if applied successfully
	 */
	UFUNCTION(BlueprintCallable, meta = (AICallable), Category ="VibeUE|Landscape|Splines")
	static bool ApplySplinesToLandscape(
		const FString& LandscapeNameOrLabel);

	/**
	 * Set the meshes used on a spline segment.
	 * Maps to action="set_spline_segment_meshes"
	 *
	 * The array of mesh entries replaces the entire SplineMeshes list on the
	 * segment. Each entry specifies a mesh asset path, scale, and whether it
	 * should scale to the spline width. If multiple entries are provided they
	 * are used in random order along the segment.
	 *
	 * Call this AFTER connecting points (connect_spline_points) to set the
	 * visual mesh on each segment. Use rebuild_splines to explicitly refresh meshes and the
	 * procedural Spline Edit Layer. apply_splines_to_landscape uses the reserved spline layer,
	 * or an explicitly selected unlocked editing layer when no reserved layer exists.
	 *
	 * @param LandscapeNameOrLabel - Name or label of the landscape
	 * @param SegmentIndex - Index of the segment to modify (from get_spline_info)
	 * @param MeshEntries - Array of mesh entries to set on the segment
	 * @return True if meshes were set successfully
	 */
	UFUNCTION(BlueprintCallable, meta = (AICallable), Category ="VibeUE|Landscape|Splines")
	static bool SetSplineSegmentMeshes(
		const FString& LandscapeNameOrLabel,
		int32 SegmentIndex,
		const TArray<FLandscapeSplineMeshEntryInfo>& MeshEntries);

	/**
	 * Set mesh properties on a spline control point.
	 * Maps to action="set_spline_point_mesh"
	 *
	 * Control points can have their own mesh (e.g. a rock or bridge piece)
	 * placed at the point location. This also sets the segment_mesh_offset
	 * which controls the vertical offset of the spline segment mesh at this
	 * point — useful for rivers with a surface offset.
	 *
	 * @param LandscapeNameOrLabel - Name or label of the landscape
	 * @param PointIndex - Index of the control point
	 * @param MeshPath - Asset path for the control point mesh (empty = clear)
	 * @param MeshScale - Scale of the control point mesh
	 * @param SegmentMeshOffset - Vertical offset for connected segment meshes
	 * @return True if set successfully
	 */
	UFUNCTION(BlueprintCallable, meta = (AICallable), Category ="VibeUE|Landscape|Splines")
	static bool SetSplinePointMesh(
		const FString& LandscapeNameOrLabel,
		int32 PointIndex,
		const FString& MeshPath = TEXT(""),
		FVector MeshScale = FVector(1.0f, 1.0f, 1.0f),
		float SegmentMeshOffset = 0.0f);

	// =================================================================
	// Landscape Resize
	// =================================================================

	/**
	 * Resize a landscape to a new component grid, resampling height and weight data.
	 * Maps to action="resize_landscape"
	 *
	 * WARNING: This is a destructive operation. The old landscape is deleted and
	 * recreated with new dimensions. Foliage instances are NOT transferred.
	 * Splines are also NOT transferred — rebuild them after resizing.
	 *
	 * Implementation uses export → delete → create → bilinear-resample → reimport.
	 *
	 * Fails, changing nothing (ErrorMessage says why), when the new sizes are invalid, while any World Partition
	 * streaming proxy of the landscape is unloaded, or when the landscape is split into World Partition streaming
	 * proxies but the current level is not partitioned. A landscape split into World Partition streaming proxies
	 * stays split, one that is not stays one actor. The new grid keeps cells of about the same size where it can
	 * (best effort): the old cell size divided by the new component size, rounded, then at least 1 and at most
	 * 16 components per proxy per axis (up to 256 per proxy, the editor's limit). When the limit lowers it, the
	 * cells are smaller than before and a warning is logged with both values.
	 *
	 * @param LandscapeNameOrLabel - Name or label of the landscape to resize
	 * @param NewComponentCountX - New number of components in X
	 * @param NewComponentCountY - New number of components in Y
	 * @param NewQuadsPerSection - Quads per section (-1 = keep current)
	 * @param NewSectionsPerComponent - Sections per component (-1 = keep current)
	 * @return Create result describing the new landscape
	 */
	UFUNCTION(BlueprintCallable, meta = (AICallable), Category ="VibeUE|Landscape")
	static FLandscapeCreateResult ResizeLandscape(
		const FString& LandscapeNameOrLabel,
		int32 NewComponentCountX,
		int32 NewComponentCountY,
		int32 NewQuadsPerSection = -1,
		int32 NewSectionsPerComponent = -1);

	// =================================================================
	// Mesh Projection (v3)
	// =================================================================

	/**
	 * Project a static mesh actor's surface onto the landscape heightmap.
	 * Traces downward at each landscape vertex within the mesh's XY footprint
	 * and sets the landscape height to match the mesh surface.
	 * Maps to action="project_mesh_to_landscape"
	 *
	 * @param LandscapeNameOrLabel - Name or label of the landscape
	 * @param MeshActorLabel       - Label of the static mesh actor in the scene
	 * @param BlendWeight          - 0.0=keep original, 1.0=fully match mesh surface
	 * @param bAdditive            - If true, displace existing height rather than replace
	 * @return Result with vertex count and bounds info
	 */
	UFUNCTION(BlueprintCallable, meta = (AICallable), Category ="VibeUE|Landscape")
	static FMeshProjectionResult ProjectMeshToLandscape(
		const FString& LandscapeNameOrLabel,
		const FString& MeshActorLabel,
		float BlendWeight = 1.0f,
		bool bAdditive = false);

	/**
	 * Project multiple mesh actors onto the landscape in one batch call.
	 * Maps to action="project_multiple_meshes_to_landscape"
	 *
	 * @param LandscapeNameOrLabel - Name or label of the landscape
	 * @param MeshActorLabels      - Labels of static mesh actors to project
	 * @param BlendWeight          - Blend factor (0-1)
	 * @param bAdditive            - If true, add displacements
	 * @return Array of per-mesh projection results
	 */
	UFUNCTION(BlueprintCallable, meta = (AICallable), Category ="VibeUE|Landscape")
	static TArray<FMeshProjectionResult> ProjectMultipleMeshesToLandscape(
		const FString& LandscapeNameOrLabel,
		const TArray<FString>& MeshActorLabels,
		float BlendWeight = 1.0f,
		bool bAdditive = false);

	/**
	 * Sample surface Z values from a mesh actor using downward line traces.
	 * Useful for previewing mesh shape before projection.
	 * Maps to action="sample_mesh_heights"
	 *
	 * @param MeshActorLabel - Label of the actor to sample
	 * @param CenterX        - World X center of sample region
	 * @param CenterY        - World Y center of sample region
	 * @param Radius         - Sampling radius in world units
	 * @param SampleCount    - Grid dimension (SampleCount x SampleCount traces)
	 * @return Array of world-space hit locations (only hits included)
	 */
	UFUNCTION(BlueprintCallable, meta = (AICallable), Category ="VibeUE|Landscape")
	static TArray<FVector> SampleMeshHeights(
		const FString& MeshActorLabel,
		float CenterX,
		float CenterY,
		float Radius,
		int32 SampleCount = 10);

	// =================================================================
	// Terrain Analysis (v3)
	// =================================================================

	/**
	 * Analyze terrain statistics (height range, slope, roughness) for a region.
	 * Maps to action="analyze_terrain"
	 *
	 * World Partition: fails (ErrorMessage says why, and it is logged) when a vertex it reads is not on a loaded
	 * landscape proxy (a vertex on an unloaded proxy's border counts); for the whole landscape (Radius <= 0),
	 * while any of its proxies is unloaded. The engine would return made-up values there.
	 *
	 * @param LandscapeNameOrLabel - Landscape to analyze
	 * @param CenterX              - World X center
	 * @param CenterY              - World Y center
	 * @param Radius               - Analysis radius in world units (<= 0 = whole landscape)
	 * @return Terrain statistics including height range, average slope, roughness
	 */
	UFUNCTION(BlueprintCallable, meta = (AICallable), Category ="VibeUE|Landscape")
	static FTerrainAnalysis AnalyzeTerrain(
		const FString& LandscapeNameOrLabel,
		float CenterX = 0.0f,
		float CenterY = 0.0f,
		float Radius = 0.0f);

	/**
	 * Get the slope angle in degrees at a world location.
	 * Maps to action="get_slope_at_location"
	 *
	 * World Partition: returns -1.0, and logs why, when a vertex it reads (the 3x3 vertices around the nearest
	 * one) is not on a loaded landscape proxy (a vertex on an unloaded proxy's border counts). The engine would
	 * return made-up values there.
	 *
	 * @param LandscapeNameOrLabel - Landscape to query
	 * @param WorldX               - World X coordinate
	 * @param WorldY               - World Y coordinate
	 * @return Slope in degrees (0=flat, 90=vertical). Returns -1.0 on failure.
	 */
	UFUNCTION(BlueprintCallable, meta = (AICallable), Category ="VibeUE|Landscape")
	static float GetSlopeAtLocation(
		const FString& LandscapeNameOrLabel,
		float WorldX,
		float WorldY);

	/**
	 * Get the terrain surface normal at a world location.
	 * Maps to action="get_normal_at_location"
	 *
	 * World Partition: returns ZeroVector, and logs why, when a vertex it reads (the 3x3 vertices around the
	 * nearest one) is not on a loaded landscape proxy (a vertex on an unloaded proxy's border counts). The engine
	 * would return made-up values there.
	 *
	 * @param LandscapeNameOrLabel - Landscape to query
	 * @param WorldX               - World X coordinate
	 * @param WorldY               - World Y coordinate
	 * @return Unit normal vector (ZeroVector on failure)
	 */
	UFUNCTION(BlueprintCallable, meta = (AICallable), Category ="VibeUE|Landscape")
	static FVector GetNormalAtLocation(
		const FString& LandscapeNameOrLabel,
		float WorldX,
		float WorldY);

	/**
	 * Get per-vertex slope values (degrees) for a world-space region.
	 * Maps to action="get_slope_map"
	 *
	 * Pass all zeros to analyze the entire landscape.
	 *
	 * World Partition: returns an empty array, and logs why, when a vertex it reads is not on a loaded landscape
	 * proxy (a vertex on an unloaded proxy's border counts); for the whole landscape (MinWorldX and MaxWorldX both
	 * 0), while any of its proxies is unloaded. The engine would return made-up values there.
	 *
	 * @param LandscapeNameOrLabel - Landscape to query
	 * @param MinWorldX            - Region min world X (0, with MaxWorldX 0 = whole landscape)
	 * @param MinWorldY            - Region min world Y
	 * @param MaxWorldX            - Region max world X
	 * @param MaxWorldY            - Region max world Y
	 * @return Row-major slope array in degrees (same layout as GetHeightInRegion)
	 */
	UFUNCTION(BlueprintCallable, meta = (AICallable), Category ="VibeUE|Landscape")
	static TArray<float> GetSlopeMap(
		const FString& LandscapeNameOrLabel,
		float MinWorldX = 0.0f,
		float MinWorldY = 0.0f,
		float MaxWorldX = 0.0f,
		float MaxWorldY = 0.0f);

	/**
	 * Find world-space centers of areas where the terrain is flatter than a threshold.
	 * Maps to action="find_flat_areas"
	 *
	 * World Partition: searches the whole landscape, so returns an empty array (and logs why) while any of its
	 * proxies is unloaded. The engine would return made-up values there. A refusal looks like a real "no flat
	 * areas"; the log says which.
	 *
	 * @param LandscapeNameOrLabel - Landscape to search
	 * @param MaxSlopeDegrees      - Maximum slope considered flat (default 5)
	 * @param MinRadius            - Minimum flat cluster radius in world units
	 * @param MaxResults           - Maximum number of results
	 * @return World-space centers of flat areas (sorted by cluster size)
	 */
	UFUNCTION(BlueprintCallable, meta = (AICallable), Category ="VibeUE|Landscape")
	static TArray<FVector> FindFlatAreas(
		const FString& LandscapeNameOrLabel,
		float MaxSlopeDegrees = 5.0f,
		float MinRadius = 500.0f,
		int32 MaxResults = 10);

	// =================================================================
	// Batch Geometry (v3)
	// =================================================================

	/**
	 * Perform multiple line traces in a single call.
	 * Maps to action="batch_line_trace"
	 *
	 * @param StartLocations - Array of trace start points
	 * @param EndLocations   - Array of trace end points (must match length)
	 * @return Array of hit results, same length as input arrays
	 */
	UFUNCTION(BlueprintCallable, meta = (AICallable), Category ="VibeUE|Landscape")
	static TArray<FLineTraceHit> BatchLineTrace(
		const TArray<FVector>& StartLocations,
		const TArray<FVector>& EndLocations);

	/**
	 * Perform a grid of downward line traces over a world-space region.
	 * Maps to action="batch_line_trace_grid"
	 *
	 * @param OriginX        - World X of grid start corner
	 * @param OriginY        - World Y of grid start corner
	 * @param Width          - Grid width in world units
	 * @param Height         - Grid height in world units
	 * @param GridResolution - Number of sample points per axis
	 * @param StartZ         - Trace start Z (above terrain)
	 * @param EndZ           - Trace end Z (below terrain)
	 * @return Row-major array of hit results (GridResolution x GridResolution)
	 */
	UFUNCTION(BlueprintCallable, meta = (AICallable), Category ="VibeUE|Landscape")
	static TArray<FLineTraceHit> BatchLineTraceGrid(
		float OriginX,
		float OriginY,
		float Width,
		float Height,
		int32 GridResolution = 10,
		float StartZ = 100000.0f,
		float EndZ = -100000.0f);

	// =================================================================
	// Semantic Terrain Features (v3)
	// =================================================================

	/**
	 * Raise terrain in a smooth radial profile to form a mountain.
	 * Maps to action="create_mountain"
	 *
	 * @param LandscapeNameOrLabel - Target landscape
	 * @param CenterX              - World X center
	 * @param CenterY              - World Y center
	 * @param Radius               - Base radius in world units
	 * @param Height               - Peak height delta in world units
	 * @param Sharpness            - Profile power (1.0=cosine, 2.0=peaked, 0.5=wide)
	 * @param bAddNoise            - Add Perlin noise for natural variation
	 * @param Seed                 - Random seed for noise
	 * @return True if successful
	 */
	UFUNCTION(BlueprintCallable, meta = (AICallable), Category ="VibeUE|Landscape")
	static bool CreateMountain(
		const FString& LandscapeNameOrLabel,
		float CenterX,
		float CenterY,
		float Radius,
		float Height,
		float Sharpness = 1.0f,
		bool bAddNoise = true,
		int32 Seed = 0);

	/**
	 * Lower terrain in a smooth radial profile to form a valley.
	 * Maps to action="create_valley"
	 *
	 * @param LandscapeNameOrLabel - Target landscape
	 * @param CenterX              - World X center
	 * @param CenterY              - World Y center
	 * @param Radius               - Valley radius in world units
	 * @param Depth                - Depression depth in world units
	 * @param Sharpness            - Profile power (1.0=gentle bowl, 2.0=sharper)
	 * @param bAddNoise            - Add Perlin noise for natural variation
	 * @param Seed                 - Random seed for noise
	 * @return True if successful
	 */
	UFUNCTION(BlueprintCallable, meta = (AICallable), Category ="VibeUE|Landscape")
	static bool CreateValley(
		const FString& LandscapeNameOrLabel,
		float CenterX,
		float CenterY,
		float Radius,
		float Depth,
		float Sharpness = 1.0f,
		bool bAddNoise = true,
		int32 Seed = 0);

	/**
	 * Create an elongated ridge between two world-space points.
	 * Maps to action="create_ridge"
	 *
	 * @param LandscapeNameOrLabel - Target landscape
	 * @param StartX               - World X of ridge spine start
	 * @param StartY               - World Y of ridge spine start
	 * @param EndX                 - World X of ridge spine end
	 * @param EndY                 - World Y of ridge spine end
	 * @param Width                - Half-width of ridge perpendicular to spine
	 * @param Height               - Ridge height delta in world units
	 * @param Sharpness            - Cross-section profile power
	 * @param bAddNoise            - Add Perlin noise for natural variation
	 * @param Seed                 - Random seed for noise
	 * @return True if successful
	 */
	UFUNCTION(BlueprintCallable, meta = (AICallable), Category ="VibeUE|Landscape")
	static bool CreateRidge(
		const FString& LandscapeNameOrLabel,
		float StartX, float StartY,
		float EndX, float EndY,
		float Width,
		float Height,
		float Sharpness = 1.0f,
		bool bAddNoise = true,
		int32 Seed = 0);

	/**
	 * Create a flat-topped elevated area (plateau) with smooth edges.
	 * Maps to action="create_plateau"
	 *
	 * @param LandscapeNameOrLabel - Target landscape
	 * @param CenterX              - World X center
	 * @param CenterY              - World Y center
	 * @param Radius               - Plateau flat-top radius
	 * @param Height               - Plateau height delta in world units
	 * @param EdgeBlend            - Edge blend distance in world units
	 * @return True if successful
	 */
	UFUNCTION(BlueprintCallable, meta = (AICallable), Category ="VibeUE|Landscape")
	static bool CreatePlateau(
		const FString& LandscapeNameOrLabel,
		float CenterX,
		float CenterY,
		float Radius,
		float Height,
		float EdgeBlend = 500.0f);

	/**
	 * Apply particle-based hydraulic erosion simulation to a region.
	 * Maps to action="apply_erosion"
	 *
	 * @param LandscapeNameOrLabel - Target landscape
	 * @param CenterX              - World X center of erosion zone
	 * @param CenterY              - World Y center of erosion zone
	 * @param Radius               - Erosion radius in world units
	 * @param Iterations           - Number of erosion passes (more = stronger effect)
	 * @param Strength             - Erosion intensity multiplier (0.0-1.0)
	 * @param Seed                 - Random seed
	 * @return True if successful
	 */
	UFUNCTION(BlueprintCallable, meta = (AICallable), Category ="VibeUE|Landscape")
	static bool ApplyErosion(
		const FString& LandscapeNameOrLabel,
		float CenterX,
		float CenterY,
		float Radius,
		int32 Iterations = 1000,
		float Strength = 1.0f,
		int32 Seed = 0);

	/**
	 * Create a bowl-shaped crater depression with an optional raised rim.
	 * Maps to action="create_crater"
	 *
	 * @param LandscapeNameOrLabel - Target landscape
	 * @param CenterX              - World X center
	 * @param CenterY              - World Y center
	 * @param Radius               - Outer crater radius in world units
	 * @param Depth                - Central depression depth in world units
	 * @param RimHeight            - Rim raise height in world units (0 = no rim)
	 * @return True if successful
	 */
	UFUNCTION(BlueprintCallable, meta = (AICallable), Category ="VibeUE|Landscape")
	static bool CreateCrater(
		const FString& LandscapeNameOrLabel,
		float CenterX,
		float CenterY,
		float Radius,
		float Depth,
		float RimHeight = 0.0f);

	/**
	 * Quantize terrain heights into horizontal stepped terraces.
	 * Maps to action="create_terraces"
	 *
	 * @param LandscapeNameOrLabel - Target landscape
	 * @param CenterX              - World X center
	 * @param CenterY              - World Y center
	 * @param Radius               - Region radius in world units
	 * @param NumTerraces          - Number of terrace steps
	 * @param Smoothness           - Edge blend factor (0=sharp, 1=fully smoothed)
	 * @return True if successful
	 */
	UFUNCTION(BlueprintCallable, meta = (AICallable), Category ="VibeUE|Landscape")
	static bool CreateTerraces(
		const FString& LandscapeNameOrLabel,
		float CenterX,
		float CenterY,
		float Radius,
		int32 NumTerraces = 5,
		float Smoothness = 0.5f);

	/**
	 * Smooth and blend terrain heights in a region using a box average.
	 * Maps to action="blend_terrain_features"
	 *
	 * @param LandscapeNameOrLabel - Target landscape
	 * @param CenterX              - World X center
	 * @param CenterY              - World Y center
	 * @param Radius               - Blend radius in world units
	 * @param BlendWeight          - Blend strength (0=no change, 1=fully smoothed)
	 * @return True if successful
	 */
	UFUNCTION(BlueprintCallable, meta = (AICallable), Category ="VibeUE|Landscape")
	static bool BlendTerrainFeatures(
		const FString& LandscapeNameOrLabel,
		float CenterX,
		float CenterY,
		float Radius,
		float BlendWeight = 0.5f);

	/**
	 * Turn Nanite on or off for a landscape and build its Nanite meshes now (the details panel's Enable Nanite + Build Data).
	 * Blocks until the build is done (seconds to minutes). Nothing is saved: the Nanite meshes live in the map, so save it
	 * yourself. Setting enable_nanite from Python with landscape.Nanite.LiveRebuildOnModification 1 asserts in the engine;
	 * this call switches live rebuild off while it changes the property.
	 *
	 * Displacement on a landscape needs this plus a material with Displacement and Enable Tessellation.
	 *
	 * @param LandscapeNameOrLabel - Target landscape
	 * @param bEnable              - True: Nanite landscape, built. False: the Nanite meshes are removed
	 * @param bForceRebuild        - Rebuild even when the Nanite meshes are up to date
	 * @param bSkirt               - Build skirts (hides cracks at component borders and at the landscape's edge)
	 * @param NaniteLODIndex       - Landscape LOD the Nanite mesh is built from (0 = full resolution)
	 */
	UFUNCTION(BlueprintCallable, meta = (AICallable), Category ="VibeUE|Landscape")
	static FLandscapeNaniteResult SetNaniteLandscape(
		const FString& LandscapeNameOrLabel,
		bool bEnable = true,
		bool bForceRebuild = false,
		bool bSkirt = false,
		int32 NaniteLODIndex = 0);

	/**
	 * Build the grass maps of every landscape in the editor world now (Build > Build Grass Maps). Grass types in a landscape
	 * material draw nothing until these exist, and a change of the landscape's material or weights throws them away. They
	 * are stored in the map: save it afterwards. After a change of the grass types in the material, assign the landscape
	 * material again first, so that the landscape picks the types up.
	 *
	 * @param bForceRebuild - Rebuild maps that are up to date as well
	 * @return True if the build ran
	 */
	UFUNCTION(BlueprintCallable, meta = (AICallable), Category ="VibeUE|Landscape")
	static bool BuildLandscapeGrassMaps(bool bForceRebuild = false);

private:
	static class ALandscape* FindLandscapeByIdentifier(const FString& NameOrLabel, bool* bOutUnavailable = nullptr, FString* OutUnavailableReason = nullptr);
	static class UWorld* GetEditorWorld();
	static class ULandscapeInfo* GetLandscapeInfoForActor(class ALandscapeProxy* Landscape);
	static void PopulateLandscapeInfo(class ALandscapeProxy* Landscape, FLandscapeInfo_Custom& OutInfo);
	static void UpdateLandscapeAfterHeightEdit(class ALandscapeProxy* Landscape);
	/** The write half of ImportHeightmap / ImportHeightmapRegion: the ExpectedBaseline guard (#703), then the heights into the edit layer. */
	static bool WriteImportedHeights(class ALandscape* Landscape, class ULandscapeInfo* LandscapeInfo,
		int32 X1, int32 Y1, int32 X2, int32 Y2, TArray<uint16>& Heights,
		const FString& ExpectedBaseline, bool bKeepHandEdits, FHeightmapImportResult& Result);

	// --- Write-audit instrumentation (issue B8) ---
	/** Snapshot every proxy package sharing Landscape's GUID (dirty flag + file mtime/size) before a write. */
	static void BeginLandscapeWriteCapture(class ALandscapeProxy* Landscape);
	/** Re-check the snapshot after the write, populate GLastLandscapeWriteReport and log the honest line. */
	static void FinalizeLandscapeWriteCapture(class ALandscapeProxy* Landscape);
};
