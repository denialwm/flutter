// Copyright 2013 The Flutter Authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "flutter/shell/platform/embedder/embedder_external_view_embedder.h"
#include "flutter/shell/platform/embedder/embedder_external_texture_resolver.h"

#include <algorithm>
#include <cassert>
#include <cctype>
#include <cstdlib>
#include <iomanip>
#include <sstream>
#include <string>
#include <unordered_set>
#include <utility>

#include "flutter/common/constants.h"
#include "flutter/display_list/dl_text.h"
#include "flutter/display_list/effects/image_filters/dl_blur_image_filter.h"
#include "flutter/display_list/effects/image_filters/dl_glass_image_filter.h"
#include "flutter/display_list/geometry/dl_path_builder.h"
#include "flutter/display_list/utils/dl_receiver_utils.h"
#include "flutter/flow/diff_context.h"
#include "flutter/shell/platform/embedder/embedder_layers.h"
#include "flutter/shell/platform/embedder/embedder_render_target.h"
#include "third_party/skia/include/gpu/ganesh/GrDirectContext.h"

#ifdef IMPELLER_SUPPORTS_RENDERING
#include "impeller/core/denial_live_textures.h"          // nogncheck
#include "impeller/core/texture_descriptor.h"            // nogncheck
#include "impeller/display_list/dl_dispatcher.h"         // nogncheck
#include "impeller/display_list/dl_image_impeller.h"     // nogncheck
#include "impeller/display_list/static_picture_cache.h"  // nogncheck
#include "impeller/geometry/round_superellipse.h"        // nogncheck
#include "impeller/renderer/capabilities.h"              // nogncheck
#include "impeller/renderer/render_target.h"             // nogncheck
#include "impeller/tessellator/path_tessellator.h"       // nogncheck
#ifdef SHELL_ENABLE_GL
#include "impeller/renderer/backend/gles/context_gles.h"  // nogncheck
#include "impeller/renderer/backend/gles/texture_gles.h"  // nogncheck
#endif                                                    // SHELL_ENABLE_GL
#ifdef SHELL_ENABLE_VULKAN
#include "impeller/renderer/backend/vulkan/texture_source_vk.h"  // nogncheck
#include "impeller/renderer/backend/vulkan/texture_vk.h"         // nogncheck
#endif  // SHELL_ENABLE_VULKAN
#endif  // IMPELLER_SUPPORTS_RENDERING

namespace flutter {

static const auto kRootViewIdentifier = EmbedderExternalView::ViewIdentifier{};

static bool DenialEnvFlagEnabled(const char* name, const char* fallback = nullptr) {
  const char* value = std::getenv(name);
  if (value == nullptr && fallback != nullptr) {
    value = std::getenv(fallback);
  }
  if (value == nullptr) {
    return false;
  }
  std::string flag(value);
  const auto first = flag.find_first_not_of(" \t\n\r\f\v");
  if (first == std::string::npos) {
    return false;
  }
  flag = flag.substr(first, flag.find_last_not_of(" \t\n\r\f\v") - first + 1);
  for (char& c : flag) {
    c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
  }
  return flag == "1" || flag == "true" || flag == "yes" || flag == "on";
}

// Matches deniald's DENIAL_RENDER_AUDIT flag: the canonical name wins over
// the legacy DENIA_ spelling; 1, true, yes or on, trimmed, any case.
static bool DenialRenderAuditRequested() {
  return DenialEnvFlagEnabled("DENIAL_RENDER_AUDIT", "DENIA_RENDER_AUDIT");
}

static bool DenialDlOpAuditRequested() {
  return DenialEnvFlagEnabled("DENIAL_DL_OP_AUDIT");
}

// Cut identifiers never collide with Dart platform view identifiers.
static constexpr int64_t kDenialCutBase = int64_t{1} << 40;

// Texture-only frames of one tree that are drawn directly before a layered
// build. A build records and renders every changed slice, which only pays off
// once the tree has stopped changing; a shorter streak would build between
// the frames of an animation.
static constexpr uint32_t kDenialLayeredBuildStreak = 4;

namespace {

// The scene carries 3x3 matrices: no depth in or out.
bool DenialMatrixHasDepth(const DlMatrix& m) {
  return m.m[2] != 0 || m.m[6] != 0 || m.m[8] != 0 || m.m[9] != 0 ||
         m.m[10] != 1 || m.m[11] != 0 || m.m[14] != 0;
}

// The composer draws unbounded, clamped Gaussian blur and glass backdrops;
// an alpha threshold only behind a window (`window`). Why it cannot draw
// `filter`, or nullptr.
const char* DenialFilterIneligibility(const DlImageFilter* filter,
                                      bool window) {
  if (!filter) {
    return "material without filter";
  }
  if (const DlBlurImageFilter* blur = filter->asBlur()) {
    if (blur->bounds().has_value() || blur->tile_mode() != DlTileMode::kClamp) {
      return "bounded or non-clamp blur";
    }
    return !window && blur->backdrop_alpha_threshold() >= 0.0f
               ? "thresholded blur"
               : nullptr;
  }
  if (const DlGlassImageFilter* glass = filter->asGlass()) {
    return !window && glass->backdrop_alpha_threshold() >= 0.0f
               ? "thresholded glass"
               : nullptr;
  }
  return "material filter";
}

const char* DenialMaterialIneligibility(const DenialCutEntry& entry) {
  return DenialFilterIneligibility(entry.filter.get(), false);
}

// A window's backdrop, when the composer draws it: direct client windows
// only. A composed window (children under its material) needs their
// combined alpha.
const char* DenialWindowIneligibility(const DenialCutEntry& entry) {
  if (!entry.window) {
    return "window without style";
  }
  if (!entry.window->backdrop()) {
    return nullptr;
  }
  if (!entry.window->direct_texture()) {
    return "composed window backdrop";
  }
  return DenialFilterIneligibility(entry.window->backdrop().get(), true);
}

// Why a cut keeps its frame from Denial's scene composer, or nullptr. Read
// during preroll, before any slice storage is chosen.
const char* DenialComposerIneligibility(const EmbeddedViewParams& params,
                                        const DenialCutEntry& entry) {
  switch (entry.kind) {
    case DenialCutEntry::Kind::kMaterialBegin:
      if (const char* reason = DenialMaterialIneligibility(entry)) {
        return reason;
      }
      break;
    case DenialCutEntry::Kind::kMaterialEnd:
      return nullptr;
    case DenialCutEntry::Kind::kWindowSurface:
      if (const char* reason = DenialWindowIneligibility(entry)) {
        return reason;
      }
      break;
    case DenialCutEntry::Kind::kTexture:
      break;
    case DenialCutEntry::Kind::kSliceBreak:
      return nullptr;
  }
  const MutatorsStack& mutators = params.mutatorsStack();
  for (auto it = mutators.Begin(); it != mutators.End(); ++it) {
    switch ((*it)->GetType()) {
      case MutatorType::kTransform:
        if (DenialMatrixHasDepth((*it)->GetMatrix())) {
          return "3D transform";
        }
        break;
      default:
        break;
    }
  }
  return nullptr;
}

}  // namespace

EmbedderExternalViewEmbedder::EmbedderExternalViewEmbedder(
    bool avoid_backing_store_cache,
    const CreateRenderTargetCallback& create_render_target_callback,
    const PresentCallback& present_callback)
    : avoid_backing_store_cache_(avoid_backing_store_cache),
      create_render_target_callback_(create_render_target_callback),
      present_callback_(present_callback),
      denial_layered_audit_enabled_(DenialRenderAuditRequested()),
      denial_dl_op_audit_enabled_(DenialDlOpAuditRequested()) {
  FML_DCHECK(create_render_target_callback_);
  FML_DCHECK(present_callback_);
}

bool EmbedderExternalViewEmbedder::DenialLayeredComposition() const {
  return denial_output_mode_ == DenialOutputMode::kLayeredBuild;
}

DenialOutputMode EmbedderExternalViewEmbedder::DenialBeginOutputFrame(
    int64_t flutter_view_id,
    const void* layer_tree,
    bool texture_only) {
  denial_frame_tree_ = layer_tree;
  DenialCancelTicket();
  denial_composer_pinned_ = false;
  denial_composer_ineligible_ = nullptr;
  denial_preroll_open_materials_ = 0;
  denial_slice_has_large_backdrop_ = false;
  denial_slice_split_ = false;
  denial_slice_splits_ = 0;
  denial_last_large_after_cut_ = nullptr;
  denial_last_large_depth_ = 0;
  denial_last_large_full_frame_ = false;
  if (denial_scene_composer_.has_value() &&
      flutter_view_id < kFlutterImplicitViewId) {
    denial_ticket_ = denial_scene_composer_->begin(
        denial_scene_composer_->user_data, flutter_view_id);
  }
  denial_output_mode_ =
      DenialChooseOutputMode(flutter_view_id, layer_tree, texture_only);
  if (denial_output_mode_ == DenialOutputMode::kDirect &&
      flutter_view_id < kFlutterImplicitViewId) {
    // A direct frame paints only the root slice and presents the whole
    // target, so nothing asks for its paint region: record it without the
    // rtree, which costs a search and copy per picture layer and a region
    // per frame. Layered builds keep it for slice bounds and blit rects.
    if (auto root = pending_views_.find(kRootViewIdentifier);
        root != pending_views_.end()) {
      root->second->RecordWithoutRegion();
    }
  }
  return denial_output_mode_;
}

DenialOutputMode EmbedderExternalViewEmbedder::DenialChooseOutputMode(
    int64_t flutter_view_id,
    const void* layer_tree,
    bool texture_only) {
  if (flutter_view_id >= kFlutterImplicitViewId) {
    return DenialOutputMode::kDirect;
  }
  auto& view = denial_slices_[flutter_view_id];
  view.texture_only_streak = texture_only ? view.texture_only_streak + 1 : 0;
  if (!texture_only) {
    view.unlayered_tree = nullptr;
  }
  if (texture_only && view.tree == layer_tree &&
      view.frame_size == pending_frame_size_ &&
      view.transformation == pending_surface_transformation_) {
    if (denial_ticket_ == 0) {
      return DenialOutputMode::kRecompose;
    }
    if (view.composer_ineligible != nullptr) {
      // The tree's content keeps it from the composer on every frame. With
      // lent client images the ticket stays for the engine's fallback.
      if (!denial_vulkan_fallback_) {
        DenialCancelTicket();
      }
      return DenialOutputMode::kRecompose;
    }
    if (!view.composer_engine_slots) {
      return DenialOutputMode::kRecompose;
    }
    if (view.composer_retried) {
      // A writer was refused again: compose this tree in the engine.
      if (!denial_vulkan_fallback_) {
        DenialCancelTicket();
      }
      return DenialOutputMode::kRecompose;
    }
    // A writer was refused while this tree was built: build it once more
    // into composer storage.
    view.composer_retried = true;
  } else {
    view.composer_retried = false;
  }
  // Every other frame replaces the target's pixels without the entries, so
  // they no longer describe it.
  view.tree = nullptr;
  view.entries.clear();
  if (denial_ticket_ != 0) {
    // The scene composer composes every frame from entries, so every frame
    // that is not a recomposition builds them.
    return DenialOutputMode::kLayeredBuild;
  }
  if (texture_only && layer_tree != view.unlayered_tree &&
      view.texture_only_streak >= kDenialLayeredBuildStreak) {
    return DenialOutputMode::kLayeredBuild;
  }
  return DenialOutputMode::kDirect;
}

int64_t EmbedderExternalViewEmbedder::DenialRegisterCut(
    std::unique_ptr<EmbeddedViewParams> params,
    DenialCutEntry entry) {
  const int64_t cut_id = kDenialCutBase + denial_next_cut_++;
  if (entry.kind == DenialCutEntry::Kind::kMaterialBegin) {
    ++denial_preroll_open_materials_;
  } else if (entry.kind == DenialCutEntry::Kind::kMaterialEnd &&
             denial_preroll_open_materials_ > 0) {
    --denial_preroll_open_materials_;
  }
  if (entry.kind != DenialCutEntry::Kind::kSliceBreak) {
    denial_slice_has_large_backdrop_ = false;
    denial_slice_split_ = false;
    denial_slice_splits_ = 0;
    denial_last_large_after_cut_ = nullptr;
    denial_last_large_depth_ = 0;
    denial_last_large_full_frame_ = false;
  }
  if (denial_scene_composer_.has_value() &&
      denial_composer_ineligible_ == nullptr) {
    denial_composer_ineligible_ = DenialComposerIneligibility(*params, entry);
  }
  PrerollCompositeEmbeddedView(cut_id, std::move(params));
  denial_cuts_.emplace(cut_id, std::move(entry));
  return cut_id;
}

int64_t EmbedderExternalViewEmbedder::DenialMaybeBreakSlice(
    const DlRect& device_bounds,
    bool can_split,
    size_t state_depth,
    int64_t* after_cut_slot) {
  if (!DenialLayeredComposition() || denial_preroll_open_materials_ > 0 ||
      pending_frame_size_.width <= 0 || pending_frame_size_.height <= 0) {
    return -1;
  }
  constexpr uint32_t kMaxSplitsPerSection = 4;
  auto emit_break = [&]() -> int64_t {
    ++denial_slice_splits_;
    DenialCutEntry entry;
    entry.kind = DenialCutEntry::Kind::kSliceBreak;
    return DenialRegisterCut(
        std::make_unique<EmbeddedViewParams>(DlMatrix(), DlSize(),
                                             MutatorsStack()),
        std::move(entry));
  };
  if (!can_split) {
    if (denial_slice_has_large_backdrop_ && !denial_slice_split_ &&
        denial_last_large_after_cut_ != nullptr &&
        denial_slice_splits_ < kMaxSplitsPerSection) {
      denial_slice_split_ = true;
      *denial_last_large_after_cut_ = emit_break();
      denial_last_large_after_cut_ = nullptr;
      denial_last_large_depth_ = 0;
      denial_last_large_full_frame_ = false;
    }
    return -1;
  }
  const DlRect frame = DlRect::Make(DlIRect::MakeSize(pending_frame_size_));
  const uint64_t frame_area =
      static_cast<uint64_t>(pending_frame_size_.width) *
      static_cast<uint64_t>(pending_frame_size_.height);
  const std::optional<DlRect> clipped = device_bounds.Intersection(frame);
  if (!clipped.has_value() || clipped->IsEmpty()) {
    return -1;
  }
  const uint64_t clipped_area =
      static_cast<uint64_t>(std::ceil(clipped->GetWidth())) *
      static_cast<uint64_t>(std::ceil(clipped->GetHeight()));
  const uint64_t unclipped_area =
      static_cast<uint64_t>(std::ceil(device_bounds.GetWidth())) *
      static_cast<uint64_t>(std::ceil(device_bounds.GetHeight()));
  // Treat any visible layer whose unclipped extent covers at least 40% of the
  // frame (wallpaper, scrim, or sliding pager page) as a large layer.
  const bool large = unclipped_area * 5 >= frame_area * 2;
  const bool full_frame = clipped_area * 50 >= frame_area * 49;
  if (large) {
    if (denial_last_large_after_cut_ != nullptr && !denial_slice_split_) {
      if (denial_last_large_full_frame_ && full_frame) {
        // Keep consecutive full-frame static backdrop layers (background fill,
        // wallpaper, backdrop scrim) merged in one slice to avoid extra
        // full-screen textures and Stagecraft overdraw.
        denial_last_large_after_cut_ = after_cut_slot;
        denial_last_large_depth_ = state_depth;
        denial_last_large_full_frame_ = true;
        return -1;
      }
      if (denial_slice_splits_ < kMaxSplitsPerSection) {
        // Consecutive large layers where at least one is sub-screen or
        // translating (such as wallpaper followed by a sliding launcher page,
        // or two adjacent pages in a PageView): give each its own slice so
        // static backdrops stay cached and moving pages can be placed without
        // re-rasterizing.
        const int64_t cut_id = emit_break();
        int64_t before_cut = -1;
        if (denial_last_large_depth_ <= state_depth) {
          *denial_last_large_after_cut_ = cut_id;
        } else {
          before_cut = cut_id;
        }
        denial_last_large_after_cut_ = after_cut_slot;
        denial_last_large_depth_ = state_depth;
        denial_last_large_full_frame_ = full_frame;
        return before_cut;
      }
    }
    if (denial_slice_split_ && denial_slice_splits_ < kMaxSplitsPerSection) {
      // A large layer (such as a shade or PIN scrim) arrived after small
      // layers: isolate it in its own slice so neither small foreground layers
      // nor the static backdrop behind it force full-screen repaints.
      denial_slice_has_large_backdrop_ = true;
      denial_slice_split_ = false;
      denial_last_large_after_cut_ = after_cut_slot;
      denial_last_large_depth_ = state_depth;
      denial_last_large_full_frame_ = full_frame;
      return emit_break();
    }
    if (!denial_slice_split_) {
      denial_slice_has_large_backdrop_ = true;
      denial_last_large_after_cut_ = after_cut_slot;
      denial_last_large_depth_ = state_depth;
      denial_last_large_full_frame_ = full_frame;
    }
    return -1;
  }
  if (denial_slice_has_large_backdrop_ && !denial_slice_split_ &&
      denial_slice_splits_ < kMaxSplitsPerSection) {
    denial_slice_split_ = true;
    const int64_t cut_id = emit_break();
    int64_t* prev_after = denial_last_large_after_cut_;
    const size_t prev_depth = denial_last_large_depth_;
    denial_last_large_after_cut_ = nullptr;
    denial_last_large_depth_ = 0;
    denial_last_large_full_frame_ = false;
    if (prev_after != nullptr && prev_depth <= state_depth) {
      *prev_after = cut_id;
      return -1;
    }
    return cut_id;
  }
  return -1;
}

EmbedderExternalViewEmbedder::DenialLayeredAudit*
EmbedderExternalViewEmbedder::DenialLayeredAuditFrame(int64_t flutter_view_id) {
  if (!denial_layered_audit_enabled_) {
    return nullptr;
  }
  const fml::TimePoint now = fml::TimePoint::Now();
  auto [it, inserted] = denial_layered_audits_.try_emplace(flutter_view_id);
  DenialLayeredAudit& audit = it->second;
  if (inserted) {
    audit.interval_start = now;
    return &audit;
  }
  const fml::TimeDelta interval = now - audit.interval_start;
  if (interval < fml::TimeDelta::FromSeconds(1)) {
    return &audit;
  }
  // The interval is [interval_start, now): the frame being submitted belongs
  // to the next one. Retained storage is a gauge at its end.
  uint64_t retained_slices = 0;
  uint64_t retained_pixels = 0;
  if (auto slices = denial_slices_.find(flutter_view_id);
      slices != denial_slices_.end()) {
    for (const auto& slot : slices->second.slots) {
      if (slot.storage.image) {
        ++retained_slices;
        retained_pixels += static_cast<uint64_t>(slot.storage.size.width) *
                           static_cast<uint64_t>(slot.storage.size.height);
      }
    }
  }
  const uint64_t rendered =
      audit.rendered_new + audit.rendered_bounds + audit.rendered_content;
  FML_LOG(IMPORTANT)
      << "Denial layered composition audit view=" << flutter_view_id
      << " interval_ms=" << interval.ToMillisecondsF()
      << " direct_frames=" << audit.direct_frames
      << " layered_frames=" << audit.layered_frames
      << " recomposed_frames=" << audit.recomposed_frames
      << " single_slice_frames=" << audit.single_slice_frames
      << " failed_frames=" << audit.failed_frames
      << " composed_pixels=" << audit.composed_pixels
      << " slice_blit_pixels=" << audit.slice_blit_pixels
      << " window_cuts=" << audit.window_cuts
      << " material_cuts=" << audit.material_cuts
      << " texture_cuts=" << audit.texture_cuts
      << " max_cuts=" << audit.max_cuts << " slices=" << audit.slices
      << " max_slices=" << audit.max_slices
      << " slices_reused=" << audit.slices_reused
      << " slices_rendered=" << rendered
      << " rendered_new=" << audit.rendered_new
      << " rendered_bounds=" << audit.rendered_bounds
      << " rendered_content=" << audit.rendered_content
      << " placed_rendered=" << audit.placed_rendered
      << " placed_rendered_pixels=" << audit.placed_rendered_pixels
      << " placed_reused=" << audit.placed_reused
      << " placed_settled=" << audit.placed_settled
      << " rendered_pixels=" << audit.rendered_pixels
      << " rendered_slice_pixels=" << audit.rendered_slice_pixels
      << " slice_allocations=" << audit.slice_allocations
      << " slice_pool_reuses=" << audit.slice_pool_reuses
      << " retained_slices=" << retained_slices
      << " retained_slice_pixels=" << retained_pixels
      << " slice_render_total_us=" << audit.slice_render_time.ToMicrosecondsF()
      << " compose_total_us=" << audit.compose_time.ToMicrosecondsF()
      << " compose_max_us=" << audit.compose_max.ToMicrosecondsF()
      << " recompose_total_us=" << audit.recompose_time.ToMicrosecondsF()
      << " recompose_max_us=" << audit.recompose_max.ToMicrosecondsF();
#if defined(IMPELLER_SUPPORTS_RENDERING)
  // What the engine holds in GPU memory, every five seconds.
  static fml::TimePoint last_texture_report;
  if (impeller::DenialLiveTextures::Enabled() &&
      now - last_texture_report >= fml::TimeDelta::FromSeconds(5)) {
    last_texture_report = now;
    FML_LOG(IMPORTANT) << "Denial live textures "
                       << impeller::DenialLiveTextures::Describe();
  }
#endif  // IMPELLER_SUPPORTS_RENDERING
  audit = DenialLayeredAudit{};
  audit.interval_start = now;
  return &audit;
}

namespace {

const char* DenialColorSourceName(DlColorSourceType type) {
  switch (type) {
    case DlColorSourceType::kImage:
      return "img_src";
    case DlColorSourceType::kLinearGradient:
      return "linear_grad";
    case DlColorSourceType::kRadialGradient:
      return "radial_grad";
    case DlColorSourceType::kConicalGradient:
      return "conical_grad";
    case DlColorSourceType::kSweepGradient:
      return "sweep_grad";
    case DlColorSourceType::kRuntimeEffect:
      return "runtime_fx";
  }
  return "src_other";
}

const char* DenialColorFilterName(DlColorFilterType type) {
  switch (type) {
    case DlColorFilterType::kBlend:
      return "cf_blend";
    case DlColorFilterType::kMatrix:
      return "cf_matrix";
    case DlColorFilterType::kSrgbToLinearGamma:
    case DlColorFilterType::kLinearToSrgbGamma:
      return "cf_gamma";
  }
  return "cf_other";
}

const char* DenialImageFilterName(DlImageFilterType type) {
  switch (type) {
    case DlImageFilterType::kWindowSurface:
      return "if_window";
    case DlImageFilterType::kBlur:
      return "if_blur";
    case DlImageFilterType::kGlass:
      return "if_glass";
    case DlImageFilterType::kDilate:
      return "if_dilate";
    case DlImageFilterType::kErode:
      return "if_erode";
    case DlImageFilterType::kMatrix:
      return "if_matrix";
    case DlImageFilterType::kRuntimeEffect:
      return "if_runtime";
    case DlImageFilterType::kColorFilter:
      return "if_cf";
    case DlImageFilterType::kCompose:
      return "if_compose";
    case DlImageFilterType::kLocalMatrix:
      return "if_local_mat";
  }
  return "if_other";
}

class DenialDlOpWalker final : public virtual DlOpReceiver {
 public:
  DenialDlOpWalker(
      std::unordered_map<std::string,
                         EmbedderExternalViewEmbedder::DenialDlOpStats>& ops,
      const DlRect& slice_clip,
      const DlMatrix& surface_transform,
      bool rendered)
      : ops_(ops),
        slice_clip_(slice_clip),
        rendered_(rendered),
        matrix_(surface_transform) {}

  void setAntiAlias(bool aa) override { aa_ = aa; }
  void setDrawStyle(DlDrawStyle style) override { style_ = style; }
  void setColor(DlColor color) override { color_ = color; }
  void setStrokeWidth(float width) override { stroke_width_ = width; }
  void setStrokeMiter(float limit) override {}
  void setStrokeCap(DlStrokeCap cap) override {}
  void setStrokeJoin(DlStrokeJoin join) override {}
  void setColorSource(const DlColorSource* source) override {
    color_source_ = source ? std::optional<DlColorSourceType>(source->type())
                           : std::nullopt;
  }
  void setColorFilter(const DlColorFilter* filter) override {
    color_filter_ = filter ? std::optional<DlColorFilterType>(filter->type())
                           : std::nullopt;
  }
  void setInvertColors(bool invert) override { invert_ = invert; }
  void setBlendMode(DlBlendMode mode) override { blend_ = mode; }
  void setMaskFilter(const DlMaskFilter* filter) override {
    mask_filter_ = filter != nullptr;
  }
  void setImageFilter(const DlImageFilter* filter) override {
    image_filter_ = filter ? std::optional<DlImageFilterType>(filter->type())
                           : std::nullopt;
  }

