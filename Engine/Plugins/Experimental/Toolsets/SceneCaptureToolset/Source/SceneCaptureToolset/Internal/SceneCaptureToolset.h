// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#pragma once

#include "Camera/CameraTypes.h"
#include "Containers/Array.h"
#include "Containers/EnumAsByte.h"
#include "Containers/UnrealString.h"
#include "CoreTypes.h"
#include "Engine/EngineTypes.h"
#include "Math/Color.h"
#include "Math/IntPoint.h"
#include "Math/Rotator.h"
#include "Math/Transform.h"
#include "Templates/SubclassOf.h"
#include "Math/Vector.h"
#include "Math/Vector2D.h"
#include "Misc/Optional.h"
#include "SceneCaptureRecordingTypes.h"
#include "SceneCaptureWorldInfo.h"
#include "ToolsetRegistry/ToolsetDefinition.h"
#include "ToolsetRegistry/ToolsetImage.h"
#include "UObject/ObjectMacros.h"
#include "UObject/ObjectPtr.h"

#include "SceneCaptureToolset.generated.h"

class UWorld;
class AActor;

/**
 * One labeled actor in a viewport capture's annotation overlay.
 *
 * Name is the canonical object name (unique within the level and stable across captures);
 * Label is the human-readable text drawn on the image (actor label + position).
 * Use Name when referring back to a specific actor, Label for display.
 */
USTRUCT(BlueprintType, MinimalAPI)
struct FViewportLabel
{
	GENERATED_BODY()

	/** Canonical, level-unique name of the actor (AActor::GetName). Use this to reference the actor later. */
	UPROPERTY(BlueprintReadOnly, Category = "SceneCaptureToolset")
	FString Name;

	/** Display label that was drawn on the image (actor label + position in meters). Not guaranteed unique. */
	UPROPERTY(BlueprintReadOnly, Category = "SceneCaptureToolset")
	FString Label;

	/** Class of the actor. */
	UPROPERTY(BlueprintReadOnly, Category = "SceneCaptureToolset")
	TSubclassOf<AActor> Class;

	/** Actor origin in returned-image pixel coordinates; it may lie outside the image bounds. */
	UPROPERTY(BlueprintReadOnly, Category = "SceneCaptureToolset")
	FIntPoint ScreenPosition = FIntPoint(0, 0);

	/** World-space location of the actor origin. */
	UPROPERTY(BlueprintReadOnly, Category = "SceneCaptureToolset")
	FVector WorldLocation = FVector::ZeroVector;

	/** Distance from the camera to the actor origin. */
	UPROPERTY(BlueprintReadOnly, Category = "SceneCaptureToolset")
	float DistanceCm = 0.f;
};

/** Grid parameters echoed back from an annotated viewport capture for round-tripping / reporting. */
USTRUCT(BlueprintType, MinimalAPI)
struct FViewportGrid
{
	GENERATED_BODY()

	/** World-space distance between grid lines. Zero if the grid was disabled. */
	UPROPERTY(BlueprintReadOnly, Category = "SceneCaptureToolset")
	float SpacingCm = 0.f;

	/** How far the grid extends from the origin in each axis. */
	UPROPERTY(BlueprintReadOnly, Category = "SceneCaptureToolset")
	float ExtentCm = 0.f;

	/** Height of the ground-plane grid in world space. */
	UPROPERTY(BlueprintReadOnly, Category = "SceneCaptureToolset")
	float Height = 0.f;
};

/**
 * Annotation overlay configuration for CaptureEditorViewport.
 */
USTRUCT(MinimalAPI)
struct FViewportAnnotationConfig
{
	GENERATED_BODY()

	/** World-space distance between grid lines. Pass 0 to disable the grid overlay while still drawing actor labels. */
	UPROPERTY()
	float GridSpacing = 500.f;

	/** How far the grid extends from the origin in each axis. */
	UPROPERTY()
	float GridExtent = 5000.f;

	/** Height of the ground-plane grid in world space. */
	UPROPERTY()
	float GridHeight = 0.f;

	/** Maximum distance for labeling actors and grid coordinates. Pass 0 to disable actor labels while still drawing the grid. */
	UPROPERTY()
	float MaxLabelDistance = 5000.f;

	/** If non-null, only actors of this class (or a subclass) are labeled. */
	UPROPERTY()
	TSubclassOf<AActor> ClassFilter = nullptr;

