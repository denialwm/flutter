// Copyright 2013 The Flutter Authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "flutter/lib/ui/painting/picture.h"

#include <memory>
#include <utility>

#include "flutter/display_list/utils/dl_receiver_utils.h"
#include "flutter/fml/make_copyable.h"
#include "flutter/lib/ui/painting/canvas.h"
#include "flutter/lib/ui/painting/display_list_deferred_image_gpu_skia.h"
#include "flutter/lib/ui/ui_dart_state.h"
#if IMPELLER_SUPPORTS_RENDERING
#include "flutter/impeller/display_list/dl_image_impeller.h"  // nogncheck
#include "flutter/lib/ui/painting/display_list_deferred_image_gpu_impeller.h"  // nogncheck
#endif  // IMPELLER_SUPPORTS_RENDERING
#include "flutter/lib/ui/painting/display_list_image_gpu.h"
#include "third_party/tonic/converter/dart_converter.h"
#include "third_party/tonic/dart_args.h"
#include "third_party/tonic/dart_binding_macros.h"
#include "third_party/tonic/dart_library_natives.h"
#include "third_party/tonic/dart_persistent_value.h"
#include "third_party/tonic/logging/dart_invoke.h"

namespace flutter {

IMPLEMENT_WRAPPERTYPEINFO(ui, Picture);

void Picture::CreateAndAssociateWithDartWrapper(
    Dart_Handle dart_handle,
    sk_sp<DisplayList> display_list) {
  FML_DCHECK(display_list->isUIThreadSafe());
  auto canvas_picture = fml::MakeRefCounted<Picture>(std::move(display_list));
  canvas_picture->AssociateWithDartWrapper(dart_handle);
}

Picture::Picture(sk_sp<DisplayList> display_list)
    : display_list_(std::move(display_list)) {}

Picture::~Picture() = default;

Dart_Handle Picture::toImage(uint32_t width,
                             uint32_t height,
                             Dart_Handle raw_image_callback) {
  if (!display_list_) {
    return tonic::ToDart("Picture is null");
  }
  return RasterizeToImage(display_list_, width, height, raw_image_callback);
}

void Picture::toImageSync(uint32_t width,
                          uint32_t height,
                          int32_t target_format,
                          Dart_Handle raw_image_handle) {
  FML_DCHECK(display_list_);
  SnapshotPixelFormat snapshot_pixel_format;
  // This must be kept in sync with painting.dart.
  switch (target_format) {
    case 0:
      snapshot_pixel_format = SnapshotPixelFormat::kDontCare;
      break;
    case 1:
      snapshot_pixel_format = SnapshotPixelFormat::kRGBA32Float;
      break;
    case 2:
      snapshot_pixel_format = SnapshotPixelFormat::kR32Float;
      break;
    default:
      FML_DCHECK(false) << "unknown target format: " << target_format;
      snapshot_pixel_format = SnapshotPixelFormat::kDontCare;
      break;
  }
  RasterizeToImageSync(display_list_, width, height, snapshot_pixel_format,
                       raw_image_handle);
}

static sk_sp<DlImage> CreateDeferredImage(
    bool impeller,
    sk_sp<DisplayList> display_list,
    uint32_t width,
    uint32_t height,
    SnapshotPixelFormat target_format,
    fml::TaskRunnerAffineWeakPtr<SnapshotDelegate> snapshot_delegate,
    fml::RefPtr<fml::TaskRunner> raster_task_runner,
    const fml::RefPtr<SkiaUnrefQueue>& unref_queue) {
#if IMPELLER_SUPPORTS_RENDERING
  if (impeller) {
    return DlDeferredImageGPUImpeller::Make(
        std::move(display_list), DlISize(width, height), target_format,
        std::move(snapshot_delegate), std::move(raster_task_runner));
  }
#endif  // IMPELLER_SUPPORTS_RENDERING

#if SLIMPELLER
  FML_LOG(FATAL) << "Impeller opt-out unavailable.";
  return nullptr;
#else   // SLIMPELLER
  const SkImageInfo image_info = SkImageInfo::Make(
      width, height, kRGBA_8888_SkColorType, kPremul_SkAlphaType);
  return DlDeferredImageGPUSkia::Make(image_info, std::move(display_list),
                                      std::move(snapshot_delegate),
                                      raster_task_runner, unref_queue);
#endif  //  !SLIMPELLER
}

// static
void Picture::RasterizeToImageSync(sk_sp<DisplayList> display_list,
                                   uint32_t width,
                                   uint32_t height,
                                   SnapshotPixelFormat target_format,
                                   Dart_Handle raw_image_handle) {
  auto* dart_state = UIDartState::Current();
  if (!dart_state) {
    return;
  }
  auto unref_queue = dart_state->GetSkiaUnrefQueue();
  auto snapshot_delegate = dart_state->GetSnapshotDelegate();
  auto raster_task_runner = dart_state->GetTaskRunners().GetRasterTaskRunner();

  auto image = CanvasImage::Create();
  auto dl_image = CreateDeferredImage(
      dart_state->IsImpellerEnabled(), std::move(display_list), width, height,
      target_format, std::move(snapshot_delegate),
      std::move(raster_task_runner), unref_queue);
  image->set_image(dl_image);
  image->AssociateWithDartWrapper(raw_image_handle);
}

void Picture::dispose() {
  display_list_.reset();
  ClearDartWrapper();
}

size_t Picture::GetAllocationSize() const {
  if (display_list_) {
    return display_list_->bytes() + sizeof(Picture);
  } else {
    return sizeof(Picture);
  }
}

#if IMPELLER_SUPPORTS_RENDERING
namespace {

// Conservatively determines whether rasterizing `display_list` into a
// `width x height` snapshot guarantees alpha == 1.0 at every pixel: true only
// when an unclipped, untransformed full-bounds opaque fill or opaque image
// covers the snapshot and no draw uses a blend mode that can lower alpha.
class PictureOpacityChecker final : public virtual DlOpReceiver,
                                    public IgnoreAttributeDispatchHelper,
                                    public IgnoreDrawDispatchHelper {
 public:
  PictureOpacityChecker(uint32_t width, uint32_t height)
      : bounds_(DlRect::MakeWH(width, height)) {}

  bool IsOpaque() const { return !failed_ && covered_; }

  void setDrawStyle(DlDrawStyle style) override { style_ = style; }
  void setColor(DlColor color) override { color_ = color; }
  void setBlendMode(DlBlendMode mode) override { blend_ = mode; }
  void setColorSource(const DlColorSource* source) override {
    color_source_ = source != nullptr;
  }
  void setImageFilter(const DlImageFilter* filter) override {
    image_filter_ = filter != nullptr;
  }
  void setColorFilter(const DlColorFilter* filter) override {
    color_filter_ = filter != nullptr;
  }
  void setMaskFilter(const DlMaskFilter* filter) override {
    mask_filter_ = filter != nullptr;
  }
  void setInvertColors(bool invert) override { invert_ = invert; }

  void save() override { stack_.push_back(dirty_state_); }
  void saveLayer(const DlRect&,
                 const SaveLayerOptions,
                 const DlImageFilter*,
                 std::optional<int64_t>) override {
    stack_.push_back(dirty_state_);
    failed_ = true;
  }
  void restore() override {
    if (!stack_.empty()) {
      dirty_state_ = stack_.back();
      stack_.pop_back();
    }
  }

  void clipRect(const DlRect&, DlClipOp, bool) override { dirty_state_ = true; }
  void clipOval(const DlRect&, DlClipOp, bool) override { dirty_state_ = true; }
  void clipRoundRect(const DlRoundRect&, DlClipOp, bool) override {
    dirty_state_ = true;
  }
  void clipPath(const DlPath&, DlClipOp, bool) override { dirty_state_ = true; }
  void clipRoundSuperellipse(const DlRoundSuperellipse&,
                             DlClipOp,
                             bool) override {
    dirty_state_ = true;
  }

  void translate(DlScalar, DlScalar) override { dirty_state_ = true; }
  void scale(DlScalar, DlScalar) override { dirty_state_ = true; }
  void rotate(DlScalar) override { dirty_state_ = true; }
  void skew(DlScalar, DlScalar) override { dirty_state_ = true; }
  void transform2DAffine(DlScalar,
                         DlScalar,
                         DlScalar,
                         DlScalar,
                         DlScalar,
                         DlScalar) override {
    dirty_state_ = true;
  }
  void transformFullPerspective(DlScalar,
                                DlScalar,
                                DlScalar,
                                DlScalar,
                                DlScalar,
                                DlScalar,
                                DlScalar,
                                DlScalar,
                                DlScalar,
                                DlScalar,
                                DlScalar,
                                DlScalar,
                                DlScalar,
                                DlScalar,
                                DlScalar,
                                DlScalar) override {
    dirty_state_ = true;
  }
  void transformReset() override { dirty_state_ = true; }

  void drawColor(DlColor color, DlBlendMode mode) override {
    if (!dirty_state_ &&
        (mode == DlBlendMode::kSrc || mode == DlBlendMode::kSrcOver) &&
        color.isOpaque()) {
      covered_ = true;
      return;
    }
    if (mode != DlBlendMode::kSrcOver) {
      failed_ = true;
    }
  }

  void drawPaint() override {
    if (!dirty_state_ && IsOpaqueSolidPaint()) {
      covered_ = true;
      return;
    }
    CheckSrcOver();
  }

  void drawRect(const DlRect& rect) override {
    if (!dirty_state_ && IsOpaqueSolidPaint() && CoversBounds(rect)) {
      covered_ = true;
      return;
    }
    CheckSrcOver();
  }

  void drawImage(const sk_sp<DlImage> image,
                 const DlPoint& point,
                 DlImageSampling,
                 bool render_with_attributes) override {
    if (!dirty_state_ && image && image->isOpaque() &&
        IsOpaqueImagePaint(render_with_attributes) &&
        CoversBounds(DlRect::MakeXYWH(point.x, point.y, image->width(),
                                      image->height()))) {
      covered_ = true;
      return;
    }
    if (render_with_attributes) {
      CheckSrcOver();
    }
  }

  void drawImageRect(const sk_sp<DlImage> image,
                     const DlRect&,
                     const DlRect& dst,
                     DlImageSampling,
                     bool render_with_attributes,
                     DlSrcRectConstraint) override {
    if (!dirty_state_ && image && image->isOpaque() &&
        IsOpaqueImagePaint(render_with_attributes) && CoversBounds(dst)) {
      covered_ = true;
      return;
    }
    if (render_with_attributes) {
      CheckSrcOver();
    }
  }

  void drawLine(const DlPoint&, const DlPoint&) override { CheckSrcOver(); }
  void drawDashedLine(const DlPoint&,
                      const DlPoint&,
                      DlScalar,
                      DlScalar) override {
    CheckSrcOver();
  }
  void drawOval(const DlRect&) override { CheckSrcOver(); }
  void drawCircle(const DlPoint&, DlScalar) override { CheckSrcOver(); }
  void drawRoundRect(const DlRoundRect&) override { CheckSrcOver(); }
  void drawDiffRoundRect(const DlRoundRect&, const DlRoundRect&) override {
    CheckSrcOver();
  }
  void drawRoundSuperellipse(const DlRoundSuperellipse&) override {
    CheckSrcOver();
  }
  void drawPath(const DlPath&) override { CheckSrcOver(); }
  void drawArc(const DlRect&, DlScalar, DlScalar, bool) override {
    CheckSrcOver();
  }
  void drawPoints(DlPointMode, uint32_t, const DlPoint[]) override {
    CheckSrcOver();
  }
  void drawImageNine(const sk_sp<DlImage>,
                     const DlIRect&,
                     const DlRect&,
                     DlFilterMode,
                     bool render_with_attributes) override {
    if (render_with_attributes) {
      CheckSrcOver();
    }
  }
  void drawText(const std::shared_ptr<DlText>&, DlScalar, DlScalar) override {
    CheckSrcOver();
  }
  void drawShadow(const DlPath&, DlColor, DlScalar, bool, DlScalar) override {}
  void drawVertices(const std::shared_ptr<DlVertices>&, DlBlendMode) override {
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
  void drawDisplayList(const sk_sp<DisplayList>, DlScalar) override {
    failed_ = true;
  }

 private:
  bool CoversBounds(const DlRect& rect) const {
    return rect.GetLeft() <= bounds_.GetLeft() &&
           rect.GetTop() <= bounds_.GetTop() &&
           rect.GetRight() >= bounds_.GetRight() &&
           rect.GetBottom() >= bounds_.GetBottom();
  }

  bool IsOpaqueSolidPaint() const {
    return style_ == DlDrawStyle::kFill &&
           (blend_ == DlBlendMode::kSrc || blend_ == DlBlendMode::kSrcOver) &&
           color_.isOpaque() && !color_source_ && !color_filter_ &&
           !image_filter_ && !mask_filter_ && !invert_;
  }

  bool IsOpaqueImagePaint(bool render_with_attributes) const {
    return !render_with_attributes ||
           ((blend_ == DlBlendMode::kSrc || blend_ == DlBlendMode::kSrcOver) &&
            color_.isOpaque() && !color_filter_ && !image_filter_ &&
            !mask_filter_ && !invert_);
  }

  void CheckSrcOver() {
    if (blend_ != DlBlendMode::kSrcOver) {
      failed_ = true;
    }
  }

  DlRect bounds_;
  std::vector<bool> stack_;
  bool dirty_state_ = false;
  bool covered_ = false;
  bool failed_ = false;
  DlDrawStyle style_ = DlDrawStyle::kFill;
  DlColor color_ = DlColor::kBlack();
  DlBlendMode blend_ = DlBlendMode::kSrcOver;
  bool color_source_ = false;
  bool color_filter_ = false;
  bool image_filter_ = false;
  bool mask_filter_ = false;
  bool invert_ = false;
};

bool DisplayListProducesOpaqueSnapshot(const sk_sp<DisplayList>& display_list,
                                       uint32_t width,
                                       uint32_t height) {
  if (!display_list || width == 0 || height == 0) {
    return false;
  }
  PictureOpacityChecker checker(width, height);
  display_list->Dispatch(checker);
  return checker.IsOpaque();
}

}  // namespace

static sk_sp<DlImage> MakeImpellerImage(
    const std::shared_ptr<impeller::Texture>& texture,
    bool is_opaque) {
  if (texture) {
    return impeller::DlImageImpeller::Make(
        texture, DlImage::OwningContext::kRaster,
        /*is_external_texture=*/false, is_opaque);
  }
  return nullptr;
}
#endif  // IMPELLER_SUPPORTS_RENDERING

Dart_Handle Picture::RasterizeToImage(const sk_sp<DisplayList>& display_list,
                                      uint32_t width,
                                      uint32_t height,
                                      Dart_Handle raw_image_callback) {
  return DoRasterizeToImage(display_list, nullptr, width, height,
                            raw_image_callback);
}

Dart_Handle Picture::RasterizeLayerTreeToImage(
    std::unique_ptr<LayerTree> layer_tree,
    Dart_Handle raw_image_callback) {
  FML_DCHECK(layer_tree != nullptr);
  auto frame_size = layer_tree->frame_size();
  return DoRasterizeToImage(nullptr, std::move(layer_tree), frame_size.width,
                            frame_size.height, raw_image_callback);
}

Dart_Handle Picture::DoRasterizeToImage(const sk_sp<DisplayList>& display_list,
                                        std::unique_ptr<LayerTree> layer_tree,
                                        uint32_t width,
                                        uint32_t height,
                                        Dart_Handle raw_image_callback) {
  // Either display_list or layer_tree should be provided.
  FML_DCHECK((display_list == nullptr) != (layer_tree == nullptr));

  if (Dart_IsNull(raw_image_callback) || !Dart_IsClosure(raw_image_callback)) {
    return tonic::ToDart("Image callback was invalid");
  }

  if (width == 0 || height == 0) {
    return tonic::ToDart("Image dimensions for scene were invalid.");
  }

  auto* dart_state = UIDartState::Current();
  auto image_callback = std::make_unique<tonic::DartPersistentValue>(
      dart_state, raw_image_callback);
  auto unref_queue = dart_state->GetSkiaUnrefQueue();
  auto ui_task_runner = dart_state->GetTaskRunners().GetUITaskRunner();
  auto raster_task_runner = dart_state->GetTaskRunners().GetRasterTaskRunner();
  auto snapshot_delegate = dart_state->GetSnapshotDelegate();
#if IMPELLER_SUPPORTS_RENDERING
  auto is_impeller_enabled = dart_state->IsImpellerEnabled();
#else
  auto is_impeller_enabled = false;
#endif  // IMPELLER_SUPPORTS_RENDERING

  // We can't create an image on this task runner because we don't have a
  // graphics context. Even if we did, it would be slow anyway. Also, this
  // thread owns the sole reference to the layer tree. So we do it in the
  // raster thread.

  auto ui_task =
      // The static leak checker gets confused by the use of fml::MakeCopyable.
      // NOLINTNEXTLINE(clang-analyzer-cplusplus.NewDeleteLeaks)
      fml::MakeCopyable([image_callback = std::move(image_callback),
                         unref_queue](sk_sp<DlImage> image) mutable {
        auto dart_state = image_callback->dart_state().lock();
        if (!dart_state) {
          // The root isolate could have died in the meantime.
          return;
        }
        tonic::DartState::Scope scope(dart_state);

        if (!image) {
          tonic::DartInvoke(image_callback->Get(), {Dart_Null()});
          return;
        }

        if (!image->isUIThreadSafe()) {
          // All images with impeller textures should already be safe.
          FML_DCHECK(image->GetImageType() == DlImage::Type::kSkia);
          auto skia_image = image->asSkiaImage();
          image =
              DlImageGPU::Make({skia_image ? skia_image->skia_image() : nullptr,
                                std::move(unref_queue)});
        }

        auto dart_image = CanvasImage::Create();
        dart_image->set_image(image);
        auto* raw_dart_image = tonic::ToDart(dart_image);

        // All done!
        tonic::DartInvoke(image_callback->Get(), {raw_dart_image});

        // image_callback is associated with the Dart isolate and must be
        // deleted on the UI thread.
        image_callback.reset();
        // NOLINTNEXTLINE(clang-analyzer-cplusplus.NewDeleteLeaks)
      });

  // Kick things off on the raster rask runner.
  fml::TaskRunner::RunNowOrPostTask(
      raster_task_runner,
      fml::MakeCopyable([ui_task_runner, snapshot_delegate, display_list, width,
                         height, ui_task, is_impeller_enabled,
                         layer_tree = std::move(layer_tree)]() mutable {
        auto picture_bounds = DlISize(width, height);
        sk_sp<DisplayList> snapshot_display_list = display_list;
        if (layer_tree) {
          FML_DCHECK(picture_bounds == layer_tree->frame_size());
          auto aiks_context = is_impeller_enabled
                                  ? snapshot_delegate->GetAiksContext()
                                  : nullptr;
          snapshot_display_list = layer_tree->Flatten(
              DlRect::MakeWH(width, height),
              snapshot_delegate->GetTextureRegistry(),
              is_impeller_enabled ? nullptr : snapshot_delegate->GetGrContext(),
              aiks_context.get());
        }
        if (is_impeller_enabled) {
#if IMPELLER_SUPPORTS_RENDERING
          const bool is_opaque = DisplayListProducesOpaqueSnapshot(
              snapshot_display_list, width, height);
          snapshot_delegate->MakeImpellerSnapshot(
              snapshot_display_list, picture_bounds,
              [ui_task_runner, ui_task,
               is_opaque](const std::shared_ptr<impeller::Texture>& texture) {
                fml::TaskRunner::RunNowOrPostTask(
                    ui_task_runner, [ui_task, texture, is_opaque]() {
                      ui_task(MakeImpellerImage(texture, is_opaque));
                    });
              },
              SnapshotPixelFormat::kDontCare);
#endif  // IMPELLER_SUPPORTS_RENDERING
        } else {
          snapshot_delegate->MakeSkiaSnapshot(
              snapshot_display_list, picture_bounds,
              [ui_task_runner, ui_task](const sk_sp<SkImage>& sk_image) {
                fml::TaskRunner::RunNowOrPostTask(
                    ui_task_runner, [ui_task, sk_image]() {
                      sk_sp<DlImage> image;
                      if (sk_image) {
                        image = DlImageSkia::Make(sk_image);
                      }
                      ui_task(std::move(image));
                    });
              },
              SnapshotPixelFormat::kDontCare);
        }
      }));

  return Dart_Null();
  // NOLINTNEXTLINE(clang-analyzer-cplusplus.NewDeleteLeaks)
}

}  // namespace flutter