  void save() override { stack_.push_back({matrix_, clip_}); }
  void saveLayer(const DlRect& bounds,
                 const SaveLayerOptions options,
                 const DlImageFilter* backdrop,
                 std::optional<int64_t> backdrop_id) override {
    stack_.push_back({matrix_, clip_});
    std::string key = "saveLayer";
    std::vector<std::string> tags;
    uint8_t tier = 2;
    if (backdrop || options.contains_backdrop_filter()) {
      tags.push_back("backdrop");
      tier = 3;
    }
    if (options.renders_with_attributes()) {
      if (blend_ != DlBlendMode::kSrcOver) {
        tags.push_back("blend=" + std::to_string(static_cast<int>(blend_)));
        tier = 3;
      }
      if (color_filter_.has_value()) {
        tags.push_back(DenialColorFilterName(*color_filter_));
        tier = (*color_filter_ == DlColorFilterType::kBlend) ? std::max<uint8_t>(tier, 2) : 3;
      }
      if (image_filter_.has_value()) {
        tags.push_back(DenialImageFilterName(*image_filter_));
        tier = 3;
      }
      if (invert_) {
        tags.push_back("invert");
        tier = 3;
      }
      if (color_.getAlpha() < 255) {
        tags.push_back("opacity");
      }
    }
    if (!tags.empty()) {
      key += "[";
      for (size_t i = 0; i < tags.size(); ++i) {
        if (i > 0) key += ",";
        key += tags[i];
      }
      key += "]";
    }
    const uint64_t px =
        options.bounds_from_caller() ? RectPixels(bounds) : ClipPixels();
    Record(key, px, tier);
    if (options.bounds_from_caller()) {
      IntersectClip(bounds);
    }
  }
  void restore() override {
    if (!stack_.empty()) {
      matrix_ = stack_.back().matrix;
      clip_ = stack_.back().clip;
      stack_.pop_back();
    }
  }
  void translate(DlScalar tx, DlScalar ty) override {
    matrix_ = matrix_ * DlMatrix::MakeTranslation({tx, ty, 0});
  }
  void scale(DlScalar sx, DlScalar sy) override {
    matrix_ = matrix_ * DlMatrix::MakeScale({sx, sy, 1});
  }
  void rotate(DlScalar degrees) override {
    matrix_ = matrix_ * DlMatrix::MakeRotationZ(DlDegrees(degrees));
  }
  void skew(DlScalar sx, DlScalar sy) override {
    matrix_ = matrix_ * DlMatrix::MakeSkew(sx, sy);
  }
  // clang-format off
  void transform2DAffine(DlScalar mxx, DlScalar mxy, DlScalar mxt,
                         DlScalar myx, DlScalar myy, DlScalar myt) override {
    matrix_ = matrix_ * DlMatrix::MakeRow(mxx, mxy, 0, mxt,
                                          myx, myy, 0, myt,
                                          0, 0, 1, 0,
                                          0, 0, 0, 1);
  }
  void transformFullPerspective(
      DlScalar mxx, DlScalar mxy, DlScalar mxz, DlScalar mxt,
      DlScalar myx, DlScalar myy, DlScalar myz, DlScalar myt,
      DlScalar mzx, DlScalar mzy, DlScalar mzz, DlScalar mzt,
      DlScalar mwx, DlScalar mwy, DlScalar mwz, DlScalar mwt) override {
    matrix_ = matrix_ * DlMatrix::MakeRow(mxx, mxy, mxz, mxt,
                                          myx, myy, myz, myt,
                                          mzx, mzy, mzz, mzt,
                                          mwx, mwy, mwz, mwt);
  }
  // clang-format on
  void transformReset() override { matrix_ = DlMatrix(); }

  void clipRect(const DlRect& rect, DlClipOp clip_op, bool is_aa) override {
    RecordClip("clipRect", clip_op, is_aa, /*core_shape=*/true);
    if (clip_op == DlClipOp::kIntersect) {
      IntersectClip(rect);
    }
  }
  void clipOval(const DlRect& bounds, DlClipOp clip_op, bool is_aa) override {
    RecordClip("clipOval", clip_op, is_aa, /*core_shape=*/true);
    if (clip_op == DlClipOp::kIntersect) {
      IntersectClip(bounds);
    }
  }
  void clipRoundRect(const DlRoundRect& rrect,
                     DlClipOp clip_op,
                     bool is_aa) override {
    RecordClip("clipRoundRect", clip_op, is_aa, /*core_shape=*/true);
    if (clip_op == DlClipOp::kIntersect) {
      IntersectClip(rrect.GetBounds());
    }
  }
  void clipRoundSuperellipse(const DlRoundSuperellipse& rse,
                             DlClipOp clip_op,
                             bool is_aa) override {
    RecordClip("clipRoundSuperellipse", clip_op, is_aa, /*core_shape=*/false);
    if (clip_op == DlClipOp::kIntersect) {
      IntersectClip(rse.GetBounds());
    }
  }
  void clipPath(const DlPath& path, DlClipOp clip_op, bool is_aa) override {
    RecordClip("clipPath", clip_op, is_aa, /*core_shape=*/true);
    if (clip_op == DlClipOp::kIntersect) {
      IntersectClip(path.GetBounds());
    }
  }

  void drawColor(DlColor color, DlBlendMode mode) override {
    std::string key = "drawColor";
    uint8_t tier = 2;
    if (mode != DlBlendMode::kSrcOver) {
      key += "[blend=" + std::to_string(static_cast<int>(mode)) + "]";
      tier = 3;
    }
    Record(key, ClipPixels(), tier);
  }
  void drawPaint() override {
    RecordDraw("drawPaint", ClipPixels(), /*base_tier=*/2, /*shape_style=*/false);
  }
  void drawLine(const DlPoint& p0, const DlPoint& p1) override {
    const DlRect r = DlRect::MakeLTRB(std::min(p0.x, p1.x), std::min(p0.y, p1.y),
                                      std::max(p0.x, p1.x), std::max(p0.y, p1.y))
                         .Expand(std::max(stroke_width_ * 0.5f, 1.0f));
    RecordDraw("drawLine", RectPixels(r), /*base_tier=*/2, /*shape_style=*/false);
  }
  void drawDashedLine(const DlPoint& p0,
                      const DlPoint& p1,
                      DlScalar,
                      DlScalar) override {
    const DlRect r = DlRect::MakeLTRB(std::min(p0.x, p1.x), std::min(p0.y, p1.y),
                                      std::max(p0.x, p1.x), std::max(p0.y, p1.y))
                         .Expand(std::max(stroke_width_ * 0.5f, 1.0f));
    RecordDraw("drawDashedLine", RectPixels(r), /*base_tier=*/3, /*shape_style=*/false);
  }
  void drawRect(const DlRect& rect) override {
    RecordDraw("drawRect", RectPixels(rect), /*base_tier=*/1, /*shape_style=*/true);
  }
  void drawOval(const DlRect& bounds) override {
    RecordDraw("drawOval", RectPixels(bounds), /*base_tier=*/1, /*shape_style=*/true);
  }
  void drawCircle(const DlPoint& center, DlScalar radius) override {
    const DlRect r = DlRect::MakeLTRB(center.x - radius, center.y - radius,
                                      center.x + radius, center.y + radius);
    RecordDraw("drawCircle", RectPixels(r), /*base_tier=*/1, /*shape_style=*/true);
  }
  void drawRoundRect(const DlRoundRect& rrect) override {
    RecordDraw("drawRoundRect", RectPixels(rrect.GetBounds()), /*base_tier=*/1,
               /*shape_style=*/true);
  }
  void drawDiffRoundRect(const DlRoundRect& outer,
                         const DlRoundRect& inner) override {
    RecordDraw("drawDiffRoundRect", RectPixels(outer.GetBounds()), /*base_tier=*/2,
               /*shape_style=*/true);
  }
  void drawRoundSuperellipse(const DlRoundSuperellipse& rse) override {
    RecordDraw("drawRoundSuperellipse", RectPixels(rse.GetBounds()), /*base_tier=*/3,
               /*shape_style=*/true);
  }
  void drawPath(const DlPath& path) override {
    RecordDraw("drawPath", RectPixels(path.GetBounds()), /*base_tier=*/3,
               /*shape_style=*/true);
  }
  void drawArc(const DlRect& oval_bounds,
               DlScalar,
               DlScalar,
               bool) override {
    RecordDraw("drawArc", RectPixels(oval_bounds), /*base_tier=*/3,
               /*shape_style=*/true);
  }
  void drawPoints(DlPointMode, uint32_t count, const DlPoint points[]) override {
    DlRect r;
    if (count > 0) {
      DlScalar x0 = points[0].x, y0 = points[0].y, x1 = x0, y1 = y0;
      for (uint32_t i = 1; i < count; ++i) {
        x0 = std::min(x0, points[i].x);
        y0 = std::min(y0, points[i].y);
        x1 = std::max(x1, points[i].x);
        y1 = std::max(y1, points[i].y);
      }
      r = DlRect::MakeLTRB(x0, y0, x1, y1).Expand(std::max(stroke_width_, 1.0f));
    }
    RecordDraw("drawPoints", RectPixels(r), /*base_tier=*/3, /*shape_style=*/false);
  }
  void drawVertices(const std::shared_ptr<DlVertices>& vertices,
                    DlBlendMode) override {
    const DlRect r = vertices ? vertices->GetBounds() : DlRect();
    RecordDraw("drawVertices", RectPixels(r), /*base_tier=*/3, /*shape_style=*/false);
  }
  void drawImage(const sk_sp<DlImage> image,
                 const DlPoint& point,
                 DlImageSampling,
                 bool render_with_attributes) override {
    const DlRect r = image ? DlRect::MakeXYWH(point.x, point.y, image->width(),
                                              image->height())
                           : DlRect();
    if (render_with_attributes) {
      RecordDraw("drawImage", RectPixels(r), /*base_tier=*/1, /*shape_style=*/false);
    } else {
      Record("drawImage", RectPixels(r), /*tier=*/1);
    }
  }
  void drawImageRect(const sk_sp<DlImage>,
                     const DlRect&,
                     const DlRect& dst,
                     DlImageSampling,
                     bool render_with_attributes,
                     DlSrcRectConstraint) override {
    if (render_with_attributes) {
      RecordDraw("drawImageRect", RectPixels(dst), /*base_tier=*/1,
                 /*shape_style=*/false);
    } else {
      Record("drawImageRect", RectPixels(dst), /*tier=*/1);
    }
  }
  void drawImageNine(const sk_sp<DlImage>,
                     const DlIRect&,
                     const DlRect& dst,
                     DlFilterMode,
                     bool render_with_attributes) override {
    if (render_with_attributes) {
      RecordDraw("drawImageNine", RectPixels(dst), /*base_tier=*/2,
                 /*shape_style=*/false);
    } else {
      Record("drawImageNine", RectPixels(dst), /*tier=*/2);
    }
  }
  void drawAtlas(const sk_sp<DlImage>,
                 const DlRSTransform[],
                 const DlRect[],
                 const DlColor[],
                 int,
                 DlBlendMode,
                 DlImageSampling,
                 const DlRect* cull_rect,
                 bool render_with_attributes) override {
    const uint64_t px = cull_rect ? RectPixels(*cull_rect) : ClipPixels();
    if (render_with_attributes) {
      RecordDraw("drawAtlas", px, /*base_tier=*/3, /*shape_style=*/false);
    } else {
      Record("drawAtlas", px, /*tier=*/3);
    }
  }
  void drawDisplayList(const sk_sp<DisplayList> display_list,
                       DlScalar) override {
    if (!display_list || depth_ >= 16) {
      return;
    }
    const PaintState saved = SavePaint();
    stack_.push_back({matrix_, clip_});
    ResetPaint();
    ++depth_;
    display_list->Dispatch(*this);
    --depth_;
    restore();
    RestorePaint(saved);
  }
  void drawText(const std::shared_ptr<DlText>& text,
                DlScalar x,
                DlScalar y) override {
    const DlRect r = text ? text->GetBounds().Shift(x, y) : DlRect();
    RecordDraw("drawText", RectPixels(r), /*base_tier=*/1, /*shape_style=*/false);
  }
  void drawShadow(const DlPath& path,
                  const DlColor,
                  const DlScalar elevation,
                  bool,
                  DlScalar dpr) override {
    const DlRect r = path.GetBounds().Expand(std::max(elevation * dpr * 2.0f, 4.0f));
    Record("drawShadow", RectPixels(r), /*tier=*/3);
  }

  uint8_t max_tier = 1;
  std::unordered_set<std::string> exotic_blockers;

 private:
  struct TransformClip {
    DlMatrix matrix;
    DlRect clip;
  };
  struct PaintState {
    bool aa = false;
    DlDrawStyle style = DlDrawStyle::kFill;
    DlColor color = DlColor::kBlack();
    float stroke_width = 0;
    std::optional<DlColorSourceType> color_source;
    std::optional<DlColorFilterType> color_filter;
    bool invert = false;
    DlBlendMode blend = DlBlendMode::kSrcOver;
    bool mask_filter = false;
    std::optional<DlImageFilterType> image_filter;
  };

  PaintState SavePaint() const {
    return {aa_, style_, color_, stroke_width_, color_source_, color_filter_,
            invert_, blend_, mask_filter_, image_filter_};
  }
  void RestorePaint(const PaintState& s) {
    aa_ = s.aa;
    style_ = s.style;
    color_ = s.color;
    stroke_width_ = s.stroke_width;
    color_source_ = s.color_source;
    color_filter_ = s.color_filter;
    invert_ = s.invert;
    blend_ = s.blend;
    mask_filter_ = s.mask_filter;
    image_filter_ = s.image_filter;
  }
  void ResetPaint() { RestorePaint(PaintState{}); }

  void IntersectClip(const DlRect& local_rect) {
    const DlRect mapped = local_rect.TransformAndClipBounds(matrix_);
    clip_ = clip_.Intersection(mapped).value_or(DlRect());
  }

  uint64_t ClipPixels() const {
    const std::optional<DlRect> vis = clip_.Intersection(slice_clip_);
    if (!vis.has_value() || vis->IsEmpty()) {
      return 0;
    }
    return static_cast<uint64_t>(std::ceil(vis->GetWidth())) *
           static_cast<uint64_t>(std::ceil(vis->GetHeight()));
  }

  uint64_t RectPixels(const DlRect& local_rect) const {
    if (local_rect.IsEmpty()) {
      return 0;
    }
    const DlRect mapped = local_rect.TransformAndClipBounds(matrix_);
    std::optional<DlRect> vis = mapped.Intersection(clip_);
    if (vis.has_value()) {
      vis = vis->Intersection(slice_clip_);
    }
    if (!vis.has_value() || vis->IsEmpty()) {
      return 0;
    }
    return static_cast<uint64_t>(std::ceil(vis->GetWidth())) *
           static_cast<uint64_t>(std::ceil(vis->GetHeight()));
  }

  void RecordClip(const char* name,
                  DlClipOp clip_op,
                  bool is_aa,
                  bool core_shape) {
    std::string key(name);
    uint8_t tier = core_shape ? 1 : 3;
    std::vector<std::string> tags;
    if (clip_op != DlClipOp::kIntersect) {
      tags.push_back("diff");
      tier = 3;
    }
    if (!matrix_.IsTranslationScaleOnly()) {
      tags.push_back("rot");
      tier = std::max<uint8_t>(tier, 2);
    }
    if (!tags.empty()) {
      key += "[";
      for (size_t i = 0; i < tags.size(); ++i) {
        if (i > 0) key += ",";
        key += tags[i];
      }
      key += "]";
    }
    Record(key, 0, tier);
  }

  void RecordDraw(const char* name,
                  uint64_t px,
                  uint8_t base_tier,
                  bool shape_style) {
    std::string key(name);
    uint8_t tier = base_tier;
    std::vector<std::string> tags;
    if (shape_style && style_ != DlDrawStyle::kFill) {
      tags.push_back(style_ == DlDrawStyle::kStroke ? "stroke" : "stroke_fill");
      tier = std::max<uint8_t>(tier, 2);
    }
    if (color_source_.has_value()) {
      tags.push_back(DenialColorSourceName(*color_source_));
      if (*color_source_ == DlColorSourceType::kLinearGradient ||
          *color_source_ == DlColorSourceType::kRadialGradient) {
        tier = std::max<uint8_t>(tier, 2);
      } else {
        tier = 3;
      }
    }
    if (color_filter_.has_value()) {
      tags.push_back(DenialColorFilterName(*color_filter_));
      tier = (*color_filter_ == DlColorFilterType::kBlend)
                 ? std::max<uint8_t>(tier, 2)
                 : 3;
    }
    if (mask_filter_) {
      tags.push_back("blur_mask");
      tier = 3;
    }
    if (image_filter_.has_value()) {
      tags.push_back(DenialImageFilterName(*image_filter_));
      tier = 3;
    }
    if (blend_ != DlBlendMode::kSrcOver) {
      tags.push_back("blend=" + std::to_string(static_cast<int>(blend_)));
      tier = 3;
    }
    if (invert_) {
      tags.push_back("invert");
      tier = 3;
    }
    if (!matrix_.IsTranslationScaleOnly()) {
      tags.push_back("rot");
      tier = std::max<uint8_t>(tier, 2);
    }
    if (!tags.empty()) {
      key += "[";
      for (size_t i = 0; i < tags.size(); ++i) {
        if (i > 0) key += ",";
        key += tags[i];
      }
      key += "]";
    }
    Record(key, px, tier);
  }

  void Record(const std::string& key, uint64_t px, uint8_t tier) {
    auto& s = ops_[key];
    s.tier = std::min(s.tier, tier);
    ++s.all_calls;
    s.all_px += px;
    if (rendered_) {
      ++s.ren_calls;
      s.ren_px += px;
    }
    if (tier > max_tier) {
      max_tier = tier;
    }
    if (tier >= 3) {
      exotic_blockers.insert(key);
    }
  }

  std::unordered_map<std::string, EmbedderExternalViewEmbedder::DenialDlOpStats>&
      ops_;
  DlRect slice_clip_;
  bool rendered_ = false;
  DlMatrix matrix_;
  DlRect clip_ = DlRect::MakeLTRB(-1e7f, -1e7f, 1e7f, 1e7f);
  std::vector<TransformClip> stack_;
  int depth_ = 0;
  bool aa_ = false;
  DlDrawStyle style_ = DlDrawStyle::kFill;
  DlColor color_ = DlColor::kBlack();
  float stroke_width_ = 0;
  std::optional<DlColorSourceType> color_source_;
  std::optional<DlColorFilterType> color_filter_;
  bool invert_ = false;
  DlBlendMode blend_ = DlBlendMode::kSrcOver;
  bool mask_filter_ = false;
  std::optional<DlImageFilterType> image_filter_;
};

}  // namespace

void EmbedderExternalViewEmbedder::DenialAuditSliceOps(
    const sk_sp<DisplayList>& display_list,
    const DlIRect& bounds,
    const DlMatrix& surface_transform,
    bool rendered,
    fml::TimeDelta render_time) {
  if (!denial_dl_op_audit_enabled_ || !display_list) {
    return;
  }
  const DlRect target_bounds =
      DlRect::Make(bounds).TransformAndClipBounds(surface_transform);
  const uint64_t slice_px =
      static_cast<uint64_t>(std::max<int32_t>(bounds.GetWidth(), 0)) *
      static_cast<uint64_t>(std::max<int32_t>(bounds.GetHeight(), 0));
  DenialDlOpWalker walker(denial_dl_op_census_.ops, target_bounds,
                          surface_transform, rendered);
  display_list->Dispatch(walker);
  ++denial_dl_op_census_.slices;
  denial_dl_op_census_.total_slice_px += slice_px;
  if (walker.max_tier <= 1) {
    ++denial_dl_op_census_.tier1_slices;
  }
  if (walker.max_tier <= 2) {
    ++denial_dl_op_census_.tier2_slices;
  }
  if (rendered) {
    ++denial_dl_op_census_.rendered_slices;
    denial_dl_op_census_.total_ren_slice_px += slice_px;
    denial_dl_op_census_.rendered_time =
        denial_dl_op_census_.rendered_time + render_time;
    if (walker.max_tier <= 1) {
      ++denial_dl_op_census_.ren_tier1_slices;
      denial_dl_op_census_.ren_tier1_px += slice_px;
    }
    if (walker.max_tier <= 2) {
      ++denial_dl_op_census_.ren_tier2_slices;
      denial_dl_op_census_.ren_tier2_px += slice_px;
    }
  }
  for (const std::string& blocker : walker.exotic_blockers) {
    auto& st = denial_dl_op_census_.ops[blocker];
    ++st.blocked_slices;
    if (rendered) {
      ++st.blocked_ren_slices;
      st.blocked_ren_px += slice_px;
    }
  }
}

void EmbedderExternalViewEmbedder::DenialMaybeLogDlOpCensus() {
  if (!denial_dl_op_audit_enabled_) {
    return;
  }
  ++denial_dl_op_census_.frames;
  const fml::TimePoint now = fml::TimePoint::Now();
  if (!denial_dl_op_census_.initialized) {
    denial_dl_op_census_.initialized = true;
    denial_dl_op_census_.last_report = now;
    return;
  }
  if (now - denial_dl_op_census_.last_report < fml::TimeDelta::FromSeconds(3)) {
    return;
  }
  denial_dl_op_census_.last_report = now;
  const auto& c = denial_dl_op_census_;
  const auto pct = [](uint64_t num, uint64_t den) -> double {
    return den > 0 ? (100.0 * static_cast<double>(num) / static_cast<double>(den))
                   : 0.0;
  };
  FML_LOG(IMPORTANT)
      << std::fixed << std::setprecision(1)
      << "Denial DL op census summary frames=" << c.frames
      << " slices=" << c.slices
      << " ren_slices=" << c.rendered_slices
      << " ren_ms=" << c.rendered_time.ToMillisecondsF()
      << " ren_slice_px=" << (static_cast<double>(c.total_ren_slice_px) / 1e6)
      << "M"
      << " tier1_slices=" << pct(c.tier1_slices, c.slices) << "%"
      << " tier2_slices=" << pct(c.tier2_slices, c.slices) << "%"
      << " ren_tier1_slices=" << pct(c.ren_tier1_slices, c.rendered_slices) << "%"
      << " ren_tier2_slices=" << pct(c.ren_tier2_slices, c.rendered_slices) << "%"
      << " ren_tier1_px=" << pct(c.ren_tier1_px, c.total_ren_slice_px) << "%"
      << " ren_tier2_px=" << pct(c.ren_tier2_px, c.total_ren_slice_px) << "%"
      << " distinct_ops=" << c.ops.size();
  uint64_t total_all_calls = 0;
  uint64_t total_all_px = 0;
  for (const auto& [k, s] : c.ops) {
    total_all_calls += s.all_calls;
    total_all_px += s.all_px;
  }
  std::vector<std::pair<std::string, DenialDlOpStats>> rows(c.ops.begin(),
                                                            c.ops.end());
  std::sort(rows.begin(), rows.end(), [](const auto& a, const auto& b) {
    if (a.second.ren_px != b.second.ren_px) {
      return a.second.ren_px > b.second.ren_px;
    }
    if (a.second.all_px != b.second.all_px) {
      return a.second.all_px > b.second.all_px;
    }
    return a.second.all_calls > b.second.all_calls;
  });
  for (size_t i = 0; i < rows.size() && i < 60; ++i) {
    const auto& [key, s] = rows[i];
    const char* tag = s.tier == 1 ? "TIER1" : (s.tier == 2 ? "TIER2" : "EXOTIC");
    FML_LOG(IMPORTANT)
        << std::fixed << std::setprecision(1)
        << "Denial DL op census row [" << tag << "] " << key
        << " all_calls=" << s.all_calls << " (" << pct(s.all_calls, total_all_calls) << "%)"
        << " all_px=" << (static_cast<double>(s.all_px) / 1e6) << "M ("
        << pct(s.all_px, total_all_px) << "%)"
        << " ren_calls=" << s.ren_calls
        << " ren_px=" << (static_cast<double>(s.ren_px) / 1e6) << "M"
        << " blk_slices=" << s.blocked_slices
        << " blk_ren_slices=" << s.blocked_ren_slices
        << " blk_ren_px=" << (static_cast<double>(s.blocked_ren_px) / 1e6) << "M";
  }
}

EmbedderExternalViewEmbedder::~EmbedderExternalViewEmbedder() = default;

void EmbedderExternalViewEmbedder::CollectView(int64_t view_id) {
  render_target_caches_.erase(view_id);
  denial_slices_.erase(view_id);
  denial_layered_audits_.erase(view_id);
}

void EmbedderExternalViewEmbedder::SetSurfaceTransformationCallback(
    SurfaceTransformationCallback surface_transformation_callback) {
  surface_transformation_callback_ = std::move(surface_transformation_callback);
}

void EmbedderExternalViewEmbedder::SetExistingDamageCallback(
    ExistingDamageCallback existing_damage_callback) {
  existing_damage_callback_ = std::move(existing_damage_callback);
}

std::optional<ExternalViewEmbedder::PreparedRenderTarget>
EmbedderExternalViewEmbedder::PrepareDenialRenderTarget(
    int64_t flutter_view_id,
    GrDirectContext* context,
    const std::shared_ptr<impeller::AiksContext>& aiks_context,
    const std::shared_ptr<TextureRegistry>& texture_registry) {
  FML_DCHECK(flutter_view_id < kFlutterImplicitViewId);
  FML_DCHECK(!pending_denial_render_target_);
  denial_texture_registry_ = texture_registry;

  FlutterBackingStoreConfig config = {};
  config.struct_size = sizeof(config);
  config.size.width = pending_frame_size_.width;
  config.size.height = pending_frame_size_.height;
  config.view_id = flutter_view_id;
  auto target = create_render_target_callback_(context, aiks_context, config);
  if (!target) {
    return std::nullopt;
  }

  std::optional<DlRegion> existing_damage;
  const FlutterBackingStore* backing_store = target->GetBackingStore();
  if (existing_damage_callback_ && backing_store &&
      backing_store->type == kFlutterBackingStoreTypeOpenGL &&
      backing_store->open_gl.type == kFlutterOpenGLTargetTypeFramebuffer) {
    existing_damage =
        existing_damage_callback_(backing_store->open_gl.framebuffer.name);
  } else if (existing_damage_callback_ && backing_store &&
             backing_store->type == kFlutterBackingStoreTypeVulkan) {
    // A Denial Vulkan output names its target by its user data.
    existing_damage = existing_damage_callback_(
        reinterpret_cast<intptr_t>(backing_store->vulkan.user_data));
  }
  pending_denial_render_target_ = std::move(target);
  return PreparedRenderTarget{.existing_damage = std::move(existing_damage)};
}

DlMatrix EmbedderExternalViewEmbedder::GetSurfaceTransformation() const {
  if (!surface_transformation_callback_) {
    return DlMatrix{};
  }

  return surface_transformation_callback_();
}

void EmbedderExternalViewEmbedder::Reset() {
  DenialCancelTicket();
  pending_denial_render_target_.reset();
  pending_views_.clear();
  composition_order_.clear();
  denial_cuts_.clear();
  denial_next_cut_ = 0;
  denial_preroll_open_materials_ = 0;
  denial_slice_has_large_backdrop_ = false;
  denial_slice_split_ = false;
  denial_slice_splits_ = 0;
  denial_last_large_after_cut_ = nullptr;
  denial_last_large_depth_ = 0;
  denial_last_large_full_frame_ = false;
  denial_output_mode_ = DenialOutputMode::kDirect;
  denial_frame_tree_ = nullptr;
}

// |ExternalViewEmbedder|
void EmbedderExternalViewEmbedder::CancelFrame() {
  Reset();
}

// |ExternalViewEmbedder|
void EmbedderExternalViewEmbedder::BeginFrame(
    GrDirectContext* context,
    const fml::RefPtr<fml::RasterThreadMerger>& raster_thread_merger) {}

// |ExternalViewEmbedder|
void EmbedderExternalViewEmbedder::PrepareFlutterView(
    DlISize frame_size,
    double device_pixel_ratio) {
  PrepareFlutterView(kFlutterImplicitViewId, frame_size, device_pixel_ratio);
}

// |ExternalViewEmbedder|
void EmbedderExternalViewEmbedder::PrepareFlutterView(
    int64_t flutter_view_id,
    DlISize frame_size,
    double device_pixel_ratio) {
  Reset();

  pending_flutter_view_id_ = flutter_view_id;
  pending_frame_size_ = frame_size;
  pending_device_pixel_ratio_ = device_pixel_ratio;
  if (flutter_view_id < kFlutterImplicitViewId) {
    // Denial reserves negative view IDs for physical render targets. OpenGL
    // backing stores have a bottom-left origin, so each target needs its own
    // height in the root flip instead of inheriting the implicit atlas height.
    pending_surface_transformation_ = DlMatrix(
        1.0f, 0.0f, 0.0f, 0.0f, 0.0f, -1.0f, 0.0f, 0.0f, 0.0f, 0.0f, 1.0f, 0.0f,
        0.0f, static_cast<DlScalar>(frame_size.height), 0.0f, 1.0f);
  } else {
    pending_surface_transformation_ = GetSurfaceTransformation();
  }

  pending_views_[kRootViewIdentifier] = std::make_unique<EmbedderExternalView>(
      pending_frame_size_, pending_surface_transformation_);
  composition_order_.push_back(kRootViewIdentifier);
}

// |ExternalViewEmbedder|
void EmbedderExternalViewEmbedder::PrerollCompositeEmbeddedView(
    int64_t view_id,
    std::unique_ptr<EmbeddedViewParams> params) {
  auto vid = EmbedderExternalView::ViewIdentifier(view_id);
  FML_DCHECK(pending_views_.count(vid) == 0);

  pending_views_[vid] = std::make_unique<EmbedderExternalView>(
      pending_frame_size_,              // frame size
      pending_surface_transformation_,  // surface xformation
      vid,                              // view identifier
      std::move(params)                 // embedded view params
  );
  composition_order_.push_back(vid);
}

// |ExternalViewEmbedder|
DlCanvas* EmbedderExternalViewEmbedder::GetRootCanvas() {
  auto found = pending_views_.find(kRootViewIdentifier);
  if (found == pending_views_.end()) {
    FML_DLOG(WARNING)
        << "No root canvas could be found. This is extremely unlikely and "
           "indicates that the external view embedder did not receive the "
           "notification to begin the frame.";
    return nullptr;
  }
  return found->second->GetCanvas();
}

// |ExternalViewEmbedder|
std::optional<DlMatrix>
EmbedderExternalViewEmbedder::GetRootCanvasToRenderTargetTransform() const {
  return pending_surface_transformation_;
}

// |ExternalViewEmbedder|
DlCanvas* EmbedderExternalViewEmbedder::CompositeEmbeddedView(int64_t view_id) {
  auto vid = EmbedderExternalView::ViewIdentifier(view_id);
  auto found = pending_views_.find(vid);
  if (found == pending_views_.end()) {
    FML_DCHECK(false) << "Attempted to composite a view that was not "
                         "pre-rolled.";
    return nullptr;
  }
  return found->second->GetCanvas();
}

static FlutterBackingStoreConfig MakeBackingStoreConfig(
    int64_t view_id,
    const DlISize& backing_store_size) {
  FlutterBackingStoreConfig config = {};

  config.struct_size = sizeof(config);

  config.size.width = backing_store_size.width;
  config.size.height = backing_store_size.height;
  config.view_id = view_id;

  return config;
}

namespace {

struct PlatformView {
  EmbedderExternalView::ViewIdentifier view_identifier;
  const EmbeddedViewParams* params;