	/** Maximum number of actor labels to draw. Nearest-to-camera wins. Don't draw too many or the image becomes incoherent. */
	UPROPERTY()
	int32 MaxLabels = 12;
};

/** Annotation metadata present only when a viewport capture requested annotations. */
USTRUCT()
struct FViewportAnnotations
{
	GENERATED_BODY()

	UPROPERTY()
	FViewportGrid Grid;

	UPROPERTY()
	TArray<FViewportLabel> LabeledActors;
};

/** Discovery group for a capture mode. */
UENUM()
enum class ESceneCaptureModeGroup : uint8
{
	/** View modes, show-flag visualizations, and subsystem visualizers. */
	ViewModes,
	/** GBuffer channel captures. */
	GBuffer,
	/** Live buffer-visualization targets. */
	Buffer,
};

/**
 * Camera parameters for an offscreen capture or an observed rendered viewport view.
 * Does not include post-process settings. Pass ListViews Camera directly to Capture, or construct a view.
 * Location, rotation and active lens/clip values must be finite.
 */
USTRUCT()
struct FSceneCaptureCamera
{
	GENERATED_BODY()

	/** World-space capture location (cm). */
	UPROPERTY(EditAnywhere, Category = "SceneCaptureToolset")
	FVector Location = FVector::ZeroVector;

	/** World-space capture rotation. */
	UPROPERTY(EditAnywhere, Category = "SceneCaptureToolset")
	FRotator Rotation = FRotator::ZeroRotator;

	/** Perspective or orthographic projection. */
	UPROPERTY(EditAnywhere, Category = "SceneCaptureToolset")
	TEnumAsByte<ECameraProjectionMode::Type> ProjectionMode = ECameraProjectionMode::Perspective;

	/** Horizontal field of view in degrees, in (0, 180). Used for perspective projection. */
	UPROPERTY(EditAnywhere, Category = "SceneCaptureToolset")
	float FOV = 90.f;

	/** Positive view width in cm. Used for orthographic projection. */
	UPROPERTY(EditAnywhere, Category = "SceneCaptureToolset")
	float OrthoWidth = 512.f;

	/** Positive perspective near clip distance in cm. Unset uses the engine default. */
	UPROPERTY(EditAnywhere, Category = "SceneCaptureToolset")
	TOptional<float> PerspectiveNearClipPlane;

	/**
	 * Orthographic near/far distances in cm (X/Y).
	 * Their float span and reciprocal must be finite and positive. Unset uses automatic planes.
	 */
	UPROPERTY(EditAnywhere, Category = "SceneCaptureToolset")
	TOptional<FVector2D> OrthographicClipPlanes;
};

/** Origin of a discovered camera snapshot. */
UENUM()
enum class ESceneCaptureViewSource : uint8
{
	PlayerCamera,
	ActorCamera,
	EditorViewport,
};

/**
 * Camera snapshot from ListViews or GetActiveEditorView.
 * Pass World and Camera to Capture; the snapshot does not follow source movement.
 */
USTRUCT()
struct FSceneCaptureCameraInfo
{
	GENERATED_BODY()

	/** The world this view belongs to. */
	UPROPERTY()
	TObjectPtr<UWorld> World;

	/** Source actor label/name or viewport description. */
	UPROPERTY()
	FString Name;

	/** Camera snapshot to pass to Capture. */
	UPROPERTY()
	FSceneCaptureCamera Camera;

	/** Source of the snapshot. */
	UPROPERTY()
	ESceneCaptureViewSource Source = ESceneCaptureViewSource::ActorCamera;

	/** Actor with an active camera, or player controller. Unset for editor viewport snapshots. */
	UPROPERTY()
	TObjectPtr<AActor> SourceActor;

	/** Source image dimensions when known; zero for actor/player camera discovery. */
	UPROPERTY()
	FIntPoint SourceDimensions = FIntPoint::ZeroValue;
};

/** Mode returned by ListModes and DescribeMode. Pass Name to Capture when bAvailable is true. */
USTRUCT()
struct FSceneCaptureMode
{
	GENERATED_BODY()

	/** Mode identifier to pass to Capture. */
	UPROPERTY()
	FString Name;

	/** Human-readable label for the mode. */
	UPROPERTY()
	FString DisplayName;

	/** Which group this mode belongs to. */
	UPROPERTY()
	ESceneCaptureModeGroup Group = ESceneCaptureModeGroup::ViewModes;

	/** Build/session support, not scene-content validation. Capture rejects unavailable modes. */
	UPROPERTY()
	bool bAvailable = true;

