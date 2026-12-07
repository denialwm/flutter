// Copyright 2013 The Flutter Authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "flutter/flow/layers/window_surface_layer.h"

#include "flutter/display_list/effects/image_filters/dl_blur_image_filter.h"
#include "flutter/display_list/effects/image_filters/dl_glass_image_filter.h"
#include "flutter/flow/layers/opacity_layer.h"
#include "flutter/flow/layers/texture_layer.h"
#include "flutter/flow/testing/mock_embedder.h"
#include "gtest/gtest.h"
#include "third_party/skia/include/core/SkColorSpace.h"

namespace flutter::testing {
namespace {

class LayeredViewEmbedder : public MockViewEmbedder {
 public:
  bool DenialLayeredComposition() const override { return true; }

  int64_t DenialRegisterCut(std::unique_ptr<EmbeddedViewParams> params,
                            DenialCutEntry entry) override {
    cuts.push_back(entry.kind);
    filters.push_back(entry.filter);
    mutators.push_back(params ? params->mutatorsStack() : MutatorsStack());
    return cuts.size() - 1;
  }

  std::vector<DenialCutEntry::Kind> cuts;
  std::vector<std::shared_ptr<DlImageFilter>> filters;
  std::vector<MutatorsStack> mutators;
};

TEST(WindowSurfaceLayerTest, ComposedWindowFadesAsAGroup) {
  const auto bounds = DlRect::MakeWH(120, 100);
  auto window = std::make_shared<WindowSurfaceLayer>(
      DlWindowSurfaceFilter::Style{.bounds = bounds, .content_bounds = bounds},
      nullptr, -1, DlRect(), DlMatrix(), DlImageSampling::kLinear, 1.0f);
  window->Add(std::make_shared<TextureLayer>(DlPoint(), bounds.GetSize(), 1,
                                             false, DlImageSampling::kLinear));
  window->Add(std::make_shared<TextureLayer>(DlPoint(20, 20), DlSize(60, 50), 2,
                                             false, DlImageSampling::kLinear));

  using Kind = DenialCutEntry::Kind;
  LayeredViewEmbedder embedder;
  LayerStateStack state_stack;
  state_stack.set_preroll_delegate(kGiantRect, DlMatrix());
  FixedRefreshRateStopwatch stopwatch;
  PrerollContext preroll_context{
      .view_embedder = &embedder,
      .state_stack = state_stack,
      .raster_time = stopwatch,
      .ui_time = stopwatch,
  };
  window->Preroll(&preroll_context);
  EXPECT_EQ(embedder.cuts, (std::vector{Kind::kTexture, Kind::kTexture}));

  embedder.cuts.clear();
  OpacityLayer fade(128, DlPoint());
  fade.Add(window);
  fade.Preroll(&preroll_context);
  EXPECT_EQ(embedder.cuts, (std::vector{Kind::kMaterialBegin, Kind::kTexture,
                                        Kind::kTexture, Kind::kMaterialEnd}));

  embedder.cuts.clear();
  auto offset = state_stack.save();
  offset.translate(0.25f, 0);
  window->Preroll(&preroll_context);
  EXPECT_EQ(embedder.cuts, (std::vector{Kind::kMaterialBegin, Kind::kTexture,
                                        Kind::kTexture, Kind::kMaterialEnd}));
}

TEST(WindowSurfaceLayerTest,
     RoundedAndDirectBackdropComposedWindowsStayInStagecraft) {
  const auto bounds = DlRect::MakeWH(120, 100);
  using Kind = DenialCutEntry::Kind;
  LayeredViewEmbedder embedder;
  LayerStateStack state_stack;
  state_stack.set_preroll_delegate(kGiantRect, DlMatrix());
  FixedRefreshRateStopwatch stopwatch;
  PrerollContext preroll_context{
      .view_embedder = &embedder,
      .state_stack = state_stack,
      .raster_time = stopwatch,
      .ui_time = stopwatch,
  };

  // Скруглённое многослойное окно без фона даже на дробных координатах не
  // открывает material-срез с DlWindowSurfaceFilter.
  auto rounded = std::make_shared<WindowSurfaceLayer>(
      DlWindowSurfaceFilter::Style{
          .bounds = bounds, .content_bounds = bounds, .radius = 16.0f},
      nullptr, -1, DlRect(), DlMatrix(), DlImageSampling::kLinear, 1.0f);
  rounded->Add(std::make_shared<TextureLayer>(DlPoint(), bounds.GetSize(), 1,
                                              false, DlImageSampling::kLinear));
  rounded->Add(std::make_shared<TextureLayer>(
      DlPoint(10, 10), DlSize(40, 40), 2, false, DlImageSampling::kLinear));
  {
    auto offset = state_stack.save();
    offset.translate(0.25f, 0.5f);
    rounded->Preroll(&preroll_context);
  }
  EXPECT_EQ(embedder.cuts, (std::vector{Kind::kTexture, Kind::kTexture}));

  // Скруглённое многослойное окно со стеклом без порога альфы передаёт в
  // Stagecraft сам DlGlassImageFilter, а не DlWindowSurfaceFilter.
  embedder.cuts.clear();
  embedder.filters.clear();
  auto glass = DlGlassImageFilter::Make(
      12.0f, 12.0f, DlRoundRect::MakeRectXY(bounds, 16.0f, 16.0f), 1.0f, 20.0f,
      0.4f, 0.0f, 1.0f, DlColor::kWhite(), 0.0f, 0.0f, 0.8f, 1.0f, 1.0f, -1.0f,
      false);
  auto glass_window = std::make_shared<WindowSurfaceLayer>(
      DlWindowSurfaceFilter::Style{
          .bounds = bounds, .content_bounds = bounds, .radius = 16.0f},
      glass, -1, DlRect(), DlMatrix(), DlImageSampling::kLinear, 1.0f);
  glass_window->Add(std::make_shared<TextureLayer>(
      DlPoint(), bounds.GetSize(), 1, false, DlImageSampling::kLinear));
  glass_window->Preroll(&preroll_context);
  EXPECT_EQ(embedder.cuts, (std::vector{Kind::kMaterialBegin, Kind::kTexture,
                                        Kind::kMaterialEnd}));
  ASSERT_FALSE(embedder.filters.empty());
  ASSERT_NE(embedder.filters[0], nullptr);
  EXPECT_NE(embedder.filters[0]->asGlass(), nullptr);
  EXPECT_EQ(embedder.filters[0]->asWindowSurface(), nullptr);

  // Фон с порогом альфы остаётся на DlWindowSurfaceFilter (desktop threshold).
  embedder.cuts.clear();
  embedder.filters.clear();
  auto threshold_blur = std::make_shared<DlBlurImageFilter>(
      10.0f, 10.0f, DlTileMode::kClamp, std::nullopt, 1.0f, 0.5f, false);
  auto desktop_window = std::make_shared<WindowSurfaceLayer>(
      DlWindowSurfaceFilter::Style{
          .bounds = bounds, .content_bounds = bounds, .radius = 12.0f},
      threshold_blur, -1, DlRect(), DlMatrix(), DlImageSampling::kLinear, 1.0f);
  desktop_window->Add(std::make_shared<TextureLayer>(
      DlPoint(), bounds.GetSize(), 1, false, DlImageSampling::kLinear));
  desktop_window->Preroll(&preroll_context);
  EXPECT_EQ(embedder.cuts, (std::vector{Kind::kMaterialBegin, Kind::kTexture,
                                        Kind::kMaterialEnd}));
  ASSERT_FALSE(embedder.filters.empty());
  ASSERT_NE(embedder.filters[0], nullptr);
  EXPECT_NE(embedder.filters[0]->asWindowSurface(), nullptr);
}

TEST(WindowSurfaceLayerTest, PosedWindowOuterRoundedClipStaysInStagecraft) {
  const auto bounds = DlRect::MakeWH(1696, 1200);
  using Kind = DenialCutEntry::Kind;
  LayeredViewEmbedder embedder;
  LayerStateStack state_stack;
  state_stack.set_preroll_delegate(kGiantRect,
                                   DlMatrix::MakeScale({2.0f, 2.0f, 1.0f}));
  FixedRefreshRateStopwatch stopwatch;
  PrerollContext preroll_context{
      .view_embedder = &embedder,
      .state_stack = state_stack,
      .raster_time = stopwatch,
      .ui_time = stopwatch,
  };

  auto unrounded = std::make_shared<WindowSurfaceLayer>(
      DlWindowSurfaceFilter::Style{.bounds = bounds, .content_bounds = bounds},
      nullptr, -1, DlRect(), DlMatrix(), DlImageSampling::kLinear, 1.0f);
  unrounded->Add(std::make_shared<TextureLayer>(
      DlPoint(), bounds.GetSize(), 1, false, DlImageSampling::kLinear));
  unrounded->Add(std::make_shared<TextureLayer>(
      DlPoint(0, 48), DlSize(1696, 1152), 2, false, DlImageSampling::kLinear));

  // Сценарий PosedWindow: внешний скруглённый ClipRRect + дробный scale/offset,
  // при котором content_bounds целиком накрывает карточку.
  const auto pose_rect = DlRect::MakeXYWH(213.4f, 180.7f, 1017.6f, 720.0f);
  {
    auto outer = state_stack.save();
    outer.clipRRect(DlRoundRect::MakeRectXY(pose_rect, 28.0f, 28.0f), true);
    const DlScalar scale = pose_rect.GetHeight() / bounds.GetHeight();
    const DlScalar left =
        pose_rect.GetLeft() +
        (pose_rect.GetWidth() - bounds.GetWidth() * scale) * 0.5f;
    outer.transform(DlMatrix::MakeTranslateScale(
        {scale, scale, 1.0f}, {left, pose_rect.GetTop(), 0.0f}));
    unrounded->Preroll(&preroll_context);
  }
  EXPECT_EQ(embedder.cuts, (std::vector{Kind::kTexture, Kind::kTexture}));

  // То же со стеклом без порога альфы: Stagecraft получает DlGlassImageFilter.
  embedder.cuts.clear();
  embedder.filters.clear();
  auto glass = DlGlassImageFilter::Make(
      12.0f, 12.0f, DlRoundRect::MakeRect(bounds), 1.0f, 20.0f, 0.4f, 0.0f,
      1.0f, DlColor::kWhite(), 0.0f, 0.0f, 0.8f, 1.0f, 1.0f, -1.0f, false);
  auto glass_unrounded = std::make_shared<WindowSurfaceLayer>(
      DlWindowSurfaceFilter::Style{.bounds = bounds, .content_bounds = bounds},
      glass, -1, DlRect(), DlMatrix(), DlImageSampling::kLinear, 1.0f);
  glass_unrounded->Add(std::make_shared<TextureLayer>(
      DlPoint(), bounds.GetSize(), 1, false, DlImageSampling::kLinear));
  {
    auto outer = state_stack.save();
    outer.clipRRect(DlRoundRect::MakeRectXY(pose_rect, 28.0f, 28.0f), true);
    const DlScalar scale = pose_rect.GetHeight() / bounds.GetHeight();
    const DlScalar left =
        pose_rect.GetLeft() +
        (pose_rect.GetWidth() - bounds.GetWidth() * scale) * 0.5f;
    outer.transform(DlMatrix::MakeTranslateScale(
        {scale, scale, 1.0f}, {left, pose_rect.GetTop(), 0.0f}));
    glass_unrounded->Preroll(&preroll_context);
  }
  EXPECT_EQ(embedder.cuts, (std::vector{Kind::kMaterialBegin, Kind::kTexture,
                                        Kind::kMaterialEnd}));
  ASSERT_FALSE(embedder.filters.empty());
  ASSERT_NE(embedder.filters[0], nullptr);
  EXPECT_NE(embedder.filters[0]->asGlass(), nullptr);
  EXPECT_EQ(embedder.filters[0]->asWindowSurface(), nullptr);

  // Если внешний ClipRRect шире content_bounds, окно не должно терять AA своих
  // прямоугольных границ — остаётся на DlWindowSurfaceFilter.
  embedder.cuts.clear();
  {
    auto outer = state_stack.save();
    outer.clipRRect(
        DlRoundRect::MakeRectXY(DlRect::MakeWH(2000, 1500), 28.0f, 28.0f),
        true);
    outer.translate(10.25f, 10.5f);
    unrounded->Preroll(&preroll_context);
  }
  EXPECT_EQ(embedder.cuts, (std::vector{Kind::kMaterialBegin, Kind::kTexture,
                                        Kind::kTexture, Kind::kMaterialEnd}));
}

TEST(WindowSurfaceLayerTest, PosedWindowZeroRadiusOuterClipStaysInStagecraft) {
  const auto bounds = DlRect::MakeWH(1696, 1200);
  using Kind = DenialCutEntry::Kind;
  LayeredViewEmbedder embedder;
  LayerStateStack state_stack;
  state_stack.set_preroll_delegate(kGiantRect,
                                   DlMatrix::MakeScale({2.0f, 2.0f, 1.0f}));
  FixedRefreshRateStopwatch stopwatch;
  PrerollContext preroll_context{
      .view_embedder = &embedder,
      .state_stack = state_stack,
      .raster_time = stopwatch,
      .ui_time = stopwatch,
  };

  auto unrounded = std::make_shared<WindowSurfaceLayer>(
      DlWindowSurfaceFilter::Style{.bounds = bounds, .content_bounds = bounds},
      nullptr, -1, DlRect(), DlMatrix(), DlImageSampling::kLinear, 1.0f);
  unrounded->Add(std::make_shared<TextureLayer>(
      DlPoint(), bounds.GetSize(), 1, false, DlImageSampling::kLinear));
  unrounded->Add(std::make_shared<TextureLayer>(
      DlPoint(0, 48), DlSize(1696, 1152), 2, false, DlImageSampling::kLinear));

  // PosedWindow с switchRadius == 0 (нулевой радиус ClipRRect) при свайпе и
  // пружинном перелёте остаётся в Stagecraft без отката в material-срез.
  const auto pose_rect = DlRect::MakeXYWH(213.4f, 180.7f, 1017.6f, 720.0f);
  {
    auto outer = state_stack.save();
    outer.clipRRect(DlRoundRect::MakeRect(pose_rect), true);
    const DlScalar scale = pose_rect.GetHeight() / bounds.GetHeight();
    const DlScalar left =
        pose_rect.GetLeft() +
        (pose_rect.GetWidth() - bounds.GetWidth() * scale) * 0.5f;
    outer.transform(DlMatrix::MakeTranslateScale(
        {scale, scale, 1.0f}, {left, pose_rect.GetTop(), 0.0f}));
    unrounded->Preroll(&preroll_context);
  }
  EXPECT_EQ(embedder.cuts, (std::vector{Kind::kTexture, Kind::kTexture}));

  // То же со стеклом без порога альфы: Stagecraft получает DlGlassImageFilter.
  embedder.cuts.clear();
  embedder.filters.clear();
  auto glass = DlGlassImageFilter::Make(
      12.0f, 12.0f, DlRoundRect::MakeRect(bounds), 1.0f, 20.0f, 0.4f, 0.0f,
      1.0f, DlColor::kWhite(), 0.0f, 0.0f, 0.8f, 1.0f, 1.0f, -1.0f, false);
  auto glass_unrounded = std::make_shared<WindowSurfaceLayer>(
      DlWindowSurfaceFilter::Style{.bounds = bounds, .content_bounds = bounds},
      glass, -1, DlRect(), DlMatrix(), DlImageSampling::kLinear, 1.0f);
  glass_unrounded->Add(std::make_shared<TextureLayer>(
      DlPoint(), bounds.GetSize(), 1, false, DlImageSampling::kLinear));
  {
    auto outer = state_stack.save();
    outer.clipRRect(DlRoundRect::MakeRect(pose_rect), true);
    const DlScalar scale = pose_rect.GetHeight() / bounds.GetHeight();
    const DlScalar left =
        pose_rect.GetLeft() +
        (pose_rect.GetWidth() - bounds.GetWidth() * scale) * 0.5f;
    outer.transform(DlMatrix::MakeTranslateScale(
        {scale, scale, 1.0f}, {left, pose_rect.GetTop(), 0.0f}));
    glass_unrounded->Preroll(&preroll_context);
  }
  EXPECT_EQ(embedder.cuts, (std::vector{Kind::kMaterialBegin, Kind::kTexture,
                                        Kind::kMaterialEnd}));
  ASSERT_FALSE(embedder.filters.empty());
  ASSERT_NE(embedder.filters[0], nullptr);
  EXPECT_NE(embedder.filters[0]->asGlass(), nullptr);
  EXPECT_EQ(embedder.filters[0]->asWindowSurface(), nullptr);

  // Внешний ClipRRect нулевого радиуса шире content_bounds на дробных
  // координатах по-прежнему уходит в DlWindowSurfaceFilter.
  embedder.cuts.clear();
  {
    auto outer = state_stack.save();
    outer.clipRRect(DlRoundRect::MakeRect(DlRect::MakeWH(2000, 1500)), true);
    outer.translate(10.25f, 10.5f);
    unrounded->Preroll(&preroll_context);
  }
  EXPECT_EQ(embedder.cuts, (std::vector{Kind::kMaterialBegin, Kind::kTexture,
                                        Kind::kTexture, Kind::kMaterialEnd}));
}

TEST(WindowSurfaceLayerTest, OverflowBoxPixelAlignedClipRectStaysInStagecraft) {
  const auto bounds = DlRect::MakeWH(1697, 1200);
  using Kind = DenialCutEntry::Kind;
  LayeredViewEmbedder embedder;
  LayerStateStack state_stack;
  state_stack.set_preroll_delegate(kGiantRect,
                                   DlMatrix::MakeScale({2.0f, 2.0f, 1.0f}));
  FixedRefreshRateStopwatch stopwatch;
  PrerollContext preroll_context{
      .view_embedder = &embedder,
      .state_stack = state_stack,
      .raster_time = stopwatch,
      .ui_time = stopwatch,
  };

  auto unrounded = std::make_shared<WindowSurfaceLayer>(
      DlWindowSurfaceFilter::Style{.bounds = bounds, .content_bounds = bounds},
      nullptr, -1, DlRect(), DlMatrix(), DlImageSampling::kLinear, 1.0f);
  unrounded->Add(std::make_shared<TextureLayer>(
      DlPoint(), bounds.GetSize(), 1, false, DlImageSampling::kLinear));
  unrounded->Add(std::make_shared<TextureLayer>(
      DlPoint(0, 48), DlSize(1697, 1152), 2, false, DlImageSampling::kLinear));

  // WindowTextureRect: внешний ClipRect [0.5, 0, 1696.5, 1200] при DPR 2.0
  // попадает ровно в целые физические пиксели [1, 0, 3393, 2400], а сам слой
  // сдвинут на дробное смещение внутри OverflowBox.
  {
    auto outer = state_stack.save();
    outer.clipRect(DlRect::MakeXYWH(0.5f, 0.0f, 1696.0f, 1200.0f), false);
    outer.translate(0.15f, 0.0f);
    unrounded->Preroll(&preroll_context);
  }
  EXPECT_EQ(embedder.cuts, (std::vector{Kind::kTexture, Kind::kTexture}));

  // Внешний ClipRect, не выровненный по физическим пикселям (0.25 * 2 = 0.5),
  // должен уйти в DlWindowSurfaceFilter.
  embedder.cuts.clear();
  {
    auto outer = state_stack.save();
    outer.clipRect(DlRect::MakeXYWH(0.25f, 0.0f, 1696.0f, 1200.0f), false);
    outer.translate(0.1f, 0.0f);
    unrounded->Preroll(&preroll_context);
  }
  EXPECT_EQ(embedder.cuts, (std::vector{Kind::kMaterialBegin, Kind::kTexture,
                                        Kind::kTexture, Kind::kMaterialEnd}));

  // Выровненный внешний ClipRect шире content_bounds на дробном смещении не
  // подменяет границы окна и остаётся на DlWindowSurfaceFilter.
  embedder.cuts.clear();
  {
    auto outer = state_stack.save();
    outer.clipRect(DlRect::MakeWH(2000, 1500), false);
    outer.translate(10.15f, 10.0f);
    unrounded->Preroll(&preroll_context);
  }
  EXPECT_EQ(embedder.cuts, (std::vector{Kind::kMaterialBegin, Kind::kTexture,
                                        Kind::kTexture, Kind::kMaterialEnd}));
}

TEST(WindowSurfaceLayerTest, NearIntegralTransformStaysInStagecraft) {
  const auto bounds = DlRect::MakeWH(1696, 1200);
  using Kind = DenialCutEntry::Kind;
  LayeredViewEmbedder embedder;
  LayerStateStack state_stack;
  state_stack.set_preroll_delegate(kGiantRect,
                                   DlMatrix::MakeScale({2.0f, 2.0f, 1.0f}));
  FixedRefreshRateStopwatch stopwatch;
  PrerollContext preroll_context{
      .view_embedder = &embedder,
      .state_stack = state_stack,
      .raster_time = stopwatch,
      .ui_time = stopwatch,
  };

  auto unrounded = std::make_shared<WindowSurfaceLayer>(
      DlWindowSurfaceFilter::Style{.bounds = bounds, .content_bounds = bounds},
      nullptr, -1, DlRect(), DlMatrix(), DlImageSampling::kLinear, 1.0f);
  unrounded->Add(std::make_shared<TextureLayer>(
      DlPoint(), bounds.GetSize(), 1, false, DlImageSampling::kLinear));
  unrounded->Add(std::make_shared<TextureLayer>(
      DlPoint(0, 48), DlSize(1696, 1152), 2, false, DlImageSampling::kLinear));

  // Погрешность float (правый край ~3391.9998f в физических пикселях) не
  // должна выбивать окно из Stagecraft.
  {
    auto jitter = state_stack.save();
    jitter.transform(DlMatrix::MakeScale({3391.9998f / 3392.0f, 1.0f, 1.0f}));
    unrounded->Preroll(&preroll_context);
  }
  EXPECT_EQ(embedder.cuts, (std::vector{Kind::kTexture, Kind::kTexture}));

  // Заметное дробное смещение (0.01 физического пикселя > 1e-3f) по-прежнему
  // уходит в DlWindowSurfaceFilter.
  embedder.cuts.clear();
  {
    auto offset = state_stack.save();
    offset.translate(0.005f, 0.0f);
    unrounded->Preroll(&preroll_context);
  }
  EXPECT_EQ(embedder.cuts, (std::vector{Kind::kMaterialBegin, Kind::kTexture,
                                        Kind::kTexture, Kind::kMaterialEnd}));
}

TEST(WindowSurfaceLayerTest,
     SingleTextureComposedWindowFadesDirectlyInStagecraft) {
  const auto bounds = DlRect::MakeWH(120, 100);
  using Kind = DenialCutEntry::Kind;
  LayeredViewEmbedder embedder;
  LayerStateStack state_stack;
  state_stack.set_preroll_delegate(kGiantRect, DlMatrix());
  FixedRefreshRateStopwatch stopwatch;
  PrerollContext preroll_context{
      .view_embedder = &embedder,
      .state_stack = state_stack,
      .raster_time = stopwatch,
      .ui_time = stopwatch,
  };

  // Многослойное окно без фона с одним прямым TextureLayer под Opacity < 1
  // затухает напрямую в Stagecraft и передаёт альфу в мутаторах текстуры.
  auto single = std::make_shared<WindowSurfaceLayer>(
      DlWindowSurfaceFilter::Style{.bounds = bounds, .content_bounds = bounds},
      nullptr, -1, DlRect(), DlMatrix(), DlImageSampling::kLinear, 1.0f);
  single->Add(std::make_shared<TextureLayer>(DlPoint(), bounds.GetSize(), 1,
                                             false, DlImageSampling::kLinear));
  OpacityLayer fade(128, DlPoint());
  fade.Add(single);
  fade.Preroll(&preroll_context);
  EXPECT_EQ(embedder.cuts, (std::vector{Kind::kTexture}));
  ASSERT_EQ(embedder.mutators.size(), 1u);
  bool saw_opacity = false;
  for (auto it = embedder.mutators[0].Begin();
       it != embedder.mutators[0].End(); ++it) {
    if ((*it)->GetType() == MutatorType::kOpacity && (*it)->GetAlpha() == 128) {
      saw_opacity = true;
    }
  }
  EXPECT_TRUE(saw_opacity);

  // То же окно, но со стеклом: под Opacity < 1 фон и содержимое должны
  // затухать одной группой через DlWindowSurfaceFilter.
  embedder.cuts.clear();
  embedder.filters.clear();
  embedder.mutators.clear();
  auto glass = DlGlassImageFilter::Make(
      12.0f, 12.0f, DlRoundRect::MakeRect(bounds), 1.0f, 20.0f, 0.4f, 0.0f,
      1.0f, DlColor::kWhite(), 0.0f, 0.0f, 0.8f, 1.0f, 1.0f, -1.0f, false);
  auto glass_single = std::make_shared<WindowSurfaceLayer>(
      DlWindowSurfaceFilter::Style{.bounds = bounds, .content_bounds = bounds},
      glass, -1, DlRect(), DlMatrix(), DlImageSampling::kLinear, 1.0f);
  glass_single->Add(std::make_shared<TextureLayer>(
      DlPoint(), bounds.GetSize(), 1, false, DlImageSampling::kLinear));
  OpacityLayer fade_glass(128, DlPoint());
  fade_glass.Add(glass_single);
  fade_glass.Preroll(&preroll_context);
  EXPECT_EQ(embedder.cuts, (std::vector{Kind::kMaterialBegin, Kind::kTexture,
                                        Kind::kMaterialEnd}));
  ASSERT_FALSE(embedder.filters.empty());
  ASSERT_NE(embedder.filters[0], nullptr);
  EXPECT_NE(embedder.filters[0]->asWindowSurface(), nullptr);
}

}  // namespace
}  // namespace flutter::testing
