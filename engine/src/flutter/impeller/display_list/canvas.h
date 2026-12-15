// Copyright 2013 The Flutter Authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#ifndef FLUTTER_IMPELLER_DISPLAY_LIST_CANVAS_H_
#define FLUTTER_IMPELLER_DISPLAY_LIST_CANVAS_H_

#include <deque>
#include <functional>
#include <memory>
#include <optional>
#include <utility>
#include <vector>

#include "flutter/display_list/effects/dl_image_filter.h"
#include "flutter/display_list/geometry/dl_path.h"
#include "impeller/core/sampler_descriptor.h"
#include "impeller/display_list/backdrop_graph.h"
#include "impeller/display_list/paint.h"
#include "impeller/entity/contents/atlas_contents.h"
#include "impeller/entity/contents/backdrop_surface_contents.h"
#include "impeller/entity/contents/clip_contents.h"
#include "impeller/entity/contents/solid_rrect_like_blur_contents.h"
#include "impeller/entity/contents/text_contents.h"
#include "impeller/entity/contents/uber_sdf_parameters.h"
#include "impeller/entity/contents/window_surface_contents.h"
#include "impeller/entity/entity.h"
#include "impeller/entity/entity_pass_clip_stack.h"
#include "impeller/entity/geometry/geometry.h"
#include "impeller/entity/geometry/round_rect_geometry.h"
#include "impeller/entity/geometry/round_superellipse_geometry.h"
#include "impeller/entity/geometry/vertices_geometry.h"
#include "impeller/entity/inline_pass_context.h"
#include "impeller/geometry/arc.h"
#include "impeller/geometry/matrix.h"
#include "impeller/geometry/point.h"
#include "impeller/geometry/round_rect.h"
#include "impeller/geometry/vector.h"
#include "impeller/renderer/snapshot.h"
#include "impeller/typographer/text_frame.h"

namespace impeller {

struct BackdropData {
  size_t backdrop_count = 0;
  bool all_filters_equal = true;
  bool backdrop_count_consumed = false;
  std::shared_ptr<Texture> texture_slot;
  // A single snapshot of the backdrop filter that is used when there are
  // multiple backdrops that share an identical filter.
  std::optional<Snapshot> shared_filter_snapshot;
  std::shared_ptr<flutter::DlImageFilter> last_backdrop;
  // The union of the coverage bounding boxes for all backdrop filters
  // that share this backdrop_id.
  Rect coverage_union;
};

struct PendingBackdropComposite {
  Entity fallback_entity;
  std::shared_ptr<TextureContents> backdrop_contents;
  std::optional<Snapshot> scene_snapshot;
  std::optional<Scalar> alpha_threshold;
  Rect coverage;
  IRect32 scissor;
};

struct DeferredRRectClip {
  ClipContents contents;
  uint32_t clip_depth = 0u;
  std::optional<IRect32> cover_scissor;
  BackdropSurfaceContents::AnalyticRRect analytic_clip;
};

struct CanvasStackEntry {
  struct WindowState {
    flutter::DlWindowSurfaceFilter::Style style;
    Matrix transform;
    WindowSurfaceContents::Input backdrop;
    Scalar threshold = 0;
    Scalar opacity = 1;
    bool drawn = false;
  };
  std::shared_ptr<WindowState> window;
  Matrix transform;
  uint32_t clip_depth = 0u;
  size_t clip_height = 0u;
  // The number of clips tracked for this canvas stack entry.
  size_t num_clips = 0u;
  Scalar distributed_opacity = 1.0f;
  Entity::RenderingMode rendering_mode = Entity::RenderingMode::kDirect;
  // Whether all entities in the current save should be skipped.
  bool skipping = false;
  // Whether subpass coverage was rounded out to pixel coverage, or if false
  // truncated.
  bool did_round_out = false;
  // Root rounded clips and direct backdrops may wait for the first compatible
  // external texture. The eventual physical plan either consumes both in one
  // composite or flushes these exact fallback entities before any draw whose
  // ordering depends on them.
  std::shared_ptr<PendingBackdropComposite> pending_backdrop_composite;
  std::shared_ptr<DeferredRRectClip> deferred_rrect_clip;
};

enum class PointStyle {
  /// @brief Points are drawn as squares.
  kRound,