	/** Reason for unavailability; empty when available. */
	UPROPERTY()
	FString UnavailableReason;
};

/** Registered VisualizationSubMode, subject to the parent mode's availability. */
USTRUCT()
struct FSceneCaptureSubMode
{
	GENERATED_BODY()

	/** Identifier to pass as VisualizationSubMode. */
	UPROPERTY()
	FString Name;

	/** Human-readable sub-mode label. */
	UPROPERTY()
	FString DisplayName;

	/** Interpretation guidance. May be empty when the registry supplies none. */
	UPROPERTY()
	FString Description;
};

/** Detailed guidance for selecting and interpreting a capture mode. */
USTRUCT()
struct FSceneCaptureModeDetails
{
	GENERATED_BODY()

	UPROPERTY()
	FSceneCaptureMode Mode;

	/** Purpose, interpretation and mode-specific limits. */
	UPROPERTY()
	FString Description;

	/** Valid registry names, sorted by name. Empty for modes without sub-modes. */
	UPROPERTY()
	TArray<FSceneCaptureSubMode> SubModes;

	/** Default selected by Capture; empty if not registered or the mode has no sub-modes. */
	UPROPERTY()
	FString DefaultSubMode;
};

/**
 * Resolution and diagnostic options for Capture.
 * Tool calls must supply Options and its schema-required fields.
 */
USTRUCT()
struct FSceneCaptureOptions
{
	GENERATED_BODY()

	/** Output image width in pixels. Must be > 0; values above r.SceneCaptureToolset.MaxResolution are clamped. */
	UPROPERTY(EditAnywhere, Category = "SceneCaptureToolset")
	int32 Width = 1024;

	/** Output image height in pixels. Must be > 0; values above r.SceneCaptureToolset.MaxResolution are clamped. */
	UPROPERTY(EditAnywhere, Category = "SceneCaptureToolset")
	int32 Height = 1024;

	/**
	 * Positive, finite per-axis internal resolution fraction; 0.5 renders about one quarter of the pixels.
	 * Clamped to the renderer's minimum and 1. Output dimensions are unaffected by this fraction.
	 */
	UPROPERTY(EditAnywhere, Category = "SceneCaptureToolset")
	float ScreenPercentage = 1.0f;

	/**
	 * Sub-mode for VisualizeNanite, VisualizeVirtualShadowMap, VisualizeSubstrate or VisualizeMegaLights.
	 * Empty selects the default listed by DescribeMode. Invalid names raise a script error.
	 * Ignored with a warning for other modes.
	 */
	UPROPERTY(EditAnywhere, Category = "SceneCaptureToolset")
	FString VisualizationSubMode;
};

/** Render or readback path used to produce an image. */
UENUM()
enum class ESceneCapturePath : uint8
{
	Unknown,
	Offscreen,
	GameViewport,
	EditorViewport,
};

/** Provenance of a successful capture. Request timestamps do not identify the viewport's originating GPU frame. */
USTRUCT()
struct FSceneCaptureMetadata
{
	GENERATED_BODY()

	UPROPERTY()
	ESceneCapturePath Path = ESceneCapturePath::Unknown;

	UPROPERTY()
	FSceneCaptureWorldInfo World;

	/** Supplied offscreen camera or the actual observed rendered viewport camera. Unset when unknown. */
	UPROPERTY()
	TOptional<FSceneCaptureCamera> Camera;

	/** Camera source description. Empty when unknown. */
	UPROPERTY()
	FString ViewSource;

	/** Canonical offscreen mode name. Empty for viewport readback. */
	UPROPERTY()
	FString Mode;

	/** Resolved sub-mode. Empty for modes without sub-modes and for viewport readback. */
	UPROPERTY()
	FString VisualizationSubMode;

	/** Resolution fraction configured for the offscreen renderer. Unset for viewport readback. */
	UPROPERTY()
	TOptional<float> ScreenPercentage;

	/** Source framebuffer dimensions when known; zero otherwise. */
	UPROPERTY()
	FIntPoint SourceDimensions = FIntPoint::ZeroValue;

	/** Effective camera rectangle in source framebuffer coordinates. */
	UPROPERTY()
	FIntPoint ViewRectMin = FIntPoint::ZeroValue;

	UPROPERTY()
	FIntPoint ViewRectMax = FIntPoint::ZeroValue;

	/** Game-thread frame counter at submission/readback, not a GPU frame or profiling correlation ID. */
	UPROPERTY()
	int64 RequestFrameNumber = 0;

