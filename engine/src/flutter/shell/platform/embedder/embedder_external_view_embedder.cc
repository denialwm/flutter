// Copyright 2013 The Flutter Authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "flutter/shell/platform/embedder/embedder_external_view_embedder.h"
#include "flutter/shell/platform/embedder/embedder_external_texture_resolver.h"

#include <algorithm>
#include <cassert>
#include <cctype>
#include <cmath>
#include <cstdlib>
#include <iomanip>
#include <limits>
#include <sstream>
#include <string>
#include <utility>

#include "flutter/common/constants.h"
#include "flutter/display_list/dl_text.h"
#include "flutter/display_list/effects/color_sources/dl_linear_gradient_color_source.h"
#include "flutter/display_list/effects/dl_mask_filter.h"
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
#include "impeller/typographer/glyph_atlas.h"            // nogncheck
#include "impeller/typographer/lazy_glyph_atlas.h"       // nogncheck
#include "impeller/typographer/text_frame.h"             // nogncheck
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

static bool DenialEnvFlagEnabled(const char* name,
                                 const char* fallback = nullptr,
                                 bool default_value = false) {
  const char* value = std::getenv(name);
  if (value == nullptr && fallback != nullptr) {
    value = std::getenv(fallback);
  }
  if (value == nullptr) {
    return default_value;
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

static bool DenialRenderAuditSlicesRequested() {
  static const bool enabled = DenialEnvFlagEnabled("DENIAL_RENDER_AUDIT_SLICES",
                                                   "DENIA_RENDER_AUDIT_SLICES");
  return enabled;
}

static bool DenialDirectDrawRequested() {
  return DenialEnvFlagEnabled("DENIAL_STAGECRAFT_DIRECT_DRAW", nullptr, true);
}

static bool DenialDirectAuditRequested() {
  return DenialEnvFlagEnabled("DENIAL_DIRECT_AUDIT") ||
         DenialRenderAuditRequested();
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
      denial_direct_draw_enabled_(DenialDirectDrawRequested()),
      denial_direct_audit_enabled_(DenialDirectAuditRequested()) {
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
  denial_slice_split_.Reset();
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
    denial_slice_split_.Reset();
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
  DenialSliceSplitState& s = denial_slice_split_;
  auto emit_break = [&]() -> int64_t {
    ++s.splits;
    DenialCutEntry entry;
    entry.kind = DenialCutEntry::Kind::kSliceBreak;
    return DenialRegisterCut(std::make_unique<EmbeddedViewParams>(
                                 DlMatrix(), DlSize(), MutatorsStack()),
                             std::move(entry));
  };
  auto place_break_after_last = [&]() -> int64_t {
    const int64_t cut_id = emit_break();
    if (s.last_large_after_cut != nullptr &&
        s.last_large_depth <= state_depth) {
      *s.last_large_after_cut = cut_id;
      return -1;
    }
    return cut_id;
  };
  if (!can_split) {
    if (!s.split && s.last_large_after_cut != nullptr &&
        s.splits < kMaxSplitsPerSection) {
      s.split = true;
      *s.last_large_after_cut = emit_break();
      s.ClearLastLarge();
    }
    return -1;
  }
  const DlRect frame = DlRect::Make(DlIRect::MakeSize(pending_frame_size_));
  const uint64_t frame_area = static_cast<uint64_t>(pending_frame_size_.width) *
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
    if (s.last_large_after_cut != nullptr && !s.split) {
      if (s.last_large_full_frame && full_frame) {
        // Keep consecutive full-frame static backdrop layers (background fill,
        // wallpaper, backdrop scrim) merged in one slice to avoid extra
        // full-screen textures and Stagecraft overdraw.
        s.SetLastLarge(after_cut_slot, state_depth, true);
        return -1;
      }
      if (s.splits < kMaxSplitsPerSection) {
        // Consecutive large layers where at least one is sub-screen or
        // translating (such as wallpaper followed by a sliding launcher page,
        // or two adjacent pages in a PageView): give each its own slice so
        // static backdrops stay cached and moving pages can be placed without
        // re-rasterizing.
        const int64_t before_cut = place_break_after_last();
        s.SetLastLarge(after_cut_slot, state_depth, full_frame);
        return before_cut;
      }
    }
    if (s.split && s.splits < kMaxSplitsPerSection) {
      // A large layer (such as a shade or PIN scrim) arrived after small
      // layers: isolate it in its own slice so neither small foreground layers
      // nor the static backdrop behind it force full-screen repaints.
      s.split = false;
      s.SetLastLarge(after_cut_slot, state_depth, full_frame);
      return emit_break();
    }
    if (!s.split) {
      s.SetLastLarge(after_cut_slot, state_depth, full_frame);
    }
    return -1;
  }
  if (s.last_large_after_cut != nullptr && !s.split &&
      s.splits < kMaxSplitsPerSection) {
    s.split = true;
    const int64_t before_cut = place_break_after_last();
    s.ClearLastLarge();
    return before_cut;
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

void EmbedderExternalViewEmbedder::DenialMaybeLogDirectAudit() {
  if (!denial_direct_audit_enabled_) {
    return;
  }
  ++denial_direct_audit_.frames;
  const fml::TimePoint now = fml::TimePoint::Now();
  if (!denial_direct_audit_.initialized) {
    denial_direct_audit_.initialized = true;
    denial_direct_audit_.last_report = now;
    return;
  }
  if (now - denial_direct_audit_.last_report < fml::TimeDelta::FromSeconds(3)) {
    return;
  }
  denial_direct_audit_.last_report = now;
  const auto& a = denial_direct_audit_;
  const double pct = a.total_slices > 0
                         ? 100.0 * static_cast<double>(a.direct_slices) /
                               static_cast<double>(a.total_slices)
                         : 0.0;
  std::ostringstream reasons;
  if (!a.fallback_reasons.empty()) {
    std::vector<std::pair<std::string, uint64_t>> sorted(
        a.fallback_reasons.begin(), a.fallback_reasons.end());
    std::sort(sorted.begin(), sorted.end(),
              [](const auto& x, const auto& y) { return x.second > y.second; });
    reasons << " fallbacks=[";
    for (size_t i = 0; i < sorted.size() && i < 8; ++i) {
      if (i > 0) {
        reasons << ", ";
      }
      reasons << sorted[i].first << ":" << sorted[i].second;
    }
    reasons << "]";
  }
  FML_LOG(IMPORTANT) << std::fixed << std::setprecision(1)
                     << "Denial direct-draw audit frames=" << a.frames
                     << " direct=" << a.direct_slices << "/" << a.total_slices
                     << " (" << pct << "%)"
                     << " reused=" << a.direct_reused
                     << " fallback=" << a.fallback_slices
                     << " shapes=" << a.direct_shapes
                     << " tex_quads=" << a.direct_tex_quads << reasons.str();
}

#ifdef IMPELLER_SUPPORTS_RENDERING
namespace {

// Base DlOpReceiver that concatenates standard 2D/4x4 transforms onto
// CurrentMatrix() and forwards all unsupported draw* ops to OnUnsupportedDraw.
class DenialRejectDrawsReceiver : public virtual DlOpReceiver {
 public:
  void translate(DlScalar tx, DlScalar ty) override {
    CurrentMatrix() = CurrentMatrix() * DlMatrix::MakeTranslation({tx, ty, 0});
  }
  void scale(DlScalar sx, DlScalar sy) override {
    CurrentMatrix() = CurrentMatrix() * DlMatrix::MakeScale({sx, sy, 1});
  }
  void rotate(DlScalar degrees) override {
    CurrentMatrix() =
        CurrentMatrix() * DlMatrix::MakeRotationZ(DlDegrees(degrees));
  }
  void skew(DlScalar sx, DlScalar sy) override {
    CurrentMatrix() = CurrentMatrix() * DlMatrix::MakeSkew(sx, sy);
  }
  void transformReset() override { CurrentMatrix() = DlMatrix(); }
  // clang-format off
  void transform2DAffine(DlScalar mxx, DlScalar mxy, DlScalar mxt,
                         DlScalar myx, DlScalar myy, DlScalar myt) override {
    CurrentMatrix() = CurrentMatrix() * DlMatrix::MakeRow(mxx, mxy, 0, mxt,
                                                          myx, myy, 0, myt,
                                                          0, 0, 1, 0,
                                                          0, 0, 0, 1);
  }
  void transformFullPerspective(
      DlScalar mxx, DlScalar mxy, DlScalar mxz, DlScalar mxt,
      DlScalar myx, DlScalar myy, DlScalar myz, DlScalar myt,
      DlScalar mzx, DlScalar mzy, DlScalar mzz, DlScalar mzt,
      DlScalar mwx, DlScalar mwy, DlScalar mwz, DlScalar mwt) override {
    CurrentMatrix() = CurrentMatrix() * DlMatrix::MakeRow(mxx, mxy, mxz, mxt,
                                                          myx, myy, myz, myt,
                                                          mzx, mzy, mzz, mzt,
                                                          mwx, mwy, mwz, mwt);
  }
  // clang-format on

  void drawColor(DlColor, DlBlendMode) override {
    OnUnsupportedDraw("drawColor");
  }
  void drawPaint() override { OnUnsupportedDraw("drawPaint"); }
  void drawLine(const DlPoint&, const DlPoint&) override {
    OnUnsupportedDraw("drawLine");
  }
  void drawDashedLine(const DlPoint&,
                      const DlPoint&,
                      DlScalar,
                      DlScalar) override {
    OnUnsupportedDraw("drawDashedLine");
  }
  void drawRect(const DlRect&) override { OnUnsupportedDraw("drawRect"); }
  void drawOval(const DlRect&) override { OnUnsupportedDraw("drawOval"); }
  void drawCircle(const DlPoint&, DlScalar) override {
    OnUnsupportedDraw("drawCircle");
  }
  void drawRoundRect(const DlRoundRect&) override {
    OnUnsupportedDraw("drawRoundRect");
  }
  void drawDiffRoundRect(const DlRoundRect&, const DlRoundRect&) override {
    OnUnsupportedDraw("drawDiffRRect");
  }
  void drawRoundSuperellipse(const DlRoundSuperellipse&) override {
    OnUnsupportedDraw("drawRSE");
  }
  void drawPath(const DlPath&) override { OnUnsupportedDraw("drawPath"); }
  void drawArc(const DlRect&, DlScalar, DlScalar, bool) override {
    OnUnsupportedDraw("drawArc");
  }
  void drawPoints(DlPointMode, uint32_t, const DlPoint[]) override {
    OnUnsupportedDraw("drawPoints");
  }
  void drawVertices(const std::shared_ptr<DlVertices>&, DlBlendMode) override {
    OnUnsupportedDraw("drawVertices");
  }
  void drawImage(const sk_sp<DlImage>,
                 const DlPoint&,
                 DlImageSampling,
                 bool) override {
    OnUnsupportedDraw("drawImage");
  }
  void drawImageRect(const sk_sp<DlImage>,
                     const DlRect&,
                     const DlRect&,
                     DlImageSampling,
                     bool,
                     DlSrcRectConstraint) override {
    OnUnsupportedDraw("drawImageRect");
  }
  void drawImageNine(const sk_sp<DlImage>,
                     const DlIRect&,
                     const DlRect&,
                     DlFilterMode,
                     bool) override {
    OnUnsupportedDraw("drawImageNine");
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
    OnUnsupportedDraw("drawAtlas");
  }
  void drawDisplayList(const sk_sp<DisplayList>, DlScalar) override {
    OnUnsupportedDraw("drawDisplayList");
  }
  void drawText(const std::shared_ptr<DlText>&, DlScalar, DlScalar) override {
    OnUnsupportedDraw("drawText");
  }
  void drawShadow(const DlPath&,
                  const DlColor,
                  const DlScalar,
                  bool,
                  DlScalar) override {
    OnUnsupportedDraw("drawShadow");
  }

 protected:
  ~DenialRejectDrawsReceiver() = default;
  virtual void OnUnsupportedDraw(const char* op) = 0;
  virtual DlMatrix& CurrentMatrix() = 0;
};

bool DenialRectsClose(const DlRect& a, const DlRect& b, DlScalar eps) {
  return std::abs(a.GetLeft() - b.GetLeft()) <= eps &&
         std::abs(a.GetTop() - b.GetTop()) <= eps &&
         std::abs(a.GetRight() - b.GetRight()) <= eps &&
         std::abs(a.GetBottom() - b.GetBottom()) <= eps;
}

bool DenialRectNearInt(const DlRect& r, DlScalar eps = 1.0f / 64.0f) {
  const auto near = [eps](DlScalar v) {
    return std::abs(v - std::round(v)) <= eps;
  };
  return near(r.GetLeft()) && near(r.GetTop()) && near(r.GetRight()) &&
         near(r.GetBottom());
}

// Orthogonal axis-aligned 2D transform (0/90/180/270-degree rotation plus
// positive per-axis scale, and optional reflection when permitted).
struct DenialOrtho2D {
  bool swapped = false;
  bool flip_x = false;
  bool flip_y = false;
  float sx = 1.0f;  // positive scene-X scale (|m[0]| or |m[4]|)
  float sy = 1.0f;  // positive scene-Y scale (|m[5]| or |m[1]|)

  bool SameOrientation(const DenialOrtho2D& other) const {
    return swapped == other.swapped && flip_x == other.flip_x &&
           flip_y == other.flip_y;
  }
};

std::optional<DenialOrtho2D> DenialClassifyOrtho2D(
    const DlMatrix& m,
    bool allow_reflection = false) {
  if (m.m[2] != 0.0f || m.m[3] != 0.0f || m.m[6] != 0.0f || m.m[7] != 0.0f ||
      m.m[8] != 0.0f || m.m[9] != 0.0f || m.m[11] != 0.0f || m.m[15] != 1.0f ||
      !std::isfinite(m.m[0]) || !std::isfinite(m.m[1]) ||
      !std::isfinite(m.m[4]) || !std::isfinite(m.m[5]) ||
      !std::isfinite(m.m[10]) || !std::isfinite(m.m[12]) ||
      !std::isfinite(m.m[13])) {
    return std::nullopt;
  }
  constexpr float kMinScale = 1e-6f;
  constexpr float kZeroTol = 1e-6f;
  const float a0 = std::abs(m.m[0]);
  const float a1 = std::abs(m.m[1]);
  const float a4 = std::abs(m.m[4]);
  const float a5 = std::abs(m.m[5]);
  const float diag_max = std::max(a0, a5);
  if (a0 > kMinScale && a5 > kMinScale && a1 <= kZeroTol * diag_max &&
      a4 <= kZeroTol * diag_max) {
    if (!allow_reflection && (m.m[0] * m.m[5] <= 0.0f)) {
      return std::nullopt;
    }
    return DenialOrtho2D{.swapped = false,
                         .flip_x = m.m[0] < 0.0f,
                         .flip_y = m.m[5] < 0.0f,
                         .sx = a0,
                         .sy = a5};
  }
  const float off_max = std::max(a1, a4);
  if (a1 > kMinScale && a4 > kMinScale && a0 <= kZeroTol * off_max &&
      a5 <= kZeroTol * off_max) {
    if (!allow_reflection && (m.m[1] * m.m[4] >= 0.0f)) {
      return std::nullopt;
    }
    return DenialOrtho2D{.swapped = true,
                         .flip_x = m.m[4] < 0.0f,
                         .flip_y = m.m[1] < 0.0f,
                         .sx = a4,
                         .sy = a1};
  }
  return std::nullopt;
}

DlMatrix DenialMakeOrthoScale(const DenialOrtho2D& o, DlScalar scale) {
  const DlScalar sx = o.flip_x ? -scale : scale;
  const DlScalar sy = o.flip_y ? -scale : scale;
  if (!o.swapped) {
    return DlMatrix::MakeScale({sx, sy, 1});
  }
  return DlMatrix(0.0f, sy, 0.0f, 0.0f, sx, 0.0f, 0.0f, 0.0f, 0.0f, 0.0f, 1.0f,
                  0.0f, 0.0f, 0.0f, 0.0f, 1.0f);
}

}  // namespace
#endif  // IMPELLER_SUPPORTS_RENDERING

#if defined(IMPELLER_SUPPORTS_RENDERING) && defined(SHELL_ENABLE_VULKAN)
namespace {

void* DenialDirectTextureRetain(void* user_data) {
  auto* src = static_cast<std::shared_ptr<impeller::Texture>*>(user_data);
  if (!src || !*src) {
    return nullptr;
  }
  return new std::shared_ptr<impeller::Texture>(*src);
}

void DenialDirectTextureRelease(void* token) {
  delete static_cast<std::shared_ptr<impeller::Texture>*>(token);
}

class DenialDirectEdgeCollector final
    : public impeller::PathTessellator::VertexWriter {
 public:
  DenialDirectEdgeCollector(std::vector<std::array<float, 4>>& out,
                            const DlMatrix& transform)
      : out_(out), transform_(transform) {}

  void Write(impeller::Point pt) override {
    contour_.push_back(transform_ * pt);
  }

  void EndContour() override {
    if (contour_.size() >= 3) {
      for (size_t i = 0; i < contour_.size(); ++i) {
        const impeller::Point a = contour_[i];
        const impeller::Point b = contour_[(i + 1) % contour_.size()];
        if (a.y != b.y) {
          out_.push_back({a.x, a.y, b.x, b.y});
        }
      }
    }
    contour_.clear();
  }

 private:
  std::vector<std::array<float, 4>>& out_;
  DlMatrix transform_;
  std::vector<impeller::Point> contour_;
};

float DenialAttractToOne(float x) {
  constexpr float kEps = 0.005f;
  if (std::abs(x - 1.0f) < kEps) {
    return 1.0f;
  }
  if (std::abs(x + 1.0f) < kEps) {
    return -1.0f;
  }
  return x;
}

// Walks a DisplayList and captures all 17 Denial UI ops into a
// DenialDirectSlice for zero-offscreen Stagecraft rendering. Fails fast with a
// short reason string on any unsupported op, attribute, or overlapping
// translucent saveLayer so the caller falls back cleanly to Impeller.
class DenialDirectSliceCapture final : public DenialRejectDrawsReceiver,
                                       private IgnoreAttributeDispatchHelper {
 public:
  using DirectSlice = EmbedderExternalViewEmbedder::DenialDirectSlice;

  DenialDirectSliceCapture(impeller::ContentContext& content_context,
                           const std::shared_ptr<impeller::Context>& context,
                           const DlRect& frame_bounds)
      : content_context_(content_context),
        context_(context),
        frame_bounds_(frame_bounds) {}

  bool failed() const { return failed_; }
  const char* fail_reason() const { return fail_reason_; }

  bool Finalize(DirectSlice& out, bool* atlas_touched) {
    if (failed_) {
      return false;
    }
    if (!ResolveTexts(atlas_touched)) {
      return false;
    }
    out = std::move(out_);
    return true;
  }

  // Paint attribute setters --------------------------------------------------
  void setAntiAlias(bool aa) override { paint_.aa = aa; }
  void setDrawStyle(DlDrawStyle style) override { paint_.style = style; }
  void setColor(DlColor color) override { paint_.color = color; }
  void setStrokeWidth(DlScalar width) override { paint_.stroke_width = width; }
  void setStrokeCap(DlStrokeCap cap) override { paint_.stroke_cap = cap; }
  void setColorSource(const DlColorSource* source) override {
    paint_.linear_grad = nullptr;
    paint_.other_color_source = false;
    if (source == nullptr) {
      return;
    }
    if (const DlLinearGradientColorSource* lg = source->asLinearGradient()) {
      paint_.linear_grad = lg;
    } else {
      paint_.other_color_source = true;
    }
  }
  void setColorFilter(const DlColorFilter* filter) override {
    paint_.has_color_filter = (filter != nullptr);
  }
  void setInvertColors(bool invert) override { paint_.invert_colors = invert; }
  void setBlendMode(DlBlendMode mode) override { paint_.blend = mode; }
  void setMaskFilter(const DlMaskFilter* filter) override {
    paint_.has_blur_mask = false;
    paint_.unsupported_mask_filter = false;
    if (filter == nullptr) {
      return;
    }
    if (const DlBlurMaskFilter* blur = filter->asBlur()) {
      if (blur->style() == DlBlurStyle::kNormal &&
          std::isfinite(blur->sigma()) && blur->sigma() > 0.0f) {
        paint_.has_blur_mask = true;
        paint_.blur_sigma = blur->sigma();
        paint_.blur_respect_ctm = blur->respectCTM();
        return;
      }
    }
    paint_.unsupported_mask_filter = true;
  }
  void setImageFilter(const DlImageFilter* filter) override {
    paint_.has_image_filter = (filter != nullptr);
  }

  // Save / SaveLayer / Restore -----------------------------------------------
  void save() override {
    if (failed_) {
      return;
    }
    state_stack_.push_back(state_);
    state_.pushed_layer_group = false;
  }

  void saveLayer(const DlRect& bounds,
                 const SaveLayerOptions options,
                 const DlImageFilter* backdrop,
                 std::optional<int64_t> backdrop_id) override {
    if (failed_) {
      return;
    }
    if (state_.clipped_out) {
      state_stack_.push_back(state_);
      state_.pushed_layer_group = false;
      return;
    }
    if (backdrop != nullptr || options.contains_backdrop_filter()) {
      Fail("saveLayer-backdrop");
      return;
    }
    state_stack_.push_back(state_);
    state_.pushed_layer_group = false;
    float layer_alpha = 1.0f;
    if (options.renders_with_attributes()) {
      if (BasePaintError() != nullptr || paint_.has_blur_mask ||
          paint_.linear_grad != nullptr) {
        Fail("saveLayer-attr");
        return;
      }
      layer_alpha = paint_.color.getAlphaF();
    }
    if (options.bounds_from_caller()) {
      clipRect(bounds, DlClipOp::kIntersect, false);
    }
    if (layer_alpha <= 0.0f) {
      state_.clipped_out = true;
      return;
    }
    PushOpacityGroup(layer_alpha);
  }

  void restore() override {
    if (failed_) {
      return;
    }
    if (state_.pushed_layer_group && !layer_groups_.empty()) {
      LayerGroup finished = std::move(layer_groups_.back());
      layer_groups_.pop_back();
      if (finished.has_union && !layer_groups_.empty()) {
        if (!RecordGroupRect(finished.union_rect)) {
          return;
        }
      }
    }
    if (!state_stack_.empty()) {
      state_ = std::move(state_stack_.back());
      state_stack_.pop_back();
    }
  }

  // Clips --------------------------------------------------------------------
  void clipRect(const DlRect& rect, DlClipOp clip_op, bool is_aa) override {
    PushClip(/*kind=*/0, rect, clip_op, "clipRect-xform");
  }

  void clipOval(const DlRect& bounds, DlClipOp clip_op, bool is_aa) override {
    PushClip(/*kind=*/2, bounds, clip_op, "clipOval-xform");
  }

  void clipRoundRect(const DlRoundRect& rrect,
                     DlClipOp clip_op,
                     bool is_aa) override {
    PushClip(/*kind=*/1, rrect.GetBounds(), clip_op, "clipRRect-xform",
             &rrect.GetRadii());
  }

  void clipRoundSuperellipse(const DlRoundSuperellipse& rse,
                             DlClipOp clip_op,
                             bool is_aa) override {
    if (!PrepareClip(clip_op, "clipRSE-xform")) {
      return;
    }
    if (rse.IsRect()) {
      clipRect(rse.GetBounds(), clip_op, is_aa);
      return;
    }
    const impeller::RoundSuperellipsePathSource source(rse);
    EmitPathClip(source, rse.GetBounds());
  }

  void clipPath(const DlPath& path, DlClipOp clip_op, bool is_aa) override {
    if (!PrepareClip(clip_op, "clipPath-xform")) {
      return;
    }
    DlRect rect;
    if (path.IsRect(&rect)) {
      clipRect(rect, clip_op, is_aa);
      return;
    }
    EmitPathClip(path, path.GetBounds());
  }

  // Draws --------------------------------------------------------------------
  void drawRect(const DlRect& rect) override {
    if (!BeginDraw("drawRect-xform")) {
      return;
    }
    if (paint_.style == DlDrawStyle::kStroke || paint_.has_blur_mask ||
        paint_.linear_grad != nullptr) {
      drawRoundRect(DlRoundRect::MakeRect(rect));
      return;
    }
    const DlRect mapped = MapRect(rect);
    if (mapped.IsEmpty()) {
      return;
    }
    DenialFlutterDirectShape s = {};
    EmitShape(s, /*kind=*/0, mapped, mapped, paint_.aa);
  }

  void drawRoundRect(const DlRoundRect& rrect) override {
    if (!BeginDraw("drawRRect-xform")) {
      return;
    }
    const DlRect mapped = MapRect(rrect.GetBounds());
    if (mapped.IsEmpty()) {
      return;
    }
    float radii[8];
    WriteRadii(radii, rrect.GetRadii());

    if (paint_.has_blur_mask) {
      if (paint_.style != DlDrawStyle::kFill || paint_.linear_grad != nullptr) {
        Fail("rrect-blur-attr");
        return;
      }
      const float sigma = SceneBlurSigma();
      if (sigma <= 0.0f || sigma > 128.0f) {
        Fail("rrect-blur-sigma");
        return;
      }
      // Require all four corners to share the same X radius and the same Y
      // radius (within 0.5 px) so genuinely asymmetric corners (e.g. rounded
      // top / sharp bottom) still fall back. When a uniform rounded rect is
      // stretched anisotropically (scaleX != scaleY during window open/close
      // animations), allow |rx - ry| bounded by the Gaussian blur sigma, since
      // the blur kernel softens small corner eccentricity below visibility.
      const auto [min_x, max_x] =
          std::minmax({radii[0], radii[2], radii[4], radii[6]});
      const auto [min_y, max_y] =
          std::minmax({radii[1], radii[3], radii[5], radii[7]});
      if (max_x - min_x > 0.5f || max_y - min_y > 0.5f) {
        Fail("rrect-blur-nonuniform");
        return;
      }
      const float rx =
          std::min(0.5f * (min_x + max_x), 0.5f * mapped.GetWidth());
      const float ry =
          std::min(0.5f * (min_y + max_y), 0.5f * mapped.GetHeight());
      const DlRoundingRadii& local_radii = rrect.GetRadii();
      const bool local_uniform_circular =
          local_radii.AreAllCornersSame() &&
          std::abs(local_radii.top_left.width - local_radii.top_left.height) <=
              0.5f;
      const float aniso_limit =
          std::max(0.5f, (local_uniform_circular ? 1.5f : 0.5f) * sigma);
      if (std::abs(rx - ry) > aniso_limit) {
        Fail("rrect-blur-nonuniform");
        return;
      }
      const float pad_scalar = std::min(3.5f, (1.0f / 47.6f) * sigma + 2.5f);
      const float pad = std::ceil(sigma * pad_scalar) + 1.0f;
      DenialFlutterDirectShape s = {};
      std::fill(std::begin(s.radii), std::end(s.radii), 0.5f * (rx + ry));
      s.blur_sigma = sigma;
      EmitShape(s, /*kind=*/4, mapped, mapped.Expand(pad), /*aa=*/true);
      return;
    }

    if (paint_.style == DlDrawStyle::kStroke && paint_.linear_grad != nullptr) {
      Fail("rrect-stroke-grad");
      return;
    }
    float stroke_w = 0.0f;
    if (!ResolveStrokeWidth(stroke_w, "rrect-hairline", "rrect-stroke-aniso",
                            "rrect-style")) {
      return;
    }

    DenialFlutterDirectShape s = {};
    std::memcpy(s.radii, radii, sizeof(radii));
    s.stroke_width = stroke_w;
    if (paint_.linear_grad != nullptr &&
        !EmitLinearGradient(paint_.linear_grad, s)) {
      return;
    }
    const DlRect group_rect =
        stroke_w > 0.0f ? mapped.Expand(0.5f * stroke_w + 1.0f) : mapped;
    EmitShape(s, /*kind=*/1, mapped, group_rect, paint_.aa,
              /*fill_color=*/paint_.linear_grad == nullptr);
  }

  void drawCircle(const DlPoint& center, DlScalar radius) override {
    if (radius <= 0.0f || !BeginDraw("drawCircle-xform")) {
      return;
    }
    const DenialOrtho2D ortho = *DenialClassifyOrtho2D(state_.matrix);
    if (std::abs(ortho.sx - ortho.sy) > 1e-3f) {
      drawOval(DlRect::MakeLTRB(center.x - radius, center.y - radius,
                                center.x + radius, center.y + radius));
      return;
    }
    const DlPoint c = state_.matrix * center;
    const float r = radius * ortho.sx;
    EmitStrokedEllipse(/*kind=*/2,
                       DlRect::MakeLTRB(c.x - r, c.y - r, c.x + r, c.y + r),
                       "circle-effect", "circle-hairline",
                       "circle-stroke-aniso", "circle-style");
  }

  void drawOval(const DlRect& bounds) override {
    if (!BeginDraw("drawOval-xform")) {
      return;
    }
    EmitStrokedEllipse(/*kind=*/3, MapRect(bounds), "oval-effect",
                       "oval-hairline", "oval-stroke-aniso", "oval-style");
  }

  void drawArc(const DlRect& oval_bounds,
               DlScalar start_degrees,
               DlScalar sweep_degrees,
               bool use_center) override {
    if (!BeginDraw("drawArc-xform")) {
      return;
    }
    if (paint_.has_blur_mask || paint_.linear_grad != nullptr) {
      Fail("drawArc-effect");
      return;
    }
    if (oval_bounds.IsEmpty() || !std::isfinite(start_degrees) ||
        !std::isfinite(sweep_degrees) || std::abs(sweep_degrees) <= 1e-4f) {
      return;
    }
    if (std::abs(sweep_degrees) >= 360.0f &&
        (paint_.style == DlDrawStyle::kFill || !use_center)) {
      EmitStrokedEllipse(/*kind=*/3, MapRect(oval_bounds), "drawArc-effect",
                         "drawArc-hairline", "drawArc-aniso", "drawArc-style");
      return;
    }
    const float cx = 0.5f * (oval_bounds.GetLeft() + oval_bounds.GetRight());
    const float cy = 0.5f * (oval_bounds.GetTop() + oval_bounds.GetBottom());
    const float rx = 0.5f * oval_bounds.GetWidth();
    const float ry = 0.5f * oval_bounds.GetHeight();
    constexpr float kDegToRad = 3.14159265358979323846f / 180.0f;
    const float a0 = start_degrees * kDegToRad;
    const float sweep_rad = sweep_degrees * kDegToRad;
    const float a1 = a0 + sweep_rad;

    std::vector<DlPoint> poly;
    if (paint_.style == DlDrawStyle::kStroke) {
      if (use_center) {
        Fail("drawArc-wedge-stroke");
        return;
      }
      float stroke_w = 0.0f;
      if (!ResolveStrokeWidth(stroke_w, "drawArc-hairline", "drawArc-aniso",
                              "drawArc-style")) {
        return;
      }
      const DenialOrtho2D ortho = *DenialClassifyOrtho2D(state_.matrix);
      const float half_w = 0.5f * paint_.stroke_width;
      const float outer_rx = rx + half_w;
      const float outer_ry = ry + half_w;
      const float inner_rx = std::max(0.0f, rx - half_w);
      const float inner_ry = std::max(0.0f, ry - half_w);
      const float max_px_r = std::max(outer_rx, outer_ry) * ortho.sx;
      const int steps = std::clamp(
          static_cast<int>(std::ceil(std::abs(sweep_rad) * max_px_r / 2.0f)), 6,
          64);

      auto ellipse_pt = [&](float rad_x, float rad_y, float a) -> DlPoint {
        return DlPoint(cx + rad_x * std::cos(a), cy + rad_y * std::sin(a));
      };
      auto push_cap = [&](float a, float dir) {
        // Tangent along travel direction `dir` (+1 at end, -1 at start).
        const float tx = -rx * std::sin(a) * dir;
        const float ty = ry * std::cos(a) * dir;
        const float tlen = std::hypot(tx, ty);
        if (tlen <= 1e-6f) {
          return;
        }
        const float ux = tx / tlen;
        const float uy = ty / tlen;
        if (paint_.stroke_cap == DlStrokeCap::kSquare) {
          const DlPoint p_out = ellipse_pt(outer_rx, outer_ry, a);
          const DlPoint p_in = ellipse_pt(inner_rx, inner_ry, a);
          if (dir > 0.0f) {
            poly.push_back(
                DlPoint(p_out.x + ux * half_w, p_out.y + uy * half_w));
            poly.push_back(DlPoint(p_in.x + ux * half_w, p_in.y + uy * half_w));
          } else {
            poly.push_back(DlPoint(p_in.x + ux * half_w, p_in.y + uy * half_w));
            poly.push_back(
                DlPoint(p_out.x + ux * half_w, p_out.y + uy * half_w));
          }
        } else if (paint_.stroke_cap == DlStrokeCap::kRound) {
          const DlPoint mid = ellipse_pt(rx, ry, a);
          const DlPoint p_out = ellipse_pt(outer_rx, outer_ry, a);
          const float nx = p_out.x - mid.x;
          const float ny = p_out.y - mid.y;
          const float nlen = std::hypot(nx, ny);
          if (nlen <= 1e-6f) {
            return;
          }
          const float onx = nx / nlen;
          const float ony = ny / nlen;
          constexpr int kCapSegs = 6;
          for (int k = 1; k < kCapSegs; ++k) {
            const float phi =
                3.14159265358979323846f * static_cast<float>(k) / kCapSegs;
            const float c = std::cos(phi);
            const float s = std::sin(phi);
            // At end (dir > 0): sweep from +normal through +tangent to -normal.
            // At start (dir < 0): sweep from -normal through +tangent to
            // +normal.
            const float n_coeff = (dir > 0.0f) ? c : -c;
            poly.push_back(DlPoint(mid.x + half_w * (n_coeff * onx + s * ux),
                                   mid.y + half_w * (n_coeff * ony + s * uy)));
          }
        }
      };

      const float dir_sign = sweep_rad >= 0.0f ? 1.0f : -1.0f;
      poly.reserve(static_cast<size_t>(2 * (steps + 1) + 16));
      for (int i = 0; i <= steps; ++i) {
        const float a = a0 + sweep_rad * (static_cast<float>(i) / steps);
        poly.push_back(ellipse_pt(outer_rx, outer_ry, a));
      }
      push_cap(a1, dir_sign);
      if (inner_rx > 0.0f || inner_ry > 0.0f) {
        for (int i = steps; i >= 0; --i) {
          const float a = a0 + sweep_rad * (static_cast<float>(i) / steps);
          poly.push_back(ellipse_pt(inner_rx, inner_ry, a));
        }
      } else {
        poly.push_back(DlPoint(cx, cy));
      }
      push_cap(a0, -dir_sign);
    } else if (paint_.style == DlDrawStyle::kFill) {
      const float max_scale = state_.matrix.GetMaxBasisLengthXY();
      const float max_px_r = std::max(rx, ry) * max_scale;
      const int steps = std::clamp(
          static_cast<int>(std::ceil(std::abs(sweep_rad) * max_px_r / 2.0f)), 6,
          64);
      poly.reserve(static_cast<size_t>(steps + 2));
      if (use_center) {
        poly.push_back(DlPoint(cx, cy));
      }
      for (int i = 0; i <= steps; ++i) {
        const float a = a0 + sweep_rad * (static_cast<float>(i) / steps);
        poly.push_back(DlPoint(cx + rx * std::cos(a), cy + ry * std::sin(a)));
      }
    } else {
      Fail("drawArc-style");
      return;
    }

    if (poly.size() < 3) {
      return;
    }
    const uint32_t edge_first = static_cast<uint32_t>(out_.edges.size());
    float min_x = std::numeric_limits<float>::infinity();
    float min_y = std::numeric_limits<float>::infinity();
    float max_x = -std::numeric_limits<float>::infinity();
    float max_y = -std::numeric_limits<float>::infinity();
    auto map_pt = [&](const DlPoint& p) -> DlPoint {
      const DlPoint m = state_.matrix * p;
      min_x = std::min(min_x, m.x);
      min_y = std::min(min_y, m.y);
      max_x = std::max(max_x, m.x);
      max_y = std::max(max_y, m.y);
      return m;
    };
    DlPoint first_m = map_pt(poly[0]);
    DlPoint prev_m = first_m;
    for (size_t i = 1; i < poly.size(); ++i) {
      const DlPoint cur_m = map_pt(poly[i]);
      if (std::abs(cur_m.x - prev_m.x) > 1e-4f ||
          std::abs(cur_m.y - prev_m.y) > 1e-4f) {
        out_.edges.push_back({prev_m.x, prev_m.y, cur_m.x, cur_m.y});
        prev_m = cur_m;
      }
    }
    if (std::abs(first_m.x - prev_m.x) > 1e-4f ||
        std::abs(first_m.y - prev_m.y) > 1e-4f) {
      out_.edges.push_back({prev_m.x, prev_m.y, first_m.x, first_m.y});
    }
    const uint32_t edge_count =
        static_cast<uint32_t>(out_.edges.size()) - edge_first;
    if (edge_count < 3) {
      out_.edges.resize(edge_first);
      return;
    }
    if (edge_count > 512) {
      out_.edges.resize(edge_first);
      Fail("drawArc-edges");
      return;
    }
    const DlRect mapped =
        DlRect::MakeLTRB(min_x, min_y, max_x, max_y).Expand(1.0f);
    if (mapped.IsEmpty()) {
      out_.edges.resize(edge_first);
      return;
    }
    DenialFlutterDirectShape s = {};
    s.even_odd = 0u;
    s.edge_first = edge_first;
    s.edge_count = edge_count;
    EmitShape(s, /*kind=*/5, mapped, mapped, paint_.aa);
  }

  void drawPath(const DlPath& path) override {
    if (!BeginDraw("drawPath-xform")) {
      return;
    }
    if (paint_.style != DlDrawStyle::kFill || paint_.has_blur_mask ||
        paint_.linear_grad != nullptr) {
      Fail("drawPath-attr");
      return;
    }
    DlRect rect;
    if (path.IsRect(&rect)) {
      drawRect(rect);
      return;
    }
    const DlRect mapped = MapRect(path.GetBounds());
    if (mapped.IsEmpty()) {
      return;
    }
    const auto [edge_first, edge_count] = TessellateEdges(path);
    if (edge_count == 0) {
      return;
    }
    if (edge_count > 512) {
      Fail("drawPath-edges");
      return;
    }
    DenialFlutterDirectShape s = {};
    s.even_odd = path.GetFillType() == DlPathFillType::kOdd ? 1u : 0u;
    s.edge_first = edge_first;
    s.edge_count = edge_count;
    EmitShape(s, /*kind=*/5, mapped, mapped, paint_.aa);
  }

  void drawImage(const sk_sp<DlImage> image,
                 const DlPoint& point,
                 DlImageSampling sampling,
                 bool render_with_attributes) override {
    if (!image) {
      return;
    }
    const DlRect src = DlRect::MakeWH(image->width(), image->height());
    const DlRect dst =
        DlRect::MakeXYWH(point.x, point.y, image->width(), image->height());
    drawImageRect(image, src, dst, sampling, render_with_attributes,
                  DlSrcRectConstraint::kStrict);
  }

  void drawImageRect(const sk_sp<DlImage> image,
                     const DlRect& src,
                     const DlRect& dst,
                     DlImageSampling sampling,
                     bool render_with_attributes,
                     DlSrcRectConstraint constraint) override {
    if (!image || !BeginDraw("drawImage-xform", /*check_paint=*/false)) {
      return;
    }
    if (sampling == DlImageSampling::kCubic) {
      Fail("drawImage-cubic");
      return;
    }
    float alpha = state_.opacity;
    if (render_with_attributes) {
      if (paint_.blend != DlBlendMode::kSrcOver || paint_.has_color_filter ||
          paint_.has_image_filter || paint_.has_blur_mask ||
          paint_.unsupported_mask_filter || paint_.invert_colors) {
        Fail("drawImage-attr");
        return;
      }
      alpha *= paint_.color.getAlphaF();
    }
    const DlRect mapped = MapRect(dst);
    if (mapped.IsEmpty() || src.IsEmpty()) {
      return;
    }
    const auto* imp_img = image->asImpellerImage();
    if (!imp_img) {
      Fail("drawImage-non-impeller");
      return;
    }
    std::shared_ptr<impeller::Texture> tex =
        imp_img->GetImpellerTexture(content_context_);
    const std::optional<uint32_t> image_idx =
        BorrowTexture(tex, /*allow_r8=*/false);
    if (!image_idx.has_value()) {
      Fail("drawImage-tex");
      return;
    }
    if (!RecordGroupRect(mapped)) {
      return;
    }
    const DenialOrtho2D ortho = *DenialClassifyOrtho2D(state_.matrix);
    const DlPoint v0 = state_.matrix * dst.GetLeftTop();
    const DlPoint v1 = state_.matrix * dst.GetRightBottom();
    const auto [clip_first, clip_count] = EmitClips(mapped);
    DenialFlutterDirectTexQuad q = {};
    q.mode = ortho.swapped ? 4u : 0u;
    q.image_idx = *image_idx;
    q.nearest = (sampling == DlImageSampling::kNearestNeighbor) ? 1u : 0u;
    q.strict = (constraint == DlSrcRectConstraint::kStrict) ? 1u : 0u;
    q.clip_first = clip_first;
    q.clip_count = clip_count;
    // Unused by mode 0 glyphs; carries source opacity guarantee for Stagecraft.
    q.use_alpha_channel = image->isOpaque() ? 1u : 0u;
    WriteRect(q.dst, mapped);
    WriteOrientedSrc(q.src, src, v0, v1, ortho.swapped);
    q.rgba[0] = 1.0f;
    q.rgba[1] = 1.0f;
    q.rgba[2] = 1.0f;
    q.rgba[3] = alpha;
    PushTexQuad(q);
  }

  void drawText(const std::shared_ptr<DlText>& text,
                DlScalar x,
                DlScalar y) override {
    if (!text || !BeginDraw("drawText-xform")) {
      return;
    }
    if (paint_.style != DlDrawStyle::kFill || paint_.linear_grad != nullptr) {
      Fail("drawText-attr");
      return;
    }
    float blur_sigma = 0.0f;
    if (paint_.has_blur_mask) {
      blur_sigma = SceneBlurSigma();
      if (blur_sigma <= 0.0f || blur_sigma > 10.0f) {
        Fail("drawText-blur-sigma");
        return;
      }
    }
    std::shared_ptr<impeller::TextFrame> frame = text->GetTextFrame();
    if (!frame || frame->GetRuns().empty()) {
      return;
    }
    const float max_scale = state_.matrix.GetMaxBasisLengthXY();
    // Allow giant display text (such as mobile lock-screen clocks at 2x-3x DPR,
    // ~260-380px) into Impeller's 4096-wide R8 glyph atlas so it draws as a
    // handful of cheap TexQuads instead of falling back to an offscreen slice
    // or expensive high-edge-count path ray casting.
    for (const impeller::TextRun& run : frame->GetRuns()) {
      if (run.GetFont().GetMetrics().point_size * max_scale > 512.0f) {
        Fail("drawText-huge");
        return;
      }
    }
    DlRect mapped = MapRect(frame->GetBounds().Shift(x, y));
    if (blur_sigma > 0.0f) {
      mapped = mapped.Expand(std::ceil(blur_sigma * 3.0f) + 1.0f);
    }
    if (!RecordGroupRect(mapped)) {
      return;
    }
    // Glyphs land on whole pixels, up to one outside the frame's bounds.
    const auto [clip_first, clip_count] = EmitClips(mapped.Expand(1.0f));
    const size_t step_idx = out_.steps.size();
    // Use sentinel is_tex=2 so PushTexQuad never merges a following
    // drawImageRect into this placeholder before ResolveTexts populates it.
    out_.steps.push_back({2u, 0u, 0u, 0u, 0u});

    PendingText pt;
    pt.frame = std::move(frame);
    pt.x = x;
    pt.y = y;
    pt.matrix = state_.matrix;
    FillColor(pt.rgba, paint_.color);
    pt.rgba[3] *= state_.opacity;
    pt.blur_sigma = blur_sigma;
    pt.clip_first = clip_first;
    pt.clip_count = clip_count;
    pt.step_idx = step_idx;
    pending_texts_.push_back(std::move(pt));
  }

  void drawDisplayList(const sk_sp<DisplayList> display_list,
                       DlScalar opacity) override {
    if (failed_ || state_.clipped_out || !display_list || opacity <= 0.0f) {
      return;
    }
    if (nested_depth_ >= 16) {
      Fail("dl-depth");
      return;
    }
    state_stack_.push_back(state_);
    state_.pushed_layer_group = false;
    const PaintState saved_paint = paint_;
    paint_ = PaintState{};
    PushOpacityGroup(opacity);
    ++nested_depth_;
    display_list->Dispatch(*this);
    --nested_depth_;
    paint_ = saved_paint;
    restore();
  }

 private:
  void OnUnsupportedDraw(const char* op) override {
    if (failed_ || state_.clipped_out) {
      return;
    }
    Fail(op);
  }
  DlMatrix& CurrentMatrix() override { return state_.matrix; }

  struct PaintState {
    bool aa = false;
    DlDrawStyle style = DlDrawStyle::kFill;
    DlColor color = DlColor::kBlack();
    DlScalar stroke_width = 0.0f;
    DlStrokeCap stroke_cap = DlStrokeCap::kButt;
    DlBlendMode blend = DlBlendMode::kSrcOver;
    const DlLinearGradientColorSource* linear_grad = nullptr;
    bool other_color_source = false;
    bool has_color_filter = false;
    bool has_image_filter = false;
    bool invert_colors = false;
    bool has_blur_mask = false;
    float blur_sigma = 0.0f;
    bool blur_respect_ctm = true;
    bool unsupported_mask_filter = false;
  };

  struct SaveState {
    DlMatrix matrix;
    bool clipped_out = false;
    float opacity = 1.0f;
    bool pushed_layer_group = false;
    std::vector<DenialFlutterDirectClip> clips;
  };

  struct LayerGroup {
    std::vector<DlRect> rects;
    DlRect union_rect;
    bool has_union = false;
  };

  struct PendingText {
    std::shared_ptr<impeller::TextFrame> frame;
    float x = 0.0f;
    float y = 0.0f;
    DlMatrix matrix;
    float rgba[4] = {1, 1, 1, 1};
    impeller::GlyphProperties props;
    float blur_sigma = 0.0f;
    uint32_t clip_first = 0;
    uint32_t clip_count = 0;
    size_t step_idx = 0;
  };

  static void WriteRect(float out[4], const DlRect& r) {
    out[0] = r.GetLeft();
    out[1] = r.GetTop();
    out[2] = r.GetRight();
    out[3] = r.GetBottom();
  }

  static void WriteOrientedSrc(float out[4],
                               const DlRect& src,
                               const DlPoint& v0,
                               const DlPoint& v1,
                               bool swap_uv) {
    if (!swap_uv) {
      out[0] = (v0.x <= v1.x) ? src.GetLeft() : src.GetRight();
      out[2] = (v0.x <= v1.x) ? src.GetRight() : src.GetLeft();
      out[1] = (v0.y <= v1.y) ? src.GetTop() : src.GetBottom();
      out[3] = (v0.y <= v1.y) ? src.GetBottom() : src.GetTop();
    } else {
      out[0] = (v0.y <= v1.y) ? src.GetLeft() : src.GetRight();
      out[2] = (v0.y <= v1.y) ? src.GetRight() : src.GetLeft();
      out[1] = (v0.x <= v1.x) ? src.GetTop() : src.GetBottom();
      out[3] = (v0.x <= v1.x) ? src.GetBottom() : src.GetTop();
    }
  }

  void WriteRadii(float out[8], const DlRoundingRadii& r) const {
    const DenialOrtho2D ortho = *DenialClassifyOrtho2D(state_.matrix);
    const auto local_corner = [&](bool local_right, bool local_bottom) {
      if (!local_bottom) {
        return local_right ? r.top_right : r.top_left;
      }
      return local_right ? r.bottom_right : r.bottom_left;
    };
    constexpr std::pair<bool, bool> kSceneCorners[4] = {
        {false, false},  // TL
        {true, false},   // TR
        {true, true},    // BR
        {false, true},   // BL
    };
    for (int i = 0; i < 4; ++i) {
      const auto [scene_right, scene_bottom] = kSceneCorners[i];
      if (!ortho.swapped) {
        const auto c = local_corner(scene_right ^ ortho.flip_x,
                                    scene_bottom ^ ortho.flip_y);
        out[i * 2] = c.width * ortho.sx;
        out[i * 2 + 1] = c.height * ortho.sy;
      } else {
        const auto c = local_corner(scene_bottom ^ ortho.flip_y,
                                    scene_right ^ ortho.flip_x);
        out[i * 2] = c.height * ortho.sx;
        out[i * 2 + 1] = c.width * ortho.sy;
      }
    }
  }

  void Fail(const char* reason) {
    if (!failed_) {
      failed_ = true;
      fail_reason_ = reason;
    }
  }

  void PushOpacityGroup(float alpha) {
    if (alpha < 1.0f) {
      state_.opacity *= alpha;
      state_.pushed_layer_group = true;
      layer_groups_.emplace_back();
    }
  }

  bool HasZeroAxisScale() const {
    const DlMatrix& m = state_.matrix;
    if (m.m[2] != 0.0f || m.m[3] != 0.0f || m.m[6] != 0.0f || m.m[7] != 0.0f ||
        m.m[8] != 0.0f || m.m[9] != 0.0f || !std::isfinite(m.m[10]) ||
        m.m[11] != 0.0f || m.m[15] != 1.0f || !std::isfinite(m.m[0]) ||
        !std::isfinite(m.m[1]) || !std::isfinite(m.m[4]) ||
        !std::isfinite(m.m[5]) || !std::isfinite(m.m[12]) ||
        !std::isfinite(m.m[13])) {
      return false;
    }
    if (m.m[1] == 0.0f && m.m[4] == 0.0f) {
      return m.m[0] >= 0.0f && m.m[5] >= 0.0f &&
             (m.m[0] == 0.0f || m.m[5] == 0.0f);
    }
    return m.m[0] == 0.0f && m.m[5] == 0.0f &&
           (m.m[1] == 0.0f || m.m[4] == 0.0f);
  }

  bool CheckAxisScale(const char* reason) {
    if (!DenialClassifyOrtho2D(state_.matrix).has_value()) {
      Fail(reason);
      return false;
    }
    return true;
  }

  bool BeginDraw(const char* xform_reason, bool check_paint = true) {
    if (failed_ || state_.clipped_out) {
      return false;
    }
    if (HasZeroAxisScale()) {
      // A zero-scale axis-aligned transform collapses filled shapes, images,
      // and text to zero area (including Gaussian blurs of zero-area shapes).
      // Keep strokes conservative so edge cases still fall back if needed.
      if (check_paint && paint_.style != DlDrawStyle::kFill) {
        Fail(xform_reason);
      }
      return false;
    }
    return CheckAxisScale(xform_reason) && (!check_paint || CheckBasePaint());
  }

  bool PrepareClip(DlClipOp clip_op, const char* xform_reason) {
    if (failed_ || state_.clipped_out) {
      return false;
    }
    if (HasZeroAxisScale()) {
      if (clip_op == DlClipOp::kIntersect) {
        state_.clipped_out = true;
      }
      // For kDifference, subtracting an empty (zero-area) clip is a no-op.
      return false;
    }
    if (clip_op != DlClipOp::kIntersect) {
      Fail("clip-diff");
      return false;
    }
    return CheckAxisScale(xform_reason);
  }

  void PushClip(uint32_t kind,
                const DlRect& bounds,
                DlClipOp clip_op,
                const char* xform_reason,
                const DlRoundingRadii* radii = nullptr) {
    if (!PrepareClip(clip_op, xform_reason)) {
      return;
    }
    const DlRect mapped = MapRect(bounds);
    if (mapped.IsEmpty()) {
      state_.clipped_out = true;
      return;
    }
    // A rect clip around the whole frame cuts nothing. The slice's own bounds
    // say nothing here: this clip has already cut them. EmitClips leaves out
    // the clips a single draw lies inside.
    if (kind == 0 && mapped.Contains(frame_bounds_)) {
      return;
    }
    DenialFlutterDirectClip c = {};
    c.kind = kind;
    WriteRect(c.rect, mapped);
    if (radii != nullptr) {
      WriteRadii(c.radii, *radii);
    }
    state_.clips.push_back(c);
  }

  std::pair<uint32_t, uint32_t> TessellateEdges(
      const impeller::PathSource& source) {
    const uint32_t first = static_cast<uint32_t>(out_.edges.size());
    DenialDirectEdgeCollector collector(out_.edges, state_.matrix);
    impeller::PathTessellator::PathToFilledVertices(
        source, collector, state_.matrix.GetMaxBasisLengthXY());
    return {first, static_cast<uint32_t>(out_.edges.size()) - first};
  }

  void EmitStrokedEllipse(uint32_t kind,
                          const DlRect& mapped,
                          const char* effect_err,
                          const char* hairline_err,
                          const char* aniso_err,
                          const char* style_err) {
    if (paint_.has_blur_mask || paint_.linear_grad != nullptr) {
      Fail(effect_err);
      return;
    }
    if (mapped.IsEmpty()) {
      return;
    }
    float stroke_w = 0.0f;
    if (!ResolveStrokeWidth(stroke_w, hairline_err, aniso_err, style_err)) {
      return;
    }
    const DlRect group_rect =
        stroke_w > 0.0f ? mapped.Expand(0.5f * stroke_w + 1.0f) : mapped;
    DenialFlutterDirectShape s = {};
    s.stroke_width = stroke_w;
    EmitShape(s, kind, mapped, group_rect, paint_.aa);
  }

  bool ResolveStrokeWidth(float& stroke_w,
                          const char* hairline_reason,
                          const char* aniso_reason,
                          const char* style_reason) {
    stroke_w = 0.0f;
    if (paint_.style == DlDrawStyle::kFill) {
      return true;
    }
    if (paint_.style != DlDrawStyle::kStroke) {
      Fail(style_reason);
      return false;
    }
    if (paint_.stroke_width <= 0.0f) {
      Fail(hairline_reason);
      return false;
    }
    const DenialOrtho2D ortho = *DenialClassifyOrtho2D(state_.matrix);
    if (std::abs(ortho.sx - ortho.sy) > 1e-3f) {
      Fail(aniso_reason);
      return false;
    }
    stroke_w = paint_.stroke_width * ortho.sx;
    return true;
  }

  void EmitShape(DenialFlutterDirectShape& s,
                 uint32_t kind,
                 const DlRect& mapped,
                 const DlRect& group_rect,
                 bool aa,
                 bool fill_color = true) {
    if (!RecordGroupRect(group_rect)) {
      return;
    }
    const auto [clip_first, clip_count] = EmitClips(group_rect);
    s.kind = kind;
    s.aa = aa ? 1u : 0u;
    s.clip_first = clip_first;
    s.clip_count = clip_count;
    WriteRect(s.rect, mapped);
    s.opacity = state_.opacity;
    if (fill_color) {
      FillColor(s.rgba, paint_.color);
    }
    PushShape(s);
  }

  const char* BasePaintError() const {
    if (paint_.blend != DlBlendMode::kSrcOver) {
      return "blend-mode";
    }
    if (paint_.has_color_filter) {
      return "color-filter";
    }
    if (paint_.has_image_filter) {
      return "image-filter";
    }
    if (paint_.unsupported_mask_filter) {
      return "mask-filter";
    }
    if (paint_.other_color_source) {
      return "color-source";
    }
    if (paint_.invert_colors) {
      return "invert-colors";
    }
    return nullptr;
  }

  bool CheckBasePaint() {
    if (const char* err = BasePaintError()) {
      Fail(err);
      return false;
    }
    return true;
  }

  float SceneBlurSigma() const {
    if (!paint_.blur_respect_ctm) {
      return paint_.blur_sigma;
    }
    return paint_.blur_sigma * state_.matrix.GetMaxBasisLengthXY();
  }

  DlRect MapRect(const DlRect& rect) const {
    return rect.TransformAndClipBounds(state_.matrix);
  }

  static void FillColor(float out[4], DlColor c) {
    out[0] = c.getRedF();
    out[1] = c.getGreenF();
    out[2] = c.getBlueF();
    out[3] = c.getAlphaF();
  }

  bool RecordGroupRect(const DlRect& rect) {
    if (layer_groups_.empty() || rect.IsEmpty()) {
      return true;
    }
    LayerGroup& g = layer_groups_.back();
    for (const DlRect& prev : g.rects) {
      if (prev.IntersectsWithRect(rect)) {
        Fail("saveLayer-overlap");
        return false;
      }
    }
    g.rects.push_back(rect);
    g.union_rect = g.has_union ? g.union_rect.Union(rect) : rect;
    g.has_union = true;
    return true;
  }

  // Records the clips that may cut a draw covering `drawn`: all but the rect
  // clips that hold it whole.
  std::pair<uint32_t, uint32_t> EmitClips(const DlRect& drawn) {
    draw_clips_.clear();
    for (const DenialFlutterDirectClip& c : state_.clips) {
      if (c.kind == 0 &&
          DlRect::MakeLTRB(c.rect[0], c.rect[1], c.rect[2], c.rect[3])
              .Contains(drawn)) {
        continue;
      }
      draw_clips_.push_back(c);
    }
    const uint32_t count = static_cast<uint32_t>(draw_clips_.size());
    if (count == 0) {
      return {0u, 0u};
    }
    if (last_clip_count_ == count &&
        std::memcmp(draw_clips_.data(), out_.clips.data() + last_clip_first_,
                    count * sizeof(DenialFlutterDirectClip)) == 0) {
      return {last_clip_first_, last_clip_count_};
    }
    const uint32_t first = static_cast<uint32_t>(out_.clips.size());
    out_.clips.insert(out_.clips.end(), draw_clips_.begin(), draw_clips_.end());
    last_clip_first_ = first;
    last_clip_count_ = count;
    return {first, count};
  }

  void EmitPathClip(const impeller::PathSource& source, const DlRect& bounds) {
    const DlRect mapped = MapRect(bounds);
    if (mapped.IsEmpty()) {
      state_.clipped_out = true;
      return;
    }
    const auto [edge_first, edge_count] = TessellateEdges(source);
    if (edge_count == 0) {
      state_.clipped_out = true;
      return;
    }
    if (edge_count > 256) {
      Fail("clipPath-edges");
      return;
    }
    DenialFlutterDirectClip c = {};
    c.kind = 3;
    c.even_odd = source.GetFillType() == impeller::FillType::kOdd ? 1u : 0u;
    c.edge_first = edge_first;
    c.edge_count = edge_count;
    WriteRect(c.rect, mapped);
    state_.clips.push_back(c);
  }

  bool EmitLinearGradient(const DlLinearGradientColorSource* lg,
                          DenialFlutterDirectShape& s) {
    const int n = lg->stop_count();
    if (n < 2 || n > 32) {
      Fail("grad-stops");
      return false;
    }
    DlPoint p0 = lg->start_point();
    DlPoint p1 = lg->end_point();
    if (const DlMatrix* local = lg->matrix_ptr()) {
      p0 = *local * p0;
      p1 = *local * p1;
    }
    p0 = state_.matrix * p0;
    p1 = state_.matrix * p1;

    const uint32_t g_first = static_cast<uint32_t>(out_.grad_stops.size());
    const DlColor* colors = lg->colors();
    const float* stops = lg->stops();
    for (int i = 0; i < n; ++i) {
      DenialFlutterDirectGradStop gs = {};
      FillColor(gs.rgba, colors[i]);
      gs.stop = stops[i];
      out_.grad_stops.push_back(gs);
    }
    s.tile_mode = static_cast<uint32_t>(lg->tile_mode());
    s.grad_first = g_first;
    s.grad_count = static_cast<uint32_t>(n);
    s.grad_pts[0] = p0.x;
    s.grad_pts[1] = p0.y;
    s.grad_pts[2] = p1.x;
    s.grad_pts[3] = p1.y;
    s.rgba[3] = paint_.color.getAlphaF();
    return true;
  }

  std::optional<uint32_t> BorrowTexture(
      const std::shared_ptr<impeller::Texture>& tex,
      bool allow_r8) {
    if (!tex) {
      return std::nullopt;
    }
    const auto& desc = tex->GetTextureDescriptor();
    if (desc.size.width <= 0 || desc.size.height <= 0 ||
        desc.sample_count != impeller::SampleCount::kCount1) {
      return std::nullopt;
    }
    const bool fmt_ok =
        desc.format == impeller::PixelFormat::kR8G8B8A8UNormInt ||
        desc.format == impeller::PixelFormat::kB8G8R8A8UNormInt ||
        (allow_r8 && (desc.format == impeller::PixelFormat::kR8UNormInt ||
                      desc.format == impeller::PixelFormat::kA8UNormInt));
    if (!fmt_ok) {
      return std::nullopt;
    }
    const auto& tex_vk = impeller::TextureVK::Cast(*tex);
    if (!tex_vk.GetImage() || !tex_vk.GetImageView() ||
        tex_vk.GetLayout() !=
            impeller::vk::ImageLayout::eShaderReadOnlyOptimal) {
      return std::nullopt;
    }
    for (size_t i = 0; i < out_.textures.size(); ++i) {
      if (out_.textures[i].get() == tex.get()) {
        return static_cast<uint32_t>(i);
      }
    }
    const uint32_t idx = static_cast<uint32_t>(out_.textures.size());
    out_.textures.push_back(tex);
    return idx;
  }

  void PushShape(const DenialFlutterDirectShape& s) {
    const uint32_t idx = static_cast<uint32_t>(out_.shapes.size());
    out_.shapes.push_back(s);
    if (!out_.steps.empty() && out_.steps.back().is_tex == 0 &&
        out_.steps.back().first + out_.steps.back().count == idx) {
      out_.steps.back().count += 1;
    } else {
      out_.steps.push_back({0u, 0u, 0u, idx, 1u});
    }
  }

  void PushTexQuad(const DenialFlutterDirectTexQuad& q) {
    const uint32_t idx = static_cast<uint32_t>(out_.tex_quads.size());
    out_.tex_quads.push_back(q);
    if (!out_.steps.empty() && out_.steps.back().is_tex == 1 &&
        out_.steps.back().image_idx == q.image_idx &&
        out_.steps.back().nearest == q.nearest &&
        out_.steps.back().first + out_.steps.back().count == idx) {
      out_.steps.back().count += 1;
    } else {
      out_.steps.push_back({1u, q.image_idx, q.nearest, idx, 1u});
    }
  }

  bool ResolveTexts(bool* atlas_touched) {
    if (pending_texts_.empty()) {
      return true;
    }
    auto lazy_atlas = content_context_.GetLazyGlyphAtlas();
    if (!lazy_atlas) {
      Fail("text-no-atlas");
      return false;
    }
    fml::ScopedCleanupClosure reset_atlas(
        [&]() { lazy_atlas->ResetTextFrames(); });
    bool need_alpha = false;
    bool need_color = false;
    for (PendingText& pt : pending_texts_) {
      const impeller::Color c(pt.rgba[0], pt.rgba[1], pt.rgba[2], pt.rgba[3]);
      if (pt.frame->HasColor()) {
        pt.props.tone_or_color = c.WithAlpha(1.0f);
        need_color = true;
      } else {
        pt.props.tone_or_color = impeller::GlyphProperties::ComputeTone(c);
        need_alpha = true;
      }
      lazy_atlas->AddTextFrame(pt.frame, impeller::Point(pt.x, pt.y), pt.matrix,
                               pt.props);
    }

    auto acquire_atlas = [&](impeller::GlyphAtlas::Type type, bool allow_r8,
                             const char* atlas_err, const char* tex_err,
                             std::shared_ptr<impeller::GlyphAtlas>& atlas,
                             uint32_t& img_idx) -> bool {
      atlas = lazy_atlas->CreateOrGetGlyphAtlas(
          *context_, content_context_.GetTransientsDataBuffer(), type);
      if (atlas_touched) {
        *atlas_touched = true;
      }
      if (!atlas || !atlas->IsValid() || !atlas->GetTexture()) {
        Fail(atlas_err);
        return false;
      }
      const auto borrowed = BorrowTexture(atlas->GetTexture(), allow_r8);
      if (!borrowed.has_value()) {
        Fail(tex_err);
        return false;
      }
      img_idx = *borrowed;
      return true;
    };

    std::shared_ptr<impeller::GlyphAtlas> alpha_atlas;
    std::shared_ptr<impeller::GlyphAtlas> color_atlas;
    uint32_t alpha_img_idx = 0;
    uint32_t color_img_idx = 0;
    uint32_t alpha_use_alpha_ch = 0;
    if (need_alpha) {
      if (!acquire_atlas(impeller::GlyphAtlas::Type::kAlphaBitmap,
                         /*allow_r8=*/true, "text-alpha-atlas",
                         "text-alpha-tex", alpha_atlas, alpha_img_idx)) {
        return false;
      }
      alpha_use_alpha_ch =
          alpha_atlas->GetTexture()->GetTextureDescriptor().format ==
                  impeller::PixelFormat::kA8UNormInt
              ? 1u
              : 0u;
    }
    if (need_color &&
        !acquire_atlas(impeller::GlyphAtlas::Type::kColorBitmap,
                       /*allow_r8=*/false, "text-color-atlas", "text-color-tex",
                       color_atlas, color_img_idx)) {
      return false;
    }

    for (const PendingText& pt : pending_texts_) {
      const bool is_color = pt.frame->HasColor();
      const std::shared_ptr<impeller::GlyphAtlas>& atlas =
          is_color ? color_atlas : alpha_atlas;
      const uint32_t img_idx = is_color ? color_img_idx : alpha_img_idx;
      const impeller::Matrix frame_transform =
          pt.matrix * impeller::Matrix::MakeTranslation({pt.x, pt.y, 0});
      const DenialOrtho2D ortho = *DenialClassifyOrtho2D(pt.matrix);
      const bool upright = !ortho.swapped && !ortho.flip_x && !ortho.flip_y;
      const impeller::Rational rounded_scale =
          impeller::TextFrame::RoundScaledFontSize(
              frame_transform.GetMaxBasisLengthXY());
      const float inv_rounded_scale =
          static_cast<float>(rounded_scale.Invert());
      const impeller::Matrix basis_transform = frame_transform.Basis();
      impeller::Matrix unscaled_basis =
          basis_transform * impeller::Matrix::MakeScale(
                                {inv_rounded_scale, inv_rounded_scale, 1});
      unscaled_basis.m[0] = DenialAttractToOne(unscaled_basis.m[0]);
      unscaled_basis.m[5] = DenialAttractToOne(unscaled_basis.m[5]);
      const impeller::Point screen_offset =
          frame_transform * impeller::Point(0, 0);

      const float sx = frame_transform.GetBasisX().GetLength();
      const float sy = frame_transform.GetBasisY().GetLength();
      const float ratio =
          (sx > sy) ? sx / std::max(sy, 0.001f) : sy / std::max(sx, 0.001f);
      // Match Impeller TextContents: upright text uses nearest when isotropic;
      // rotated text uses linear sampling so unrounded rotated glyphs stay
      // smooth without snapping artifacts.
      const bool nearest =
          upright && (pt.blur_sigma <= 0.0f) && (ratio <= 1.15f);
      const bool gamma_correct =
          !is_color && pt.blur_sigma <= 0.0f &&
          pt.frame->GetEnableGammaCorrection().value_or(true);

      const uint32_t q_first = static_cast<uint32_t>(out_.tex_quads.size());
      for (const impeller::TextRun& run : pt.frame->GetRuns()) {
        const impeller::Font& font = run.GetFont();
        const impeller::ScaledFont scaled_font{.font = font,
                                               .scale = rounded_scale};
        const impeller::FontGlyphAtlas* font_atlas =
            atlas->GetFontGlyphAtlas(scaled_font);
        if (!font_atlas) {
          Fail("text-missing-font");
          return false;
        }
        const auto align = font.GetAxisAlignment();
        const impeller::Point subpixel_adj(
            (align == impeller::AxisAlignment::kX ||
             align == impeller::AxisAlignment::kAll)
                ? 0.125f
                : 0.5f,
            (align == impeller::AxisAlignment::kY ||
             align == impeller::AxisAlignment::kAll)
                ? 0.125f
                : 0.5f);
        for (const impeller::TextRun::GlyphPosition& gp :
             run.GetGlyphPositions()) {
          const impeller::SubpixelPosition subpixel =
              impeller::TextFrame::ComputeSubpixelPosition(gp, align,
                                                           frame_transform);
          const impeller::SubpixelGlyph sg(gp.glyph, subpixel, pt.props);
          const auto maybe_fb = font_atlas->FindGlyphBounds(sg);
          if (!maybe_fb.has_value() || maybe_fb->is_placeholder) {
            continue;
          }
          const impeller::FrameBounds& fb = *maybe_fb;
          DenialFlutterDirectTexQuad q = {};
          q.mode = (pt.blur_sigma > 0.0f ? 3u : (is_color ? 2u : 1u)) |
                   (ortho.swapped ? 4u : 0u);
          q.image_idx = img_idx;
          q.nearest = nearest ? 1u : 0u;
          q.strict = 1u;
          q.clip_first = pt.clip_first;
          q.clip_count = pt.clip_count;
          q.use_alpha_channel = is_color ? 0u : alpha_use_alpha_ch;
          q.gamma_correct = gamma_correct ? 1u : 0u;
          if (upright) {
            const impeller::Point unrounded =
                unscaled_basis * fb.glyph_bounds.GetLeftTop() +
                (basis_transform * gp.position);
            const impeller::Point origin =
                (screen_offset + unrounded + subpixel_adj).Floor();
            const impeller::Point p0 = origin.Round();
            const impeller::Point p1 =
                (origin + unscaled_basis *
                              impeller::Point(fb.glyph_bounds.GetSize().width,
                                              fb.glyph_bounds.GetSize().height))
                    .Round();
            q.dst[0] = p0.x;
            q.dst[1] = p0.y;
            q.dst[2] = p1.x;
            q.dst[3] = p1.y;
            WriteRect(q.src, fb.atlas_bounds);
          } else {
            const impeller::Rect scaled_bounds =
                fb.glyph_bounds.Scale(inv_rounded_scale);
            const impeller::Point v0 =
                frame_transform * (gp.position + scaled_bounds.GetLeftTop());
            const impeller::Point v1 =
                frame_transform *
                (gp.position + scaled_bounds.GetRightBottom());
            q.dst[0] = std::min(v0.x, v1.x);
            q.dst[1] = std::min(v0.y, v1.y);
            q.dst[2] = std::max(v0.x, v1.x);
            q.dst[3] = std::max(v0.y, v1.y);
            WriteOrientedSrc(q.src, fb.atlas_bounds, v0, v1, ortho.swapped);
          }
          std::memcpy(q.rgba, pt.rgba, sizeof(q.rgba));
          q.blur_sigma = pt.blur_sigma;
          out_.tex_quads.push_back(q);
        }
      }
      const uint32_t q_count =
          static_cast<uint32_t>(out_.tex_quads.size()) - q_first;
      out_.steps[pt.step_idx] = {1u, img_idx, nearest ? 1u : 0u, q_first,
                                 q_count};
    }
    return true;
  }

  impeller::ContentContext& content_context_;
  const std::shared_ptr<impeller::Context>& context_;
  DlRect frame_bounds_;
  PaintState paint_;
  SaveState state_;
  std::vector<SaveState> state_stack_;
  std::vector<LayerGroup> layer_groups_;
  // EmitClips' list, kept for its storage.
  std::vector<DenialFlutterDirectClip> draw_clips_;
  uint32_t last_clip_first_ = 0;
  uint32_t last_clip_count_ = 0;
  int nested_depth_ = 0;
  bool failed_ = false;
  const char* fail_reason_ = nullptr;
  DirectSlice out_;
  std::vector<PendingText> pending_texts_;
};

bool DenialTryCaptureDirectSlice(
    impeller::ContentContext& content_context,
    const std::shared_ptr<impeller::Context>& context,
    const sk_sp<DisplayList>& display_list,
    const DlRect& frame_bounds,
    EmbedderExternalViewEmbedder::DenialDirectSlice& out,
    bool* atlas_touched,
    const char** fail_reason) {
  DenialDirectSliceCapture capture(content_context, context, frame_bounds);
  display_list->Dispatch(capture);
  if (!capture.Finalize(out, atlas_touched)) {
    if (fail_reason) {
      *fail_reason = capture.fail_reason() ? capture.fail_reason() : "unknown";
    }
    return false;
  }
  return true;
}

// Shifts a captured direct slice in place when its retained picture group is
// identical and only translated in 2D without touching an outer clip edge,
// avoiding DisplayList re-dispatch, path tessellation, and glyph lookups.
bool DenialTryShiftDirectSlice(
    EmbedderExternalViewEmbedder::DenialSlice& slot,
    const DlIRect& bounds,
    const DlMatrix& surface_transform,
    const EmbedderExternalViewEmbedder::DenialPictureGroup& group,
    const DlRect& frame_bounds) {
  if (!slot.direct.has_value() || slot.transformation != surface_transform ||
      slot.group.opacity != group.opacity ||
      !surface_transform.IsTranslationScaleOnly()) {
    return false;
  }
  for (int k = 0; k < 16; ++k) {
    if (k != 12 && k != 13 &&
        std::abs(slot.group.matrix.m[k] - group.matrix.m[k]) > 1e-5f) {
      return false;
    }
  }
  const float dx =
      (group.matrix.m[12] - slot.group.matrix.m[12]) * surface_transform.m[0];
  const float dy =
      (group.matrix.m[13] - slot.group.matrix.m[13]) * surface_transform.m[5];
  if (group.clip.has_value()) {
    const DlRect clip_t = group.clip->TransformAndClipBounds(surface_transform);
    // The slice's bounds are already cut by the clip: only the group's own
    // tell whether it crosses an edge. One it does not move across cuts it as
    // before.
    const auto clear = [&](const DlRect& drawn) {
      constexpr DlScalar kEps = 1.0f / 64.0f;
      return (dx == 0.0f || (drawn.GetLeft() >= clip_t.GetLeft() - kEps &&
                             drawn.GetRight() <= clip_t.GetRight() + kEps)) &&
             (dy == 0.0f || (drawn.GetTop() >= clip_t.GetTop() - kEps &&
                             drawn.GetBottom() <= clip_t.GetBottom() + kEps));
    };
    if (!clip_t.Contains(frame_bounds) &&
        (!clear(slot.group.bounds.TransformAndClipBounds(slot.group.matrix)) ||
         !clear(group.bounds.TransformAndClipBounds(group.matrix)))) {
      return false;
    }
  }
  if (!DenialRectsClose(DlRect::Make(slot.bounds).Shift(dx, dy),
                        DlRect::Make(bounds), 1.5f)) {
    // When a moving slice crosses a screen edge, slot.bounds and bounds are
    // each clipped to frame_bounds while slot.direct holds unclipped scene
    // geometry. Accept the shift when both clamped bounds match the group's
    // own transformed bounds intersected with clip_t and frame_bounds.
    auto expected_clamped = [&](const DlMatrix& m) -> DlRect {
      DlRect r = slot.group.bounds.TransformAndClipBounds(m);
      if (group.clip.has_value()) {
        const DlRect clip_t =
            group.clip->TransformAndClipBounds(surface_transform);
        r = r.Intersection(clip_t).value_or(DlRect());
      }
      return r.Intersection(frame_bounds).value_or(DlRect());
    };
    const DlRect prev_expected = expected_clamped(slot.group.matrix);
    const DlRect next_expected = expected_clamped(group.matrix);
    if (!DenialRectsClose(prev_expected, DlRect::Make(slot.bounds), 2.5f) ||
        !DenialRectsClose(next_expected, DlRect::Make(bounds), 2.5f)) {
      return false;
    }
  }
  if (dx != 0.0f || dy != 0.0f) {
    const auto shift4 = [dx, dy](float* v) {
      v[0] += dx;
      v[1] += dy;
      v[2] += dx;
      v[3] += dy;
    };
    auto& d = *slot.direct;
    for (auto& s : d.shapes) {
      shift4(s.rect);
      if (s.grad_count > 0) {
        shift4(s.grad_pts);
      }
    }
    for (auto& q : d.tex_quads) {
      shift4(q.dst);
    }
    for (auto& c : d.clips) {
      shift4(c.rect);
    }
    for (auto& e : d.edges) {
      shift4(e.data());
    }
  }
  return true;
}

}  // namespace
#endif  // IMPELLER_SUPPORTS_RENDERING && SHELL_ENABLE_VULKAN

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
  denial_slice_split_.Reset();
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

// Slices of more top-level ops or more retained pictures are not searched for
// a rigidly-moving placed group.
constexpr uint32_t kDenialSoleOpLimit = 64;
constexpr uint32_t kDenialGroupOpLimit = 512;
constexpr size_t kDenialGroupMaxItems = 64;

// Shared DlOpReceiver state, paint attribute tracking, and save/saveLayer/
// restore handling for DenialGroupCapture and DenialSolidCapture.
template <typename StateT>
class DenialLayerCaptureBase : public DenialRejectDrawsReceiver,
                               private IgnoreAttributeDispatchHelper {
 public:
  void setDrawStyle(DlDrawStyle style) override { paint_.style = style; }
  void setColor(DlColor color) override { paint_.color = color; }
  void setBlendMode(DlBlendMode mode) override { paint_.blend = mode; }
  void setColorSource(const DlColorSource* source) override {
    paint_.color_source = source != nullptr;
  }
  void setColorFilter(const DlColorFilter* filter) override {
    paint_.color_filter = filter != nullptr;
  }
  void setMaskFilter(const DlMaskFilter* filter) override {
    paint_.mask_filter = filter != nullptr;
  }
  void setImageFilter(const DlImageFilter* filter) override {
    paint_.image_filter = filter ? filter->shared() : nullptr;
  }
  void setInvertColors(bool invert) override { paint_.invert = invert; }

  void save() override { stack_.push_back(state_); }
  // A save layer that only fades its content multiplies the opacity; any
  // filter, blend or backdrop fails the capture. Bounds the caller gave clip
  // the content.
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
      if (paint_.blend != DlBlendMode::kSrcOver || paint_.color_filter ||
          paint_.image_filter != nullptr || paint_.invert) {
        failed_ = true;
        return;
      }
      state_.opacity *= paint_.color.getAlphaF();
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

 protected:
  struct PaintState {
    DlDrawStyle style = DlDrawStyle::kFill;
    DlColor color = DlColor::kBlack();
    DlBlendMode blend = DlBlendMode::kSrcOver;
    bool color_source = false;
    bool color_filter = false;
    bool mask_filter = false;
    std::shared_ptr<const DlImageFilter> image_filter;
    bool invert = false;
  };

  void OnUnsupportedDraw(const char*) override { failed_ = true; }
  DlMatrix& CurrentMatrix() override { return state_.matrix; }

  StateT state_;
  std::vector<StateT> stack_;
  PaintState paint_;
  bool failed_ = false;
};

struct DenialGroupCaptureState {
  DlMatrix matrix;
  std::optional<DlRect> clip;
  std::vector<EmbedderExternalViewEmbedder::DenialBakedClip> baked;
  DlScalar opacity = 1;
  bool invalid_clip = false;
  std::shared_ptr<const DlImageFilter> image_filter;
  DlMatrix image_filter_matrix;
  std::optional<DlRect> image_filter_bounds;
  uint32_t image_filter_id = 0;
};

// Captures a slice that draws 1..kDenialGroupMaxItems retained pictures (and no
// direct primitive draws) under translation-and-scale matrices. When a later
// build moves or scales the entire group rigidly, the group is rasterized once
// into anchor-picture space and blitted via DenialPlace without re-rasterizing
// any child picture.
class DenialGroupCapture final
    : public DenialLayerCaptureBase<DenialGroupCaptureState> {
 public:
  using BakedClip = EmbedderExternalViewEmbedder::DenialBakedClip;
  using GroupItem = EmbedderExternalViewEmbedder::DenialGroupItem;

  void saveLayer(const DlRect& bounds,
                 const SaveLayerOptions options,
                 const DlImageFilter* backdrop,
                 std::optional<int64_t> backdrop_id) override {
    if (backdrop || options.contains_backdrop_filter()) {
      stack_.push_back(state_);
      failed_ = true;
      return;
    }
    if (options.renders_with_attributes() && paint_.image_filter != nullptr) {
      stack_.push_back(state_);
      if (state_.image_filter != nullptr ||
          paint_.image_filter->asBlur() == nullptr ||
          paint_.blend != DlBlendMode::kSrcOver || paint_.color_filter ||
          paint_.mask_filter || paint_.invert ||
          !DenialClassifyOrtho2D(state_.matrix, /*allow_reflection=*/true)
               .has_value()) {
        failed_ = true;
        return;
      }
      state_.opacity *= paint_.color.getAlphaF();
      state_.image_filter = paint_.image_filter;
      state_.image_filter_matrix = state_.matrix;
      state_.image_filter_bounds = options.bounds_from_caller()
                                       ? std::optional<DlRect>(bounds)
                                       : std::nullopt;
      state_.image_filter_id = ++next_filter_id_;
      return;
    }
    if (state_.image_filter != nullptr) {
      stack_.push_back(state_);
      failed_ = true;
      return;
    }
    DenialLayerCaptureBase::saveLayer(bounds, options, backdrop, backdrop_id);
  }

  void clipRect(const DlRect& rect, DlClipOp clip_op, bool is_aa) override {
    if (state_.image_filter != nullptr ||
        !DenialClassifyOrtho2D(state_.matrix, /*allow_reflection=*/true)
             .has_value()) {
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

  void drawDisplayList(const sk_sp<DisplayList> display_list,
                       DlScalar opacity) override {
    if (failed_ || !display_list || raw_items_.size() >= kDenialGroupMaxItems ||
        state_.invalid_clip || !(state_.opacity * opacity > 0) ||
        !DenialClassifyOrtho2D(state_.matrix, /*allow_reflection=*/true)
             .has_value()) {
      failed_ = true;
      return;
    }
    if (state_.image_filter != nullptr) {
      for (const RawItem& prev : raw_items_) {
        if (prev.image_filter_id == state_.image_filter_id) {
          failed_ = true;
          return;
        }
      }
    }
    raw_items_.push_back({.picture = display_list,
                          .matrix = state_.matrix,
                          .opacity = state_.opacity * opacity,
                          .clip = state_.clip,
                          .baked = state_.baked,
                          .image_filter = state_.image_filter,
                          .image_filter_matrix = state_.image_filter_matrix,
                          .image_filter_bounds = state_.image_filter_bounds,
                          .image_filter_id = state_.image_filter_id});
  }

  bool Finalize(const DlMatrix& surface_transform) {
    if (failed_ || raw_items_.empty()) {
      return false;
    }
    const DlMatrix anchor = raw_items_[0].matrix;
    group.matrix = surface_transform * anchor;
    if (!DenialClassifyOrtho2D(group.matrix, /*allow_reflection=*/true)
             .has_value()) {
      return false;
    }
    const DlMatrix anchor_inv = anchor.Invert();
    bool shared_clip = true;
    const std::optional<DlRect>& first_clip = raw_items_[0].clip;
    for (size_t i = 1; i < raw_items_.size(); ++i) {
      if (raw_items_[i].clip.has_value() != first_clip.has_value() ||
          (first_clip.has_value() &&
           !DenialRectsClose(*first_clip, *raw_items_[i].clip, 1.0f / 64.0f))) {
        shared_clip = false;
        break;
      }
    }
    group.clip = shared_clip ? first_clip : std::nullopt;
    const bool single = raw_items_.size() == 1;
    bool uniform_opacity = single;
    if (!single && raw_items_[0].opacity > 0.0f) {
      uniform_opacity = true;
      for (size_t i = 1; i < raw_items_.size(); ++i) {
        if (std::abs(raw_items_[i].opacity - raw_items_[0].opacity) > 1e-4f) {
          uniform_opacity = false;
          break;
        }
      }
    }
    group.opacity = uniform_opacity ? raw_items_[0].opacity : 1.0f;
    group.items.clear();
    group.items.reserve(raw_items_.size());
    std::optional<DlRect> bounds_acc;
    for (RawItem& raw : raw_items_) {
      GroupItem item;
      item.picture = std::move(raw.picture);
      item.relative_matrix = anchor_inv * raw.matrix;
      item.opacity = uniform_opacity ? 1.0f : raw.opacity;
      item.baked = std::move(raw.baked);
      item.image_filter = std::move(raw.image_filter);
      if (item.image_filter != nullptr) {
        item.image_filter_matrix = anchor_inv * raw.image_filter_matrix;
        item.image_filter_bounds = raw.image_filter_bounds;
      }
      if ((!shared_clip || item.image_filter != nullptr) &&
          raw.clip.has_value()) {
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
      if (item.image_filter != nullptr) {
        if (const DlBlurImageFilter* blur = item.image_filter->asBlur()) {
          const auto fo = DenialClassifyOrtho2D(item.image_filter_matrix,
                                                /*allow_reflection=*/true);
          if (fo.has_value()) {
            const DlScalar sx = fo->swapped ? blur->sigma_y() : blur->sigma_x();
            const DlScalar sy = fo->swapped ? blur->sigma_x() : blur->sigma_y();
            local = local.Expand(std::ceil(sx * 3.0f) * fo->sx,
                                 std::ceil(sy * 3.0f) * fo->sy);
          }
        }
      }
      for (const BakedClip& c : item.baked) {
        if (c.op == DlClipOp::kIntersect) {
          local =
              local
                  .Intersection(
                      DenialBakedClipBounds(c).TransformAndClipBounds(c.matrix))
                  .value_or(DlRect());
        }
      }
      if (!local.IsEmpty()) {
        bounds_acc = bounds_acc.has_value() ? bounds_acc->Union(local) : local;
      }
      group.items.push_back(std::move(item));
    }
    if (!bounds_acc.has_value() || bounds_acc->IsEmpty()) {
      group.items.clear();
      return false;
    }
    group.bounds = *bounds_acc;
    return true;
  }

  EmbedderExternalViewEmbedder::DenialPictureGroup group;

 private:
  struct RawItem {
    sk_sp<DisplayList> picture;
    DlMatrix matrix;
    DlScalar opacity = 1;
    std::optional<DlRect> clip;
    std::vector<BakedClip> baked;
    std::shared_ptr<const DlImageFilter> image_filter;
    DlMatrix image_filter_matrix;
    std::optional<DlRect> image_filter_bounds;
    uint32_t image_filter_id = 0;
  };

  void Bake(BakedClip baked_clip, DlClipOp clip_op, bool is_aa) {
    if (state_.image_filter != nullptr ||
        !DenialClassifyOrtho2D(state_.matrix, /*allow_reflection=*/true)
             .has_value()) {
      state_.invalid_clip = true;
      return;
    }
    baked_clip.matrix = state_.matrix;
    baked_clip.op = clip_op;
    baked_clip.antialias = is_aa;
    state_.baked.push_back(baked_clip);
  }

  std::vector<RawItem> raw_items_;
  uint32_t next_filter_id_ = 0;
};

struct DenialSolidCaptureState {
  DlMatrix matrix;
  std::optional<DlRect> clip;
  DlScalar opacity = 1;
};

// Captures a slice that draws a single solid-color filled rectangle (directly
// or through one nested DisplayList) under a translation-and-scale transform
// and pixel-aligned intersecting rect clips. Such slices (shade dim scrims,
// PIN scrims) can be composed from a tiny 64x64 opaque RGB tile multiplied by
// opacity instead of allocating and clearing a full-screen render target on
// every alpha tick.
class DenialSolidCapture final
    : public DenialLayerCaptureBase<DenialSolidCaptureState> {
 public:
  void clipRect(const DlRect& rect, DlClipOp clip_op, bool is_aa) override {
    // Clips pushed after the sole draw (for example while descending toward a
    // following material cut) have no effect on the already-captured rect;
    // any subsequent draw op still rejects the capture via `found_`.
    if (found_) {
      return;
    }
    if (clip_op != DlClipOp::kIntersect ||
        !DenialClassifyOrtho2D(state_.matrix, /*allow_reflection=*/true)
             .has_value()) {
      failed_ = true;
      return;
    }
    const DlRect mapped = rect.TransformAndClipBounds(state_.matrix);
    if (is_aa && !DenialRectNearInt(mapped)) {
      failed_ = true;
      return;
    }
    state_.clip = state_.clip.has_value()
                      ? state_.clip->Intersection(mapped).value_or(DlRect())
                      : mapped;
  }
  void clipOval(const DlRect&, DlClipOp, bool) override { RejectBeforeFound(); }
  void clipRoundRect(const DlRoundRect&, DlClipOp, bool) override {
    RejectBeforeFound();
  }
  void clipRoundSuperellipse(const DlRoundSuperellipse&,
                             DlClipOp,
                             bool) override {
    RejectBeforeFound();
  }
  void clipPath(const DlPath&, DlClipOp, bool) override { RejectBeforeFound(); }

  void drawDisplayList(const sk_sp<DisplayList> display_list,
                       DlScalar opacity) override {
    if (failed_ || found_ || depth_ > 0 || !display_list ||
        display_list->op_count(false) > 16 ||
        !DenialClassifyOrtho2D(state_.matrix, /*allow_reflection=*/true)
             .has_value()) {
      failed_ = true;
      return;
    }
    const PaintState saved_paint = paint_;
    stack_.push_back(state_);
    state_.opacity *= opacity;
    paint_ = PaintState{};
    ++depth_;
    display_list->Dispatch(*this);
    --depth_;
    state_ = stack_.back();
    stack_.pop_back();
    paint_ = saved_paint;
  }

  void drawRect(const DlRect& rect) override {
    if (failed_ || found_ || paint_.style != DlDrawStyle::kFill ||
        paint_.blend != DlBlendMode::kSrcOver || paint_.color_source ||
        paint_.color_filter || paint_.mask_filter || paint_.image_filter ||
        paint_.invert ||
        !DenialClassifyOrtho2D(state_.matrix, /*allow_reflection=*/true)
             .has_value()) {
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
    const DlScalar alpha = paint_.color.getAlphaF() * state_.opacity;
    if (!(alpha > 0)) {
      failed_ = true;
      return;
    }
    solid_rect = mapped;
    solid_color = paint_.color.withAlpha(0xFF);
    solid_opacity = alpha;
    found_ = true;
  }

  bool ok() const { return !failed_ && found_; }

  DlRect solid_rect;
  DlColor solid_color = DlColor::kBlack();
  DlScalar solid_opacity = 1;

 private:
  void RejectBeforeFound() {
    if (!found_) {
      failed_ = true;
    }
  }

  int depth_ = 0;
  bool found_ = false;
};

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
  if (!DenialRectsClose(local.TransformAndClipBounds(a),
                        local.TransformAndClipBounds(b), 1.0f / 64.0f)) {
    return false;
  }
  const auto oa = DenialClassifyOrtho2D(a, /*allow_reflection=*/true);
  const auto ob = DenialClassifyOrtho2D(b, /*allow_reflection=*/true);
  return !oa.has_value() || !ob.has_value() || oa->SameOrientation(*ob);
}

// Whether two pictures' baked clips cut them alike: the same shapes, in
// the same place within a 64th of a picture unit.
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
    if (static_cast<bool>(a[i].image_filter) !=
        static_cast<bool>(b[i].image_filter)) {
      return false;
    }
    if (a[i].image_filter != nullptr) {
      if (!(*a[i].image_filter == *b[i].image_filter) ||
          a[i].image_filter_bounds.has_value() !=
              b[i].image_filter_bounds.has_value() ||
          (a[i].image_filter_bounds.has_value() &&
           !DenialRectsClose(*a[i].image_filter_bounds,
                             *b[i].image_filter_bounds, 1.0f / 64.0f)) ||
          !DenialSamePlace(
              a[i].image_filter_matrix, b[i].image_filter_matrix,
              a[i].image_filter_bounds.value_or(a[i].picture->GetBounds()))) {
        return false;
      }
    }
  }
  return true;
}

// Raster extents placed slices never exceed.
constexpr int32_t kDenialPlacedMaxExtent = 8192;

// A rect of the frame's top-left space in target pixels. Output views flip
// into the backing store's bottom-left origin (see PrepareFlutterView).
DlIRect DenialTargetRect(const DlIRect& rect, const DlMatrix& transformation) {
  return DlIRect::RoundOut(
      DlRect::Make(rect).TransformAndClipBounds(transformation));
}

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
  const auto ro = DenialClassifyOrtho2D(raster, /*allow_reflection=*/true);
  const auto mo = DenialClassifyOrtho2D(matrix, /*allow_reflection=*/true);
  FML_DCHECK(ro.has_value() && mo.has_value() && ro->SameOrientation(*mo));
  const DlScalar sx = mo->sx / ro->sx;
  const DlScalar sy = mo->sy / ro->sy;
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

struct DenialSolidCandidate {
  EmbedderExternalViewEmbedder::DenialPlacement placement;
  uint32_t rgb = 0;
  DlColor color = DlColor::kBlack();
};

std::optional<DenialSolidCandidate> DenialTryCaptureSolidTile(
    const sk_sp<DisplayList>& display_list,
    const DlIRect& bounds,
    const DlMatrix& surface_transform,
    size_t open_materials) {
  if (display_list->op_count(false) > kDenialSoleOpLimit ||
      !DenialSingleDraw(display_list)) {
    return std::nullopt;
  }
  DenialSolidCapture solid;
  display_list->Dispatch(solid);
  if (!solid.ok()) {
    return std::nullopt;
  }
  const DlRect target_visible =
      DlRect::Make(DenialTargetRect(bounds, surface_transform));
  const std::optional<DlRect> dest =
      solid.solid_rect.TransformAndClipBounds(surface_transform)
          .Intersection(target_visible);
  if (!dest.has_value() || dest->IsEmpty() ||
      dest->GetWidth() * dest->GetHeight() < 128.0f * 128.0f ||
      (open_materials == 0 && !DenialRectNearInt(*dest))) {
    return std::nullopt;
  }
  DenialSolidCandidate out;
  out.rgb = solid.solid_color.argb() & 0x00FFFFFFu;
  out.color = solid.solid_color;
  out.placement.raster = DlMatrix();
  out.placement.raster_rect = DlIRect::MakeWH(64, 64);
  out.placement.opacity = solid.solid_opacity;
  out.placement.solid = true;
  out.placement.blits.push_back(
      {.source = DlRect::MakeLTRB(31.5, 31.5, 32.5, 32.5),
       .destination = *dest});
  return out;
}

struct DenialPlacedPlan {
  EmbedderExternalViewEmbedder::DenialPlacement placement;
  uint8_t still_frames = 0;
  bool render = true;
  DlIRect render_bounds;
  DlMatrix render_transformation;
  sk_sp<DisplayList> render_list;
};

std::optional<DenialPlacedPlan> DenialPlanPlacedGroup(
    const EmbedderExternalViewEmbedder::DenialSlice& slot,
    const EmbedderExternalViewEmbedder::DenialPictureGroup& group,
    const DlIRect& bounds,
    const DlISize& frame_size,
    const DlMatrix& surface_transform,
    bool moved,
    bool storage_is_ready) {
  const bool was_placed = slot.placement.has_value();
  const auto go =
      DenialClassifyOrtho2D(group.matrix, /*allow_reflection=*/true);
  if (!go.has_value()) {
    return std::nullopt;
  }
  const DlScalar large = std::max(go->sx, go->sy);
  const DlScalar small = std::min(go->sx, go->sy);
  // Target pixels the group may show in: the slice's, inside its clips.
  DlRect visible = DlRect::Make(DenialTargetRect(bounds, surface_transform));
  if (group.clip.has_value()) {
    visible =
        visible
            .Intersection(group.clip->TransformAndClipBounds(surface_transform))
            .value_or(DlRect());
  }
  // A raster serves while it holds at least the shown scale (never magnified)
  // and at most twice it (bilinear minification beyond that skips texels), in
  // the same orientation.
  const auto serves = [&](const DlMatrix& raster) {
    const auto ro = DenialClassifyOrtho2D(raster, /*allow_reflection=*/true);
    if (!ro.has_value() || !ro->SameOrientation(*go)) {
      return false;
    }
    const DlScalar scale = ro->sx;
    return scale >= large * (1 - 1e-4f) && small * 2 >= scale;
  };
  const auto is_exact_1to1 = [&](const DlMatrix& raster) {
    const auto ro = DenialClassifyOrtho2D(raster, /*allow_reflection=*/true);
    if (!ro.has_value() || !ro->SameOrientation(*go)) {
      return false;
    }
    constexpr DlScalar kScaleEps = 1e-4f;
    constexpr DlScalar kTransEps = 1.0f / 64.0f;
    const DlScalar tx = group.matrix.m[12];
    const DlScalar ty = group.matrix.m[13];
    return std::abs(ro->sx - go->sx) <= kScaleEps &&
           std::abs(ro->sy - go->sy) <= kScaleEps &&
           std::abs(tx - std::round(tx)) <= kTransEps &&
           std::abs(ty - std::round(ty)) <= kTransEps;
  };
  const bool keep_placed = was_placed && !slot.placement->solid &&
                           serves(slot.placement->raster) && storage_is_ready;
  if (keep_placed) {
    const bool exact = is_exact_1to1(slot.placement->raster);
    if (!moved && !exact && slot.placed_still_frames >= 2) {
      return std::nullopt;
    }
    DenialPlacedPlan plan;
    plan.placement =
        DenialPlace(slot.placement->raster, slot.placement->raster_rect,
                    group.matrix, visible, slot.rects, surface_transform);
    plan.placement.exact = exact;
    plan.placement.opacity = group.opacity;
    plan.still_frames =
        moved ? 0 : static_cast<uint8_t>(slot.placed_still_frames + 1);
    plan.render = false;
    return plan;
  }
  if (!moved) {
    return std::nullopt;
  }
  // A growing group renders ahead of its scale, so the next frames keep the
  // raster.
  const auto prev_ortho =
      was_placed ? DenialClassifyOrtho2D(slot.placement->raster,
                                         /*allow_reflection=*/true)
                 : (!slot.group.empty()
                        ? DenialClassifyOrtho2D(slot.group.matrix,
                                                /*allow_reflection=*/true)
                        : std::nullopt);
  const DlScalar before =
      prev_ortho.has_value() ? std::max(prev_ortho->sx, prev_ortho->sy) : large;
  DlScalar scale = large > before ? large * 1.25f : large;
  if (small * 2 < scale) {
    scale = large;
  }
  const DlMatrix raster = DenialMakeOrthoScale(*go, scale);
  const DlIRect raster_rect =
      DlIRect::RoundOut(group.bounds.TransformAndClipBounds(raster)).Expand(1);
  const uint64_t visible_area =
      static_cast<uint64_t>(std::ceil(visible.GetWidth())) *
      static_cast<uint64_t>(std::ceil(visible.GetHeight()));
  const uint64_t frame_area = DenialSliceArea(frame_size);
  const uint64_t max_placed_area = std::max<uint64_t>(
      {4 * visible_area, frame_area + frame_area / 4, 512 * 512});
  if (small * 2 < scale || raster_rect.IsEmpty() ||
      raster_rect.GetWidth() > kDenialPlacedMaxExtent ||
      raster_rect.GetHeight() > kDenialPlacedMaxExtent ||
      DenialSliceArea(raster_rect.GetSize()) > max_placed_area) {
    return std::nullopt;
  }
  DenialPlacedPlan plan;
  plan.placement = DenialPlace(raster, raster_rect, group.matrix, visible,
                               slot.rects, surface_transform);
  plan.placement.exact = is_exact_1to1(raster);
  plan.placement.opacity = group.opacity;
  plan.render_bounds = raster_rect;
  plan.render_transformation = DlMatrix();
  DisplayListBuilder raster_builder(DlRect::Make(raster_rect));
  for (const EmbedderExternalViewEmbedder::DenialGroupItem& item :
       group.items) {
    raster_builder.Save();
    DenialApplyBakedClips(raster_builder, raster, item.baked);
    if (item.image_filter != nullptr) {
      if (!item.image_filter_matrix.IsIdentity()) {
        raster_builder.Transform(item.image_filter_matrix);
      }
      DlPaint filter_paint;
      filter_paint.setImageFilter(item.image_filter.get());
      raster_builder.SaveLayer(item.image_filter_bounds, &filter_paint);
      const DlMatrix inner =
          item.image_filter_matrix.Invert() * item.relative_matrix;
      if (!inner.IsIdentity()) {
        raster_builder.Transform(inner);
      }
      raster_builder.DrawDisplayList(item.picture, item.opacity);
      raster_builder.Restore();
    } else {
      if (!item.relative_matrix.IsIdentity()) {
        raster_builder.Transform(item.relative_matrix);
      }
      raster_builder.DrawDisplayList(item.picture, item.opacity);
    }
    raster_builder.Restore();
  }
  plan.render_list = raster_builder.Build();
  return plan;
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

// Slice attachments no render used for this long go: a still screen renders no
// slices and keeps none. Non-memoryless Vulkan GPUs keep their shared scratch
// attachment pair longer (8s) so back-to-back animations reuse already-faulted
// pages instead of triggering kernel page zeroing after every 1s pause.
constexpr fml::TimeDelta kDenialSliceAttachmentIdle =
    fml::TimeDelta::FromSeconds(1);
constexpr fml::TimeDelta kDenialSliceAttachmentIdleNonMemoryless =
    fml::TimeDelta::FromSeconds(8);

struct DenialSliceAttachmentSlot {
  EmbedderExternalViewEmbedder::DenialSliceAttachments* attachments = nullptr;
  DlISize alloc_size;
};

int32_t DenialBucketAttachmentExtent(int32_t extent,
                                     int32_t frame_extent,
                                     int32_t min_bucket) {
  const int32_t clamped = std::max(extent, 1);
  // Step by powers of two from `min_bucket` so growing animations allocate at
  // most O(log N) times, while small slices stay small instead of eagerly
  // allocating full-frame attachments.
  int32_t bucket = std::max(min_bucket, 1);
  while (bucket < clamped &&
         bucket <= std::numeric_limits<int32_t>::max() / 2) {
    bucket *= 2;
  }
  if (bucket < clamped) {
    bucket = clamped;
  }
  if (frame_extent > 0) {
    // Full-screen slices are rounded to kDenialSliceGranularity (e.g. 1080 ->
    // 1088), so snap near-full-frame buckets (>= 2/3 of the rounded frame
    // extent) straight to it instead of creating a near-duplicate intermediate
    // bucket or overshooting to the next power of two.
    const int32_t rounded_frame = DenialRoundSliceExtent(frame_extent);
    if (clamped <= rounded_frame &&
        (bucket >= rounded_frame ||
         static_cast<int64_t>(bucket) * 3 >=
             static_cast<int64_t>(rounded_frame) * 2)) {
      return rounded_frame;
    }
  }
  return bucket;
}

// The kept attachments a slice of `size` renders with.
//
// On non-memoryless Vulkan GPUs (`reuse_larger_msaa`), transient MSAA color
// and depth/stencil attachments are real device-local memory (~64 MiB at
// 1080p 4x MSAA). Because Vulkan allows render pass attachments to be larger
// than the framebuffer/renderArea (which takes the resolve attachment's size),
// we reuse the smallest kept slot covering `size` (so shrinking animations and
// smaller slices never allocate), and on a miss allocate a stepped
// power-of-two bucket snapped to the rounded frame extent (so tiny slices stay
// small while growing animations never thrash per frame).
//
// On memoryless GPUs (where transient attachments cost zero RAM) and GLES, an
// MSAA slice takes its size's own while a single-sampled slice reuses the
// smallest kept depth/stencil covering it within 2x area.
DenialSliceAttachmentSlot DenialSliceAttachmentsFor(
    std::map<std::tuple<int64_t, int64_t, bool>,
             EmbedderExternalViewEmbedder::DenialSliceAttachments>& kept,
    const DlISize& size,
    const DlISize& frame_size,
    bool msaa,
    bool reuse_larger_msaa) {
  if (reuse_larger_msaa) {
    EmbedderExternalViewEmbedder::DenialSliceAttachments* best = nullptr;
    DlISize best_size;
    int64_t best_area = 0;
    for (auto& [other, attachments] : kept) {
      const auto [width, height, other_msaa] = other;
      const int64_t other_area = width * height;
      if (other_msaa == msaa && width >= size.width && height >= size.height &&
          (!best || other_area < best_area)) {
        best = &attachments;
        best_size = DlISize(width, height);
        best_area = other_area;
      }
    }
    if (best) {
      return {.attachments = best, .alloc_size = best_size};
    }
    const DlISize alloc_size(
        DenialBucketAttachmentExtent(size.width, frame_size.width,
                                     /*min_bucket=*/256),
        DenialBucketAttachmentExtent(size.height, frame_size.height,
                                     /*min_bucket=*/128));
    const auto alloc_key =
        std::make_tuple(static_cast<int64_t>(alloc_size.width),
                        static_cast<int64_t>(alloc_size.height), msaa);
    return {.attachments = &kept[alloc_key], .alloc_size = alloc_size};
  }
  const auto key = std::make_tuple(static_cast<int64_t>(size.width),
                                   static_cast<int64_t>(size.height), msaa);
  if (auto found = kept.find(key); found != kept.end() || msaa) {
    return {.attachments = &kept[key], .alloc_size = size};
  }
  const int64_t area = size.width * size.height;
  EmbedderExternalViewEmbedder::DenialSliceAttachments* best = nullptr;
  DlISize best_size = size;
  int64_t best_area = 0;
  for (auto& [other, attachments] : kept) {
    const auto [width, height, other_msaa] = other;
    const int64_t other_area = width * height;
    if (!other_msaa && attachments.depth_stencil && width >= size.width &&
        height >= size.height && other_area <= area * 2 &&
        (!best || other_area < best_area)) {
      best = &attachments;
      best_size = DlISize(width, height);
      best_area = other_area;
    }
  }
  return best ? DenialSliceAttachmentSlot{.attachments = best,
                                          .alloc_size = best_size}
              : DenialSliceAttachmentSlot{.attachments = &kept[key],
                                          .alloc_size = size};
}

// Drops slice attachments no render used for `idle_timeout`, then the least
// recently used ones while the rest exceed a budget: an animation through many
// slice sizes leaves its attachments behind only for a short time.
void DenialTrimSliceAttachments(
    std::map<std::tuple<int64_t, int64_t, bool>,
             EmbedderExternalViewEmbedder::DenialSliceAttachments>& kept,
    fml::TimePoint now,
    fml::TimeDelta idle_timeout) {
  constexpr size_t kBudgetBytes = size_t{192} << 20;
  std::erase_if(kept, [now, idle_timeout](const auto& entry) {
    return now - entry.second.last_used > idle_timeout;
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
// `attachments` they are kept there for later renders of this size (or larger
// shared high-water-mark size `attachment_size` on non-memoryless Vulkan),
// else the allocator creates them for this render and they go with the target.
bool DenialRenderSlice(
    impeller::ContentContext& content_context,
    const std::shared_ptr<impeller::Context>& context,
    const EmbedderExternalViewEmbedder::DenialSliceStorage& storage,
    EmbedderExternalViewEmbedder::DenialSliceAttachments* attachments,
    const DlISize& attachment_size,
    bool msaa,
    const DlIRect& bounds,
    const DlISize& needed,
    const DlMatrix& transformation,
    const sk_sp<DisplayList>& display_list) {
  const impeller::ISize texture_size(storage.size.width, storage.size.height);
  const impeller::ISize alloc_size(
      std::max(storage.size.width, attachment_size.width),
      std::max(storage.size.height, attachment_size.height));
  const impeller::PixelFormat color_format =
      storage.texture->GetTextureDescriptor().format;
  impeller::RenderTargetAllocator allocator(context->GetResourceAllocator());
  if (attachments) {
    if (msaa && attachments->msaa_color &&
        attachments->msaa_color->GetTextureDescriptor().format !=
            color_format) {
      attachments->msaa_color.reset();
    }
    if (alloc_size.width > texture_size.width ||
        alloc_size.height > texture_size.height) {
      auto& resource_allocator = *context->GetResourceAllocator();
      if (msaa && !attachments->msaa_color) {
        impeller::TextureDescriptor msaa_desc;
        msaa_desc.storage_mode = impeller::StorageMode::kDeviceTransient;
        msaa_desc.type = impeller::TextureType::kTexture2DMultisample;
        msaa_desc.sample_count = impeller::SampleCount::kCount4;
        msaa_desc.format = color_format;
        msaa_desc.size = alloc_size;
        msaa_desc.usage = impeller::TextureUsage::kRenderTarget;
        attachments->msaa_color = resource_allocator.CreateTexture(msaa_desc);
      }
      if (!attachments->depth_stencil) {
        impeller::TextureDescriptor ds_desc;
        ds_desc.storage_mode = impeller::StorageMode::kDeviceTransient;
        if (msaa) {
          ds_desc.type = impeller::TextureType::kTexture2DMultisample;
          ds_desc.sample_count = impeller::SampleCount::kCount4;
        }
        ds_desc.format =
            context->GetCapabilities()->GetDefaultDepthStencilFormat();
        ds_desc.size = alloc_size;
        ds_desc.usage = impeller::TextureUsage::kRenderTarget;
        attachments->depth_stencil = resource_allocator.CreateTexture(ds_desc);
      }
    }
  }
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
        attachments ? attachments->depth_stencil : nullptr,
        /*target_pixel_format=*/color_format);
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
        attachments ? attachments->depth_stencil : nullptr,
        /*target_pixel_format=*/color_format);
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
    // image and memory allocation. On non-memoryless Vulkan GPUs, reuse one
    // high-water-mark transient MSAA/depth-stencil pair across all sizes.
    const bool keep_attachments =
        context->GetBackendType() == impeller::Context::BackendType::kVulkan;
    const bool reuse_larger_msaa =
        keep_attachments &&
        !context->GetCapabilities()->SupportsDeviceTransientTextures();
    ++denial_slice_frame_;
    DenialTrimSliceAttachments(denial_slice_attachments_, fml::TimePoint::Now(),
                               reuse_larger_msaa
                                   ? kDenialSliceAttachmentIdleNonMemoryless
                                   : kDenialSliceAttachmentIdle);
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
      const bool can_direct = denial_direct_draw_enabled_ && !gles &&
                              denial_ticket_ != 0 && denial_vulkan_fallback_ &&
                              denial_composer_ineligible_ == nullptr;
      const auto storage_ready = [&](const DenialSlice& s) {
        return s.msaa == msaa && s.storage.image &&
               s.storage.bottom_up == bottom_up &&
               (denial_ticket_ == 0 || s.storage.composer_key.has_value());
      };
      const auto placement_settled = [](const DenialSlice& s) {
        return !s.placement.has_value() || s.placement->solid ||
               s.placement->exact;
      };
      const auto matches_exact = [&](const DenialSlice& prev) {
        if (!prev.display_list || prev.bounds != *bounds ||
            prev.transformation != pending_surface_transformation_ ||
            prev.msaa != msaa || !prev.display_list->Equals(display_list)) {
          return false;
        }
        return prev.direct.has_value()
                   ? can_direct
                   : (storage_ready(prev) && placement_settled(prev));
      };
      const auto find_prev = [&](auto&& matches,
                                 auto&& preferred) -> std::optional<size_t> {
        if (slice_index < prev_slices.size() && !prev_used[slice_index] &&
            matches(prev_slices[slice_index])) {
          return slice_index;
        }
        std::optional<size_t> fallback;
        for (size_t k = 0; k < prev_slices.size(); ++k) {
          if (!prev_used[k] && matches(prev_slices[k])) {
            if (preferred(prev_slices[k])) {
              return k;
            }
            if (!fallback.has_value()) {
              fallback = k;
            }
          }
        }
        return fallback;
      };
      const auto any_match = [](const DenialSlice&) { return true; };

      // 1. Try exact reuse: check the same index first (O(1) fast path), then
      // scan unmatched previous slices in case earlier slices entered or left.
      std::optional<size_t> matched_prev = find_prev(matches_exact, any_match);
      const bool reuse = matched_prev.has_value();

      // Capture rigidly-moving retained picture group and/or solid-color rect
      // only when exact reuse missed. Skip solid-tile capture when Vulkan
      // direct-draw is active because direct-draw renders solid rects directly
      // without offscreen tile storage.
      DenialPictureGroup group;
      std::optional<DenialSolidCandidate> solid_candidate;
      if (!reuse) {
        if (!can_direct) {
          solid_candidate = DenialTryCaptureSolidTile(
              display_list, *bounds, pending_surface_transformation_,
              open_materials);
        }
        if (denial_frame_request_ && !solid_candidate.has_value() &&
            display_list->op_count(false) <= kDenialGroupOpLimit) {
          DenialGroupCapture group_capture;
          display_list->Dispatch(group_capture);
          if (group_capture.Finalize(pending_surface_transformation_)) {
            group = std::move(group_capture.group);
          }
        }
        // 2. Match a previous solid tile of the same RGB/MSAA.
        if (!can_direct && solid_candidate.has_value()) {
          matched_prev = find_prev(
              [&](const DenialSlice& prev) {
                return prev.solid_rgb == solid_candidate->rgb &&
                       storage_ready(prev);
              },
              any_match);
        }
        // 3. Match a previous retained picture group (preferring one that
        // already holds placed storage).
        if (!matched_prev.has_value() && !group.empty()) {
          matched_prev = find_prev(
              [&](const DenialSlice& prev) {
                return !prev.group.empty() &&
                       DenialSameGroup(prev.group.items, group.items);
              },
              [&](const DenialSlice& prev) {
                return prev.placement.has_value() && !prev.placement->solid &&
                       prev.msaa == msaa;
              });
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
      if (audit && DenialRenderAuditSlicesRequested()) {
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
      if (reuse) {
        if (audit) {
          ++audit->slices_reused;
        }
        if (denial_direct_audit_enabled_) {
          if (slot.direct.has_value()) {
            denial_direct_audit_.RecordDirect(*slot.direct, /*reused=*/true);
          } else {
            ++denial_direct_audit_.total_slices;
          }
        }
        continue;
      }
      // Moved, or faded where it stands: either way the group's raster still
      // serves. If every captured draw, relative transform, opacity, baked
      // clip, and frame-space clip is identical (meaning display_list->Equals
      // only missed because of empty Save/Transform/Clip/Restore blocks left
      // by an adjacent moving cut), reuse the existing slice storage directly
      // without re-rendering.
      const bool same_picture = !group.empty() && !slot.group.empty() &&
                                DenialSameGroup(slot.group.items, group.items);
      const bool same_clip =
          slot.group.clip.has_value() == group.clip.has_value() &&
          (!group.clip.has_value() || *slot.group.clip == *group.clip);
      const bool semantic_reuse =
          same_picture && same_clip && storage_ready(slot) &&
          placement_settled(slot) && slot.bounds == *bounds &&
          slot.transformation == pending_surface_transformation_ &&
          slot.group.matrix == group.matrix &&
          slot.group.opacity == group.opacity;
      if (semantic_reuse) {
        if (audit) {
          ++audit->slices_reused;
        }
        slot.display_list = display_list;
        continue;
      }
#if defined(SHELL_ENABLE_VULKAN)
      if (can_direct) {
        const DlRect frame_bounds =
            DlRect::Make(DlIRect::MakeSize(pending_frame_size_));
        if (same_picture && same_clip &&
            DenialTryShiftDirectSlice(slot, *bounds,
                                      pending_surface_transformation_, group,
                                      frame_bounds)) {
          if (audit) {
            ++audit->slices_reused;
          }
          if (denial_direct_audit_enabled_) {
            denial_direct_audit_.RecordDirect(*slot.direct, /*reused=*/true);
          }
          slot.display_list = display_list;
          slot.bounds = *bounds;
          slot.group = std::move(group);
          continue;
        }
        DenialDirectSlice captured;
        bool atlas_touched = false;
        const char* fail_reason = nullptr;
        const bool ok = DenialTryCaptureDirectSlice(
            content_context, context, display_list, frame_bounds, captured,
            &atlas_touched, &fail_reason);
        if (atlas_touched) {
          slices_rendered = true;
        }
        if (ok) {
          if (slot.placement.has_value()) {
            representation_damage.push_back(slot.bounds);
            representation_damage.push_back(*bounds);
          }
          slot.storage = {};
          slot.group = std::move(group);
          slot.placement.reset();
          slot.solid_rgb.reset();
          slot.placed_still_frames = 0;
          if (denial_direct_audit_enabled_) {
            denial_direct_audit_.RecordDirect(captured, /*reused=*/false);
          }
          slot.direct = std::move(captured);
          slot.display_list = display_list;
          slot.bounds = *bounds;
          slot.transformation = pending_surface_transformation_;
          slot.msaa = msaa;
          continue;
        }
        if (denial_direct_audit_enabled_) {
          denial_direct_audit_.RecordFallback(fail_reason);
        }
      }
#endif  // SHELL_ENABLE_VULKAN
      if (audit) {
        if (!slot.storage.image || !slot.display_list) {
          ++audit->rendered_new;
        } else if (slot.bounds != *bounds) {
          ++audit->rendered_bounds;
        } else {
          ++audit->rendered_content;
        }
      }
      const bool was_placed = slot.placement.has_value();
      const bool fading_group =
          !group.empty() && group.opacity < 1.0f - 1e-4f && !was_placed;
      const bool moved =
          (same_picture &&
           (!DenialSamePlace(slot.group.matrix, group.matrix, group.bounds) ||
            group.opacity != slot.group.opacity)) ||
          fading_group;
      uint8_t next_still_frames = 0;
      std::optional<DenialPlacement> placement;
      // What renders into storage, when anything does.
      DlIRect render_bounds = *bounds;
      DlMatrix render_transformation = pending_surface_transformation_;
      sk_sp<DisplayList> render_list = display_list;
      bool render = true;
      std::optional<uint32_t> next_solid_rgb;
      if (solid_candidate.has_value()) {
        const uint32_t rgb = solid_candidate->rgb;
        const DlIRect tile_rect = solid_candidate->placement.raster_rect;
        placement = std::move(solid_candidate->placement);
        next_solid_rgb = rgb;
        if (slot.solid_rgb == rgb && storage_ready(slot)) {
          render = false;
        } else {
          render_bounds = tile_rect;
          render_transformation = DlMatrix();
          DisplayListBuilder tile_builder(DlRect::Make(tile_rect));
          DlPaint tile_paint;
          tile_paint.setColor(solid_candidate->color);
          tile_builder.DrawRect(DlRect::Make(tile_rect), tile_paint);
          render_list = tile_builder.Build();
        }
      }
      if (!placement.has_value() &&
          (moved || (was_placed && !slot.placement->solid && same_picture))) {
        if (auto plan = DenialPlanPlacedGroup(
                slot, group, *bounds, pending_frame_size_,
                pending_surface_transformation_, moved, storage_ready(slot))) {
          placement = std::move(plan->placement);
          next_still_frames = plan->still_frames;
          render = plan->render;
          if (render) {
            render_bounds = plan->render_bounds;
            render_transformation = plan->render_transformation;
            render_list = std::move(plan->render_list);
          }
        }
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
      if (render) {
        const fml::TimePoint render_start =
            audit ? fml::TimePoint::Now() : fml::TimePoint();
        const DlISize needed(DenialRoundSliceExtent(render_bounds.GetWidth()),
                             DenialRoundSliceExtent(render_bounds.GetHeight()));
        uint64_t allocations = 0;
        uint64_t pool_reuses = 0;
        // The slot's content is replaced either way; drop it first so a
        // failure never leaves stale content marked reusable.
        slot.display_list.reset();
        slot.direct.reset();
        slot.group.Clear();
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
        DenialSliceAttachmentSlot attachment_slot;
        if (keep_attachments && prepared) {
          attachment_slot = DenialSliceAttachmentsFor(
              denial_slice_attachments_, slot.storage.size, pending_frame_size_,
              msaa, reuse_larger_msaa);
          attachment_slot.attachments->last_used = fml::TimePoint::Now();
        }
        if (!prepared ||
            !DenialRenderSlice(content_context, context, slot.storage,
                               attachment_slot.attachments,
                               attachment_slot.alloc_size, msaa, render_bounds,
                               needed, render_transformation, render_list)) {
          composed = false;
          break;
        }
        if (audit) {
          audit->slice_render_time =
              audit->slice_render_time + (fml::TimePoint::Now() - render_start);
          audit->rendered_pixels += DenialSliceArea(slot.storage.size);
          audit->rendered_slice_pixels += DenialSliceArea(needed);
          if (placement.has_value()) {
            audit->placed_rendered_pixels += DenialSliceArea(needed);
          }
          audit->slice_allocations += allocations;
          audit->slice_pool_reuses += pool_reuses;
        }
      }
      slot.display_list = display_list;
      slot.bounds = *bounds;
      slot.transformation = pending_surface_transformation_;
      slot.msaa = msaa;
      slot.group = std::move(group);
      slot.placement = placement;
      slot.solid_rgb = next_solid_rgb;
      slot.placed_still_frames = next_still_frames;
      placed_slices = placed_slices || (placement.has_value() &&
                                        !placement->solid && !placement->exact);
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
            return !s.direct.has_value() && !s.storage.composer_key.has_value();
          });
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
      if (denial_direct_audit_enabled_) {
        DenialMaybeLogDirectAudit();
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
  const bool keep_attachments =
      context->GetBackendType() == impeller::Context::BackendType::kVulkan;
  const bool reuse_larger_msaa =
      keep_attachments &&
      !context->GetCapabilities()->SupportsDeviceTransientTextures();
  DenialSliceAttachmentSlot attachment_slot;
  if (keep_attachments) {
    attachment_slot = DenialSliceAttachmentsFor(
        denial_slice_attachments_, storage->size, pending_frame_size_,
        /*msaa=*/false, reuse_larger_msaa);
    attachment_slot.attachments->last_used = fml::TimePoint::Now();
  }
  if (!DenialRenderSlice(content_context, context, storage.value(),
                         attachment_slot.attachments,
                         attachment_slot.alloc_size, /*msaa=*/false,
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
    if (slot.direct.has_value() && !slot.storage.image) {
      if (slot.display_list) {
        composition.Save();
        composition.TransformReset();
        composition.Transform(slot.transformation);
        composition.DrawDisplayList(slot.display_list);
        composition.Restore();
      }
      continue;
    }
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

template <typename T>
const T* DataOrNull(const std::vector<T>& v) {
  return v.empty() ? nullptr : v.data();
}

#if defined(SHELL_ENABLE_VULKAN)
void DenialBindDirectSlice(
    EmbedderExternalViewEmbedder::DenialDirectSlice& ds) {
  ds.image_descs.resize(ds.textures.size());
  for (size_t ti = 0; ti < ds.textures.size(); ++ti) {
    const auto& tex = ds.textures[ti];
    const auto& tex_vk = impeller::TextureVK::Cast(*tex);
    const auto& desc = tex->GetTextureDescriptor();
    DenialFlutterDirectImage di = {};
    di.image =
        reinterpret_cast<uint64_t>(static_cast<VkImage>(tex_vk.GetImage()));
    di.image_view = reinterpret_cast<uint64_t>(
        static_cast<VkImageView>(tex_vk.GetImageView()));
    di.format = static_cast<uint32_t>(impeller::ToVKImageFormat(desc.format));
    di.layout = static_cast<uint32_t>(tex_vk.GetLayout());
    di.width = static_cast<uint32_t>(desc.size.width);
    di.height = static_cast<uint32_t>(desc.size.height);
    di.content_id = reinterpret_cast<uint64_t>(tex.get());
    di.retain = DenialDirectTextureRetain;
    di.release = DenialDirectTextureRelease;
    di.user_data = static_cast<void*>(&ds.textures[ti]);
    ds.image_descs[ti] = di;
  }
  ds.raw = {};
  ds.raw.struct_size = sizeof(DenialFlutterDirectSlice);
  ds.raw.shape_count = ds.shapes.size();
  ds.raw.shapes = DataOrNull(ds.shapes);
  ds.raw.grad_stop_count = ds.grad_stops.size();
  ds.raw.grad_stops = DataOrNull(ds.grad_stops);
  ds.raw.clip_count = ds.clips.size();
  ds.raw.clips = DataOrNull(ds.clips);
  ds.raw.edge_count = ds.edges.size();
  ds.raw.edges = reinterpret_cast<const float (*)[4]>(DataOrNull(ds.edges));
  ds.raw.tex_quad_count = ds.tex_quads.size();
  ds.raw.tex_quads = DataOrNull(ds.tex_quads);
  ds.raw.image_count = ds.image_descs.size();
  ds.raw.images = DataOrNull(ds.image_descs);
  ds.raw.step_count = ds.steps.size();
  ds.raw.steps = DataOrNull(ds.steps);
}
#endif  // SHELL_ENABLE_VULKAN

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
      DenialSlice& slot = view.slots[entry.slice.value()];
#if defined(SHELL_ENABLE_VULKAN)
      if (slot.direct.has_value()) {
        DenialBindDirectSlice(*slot.direct);
        out.kind = kDenialFlutterSceneEntryDirect;
        out.direct = &slot.direct->raw;
        ranges.emplace_back(mutations.size(), 0);
        entry_paths.emplace_back(path_ranges.size(), 0);
        entries.push_back(out);
        continue;
      }
#endif  // SHELL_ENABLE_VULKAN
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
    } else if (out.kind != kDenialFlutterSceneEntryDirect) {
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
  scene.rewritten = DataOrNull(rewritten);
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

#ifdef IMPELLER_SUPPORTS_RENDERING
EmbedderExternalViewEmbedder::DenialSliceAttachmentSelection
EmbedderExternalViewEmbedder::DenialSelectSliceAttachmentsForTesting(
    std::map<std::tuple<int64_t, int64_t, bool>, DenialSliceAttachments>& kept,
    const DlISize& size,
    const DlISize& frame_size,
    bool msaa,
    bool reuse_larger_msaa) {
  const DenialSliceAttachmentSlot slot = DenialSliceAttachmentsFor(
      kept, size, frame_size, msaa, reuse_larger_msaa);
  return {.attachments = slot.attachments, .alloc_size = slot.alloc_size};
}

void EmbedderExternalViewEmbedder::DenialTrimSliceAttachmentsForTesting(
    std::map<std::tuple<int64_t, int64_t, bool>, DenialSliceAttachments>& kept,
    fml::TimePoint now,
    fml::TimeDelta idle_timeout) {
  DenialTrimSliceAttachments(kept, now, idle_timeout);
}

#ifdef SHELL_ENABLE_VULKAN
bool EmbedderExternalViewEmbedder::DenialTryShiftDirectSliceForTesting(
    DenialSlice& slot,
    const DlIRect& bounds,
    const DenialPictureGroup& group,
    const DlRect& frame_bounds) {
  return DenialTryShiftDirectSlice(slot, bounds, DlMatrix(), group,
                                   frame_bounds);
}

bool EmbedderExternalViewEmbedder::DenialTryCaptureDirectSliceForTesting(
    impeller::ContentContext& content_context,
    const std::shared_ptr<impeller::Context>& context,
    const sk_sp<DisplayList>& display_list,
    const DlRect& frame_bounds,
    DenialDirectSlice& out,
    const char** fail_reason) {
  return DenialTryCaptureDirectSlice(content_context, context, display_list,
                                     frame_bounds, out,
                                     /*atlas_touched=*/nullptr, fail_reason);
}
#endif  // SHELL_ENABLE_VULKAN
#endif  // IMPELLER_SUPPORTS_RENDERING

}  // namespace flutter