  /// @brief Points are drawn as circles.
  kSquare,
};

/// Controls the behavior of the source rectangle given to DrawImageRect.
enum class SourceRectConstraint {
  /// @brief Faster, but may sample outside the bounds of the source rectangle.
  kFast,

  /// @brief Sample only within the source rectangle. May be slower.
  kStrict,
};

/// Specifies how much to trust the bounds rectangle provided for a list
/// of contents. Used by both |EntityPass| and |Canvas::SaveLayer|.
enum class ContentBoundsPromise {
  /// @brief The caller makes no claims related to the size of the bounds.
  kUnknown,

  /// @brief The caller claims the bounds are a reasonably tight estimate
  ///        of the coverage of the contents and should contain all of the
  ///        contents.
  kContainsContents,

  /// @brief The caller claims the bounds are a subset of an estimate of
  ///        the reasonably tight bounds but likely clips off some of the
  ///        contents.
  kMayClipContents,
};

class LazyRenderingConfig {
 public:
  LazyRenderingConfig(ContentContext& renderer,
                      std::unique_ptr<EntityPassTarget> p_entity_pass_target,
                      bool preserve_depth_stencil_between_passes = false);

  LazyRenderingConfig(LazyRenderingConfig&&) = default;

  /// Whether or not the clear color texture can still be updated.
  bool IsApplyingClearColor() const;

  EntityPassTarget* GetEntityPassTarget() const;

  InlinePassContext* GetInlinePassContext() const;

 private:
  std::unique_ptr<EntityPassTarget> entity_pass_target_;
  std::unique_ptr<InlinePassContext> inline_pass_context_;
};

class Canvas {
 public:
  static constexpr uint32_t kMaxDepth = 1 << 24;

  Canvas(ContentContext& renderer,
         const RenderTarget& render_target,
         bool is_onscreen,
         bool requires_readback);

  explicit Canvas(ContentContext& renderer,
                  const RenderTarget& render_target,
                  bool is_onscreen,
                  bool requires_readback,
                  Rect cull_rect);

  explicit Canvas(ContentContext& renderer,
                  const RenderTarget& render_target,
                  bool is_onscreen,
                  bool requires_readback,
                  IRect32 cull_rect);

  ~Canvas();

  /// @brief Update the backdrop data used to group together backdrop filters
  ///        within the same layer
  void SetBackdropData(std::unordered_map<int64_t, BackdropData> backdrop_data,
                       size_t backdrop_count,
                       BackdropEpochPlan backdrop_epoch_plan = {});

  const std::unordered_map<int64_t, BackdropData>& GetBackdropData() const {
    return backdrop_data_;
  }

  /// @brief Return the culling bounds of the current render target, or nullopt
  ///        if there is no coverage.
  std::optional<Rect> GetLocalCoverageLimit() const;

  void Save(uint32_t total_content_depth = kMaxDepth);

  void SaveLayer(
      const Paint& paint,
      std::optional<Rect> bounds = std::nullopt,
      const flutter::DlImageFilter* backdrop_filter = nullptr,
      ContentBoundsPromise bounds_promise = ContentBoundsPromise::kUnknown,
      uint32_t total_content_depth = kMaxDepth,
      bool can_distribute_opacity = false,
      std::optional<int64_t> backdrop_id = std::nullopt,
      bool content_is_single_sample_compatible = false);

  bool Restore();

  size_t GetSaveCount() const;

  void RestoreToCount(size_t count);

  const Matrix& GetCurrentTransform() const;

  /// The transform the current pass's entities are drawn with: the current
  /// transform, relative to the pass's origin.
  Matrix GetCurrentPassTransform() const;

  /// The target draws land in now: the root target, or the offscreen of the
  /// innermost save layer that has one.
  const RenderTarget* GetCurrentPassRenderTarget() const;

  void ResetTransform();

  void Transform(const Matrix& transform);

  void Concat(const Matrix& transform);

  void PreConcat(const Matrix& transform);

  void Translate(const Vector3& offset);

  void Scale(const Vector2& scale);