	/** World time at submission/readback. */
	UPROPERTY()
	double WorldTimeSeconds = 0.0;
};

/**
 * Captured image and metadata. Failed tool calls raise a script error and return
 * a default result with empty Image.Data.
 */
USTRUCT()
struct FSceneCaptureResult
{
	GENERATED_BODY()

	/** The captured image, PNG-encoded. Empty when the capture failed. */
	UPROPERTY()
	FToolsetImage Image;

	/** Output image width in pixels, after any resolution clamp. Zero on failure. */
	UPROPERTY()
	int32 Width = 0;

	/** Output image height in pixels, after any resolution clamp. Zero on failure. */
	UPROPERTY()
	int32 Height = 0;

	UPROPERTY()
	FSceneCaptureMetadata Metadata;

	/** Optional grid and actor-label metadata for annotated viewport captures. */
	UPROPERTY()
	TOptional<FViewportAnnotations> Annotations;

	/** Adjustments such as resolution clamps. Empty on failure along with the rest of the result. */
	UPROPERTY()
	TArray<FString> Warnings;
};

/**
 * Captures what a world or viewport shows, as video or still images: records the Game/PIE viewport or any editor
 * viewport to an MP4, takes viewport screenshots, and renders offscreen diagnostic views of a world.
 */
UCLASS(MinimalAPI)
class USceneCaptureToolset : public UToolsetDefinition
{
	GENERATED_BODY()

public:
	/**
	 * Renders offscreen from the given world and camera using the specified mode.
	 * Use ListModes for names available in this build and session; DescribeMode supplies interpretation
	 * and sub-modes. Unknown or unavailable modes raise a script error. Mode names are case-sensitive.
	 *
	 * Availability does not validate scene content or every pass prerequisite.
	 * Uses world post-process volumes, with no temporal history or camera-specific post-process overrides.
	 * This is not a live viewport screenshot.
	 * PNG output is an opaque, display-encoded 8-bit visualization, not a raw or HDR buffer export.
	 * Capture timings are not representative game-frame timings.
	 *
	 * @param World    A world from ListWorlds.
	 * @param Camera   Snapshot from ListViews or a caller-constructed view.
	 * @param Mode     Which mode to capture; use ListModes to enumerate valid values.
	 * @param Options  Resolution and diagnostic options. Supply all schema-required fields.
	 * @return Image, actual dimensions, request metadata and adjustment warnings. Empty Image.Data on failure.
	 */
	UFUNCTION(meta = (AIRuntimeCallable, AIAccessMode = "Read"), Category = "SceneCaptureToolset")
	static SCENECAPTURETOOLSET_API FSceneCaptureResult Capture(
		UWorld* World,
		const FSceneCaptureCamera& Camera,
		const FString& Mode,
		const FSceneCaptureOptions& Options);

	/**
	 * Captures the current Game or PIE viewport as Slate draws it, with UMG and any other UI over the viewport, such as the recording border.
	 * In PIE it redraws the viewport, including its debug canvas (showdebug, stat text), and the window that holds it.
	 * If the window redraw fails, the image shows the scene only, without UI or debug text, with a warning.
	 * Metadata records the world and request time, not the originating GPU frame, camera, mode or internal resolution.
	 * Use this function for PIE gameplay captures instead of CaptureEditorViewport.
	 * Output is an opaque 8-bit PNG, not a raw or HDR buffer export.
	 * PQ/scRGB HDR uses the engine screenshot decoder and sRGB8 image conversion.
	 * Conversion clips highlights and out-of-gamut channels without an additional tone curve.
	 * A warning identifies this conversion.
	 * Other HDR output encodings are rejected.
	 *
	 * Raises a script error if the host cannot render, or if no initialized, readable Game/PIE framebuffer is available.
	 *
	 * @param World          An optional PIE or Game world from ListWorlds. Unset resolves world automatically.
	 * @param MaxResolution  Longest edge of the returned image, in pixels. Larger viewports are scaled down to fit, keeping their aspect ratio.
	 *                       Must be greater than zero, and is capped by the toolset's configured maximum resolution (reported in Warnings).
	 * @return Image, dimensions and readback metadata. Empty Image.Data on failure.
	 */
	UFUNCTION(meta = (AIRuntimeCallable, AIAccessMode = "Read"), Category = "SceneCaptureToolset")
	static SCENECAPTURETOOLSET_API FSceneCaptureResult CaptureGameViewport(UWorld* World = nullptr, int32 MaxResolution = 1024);