  // The frame of the platform view, after clipping, in screen coordinates.
  SkRect clipped_frame;

  explicit PlatformView(const EmbedderExternalView* view) {
    FML_DCHECK(view->HasPlatformView());
    view_identifier = view->GetViewIdentifier();
    params = view->GetEmbeddedViewParams();

    DlRect clip = view->GetEmbeddedViewParams()->finalBoundingRect();
    DlMatrix matrix;
    for (auto i = params->mutatorsStack().Begin();
         i != params->mutatorsStack().End(); ++i) {
      const auto& m = *i;
      switch (m->GetType()) {
        case MutatorType::kClipRect: {
          auto rect = m->GetRect().TransformAndClipBounds(matrix);
          clip = clip.IntersectionOrEmpty(rect);
          break;
        }
        case MutatorType::kClipRRect: {
          auto rect = m->GetRRect().GetBounds().TransformAndClipBounds(matrix);
          clip = clip.IntersectionOrEmpty(rect);
          break;
        }
        case MutatorType::kClipRSE: {
          auto rect = m->GetRSE().GetBounds().TransformAndClipBounds(matrix);
          clip = clip.IntersectionOrEmpty(rect);
          break;
        }
        case MutatorType::kClipPath: {
          auto rect = m->GetPath().GetBounds().TransformAndClipBounds(matrix);
          clip = clip.IntersectionOrEmpty(rect);
          break;
        }
        case MutatorType::kTransform: {
          matrix = matrix * m->GetMatrix();
          break;
        }
        case MutatorType::kOpacity:
        case MutatorType::kBackdropFilter:
        case MutatorType::kBackdropClipRect:
        case MutatorType::kBackdropClipRRect:
        case MutatorType::kBackdropClipRSuperellipse:
        case MutatorType::kBackdropClipPath:
          break;
      }
    }
    clipped_frame = ToSkRect(clip);
  }
};

/// Each layer will result in a single physical surface that contains Flutter
/// contents. It may contain multiple platform views and the slices
/// that would be otherwise rendered between these platform views will be
/// collapsed into this layer, as long as they do not intersect any of the
/// platform views.
/// In Z order the Flutter contents of Layer is above the platform views.
class Layer {
 public:
  /// Returns whether the rectangle intersects any of the platform views of
  /// this layer.
  bool IntersectsPlatformView(const SkRect& rect) {
    for (auto& platform_view : platform_views_) {
      if (platform_view.clipped_frame.intersects(rect)) {
        return true;
      }
    }
    return false;
  }

  /// Returns whether the region intersects any of the platform views of this
  /// layer.
  bool IntersectsPlatformView(const DlRegion& region) {
    for (auto& platform_view : platform_views_) {
      auto clipped_frame = ToDlIRect(platform_view.clipped_frame.roundOut());
      if (region.intersects(clipped_frame)) {
        return true;
      }
    }
    return false;
  }

  /// Returns whether the rectangle intersects any of the Flutter contents of
  /// this layer.
  bool IntersectsFlutterContents(const SkRect& rect) {
    return flutter_contents_region_.intersects(ToDlIRect(rect.roundOut()));
  }

  /// Returns whether the region intersects any of the Flutter contents of this
  /// layer.
  bool IntersectsFlutterContents(const DlRegion& region) {
    return flutter_contents_region_.intersects(region);
  }

  /// Adds a platform view to this layer.
  void AddPlatformView(const PlatformView& platform_view) {
    platform_views_.push_back(platform_view);
  }

  /// Adds Flutter contents to this layer.
  void AddFlutterContents(EmbedderExternalView* contents,
                          const DlRegion& contents_region) {
    flutter_contents_.push_back(contents);
    flutter_contents_region_ =
        DlRegion::MakeUnion(flutter_contents_region_, contents_region);
  }

  bool has_flutter_contents() const { return !flutter_contents_.empty(); }

  void SetRenderTarget(std::unique_ptr<EmbedderRenderTarget> target) {
    FML_DCHECK(render_target_ == nullptr);
    FML_DCHECK(has_flutter_contents());
    render_target_ = std::move(target);
  }

  /// Renders this layer Flutter contents to the render target previously
  /// assigned with SetRenderTarget.
  void RenderFlutterContents(bool frame_boundary) {
    FML_DCHECK(has_flutter_contents());
    if (!render_target_) {
      return;
    }

#ifdef IMPELLER_SUPPORTS_RENDERING
    if (render_target_->GetImpellerRenderTarget()) {
      RenderFlutterContentsImpeller(frame_boundary);
      return;
    }
#endif  // IMPELLER_SUPPORTS_RENDERING

#if SLIMPELLER
    FML_LOG(FATAL) << "Impeller opt-out unavailable.";
#else   // SLIMPELLER
    RenderFlutterContentsSkia();
#endif  // SLIMPELLER
  }

  /// Returns platform views for this layer. In Z-order the platform views are
  /// positioned *below* this layer's Flutter contents.
  const std::vector<PlatformView>& platform_views() const {
    return platform_views_;
  }

  EmbedderRenderTarget* render_target() { return render_target_.get(); }

  std::vector<DlIRect> coverage() {
    return flutter_contents_region_.getRects();
  }

 private:
#if !SLIMPELLER
  // TODO(https://github.com/flutter/flutter/issues/151670): Implement this
  // for Impeller as well.
  static void InvalidateApiState(SkSurface& skia_surface) {
    auto recording_context = skia_surface.recordingContext();

    // Should never happen.
    FML_DCHECK(recording_context) << "Recording context was null.";

    auto direct_context = recording_context->asDirectContext();
    if (direct_context == nullptr) {
      // Can happen when using software rendering.
      // Print an error but otherwise continue in that case.
      FML_LOG(ERROR) << "Embedder asked to invalidate cached graphics API "
                        "state but Flutter is not using a graphics API.";
    } else {
      direct_context->resetContext(kAll_GrBackendState);
    }
  }

  void RenderFlutterContentsSkia() {
    auto skia_surface = render_target_->GetSkiaSurface();
    if (!skia_surface) {
      return;
    }

    auto [ok, invalidate_api_state] = render_target_->MaybeMakeCurrent();

    if (invalidate_api_state) {
      InvalidateApiState(*skia_surface);
    }
    if (!ok) {
      FML_LOG(ERROR) << "Could not make the surface current.";
      return;
    }

    // Clear the current render target (most likely EGLSurface) at the
    // end of this scope.
    fml::ScopedCleanupClosure clear_current_surface([&]() {
      auto [ok, invalidate_api_state] = render_target_->MaybeClearCurrent();
      if (invalidate_api_state) {
        InvalidateApiState(*skia_surface);
      }
      if (!ok) {
        FML_LOG(ERROR) << "Could not clear the current surface.";
      }
    });

    auto canvas = skia_surface->getCanvas();
    if (!canvas) {
      return;
    }

    DlSkCanvasAdapter dl_canvas(canvas);
    bool clear_surface = true;
    for (auto c : flutter_contents_) {
      FML_DCHECK(render_target_->GetRenderTargetSize() ==
                 c->GetRenderSurfaceSize());
      c->Render(dl_canvas, clear_surface);
      clear_surface = false;
    }
    dl_canvas.Flush();
  }
#endif  //  !SLIMPELLER

#ifdef IMPELLER_SUPPORTS_RENDERING
  void RenderFlutterContentsImpeller(bool frame_boundary) {
    auto dl_builder = DisplayListBuilder();
    bool clear_surface = true;
    for (auto c : flutter_contents_) {
      FML_DCHECK(render_target_->GetRenderTargetSize() ==
                 c->GetRenderSurfaceSize());
      c->Render(dl_builder, clear_surface);
      clear_surface = false;
    }
    auto display_list = dl_builder.Build();

    auto* impeller_target = render_target_->GetImpellerRenderTarget();
    auto aiks_context = render_target_->GetAiksContext();
    auto cull_rect =
        impeller::Rect::MakeSize(impeller_target->GetRenderTargetSize());

    impeller::RenderToTarget(aiks_context->GetContentContext(),     //
                             *impeller_target,                      //
                             display_list,                          //
                             cull_rect,                             //
                             /*reset_host_buffer=*/frame_boundary,  //
                             /*is_onscreen=*/false                  //
    );
  }
#endif  // IMPELLER_SUPPORTS_RENDERING

  std::vector<PlatformView> platform_views_;
  std::vector<EmbedderExternalView*> flutter_contents_;
  DlRegion flutter_contents_region_;
  std::unique_ptr<EmbedderRenderTarget> render_target_;
  friend class LayerBuilder;
};

/// A layout builder is responsible for building an optimized list of Layers
/// from a list of `EmbedderExternalView`s. Single EmbedderExternalView contains
/// at most one platform view and at most one layer of Flutter contents
/// ('slice'). LayerBuilder is responsible for producing as few Layers from the
/// list of EmbedderExternalViews as possible while maintaining identical visual
/// result.
///
/// Implements https://flutter.dev/go/optimized-platform-view-layers
class LayerBuilder {
 public:
  using RenderTargetProvider =
      std::function<std::unique_ptr<EmbedderRenderTarget>(
          const DlISize& frame_size)>;

  explicit LayerBuilder(DlISize frame_size) : frame_size_(frame_size) {
    layers_.push_back(Layer());
  }

  /// Adds the platform view and/or flutter contents from the
  /// EmbedderExternalView instance.
  ///
  /// This will try to add the content and platform view to an existing layer
  /// if possible. If not, a new layer will be created.
  void AddExternalView(EmbedderExternalView* view) {
    if (view->HasPlatformView()) {
      PlatformView platform_view(view);
      AddPlatformView(platform_view);
    }
    if (view->HasEngineRenderedContents()) {
      AddFlutterContents(view);
    }
  }

  /// Prepares the render targets for all layers that have Flutter contents.
  void PrepareBackingStore(const RenderTargetProvider& target_provider) {
    for (auto& layer : layers_) {
      if (layer.has_flutter_contents()) {
        layer.SetRenderTarget(target_provider(frame_size_));
      }
    }
  }

  /// Renders all layers with Flutter contents to their respective render
  /// targets.
  void Render() {
    // Find the last layer that has Flutter contents.  The frame boundary flag
    // will be set for this layer.
    auto last_flutter_layer_rev_iter =
        std::find_if(layers_.rbegin(), layers_.rend(),
                     [](const Layer& l) { return l.has_flutter_contents(); });
    if (last_flutter_layer_rev_iter == layers_.rend()) {
      return;
    }
    auto last_flutter_layer_iter = last_flutter_layer_rev_iter.base() - 1;

    for (auto iter = layers_.begin(); iter != layers_.end(); iter++) {
      bool frame_boundary = iter == last_flutter_layer_iter;
      if (iter->has_flutter_contents()) {
        iter->RenderFlutterContents(frame_boundary);
      }
    }
  }

  /// Populates EmbedderLayers from layer builder's layers.
  void PushLayers(EmbedderLayers& layers) {
    for (auto& layer : layers_) {
      for (auto& view : layer.platform_views()) {
        auto platform_view_id = view.view_identifier.platform_view_id;
        if (platform_view_id.has_value()) {
          layers.PushPlatformViewLayer(platform_view_id.value(), *view.params);
        }
      }
      if (layer.render_target() != nullptr) {
        layers.PushBackingStoreLayer(layer.render_target()->GetBackingStore(),
                                     layer.coverage());
      }
    }
  }

  /// Removes the render targets from layers and returns them for collection.
  std::vector<std::unique_ptr<EmbedderRenderTarget>>
  ClearAndCollectRenderTargets() {
    std::vector<std::unique_ptr<EmbedderRenderTarget>> result;
    for (auto& layer : layers_) {
      if (layer.render_target() != nullptr) {
        result.push_back(std::move(layer.render_target_));
      }
    }
    layers_.clear();
    return result;
  }

 private:
  void AddPlatformView(PlatformView view) {
    GetLayerForPlatformView(view).AddPlatformView(view);
  }

  void AddFlutterContents(EmbedderExternalView* contents) {
    FML_DCHECK(contents->HasEngineRenderedContents());

    DlRegion region = contents->GetDlRegion();
    GetLayerForFlutterContentsRegion(region).AddFlutterContents(contents,
                                                                region);
  }

  /// Returns the deepest layer to which the platform view can be added. That
  /// would be (whichever comes first):
  /// - First layer from back that has platform view that intersects with this
  ///   view
  /// - Very last layer from back that has surface that doesn't intersect with
  ///   this. That is because layer content renders on top of the platform view.
  Layer& GetLayerForPlatformView(PlatformView view) {
    for (auto iter = layers_.rbegin(); iter != layers_.rend(); ++iter) {
      // This layer has surface that intersects with this view. That means we
      // went one too far and need the layer before this.
      if (iter->IntersectsFlutterContents(view.clipped_frame)) {
        if (iter == layers_.rbegin()) {
          layers_.emplace_back();
          return layers_.back();
        } else {
          --iter;
          return *iter;
        }
      }
      if (iter->IntersectsPlatformView(view.clipped_frame)) {
        return *iter;
      }
    }
    return layers_.front();
  }

  /// Finds layer to which the Flutter content can be added. That would
  /// be first layer from back that has any intersection with this region.
  Layer& GetLayerForFlutterContentsRegion(const DlRegion& region) {
    for (auto iter = layers_.rbegin(); iter != layers_.rend(); ++iter) {
      if (iter->IntersectsPlatformView(region) ||
          iter->IntersectsFlutterContents(region)) {
        return *iter;
      }
    }
    return layers_.front();
  }

