// Copyright 2013 The Flutter Authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "flutter/flow/layers/display_list_layer.h"

#include <utility>

#include "flutter/display_list/dl_builder.h"
#include "flutter/flow/layers/cacheable_layer.h"
#include "flutter/flow/layers/offscreen_surface.h"
#include "flutter/flow/raster_cache.h"
#include "flutter/flow/raster_cache_util.h"

#ifdef IMPELLER_SUPPORTS_RENDERING
#include "flutter/impeller/display_list/aiks_context.h"
#include "flutter/impeller/display_list/static_picture_cache.h"
#endif

namespace flutter {

DisplayListLayer::DisplayListLayer(const DlPoint& offset,
                                   sk_sp<DisplayList> display_list,
                                   bool is_complex,
                                   bool will_change)
    : offset_(offset),
      is_complex_(is_complex),
      will_change_(will_change),
      display_list_(std::move(display_list)) {
  if (display_list_) {
    bounds_ = display_list_->GetBounds().Shift(offset_.x, offset_.y);
#if !SLIMPELLER
    display_list_raster_cache_item_ = DisplayListRasterCacheItem::Make(
        display_list_, ToSkPoint(offset_), is_complex, will_change);
#endif  //  !SLIMPELLER
  }
}

bool DisplayListLayer::IsReplacing(DiffContext* context,
                                   const Layer* layer) const {
  // Only return true for identical display lists; This way
  // ContainerLayer::DiffChildren can detect when a display list layer
  // got inserted between other display list layers
  auto old_layer = layer->as_display_list_layer();
  return old_layer != nullptr && offset_ == old_layer->offset_ &&
         Compare(context->statistics(), this, old_layer);
}

void DisplayListLayer::Diff(DiffContext* context, const Layer* old_layer) {
  DiffContext::AutoSubtreeRestore subtree(context);
  if (!context->IsSubtreeDirty()) {
#ifndef NDEBUG
    FML_DCHECK(old_layer);
    auto prev = old_layer->as_display_list_layer();
    DiffContext::Statistics dummy_statistics;
    // IsReplacing has already determined that the display list is same
    FML_DCHECK(prev->offset_ == offset_ &&
               Compare(dummy_statistics, this, prev));
#endif
  }
  context->PushTransform(DlMatrix::MakeTranslation(offset_));
  if (context->has_raster_cache()) {
    context->WillPaintWithIntegralTransform();
  }
  context->AddLayerBounds(display_list()->GetBounds());
  context->SetLayerPaintRegion(this, context->CurrentSubtreeRegion());
}

bool DisplayListLayer::Compare(DiffContext::Statistics& statistics,
                               const DisplayListLayer* l1,
                               const DisplayListLayer* l2) {
  const auto& dl1 = l1->display_list_;
  const auto& dl2 = l2->display_list_;
  if (dl1.get() == dl2.get()) {
    statistics.AddSameInstancePicture();
    return true;
  }
  const auto op_cnt_1 = dl1->op_count();
  const auto op_cnt_2 = dl2->op_count();
  const auto op_bytes_1 = dl1->bytes();
  const auto op_bytes_2 = dl2->bytes();
  if (op_cnt_1 != op_cnt_2 || op_bytes_1 != op_bytes_2 ||
      dl1->GetBounds() != dl2->GetBounds()) {
    statistics.AddNewPicture();
    return false;
  }

  if (op_bytes_1 > kMaxBytesToCompare) {
    statistics.AddPictureTooComplexToCompare();
    return false;
  }

  statistics.AddDeepComparePicture();

  auto res = dl1->Equals(*dl2);
  if (res) {
    statistics.AddDifferentInstanceButEqualPicture();
  } else {
    statistics.AddNewPicture();
  }
  return res;
}

void DisplayListLayer::Preroll(PrerollContext* context) {
  DisplayList* disp_list = display_list();
  denial_cut_ = -1;
  denial_after_cut_ = -1;
  if (disp_list && context->view_embedder &&
      context->view_embedder->DenialLayeredComposition() &&
      !bounds_.IsEmpty() && !context->state_stack.painting_is_nop() &&
      !context->state_stack.content_culled(bounds_)) {
    const DlRect device_bounds =
        bounds_.TransformAndClipBounds(context->state_stack.matrix());
    const bool clean =
        !context->state_stack.has_active_save_layer() &&
        context->state_stack.outstanding_opacity() == SK_Scalar1 &&
        !context->state_stack.outstanding_color_filter() &&
        !context->state_stack.outstanding_image_filter() &&
        !disp_list->root_has_backdrop_filter() &&
        !disp_list->root_is_unbounded() &&
        disp_list->max_root_blend_mode() == DlBlendMode::kSrcOver;
    denial_cut_ = context->view_embedder->DenialMaybeBreakSlice(
        device_bounds, clean, context->state_stack.stack_depth(),
        &denial_after_cut_);
    if (denial_cut_ >= 0) {
      context->has_texture_layer = true;
    }
  }

#if !SLIMPELLER
  AutoCache cache = AutoCache(display_list_raster_cache_item_.get(), context,
                              context->state_stack.matrix());
#endif  //  !SLIMPELLER
  if (disp_list->can_apply_group_opacity()) {
    context->renderable_state_flags = LayerStateStack::kCallerCanApplyOpacity;
  }
  set_paint_bounds(bounds_);
}

void DisplayListLayer::Paint(PaintContext& context) const {
  FML_DCHECK(display_list_);
  FML_DCHECK(needs_painting(context));

  if (denial_cut_ >= 0 && context.view_embedder) {
    DlCanvas* canvas =
        context.view_embedder->CompositeEmbeddedView(denial_cut_);
    context.canvas = canvas;
    context.state_stack.set_delegate(canvas);
  }

  {
    auto mutator = context.state_stack.save();
    mutator.translate(offset_.x, offset_.y);

    bool drew_from_cache = false;
#if !SLIMPELLER
    if (context.raster_cache) {
      // Always apply the integral transform in the presence of a raster cache
      // whether or not we successfully draw from the cache
      mutator.integralTransform();

      if (display_list_raster_cache_item_) {
        DlPaint paint;
        if (display_list_raster_cache_item_->Draw(
                context, context.state_stack.fill(paint))) {
          TRACE_EVENT_INSTANT0("flutter", "raster cache hit");
          drew_from_cache = true;
        }
      }
    }
#endif  //  !SLIMPELLER

    if (!drew_from_cache) {
      DlScalar opacity = context.state_stack.outstanding_opacity();
#ifdef IMPELLER_SUPPORTS_RENDERING
      // Impeller draws the picture from its static picture cache where it
      // replays it: only there is the pass it lands in known.
      if (is_complex_ && !will_change_ && context.impeller_enabled &&
          context.aiks_context) {
        context.aiks_context->GetStaticPictureCache().Request(display_list_);
      }
#endif
      context.canvas->DrawDisplayList(display_list_, opacity);
    }
  }

  if (denial_after_cut_ >= 0 && context.view_embedder) {
    DlCanvas* canvas =
        context.view_embedder->CompositeEmbeddedView(denial_after_cut_);
    context.canvas = canvas;
    context.state_stack.set_delegate(canvas);
  }
}

}  // namespace flutter