	/**
	 * Lists canonical names of modes that can capture in this build and session. Aliases are not listed separately.
	 * Availability reflects capture-path, build, session and project prerequisites, not scene content.
	 * Buffer-visualization targets incompatible with the capture output format are omitted.
	 * @param bIncludeUnavailable  Also list modes this build or session cannot capture, with bAvailable false and UnavailableReason set.
	 * @return One entry per mode.
	 */
	UFUNCTION(meta = (AIRuntimeCallable, AIAccessMode = "Read"), Category = "SceneCaptureToolset")
	static SCENECAPTURETOOLSET_API TArray<FSceneCaptureMode> ListModes(bool bIncludeUnavailable = false);

	/**
	 * Describes a mode's purpose, interpretation, limits, registered sub-modes and default.
	 * Accepts the same names and aliases as Capture. Unknown names raise a script error.
	 * Availability covers capture-path and session prerequisites, not per-world content or pass activation.
	 */
	UFUNCTION(meta = (AIRuntimeCallable, AIAccessMode = "Read"), Category = "SceneCaptureToolset")
	static SCENECAPTURETOOLSET_API FSceneCaptureModeDetails DescribeMode(const FString& Mode);

	/**
	 * Lists Editor, PIE and Game worlds in the engine's world contexts, including non-renderable worlds.
	 * @return World references and basic capture prerequisites. Check bCanCapture before capturing.
	 */
	UFUNCTION(meta = (AIRuntimeCallable, AIAccessMode = "Read"), Category = "SceneCaptureToolset")
	static SCENECAPTURETOOLSET_API TArray<FSceneCaptureWorldInfo> ListWorlds();

	/**
	 * Snapshots actors with active camera components and player camera managers in the given world.
	 * Preserves custom perspective near planes and explicitly configured orthographic clip planes.
	 * A player view whose transform, active lens and clipping match a listed view marks that entry as a player view instead of adding one.
	 * Lists player views first, then the remaining actor cameras.
	 * Returns empty when no views exist; an invalid world raises a script error.
	 * @param World  A world from ListWorlds.
	 * @return One entry per capturable view; Camera is ready to pass to Capture.
	 */
	UFUNCTION(meta = (AIRuntimeCallable, AIAccessMode = "Read"), Category = "SceneCaptureToolset")
	static SCENECAPTURETOOLSET_API TArray<FSceneCaptureCameraInfo> ListViews(UWorld* World);

	/**
	 * Starts recording a viewport to an MP4 as the user sees it and returns at once; StopViewportRecording finishes
	 * it. One recording runs at a time, and it also ends on its own at MaxDurationSeconds or when the viewport goes
	 * away. The red border at the frame edges is the recording indicator, not scene content.
	 *
	 * @param Options  What to record and how.
	 * @return The recording's id and output size.
	 */
	UFUNCTION(meta = (AIRuntimeCallable, AIAccessMode = "Execute"), Category = "SceneCaptureToolset")
	static SCENECAPTURETOOLSET_API FSceneCaptureRecordingStatus StartViewportRecording(const FSceneCaptureRecordingOptions& Options);

	/**
	 * Stops a recording and completes once its file is finalized. A recording that already ended returns its result.
	 *
	 * @param RecordingId  An id from StartViewportRecording or ListViewportRecordings.
	 */
	UFUNCTION(meta = (AIRuntimeCallable, AIAccessMode = "Execute"), Category = "SceneCaptureToolset")
	static SCENECAPTURETOOLSET_API UToolCallAsyncResultSceneCaptureRecording* StopViewportRecording(const FGuid& RecordingId);

	/**
	 * Records a viewport for DurationSeconds, then completes with the finalized file. Canceling the call stops the
	 * recording early and keeps the file.
	 *
	 * @param Options          What to record and how; DurationSeconds replaces its MaxDurationSeconds.
	 * @param DurationSeconds  How long to record.
	 */
	UFUNCTION(meta = (AIRuntimeCallable, AIAccessMode = "Execute"), Category = "SceneCaptureToolset")
	static SCENECAPTURETOOLSET_API UToolCallAsyncResultSceneCaptureRecording* RecordViewport(const FSceneCaptureRecordingOptions& Options, float DurationSeconds);