  void Scale(const Vector3& scale);

  void Skew(Scalar sx, Scalar sy);

  void Rotate(Radians radians);

  void DrawPath(const flutter::DlPath& path, const Paint& paint);

  void DrawPaint(const Paint& paint);

  void DrawLine(const Point& p0,
                const Point& p1,
                const Paint& paint,
                bool reuse_depth = false);

  void DrawDashedLine(const Point& p0,
                      const Point& p1,
                      Scalar on_length,
                      Scalar off_length,
                      const Paint& paint);

  void DrawRect(const Rect& rect, const Paint& paint);

  void DrawOval(const Rect& rect, const Paint& paint);

  void DrawArc(const Arc& arc, const Paint& paint);

  void DrawRoundRect(const RoundRect& rect, const Paint& paint);

  void DrawDiffRoundRect(const RoundRect& outer,
                         const RoundRect& inner,
                         const Paint& paint);

  void DrawRoundSuperellipse(const RoundSuperellipse& rse, const Paint& paint);

  void DrawCircle(const Point& center, Scalar radius, const Paint& paint);

  void DrawPoints(const Point points[],
                  uint32_t count,
                  Scalar radius,
                  const Paint& paint,
                  PointStyle point_style);

  void DrawImage(const std::shared_ptr<Texture>& image,
                 Point offset,
                 const Paint& paint,
                 const SamplerDescriptor& sampler = {});

  void DrawImageRect(
      const std::shared_ptr<Texture>& image,
      Rect source,
      Rect dest,
      const Paint& paint,
      const SamplerDescriptor& sampler = {},
      SourceRectConstraint src_rect_constraint = SourceRectConstraint::kFast,
      bool is_external_texture = false);

  void DrawTextFrame(const std::shared_ptr<TextFrame>& text_frame,
                     Point position,
                     const Paint& paint);

  void DrawVertices(const std::shared_ptr<VerticesGeometry>& vertices,
                    BlendMode blend_mode,
                    const Paint& paint);

  void DrawAtlas(const std::shared_ptr<AtlasContents>& atlas_contents,
                 const Paint& paint);

  void ClipGeometry(const Geometry& geometry,
                    Entity::ClipOperation clip_op,
                    bool is_aa = true,
                    std::optional<BackdropSurfaceContents::AnalyticRRect>
                        analytic_round_rect = std::nullopt);

  /// False when ending the replay failed (the final pass, its readback
  /// blit, mipmaps or the flush); failed nested passes are counted on the
  /// ContentContext (`GetPassFailures`).
  bool EndReplay();

  uint64_t GetOpDepth() const { return current_depth_; }

  uint64_t GetMaxOpDepth() const { return transform_stack_.back().clip_depth; }

  struct SaveLayerState {
    struct AlphaThresholdBackdrop {
      Entity entity;
      std::shared_ptr<TextureContents> contents;
      Scalar threshold = 0.0f;
    };

    Paint paint;
    Rect coverage;
    bool has_backdrop_filter = false;
    std::optional<AlphaThresholdBackdrop> alpha_threshold_backdrop;
    // A pooled target may include unused padding. Restore and read only the
    // exact region so allocation granularity cannot expand the visible layer.
    std::optional<ISize> texture_region;
    std::shared_ptr<CanvasStackEntry::WindowState> window;
  };

  // Visible for testing.
  const RenderPass& GetRenderPassForTesting() const {
    return GetCurrentRenderPass();
  }
  bool RequiresReadback() const { return requires_readback_; }

  // Whether the current device has the capabilities to blit an offscreen
  // texture into the onscreen.
  //
  // This requires the availibility of the blit framebuffer command, but is
  // disabled for GLES. A simple glBlitFramebuffer does not support resolving
  // different sample counts which may be present in GLES when using MSAA.
  //
  // Visible for testing.
  bool SupportsBlitToOnscreen() const;

  /// For picture snapshots we need addition steps to verify that final mipmaps
  /// are generated.
  bool EnsureFinalMipmapGeneration() const;

  /// Returns true if the paint is compatible with SDF rendering.
  ///
  static bool IsCompatibleWithSDFRendering(const Paint& paint,
                                           const Matrix& transform = Matrix());