  std::vector<Layer> layers_;
  DlISize frame_size_;
};

};  // namespace

void EmbedderExternalViewEmbedder::SubmitFlutterView(
    int64_t flutter_view_id,
    GrDirectContext* context,
    const std::shared_ptr<impeller::AiksContext>& aiks_context,
    std::unique_ptr<SurfaceFrame> frame) {
#ifdef IMPELLER_SUPPORTS_RENDERING
  if (aiks_context) {
    // Pictures the last frame was the final holder of are gone by now.
    aiks_context->GetStaticPictureCache().Collect();
    if (denial_layered_audit_enabled_) {
      static fml::TimePoint last_cache_report;
      const fml::TimePoint now = fml::TimePoint::Now();
      if (now - last_cache_report >= fml::TimeDelta::FromSeconds(5)) {
        last_cache_report = now;
        FML_LOG(IMPORTANT) << "Denial static picture cache "
                           << aiks_context->GetStaticPictureCache().Describe();
      }
    }
  }
#endif  // IMPELLER_SUPPORTS_RENDERING
  if (flutter_view_id < kFlutterImplicitViewId &&
      pending_denial_render_target_) {
    if (composition_order_.size() > 1u || denial_ticket_ != 0) {
      // Cuts were registered, or the scene composer composes the frame: the
      // root is a slice like any other.
      SubmitDenialLayered(flutter_view_id, aiks_context, std::move(frame));
      return;
    }
    if (denial_output_mode_ == DenialOutputMode::kLayeredBuild) {
      // Nothing to layer: draw this tree directly until it changes.
      denial_slices_[flutter_view_id].unlayered_tree = denial_frame_tree_;
    }
    if (auto* audit = DenialLayeredAuditFrame(flutter_view_id)) {
      if (denial_output_mode_ == DenialOutputMode::kLayeredBuild) {
        ++audit->single_slice_frames;
      } else {
        ++audit->direct_frames;
      }
    }
    auto root = pending_views_.find(kRootViewIdentifier);
    FML_DCHECK(root != pending_views_.end());

    if (!pending_denial_render_target_->GetImpellerRenderTarget()) {
      // The scene composer draws every frame of this target and declined
      // this one: keep the output's last frame.
      DenialLogDecline(flutter_view_id, "direct frame without the composer");
      pending_denial_render_target_.reset();
      frame->Submit();
      denial_failed_views_.insert(flutter_view_id);
      return;
    }

    DenialTakeComposerHandover(flutter_view_id, *frame);
    const auto& buffer_damage = frame->submit_info().buffer_damage;
    const bool full_repaint =
        !buffer_damage.has_value() ||
        (!buffer_damage->isEmpty() && buffer_damage->isSimple() &&
         buffer_damage->bounds() == DlIRect::MakeSize(pending_frame_size_));
    if (!buffer_damage.has_value() || !buffer_damage->isEmpty()) {
      if (!root->second->Render(*pending_denial_render_target_, full_repaint,
                                full_repaint)) {
        pending_denial_render_target_.reset();
        frame->Submit();
        denial_failed_views_.insert(flutter_view_id);
        return;
      }
    }

    const auto presentation_time_optional =
        frame->submit_info().presentation_time;
    const uint64_t presentation_time =
        presentation_time_optional.has_value()
            ? presentation_time_optional->ToEpochDelta().ToNanoseconds()
            : 0;
    EmbedderLayers presented_layers(
        pending_frame_size_, pending_device_pixel_ratio_,
        pending_surface_transformation_, presentation_time);
    // The target keeps its previous pixels outside the damage, so all of it
    // is painted content; frame and buffer damage travel with the present.
    presented_layers.PushBackingStoreLayer(
        pending_denial_render_target_->GetBackingStore(),
        {DlIRect::MakeSize(pending_frame_size_)});
    const bool presented = presented_layers.InvokePresentCallback(
        flutter_view_id, present_callback_);

    // The embedder owns the FBO allocation. Releasing this temporary wrapper
    // only ends Flutter's borrow; the root frame then delivers the exact frame
    // and buffer damage through present-with-info.
    pending_denial_render_target_.reset();
    if (!frame->Submit() || !presented) {
      // Nothing reached the screen: the rasterizer keeps the tree for the
      // next output tick.
      denial_failed_views_.insert(flutter_view_id);
    }
    return;
  }

  // The unordered_map render_target_cache creates a new entry if the view ID is
  // unrecognized.
  EmbedderRenderTargetCache& render_target_cache =
      render_target_caches_[flutter_view_id];
  DlRect _rect = DlRect::MakeSize(pending_frame_size_)
                     .TransformAndClipBounds(pending_surface_transformation_);

  LayerBuilder builder(DlIRect::RoundOut(_rect).GetSize());

  for (auto view_id : composition_order_) {
    auto& view = pending_views_[view_id];
    builder.AddExternalView(view.get());
  }

  builder.PrepareBackingStore([&](const DlISize& frame_size) {
    if (!avoid_backing_store_cache_) {
      std::unique_ptr<EmbedderRenderTarget> target =
          render_target_cache.GetRenderTarget(
              EmbedderExternalView::RenderTargetDescriptor(frame_size));
      if (target != nullptr) {
        return target;
      }
    }
    auto config = MakeBackingStoreConfig(flutter_view_id, frame_size);
    return create_render_target_callback_(context, aiks_context, config);
  });

  // This is where unused render targets will be collected. Control may flow
  // to the embedder. Here, the embedder has the opportunity to trample on the
  // OpenGL context.
  //
  // For optimum performance, we should tell the render target cache to clear
  // its unused entries before allocating new ones. This collection step
  // before allocating new render targets ameliorates peak memory usage within
  // the frame. But, this causes an issue in a known internal embedder. To
  // work around this issue while that embedder migrates, collection of render
  // targets is deferred after the presentation.
  //
  // @warning: Embedder may trample on our OpenGL context here.
  auto deferred_cleanup_render_targets =
      render_target_cache.ClearAllRenderTargetsInCache();

#if !SLIMPELLER
  // The OpenGL context could have been trampled by the embedder at this point
  // as it attempted to collect old render targets and create new ones. Tell
  // Skia to not rely on existing bindings.
  if (context) {
    context->resetContext(kAll_GrBackendState);
  }
#endif  //  !SLIMPELLER

  builder.Render();

#if !SLIMPELLER
  // We are going to be transferring control back over to the embedder there
  // the context may be trampled upon again. Flush all operations to the
  // underlying rendering API.
  //
  // @warning: Embedder may trample on our OpenGL context here.
  if (context) {
    context->flushAndSubmit();
  }
#endif  //  !SLIMPELLER

  {
    auto presentation_time_optional = frame->submit_info().presentation_time;
    uint64_t presentation_time =
        presentation_time_optional.has_value()
            ? presentation_time_optional->ToEpochDelta().ToNanoseconds()
            : 0;

    // Submit the scribbled layer to the embedder for presentation.
    //
    // @warning: Embedder may trample on our OpenGL context here.
    EmbedderLayers presented_layers(
        pending_frame_size_, pending_device_pixel_ratio_,
        pending_surface_transformation_, presentation_time);

    builder.PushLayers(presented_layers);

    presented_layers.InvokePresentCallback(flutter_view_id, present_callback_);
  }

  // See why this is necessary in the comment where this collection in
  // realized.
  //
  // @warning: Embedder may trample on our OpenGL context here.
  deferred_cleanup_render_targets.clear();

  auto render_targets = builder.ClearAndCollectRenderTargets();
  for (auto& render_target : render_targets) {
    if (!avoid_backing_store_cache_) {
      render_target_cache.CacheRenderTarget(std::move(render_target));
    }
  }

  frame->Submit();
}

// Denial layered composition ------------------------------------------------

namespace {

// Replays a cut's accumulated transforms, clips and opacity onto the
// composition canvas, exactly as the state stack would have applied them to
// the inline paint. Opacity is folded into the entry's paint. The first
// `applied` mutators are already on the canvas: those of an open material,
// which the cuts it contains share as the bottom of their own stacks.
void DenialReplayMutators(DlCanvas& canvas,
                          const MutatorsStack& mutators,
                          size_t applied,
                          DlPaint& paint) {
  auto it = mutators.Begin() + std::min(applied, mutators.stack_count());
  for (; it != mutators.End(); ++it) {
    const auto& mutator = *it;
    switch (mutator->GetType()) {
      case MutatorType::kClipRect:
        canvas.ClipRect(mutator->GetRect(), DlClipOp::kIntersect, false);
        break;
      case MutatorType::kClipRRect:
        canvas.ClipRoundRect(mutator->GetRRect(), DlClipOp::kIntersect, true);
        break;
      case MutatorType::kClipRSE:
        canvas.ClipRoundSuperellipse(mutator->GetRSE(), DlClipOp::kIntersect,
                                     true);
        break;
      case MutatorType::kClipPath:
        canvas.ClipPath(mutator->GetPath(), DlClipOp::kIntersect, true);
        break;
      case MutatorType::kTransform:
        canvas.Transform(mutator->GetMatrix());
        break;
      case MutatorType::kOpacity:
        paint.setOpacity(paint.getOpacity() * mutator->GetAlphaFloat());
        break;
      case MutatorType::kBackdropFilter:
      case MutatorType::kBackdropClipRect:
      case MutatorType::kBackdropClipRRect:
      case MutatorType::kBackdropClipRSuperellipse:
      case MutatorType::kBackdropClipPath:
        break;
    }
  }
}

#ifdef IMPELLER_SUPPORTS_RENDERING
// Slice storage extents are rounded up so small layout jitter fits.
constexpr int32_t kDenialSliceGranularity = 64;

int32_t DenialRoundSliceExtent(int32_t extent) {
  const int32_t rounded =
      (extent + kDenialSliceGranularity - 1) / kDenialSliceGranularity;
  return std::max(rounded, 1) * kDenialSliceGranularity;
}

// Blitting a slice rect by rect pays per draw; the rects are worth it only
// when few and markedly smaller than the bounds.
constexpr size_t kDenialSliceRectLimit = 32;
constexpr uint64_t kDenialSliceRectAreaPercent = 75;

uint64_t DenialSliceArea(const DlISize& size) {
  return static_cast<uint64_t>(size.width) * static_cast<uint64_t>(size.height);
}

// The parts of `bounds` a slice paints: its region's disjoint rects, or the
// bounds alone when the rects are too many or save too little. Rects must
// stay disjoint, since an overlap would blend its pixels twice.
void DenialSliceRects(const DlRegion& region,
                      const DlIRect& bounds,
                      std::vector<DlIRect>& rects) {
  rects.clear();
  uint64_t area = 0;
  for (const DlIRect& rect : region.getRects()) {
    const auto clipped = rect.Intersection(bounds);
    if (clipped.has_value() && !clipped->IsEmpty()) {
      rects.push_back(*clipped);
      area += DenialSliceArea(clipped->GetSize());
    }
  }
  if (rects.empty() || rects.size() > kDenialSliceRectLimit ||
      area * 100 >
          DenialSliceArea(bounds.GetSize()) * kDenialSliceRectAreaPercent) {
    rects.assign(1, bounds);
  }
}

// Audit diagnostics: captures the nested display list of one
// DrawDisplayList op.
class DenialNestedCapture final : public virtual DlOpReceiver,
                                  private IgnoreAttributeDispatchHelper,
                                  private IgnoreClipDispatchHelper,
                                  private IgnoreTransformDispatchHelper,
                                  private IgnoreDrawDispatchHelper {
 public:
  void drawDisplayList(const sk_sp<DisplayList> display_list,
                       DlScalar opacity) override {
    nested = display_list;
  }
  sk_sp<DisplayList> nested;
};

// Lists the ops of `display_list` whose bounds cover at least `threshold`
// pixels, descending into nested display lists up to `depth` levels.
void DenialDescribeLargeOps(const sk_sp<DisplayList>& display_list,
                            uint64_t threshold,
                            int depth,
                            std::ostringstream& out) {
  const auto rtree = display_list->rtree();
  if (!rtree) {
    out << " [no-rtree ops=" << display_list->op_count(true) << "]";
    return;
  }
  int shown = 0;
  for (int i = 0; i < rtree->leaf_count() && shown < 4; ++i) {
    const DlIRect leaf = DlIRect::RoundOut(rtree->bounds(i));
    if (static_cast<uint64_t>(leaf.GetWidth()) * leaf.GetHeight() < threshold) {
      continue;
    }
    const int id = rtree->id(i);
    const auto type = display_list->GetOpType(id);
    out << " op" << id << ":type" << static_cast<int>(type) << "@"
        << leaf.GetLeft() << "," << leaf.GetTop() << "," << leaf.GetWidth()
        << "x" << leaf.GetHeight();
    ++shown;
    if (type == DisplayListOpType::kDrawDisplayList && depth > 0) {
      DenialNestedCapture capture;
      display_list->Dispatch(capture, id);
      if (capture.nested) {
        out << " {ops=" << capture.nested->op_count(true)
            << " unbounded=" << capture.nested->root_is_unbounded();
        DenialDescribeLargeOps(capture.nested, threshold, depth - 1, out);
        out << " }";
      }
    }
  }
}

// Whether two retained pictures draw alike: the same object, or equal ops
// over equal bounds.
bool DenialSamePicture(const sk_sp<DisplayList>& a,
                       const sk_sp<DisplayList>& b) {
  return a == b ||
         (a && b && a->GetBounds() == b->GetBounds() && a->Equals(b.get()));
}

DlRect DenialBakedClipBounds(
    const EmbedderExternalViewEmbedder::DenialBakedClip& clip);

// Slices of more top-level ops or more retained pictures are not searched for
// a rigidly-moving placed group.
constexpr uint32_t kDenialSoleOpLimit = 64;
constexpr uint32_t kDenialGroupOpLimit = 512;
constexpr size_t kDenialGroupMaxItems = 64;

// Captures a slice that draws 1..kDenialGroupMaxItems retained pictures (and no
// direct primitive draws) under translation-and-scale matrices. When a later
// build moves or scales the entire group rigidly, the group is rasterized once
// into anchor-picture space and blitted via DenialPlace without re-rasterizing
// any child picture.
class DenialGroupCapture final : public virtual DlOpReceiver,
                                 private IgnoreAttributeDispatchHelper {
 public:
  using BakedClip = EmbedderExternalViewEmbedder::DenialBakedClip;
  using GroupItem = EmbedderExternalViewEmbedder::DenialGroupItem;

  // What a save layer is drawn with.
  void setColor(DlColor color) override { alpha_ = color.getAlphaF(); }
  void setBlendMode(DlBlendMode mode) override { blend_ = mode; }
  void setColorFilter(const DlColorFilter* filter) override {
    color_filter_ = filter != nullptr;
  }
  void setImageFilter(const DlImageFilter* filter) override {
    image_filter_ = filter != nullptr;
  }
  void setInvertColors(bool invert) override { invert_ = invert; }

  void save() override { stack_.push_back(state_); }
  // A save layer that only fades its content multiplies the group opacity;
  // any filter, blend or backdrop fails the capture. Bounds the caller gave
  // clip the content.
  void saveLayer(const DlRect& bounds,
                 const SaveLayerOptions options,
                 const DlImageFilter* backdrop,
                 std::optional<int64_t> backdrop_id) override {
    stack_.push_back(state_);
    if (backdrop || options.contains_backdrop_filter()) {
      Fail();
      return;
    }
    if (options.renders_with_attributes()) {
      if (blend_ != DlBlendMode::kSrcOver || color_filter_ || image_filter_ ||
          invert_) {
        Fail();
        return;
      }
      state_.opacity *= alpha_;
    }
    if (options.bounds_from_caller()) {
      clipRect(bounds, DlClipOp::kIntersect, false);
    }
  }
  void restore() override {
    if (!stack_.empty()) {
      state_ = stack_.back();
      stack_.pop_back();
    }
  }
  void translate(DlScalar tx, DlScalar ty) override {
    state_.matrix = state_.matrix * DlMatrix::MakeTranslation({tx, ty, 0});
  }
  void scale(DlScalar sx, DlScalar sy) override {
    state_.matrix = state_.matrix * DlMatrix::MakeScale({sx, sy, 1});
  }
  void rotate(DlScalar degrees) override { state_.invalid_transform = true; }
  void skew(DlScalar sx, DlScalar sy) override {
    state_.invalid_transform = true;
  }
  // clang-format off
  void transform2DAffine(DlScalar mxx, DlScalar mxy, DlScalar mxt,
                         DlScalar myx, DlScalar myy, DlScalar myt) override {
    state_.matrix = state_.matrix * DlMatrix::MakeRow(mxx, mxy, 0, mxt,
                                                      myx, myy, 0, myt,
                                                      0, 0, 1, 0,
                                                      0, 0, 0, 1);
  }
  void transformFullPerspective(
      DlScalar mxx, DlScalar mxy, DlScalar mxz, DlScalar mxt,
      DlScalar myx, DlScalar myy, DlScalar myz, DlScalar myt,
      DlScalar mzx, DlScalar mzy, DlScalar mzz, DlScalar mzt,
      DlScalar mwx, DlScalar mwy, DlScalar mwz, DlScalar mwt) override {
    state_.matrix = state_.matrix * DlMatrix::MakeRow(mxx, mxy, mxz, mxt,
                                                      myx, myy, myz, myt,
                                                      mzx, mzy, mzz, mzt,
                                                      mwx, mwy, mwz, mwt);
  }
  // clang-format on
  void transformReset() override {
    state_.matrix = DlMatrix();
    state_.invalid_transform = false;
  }
  void clipRect(const DlRect& rect, DlClipOp clip_op, bool is_aa) override {
    if (state_.invalid_transform || !state_.matrix.IsTranslationScaleOnly()) {
      state_.invalid_clip = true;
      return;
    }
    if (clip_op != DlClipOp::kIntersect || is_aa) {
      Bake({.kind = BakedClip::Kind::kRect, .rect = rect}, clip_op, is_aa);
      return;
    }
    const DlRect mapped = rect.TransformAndClipBounds(state_.matrix);
    state_.clip = state_.clip.has_value()
                      ? state_.clip->Intersection(mapped).value_or(DlRect())
                      : mapped;
  }
  void clipOval(const DlRect& bounds, DlClipOp clip_op, bool is_aa) override {
    Bake({.kind = BakedClip::Kind::kOval, .rect = bounds}, clip_op, is_aa);
  }
  void clipRoundRect(const DlRoundRect& rrect,
                     DlClipOp clip_op,
                     bool is_aa) override {
    Bake({.kind = BakedClip::Kind::kRoundRect, .round_rect = rrect}, clip_op,
         is_aa);
  }
  void clipRoundSuperellipse(const DlRoundSuperellipse& rse,
                             DlClipOp clip_op,
                             bool is_aa) override {
    Bake({.kind = BakedClip::Kind::kRoundSuperellipse,
          .round_superellipse = rse},
         clip_op, is_aa);
  }
  void clipPath(const DlPath& path, DlClipOp clip_op, bool is_aa) override {
    state_.invalid_clip = true;
  }

  // Reject any direct primitive draw so captured items are always exhaustive.
  void drawColor(DlColor, DlBlendMode) override { Fail(); }
  void drawPaint() override { Fail(); }
  void drawLine(const DlPoint&, const DlPoint&) override { Fail(); }
  void drawDashedLine(const DlPoint&,
                      const DlPoint&,
                      DlScalar,
                      DlScalar) override {
    Fail();
  }
  void drawRect(const DlRect&) override { Fail(); }
  void drawOval(const DlRect&) override { Fail(); }
  void drawCircle(const DlPoint&, DlScalar) override { Fail(); }
  void drawRoundRect(const DlRoundRect&) override { Fail(); }
  void drawDiffRoundRect(const DlRoundRect&, const DlRoundRect&) override {
    Fail();
  }
  void drawRoundSuperellipse(const DlRoundSuperellipse&) override { Fail(); }
  void drawPath(const DlPath&) override { Fail(); }
  void drawArc(const DlRect&, DlScalar, DlScalar, bool) override { Fail(); }
  void drawPoints(DlPointMode, uint32_t, const DlPoint[]) override { Fail(); }
  void drawVertices(const std::shared_ptr<DlVertices>&, DlBlendMode) override {
    Fail();
  }
  void drawImage(const sk_sp<DlImage>,
                 const DlPoint&,
                 DlImageSampling,
                 bool) override {
    Fail();
  }
  void drawImageRect(const sk_sp<DlImage>,
                     const DlRect&,
                     const DlRect&,
                     DlImageSampling,
                     bool,
                     DlSrcRectConstraint) override {
    Fail();
  }
  void drawImageNine(const sk_sp<DlImage>,
                     const DlIRect&,
                     const DlRect&,
                     DlFilterMode,
                     bool) override {
    Fail();
  }
  void drawAtlas(const sk_sp<DlImage>,
                 const DlRSTransform[],
                 const DlRect[],
                 const DlColor[],
                 int,
                 DlBlendMode,
                 DlImageSampling,
                 const DlRect*,
                 bool) override {
    Fail();
  }
  void drawText(const std::shared_ptr<DlText>&, DlScalar, DlScalar) override {
    Fail();
  }
  void drawShadow(const DlPath&,
                  const DlColor,
                  const DlScalar,
                  bool,
                  DlScalar) override {
    Fail();
  }

  void drawDisplayList(const sk_sp<DisplayList> display_list,
                       DlScalar opacity) override {
    if (failed_ || !display_list ||
        raw_items_.size() >= kDenialGroupMaxItems || state_.invalid_transform ||
        state_.invalid_clip || !(state_.opacity * opacity > 0) ||
        !state_.matrix.IsTranslationScaleOnly() ||
        std::abs(state_.matrix.m[0]) <= 1e-6f ||
        std::abs(state_.matrix.m[5]) <= 1e-6f) {
      Fail();
      return;
    }
    raw_items_.push_back({.picture = display_list,
                          .matrix = state_.matrix,
                          .opacity = state_.opacity * opacity,
                          .clip = state_.clip,
                          .baked = state_.baked});
  }

  bool Finalize(const DlMatrix& surface_transform) {
    if (failed_ || raw_items_.empty()) {
      return false;
    }
    const DlMatrix anchor = raw_items_[0].matrix;
    matrix = surface_transform * anchor;
    if (!matrix.IsTranslationScaleOnly() || std::abs(matrix.m[0]) <= 1e-6f ||
        std::abs(matrix.m[5]) <= 1e-6f) {
      return false;
    }
    const DlMatrix anchor_inv = anchor.Invert();
    bool shared_clip = true;
    const std::optional<DlRect>& first_clip = raw_items_[0].clip;
    constexpr DlScalar kClipEps = 1.0f / 64.0f;
    for (size_t i = 1; i < raw_items_.size(); ++i) {
      if (raw_items_[i].clip.has_value() != first_clip.has_value()) {
        shared_clip = false;
        break;
      }
      if (first_clip.has_value()) {
        const DlRect& a = *first_clip;
        const DlRect& b = *raw_items_[i].clip;
        if (std::abs(a.GetLeft() - b.GetLeft()) > kClipEps ||
            std::abs(a.GetTop() - b.GetTop()) > kClipEps ||
            std::abs(a.GetRight() - b.GetRight()) > kClipEps ||
            std::abs(a.GetBottom() - b.GetBottom()) > kClipEps) {
          shared_clip = false;
          break;
        }
      }
    }
    clip = shared_clip ? first_clip : std::nullopt;
    const bool single = raw_items_.size() == 1;
    group_opacity = single ? raw_items_[0].opacity : 1.0f;
    items.clear();
    items.reserve(raw_items_.size());
    std::optional<DlRect> bounds_acc;
    for (RawItem& raw : raw_items_) {
      GroupItem item;
      item.picture = std::move(raw.picture);
      item.relative_matrix = anchor_inv * raw.matrix;
      item.opacity = single ? 1.0f : raw.opacity;
      item.baked = std::move(raw.baked);
      if (!shared_clip && raw.clip.has_value()) {
        BakedClip rect_clip;
        rect_clip.kind = BakedClip::Kind::kRect;
        rect_clip.rect = *raw.clip;
        rect_clip.matrix = DlMatrix();
        rect_clip.op = DlClipOp::kIntersect;
        rect_clip.antialias = false;
        item.baked.push_back(rect_clip);
      }
      for (BakedClip& c : item.baked) {
        c.matrix = anchor_inv * c.matrix;
      }
      DlRect local = item.picture->GetBounds().TransformAndClipBounds(
          item.relative_matrix);
      for (const BakedClip& c : item.baked) {
        if (c.op == DlClipOp::kIntersect) {
          local =
              local
                  .Intersection(DenialBakedClipBounds(c).TransformAndClipBounds(
                      c.matrix))
                  .value_or(DlRect());
        }
      }
      if (!local.IsEmpty()) {
        bounds_acc = bounds_acc.has_value() ? bounds_acc->Union(local) : local;
      }
      items.push_back(std::move(item));
    }
    if (!bounds_acc.has_value() || bounds_acc->IsEmpty()) {
      items.clear();
      return false;
    }
    group_bounds = *bounds_acc;
    return true;
  }

  std::vector<GroupItem> items;
  DlScalar group_opacity = 1;
  DlMatrix matrix;
  std::optional<DlRect> clip;
  DlRect group_bounds;

 private:
  struct State {
    DlMatrix matrix;
    std::optional<DlRect> clip;
    std::vector<BakedClip> baked;
    DlScalar opacity = 1;
    bool invalid_transform = false;
    bool invalid_clip = false;
  };
  struct RawItem {
    sk_sp<DisplayList> picture;
    DlMatrix matrix;
    DlScalar opacity = 1;
    std::optional<DlRect> clip;
    std::vector<BakedClip> baked;
  };

  void Bake(BakedClip baked_clip, DlClipOp clip_op, bool is_aa) {
    if (state_.invalid_transform || !state_.matrix.IsTranslationScaleOnly()) {
      state_.invalid_clip = true;
      return;
    }
    baked_clip.matrix = state_.matrix;
    baked_clip.op = clip_op;
    baked_clip.antialias = is_aa;
    state_.baked.push_back(baked_clip);
  }
  void Fail() { failed_ = true; }

  State state_;
  std::vector<State> stack_;
  std::vector<RawItem> raw_items_;
  bool failed_ = false;
  DlScalar alpha_ = 1;
  DlBlendMode blend_ = DlBlendMode::kSrcOver;
  bool color_filter_ = false;
  bool image_filter_ = false;
  bool invert_ = false;
};

// Captures a slice that draws a single solid-color filled rectangle (directly
// or through one nested DisplayList) under a translation-and-scale transform
// and pixel-aligned intersecting rect clips. Such slices (shade dim scrims,
// PIN scrims) can be composed from a tiny 64x64 opaque RGB tile multiplied by
// opacity instead of allocating and clearing a full-screen render target on
// every alpha tick.
class DenialSolidCapture final : public virtual DlOpReceiver,
                                 private IgnoreAttributeDispatchHelper {
 public:
  void setDrawStyle(DlDrawStyle style) override { style_ = style; }
  void setColor(DlColor color) override { color_ = color; }
  void setBlendMode(DlBlendMode mode) override { blend_ = mode; }
  void setColorSource(const DlColorSource* source) override {
    color_source_ = source != nullptr;
  }
  void setColorFilter(const DlColorFilter* filter) override {
    color_filter_ = filter != nullptr;
  }
  void setMaskFilter(const DlMaskFilter* filter) override {
    mask_filter_ = filter != nullptr;
  }
  void setImageFilter(const DlImageFilter* filter) override {
    image_filter_ = filter != nullptr;
  }
  void setInvertColors(bool invert) override { invert_ = invert; }

  void save() override { stack_.push_back(state_); }
  void saveLayer(const DlRect& bounds,
                 const SaveLayerOptions options,
                 const DlImageFilter* backdrop,
                 std::optional<int64_t> backdrop_id) override {
    stack_.push_back(state_);
    if (backdrop || options.contains_backdrop_filter()) {
      failed_ = true;
      return;
    }
    if (options.renders_with_attributes()) {
      if (blend_ != DlBlendMode::kSrcOver || color_filter_ || image_filter_ ||
          invert_) {
        failed_ = true;
        return;
      }
      state_.opacity *= color_.getAlphaF();
    }
    if (options.bounds_from_caller()) {
      clipRect(bounds, DlClipOp::kIntersect, false);
    }
  }
  void restore() override {
    if (!stack_.empty()) {
      state_ = stack_.back();
      stack_.pop_back();
    }
  }
  void translate(DlScalar tx, DlScalar ty) override {
    state_.matrix = state_.matrix * DlMatrix::MakeTranslation({tx, ty, 0});
  }
  void scale(DlScalar sx, DlScalar sy) override {
    state_.matrix = state_.matrix * DlMatrix::MakeScale({sx, sy, 1});
  }
  void rotate(DlScalar degrees) override {
    if (!found_) {
      failed_ = true;
    }
  }
  void skew(DlScalar sx, DlScalar sy) override {
    if (!found_) {
      failed_ = true;
    }
  }
  // clang-format off
  void transform2DAffine(DlScalar mxx, DlScalar mxy, DlScalar mxt,
                         DlScalar myx, DlScalar myy, DlScalar myt) override {
    state_.matrix = state_.matrix * DlMatrix::MakeRow(mxx, mxy, 0, mxt,
                                                      myx, myy, 0, myt,
                                                      0, 0, 1, 0,
                                                      0, 0, 0, 1);
  }
  void transformFullPerspective(
      DlScalar mxx, DlScalar mxy, DlScalar mxz, DlScalar mxt,
      DlScalar myx, DlScalar myy, DlScalar myz, DlScalar myt,
      DlScalar mzx, DlScalar mzy, DlScalar mzz, DlScalar mzt,
      DlScalar mwx, DlScalar mwy, DlScalar mwz, DlScalar mwt) override {
    state_.matrix = state_.matrix * DlMatrix::MakeRow(mxx, mxy, mxz, mxt,
                                                      myx, myy, myz, myt,
                                                      mzx, mzy, mzz, mzt,
                                                      mwx, mwy, mwz, mwt);
  }
  // clang-format on
  void transformReset() override { state_.matrix = DlMatrix(); }
  void clipRect(const DlRect& rect, DlClipOp clip_op, bool is_aa) override {
    // Clips pushed after the sole draw (for example while descending toward a
    // following material cut) have no effect on the already-captured rect;
    // any subsequent draw op still rejects the capture via `found_`.
    if (found_) {
      return;
    }
    if (clip_op != DlClipOp::kIntersect ||
        !state_.matrix.IsTranslationScaleOnly()) {
      failed_ = true;
      return;
    }
    const DlRect mapped = rect.TransformAndClipBounds(state_.matrix);
    if (is_aa) {
      constexpr DlScalar kEdgeSlack = 1.0f / 64.0f;
      const auto near_int = [](DlScalar v) {
        return std::abs(v - std::round(v)) <= kEdgeSlack;
      };
      if (!near_int(mapped.GetLeft()) || !near_int(mapped.GetTop()) ||
          !near_int(mapped.GetRight()) || !near_int(mapped.GetBottom())) {
        failed_ = true;
        return;
      }
    }
    state_.clip = state_.clip.has_value()
                      ? state_.clip->Intersection(mapped).value_or(DlRect())
                      : mapped;
  }
  void clipOval(const DlRect&, DlClipOp, bool) override {
    if (!found_) {
      failed_ = true;
    }
  }
  void clipRoundRect(const DlRoundRect&, DlClipOp, bool) override {
    if (!found_) {
      failed_ = true;
    }
  }
  void clipRoundSuperellipse(const DlRoundSuperellipse&,
                             DlClipOp,
                             bool) override {
    if (!found_) {
      failed_ = true;
    }
  }
  void clipPath(const DlPath&, DlClipOp, bool) override {
    if (!found_) {
      failed_ = true;
    }
  }

  void drawColor(DlColor, DlBlendMode) override { failed_ = true; }
  void drawPaint() override { failed_ = true; }
  void drawLine(const DlPoint&, const DlPoint&) override { failed_ = true; }
  void drawDashedLine(const DlPoint&,
                      const DlPoint&,
                      DlScalar,
                      DlScalar) override {
    failed_ = true;
  }
  void drawOval(const DlRect&) override { failed_ = true; }
  void drawCircle(const DlPoint&, DlScalar) override { failed_ = true; }
  void drawRoundRect(const DlRoundRect&) override { failed_ = true; }
  void drawDiffRoundRect(const DlRoundRect&, const DlRoundRect&) override {
    failed_ = true;
  }
  void drawRoundSuperellipse(const DlRoundSuperellipse&) override {
    failed_ = true;
  }
  void drawPath(const DlPath&) override { failed_ = true; }
  void drawArc(const DlRect&, DlScalar, DlScalar, bool) override {
    failed_ = true;
  }
  void drawPoints(DlPointMode, uint32_t, const DlPoint[]) override {
    failed_ = true;
  }
  void drawVertices(const std::shared_ptr<DlVertices>&, DlBlendMode) override {
    failed_ = true;
  }
  void drawImage(const sk_sp<DlImage>,
                 const DlPoint&,
                 DlImageSampling,
                 bool) override {
    failed_ = true;
  }
  void drawImageRect(const sk_sp<DlImage>,
                     const DlRect&,
                     const DlRect&,
                     DlImageSampling,
                     bool,
                     DlSrcRectConstraint) override {
    failed_ = true;
  }
  void drawImageNine(const sk_sp<DlImage>,
                     const DlIRect&,
                     const DlRect&,
                     DlFilterMode,
                     bool) override {
    failed_ = true;
  }
  void drawAtlas(const sk_sp<DlImage>,
                 const DlRSTransform[],
                 const DlRect[],
                 const DlColor[],
                 int,
                 DlBlendMode,
                 DlImageSampling,
                 const DlRect*,
                 bool) override {
    failed_ = true;
  }
  void drawText(const std::shared_ptr<DlText>&, DlScalar, DlScalar) override {
    failed_ = true;
  }
  void drawShadow(const DlPath&,
                  const DlColor,
                  const DlScalar,
                  bool,
                  DlScalar) override {
    failed_ = true;
  }

  void drawDisplayList(const sk_sp<DisplayList> display_list,
                       DlScalar opacity) override {
    if (failed_ || found_ || depth_ > 0 || !display_list ||
        display_list->op_count(false) > 16 ||
        !state_.matrix.IsTranslationScaleOnly()) {
      failed_ = true;
      return;
    }
    const DlDrawStyle saved_style = style_;
    const DlColor saved_color = color_;
    const DlBlendMode saved_blend = blend_;
    const bool saved_cs = color_source_;
    const bool saved_cf = color_filter_;
    const bool saved_mf = mask_filter_;
    const bool saved_if = image_filter_;
    const bool saved_inv = invert_;
    stack_.push_back(state_);
    state_.opacity *= opacity;
    style_ = DlDrawStyle::kFill;
    color_ = DlColor::kBlack();
    blend_ = DlBlendMode::kSrcOver;
    color_source_ = false;
    color_filter_ = false;
    mask_filter_ = false;
    image_filter_ = false;
    invert_ = false;
    ++depth_;
    display_list->Dispatch(*this);
    --depth_;
    state_ = stack_.back();
    stack_.pop_back();
    style_ = saved_style;
    color_ = saved_color;
    blend_ = saved_blend;
    color_source_ = saved_cs;
    color_filter_ = saved_cf;
    mask_filter_ = saved_mf;
    image_filter_ = saved_if;
    invert_ = saved_inv;
  }

  void drawRect(const DlRect& rect) override {
    if (failed_ || found_ || style_ != DlDrawStyle::kFill ||
        blend_ != DlBlendMode::kSrcOver || color_source_ || color_filter_ ||
        mask_filter_ || image_filter_ || invert_ ||
        !state_.matrix.IsTranslationScaleOnly()) {
      failed_ = true;
      return;
    }
    DlRect mapped = rect.TransformAndClipBounds(state_.matrix);
    if (state_.clip.has_value()) {
      mapped = mapped.Intersection(*state_.clip).value_or(DlRect());
    }
    if (mapped.IsEmpty()) {
      failed_ = true;
      return;
    }
    const DlScalar alpha = color_.getAlphaF() * state_.opacity;
    if (!(alpha > 0)) {
      failed_ = true;
      return;
    }
    solid_rect = mapped;
    solid_color = color_.withAlpha(0xFF);
    solid_opacity = alpha;
    found_ = true;
  }

  bool ok() const { return !failed_ && found_; }

  DlRect solid_rect;
  DlColor solid_color = DlColor::kBlack();
  DlScalar solid_opacity = 1;

 private:
  struct State {
    DlMatrix matrix;
    std::optional<DlRect> clip;
    DlScalar opacity = 1;
  };

  State state_;
  std::vector<State> stack_;
  int depth_ = 0;
  bool failed_ = false;
  bool found_ = false;
  DlDrawStyle style_ = DlDrawStyle::kFill;
  DlColor color_ = DlColor::kBlack();
  DlBlendMode blend_ = DlBlendMode::kSrcOver;
  bool color_source_ = false;
  bool color_filter_ = false;
  bool mask_filter_ = false;
  bool image_filter_ = false;
  bool invert_ = false;
};

DlRect DenialBakedClipBounds(
    const EmbedderExternalViewEmbedder::DenialBakedClip& clip) {
  using Kind = EmbedderExternalViewEmbedder::DenialBakedClip::Kind;
  switch (clip.kind) {
    case Kind::kRect:
    case Kind::kOval:
      return clip.rect;
    case Kind::kRoundRect:
      return clip.round_rect.GetBounds();
    case Kind::kRoundSuperellipse:
      return clip.round_superellipse.GetBounds();
  }
  return clip.rect;
}

// Whether two pictures' baked clips cut them alike: the same shapes, in
// the same place within a 64th of a picture unit.
bool DenialSameClips(
    const std::vector<EmbedderExternalViewEmbedder::DenialBakedClip>& a,
    const std::vector<EmbedderExternalViewEmbedder::DenialBakedClip>& b);

// Applies `clips` (in picture space) to `builder`, whose transform maps
// picture space by `matrix`, and leaves that transform.
void DenialApplyBakedClips(
    DisplayListBuilder& builder,
    const DlMatrix& matrix,
    const std::vector<EmbedderExternalViewEmbedder::DenialBakedClip>& clips) {
  if (clips.empty()) {
    builder.Transform(matrix);
    return;
  }
  using Kind = EmbedderExternalViewEmbedder::DenialBakedClip::Kind;
  for (const auto& clip : clips) {
    builder.SetTransform(matrix * clip.matrix);
    switch (clip.kind) {
      case Kind::kRect:
        builder.ClipRect(clip.rect, clip.op, clip.antialias);
        break;
      case Kind::kOval:
        builder.ClipOval(clip.rect, clip.op, clip.antialias);
        break;
      case Kind::kRoundRect:
        builder.ClipRoundRect(clip.round_rect, clip.op, clip.antialias);
        break;
      case Kind::kRoundSuperellipse:
        builder.ClipRoundSuperellipse(clip.round_superellipse, clip.op,
                                      clip.antialias);
        break;
    }
  }
  builder.SetTransform(matrix);
}

// Whether `display_list` holds a single drawing op. The capture ignores
// draws; the R-tree indexes every recorded one (split into rectangles that
// share its id).
bool DenialSingleDraw(const sk_sp<DisplayList>& display_list) {
  const auto rtree = display_list->rtree();
  if (!rtree || rtree->leaf_count() < 1) {
    return false;
  }
  for (int i = 1; i < rtree->leaf_count(); ++i) {
    if (rtree->id(i) != rtree->id(0)) {
      return false;
    }
  }
  return true;
}

// Whether a picture lands on the same target pixels under both matrices,
// within a 64th of a pixel at every edge.
bool DenialSamePlace(const DlMatrix& a,
                     const DlMatrix& b,
                     const DlRect& local) {
  const DlRect pa = local.TransformAndClipBounds(a);
  const DlRect pb = local.TransformAndClipBounds(b);
  constexpr DlScalar kSlack = 1.0f / 64.0f;
  return std::abs(pa.GetLeft() - pb.GetLeft()) <= kSlack &&
         std::abs(pa.GetTop() - pb.GetTop()) <= kSlack &&
         std::abs(pa.GetRight() - pb.GetRight()) <= kSlack &&
         std::abs(pa.GetBottom() - pb.GetBottom()) <= kSlack;
}

bool DenialSameClips(
    const std::vector<EmbedderExternalViewEmbedder::DenialBakedClip>& a,
    const std::vector<EmbedderExternalViewEmbedder::DenialBakedClip>& b) {
  if (a.size() != b.size()) {
    return false;
  }
  for (size_t i = 0; i < a.size(); ++i) {
    const auto& x = a[i];
    const auto& y = b[i];
    if (x.kind != y.kind || x.op != y.op || x.antialias != y.antialias ||
        x.rect != y.rect || !(x.round_rect == y.round_rect) ||
        !(x.round_superellipse == y.round_superellipse) ||
        !DenialSamePlace(x.matrix, y.matrix, DenialBakedClipBounds(x))) {
      return false;
    }
  }
  return true;
}

bool DenialSameGroup(
    const std::vector<EmbedderExternalViewEmbedder::DenialGroupItem>& a,
    const std::vector<EmbedderExternalViewEmbedder::DenialGroupItem>& b) {
  if (a.size() != b.size() || a.empty()) {
    return false;
  }
  for (size_t i = 0; i < a.size(); ++i) {
    if (std::abs(a[i].opacity - b[i].opacity) > 1e-4f ||
        !DenialSamePicture(a[i].picture, b[i].picture) ||
        !DenialSamePlace(a[i].relative_matrix, b[i].relative_matrix,
                         a[i].picture->GetBounds()) ||
        !DenialSameClips(a[i].baked, b[i].baked)) {
      return false;
    }
  }
  return true;
}

// Raster extents placed slices never exceed.
constexpr int32_t kDenialPlacedMaxExtent = 8192;

DlIRect DenialTargetRect(const DlIRect& rect, const DlMatrix& transformation);

// The blits that show a raster of `raster_rect`, rendered under `raster`,
// at `matrix` (both scale and translate, scales of like signs): one per
// rect of `paint` (the slice's paint region, frame space, which
// `transformation` maps to target pixels), inside `visible` (target pixels).
EmbedderExternalViewEmbedder::DenialPlacement DenialPlace(
    const DlMatrix& raster,
    const DlIRect& raster_rect,
    const DlMatrix& matrix,
    const DlRect& visible,
    const std::vector<DlIRect>& paint,
    const DlMatrix& transformation) {
  // matrix = place · raster, where place scales by positive factors.
  const DlScalar sx = matrix.m[0] / raster.m[0];
  const DlScalar sy = matrix.m[5] / raster.m[5];
  const DlScalar tx = matrix.m[12];
  const DlScalar ty = matrix.m[13];
  const DlRect q = DlRect::Make(raster_rect);
  const DlRect full =
      DlRect::MakeLTRB(sx * q.GetLeft() + tx, sy * q.GetTop() + ty,
                       sx * q.GetRight() + tx, sy * q.GetBottom() + ty);
  const std::optional<DlRect> shown = full.Intersection(visible);
  EmbedderExternalViewEmbedder::DenialPlacement placement;
  placement.raster = raster;
  placement.raster_rect = raster_rect;
  if (!shown.has_value() || shown->IsEmpty()) {
    return placement;
  }
  for (const DlIRect& rect : paint) {
    const std::optional<DlRect> destination = shown->Intersection(
        DlRect::Make(DenialTargetRect(rect, transformation)));
    if (!destination.has_value() || destination->IsEmpty()) {
      continue;
    }
    placement.blits.push_back(
        {.source = DlRect::MakeLTRB(
             (destination->GetLeft() - tx) / sx - q.GetLeft(),
             (destination->GetTop() - ty) / sy - q.GetTop(),
             (destination->GetRight() - tx) / sx - q.GetLeft(),
             (destination->GetBottom() - ty) / sy - q.GetTop()),
         .destination = *destination});
  }
  return placement;
}

// Adds `rect` (frame space) to the frame's damage, where it has any.
void DenialAddDamage(SurfaceFrame& frame, const DlIRect& rect) {
  if (rect.IsEmpty()) {
    return;
  }
  SurfaceFrame::SubmitInfo info = frame.submit_info();
  const DlRegion added(std::vector<DlIRect>{rect});
  if (info.frame_damage.has_value()) {
    info.frame_damage = DlRegion::MakeUnion(*info.frame_damage, added);
  }
  if (info.buffer_damage.has_value()) {
    info.buffer_damage = DlRegion::MakeUnion(*info.buffer_damage, added);
  }
  frame.set_submit_info(info);
}

// Storage suits a slice when the slice fits and the storage is at most twice
// its area, since every re-render clears the whole storage, and it is stored
// the way the slice renders.
bool DenialStorageSuits(
    const EmbedderExternalViewEmbedder::DenialSliceStorage& storage,
    const DlISize& needed,
    bool bottom_up) {
  return storage.image && storage.bottom_up == bottom_up &&
         storage.size.width >= needed.width &&
         storage.size.height >= needed.height &&
         DenialSliceArea(storage.size) <= 2 * DenialSliceArea(needed);
}

// The retained part of a slice: its sampled color texture.
std::optional<EmbedderExternalViewEmbedder::DenialSliceStorage>
DenialCreateSliceStorage(const std::shared_ptr<impeller::Context>& context,
                         const DlISize& size,
                         bool bottom_up) {
  impeller::TextureDescriptor descriptor;
  descriptor.storage_mode = impeller::StorageMode::kDevicePrivate;
  descriptor.format = context->GetCapabilities()->GetDefaultColorFormat();
  descriptor.size = impeller::ISize(size.width, size.height);
  descriptor.mip_count = 1u;
  descriptor.usage = impeller::TextureUsage::kRenderTarget |
                     impeller::TextureUsage::kShaderRead;
  auto texture = context->GetResourceAllocator()->CreateTexture(descriptor);
  if (!texture) {
    FML_LOG(ERROR) << "Denial slice allocation failed";
    return std::nullopt;
  }
  texture->SetLabel("Denial slice");
#ifdef SHELL_ENABLE_GL
  if (bottom_up &&
      context->GetBackendType() == impeller::Context::BackendType::kOpenGLES) {
    impeller::TextureGLES::Cast(*texture).SetStoredBottomUp();
  }
#endif  // SHELL_ENABLE_GL
  EmbedderExternalViewEmbedder::DenialSliceStorage storage;
  storage.size = size;
  storage.bottom_up = bottom_up;
  storage.texture = texture;
  storage.image =
      impeller::DlImageImpeller::Make(texture, DlImage::OwningContext::kRaster);
  return storage;
}

// Makes `storage` suit `needed`: keeps it when it does, otherwise takes the
// smallest suitable storage another slice released earlier in this build
// (`pool`), and only then allocates exactly `needed`. Storage it replaces
// goes to `pool` for the build's later slices; the build frees the rest.
bool DenialPrepareSliceStorage(
    const std::shared_ptr<impeller::Context>& context,
    std::vector<EmbedderExternalViewEmbedder::DenialSliceStorage>& pool,
    EmbedderExternalViewEmbedder::DenialSliceStorage& storage,
    const DlISize& needed,
    bool bottom_up,
    uint64_t& allocations,
    uint64_t& pool_reuses) {
  if (DenialStorageSuits(storage, needed, bottom_up)) {
    return true;
  }
  auto best = pool.end();
  for (auto it = pool.begin(); it != pool.end(); ++it) {
    if (DenialStorageSuits(*it, needed, bottom_up) &&
        (best == pool.end() ||
         DenialSliceArea(it->size) < DenialSliceArea(best->size))) {
      best = it;
    }
  }
  if (best != pool.end()) {
    std::swap(storage, *best);
    if (!best->image) {
      pool.erase(best);
    }
    ++pool_reuses;
    return true;
  }
  auto created = DenialCreateSliceStorage(context, needed, bottom_up);
  if (!created.has_value()) {
    return false;
  }
  ++allocations;
  if (storage.image) {
    pool.push_back(std::move(storage));
  }
  storage = std::move(created.value());
  return true;
}

#ifdef SHELL_ENABLE_GL
// Wraps writable storage from the scene composer as a slice texture. The
// GL name stays the composer's: the wrapper never deletes it and reports
// the end of the engine's use of this version through drop_engine_ref.
std::optional<EmbedderExternalViewEmbedder::DenialSliceStorage>
DenialAcquireComposerStorageGL(
    const std::shared_ptr<impeller::Context>& context,
    const DenialFlutterSceneComposer& composer,
    uint64_t ticket,
    const DlISize& needed,
    bool bottom_up) {
  if (context->GetBackendType() != impeller::Context::BackendType::kOpenGLES ||
      context->GetCapabilities()->GetDefaultColorFormat() !=
          impeller::PixelFormat::kR8G8B8A8UNormInt) {
    // Composer storage is RGBA8.
    return std::nullopt;
  }
  DenialFlutterSliceWriter writer = {};
  writer.struct_size = sizeof(writer);
  if (!composer.acquire_writer(composer.user_data, ticket,
                               static_cast<uint32_t>(needed.width),
                               static_cast<uint32_t>(needed.height), &writer)) {
    FML_LOG(ERROR) << "Denial scene composer gave no slice storage";
    return std::nullopt;
  }
  const DenialFlutterSliceKey key = writer.key;
  if (writer.gl_name == 0 ||
      writer.width < static_cast<uint32_t>(needed.width) ||
      writer.height < static_cast<uint32_t>(needed.height)) {
    FML_LOG(ERROR) << "Denial scene composer slice storage is unusable";
    composer.drop_engine_ref(composer.user_data, key);
    return std::nullopt;
  }
  const auto& reactor = impeller::ContextGLES::Cast(*context).GetReactor();
  impeller::TextureDescriptor descriptor;
  descriptor.storage_mode = impeller::StorageMode::kDevicePrivate;
  descriptor.format = context->GetCapabilities()->GetDefaultColorFormat();
  descriptor.size = impeller::ISize(writer.width, writer.height);
  descriptor.mip_count = 1u;
  descriptor.usage = impeller::TextureUsage::kRenderTarget |
                     impeller::TextureUsage::kShaderRead;
  impeller::HandleGLES handle =
      reactor->CreateHandle(impeller::HandleType::kTexture, writer.gl_name);
  // Registered before wrapping: a handle with a cleanup callback is never
  // deleted, and the wrapper's failure still reports the drop.
  if (!reactor->RegisterCleanupCallback(handle, [composer, key]() {
        composer.drop_engine_ref(composer.user_data, key);
      })) {
    FML_LOG(ERROR) << "Denial scene composer storage cleanup not registered";
    composer.drop_engine_ref(composer.user_data, key);
    return std::nullopt;
  }
  auto texture =
      impeller::TextureGLES::WrapTexture(reactor, descriptor, handle);
  if (!texture) {
    FML_LOG(ERROR) << "Denial scene composer storage could not be wrapped";
    return std::nullopt;
  }
  static_cast<impeller::Texture&>(*texture).SetLabel("Denial composer slice");
  if (bottom_up) {
    texture->SetStoredBottomUp();
  }
  EmbedderExternalViewEmbedder::DenialSliceStorage storage;
  storage.size = DlISize(writer.width, writer.height);
  storage.bottom_up = bottom_up;
  storage.texture = texture;
  storage.image =
      impeller::DlImageImpeller::Make(texture, DlImage::OwningContext::kRaster);
  storage.composer_key = key;
  storage.composer_unpublished = true;
  return storage;
}
#endif  // SHELL_ENABLE_GL

#ifdef SHELL_ENABLE_VULKAN
// A composer slice image, borrowed. Impeller's command buffers keep the
// source until their fences signal, so its end is the end of the engine's
// use of this version, GPU work included: it reports the drop.
class DenialComposerSliceSourceVK final : public impeller::TextureSourceVK {
 public:
  DenialComposerSliceSourceVK(impeller::TextureDescriptor descriptor,
                              impeller::vk::Image image,
                              impeller::vk::ImageView image_view,
                              impeller::vk::ImageLayout layout,
                              DenialFlutterSceneComposer composer,
                              DenialFlutterSliceKey key)
      : TextureSourceVK(descriptor),
        image_(image),
        image_view_(image_view),
        composer_(composer),
        key_(key) {
    SetLayoutWithoutEncoding(layout);
  }

