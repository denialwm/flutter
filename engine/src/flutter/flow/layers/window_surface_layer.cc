// Copyright 2013 The Flutter Authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.
#include "flutter/flow/layers/window_surface_layer.h"

#include <algorithm>
#include <cmath>

#include "flutter/common/graphics/texture.h"
#include "flutter/display_list/effects/image_filters/dl_blur_image_filter.h"
#include "flutter/display_list/effects/image_filters/dl_glass_image_filter.h"
namespace flutter {
namespace {

bool IsPlanarMatrix(const DlMatrix& m) {
  return m.m[2] == 0 && m.m[6] == 0 && m.m[8] == 0 && m.m[9] == 0 &&
         m.m[10] == 1 && m.m[11] == 0 && m.m[14] == 0;
}

bool IsDirectStagecraftBackdrop(const DlImageFilter* filter) {
  if (!filter) {
    return false;
  }
  if (const DlBlurImageFilter* blur = filter->asBlur()) {
    return !blur->bounds().has_value() &&
           blur->tile_mode() == DlTileMode::kClamp &&
           blur->backdrop_alpha_threshold() < 0.0f;
  }
  if (const DlGlassImageFilter* glass = filter->asGlass()) {
    return glass->backdrop_alpha_threshold() < 0.0f;
  }
  return false;
}

void ApplyWindowContentClip(LayerStateStack::MutatorContext& state,
                            const DlWindowSurfaceFilter::Style& style) {
  if (style.radius > 0) {
    state.clipRRect(DlRoundRect::MakeRectXY(style.content_bounds, style.radius,
                                            style.radius),
                    true);
  } else {
    state.clipRect(style.content_bounds, false);
  }
}

// Проверяет выравнивание всех четырёх рёбер прямоугольника по целым
// физическим пикселям с допуском на погрешность float (например, 3391.9998f).
bool IsPixelAlignedRect(const DlRect& rect) {
  auto is_aligned = [](DlScalar v) {
    return std::isfinite(v) && std::fabs(v - std::round(v)) <= 1e-3f;
  };
  return is_aligned(rect.GetLeft()) && is_aligned(rect.GetTop()) &&
         is_aligned(rect.GetRight()) && is_aligned(rect.GetBottom());
}

// Проверяет, есть ли среди внешних мутаторов клип, полностью лежащий внутри
// content_bounds: любой непустой ClipRRect (включая нулевой радиус, как у
// PosedWindow при свайпе и пружинном перелёте) либо непустой ClipRect,
// выровненный по целым физическим пикселям экрана (OverflowBox + ClipRect и
// корневой вьюпорт).
bool HasOuterClipInside(const MutatorsStack& mutators,
                        const DlRect& content_bounds,
                        const DlMatrix& root_matrix) {
  if (content_bounds.IsEmpty()) {
    return false;
  }
  DlMatrix mutator_total;
  for (auto it = mutators.Begin(); it != mutators.End(); ++it) {
    if ((*it)->GetType() == MutatorType::kTransform) {
      mutator_total = mutator_total * (*it)->GetMatrix();
    }
  }
  if (!mutator_total.IsTranslationScaleOnly()) {
    return false;
  }
  const bool has_root_prefix =
      root_matrix.IsTranslationScaleOnly() && mutator_total.IsInvertible();
  const DlMatrix root_prefix =
      has_root_prefix ? root_matrix * mutator_total.Invert() : DlMatrix();
  const DlRect content_root = content_bounds.TransformBounds(mutator_total);
  constexpr DlScalar kSlack = 1e-2f;
  auto inside_content = [&](const DlRect& clip_root) {
    return clip_root.GetLeft() >= content_root.GetLeft() - kSlack &&
           clip_root.GetTop() >= content_root.GetTop() - kSlack &&
           clip_root.GetRight() <= content_root.GetRight() + kSlack &&
           clip_root.GetBottom() <= content_root.GetBottom() + kSlack;
  };
  DlMatrix current;
  for (auto it = mutators.Begin(); it != mutators.End(); ++it) {
    const auto& mutator = *it;
    if (mutator->GetType() == MutatorType::kTransform) {
      current = current * mutator->GetMatrix();
    } else if (mutator->GetType() == MutatorType::kClipRRect &&
               current.IsTranslationScaleOnly()) {
      const DlRoundRect& rrect = mutator->GetRRect();
      if (rrect.IsEmpty()) {
        continue;
      }
      if (inside_content(rrect.GetBounds().TransformBounds(current))) {
        return true;
      }
    } else if (mutator->GetType() == MutatorType::kClipRect &&
               has_root_prefix && current.IsTranslationScaleOnly()) {
      const DlRect& rect = mutator->GetRect();
      if (rect.IsEmpty()) {
        continue;
      }
      if (!inside_content(rect.TransformBounds(current))) {
        continue;
      }
      if (IsPixelAlignedRect(rect.TransformBounds(root_prefix * current))) {
        return true;
      }
    }
  }
  return false;
}

// При прозрачности одиночный прямой TextureLayer (или пустое окно) не может
// просвечивать сквозь соседние подслои, поэтому его безопасно затухать
// напрямую в Stagecraft без промежуточного слоя DlWindowSurfaceFilter.
bool IsSingleDirectTextureChild(const ContainerLayer& layer) {
  const auto& children = layer.layers();
  return children.empty() ||
         (children.size() == 1 && children[0]->as_texture_layer() != nullptr);
}

}  // namespace
WindowSurfaceLayer::WindowSurfaceLayer(DlWindowSurfaceFilter::Style style,
                                       std::shared_ptr<DlImageFilter> backdrop,
                                       int64_t texture_id,
                                       DlRect texture_bounds,
                                       DlMatrix texture_transform,
                                       DlImageSampling sampling,
                                       DlScalar surface_opacity)
    : style_(style),
      backdrop_(std::move(backdrop)),
      material_(std::make_shared<DlWindowSurfaceFilter>(style_,
                                                        backdrop_,
                                                        texture_id >= 0)),
      texture_id_(texture_id),
      texture_bounds_(texture_bounds),
      texture_transform_(texture_transform),
      sampling_(sampling),
      surface_opacity_(surface_opacity) {}
void WindowSurfaceLayer::Diff(DiffContext* context, const Layer* old_layer) {
  DiffContext::AutoSubtreeRestore subtree(context);
  const auto* prev = static_cast<const WindowSurfaceLayer*>(old_layer);
  const bool material_changed = !prev || NotEquals(backdrop_, prev->backdrop_);
  if (!context->IsSubtreeDirty() && prev &&
      (!(style_ == prev->style_) || material_changed ||
       texture_id_ != prev->texture_id_ ||
       texture_bounds_ != prev->texture_bounds_ ||
       texture_transform_ != prev->texture_transform_ ||
       sampling_ != prev->sampling_ ||
       surface_opacity_ != prev->surface_opacity_)) {
    context->MarkSubtreeDirty(context->GetOldLayerPaintRegion(prev));
  }
  context->AddLayerBounds(style_.bounds.Expand(1));
  if (backdrop_) {
    // Match Canvas's material scope, not the outer frame or its AA fringe.
    const auto mapped = context->MapRect(style_.content_bounds);
    const auto target = DlIRect::RoundOut(mapped);
    const bool compatible = prev && prev->cache_prepared_ &&
                            !material_changed &&
                            target == prev->cache_target_ &&
                            context->GetMatrix() == prev->cache_matrix_;
    if (compatible) {
      cache_ = prev->cache_;
    }
    cache_ = context->RegisterBackdropFilterCache(std::nullopt,
                                                  std::move(cache_), target);
    if (!compatible || context->BackdropInputIsDirty(target)) {
      cache_->Invalidate();
    }
    cache_target_ = target;
    cache_matrix_ = context->GetMatrix();
    cache_prepared_ = true;
    context->AddReadbackRegion(target, target, cache_, mapped);
  }
  if (texture_id_ >= 0) {
    // Past the window's own checks, a clean subtree damaged here changed only
    // through the client's buffer.
    DiffContext::AutoTextureDamageScope texture_damage(
        context, !context->IsSubtreeDirty());
    context->MarkSubtreeHasTextureLayer();
    // The texture's unit rect as Paint draws it: into texture_bounds_, after
    // texture_transform_.
    const DlMatrix unit_to_local =
        texture_transform_ *
        DlMatrix::MakeTranslateScale(
            {texture_bounds_.GetWidth(), texture_bounds_.GetHeight(), 1},
            {texture_bounds_.GetLeft(), texture_bounds_.GetTop(), 0});
    // Only what the client changed, where it said; else the whole window.
    if (!context->IsSubtreeDirty() && context->IsTextureDirty(texture_id_) &&
        !context->AddTextureDamage(texture_id_, unit_to_local,
                                   context->GetOldLayerPaintRegion(prev))) {
      context->MarkSubtreeDirty(context->GetOldLayerPaintRegion(prev));
    }
    DiffContext::AutoSubtreeRestore client(context);
    context->PushCullRect(style_.content_bounds);
    context->AddTextureLayerBounds(style_.content_bounds);
    context->CacheTexturePaintRegion(
        texture_id_, context->CurrentSubtreeRegion(), unit_to_local);
  } else {
    context->PushCullRect(style_.content_bounds);
    DiffChildren(context, prev);
  }
  context->SetLayerPaintRegion(this, context->CurrentSubtreeRegion());
}
void WindowSurfaceLayer::Preroll(PrerollContext* context) {
  denial_cut_ = -1;
  denial_end_cut_ = -1;
  plain_composed_window_ = false;
  direct_backdrop_window_ = false;
  outer_clipped_window_ = false;
  if (context->view_embedder &&
      context->view_embedder->DenialLayeredComposition()) {
    MutatorsStack mutators;
    context->state_stack.fill(&mutators);
    const DlMatrix matrix = context->state_stack.matrix();
    const bool no_frame = style_.frame_color.isTransparent() ||
                          style_.bounds == style_.content_bounds;
    const bool opaque_group =
        std::none_of(mutators.Begin(), mutators.End(), [](const auto& mutator) {
          return mutator->GetType() == MutatorType::kOpacity &&
                 mutator->GetAlpha() < 255;
        });
    const bool outer_clip =
        style_.radius <= 0 && matrix.IsTranslationScaleOnly() &&
        HasOuterClipInside(mutators, style_.content_bounds, matrix);
    // Скруглённый ClipRRect в Stagecraft сглаживается аналитически на всех
    // сторонах, а прямоугольник без скругления точен на целых физических
    // пикселях (с допуском на погрешность float) либо под внешним клипом
    // внутри content_bounds.
    const bool clean_clip =
        style_.radius > 0 || outer_clip ||
        (matrix.IsTranslationScaleOnly() &&
         IsPixelAlignedRect(style_.content_bounds.TransformBounds(matrix)));
    if (texture_id_ < 0 && no_frame && IsPlanarMatrix(matrix) && clean_clip) {
      if (!backdrop_ && (opaque_group || IsSingleDirectTextureChild(*this))) {
        plain_composed_window_ = true;
        outer_clipped_window_ = outer_clip;
        auto clip = context->state_stack.save();
        if (!outer_clipped_window_) {
          ApplyWindowContentClip(clip, style_);
        }
        DlRect child_bounds;
        PrerollChildren(context, &child_bounds);
        set_paint_bounds(style_.bounds.Expand(1));
        context->renderable_state_flags =
            LayerStateStack::kCallerCanApplyOpacity;
        return;
      }
      if (opaque_group && backdrop_ && !style_.material_bounds.has_value() &&
          IsDirectStagecraftBackdrop(backdrop_.get())) {
        // Мобильные многослойные окна с фоном без порога альфы передаём в
        // Stagecraft напрямую как материал стекла/размытия под скруглённым
        // clip.
        direct_backdrop_window_ = true;
        outer_clipped_window_ = outer_clip;
        context->has_texture_layer = true;
        auto clip = context->state_stack.save();
        if (!outer_clipped_window_) {
          ApplyWindowContentClip(clip, style_);
        }
        MutatorsStack clipped_mutators;
        context->state_stack.fill(&clipped_mutators);
        DenialCutEntry entry;
        entry.kind = DenialCutEntry::Kind::kMaterialBegin;
        entry.filter = backdrop_;
        entry.bounds = style_.content_bounds;
        entry.blend_mode = DlBlendMode::kSrc;
        if (cache_prepared_) {
          entry.backdrop_cache = cache_;
        }
        denial_cut_ = context->view_embedder->DenialRegisterCut(
            std::make_unique<EmbeddedViewParams>(
                context->state_stack.matrix(), style_.content_bounds.GetSize(),
                clipped_mutators),
            std::move(entry));
        DlRect child_bounds;
        PrerollChildren(context, &child_bounds);
        DenialCutEntry end;
        end.kind = DenialCutEntry::Kind::kMaterialEnd;
        end.begin_cut = denial_cut_;
        MutatorsStack end_mutators;
        context->state_stack.fill(&end_mutators);
        denial_end_cut_ = context->view_embedder->DenialRegisterCut(
            std::make_unique<EmbeddedViewParams>(
                context->state_stack.matrix(), style_.content_bounds.GetSize(),
                end_mutators),
            std::move(end));
        set_paint_bounds(style_.bounds.Expand(1));
        context->renderable_state_flags =
            LayerStateStack::kCallerCanApplyOpacity;
        return;
      }
    }
    // The material reads the composed scene below this window, so the window
    // is a cut: the embedder composes it after the slice recorded so far.
    context->has_texture_layer = true;
    DenialCutEntry entry;
    entry.window = material_;
    entry.window_bounds = style_.bounds;
    entry.content_bounds = style_.content_bounds;
    if (cache_prepared_) {
      entry.backdrop_cache = cache_;
    }
    if (texture_id_ >= 0) {
      entry.kind = DenialCutEntry::Kind::kWindowSurface;
      entry.texture_id = texture_id_;
      entry.texture_bounds = texture_bounds_;
      entry.texture_transform = texture_transform_;
      entry.sampling = sampling_;
      entry.surface_opacity = surface_opacity_;
    } else {
      entry.kind = DenialCutEntry::Kind::kMaterialBegin;
      entry.filter = material_;
      entry.bounds = style_.bounds;
      entry.blend_mode = DlBlendMode::kSrc;
      entry.content_clip = style_.content_bounds;
    }
    denial_cut_ = context->view_embedder->DenialRegisterCut(
        std::make_unique<EmbeddedViewParams>(context->state_stack.matrix(),
                                             style_.bounds.GetSize(), mutators),
        std::move(entry));
    if (texture_id_ < 0) {
      auto clip = context->state_stack.save();
      clip.clipRect(style_.content_bounds, false);
      DlRect child_bounds;
      PrerollChildren(context, &child_bounds);
      DenialCutEntry end;
      end.kind = DenialCutEntry::Kind::kMaterialEnd;
      end.begin_cut = denial_cut_;
      MutatorsStack end_mutators;
      context->state_stack.fill(&end_mutators);
      denial_end_cut_ = context->view_embedder->DenialRegisterCut(
          std::make_unique<EmbeddedViewParams>(context->state_stack.matrix(),
                                               style_.bounds.GetSize(),
                                               end_mutators),
          std::move(end));
    }
    set_paint_bounds(style_.bounds.Expand(1));
    context->renderable_state_flags = LayerStateStack::kCallerCanApplyOpacity;
    return;
  }
  auto saved =
      Layer::AutoPrerollSaveLayerState::Create(context, true, bool{backdrop_});
  if (texture_id_ >= 0) {
    context->has_texture_layer = true;
  } else {
    auto clip = context->state_stack.save();
    clip.clipRect(style_.content_bounds, false);
    DlRect child_bounds;
    PrerollChildren(context, &child_bounds);
  }
  set_paint_bounds(style_.bounds.Expand(1));
  context->renderable_state_flags = LayerStateStack::kCallerCanApplyOpacity;
}
static void DenialContinueInSlice(PaintContext& context, int64_t cut) {
  DlCanvas* canvas = context.view_embedder->CompositeEmbeddedView(cut);
  context.canvas = canvas;
  context.state_stack.set_delegate(canvas);
}
void WindowSurfaceLayer::Paint(PaintContext& context) const {
  FML_DCHECK(needs_painting(context));
  if (denial_cut_ >= 0 && context.view_embedder) {
    DenialContinueInSlice(context, denial_cut_);
    if (texture_id_ < 0) {
      {
        auto state = context.state_stack.save();
        if (direct_backdrop_window_) {
          if (!outer_clipped_window_) {
            ApplyWindowContentClip(state, style_);
          }
        } else {
          state.clipRect(style_.content_bounds, false);
        }
        PaintChildren(context);
      }
      DenialContinueInSlice(context, denial_end_cut_);
    }
    return;
  }
  const auto token =
      cache_prepared_ ? std::make_optional(cache_->token()) : std::nullopt;
  auto applied = context.state_stack.applyState(
      paint_bounds(), LayerStateStack::kCallerCanApplyOpacity);
  if (texture_id_ >= 0) {
    DlPaint paint;
    context.state_stack.fill(paint);
    auto texture = context.texture_registry
                       ? context.texture_registry->GetTexture(texture_id_)
                       : nullptr;
    if (texture) {
      Texture::PaintContext ctx{context.canvas, context.gr_context,
                                context.aiks_context, &paint};
      texture->PaintWindow(ctx, texture_bounds_, texture_transform_, *material_,
                           token, sampling_, surface_opacity_);
    } else {
      paint.setBlendMode(DlBlendMode::kSrc);
      context.canvas->SaveLayer(style_.bounds, &paint, material_.get(), token);
      context.canvas->Restore();
    }
  } else {
    auto state = context.state_stack.save();
    if (plain_composed_window_) {
      if (!outer_clipped_window_) {
        ApplyWindowContentClip(state, style_);
      }
    } else {
      state.applyBackdropFilter(paint_bounds(), material_, DlBlendMode::kSrc,
                                token);
      state.clipRect(style_.content_bounds, false);
    }
    PaintChildren(context);
  }
}
}  // namespace flutter