 private:
  std::shared_ptr<PendingBackdropComposite>* FindPendingBackdropComposite();

  std::shared_ptr<DeferredRRectClip>* FindDeferredRRectClip();

  void FlushDeferredRRectClip();

  void FlushPendingBackdropComposite();

  bool TryBackdropSurfaceComposite(
      Entity& surface_entity,
      const std::shared_ptr<TextureContents>& surface_contents);

  std::optional<uint32_t> ClaimBackdropEpoch(
      const Rect& write_region,
      const flutter::DlImageFilter& backdrop_filter);

  class BlurShape {
   public:
    virtual ~BlurShape() = default;
    virtual Rect GetBounds() const = 0;
    virtual std::shared_ptr<SolidBlurContents> BuildBlurContent(
        Sigma sigma) = 0;
    virtual const Geometry& BuildDrawGeometry() = 0;
  };
  class RRectBlurShape;
  class RSuperellipseBlurShape;
  class PathBlurShape;

  ContentContext& renderer_;
  RenderTarget render_target_;
  const bool is_onscreen_;
  bool requires_readback_;
  EntityPassClipStack clip_coverage_stack_;

  std::deque<CanvasStackEntry> transform_stack_;
  std::optional<Rect> initial_cull_rect_;
  std::vector<LazyRenderingConfig> render_passes_;
  std::vector<SaveLayerState> save_layer_state_;

  /// Backdrop layers identified by an optional backdrop id.
  ///
  /// This is not the same as the [backdrop_count_] below as not
  /// all backdrop filters will have an identified backdrop id. The
  /// backdrop_count_ is also mutated during rendering.
  std::unordered_map<int64_t, BackdropData> backdrop_data_;

  /// Region-sensitive scene-color dependencies collected before rendering.
  /// Physical scheduling may consume this without rediscovering relationships
  /// from already-lowered entities.
  BackdropEpochPlan backdrop_epoch_plan_;
  BackdropEpochCursor backdrop_epoch_cursor_;
  std::optional<uint32_t> active_backdrop_epoch_;
  std::shared_ptr<Texture> active_backdrop_epoch_texture_;

  /// The remaining number of backdrop filters.
  ///
  /// This value is decremented while rendering. When it reaches 0, then
  /// the FlipBackdrop can use the onscreen render target instead of
  /// another offscreen.
  ///
  /// This optimization is disabled on devices that do not support framebuffer
  /// fetch (iOS Simulator and certain OpenGLES devices).
  size_t backdrop_count_ = 0u;

  // All geometry objects created for regular draws can be stack allocated,
  // but clip geometries must be cached for record/replay for backdrop filters
  // and so must be kept alive longer.
  std::vector<std::unique_ptr<Geometry>> clip_geometry_;

  uint64_t current_depth_ = 0u;

  Point GetGlobalPassPosition() const;

  // The exact size of the current pass when its allocation is padded.
  std::optional<ISize> GetCurrentPassTextureRegion() const;

  // Whether a clip with this pass-local coverage limits the root pass to the
  // damage of a partial repaint (see ContentContext::SetFrameRepaintBounds).
  bool IsFrameRepaintClip(const Rect& clip_coverage,
                          Entity::ClipOperation clip_op) const;

  // clip depth of the previous save or 0.
  size_t GetClipHeightFloor() const;

  /// @brief Whether all entites should be skipped until a corresponding
  ///        restore.
  bool IsSkipping() const;

  /// The current stack entry was saved while skipping.
  bool EntrySkips() const;

  /// @brief Skip all rendering/clipping entities until next restore.
  void SkipUntilMatchingRestore(size_t total_content_depth);

  void SetupRenderPass();

