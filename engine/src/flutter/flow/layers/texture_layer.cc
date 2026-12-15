// Copyright 2013 The Flutter Authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "flutter/flow/layers/texture_layer.h"

#include "flutter/common/graphics/texture.h"

namespace flutter {

TextureLayer::TextureLayer(const DlPoint& offset,
                           const DlSize& size,
                           int64_t texture_id,
                           bool freeze,
                           DlImageSampling sampling)
    : offset_(offset),
      size_(size),
      texture_id_(texture_id),
      freeze_(freeze),
      sampling_(sampling) {}

void TextureLayer::Diff(DiffContext* context, const Layer* old_layer) {
  DiffContext::AutoSubtreeRestore subtree(context);
  // A clean subtree damaged here changed only through the client's buffer.
  DiffContext::AutoTextureDamageScope texture_damage(
      context, !context->IsSubtreeDirty());
  // The texture's unit rect as Paint draws it.
  const DlMatrix unit_to_local = DlMatrix::MakeTranslateScale(
      {size_.width, size_.height, 1}, {offset_.x, offset_.y, 0});
  if (!context->IsSubtreeDirty()) {
    FML_DCHECK(old_layer);
    auto prev = old_layer->as_texture_layer();
    // A texture that changed where the embedder said damages only that.
    if (!context->IsTextureDirty(texture_id_) ||
        context->AddTextureDamage(texture_id_, unit_to_local,
                                  context->GetOldLayerPaintRegion(prev))) {
      context->MarkSubtreeHasTextureLayer();
      context->AddExistingPaintRegion(context->GetOldLayerPaintRegion(prev));
      const PaintRegion paint_region = context->CurrentSubtreeRegion();
      context->SetLayerPaintRegion(this, paint_region);
      context->CacheTexturePaintRegion(texture_id_, paint_region,
                                       unit_to_local);
      return;
    }
    // TODO(knopp) It would be nice to be able to determine that a texture is
    // dirty
    context->MarkSubtreeDirty(context->GetOldLayerPaintRegion(prev));
  }

  // Make sure DiffContext knows there is a TextureLayer in this subtree.
  // This prevents ContainerLayer from skipping TextureLayer diffing when
  // TextureLayer is inside retained layer.
  // See ContainerLayer::DiffChildren
  // https://github.com/flutter/flutter/issues/92925
  context->MarkSubtreeHasTextureLayer();
  context->AddTextureLayerBounds(DlRect::MakeOriginSize(offset_, size_));
  const PaintRegion paint_region = context->CurrentSubtreeRegion();
  context->SetLayerPaintRegion(this, paint_region);
  context->CacheTexturePaintRegion(texture_id_, paint_region, unit_to_local);
}

void TextureLayer::Preroll(PrerollContext* context) {
  set_paint_bounds(DlRect::MakeOriginSize(offset_, size_));
  context->has_texture_layer = true;
  context->renderable_state_flags = LayerStateStack::kCallerCanApplyOpacity;
  denial_cut_ = -1;
  if (context->view_embedder &&
      context->view_embedder->DenialLayeredComposition()) {
    // External textures are composed directly, never baked into a slice.
    MutatorsStack mutators;
    context->state_stack.fill(&mutators);
    DenialCutEntry entry;
    entry.kind = DenialCutEntry::Kind::kTexture;
    entry.texture_id = texture_id_;
    entry.texture_bounds = paint_bounds();
    entry.freeze = freeze_;
    entry.sampling = sampling_;
    denial_cut_ = context->view_embedder->DenialRegisterCut(
        std::make_unique<EmbeddedViewParams>(context->state_stack.matrix(),
                                             size_, mutators),
        std::move(entry));
  }
}

void TextureLayer::Paint(PaintContext& context) const {
  FML_DCHECK(needs_painting(context));
  if (denial_cut_ >= 0 && context.view_embedder) {
    DlCanvas* canvas =
        context.view_embedder->CompositeEmbeddedView(denial_cut_);
    context.canvas = canvas;
    context.state_stack.set_delegate(canvas);
    return;
  }

  std::shared_ptr<Texture> texture =
      context.texture_registry
          ? context.texture_registry->GetTexture(texture_id_)
          : nullptr;
  if (!texture) {
    TRACE_EVENT_INSTANT0("flutter", "null texture");
    return;
  }
  DlPaint paint;
  // Set AA to false to preserve historical behavior. See
  // https://github.com/flutter/flutter/pull/193939
  paint.setAntiAlias(false);
  Texture::PaintContext ctx{
      .canvas = context.canvas,
      .gr_context = context.gr_context,
      .aiks_context = context.aiks_context,
      .paint = context.state_stack.fill(paint),
  };
  texture->Paint(ctx, paint_bounds(), freeze_, sampling_);
}

}  // namespace flutter