  ~DenialComposerSliceSourceVK() override {
    composer_.drop_engine_ref(composer_.user_data, key_);
  }

  impeller::vk::Image GetImage() const override { return image_; }

  impeller::vk::ImageView GetImageView() const override { return image_view_; }

  impeller::vk::ImageView GetRenderTargetView(
      uint32_t mip_level,
      uint32_t array_layer) const override {
    return image_view_;
  }

  bool IsSwapchainImage() const override { return false; }

 private:
  impeller::vk::Image image_;
  impeller::vk::ImageView image_view_;
  DenialFlutterSceneComposer composer_;
  DenialFlutterSliceKey key_;
};

// Wraps a composer slice image on the Vulkan renderer's device. A fresh
// wrapper per version keeps Impeller's per-texture framebuffer cache from
// outliving the attachments of the render it was made for.
std::optional<EmbedderExternalViewEmbedder::DenialSliceStorage>
DenialAcquireComposerStorageVK(
    const std::shared_ptr<impeller::Context>& context,
    const DenialFlutterSceneComposer& composer,
    uint64_t ticket,
    const DlISize& needed,
    bool sampled = true) {
  if (composer.acquire_writer_vk == nullptr ||
      context->GetCapabilities()->GetDefaultColorFormat() !=
          impeller::PixelFormat::kR8G8B8A8UNormInt) {
    return std::nullopt;
  }
  DenialFlutterSliceWriterVK writer = {};
  writer.struct_size = sizeof(writer);
  if (!composer.acquire_writer_vk(
          composer.user_data, ticket, static_cast<uint32_t>(needed.width),
          static_cast<uint32_t>(needed.height), &writer)) {
    FML_LOG(ERROR) << "Denial scene composer gave no Vulkan slice storage";
    return std::nullopt;
  }
  const DenialFlutterSliceKey key = writer.key;
  if (writer.struct_size != sizeof(writer) || writer.image == 0 ||
      writer.image_view == 0 ||
      writer.format !=
          static_cast<uint32_t>(impeller::vk::Format::eR8G8B8A8Unorm) ||
      writer.width < static_cast<uint32_t>(needed.width) ||
      writer.height < static_cast<uint32_t>(needed.height)) {
    FML_LOG(ERROR) << "Denial scene composer Vulkan slice storage is unusable";
    composer.drop_engine_ref(composer.user_data, key);
    return std::nullopt;
  }
  impeller::TextureDescriptor descriptor;
  descriptor.type = impeller::TextureType::kTexture2D;
  descriptor.storage_mode = impeller::StorageMode::kDevicePrivate;
  descriptor.format = impeller::PixelFormat::kR8G8B8A8UNormInt;
  descriptor.size = impeller::ISize(writer.width, writer.height);
  descriptor.mip_count = 1u;
  descriptor.sample_count = impeller::SampleCount::kCount1;
  // Storage written as an output's root is not sampled while it renders:
  // Canvas reads backdrops from a copy, as from a GLES output.
  descriptor.usage = sampled ? impeller::TextureUsage::kRenderTarget |
                                   impeller::TextureUsage::kShaderRead
                             : impeller::TextureUsage::kRenderTarget;
  auto source = std::make_shared<DenialComposerSliceSourceVK>(
      descriptor, impeller::vk::Image(reinterpret_cast<VkImage>(writer.image)),
      impeller::vk::ImageView(reinterpret_cast<VkImageView>(writer.image_view)),
      static_cast<impeller::vk::ImageLayout>(writer.layout), composer, key);
  auto texture =
      std::make_shared<impeller::TextureVK>(context, std::move(source));
  static_cast<impeller::Texture&>(*texture).SetLabel("Denial composer slice");
  EmbedderExternalViewEmbedder::DenialSliceStorage storage;
  storage.size = DlISize(writer.width, writer.height);
  storage.bottom_up = false;
  storage.texture = texture;
  storage.image =
      impeller::DlImageImpeller::Make(texture, DlImage::OwningContext::kRaster);
  storage.composer_key = key;
  storage.composer_unpublished = true;
  return storage;
}
#endif  // SHELL_ENABLE_VULKAN

// Writable storage from the scene composer, on the renderer's backend.
std::optional<EmbedderExternalViewEmbedder::DenialSliceStorage>
DenialAcquireComposerStorage(const std::shared_ptr<impeller::Context>& context,
                             const DenialFlutterSceneComposer& composer,
                             uint64_t ticket,
                             const DlISize& needed,
                             bool bottom_up) {
  switch (context->GetBackendType()) {
#ifdef SHELL_ENABLE_GL
    case impeller::Context::BackendType::kOpenGLES:
      return DenialAcquireComposerStorageGL(context, composer, ticket, needed,
                                            bottom_up);
#endif  // SHELL_ENABLE_GL
#ifdef SHELL_ENABLE_VULKAN
    case impeller::Context::BackendType::kVulkan:
      return DenialAcquireComposerStorageVK(context, composer, ticket, needed);
#endif  // SHELL_ENABLE_VULKAN
    default:
      return std::nullopt;
  }
}

// A rect of the frame's top-left space in target pixels. Output views flip
// into the backing store's bottom-left origin (see PrepareFlutterView).
DlIRect DenialTargetRect(const DlIRect& rect, const DlMatrix& transformation) {
  return DlIRect::RoundOut(
      DlRect::Make(rect).TransformAndClipBounds(transformation));
}

// Renders a slice as a direct frame would draw it: with the sample count and
// row order of the pass its content lands in (`msaa`, `storage.bottom_up`),
// so layered and direct frames rasterize alike. The content context's render
// target cache ignores existing textures and hands out pooled ones, so slice
// targets are built directly on the allocator around the retained texture.
size_t DenialAttachmentBytes(
    const std::shared_ptr<impeller::Texture>& texture) {
  if (!texture) {
    return 0;
  }
  const auto& descriptor = texture->GetTextureDescriptor();
  return descriptor.GetByteSizeOfBaseMipLevel() *
         static_cast<size_t>(descriptor.sample_count);
}

// Slice attachments no render used for this long go: a still screen
// renders no slices and keeps none.
constexpr fml::TimeDelta kDenialSliceAttachmentIdle =
    fml::TimeDelta::FromSeconds(1);

// The kept attachments a slice of `size` renders with. A multisampled slice
// takes its size's own: the multisample color is the pass's first
// attachment and sets the framebuffer's size. A single-sampled slice takes
// its size's own, else the smallest kept single-sampled depth/stencil that
// covers it with at most twice its area: a framebuffer takes the color's
// size, and a larger depth/stencil is valid.
EmbedderExternalViewEmbedder::DenialSliceAttachments* DenialSliceAttachmentsFor(
    std::map<std::tuple<int64_t, int64_t, bool>,
             EmbedderExternalViewEmbedder::DenialSliceAttachments>& kept,
    const DlISize& size,
    bool msaa) {
  const auto key = std::make_tuple(static_cast<int64_t>(size.width),
                                   static_cast<int64_t>(size.height), msaa);
  if (auto found = kept.find(key); found != kept.end() || msaa) {
    return &kept[key];
  }
  const int64_t area = size.width * size.height;
  EmbedderExternalViewEmbedder::DenialSliceAttachments* best = nullptr;
  int64_t best_area = 0;
  for (auto& [other, attachments] : kept) {
    const auto [width, height, other_msaa] = other;
    const int64_t other_area = width * height;
    if (!other_msaa && attachments.depth_stencil && width >= size.width &&
        height >= size.height && other_area <= area * 2 &&
        (!best || other_area < best_area)) {
      best = &attachments;
      best_area = other_area;
    }
  }
  return best ? best : &kept[key];
}

// Drops slice attachments no render used for kDenialSliceAttachmentIdle,
// then the least recently used ones while the rest exceed a budget: an
// animation through many slice sizes leaves its attachments behind only
// for a short time.
void DenialTrimSliceAttachments(
    std::map<std::tuple<int64_t, int64_t, bool>,
             EmbedderExternalViewEmbedder::DenialSliceAttachments>& kept,
    fml::TimePoint now) {
  constexpr size_t kBudgetBytes = size_t{192} << 20;
  std::erase_if(kept, [now](const auto& entry) {
    return now - entry.second.last_used > kDenialSliceAttachmentIdle;
  });
  size_t bytes = 0;
  for (const auto& [key, attachments] : kept) {
    bytes += DenialAttachmentBytes(attachments.msaa_color) +
             DenialAttachmentBytes(attachments.depth_stencil);
  }
  while (bytes > kBudgetBytes && !kept.empty()) {
    auto oldest = std::min_element(
        kept.begin(), kept.end(), [](const auto& a, const auto& b) {
          return a.second.last_used < b.second.last_used;
        });
    bytes -= DenialAttachmentBytes(oldest->second.msaa_color) +
             DenialAttachmentBytes(oldest->second.depth_stencil);
    kept.erase(oldest);
  }
}

// Depth/stencil and MSAA color are cleared and not stored: with
// `attachments` they are kept there for later renders of this size, else the
// allocator creates them for this render and they go with the target.
bool DenialRenderSlice(
    impeller::ContentContext& content_context,
    const std::shared_ptr<impeller::Context>& context,
    const EmbedderExternalViewEmbedder::DenialSliceStorage& storage,
    EmbedderExternalViewEmbedder::DenialSliceAttachments* attachments,
    bool msaa,
    const DlIRect& bounds,
    const DlISize& needed,
    const DlMatrix& transformation,
    const sk_sp<DisplayList>& display_list) {
  const impeller::ISize texture_size(storage.size.width, storage.size.height);
  impeller::RenderTargetAllocator allocator(context->GetResourceAllocator());
  impeller::RenderTarget target;
  if (msaa) {
    target = allocator.CreateOffscreenMSAA(
        *context, texture_size, /*mip_count=*/1, "Denial slice",
        impeller::RenderTarget::AttachmentConfigMSAA{
            .storage_mode = impeller::StorageMode::kDeviceTransient,
            .resolve_storage_mode = impeller::StorageMode::kDevicePrivate,
            .load_action = impeller::LoadAction::kClear,
            .store_action = impeller::StoreAction::kMultisampleResolve,
            .clear_color = impeller::Color::BlackTransparent()},
        impeller::RenderTarget::kDefaultStencilAttachmentConfig,
        /*existing_color_msaa_texture=*/
        attachments ? attachments->msaa_color : nullptr, storage.texture,
        /*existing_depth_stencil_texture=*/
        attachments ? attachments->depth_stencil : nullptr);
  } else {
    target = allocator.CreateOffscreen(
        *context, texture_size, /*mip_count=*/1, "Denial slice",
        impeller::RenderTarget::AttachmentConfig{
            .storage_mode = impeller::StorageMode::kDevicePrivate,
            .load_action = impeller::LoadAction::kClear,
            .store_action = impeller::StoreAction::kStore,
            .clear_color = impeller::Color::BlackTransparent()},
        impeller::RenderTarget::kDefaultStencilAttachmentConfig,
        storage.texture,
        /*existing_depth_stencil_texture=*/
        attachments ? attachments->depth_stencil : nullptr);
  }
  if (!target.IsValid()) {
    FML_LOG(ERROR) << "Denial slice render target is invalid";
    return false;
  }
  if (attachments) {
    if (msaa) {
      attachments->msaa_color = target.GetColorAttachment(0).texture;
    }
    const auto& stencil = target.GetStencilAttachment();
    attachments->depth_stencil =
        stencil.has_value() ? stencil->texture : nullptr;
  }
  // Render in target pixels, as the direct path does. Glyphs snap to whole
  // pixels, and the flip rounds a glyph on a half pixel the other way, so an
  // unflipped slice moved such text by a row against direct frames.
  const DlIRect pixels = DenialTargetRect(bounds, transformation);
  DisplayListBuilder builder(DlRect::MakeSize(DlSize(needed)));
  builder.Translate(-pixels.GetLeft(), -pixels.GetTop());
  builder.Transform(transformation);
  builder.DrawDisplayList(display_list);
  // A pass that failed anywhere in the render (nested ones included) lost
  // draws: the slice is not published, and its slot renders again.
  const uint64_t failures = content_context.GetPassFailures();
  const bool rendered = impeller::RenderToTarget(
      content_context, target, builder.Build(),
      impeller::Rect::MakeSize(impeller::ISize(needed.width, needed.height)),
      /*reset_host_buffer=*/false,
      /*is_onscreen=*/false);
  if (!rendered || content_context.GetPassFailures() != failures) {
    FML_LOG(ERROR) << "Denial slice render failed; the frame is not composed";
    return false;
  }
  return true;
}

// `open_materials` holds the mutator depth of each open material, innermost
// last. A cut inside a material composes into its save layer, where the
// material's mutators are still applied.
void DenialComposeCut(DlCanvas& canvas,
                      const EmbeddedViewParams& params,
                      const DenialCutEntry& entry,
                      impeller::AiksContext* aiks_context,
                      TextureRegistry* registry,
                      std::vector<size_t>& open_materials) {
  if (entry.kind == DenialCutEntry::Kind::kMaterialEnd) {
    if (!open_materials.empty()) {
      open_materials.pop_back();
      canvas.Restore();  // The material's save layer.
      canvas.Restore();  // Its replayed mutators.
    }
    return;
  }
  canvas.Save();
  DlPaint paint;
  DenialReplayMutators(canvas, params.mutatorsStack(),
                       open_materials.empty() ? 0 : open_materials.back(),
                       paint);
  // Read now: a recomposition's damage pass may have invalidated the cache.
  const std::optional<int64_t> backdrop_token =
      entry.backdrop_cache ? std::make_optional(entry.backdrop_cache->token())
                           : entry.backdrop_id;
  switch (entry.kind) {
    case DenialCutEntry::Kind::kWindowSurface: {
      auto texture =
          registry ? registry->GetTexture(entry.texture_id) : nullptr;
      if (texture) {
        Texture::PaintContext ctx{.canvas = &canvas,
                                  .gr_context = nullptr,
                                  .aiks_context = aiks_context,
                                  .paint = &paint};
        texture->PaintWindow(ctx, entry.texture_bounds, entry.texture_transform,
                             *entry.window, backdrop_token, entry.sampling,
                             entry.surface_opacity);
      } else {
        paint.setBlendMode(DlBlendMode::kSrc);
        canvas.SaveLayer(entry.window_bounds, &paint, entry.window.get(),
                         backdrop_token);
        canvas.Restore();
      }
      break;
    }
    case DenialCutEntry::Kind::kTexture: {
      auto texture =
          registry ? registry->GetTexture(entry.texture_id) : nullptr;
      if (texture) {
        Texture::PaintContext ctx{.canvas = &canvas,
                                  .gr_context = nullptr,
                                  .aiks_context = aiks_context,
                                  .paint = &paint};
        texture->Paint(ctx, entry.texture_bounds, entry.freeze, entry.sampling);
      }
      break;
    }
    case DenialCutEntry::Kind::kMaterialBegin: {
      if (entry.frozen_frost) {
        // The recording carries the layer's transform and clips itself.
        canvas.Restore();
        if (entry.frozen_picture && *entry.frozen_picture) {
          canvas.DrawDisplayList(*entry.frozen_picture);
        }
        // Without content: the matching kMaterialEnd restores these.
        canvas.Save();
        canvas.Save();
        open_materials.push_back(params.mutatorsStack().stack_count());
        return;
      }
      paint.setBlendMode(entry.blend_mode);
      canvas.SaveLayer(entry.bounds, &paint, entry.filter.get(),
                       backdrop_token);
      if (entry.content_clip.has_value()) {
        canvas.ClipRect(*entry.content_clip, DlClipOp::kIntersect, false);
      }
      open_materials.push_back(params.mutatorsStack().stack_count());
      // Closed, with the mutator save, by the matching kMaterialEnd.
      return;
    }
    case DenialCutEntry::Kind::kMaterialEnd:
    case DenialCutEntry::Kind::kSliceBreak:
      break;
  }
  canvas.Restore();
}
#endif  // IMPELLER_SUPPORTS_RENDERING

}  // namespace

void EmbedderExternalViewEmbedder::SubmitDenialLayered(
    int64_t flutter_view_id,
    const std::shared_ptr<impeller::AiksContext>& aiks_context,
    std::unique_ptr<SurfaceFrame> frame) {
  DenialLayeredAudit* audit = DenialLayeredAuditFrame(flutter_view_id);
  const fml::TimePoint compose_start =
      audit ? fml::TimePoint::Now() : fml::TimePoint();
  if (audit) {
    ++audit->layered_frames;
    uint64_t cuts = 0;
    for (const auto& [cut_id, entry] : denial_cuts_) {
      switch (entry.kind) {
        case DenialCutEntry::Kind::kWindowSurface:
          ++audit->window_cuts;
          ++cuts;
          break;
        case DenialCutEntry::Kind::kMaterialBegin:
          ++audit->material_cuts;
          ++cuts;
          break;
        case DenialCutEntry::Kind::kTexture:
          ++audit->texture_cuts;
          ++cuts;
          break;
        case DenialCutEntry::Kind::kMaterialEnd:
        case DenialCutEntry::Kind::kSliceBreak:
          break;
      }
    }
    audit->max_cuts = std::max(audit->max_cuts, cuts);
  }
  bool composed = false;
#ifdef IMPELLER_SUPPORTS_RENDERING
  if (aiks_context) {
    auto& content_context = aiks_context->GetContentContext();
    const auto context = aiks_context->GetContext();
    auto& view_slices = denial_slices_[flutter_view_id];
    auto& slices = view_slices.slots;
    auto& entries = view_slices.entries;
    entries.clear();
    ++view_slices.scene_revision;
    if (denial_ticket_ != 0 && denial_composer_ineligible_ != nullptr) {
      // Preflight found content the composer cannot describe: render into
      // engine storage and compose in the engine.
      DenialLogComposerFallback(flutter_view_id, denial_composer_ineligible_);
      if (!denial_vulkan_fallback_) {
        DenialCancelTicket();
      }
    }
    const DlIRect frame_rect = DlIRect::MakeSize(pending_frame_size_);
    // A slice stands in for part of the pass its content lands in: the
    // output's root pass, or the save layer of an open material. A direct
    // frame draws a material's content multisampled (Canvas::SaveLayer keeps
    // only geometry-free backdrop layers single-sample), so a slice inside
    // one renders multisampled even on a single-sample output.
    const bool offscreen_msaa =
        context->GetCapabilities()->SupportsOffscreenMSAA();
    // A target only the composer draws has no Impeller target: its root
    // pass is single-sample.
    const auto* output_target =
        pending_denial_render_target_->GetImpellerRenderTarget();
    const bool output_msaa =
        offscreen_msaa && output_target &&
        output_target->GetColorAttachment(0)
                .texture->GetTextureDescriptor()
                .sample_count != impeller::SampleCount::kCount1;
    // GLES stores single-sample passes bottom up; Vulkan stores every pass
    // top down.
    const bool gles =
        context->GetBackendType() == impeller::Context::BackendType::kOpenGLES;
    // Open materials in paint order, as DenialComposeEntries replays them.
    size_t open_materials = 0;
    // Storage that slices of this build released, for its later slices.
    std::vector<DenialSliceStorage> pool;
    // Slice attachments are kept on Vulkan, where each would be a fresh
    // image and memory allocation.
    const bool keep_attachments =
        context->GetBackendType() == impeller::Context::BackendType::kVulkan;
    ++denial_slice_frame_;
    DenialTrimSliceAttachments(denial_slice_attachments_,
                               fml::TimePoint::Now());
    // The repaint bounds describe the output's damage clip; slices render
    // in full into their own targets.
    const auto repaint_bounds = content_context.GetFrameRepaintBounds();
    content_context.SetFrameRepaintBounds(std::nullopt);
    size_t slice_index = 0;
    bool slices_rendered = false;
    // Frame-space rects of slices that changed how they are drawn, and
    // whether any slice is left placed.
    std::vector<DlIRect> representation_damage;
    bool placed_slices = false;
    composed = true;
    // Match slices across frames by content identity (exact DisplayList,
    // rigidly-moving picture group, or solid tile color) before falling back
    // to index order, so inserting or removing a slice never invalidates
    // surviving slices later in paint order.
    std::vector<DenialSlice> prev_slices = std::move(slices);
    std::vector<bool> prev_used(prev_slices.size(), false);
    std::vector<DenialSlice> next_slices;
    next_slices.reserve(prev_slices.size() + 2);
    // The frame's slices go to the GPU in one submission, after the last:
    // a submission per slice costs a kernel entry each (about 7% of the
    // raster thread on an Adreno 722). The loop never waits on the GPU.
    context->HoldCommandBufferFlushes();
    for (const auto& view_id : composition_order_) {
      auto& view = pending_views_[view_id];
      if (view_id.platform_view_id.has_value()) {
        auto cut = denial_cuts_.find(view_id.platform_view_id.value());
        if (cut != denial_cuts_.end() && view->GetEmbeddedViewParams() &&
            cut->second.kind != DenialCutEntry::Kind::kSliceBreak) {
          if (cut->second.kind == DenialCutEntry::Kind::kMaterialBegin) {
            ++open_materials;
          } else if (cut->second.kind == DenialCutEntry::Kind::kMaterialEnd &&
                     open_materials > 0) {
            --open_materials;
          }
          entries.push_back({.slice = std::nullopt,
                             .cut = std::move(cut->second),
                             .params = *view->GetEmbeddedViewParams()});
          const DenialCutEntry& added = entries.back().cut;
          if (added.frozen_frost && denial_ticket_ != 0 &&
              !DenialPrepareFrost(view_slices, content_context, context,
                                  added.frozen_frost, gles)) {
            // The composer cannot draw the glass: the engine composes the
            // frame, and the cut draws its children.
            DenialLogComposerFallback(flutter_view_id, "frozen frost storage");
            if (!denial_vulkan_fallback_) {
              DenialCancelTicket();
            }
          }
        }
      }
      if (!view->HasEngineRenderedContents()) {
        continue;
      }
      const auto bounds = view->GetDlRegion().bounds().Intersection(frame_rect);
      if (!bounds.has_value() || bounds->IsEmpty()) {
        continue;
      }
      const sk_sp<DisplayList>& display_list = view->GetDisplayList();
      const bool msaa = output_msaa || (offscreen_msaa && open_materials > 0);
      // A direct frame rasterizes the root pass into the output's FBO without
      // the GLES offscreen flip, and a material's content in its offscreen
      // save layer with it. Mirrored rows break pixel-centre ties the other
      // way, which moved single-sample edges on a half pixel by a row.
      const bool bottom_up = gles && !msaa;
      const auto matches_exact = [&](const DenialSlice& prev) {
        return prev.storage.image && prev.display_list &&
               prev.bounds == *bounds &&
               prev.transformation == pending_surface_transformation_ &&
               prev.msaa == msaa &&
               (!prev.placement.has_value() || prev.placement->solid ||
                prev.placement->exact) &&
               prev.display_list->Equals(display_list) &&
               (denial_ticket_ == 0 || prev.storage.composer_key.has_value());
      };
      // 1. Try exact reuse: check the same index first (O(1) fast path), then
      // scan unmatched previous slices in case earlier slices entered or left.
      std::optional<size_t> matched_prev;
      bool reuse = false;
      if (slice_index < prev_slices.size() && !prev_used[slice_index] &&
          matches_exact(prev_slices[slice_index])) {
        matched_prev = slice_index;
        reuse = true;
      } else {
        for (size_t k = 0; k < prev_slices.size(); ++k) {
          if (!prev_used[k] && matches_exact(prev_slices[k])) {
            matched_prev = k;
            reuse = true;
            break;
          }
        }
      }

      // Capture rigidly-moving retained picture group and/or solid-color rect
      // only when exact reuse missed.
      std::vector<DenialGroupItem> group_items;
      DlMatrix picture_matrix;
      DlScalar picture_opacity = 1;
      std::optional<DlRect> picture_clip;
      DlRect group_bounds;
      std::optional<DenialPlacement> solid_placement_candidate;
      std::optional<uint32_t> candidate_solid_rgb;
      DlColor candidate_solid_color = DlColor::kBlack();
      if (!reuse) {
        if (display_list->op_count(false) <= kDenialSoleOpLimit &&
            DenialSingleDraw(display_list)) {
          DenialSolidCapture solid;
          display_list->Dispatch(solid);
          if (solid.ok()) {
            const DlRect target_visible = DlRect::Make(
                DenialTargetRect(*bounds, pending_surface_transformation_));
            const std::optional<DlRect> dest =
                solid.solid_rect
                    .TransformAndClipBounds(pending_surface_transformation_)
                    .Intersection(target_visible);
            constexpr DlScalar kEdgeSlack = 1.0f / 64.0f;
            const auto near_int = [](DlScalar v) {
              return std::abs(v - std::round(v)) <= kEdgeSlack;
            };
            const bool edges_ok =
                dest.has_value() &&
                (open_materials > 0 ||
                 (near_int(dest->GetLeft()) && near_int(dest->GetTop()) &&
                  near_int(dest->GetRight()) && near_int(dest->GetBottom())));
            if (dest.has_value() && !dest->IsEmpty() &&
                dest->GetWidth() * dest->GetHeight() >= 128.0f * 128.0f &&
                edges_ok) {
              const uint32_t rgb = solid.solid_color.argb() & 0x00FFFFFFu;
              const DlIRect tile_rect = DlIRect::MakeWH(64, 64);
              DenialPlacement sp;
              sp.raster = DlMatrix();
              sp.raster_rect = tile_rect;
              sp.opacity = solid.solid_opacity;
              sp.solid = true;
              sp.blits.push_back(
                  {.source = DlRect::MakeLTRB(31.5, 31.5, 32.5, 32.5),
                   .destination = *dest});
              solid_placement_candidate = std::move(sp);
              candidate_solid_rgb = rgb;
              candidate_solid_color = solid.solid_color;
            }
          }
        }
        if (denial_frame_request_ && !solid_placement_candidate.has_value() &&
            display_list->op_count(false) <= kDenialGroupOpLimit) {
          DenialGroupCapture group;
          display_list->Dispatch(group);
          if (group.Finalize(pending_surface_transformation_)) {
            group_items = std::move(group.items);
            picture_opacity = group.group_opacity;
            picture_matrix = group.matrix;
            picture_clip = group.clip;
            group_bounds = group.group_bounds;
          }
        }
        // 2. Match a previous solid tile of the same RGB/MSAA.
        if (candidate_solid_rgb.has_value()) {
          const auto matches_solid = [&](const DenialSlice& prev) {
            return prev.solid_rgb == candidate_solid_rgb && prev.msaa == msaa &&
                   prev.storage.image && prev.storage.bottom_up == bottom_up &&
                   (denial_ticket_ == 0 ||
                    prev.storage.composer_key.has_value());
          };
          if (slice_index < prev_slices.size() && !prev_used[slice_index] &&
              matches_solid(prev_slices[slice_index])) {
            matched_prev = slice_index;
          } else {
            for (size_t k = 0; k < prev_slices.size(); ++k) {
              if (!prev_used[k] && matches_solid(prev_slices[k])) {
                matched_prev = k;
                break;
              }
            }
          }
        }
        // 3. Match a previous retained picture group (preferring one that
        // already holds placed storage).
        if (!matched_prev.has_value() && !group_items.empty()) {
          const auto matches_group = [&](const DenialSlice& prev) {
            return !prev.group_items.empty() &&
                   DenialSameGroup(prev.group_items, group_items);
          };
          if (slice_index < prev_slices.size() && !prev_used[slice_index] &&
              matches_group(prev_slices[slice_index])) {
            matched_prev = slice_index;
          } else {
            std::optional<size_t> fallback_group;
            for (size_t k = 0; k < prev_slices.size(); ++k) {
              if (!prev_used[k] && matches_group(prev_slices[k])) {
                if (prev_slices[k].placement.has_value() &&
                    !prev_slices[k].placement->solid &&
                    prev_slices[k].msaa == msaa) {
                  matched_prev = k;
                  break;
                }
                if (!fallback_group.has_value()) {
                  fallback_group = k;
                }
              }
            }
            if (!matched_prev.has_value()) {
              matched_prev = fallback_group;
            }
          }
        }
        // 4. Fallback: reuse the same index slot if still unclaimed (for
        // engine-side storage reuse / audit classification).
        if (!matched_prev.has_value() && slice_index < prev_slices.size() &&
            !prev_used[slice_index]) {
          matched_prev = slice_index;
        }
      }

      if (matched_prev.has_value()) {
        prev_used[*matched_prev] = true;
        next_slices.push_back(std::move(prev_slices[*matched_prev]));
      } else {
        next_slices.emplace_back();
      }
      DenialSlice& slot = next_slices.back();
      entries.push_back({.slice = slice_index});
      ++slice_index;
      DenialSliceRects(view->GetDlRegion(), *bounds, slot.rects);
      if (audit) {
        // Which ops make a slice's paint region large: a slice blitted by
        // its bounds costs those pixels on every composition.
        const auto& region = view->GetDlRegion();
        uint64_t region_area = 0;
        for (const DlIRect& rect : region.getRects()) {
          region_area += DenialSliceArea(rect.GetSize());
        }
        std::ostringstream large;
        DenialDescribeLargeOps(display_list,
                               DenialSliceArea(pending_frame_size_) / 8,
                               /*depth=*/3, large);
        FML_LOG(IMPORTANT)
            << "Denial layered slice view=" << flutter_view_id
            << " index=" << slice_index - 1 << " after_cut="
            << (entries.size() > 1 &&
                        !entries[entries.size() - 2].slice.has_value()
                    ? static_cast<int>(entries[entries.size() - 2].cut.kind)
                    : -1)
            << " bounds=" << bounds->GetLeft() << "," << bounds->GetTop() << ","
            << bounds->GetWidth() << "x" << bounds->GetHeight()
            << " region_rects=" << region.getRects().size()
            << " region_px=" << region_area
            << " blit_rects=" << slot.rects.size()
            << " ops=" << display_list->op_count(true)
            << " large:" << large.str();
      }
      if (audit) {
        if (reuse) {
          ++audit->slices_reused;
        } else if (!slot.storage.image || !slot.display_list) {
          ++audit->rendered_new;
        } else if (slot.bounds != *bounds) {
          ++audit->rendered_bounds;
        } else {
          ++audit->rendered_content;
        }
      }
      if (reuse) {
        if (denial_dl_op_audit_enabled_) {
          DenialAuditSliceOps(display_list, *bounds,
                              pending_surface_transformation_,
                              /*rendered=*/false, fml::TimeDelta::Zero());
        }
        continue;
      }
      // Moved, or faded where it stands: either way the group's raster still
      // serves. If every captured draw, relative transform, opacity, baked
      // clip, and frame-space clip is identical (meaning display_list->Equals
      // only missed because of empty Save/Transform/Clip/Restore blocks left
      // by an adjacent moving cut), reuse the existing slice storage directly
      // without re-rendering.
      const bool same_picture =
          !group_items.empty() && !slot.group_items.empty() &&
          DenialSameGroup(slot.group_items, group_items);
      const bool same_clip =
          slot.picture_clip.has_value() == picture_clip.has_value() &&
          (!picture_clip.has_value() || *slot.picture_clip == *picture_clip);
      const bool semantic_reuse =
          same_picture && same_clip &&
          slot.storage.image && slot.bounds == *bounds &&
          slot.transformation == pending_surface_transformation_ &&
          slot.msaa == msaa &&
          (!slot.placement.has_value() || slot.placement->solid ||
           slot.placement->exact) &&
          (denial_ticket_ == 0 || slot.storage.composer_key.has_value()) &&
          slot.picture_matrix == picture_matrix &&
          slot.picture_opacity == picture_opacity;
      if (semantic_reuse) {
        if (audit) {
          // Undo the miss counter recorded above and count this as a reuse.
          if (!slot.storage.image || !slot.display_list) {
            --audit->rendered_new;
          } else if (slot.bounds != *bounds) {
            --audit->rendered_bounds;
          } else {
            --audit->rendered_content;
          }
          ++audit->slices_reused;
        }
        slot.display_list = display_list;
        if (denial_dl_op_audit_enabled_) {
          DenialAuditSliceOps(display_list, *bounds,
                              pending_surface_transformation_,
                              /*rendered=*/false, fml::TimeDelta::Zero());
        }
        continue;
      }
      const bool moved = same_picture &&
                         (!DenialSamePlace(slot.picture_matrix, picture_matrix,
                                           group_bounds) ||
                          picture_opacity != slot.picture_opacity);
      const bool was_placed = slot.placement.has_value();
      uint8_t next_still_frames = 0;
      std::optional<DenialPlacement> placement;
      // What renders into storage, when anything does.
      DlIRect render_bounds = *bounds;
      DlMatrix render_transformation = pending_surface_transformation_;
      sk_sp<DisplayList> render_list = display_list;
      bool render = true;
      std::optional<uint32_t> next_solid_rgb;
      if (solid_placement_candidate.has_value()) {
        const uint32_t rgb = *candidate_solid_rgb;
        const DlIRect tile_rect = solid_placement_candidate->raster_rect;
        placement = std::move(solid_placement_candidate);
        next_solid_rgb = rgb;
        if (slot.solid_rgb == rgb && slot.msaa == msaa && slot.storage.image &&
            slot.storage.bottom_up == bottom_up &&
            (denial_ticket_ == 0 || slot.storage.composer_key.has_value())) {
          render = false;
        } else {
          render_bounds = tile_rect;
          render_transformation = DlMatrix();
          DisplayListBuilder tile_builder(DlRect::Make(tile_rect));
          DlPaint tile_paint;
          tile_paint.setColor(candidate_solid_color);
          tile_builder.DrawRect(DlRect::Make(tile_rect), tile_paint);
          render_list = tile_builder.Build();
        }
      }
      if (!placement.has_value() &&
          (moved || (was_placed && !slot.placement->solid && same_picture))) {
        const DlScalar ax = picture_matrix.m[0];
        const DlScalar ay = picture_matrix.m[5];
        const DlScalar large = std::max(std::abs(ax), std::abs(ay));
        const DlScalar small = std::min(std::abs(ax), std::abs(ay));
        // Target pixels the group may show in: the slice's, inside its clips.
        DlRect visible = DlRect::Make(
            DenialTargetRect(*bounds, pending_surface_transformation_));
        if (picture_clip.has_value()) {
          visible = visible
                        .Intersection(picture_clip->TransformAndClipBounds(
                            pending_surface_transformation_))
                        .value_or(DlRect());
        }
        // A raster serves while it holds at least the shown scale (never
        // magnified) and at most twice it (bilinear minification beyond
        // that skips texels), in the same orientation.
        const auto serves = [&](const DlMatrix& raster) {
          const DlScalar scale = std::abs(raster.m[0]);
          return raster.m[0] * ax > 0 && raster.m[5] * ay > 0 &&
                 scale >= large * (1 - 1e-4f) && small * 2 >= scale;
        };
        const auto is_exact_1to1 = [&](const DlMatrix& raster) {
          constexpr DlScalar kScaleEps = 1e-4f;
          constexpr DlScalar kTransEps = 1.0f / 64.0f;
          const DlScalar tx = picture_matrix.m[12];
          const DlScalar ty = picture_matrix.m[13];
          return std::abs(raster.m[0] - ax) <= kScaleEps &&
                 std::abs(raster.m[5] - ay) <= kScaleEps &&
                 std::abs(tx - std::round(tx)) <= kTransEps &&
                 std::abs(ty - std::round(ty)) <= kTransEps;
        };
        const bool keep_placed =
            was_placed && !slot.placement->solid &&
            serves(slot.placement->raster) && slot.msaa == msaa &&
            slot.storage.image && slot.storage.bottom_up == bottom_up &&
            (denial_ticket_ == 0 || slot.storage.composer_key.has_value());
        if (keep_placed) {
          const bool exact = is_exact_1to1(slot.placement->raster);
          if (moved || exact || slot.placed_still_frames < 2) {
            placement =
                DenialPlace(slot.placement->raster, slot.placement->raster_rect,
                            picture_matrix, visible, slot.rects,
                            pending_surface_transformation_);
            placement->exact = exact;
            next_still_frames =
                moved ? 0 : static_cast<uint8_t>(slot.placed_still_frames + 1);
            render = false;
          }
        } else if (moved) {
          // A growing group renders ahead of its scale, so the next frames
          // keep the raster.
          const DlScalar before =
              was_placed ? std::abs(slot.placement->raster.m[0])
                         : std::max(std::abs(slot.picture_matrix.m[0]),
                                    std::abs(slot.picture_matrix.m[5]));
          DlScalar scale = large > before ? large * 1.25f : large;
          if (small * 2 < scale) {
            scale = large;
          }
          const DlMatrix raster = DlMatrix::MakeScale(
              {std::copysign(scale, ax), std::copysign(scale, ay), 1});
          const DlIRect raster_rect =
              DlIRect::RoundOut(group_bounds.TransformAndClipBounds(raster))
                  .Expand(1);
          const uint64_t visible_area =
              static_cast<uint64_t>(std::ceil(visible.GetWidth())) *
              static_cast<uint64_t>(std::ceil(visible.GetHeight()));
          const uint64_t frame_area = DenialSliceArea(pending_frame_size_);
          const uint64_t max_placed_area = std::max<uint64_t>(
              {4 * visible_area, frame_area + frame_area / 4, 512 * 512});
          if (small * 2 >= scale && !raster_rect.IsEmpty() &&
              raster_rect.GetWidth() <= kDenialPlacedMaxExtent &&
              raster_rect.GetHeight() <= kDenialPlacedMaxExtent &&
              DenialSliceArea(raster_rect.GetSize()) <= max_placed_area) {
            placement =
                DenialPlace(raster, raster_rect, picture_matrix, visible,
                            slot.rects, pending_surface_transformation_);
            placement->exact = is_exact_1to1(raster);
            render_bounds = raster_rect;
            render_transformation = DlMatrix();
            DisplayListBuilder raster_builder(DlRect::Make(raster_rect));
            for (const DenialGroupItem& item : group_items) {
              raster_builder.Save();
              DenialApplyBakedClips(raster_builder, raster, item.baked);
              if (!item.relative_matrix.IsIdentity()) {
                raster_builder.Transform(item.relative_matrix);
              }
              raster_builder.DrawDisplayList(item.picture, item.opacity);
              raster_builder.Restore();
            }
            render_list = raster_builder.Build();
          }
        }
      }
      if (placement.has_value() && !placement->solid) {
        // The raster holds the picture opaque; its group opacity applies
        // when the blits draw.
        placement->opacity = picture_opacity;
      }
      if (placement.has_value() != was_placed) {
        // The slice changes how it is drawn: where it stands still, the
        // frame's damage does not cover it.
        representation_damage.push_back(slot.bounds);
        representation_damage.push_back(*bounds);
      }
      if (audit) {
        if (placement.has_value()) {
          ++(render ? audit->placed_rendered : audit->placed_reused);
        } else if (was_placed) {
          ++audit->placed_settled;
        }
      }
      fml::TimeDelta slice_render_dt;
      if (render) {
        const fml::TimePoint render_start =
            (audit || denial_dl_op_audit_enabled_) ? fml::TimePoint::Now()
                                                   : fml::TimePoint();
        const DlISize needed(DenialRoundSliceExtent(render_bounds.GetWidth()),
                             DenialRoundSliceExtent(render_bounds.GetHeight()));
        uint64_t allocations = 0;
        uint64_t pool_reuses = 0;
        // The slot's content is replaced either way; drop it first so a
        // failure never leaves stale content marked reusable.
        slot.display_list.reset();
        slot.group_items.clear();
        slot.picture_clip.reset();
        slot.placement.reset();
        slot.solid_rgb.reset();
        bool prepared = false;
        if (denial_ticket_ != 0) {
          // A published version is never written again: a rewrite renders
          // into fresh storage from the composer, which pools allocations.
          auto acquired =
              DenialAcquireComposerStorage(context, *denial_scene_composer_,
                                           denial_ticket_, needed, bottom_up);
          if (acquired.has_value()) {
            slot.storage = std::move(acquired.value());
            ++allocations;
            prepared = true;
          } else if (!denial_vulkan_fallback_) {
            // Finish this frame in the engine, from engine storage.
            DenialCancelTicket();
          }
        }
        if (!prepared) {
          if (slot.storage.composer_key.has_value()) {
            // The composer may still read this version; draw elsewhere.
            slot.storage = {};
          }
          prepared =
              DenialPrepareSliceStorage(context, pool, slot.storage, needed,
                                        bottom_up, allocations, pool_reuses);
        }
        slices_rendered = slices_rendered || prepared;
        DenialSliceAttachments* attachments = nullptr;
        if (keep_attachments && prepared) {
          attachments = DenialSliceAttachmentsFor(denial_slice_attachments_,
                                                  slot.storage.size, msaa);
          attachments->last_used = fml::TimePoint::Now();
        }
        if (!prepared ||
            !DenialRenderSlice(content_context, context, slot.storage,
                               attachments, msaa, render_bounds, needed,
                               render_transformation, render_list)) {
          composed = false;
          break;
        }
        if (audit || denial_dl_op_audit_enabled_) {
          slice_render_dt = fml::TimePoint::Now() - render_start;
        }
        if (audit) {
          audit->slice_render_time =
              audit->slice_render_time + slice_render_dt;
          audit->rendered_pixels += DenialSliceArea(slot.storage.size);
          audit->rendered_slice_pixels += DenialSliceArea(needed);
          if (placement.has_value()) {
            audit->placed_rendered_pixels += DenialSliceArea(needed);
          }
          audit->slice_allocations += allocations;
          audit->slice_pool_reuses += pool_reuses;
        }
      }
      if (denial_dl_op_audit_enabled_) {
        DenialAuditSliceOps(display_list, *bounds,
                            pending_surface_transformation_, render,
                            slice_render_dt);
      }
      slot.display_list = display_list;
      slot.bounds = *bounds;
      slot.transformation = pending_surface_transformation_;
      slot.msaa = msaa;
      slot.group_items = std::move(group_items);
      slot.picture_matrix = picture_matrix;
      slot.picture_opacity = picture_opacity;
      slot.picture_clip = picture_clip;
      slot.group_bounds = group_bounds;
      slot.placement = placement;
      slot.solid_rgb = next_solid_rgb;
      slot.placed_still_frames = next_still_frames;
      placed_slices = placed_slices ||
                      (placement.has_value() && !placement->solid &&
                       !placement->exact);
    }
    if (!context->ReleaseCommandBufferFlushes()) {
      FML_LOG(ERROR) << "Denial slice submission failed; the frame is not "
                        "composed";
      composed = false;
    }
    content_context.SetFrameRepaintBounds(repaint_bounds);
    if (composed) {
      // Replace the view's slice slots with this build's matched/rendered
      // slices; any unmatched previous slices free their storage here.
      slices = std::move(next_slices);
      std::erase_if(view_slices.frosts, [this](const DenialFrostSlice& frost) {
        return frost.frame != denial_slice_frame_;
      });
    } else {
      // Keep any surviving previous slots intact on fallback.
      slices = std::move(prev_slices);
    }
    if (audit) {
      audit->slices += slice_index;
      audit->max_slices =
          std::max(audit->max_slices, static_cast<uint64_t>(slice_index));
    }
    if (composed) {
      // What this build leaves the composer, for recompositions of the tree.
      view_slices.composer_ineligible = denial_composer_ineligible_;
      view_slices.composer_engine_slots =
          denial_scene_composer_.has_value() &&
          std::any_of(slices.begin(), slices.end(), [](const DenialSlice& s) {
            return !s.storage.composer_key.has_value();
          });
    }
    if (composed) {
      for (const DlIRect& rect : representation_damage) {
        DenialAddDamage(*frame, rect);
      }
      if (placed_slices) {
        // Placed slices settle sharp on a build where they stand still.
        denial_frame_request_();
      }
    }
    bool transients_reset = false;
    // Content the composer cannot describe is not offered to it.
    const bool stageable =
        !(denial_vulkan_fallback_ && denial_composer_ineligible_ != nullptr);
    if (composed && stageable &&
        DenialStageScene(flutter_view_id, view_slices, aiks_context)) {
      view_slices.composer_drew = true;
    } else if (!output_target) {
      if (composed &&
          DenialVulkanFallback(
              flutter_view_id, view_slices, aiks_context, audit, frame,
              stageable ? "scene not staged" : denial_composer_ineligible_,
              &transients_reset)) {
        view_slices.composer_drew = true;
      } else {
        DenialLogDecline(flutter_view_id, "scene not staged");
        composed = false;
      }
    } else {
      DenialTakeComposerHandover(flutter_view_id, *frame);
      composed =
          composed && DenialComposeEntries(view_slices, aiks_context,
                                           frame->submit_info().buffer_damage,
                                           audit, &transients_reset);
    }
    if (slices_rendered && !transients_reset) {
      // Slice renders appended to the host buffers; engine composition, when
      // it ran, already reset them.
      content_context.ResetTransientsBuffers();
    }
    if (composed) {
      view_slices.tree = denial_frame_tree_;
      view_slices.frame_size = pending_frame_size_;
      view_slices.transformation = pending_surface_transformation_;
      if (denial_dl_op_audit_enabled_) {
        DenialMaybeLogDlOpCensus();
      }
    } else {
      entries.clear();
    }
  }
#endif  // IMPELLER_SUPPORTS_RENDERING
  if (audit) {
    // CPU time to render changed slices and encode the composition, before
    // the present callback hands the target to deniald.
    const fml::TimeDelta elapsed = fml::TimePoint::Now() - compose_start;
    audit->compose_time = audit->compose_time + elapsed;
    audit->compose_max = std::max(audit->compose_max, elapsed);
    if (!composed) {
      ++audit->failed_frames;
    }
  }
  DenialPresentLayered(flutter_view_id, composed, std::move(frame));
}

#ifdef IMPELLER_SUPPORTS_RENDERING
bool EmbedderExternalViewEmbedder::DenialPrepareFrost(
    DenialViewSlices& view,
    impeller::ContentContext& content_context,
    const std::shared_ptr<impeller::Context>& context,
    const sk_sp<DlImage>& image,
    bool gles) {
  auto found = std::find_if(view.frosts.begin(), view.frosts.end(),
                            [&](const auto& f) { return f.image == image; });
  if (found != view.frosts.end() && found->storage.composer_key.has_value()) {
    found->frame = denial_slice_frame_;
    return true;
  }
  const DlISize size(image->width(), image->height());
  if (size.IsEmpty() || !denial_scene_composer_.has_value()) {
    return false;
  }
  auto storage = DenialAcquireComposerStorage(context, *denial_scene_composer_,
                                              denial_ticket_, size, gles);
  if (!storage.has_value()) {
    return false;
  }
  // A copy, texel for texel, at the storage's top-left corner.
  const DlRect whole = DlRect::MakeSize(DlSize(size));
  DisplayListBuilder builder(whole);
  DlPaint paint;
  paint.setBlendMode(DlBlendMode::kSrc);
  builder.DrawImageRect(image, whole, whole, DlImageSampling::kNearestNeighbor,
                        &paint);
  if (!DenialRenderSlice(content_context, context, storage.value(),
                         /*attachments=*/nullptr, /*msaa=*/false,
                         DlIRect::MakeSize(size), size, DlMatrix(),
                         builder.Build())) {
    return false;
  }
  if (found == view.frosts.end()) {
    found = view.frosts.insert(view.frosts.end(), {.image = image});
  }
  found->storage = std::move(storage.value());
  found->frame = denial_slice_frame_;
  return true;
}
#endif  // IMPELLER_SUPPORTS_RENDERING

void EmbedderExternalViewEmbedder::DenialRecompose(
    int64_t flutter_view_id,
    const std::shared_ptr<impeller::AiksContext>& aiks_context,
    std::unique_ptr<SurfaceFrame> frame) {
  DenialLayeredAudit* audit = DenialLayeredAuditFrame(flutter_view_id);
  const fml::TimePoint start = audit ? fml::TimePoint::Now() : fml::TimePoint();
  bool composed = false;
  auto view = denial_slices_.find(flutter_view_id);
#ifdef IMPELLER_SUPPORTS_RENDERING
  if (view != denial_slices_.end() && pending_denial_render_target_) {
    const bool stageable = !(denial_vulkan_fallback_ &&
                             view->second.composer_ineligible != nullptr);
    if (stageable &&
        DenialStageScene(flutter_view_id, view->second, aiks_context)) {
      view->second.composer_drew = true;
      composed = true;
    } else if (!pending_denial_render_target_->GetImpellerRenderTarget()) {
      composed = DenialVulkanFallback(
          flutter_view_id, view->second, aiks_context, audit, frame,
          stageable ? "recomposition not staged"
                    : view->second.composer_ineligible,
          /*transients_reset=*/nullptr);
      if (composed) {
        view->second.composer_drew = true;
      } else {
        DenialLogDecline(flutter_view_id, "recomposition not staged");
      }
    } else {
      DenialTakeComposerHandover(flutter_view_id, *frame);
      composed = DenialComposeEntries(view->second, aiks_context,
                                      frame->submit_info().buffer_damage, audit,
                                      /*transients_reset=*/nullptr);
    }
  }
#endif  // IMPELLER_SUPPORTS_RENDERING
  if (!composed && view != denial_slices_.end()) {
    view->second.tree = nullptr;
    view->second.entries.clear();
  }
  if (audit) {
    ++audit->recomposed_frames;
    const fml::TimeDelta elapsed = fml::TimePoint::Now() - start;
    audit->recompose_time = audit->recompose_time + elapsed;
    audit->recompose_max = std::max(audit->recompose_max, elapsed);
    if (!composed) {
      ++audit->failed_frames;
    }
  }
  DenialPresentLayered(flutter_view_id, composed, std::move(frame));
}

bool EmbedderExternalViewEmbedder::DenialComposeEntries(
    const DenialViewSlices& view,
    const std::shared_ptr<impeller::AiksContext>& aiks_context,
    const std::optional<DlRegion>& buffer_damage,
    DenialLayeredAudit* audit,
    bool* transients_reset,
    impeller::RenderTarget* target) {
#ifdef IMPELLER_SUPPORTS_RENDERING
  auto* impeller_target =
      target ? target
             : pending_denial_render_target_->GetImpellerRenderTarget();
  if (!impeller_target || !aiks_context) {
    return false;
  }
  const DlIRect frame_rect = DlIRect::MakeSize(pending_frame_size_);
  const bool full_repaint =
      !buffer_damage.has_value() ||
      (buffer_damage->isSimple() && !buffer_damage->isEmpty() &&
       buffer_damage->bounds() == frame_rect);
  if (!full_repaint && buffer_damage->isEmpty()) {
    // The target already holds this frame.
    return true;
  }
  if (audit) {
    if (full_repaint) {
      audit->composed_pixels += DenialSliceArea(pending_frame_size_);
    } else {
      for (const DlIRect& rect : buffer_damage->getRects()) {
        audit->composed_pixels += DenialSliceArea(rect.GetSize());
      }
    }
  }
  DisplayListBuilder composition(DlRect::Make(frame_rect));
  composition.Transform(pending_surface_transformation_);
  if (!full_repaint) {
    // As the direct path's partial repaint: keep the target outside the
    // damage and clear the repaired pixels themselves.
    const std::vector<DlIRect> rects = buffer_damage->getRects();
    if (rects.size() == 1u) {
      composition.ClipRect(DlRect::Make(rects.front()), DlClipOp::kIntersect,
                           false);
    } else {
      DlPathBuilder path;
      for (const DlIRect& rect : rects) {
        path.AddRect(DlRect::Make(rect));
      }
      composition.ClipPath(path.TakePath(), DlClipOp::kIntersect, false);
    }
    composition.Clear(DlColor::kTransparent());
  }
  std::vector<size_t> open_materials;
  for (const auto& entry : view.entries) {
    if (!entry.slice.has_value()) {
      DenialComposeCut(composition, entry.params, entry.cut, aiks_context.get(),
                       denial_texture_registry_.get(), open_materials);
      continue;
    }
    const DenialSlice& slot = view.slots[entry.slice.value()];
    // Slices hold target pixels (DenialRenderSlice). Inside an open material
    // the replayed mutators are active, so copy them in target space.
    composition.Save();
    composition.TransformReset();
    const DlIRect slice_target =
        DenialTargetRect(slot.bounds, slot.transformation);
    if (slot.placement.has_value()) {
      DlPaint paint;
      paint.setOpacity(slot.placement->opacity);
      for (const DenialPlacement::Blit& blit : slot.placement->blits) {
        if (audit) {
          audit->slice_blit_pixels += static_cast<uint64_t>(
              blit.destination.GetWidth() * blit.destination.GetHeight());
        }
        composition.DrawImageRect(slot.storage.image, blit.source,
                                  blit.destination, DlImageSampling::kLinear,
                                  &paint, DlSrcRectConstraint::kStrict);
      }
      composition.Restore();
      continue;
    }
    // Pixels outside the slice's paint region are transparent; skip them.
    for (const DlIRect& rect : slot.rects) {
      if (audit) {
        audit->slice_blit_pixels += DenialSliceArea(rect.GetSize());
      }
      const DlIRect target = DenialTargetRect(rect, slot.transformation);
      composition.DrawImageRect(
          slot.storage.image,
          DlRect::Make(
              target.Shift(-slice_target.GetLeft(), -slice_target.GetTop())),
          DlRect::Make(target), DlImageSampling::kNearestNeighbor, nullptr,
          DlSrcRectConstraint::kStrict);
    }
    composition.Restore();
  }
  for (size_t i = 0; i < open_materials.size(); ++i) {
    composition.Restore();
    composition.Restore();
  }
  auto color0 = impeller_target->GetColorAttachment(0u);
  color0.load_action =
      full_repaint ? impeller::LoadAction::kClear : impeller::LoadAction::kLoad;
  impeller_target->SetColorAttachment(color0, 0u);
  const bool gles = aiks_context->GetContext()->GetBackendType() ==
                    impeller::Context::BackendType::kOpenGLES;
  if (gles && denial_scene_composer_.has_value() &&
      std::any_of(view.slots.begin(), view.slots.end(),
                  [](const DenialSlice& slot) {
                    return slot.storage.composer_key.has_value();
                  })) {
    // The composer may still be reading this storage on its own queue. On
    // Vulkan the engine shares that queue: published versions are only read.
    if (!denial_scene_composer_->prepare_gles_read(
            denial_scene_composer_->user_data, pending_flutter_view_id_)) {
      return false;
    }
  }
  sk_sp<DisplayList> display_list = composition.Build();
  if (target != nullptr && denial_vulkan_fallback_ &&
      !denial_scene_composer_->lend_textures_vk(
          denial_scene_composer_->user_data, denial_ticket_)) {
    // Built: every image a texture resolved is the composer's to return.
    return false;
  }
  if (transients_reset) {
    *transients_reset = true;
  }
  auto& content_context = aiks_context->GetContentContext();
  const uint64_t failures = content_context.GetPassFailures();
  const bool rendered = impeller::RenderToTarget(
      content_context, *impeller_target, display_list,
      impeller::Rect::MakeSize(impeller_target->GetRenderTargetSize()),
      /*reset_host_buffer=*/true,
      /*is_onscreen=*/false);
  return rendered && content_context.GetPassFailures() == failures;
#else
  return false;
#endif  // IMPELLER_SUPPORTS_RENDERING
}

bool EmbedderExternalViewEmbedder::DenialVulkanFallback(
    int64_t flutter_view_id,
    const DenialViewSlices& view,
    const std::shared_ptr<impeller::AiksContext>& aiks_context,
    DenialLayeredAudit* audit,
    std::unique_ptr<SurfaceFrame>& frame,
    const char* reason,
    bool* transients_reset) {
#if defined(SHELL_ENABLE_VULKAN) && defined(IMPELLER_SUPPORTS_RENDERING)
  if (!denial_vulkan_fallback_ || denial_ticket_ == 0 || !aiks_context ||
      aiks_context->GetContext()->GetBackendType() !=
          impeller::Context::BackendType::kVulkan) {
    return false;
  }
  ++denial_fallbacks_;
  if (denial_fallbacks_ <= 16 ||
      (denial_fallbacks_ & (denial_fallbacks_ - 1)) == 0) {
    FML_LOG(ERROR) << "Denial scene composer could not take a frame of view "
                   << flutter_view_id << " (" << (reason ? reason : "unknown")
                   << "); the engine composes it, fallbacks="
                   << denial_fallbacks_;
  }
  const std::shared_ptr<impeller::Context>& context =
      aiks_context->GetContext();
  const DenialFlutterSceneComposer& composer = *denial_scene_composer_;
  auto storage =
      DenialAcquireComposerStorageVK(context, composer, denial_ticket_,
                                     pending_frame_size_, /*sampled=*/false);
  if (!storage.has_value()) {
    return false;
  }
  // The root of a direct frame: single-sample, cleared, its own depth and
  // stencil; Canvas renders backdrop passes into a readback layer.
  impeller::RenderTargetAllocator allocator(context->GetResourceAllocator());
  impeller::RenderTarget target = allocator.CreateOffscreen(
      *context, impeller::ISize(storage->size.width, storage->size.height),
      /*mip_count=*/1, "Denial engine fallback",
      impeller::RenderTarget::AttachmentConfig{
          .storage_mode = impeller::StorageMode::kDevicePrivate,
          .load_action = impeller::LoadAction::kClear,
          .store_action = impeller::StoreAction::kStore,
          .clear_color = impeller::Color::BlackTransparent()},
      impeller::RenderTarget::kDefaultStencilAttachmentConfig,
      storage->texture);
  if (!target.IsValid()) {
    FML_LOG(ERROR) << "Denial engine fallback target is invalid";
    return false;
  }
  DenialTextureLending lending{.composer = composer, .ticket = denial_ticket_};
  DenialSetTextureLending(&lending);
  const bool rendered =
      DenialComposeEntries(view, aiks_context, /*buffer_damage=*/std::nullopt,
                           audit, transients_reset, &target);
  DenialSetTextureLending(nullptr);
  // Submitted or given up: the composer takes its images back either way.
  composer.return_textures_vk(composer.user_data, denial_ticket_);
  if (!rendered) {
    FML_LOG(ERROR) << "Denial engine fallback composition failed";
    return false;
  }
  // The whole output changes renderer: report all of it, frame and buffer.
  SurfaceFrame::SubmitInfo info = frame->submit_info();
  info.frame_damage = std::nullopt;
  info.buffer_damage = std::nullopt;
  frame->set_submit_info(info);
  // A scene of that one slice, under the same ticket.
  const DlIRect frame_rect = DlIRect::MakeSize(pending_frame_size_);
  DenialViewSlices fallback;
  fallback.scene_revision = ++denial_fallback_revision_ | (uint64_t{1} << 63);
  fallback.slots.resize(1);
  DenialSlice& slot = fallback.slots.front();
  slot.storage = std::move(storage.value());
  slot.bounds = frame_rect;
  slot.transformation = DlMatrix();
  slot.rects = {frame_rect};
  fallback.entries.push_back({.slice = 0});
  return DenialStageScene(flutter_view_id, fallback, aiks_context);
#else
  return false;
#endif  // SHELL_ENABLE_VULKAN && IMPELLER_SUPPORTS_RENDERING
}

#ifdef IMPELLER_SUPPORTS_RENDERING
namespace {

FlutterRect DenialFlutterRect(const DlRect& rect) {
  return FlutterRect{.left = rect.GetLeft(),
                     .top = rect.GetTop(),
                     .right = rect.GetRight(),
                     .bottom = rect.GetBottom()};
}

FlutterTransformation DenialFlutterTransformation(const DlMatrix& matrix) {
  FlutterTransformation transformation = {};
  transformation.scaleX = matrix.m[0];
  transformation.skewX = matrix.m[4];
  transformation.transX = matrix.m[12];
  transformation.skewY = matrix.m[1];
  transformation.scaleY = matrix.m[5];
  transformation.transY = matrix.m[13];
  transformation.pers0 = matrix.m[3];
  transformation.pers1 = matrix.m[7];
  transformation.pers2 = matrix.m[15];
  return transformation;
}

FlutterRoundedRect DenialFlutterRoundedRect(const DlRoundRect& rrect) {
  const auto& radii = rrect.GetRadii();
  FlutterRoundedRect out = {};
  out.rect = DenialFlutterRect(rrect.GetBounds());
  out.upper_left_corner_radius = {radii.top_left.width, radii.top_left.height};
  out.upper_right_corner_radius = {radii.top_right.width,
                                   radii.top_right.height};
  out.lower_right_corner_radius = {radii.bottom_right.width,
                                   radii.bottom_right.height};
  out.lower_left_corner_radius = {radii.bottom_left.width,
                                  radii.bottom_left.height};
  return out;
}

// Describes `cut`'s material. Returns why it cannot be, or nullptr.
// `filter`'s parameters into `out`; the filter is eligible.
void DenialDescribeFilter(const DlImageFilter& filter,
                          DenialFlutterMaterial& out) {
  if (const DlBlurImageFilter* blur = filter.asBlur()) {
    out.filter = kDenialFlutterMaterialBlur;
    out.sigma_x = blur->sigma_x();
    out.sigma_y = blur->sigma_y();
    const float threshold = blur->backdrop_alpha_threshold();
    out.alpha_threshold =
        threshold < 0.0f ? -1.0 : std::clamp(threshold, 0.0f, 1.0f);
    return;
  }
  if (const DlGlassImageFilter* glass = filter.asGlass()) {
    out.filter = kDenialFlutterMaterialGlass;
    out.sigma_x = glass->sigma_x();
    out.sigma_y = glass->sigma_y();
    out.shape = DenialFlutterRoundedRect(glass->shape());
    out.thickness = glass->thickness();
    out.refraction = glass->refraction();
    out.dispersion = glass->dispersion();
    out.saturation = glass->saturation();
    out.tint = glass->tint().argb();
    out.tint_strength = glass->tint_strength();
    out.brightness = glass->brightness();
    out.light_angle = glass->light_angle();
    out.light_intensity = glass->light_intensity();
    out.edge_strength = glass->edge_strength();
    out.bevel_width_scale = glass->bevel_width_scale();
    out.refraction_depth_scale = glass->refraction_depth_scale();
    out.rim_width = glass->rim_width();
    out.rim_falloff = glass->rim_falloff();
    out.opposite_light_strength = glass->opposite_light_strength();
    const float threshold = glass->backdrop_alpha_threshold();
    out.alpha_threshold =
        threshold < 0.0f ? -1.0 : std::clamp(threshold, 0.0f, 1.0f);
  }
}

// The scene below a window, or a material cut, read now: a recomposition's
// damage pass may have invalidated the cache.
void DenialDescribeToken(const DenialCutEntry& cut,
                         DenialFlutterMaterial& out) {
  if (cut.backdrop_cache) {
    out.has_backdrop_token = true;
    out.backdrop_token = cut.backdrop_cache->token();
  }
}

const char* DenialDescribeMaterial(const DenialCutEntry& cut,
                                   DenialFlutterMaterial& out) {
  out = {};
  out.struct_size = sizeof(out);
  if (const char* reason = DenialMaterialIneligibility(cut)) {
    return reason;
  }
  if (cut.content_clip.has_value()) {
    out.has_content_clip = true;
    out.content_clip = DenialFlutterRect(*cut.content_clip);
  }
  out.blend_mode = static_cast<uint32_t>(cut.blend_mode);
  out.bounds = DenialFlutterRect(cut.bounds);
  if (cut.backdrop_id.has_value()) {
    out.has_backdrop_group = true;
    out.backdrop_group = cut.backdrop_id.value();
  }
  DenialDescribeToken(cut, out);
  DenialDescribeFilter(*cut.filter, out);
  return nullptr;
}

// A window's backdrop material: over its material bounds, or its content.
const char* DenialDescribeWindowMaterial(const DenialCutEntry& cut,
                                         DenialFlutterMaterial& out) {
  out = {};
  out.struct_size = sizeof(out);
  if (const char* reason = DenialWindowIneligibility(cut)) {
    return reason;
  }
  const auto& style = cut.window->style();
  out.blend_mode = static_cast<uint32_t>(DlBlendMode::kSrcOver);
  out.bounds =
      DenialFlutterRect(style.material_bounds.value_or(style.content_bounds));
  DenialDescribeToken(cut, out);
  DenialDescribeFilter(*cut.window->backdrop(), out);
  return nullptr;
}

// A frozen glass material's frost: the slice version the build copied it
// into (EmbedderExternalViewEmbedder::DenialPrepareFrost).
const char* DenialDescribeFrost(
    const EmbedderExternalViewEmbedder::DenialViewSlices& view,
    const DenialCutEntry& cut,
    DenialFlutterMaterial& out) {
  const auto frost =
      std::find_if(view.frosts.begin(), view.frosts.end(),
                   [&](const auto& f) { return f.image == cut.frozen_frost; });
  if (frost == view.frosts.end() || !frost->storage.composer_key.has_value()) {
    return "frozen frost storage";
  }
  out.has_frozen_frost = true;
  out.frozen_frost = frost->storage.composer_key.value();
  out.frozen_frost_bottom_up = frost->storage.bottom_up;
  out.frozen_frost_storage_width =
      static_cast<uint32_t>(frost->storage.size.width);
  out.frozen_frost_storage_height =
      static_cast<uint32_t>(frost->storage.size.height);
  out.frozen_frost_width = static_cast<uint32_t>(frost->image->width());
  out.frozen_frost_height = static_cast<uint32_t>(frost->image->height());
  out.frozen_frost_rect = DenialFlutterRect(cut.frozen_frost_rect);
  for (size_t i = 0; i < 4; ++i) {
    out.frozen_overlay[i] = cut.frozen_overlay[i];
  }
  out.frozen_opacity = cut.frozen_opacity;
  return nullptr;
}

DenialFlutterSceneSampling DenialFlutterSampling(DlImageSampling sampling) {
  switch (sampling) {
    case DlImageSampling::kNearestNeighbor:
      return kDenialFlutterSceneSamplingNearest;
    case DlImageSampling::kLinear:
      return kDenialFlutterSceneSamplingLinear;
    case DlImageSampling::kMipmapLinear:
      return kDenialFlutterSceneSamplingMipmapLinear;
    case DlImageSampling::kCubic:
      return kDenialFlutterSceneSamplingCubic;
  }
  return kDenialFlutterSceneSamplingLinear;
}

// A path clip's contours, as offsets into the scene's point and contour
// arrays, which grow while entries are described.
struct DenialClipPathRange {
  DenialFlutterClipPathFill fill;
  size_t first_point;
  size_t point_count;
  size_t first_contour;
  size_t contour_count;
};

// Receives the polygons Impeller's fill tessellation makes of a path.
class DenialContourWriter : public impeller::PathTessellator::VertexWriter {
 public:
  DenialContourWriter(std::vector<FlutterPoint>& points,
                      std::vector<uint32_t>& contour_ends)
      : points_(points),
        contour_ends_(contour_ends),
        first_point_(points.size()) {}