  /// @brief  Ends the current render pass, saving the result as a texture, and
  ///         thenrestart it with the backdrop cleared to the previous contents.
  ///
  /// The returned texture is used as the input for backdrop filters and
  /// emulated advanced blends. Returns nullptr if there was a validation
  /// failure.
  ///
  /// [should_remove_texture] defaults to false. If true, the render target
  /// texture is removed from the entity pass target. This allows the texture to
  /// be cached by the canvas dispatcher for usage in the backdrop filter reuse
  /// mechanism.
  ///
  /// [should_use_onscreen] defaults to false. If true, the results are flipped
  /// to the onscreen render target. This will set requires_readback_ to false.
  /// This action is only safe to perform when there are no more backdrop
  /// filters or advanced blends, or no more backdrop filters and the device
  /// supports framebuffer fetch.
  std::shared_ptr<Texture> FlipBackdrop(Point global_pass_position,
                                        bool should_remove_texture = false,
                                        bool should_use_onscreen = false,
                                        bool post_depth_increment = false);

  bool BlitToOnscreen(bool is_onscreen = false);

  size_t GetClipHeight() const;

  void Initialize(std::optional<Rect> cull_rect);

  void Reset();

  void AddRenderEntityWithFiltersToCurrentPass(
      Entity& entity,
      const Geometry* geometry,
      const Paint& paint,
      bool reuse_depth = false,
      std::shared_ptr<Contents> override_contents = nullptr);

  /// @brief  Adds a rendering entity using the UberSDF pipeline
  ///         to the current render pass.
  ///
  /// @param  paint            The paint style to apply.
  /// @param  params           The SDF parameters for the shape.
  /// @param  reuse_depth       Whether to reuse the current depth value or
  ///                          allocate a new depth layer.
  /// @param  shape_transform  An optional transform applied to the shape
  ///                          relative to the current canvas transform.
  void AddRenderSDFEntityToCurrentPass(
      const Paint& paint,
      UberSDFParameters params,
      bool reuse_depth = false,
      const std::optional<Matrix>& shape_transform = std::nullopt);

  void AddRenderEntityToCurrentPass(
      Entity& entity,
      bool reuse_depth = false,
      std::shared_ptr<TextureContents> texture_contents = nullptr);

  /// Returns true if this operation is consistent with a DrawShadow-like
  /// operation.
  static bool IsShadowBlurDrawOperation(const Paint& paint);

  bool AttemptDrawLineSDF(const Point& p0,
                          const Point& p1,
                          const Paint& paint,
                          bool reuse_depth);

  bool AttemptDrawAntialiasedCircle(const Point& center,
                                    Scalar radius,
                                    const Paint& paint);

  /// Returns the radius common to both width and height of all corners,
  /// or -1 if the radii are not uniform.
  static Scalar GetCommonRRectLikeRadius(const RoundingRadii& radii);

  bool AttemptDrawBlurredPathSource(const PathSource& source,
                                    const Paint& paint);

  bool AttemptDrawBlurredRRect(const RoundRect& round_rect, const Paint& paint);

  bool AttemptDrawBlurredRSuperellipse(const RoundSuperellipse& rse,
                                       const Paint& paint);

  bool AttemptDrawBlur(BlurShape& shape, const Paint& paint);

  /// For simple DrawImageRect calls, optimize any draws with a color filter
  /// into the corresponding atlas draw.
  ///
  /// Returns whether not the optimization was applied.
  bool AttemptColorFilterOptimization(const std::shared_ptr<Texture>& image,
                                      Rect source,
                                      Rect dest,
                                      const Paint& paint,
                                      const SamplerDescriptor& sampler,
                                      SourceRectConstraint src_rect_constraint);

  bool AttemptBlurredTextOptimization(
      const std::shared_ptr<TextFrame>& text_frame,
      const std::shared_ptr<TextContents>& text_contents,
      Entity& entity,
      const Paint& paint);

  RenderPass& GetCurrentRenderPass() const;

  /// The current pass, null when it failed to begin (already recorded as a
  /// pass failure).
  RenderPass* CurrentRenderPassOrNull() const;

  /// A pass of this replay failed (or one nested in it): from then on the
  /// replay draws nothing and only unwinds its stacks.
  bool ReplayFailed() const;

  uint64_t replay_failures_ = 0u;
  bool cache_frame_open_ = false;

  Canvas(const Canvas&) = delete;

  Canvas& operator=(const Canvas&) = delete;
};

}  // namespace impeller

#endif  // FLUTTER_IMPELLER_DISPLAY_LIST_CANVAS_H_