	/** Lists this session's viewport recordings, including the active one. */
	UFUNCTION(meta = (AIRuntimeCallable, AIAccessMode = "Read"), Category = "SceneCaptureToolset")
	static SCENECAPTURETOOLSET_API TArray<FSceneCaptureRecordingStatus> ListViewportRecordings();

#if WITH_EDITOR
	/**
	 * Lists the open level and asset editor viewports, with ids to pass as Options.ViewportId or to
	 * CaptureEditorViewport. Only a viewport with bIsVisible set presents frames, so ask the user to bring any other
	 * to the front first.
	 */
	UFUNCTION(meta = (AICallable, AIAccessMode = "Read"), Category = "SceneCaptureToolset")
	static SCENECAPTURETOOLSET_API TArray<FSceneCaptureEditorViewport> ListEditorViewports();

	/**
	 * Redraws and captures an editor viewport with its view and post-process state: a level viewport or an asset
	 * editor viewport such as the Static Mesh or Skeletal Mesh Editor's.
	 * During possessed PIE, this captures the editor world. Use CaptureGameViewport for PIE gameplay captures.
	 * Restores camera and show flags on return; temporal history may advance or be affected by camera overrides.
	 * Asymmetric projections return the image with a warning and no camera snapshot or image FOV.
	 * Raises a script error for an unavailable/unreadable viewport or unsupported HDR encoding.
	 *
	 * @param CaptureTransform  Optional temporary view pose. Axis-aligned orthographic views retain their fixed orientation.
	 * @param Annotations       Optional world grid and actor labels, with matching metadata.
	 * @param bShowUI           False suppresses transform widgets and selection overlays; true preserves current flags.
	 * @param ViewportId        Optional id from ListEditorViewports. Unset captures the active level viewport.
	 * @return Image, dimensions, observed camera, annotation metadata and warnings. Empty Image.Data on failure.
	 *         Opaque PNG; PQ/scRGB HDR is converted to sRGB8 with out-of-range channels clipped.
	 */
	UFUNCTION(meta = (AICallable, AIAccessMode = "Read"), Category = "SceneCaptureToolset")
	static SCENECAPTURETOOLSET_API FSceneCaptureResult CaptureEditorViewport(
		TOptional<FTransform> CaptureTransform,
		TOptional<FViewportAnnotationConfig> Annotations,
		bool bShowUI = false,
		const FGuid& ViewportId = FGuid());

	/**
	 * Snapshots a level editor viewport's world, camera and clipping planes: ViewportId's, or the active one.
	 * Asset editor viewports are refused, since Capture cannot render their preview worlds.
	 * Pass World and Camera to Capture. Match SourceDimensions' aspect ratio to retain framing;
	 * letterboxing is excluded. The snapshot does not follow viewport movement.
	 * Requires an interactive editor session and an active level viewport.
	 * Raises a script error if the viewport is unavailable, has zero size or uses an unsupported projection.
	 */
	UFUNCTION(meta = (AICallable, AIAccessMode = "Read"), Category = "SceneCaptureToolset")
	static SCENECAPTURETOOLSET_API FSceneCaptureCameraInfo GetActiveEditorView(const FGuid& ViewportId = FGuid());

	/**
	 * Captures the active editor camera offscreen using the requested mode, without changing the viewport.
	 * Repeated calls follow viewport movement; use GetActiveEditorView plus Capture for a fixed camera.
	 * Mode, Options, output format and rendering limits are the same as Capture.
	 * Does not reproduce temporal history, editor overlays or camera-specific post-processing.
	 * This is not a viewport screenshot. Use DescribeMode for diagnostic guidance.
	 * Raises a script error if no active editor level viewport is available.
	 */
	UFUNCTION(meta = (AICallable, AIAccessMode = "Read"), Category = "SceneCaptureToolset")
	static SCENECAPTURETOOLSET_API FSceneCaptureResult CaptureActiveEditorView(const FString& Mode, const FSceneCaptureOptions& Options);
#endif

private:
	/** Returns BGRA pixels and effective dimensions, or empty pixels after a script error. */
	static TArray<FColor> CaptureModePixels(
		UWorld* World,
		const FSceneCaptureCamera& Camera,
		const FString& Mode,
		const FSceneCaptureOptions& Options,
		FIntPoint& OutSize,
		FSceneCaptureMetadata& OutMetadata,
		TArray<FString>& OutWarnings);

	/** Returns framebuffer pixels scaled down to fit MaxResolution, and their size, or empty pixels after a script error. */
	static TArray<FColor> CaptureGameViewportPixels(
		UWorld* World,
		int32 MaxResolution,
		FIntPoint& OutSize,
		TArray<FString>& OutWarnings);
};