  void Write(impeller::Point point) override {
    points_.push_back({.x = point.x, .y = point.y});
  }

  void EndContour() override {
    const uint32_t end = static_cast<uint32_t>(points_.size() - first_point_);
    const uint32_t start =
        contour_ends_.size() > first_contour_ ? contour_ends_.back() : 0u;
    if (end > start) {
      contour_ends_.push_back(end);
    }
  }

 private:
  std::vector<FlutterPoint>& points_;
  std::vector<uint32_t>& contour_ends_;
  const size_t first_point_;
  const size_t first_contour_ = contour_ends_.size();
};

// Flattens `source` as Impeller fills it under `transform` (the clip's
// space to target pixels), into the scene's arrays.
DenialClipPathRange DenialFlattenClip(const impeller::PathSource& source,
                                      const DlMatrix& transform,
                                      std::vector<FlutterPoint>& points,
                                      std::vector<uint32_t>& contour_ends) {
  DenialClipPathRange range = {
      .fill = source.GetFillType() == impeller::FillType::kOdd
                  ? kDenialFlutterClipPathFillEvenOdd
                  : kDenialFlutterClipPathFillNonZero,
      .first_point = points.size(),
      .first_contour = contour_ends.size(),
  };
  DenialContourWriter writer(points, contour_ends);
  impeller::PathTessellator::PathToFilledVertices(
      source, writer, transform.GetMaxBasisLengthXY());
  range.point_count = points.size() - range.first_point;
  range.contour_count = contour_ends.size() - range.first_contour;
  return range;
}

// Appends `mutators` outermost first; path and round-superellipse clips
// flattened under `root` (scene to target pixels) and the transforms before
// them. Returns why they cannot be described, or nullptr.
const char* DenialDescribeMutators(
    const MutatorsStack& mutators,
    const DlMatrix& root,
    std::vector<FlutterPlatformViewMutation>& out,
    std::vector<DenialClipPathRange>& paths,
    std::vector<FlutterPoint>& points,
    std::vector<uint32_t>& contour_ends) {
  DlMatrix transform = root;
  for (auto it = mutators.Begin(); it != mutators.End(); ++it) {
    const auto& mutator = *it;
    FlutterPlatformViewMutation mutation = {};
    switch (mutator->GetType()) {
      case MutatorType::kClipRect:
        mutation.type = kFlutterPlatformViewMutationTypeClipRect;
        mutation.clip_rect = DenialFlutterRect(mutator->GetRect());
        break;
      case MutatorType::kClipRRect:
        mutation.type = kFlutterPlatformViewMutationTypeClipRoundedRect;
        mutation.clip_rounded_rect =
            DenialFlutterRoundedRect(mutator->GetRRect());
        break;
      case MutatorType::kTransform:
        if (DenialMatrixHasDepth(mutator->GetMatrix())) {
          return "3D transform";
        }
        mutation.type = kFlutterPlatformViewMutationTypeTransformation;
        mutation.transformation =
            DenialFlutterTransformation(mutator->GetMatrix());
        transform = transform * mutator->GetMatrix();
        break;
      case MutatorType::kOpacity:
        mutation.type = kFlutterPlatformViewMutationTypeOpacity;
        mutation.opacity = mutator->GetAlphaFloat();
        break;
      case MutatorType::kClipRSE: {
        const impeller::RoundSuperellipsePathSource source(mutator->GetRSE());
        mutation.type = kDenialFlutterPlatformViewMutationTypeClipPath;
        mutation.clip_rect = DenialFlutterRect(source.GetBounds());
        paths.push_back(
            DenialFlattenClip(source, transform, points, contour_ends));
        break;
      }
      case MutatorType::kClipPath: {
        const DlPath& path = mutator->GetPath();
        mutation.type = kDenialFlutterPlatformViewMutationTypeClipPath;
        mutation.clip_rect = DenialFlutterRect(path.GetBounds());
        paths.push_back(
            DenialFlattenClip(path, transform, points, contour_ends));
        break;
      }
      case MutatorType::kBackdropFilter:
      case MutatorType::kBackdropClipRect:
      case MutatorType::kBackdropClipRRect:
      case MutatorType::kBackdropClipRSuperellipse:
      case MutatorType::kBackdropClipPath:
        // Not replayed by engine composition either.
        continue;
    }
    out.push_back(mutation);
  }
  return nullptr;
}

}  // namespace
#endif  // IMPELLER_SUPPORTS_RENDERING

void EmbedderExternalViewEmbedder::SetDenialFrameRequest(
    std::function<void()> request) {
  denial_frame_request_ = std::move(request);
}

void EmbedderExternalViewEmbedder::SetDenialSceneComposer(
    DenialFlutterSceneComposer composer) {
  // Installed once (EmbedderEngine), before any slot holds composer storage.
  denial_scene_composer_ = composer;
  denial_vulkan_fallback_ = composer.acquire_writer_vk != nullptr &&
                            composer.resolve_texture_vk != nullptr &&
                            composer.lend_textures_vk != nullptr &&
                            composer.return_textures_vk != nullptr;
}

bool EmbedderExternalViewEmbedder::DenialTakeComposerHandover(
    int64_t flutter_view_id,
    SurfaceFrame& frame) {
  auto view = denial_slices_.find(flutter_view_id);
  const bool drew = view != denial_slices_.end() && view->second.composer_drew;
  if (view != denial_slices_.end()) {
    view->second.composer_drew = false;
  }
  if (!drew && !denial_composer_pinned_) {
    return false;
  }
  denial_composer_pinned_ = false;
  denial_handover_taken_.insert(flutter_view_id);
  SurfaceFrame::SubmitInfo info = frame.submit_info();
  info.frame_damage = std::nullopt;
  info.buffer_damage = std::nullopt;
  frame.set_submit_info(info);
  return true;
}

bool EmbedderExternalViewEmbedder::DenialPinBackdrop(int64_t token) {
  if (denial_ticket_ == 0 || !denial_scene_composer_.has_value() ||
      !denial_scene_composer_->pin_backdrop(denial_scene_composer_->user_data,
                                            denial_ticket_, token)) {
    return false;
  }
  denial_composer_pinned_ = true;
  return true;
}

void EmbedderExternalViewEmbedder::DenialCancelTicket() {
  if (denial_ticket_ != 0 && denial_scene_composer_.has_value()) {
    denial_scene_composer_->cancel(denial_scene_composer_->user_data,
                                   denial_ticket_);
  }
  denial_ticket_ = 0;
}

void EmbedderExternalViewEmbedder::DenialLogDecline(int64_t flutter_view_id,
                                                    const char* reason) {
  // Only the scene composer draws this target: the frame is skipped and the
  // output keeps its last one.
  ++denial_declines_;
  if (denial_declines_ <= 16 ||
      (denial_declines_ & (denial_declines_ - 1)) == 0) {
    FML_LOG(ERROR) << "Denial scene composer declined a frame of view "
                   << flutter_view_id << " (" << reason
                   << "); frame skipped, declines=" << denial_declines_;
  }
}

void EmbedderExternalViewEmbedder::DenialLogComposerFallback(
    int64_t flutter_view_id,
    const char* reason) {
  // A few lines are enough to see what keeps frames from the composer.
  if (denial_stage_fallbacks_logged_ < 16) {
    ++denial_stage_fallbacks_logged_;
    FML_LOG(IMPORTANT) << "Denial scene composer: engine composes view "
                       << flutter_view_id << " (" << reason << ")";
  }
}

bool EmbedderExternalViewEmbedder::DenialStageScene(
    int64_t flutter_view_id,
    DenialViewSlices& view,
    const std::shared_ptr<impeller::AiksContext>& aiks_context) {
#ifndef IMPELLER_SUPPORTS_RENDERING
  DenialCancelTicket();
  return false;
#else
  if (denial_ticket_ == 0 || !denial_scene_composer_.has_value()) {
    return false;
  }
  const char* unsupported = nullptr;
  std::vector<DenialFlutterSceneEntry> entries;
  entries.reserve(view.entries.size());
  std::vector<DenialFlutterSliceBlit> blits;
  std::vector<FlutterPlatformViewMutation> mutations;
  // Path clips, in mutation order, and their contours.
  std::vector<DenialClipPathRange> path_ranges;
  std::vector<FlutterPoint> path_points;
  std::vector<uint32_t> path_contour_ends;
  // Each entry's first path clip and count.
  std::vector<std::pair<size_t, size_t>> entry_paths;
  entry_paths.reserve(view.entries.size());
  // One per material begin and window material, in entry order.
  std::vector<DenialFlutterMaterial> materials;
  // Offsets into `blits` and `mutations`, which grow while entries are
  // described; pointers are taken once both are complete.
  std::vector<std::pair<size_t, size_t>> ranges;
  ranges.reserve(view.entries.size());
  for (const auto& entry : view.entries) {
    DenialFlutterSceneEntry out = {};
    out.struct_size = sizeof(out);
    if (entry.slice.has_value()) {
      const DenialSlice& slot = view.slots[entry.slice.value()];
      if (!slot.storage.composer_key.has_value()) {
        unsupported = "engine-owned slice storage";
        break;
      }
      out.kind = kDenialFlutterSceneEntrySlice;
      out.slice = slot.storage.composer_key.value();
      out.slice_bottom_up = slot.storage.bottom_up;
      out.slice_storage_width = static_cast<uint32_t>(slot.storage.size.width);
      out.slice_storage_height =
          static_cast<uint32_t>(slot.storage.size.height);
      const size_t first = blits.size();
      const DlIRect slice_target =
          DenialTargetRect(slot.bounds, slot.transformation);
      if (slot.placement.has_value()) {
        // Scaled blits, sampled linearly, at the picture's group opacity.
        out.sampling = kDenialFlutterSceneSamplingLinear;
        out.surface_opacity = slot.placement->opacity;
        for (const DenialPlacement::Blit& blit : slot.placement->blits) {
          blits.push_back({.source = DenialFlutterRect(blit.source),
                           .destination = DenialFlutterRect(blit.destination)});
        }
      } else {
        for (const DlIRect& rect : slot.rects) {
          const DlIRect target = DenialTargetRect(rect, slot.transformation);
          blits.push_back(
              {.source = DenialFlutterRect(DlRect::Make(target.Shift(
                   -slice_target.GetLeft(), -slice_target.GetTop()))),
               .destination = DenialFlutterRect(DlRect::Make(target))});
        }
      }
      ranges.emplace_back(first, blits.size() - first);
      entry_paths.emplace_back(path_ranges.size(), 0);
      entries.push_back(out);
      continue;
    }
    const DenialCutEntry& cut = entry.cut;
    switch (cut.kind) {
      case DenialCutEntry::Kind::kMaterialBegin:
        out.kind = kDenialFlutterSceneEntryMaterialBegin;
        unsupported = DenialDescribeMaterial(cut, materials.emplace_back());
        if (!unsupported && cut.frozen_frost) {
          unsupported = DenialDescribeFrost(view, cut, materials.back());
        }
        break;
      case DenialCutEntry::Kind::kMaterialEnd:
        out.kind = kDenialFlutterSceneEntryMaterialEnd;
        ranges.emplace_back(mutations.size(), 0);
        entry_paths.emplace_back(path_ranges.size(), 0);
        entries.push_back(out);
        continue;
      case DenialCutEntry::Kind::kWindowSurface:
        if (!cut.window) {
          unsupported = "window without style";
          break;
        }
        if (cut.window->backdrop()) {
          out.kind = kDenialFlutterSceneEntryWindowMaterial;
          unsupported =
              DenialDescribeWindowMaterial(cut, materials.emplace_back());
          if (unsupported) {
            break;
          }
        } else {
          out.kind = kDenialFlutterSceneEntryWindow;
        }
        {
          const auto& style = cut.window->style();
          out.window_bounds = DenialFlutterRect(style.bounds);
          out.content_bounds = DenialFlutterRect(style.content_bounds);
          out.has_material_bounds = style.material_bounds.has_value();
          if (style.material_bounds.has_value()) {
            out.material_bounds = DenialFlutterRect(*style.material_bounds);
          }
          out.radius = style.radius;
          out.frame_color = style.frame_color.argb();
          out.direct_texture = cut.window->direct_texture();
        }
        break;
      case DenialCutEntry::Kind::kTexture:
        out.kind = kDenialFlutterSceneEntryTexture;
        break;
      case DenialCutEntry::Kind::kSliceBreak:
        continue;
    }
    if (unsupported) {
      break;
    }
    out.texture_id = cut.texture_id;
    out.texture_bounds = DenialFlutterRect(cut.texture_bounds);
    out.texture_transform = DenialFlutterTransformation(cut.texture_transform);
    out.sampling = DenialFlutterSampling(cut.sampling);
    out.surface_opacity = cut.surface_opacity;
    out.freeze = cut.freeze;
    const size_t first = mutations.size();
    const size_t first_path = path_ranges.size();
    unsupported = DenialDescribeMutators(
        entry.params.mutatorsStack(), pending_surface_transformation_,
        mutations, path_ranges, path_points, path_contour_ends);
    if (unsupported) {
      break;
    }
    ranges.emplace_back(first, mutations.size() - first);
    entry_paths.emplace_back(first_path, path_ranges.size() - first_path);
    entries.push_back(out);
  }
  if (unsupported) {
    DenialLogComposerFallback(flutter_view_id, unsupported);
    if (!denial_vulkan_fallback_) {
      DenialCancelTicket();
    }
    return false;
  }
  // Every array is complete: take pointers.
  std::vector<DenialFlutterClipPath> clip_paths;
  clip_paths.reserve(path_ranges.size());
  for (const DenialClipPathRange& range : path_ranges) {
    clip_paths.push_back({
        .fill = range.fill,
        .point_count = range.point_count,
        .points = range.point_count ? path_points.data() + range.first_point
                                    : nullptr,
        .contour_count = range.contour_count,
        .contour_ends = range.contour_count
                            ? path_contour_ends.data() + range.first_contour
                            : nullptr,
    });
  }
  size_t material = 0;
  for (size_t i = 0; i < entries.size(); ++i) {
    auto& out = entries[i];
    out.clip_path_count = entry_paths[i].second;
    out.clip_paths = out.clip_path_count
                         ? clip_paths.data() + entry_paths[i].first
                         : nullptr;
    if (out.kind == kDenialFlutterSceneEntrySlice) {
      out.blit_count = ranges[i].second;
      out.blits = out.blit_count ? blits.data() + ranges[i].first : nullptr;
    } else {
      out.mutation_count = ranges[i].second;
      out.mutations =
          out.mutation_count ? mutations.data() + ranges[i].first : nullptr;
    }
    if (out.kind == kDenialFlutterSceneEntryMaterialBegin ||
        out.kind == kDenialFlutterSceneEntryWindowMaterial) {
      out.material = &materials[material++];
    }
  }
  DenialFlutterScene scene = {};
  scene.struct_size = sizeof(scene);
  scene.view_id = flutter_view_id;
  scene.ticket = denial_ticket_;
  scene.scene_revision = view.scene_revision;
  scene.width = static_cast<uint32_t>(pending_frame_size_.width);
  scene.height = static_cast<uint32_t>(pending_frame_size_.height);
  scene.output_from_scene =
      DenialFlutterTransformation(pending_surface_transformation_);
  scene.entry_count = entries.size();
  scene.entries = entries.data();
  // Versions written since the last staged scene that this scene shows; a
  // version replaced before it was ever staged left with its slot.
  std::vector<DenialFlutterSliceKey> rewritten;
  for (const DenialSlice& slot : view.slots) {
    if (slot.storage.composer_unpublished) {
      rewritten.push_back(slot.storage.composer_key.value());
    }
  }
  for (const DenialFrostSlice& frost : view.frosts) {
    if (frost.storage.composer_unpublished) {
      rewritten.push_back(frost.storage.composer_key.value());
    }
  }
  scene.rewritten_count = rewritten.size();
  scene.rewritten = rewritten.empty() ? nullptr : rewritten.data();
  if (!denial_scene_composer_->stage(denial_scene_composer_->user_data,
                                     &scene)) {
    // With lent client images the ticket stays for the engine's fallback;
    // DenialPresentLayered cancels whatever is left.
    if (!denial_vulkan_fallback_) {
      DenialCancelTicket();
    }
    return false;
  }
  // The embedder took responsibility for every pending version.
  for (DenialSlice& slot : view.slots) {
    slot.storage.composer_unpublished = false;
  }
  for (DenialFrostSlice& frost : view.frosts) {
    frost.storage.composer_unpublished = false;
  }
  // Staged: the embedder presents this ticket with the root frame.
  denial_ticket_ = 0;
  // The engine draws nothing more for this frame, so the reactor would not
  // run and a texture the engine let go of would keep its cleanup callback
  // waiting. For a client buffer the engine composed in an earlier frame,
  // that callback is what returns the buffer to its client.
#ifdef SHELL_ENABLE_GL
  if (aiks_context && aiks_context->GetContext()->GetBackendType() ==
                          impeller::Context::BackendType::kOpenGLES) {
    [[maybe_unused]] const bool reacted =
        impeller::ContextGLES::Cast(*aiks_context->GetContext())
            .GetReactor()
            ->React();
  }
#endif  // SHELL_ENABLE_GL
  return true;
#endif  // IMPELLER_SUPPORTS_RENDERING
}

void EmbedderExternalViewEmbedder::DenialPresentLayered(
    int64_t flutter_view_id,
    bool composed,
    std::unique_ptr<SurfaceFrame> frame) {
  // A staged frame consumed its ticket; any other is the engine's.
  DenialCancelTicket();
  if (!composed) {
    FML_LOG(ERROR) << "Denial layered composition failed; frame skipped";
    pending_denial_render_target_.reset();
    frame->Submit();
    denial_failed_views_.insert(flutter_view_id);
    return;
  }

  const auto presentation_time_optional =
      frame->submit_info().presentation_time;
  const uint64_t presentation_time =
      presentation_time_optional.has_value()
          ? presentation_time_optional->ToEpochDelta().ToNanoseconds()
          : 0;
  EmbedderLayers presented_layers(
      pending_frame_size_, pending_device_pixel_ratio_,
      pending_surface_transformation_, presentation_time);
  presented_layers.PushBackingStoreLayer(
      pending_denial_render_target_->GetBackingStore(),
      {DlIRect::MakeSize(pending_frame_size_)});
  const bool presented = presented_layers.InvokePresentCallback(
      flutter_view_id, present_callback_);
  pending_denial_render_target_.reset();
  if (!frame->Submit() || !presented) {
    denial_failed_views_.insert(flutter_view_id);
  }
}

bool EmbedderExternalViewEmbedder::DenialTakeSubmitFailure(
    int64_t flutter_view_id) {
  const bool failed = denial_failed_views_.erase(flutter_view_id) > 0;
  const bool handed = denial_handover_taken_.erase(flutter_view_id) > 0;
  if (failed && handed) {
    // The retry repaints and reports everything again.
    auto view = denial_slices_.find(flutter_view_id);
    if (view != denial_slices_.end()) {
      view->second.composer_drew = true;
    }
  }
  return failed;
}

}  // namespace flutter
