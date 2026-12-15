// Copyright 2013 The Flutter Authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "impeller/display_list/image_filter.h"
#include "impeller/display_list/dl_image_impeller.h"

#include <optional>

#include "flutter/display_list/effects/dl_color_sources.h"
#include "flutter/display_list/effects/dl_image_filters.h"
#include "fml/logging.h"
#include "impeller/display_list/color_filter.h"
#include "impeller/display_list/skia_conversions.h"
#include "impeller/entity/contents/filters/color_filter_contents.h"
#include "impeller/entity/contents/filters/filter_contents.h"
#include "impeller/entity/contents/filters/gaussian_blur_filter_contents.h"
#include "impeller/entity/contents/filters/glass_filter_contents.h"
#include "impeller/entity/contents/filters/inputs/filter_input.h"
#include "impeller/entity/contents/texture_contents.h"
#include "impeller/renderer/context.h"

namespace impeller {

std::optional<Snapshot> CropWindowBackdrop(
    const ContentContext& renderer,
    const std::shared_ptr<Texture>& texture,
    const Rect& window_bounds) {
  const auto intersection =
      Rect::RoundOut(window_bounds)
          .Intersection(Rect::MakeSize(texture->GetSize()));
  if (!intersection || intersection->IsEmpty()) {
    return std::nullopt;
  }
  const Rect bounds = *intersection;
  auto commands = renderer.GetContext()->CreateCommandBuffer();
  if (!commands) {
    return std::nullopt;
  }
  auto target = renderer.MakeSubpass(
      "Denial Window Backdrop Source", ISize::Ceil(bounds.GetSize()), commands,
      [&](const ContentContext& context, RenderPass& pass) {
        auto contents =
            TextureContents::MakeRect(Rect::MakeSize(bounds.GetSize()));
        contents->SetTexture(texture);
        contents->SetSourceRect(bounds);
        contents->SetStencilEnabled(false);
        Entity copy;
        copy.SetContents(std::move(contents));
        copy.SetBlendMode(BlendMode::kSrc);
        return copy.Render(context, pass);
      },
      /*msaa_enabled=*/false, /*depth_stencil_enabled=*/false);
  if (!target.ok() ||
      !renderer.GetContext()->EnqueueCommandBuffer(std::move(commands))) {
    return std::nullopt;
  }
  return Snapshot{
      .texture = target.value().GetRenderTargetTexture(),
      .transform = Matrix::MakeTranslation(bounds.GetOrigin()),
  };
}

std::shared_ptr<FilterContents> WrapInput(ContentContext& renderer,
                                          const flutter::DlImageFilter* filter,
                                          const FilterInput::Ref& input) {
  FML_DCHECK(filter);

  switch (filter->type()) {
    case flutter::DlImageFilterType::kWindowSurface:
      FML_LOG(FATAL) << "WindowSurface must be consumed by Canvas::SaveLayer";
      return nullptr;
    case flutter::DlImageFilterType::kBlur: {
      auto blur_filter = filter->asBlur();
      FML_DCHECK(blur_filter);

      return FilterContents::MakeGaussianBlur(
          input,                                                    //
          Sigma(blur_filter->sigma_x()),                            //
          Sigma(blur_filter->sigma_y()),                            //
          static_cast<Entity::TileMode>(blur_filter->tile_mode()),  //
          blur_filter->bounds(),                                    //
          FilterContents::BlurStyle::kNormal,                       //
          nullptr,                                                  //
          blur_filter->downsample_scale()                           //
      );
    }
    case flutter::DlImageFilterType::kGlass: {
      const flutter::DlGlassImageFilter* glass_filter = filter->asGlass();
      FML_DCHECK(glass_filter);
      // Restrict work with the outer material's coverage hint, but keep the
      // frost convolution unbounded. This is the same proven clamp path used
      // by Denial's ordinary backdrop blur and preserves a valid blur halo for
      // refraction at the shape edge.
      FilterInput::Ref frost_input = input;
      std::shared_ptr<GaussianBlurFilterContents> frost;
      if (GlassFrostNeedsBlur(glass_filter->sigma_x(),
                              glass_filter->sigma_y())) {
        // MakeGaussianBlur always creates a GaussianBlurFilterContents.
        frost = std::static_pointer_cast<GaussianBlurFilterContents>(
            FilterContents::MakeGaussianBlur(
                input, Sigma(glass_filter->sigma_x()),
                Sigma(glass_filter->sigma_y()), Entity::TileMode::kClamp,
                std::nullopt, FilterContents::BlurStyle::kNormal, nullptr,
                glass_filter->downsample_scale()));
        frost_input = FilterInput::Make(std::shared_ptr<FilterContents>(frost));
      }
      const flutter::DlColor tint = glass_filter->tint();
      auto glass = std::make_shared<GlassFilterContents>(
          glass_filter->shape(), glass_filter->thickness(),
          glass_filter->refraction(), glass_filter->dispersion(),
          glass_filter->saturation(),
          Color(tint.getRedF(), tint.getGreenF(), tint.getBlueF(),
                tint.getAlphaF()),
          glass_filter->tint_strength(), glass_filter->brightness(),
          glass_filter->light_angle(), glass_filter->light_intensity(),
          glass_filter->edge_strength(), glass_filter->bevel_width_scale(),
          glass_filter->refraction_depth_scale(), glass_filter->rim_width(),
          glass_filter->rim_falloff(), glass_filter->opposite_light_strength());
      glass->SetInputs({input, std::move(frost_input)});
      glass->SetFrost(std::move(frost));
      return glass;
    }
    case flutter::DlImageFilterType::kDilate: {
      auto dilate_filter = filter->asDilate();
      FML_DCHECK(dilate_filter);

      return FilterContents::MakeMorphology(
          input,                              //
          Radius(dilate_filter->radius_x()),  //
          Radius(dilate_filter->radius_y()),  //
          FilterContents::MorphType::kDilate  //
      );
    }
    case flutter::DlImageFilterType::kErode: {
      auto erode_filter = filter->asErode();
      FML_DCHECK(erode_filter);

      return FilterContents::MakeMorphology(
          input,                             //
          Radius(erode_filter->radius_x()),  //
          Radius(erode_filter->radius_y()),  //
          FilterContents::MorphType::kErode  //
      );
    }
    case flutter::DlImageFilterType::kMatrix: {
      auto matrix_filter = filter->asMatrix();
      FML_DCHECK(matrix_filter);

      auto matrix = matrix_filter->matrix();
      auto desc =
          skia_conversions::ToSamplerDescriptor(matrix_filter->sampling());
      return FilterContents::MakeMatrixFilter(input, matrix, desc);
    }
    case flutter::DlImageFilterType::kLocalMatrix: {
      auto matrix_filter = filter->asLocalMatrix();
      FML_DCHECK(matrix_filter);
      FML_DCHECK(matrix_filter->image_filter());

      auto matrix = matrix_filter->matrix();
      return FilterContents::MakeLocalMatrixFilter(
          FilterInput::Make(
              WrapInput(renderer, matrix_filter->image_filter().get(), input)),
          matrix);
    }
    case flutter::DlImageFilterType::kColorFilter: {
      auto image_color_filter = filter->asColorFilter();
      FML_DCHECK(image_color_filter);
      auto color_filter = image_color_filter->color_filter();
      FML_DCHECK(color_filter);

      // When color filters are used as image filters, set the color filter's
      // "absorb opacity" flag to false. For image filters, the snapshot
      // opacity needs to be deferred until the result of the filter chain is
      // being blended with the layer.
      return WrapWithGPUColorFilter(color_filter.get(), input,
                                    ColorFilterContents::AbsorbOpacity::kNo);
    }
    case flutter::DlImageFilterType::kCompose: {
      auto compose = filter->asCompose();
      FML_DCHECK(compose);

      auto outer_dl_filter = compose->outer();
      auto inner_dl_filter = compose->inner();
      if (!outer_dl_filter) {
        return WrapInput(renderer, inner_dl_filter.get(), input);
      }
      if (!inner_dl_filter) {
        return WrapInput(renderer, outer_dl_filter.get(), input);
      }
      FML_DCHECK(outer_dl_filter && inner_dl_filter);

      return WrapInput(
          renderer, outer_dl_filter.get(),
          FilterInput::Make(WrapInput(renderer, inner_dl_filter.get(), input)));
    }
    case flutter::DlImageFilterType::kRuntimeEffect: {
      const flutter::DlRuntimeEffectImageFilter* runtime_filter =
          filter->asRuntimeEffectFilter();
      FML_DCHECK(runtime_filter);
      std::shared_ptr<impeller::RuntimeStage> runtime_stage =
          runtime_filter->runtime_effect()->runtime_stage();

      std::vector<RuntimeEffectContents::TextureInput> texture_inputs;
      bool is_first = true;
      for (const std::shared_ptr<flutter::DlColorSource>& sampler :
           runtime_filter->samplers()) {
        if (is_first) {
          is_first = false;
          // The first sampler is always the image filter input.
          texture_inputs.push_back(
              {.sampler_descriptor = skia_conversions::ToSamplerDescriptor(
                   runtime_filter->input_sampling()),
               .texture = nullptr});
          continue;
        }
        if (sampler == nullptr) {
          return nullptr;
        }
        auto* image = sampler->asImage();
        if (!image) {
          return nullptr;
        }
        std::shared_ptr<impeller::Texture> texture =
            image->image()->asImpellerImage()->GetCachedTexture(renderer);
        FML_DCHECK(texture);
        texture_inputs.push_back({
            .sampler_descriptor =
                skia_conversions::ToSamplerDescriptor(image->sampling()),
            .texture = std::move(texture),
        });
      }
      return FilterContents::MakeRuntimeEffect(input, std::move(runtime_stage),
                                               runtime_filter->uniform_data(),
                                               std::move(texture_inputs));
    }
  }
  FML_UNREACHABLE();
}

}  // namespace impeller
