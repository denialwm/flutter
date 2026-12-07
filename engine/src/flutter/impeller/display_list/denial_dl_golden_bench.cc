// Headless Impeller Vulkan golden pixel + timing generator for Denial
// Stagecraft direct-draw validation. Renders all 17 Denial UI op types
// (shapes, strokes, gradients, blurred rrects, paths, clips, images, text,
// blurred text shadows, and folded saveLayer[opacity]) with Impeller Vulkan
// on the host GPU, times CPU encode + GPU completion, extracts path edges and
// glyph atlas quads, and writes a binary bundle for Stagecraft's validator.

#include <dlfcn.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <iostream>
#include <memory>
#include <string>
#include <vector>

#include "flutter/display_list/dl_builder.h"
#include "flutter/display_list/effects/dl_color_source.h"
#include "flutter/display_list/effects/dl_mask_filter.h"
#include "flutter/display_list/geometry/dl_path_builder.h"
#include "flutter/fml/mapping.h"
#include "flutter/fml/paths.h"
#include "impeller/core/device_buffer_descriptor.h"
#include "impeller/display_list/dl_dispatcher.h"
#include "impeller/display_list/dl_image_impeller.h"
#include "impeller/display_list/dl_text_impeller.h"
#include "impeller/entity/contents/content_context.h"
#include "impeller/entity/vk/entity_shaders_vk.h"
#include "impeller/entity/vk/framebuffer_blend_shaders_vk.h"
#include "impeller/entity/vk/modern_shaders_vk.h"
#include "impeller/geometry/path_source.h"
#include "impeller/renderer/backend/vulkan/context_vk.h"
#include "impeller/renderer/backend/vulkan/device_buffer_vk.h"
#include "impeller/renderer/blit_pass.h"
#include "impeller/renderer/command_buffer.h"
#include "impeller/renderer/command_queue.h"
#include "impeller/renderer/render_target.h"
#include "impeller/tessellator/path_tessellator.h"
#include "impeller/typographer/backends/skia/text_frame_skia.h"
#include "impeller/typographer/backends/skia/typographer_context_skia.h"
#include "impeller/typographer/lazy_glyph_atlas.h"
#include "third_party/skia/include/core/SkData.h"
#include "third_party/skia/include/core/SkFont.h"
#include "third_party/skia/include/core/SkFontMgr.h"
#include "third_party/skia/include/core/SkFontStyle.h"
#include "third_party/skia/include/core/SkTextBlob.h"
#include "txt/platform.h"

namespace {

using namespace flutter;
using namespace impeller;

// Binary wire format matching Stagecraft's op_golden validator.
constexpr uint32_t kBundleMagic = 0x444C4732u;  // "DLG2"

struct WireClip {
  uint32_t kind;  // 0=rect, 1=rrect, 2=oval, 3=path
  uint32_t even_odd;
  uint32_t edge_first;
  uint32_t edge_count;
  float rect[4];
  float radii[8];
};

struct WireGradStop {
  float rgba[4];
  float stop;
};

struct WireShape {
  uint32_t kind;  // 0=rect, 1=rrect, 2=circle, 3=oval, 4=rrect_blur, 5=path
  uint32_t aa;
  uint32_t even_odd;
  uint32_t tile_mode;
  uint32_t clip_first;
  uint32_t clip_count;
  uint32_t grad_first;
  uint32_t grad_count;
  uint32_t edge_first;
  uint32_t edge_count;
  float rect[4];
  float radii[8];
  float rgba[4];
  float stroke_width;
  float blur_sigma;
  float opacity;
  float grad_pts[4];
};

struct WireTexQuad {
  uint32_t mode;  // 0=image, 1=glyph_mask, 2=glyph_color, 3=glyph_blur
  uint32_t tex_idx;
  uint32_t nearest;
  uint32_t strict;
  uint32_t clip_first;
  uint32_t clip_count;
  uint32_t use_alpha_channel;
  uint32_t gamma_correct;
  float dst[4];
  float src[4];
  float rgba[4];
  float blur_sigma;
};

struct WirePaintStep {
  uint32_t is_tex;  // 0=shapes, 1=tex_quads
  uint32_t tex_idx;
  uint32_t nearest;
  uint32_t first;
  uint32_t count;
};

struct WireTexture {
  uint32_t width = 0;
  uint32_t height = 0;
  std::vector<uint8_t> rgba8;
};

struct WireEdge {
  float x0, y0, x1, y1;
};

struct PendingTextDraw {
  std::shared_ptr<TextFrame> frame;
  float x = 0;
  float y = 0;
  std::array<float, 4> rgba = {1, 1, 1, 1};
  GlyphProperties props;
  float blur_sigma = 0.0f;
  uint32_t clip_first = 0;
  uint32_t clip_count = 0;
  size_t step_placeholder = 0;  // index into steps where this text lands
};

struct TestCase {
  std::string name;
  uint32_t width = 512;
  uint32_t height = 512;
  uint32_t warmup_iters = 5;
  uint32_t bench_iters = 40;
  sk_sp<DisplayList> dl;
  std::vector<WireShape> shapes;
  std::vector<WireGradStop> grad_stops;
  std::vector<WireClip> clips;
  std::vector<WireEdge> edges;
  std::vector<WireTexture> textures;
  std::vector<WireTexQuad> tex_quads;
  std::vector<WirePaintStep> steps;
  std::vector<PendingTextDraw> pending_texts;
};

class EdgeCollector final : public PathTessellator::VertexWriter {
 public:
  explicit EdgeCollector(std::vector<WireEdge>& out) : out_(out) {}

  void Write(Point pt) override { contour_.push_back(pt); }

  void EndContour() override {
    if (contour_.size() >= 3) {
      for (size_t i = 0; i < contour_.size(); ++i) {
        const Point a = contour_[i];
        const Point b = contour_[(i + 1) % contour_.size()];
        if (a.y != b.y) {
          out_.push_back({a.x, a.y, b.x, b.y});
        }
      }
    }
    contour_.clear();
  }

 private:
  std::vector<WireEdge>& out_;
  std::vector<Point> contour_;
};

std::pair<uint32_t, uint32_t> TessellatePathToEdges(
    const DlPath& path,
    std::vector<WireEdge>& edges) {
  const uint32_t first = static_cast<uint32_t>(edges.size());
  EdgeCollector collector(edges);
  PathTessellator::PathToFilledVertices(path, collector, /*scale=*/1.0f);
  return {first, static_cast<uint32_t>(edges.size()) - first};
}

void WriteRect(float out[4], float l, float t, float r, float b) {
  out[0] = l;
  out[1] = t;
  out[2] = r;
  out[3] = b;
}

void WriteRect(float out[4], const DlRect& r) {
  WriteRect(out, r.GetLeft(), r.GetTop(), r.GetRight(), r.GetBottom());
}

std::vector<uint8_t> ReadbackTexture(const std::shared_ptr<ContextVK>& context,
                                     const std::shared_ptr<Texture>& texture,
                                     size_t byte_len,
                                     const std::string& label) {
  auto staging =
      context->GetResourceAllocator()->CreateBuffer(DeviceBufferDescriptor{
          .storage_mode = StorageMode::kHostVisible, .size = byte_len});
  auto cmd = context->CreateCommandBuffer();
  auto blit = cmd->CreateBlitPass();
  blit->AddCopy(texture, staging);
  blit->EncodeCommands();
  if (!context->GetCommandQueue()->Submit({cmd}).ok()) {
    std::cerr << "Readback submit failed for " << label << "\n";
    std::exit(1);
  }
  [[maybe_unused]] auto wait = context->GetDevice().waitIdle();
  staging->Invalidate();
  const uint8_t* raw = staging->OnGetContents();
  return std::vector<uint8_t>(raw, raw + byte_len);
}

// Creates a procedural premultiplied RGBA8 test image (colorful checkerboard +
// smooth diagonal gradient + corner markers) and uploads it to Impeller Vulkan.
std::pair<sk_sp<DlImage>, WireTexture>
MakeTestImage(const std::shared_ptr<ContextVK>& ctx, uint32_t w, uint32_t h) {
  WireTexture wt;
  wt.width = w;
  wt.height = h;
  wt.rgba8.resize(static_cast<size_t>(w) * h * 4u);
  for (uint32_t y = 0; y < h; ++y) {
    for (uint32_t x = 0; x < w; ++x) {
      const float fx = static_cast<float>(x) / static_cast<float>(w - 1);
      const float fy = static_cast<float>(y) / static_cast<float>(h - 1);
      const bool chk = (((x / 16) + (y / 16)) & 1) == 0;
      const float r = chk ? (0.20f + 0.75f * fx) : (0.10f + 0.30f * fx);
      const float g =
          chk ? (0.25f + 0.65f * fy) : (0.45f + 0.45f * (1.0f - fx));
      const float b = chk ? (0.85f - 0.50f * fy) : (0.20f + 0.70f * fy);
      const float a =
          (x < 8 || y < 8 || x >= w - 8 || y >= h - 8) ? 0.70f : 1.0f;
      const size_t idx = (static_cast<size_t>(y) * w + x) * 4u;
      wt.rgba8[idx + 0] = static_cast<uint8_t>(std::round(r * a * 255.0f));
      wt.rgba8[idx + 1] = static_cast<uint8_t>(std::round(g * a * 255.0f));
      wt.rgba8[idx + 2] = static_cast<uint8_t>(std::round(b * a * 255.0f));
      wt.rgba8[idx + 3] = static_cast<uint8_t>(std::round(a * 255.0f));
    }
  }
  TextureDescriptor desc;
  desc.storage_mode = StorageMode::kDevicePrivate;
  desc.format = PixelFormat::kR8G8B8A8UNormInt;
  desc.size = ISize(w, h);
  desc.usage = TextureUsage::kShaderRead;
  auto tex = ctx->GetResourceAllocator()->CreateTexture(desc);
  auto buf = ctx->GetResourceAllocator()->CreateBufferWithCopy(wt.rgba8.data(),
                                                               wt.rgba8.size());
  auto cmd = ctx->CreateCommandBuffer();
  auto blit = cmd->CreateBlitPass();
  blit->AddCopy(DeviceBuffer::AsBufferView(buf), tex);
  blit->EncodeCommands();
  [[maybe_unused]] auto ok = ctx->GetCommandQueue()->Submit({cmd});
  [[maybe_unused]] auto wait = ctx->GetDevice().waitIdle();
  return {DlImageImpeller::Make(tex), std::move(wt)};
}

struct CaseBuilder {
  TestCase tc;
  DisplayListBuilder dl;
  sk_sp<SkTypeface> typeface;

  CaseBuilder(std::string name,
              sk_sp<SkTypeface> tf = nullptr,
              uint32_t w = 512,
              uint32_t h = 512)
      : dl(DlRect::MakeWH(w, h)), typeface(std::move(tf)) {
    tc.name = std::move(name);
    tc.width = w;
    tc.height = h;
  }

  static DlPaint MakePaint(std::array<float, 4> rgba,
                           bool aa = true,
                           float stroke_width = 0.0f) {
    DlPaint paint;
    paint.setAntiAlias(aa);
    paint.setColor(DlColor::RGBA(rgba[0], rgba[1], rgba[2], rgba[3]));
    if (stroke_width > 0.0f) {
      paint.setDrawStyle(DlDrawStyle::kStroke);
      paint.setStrokeWidth(stroke_width);
    }
    return paint;
  }

  void PushShape(const WireShape& s) {
    const uint32_t idx = static_cast<uint32_t>(tc.shapes.size());
    tc.shapes.push_back(s);
    if (!tc.steps.empty() && tc.steps.back().is_tex == 0 &&
        tc.steps.back().first + tc.steps.back().count == idx) {
      tc.steps.back().count += 1;
    } else {
      tc.steps.push_back({0, 0, 0, idx, 1});
    }
  }

  void PushTexQuad(const WireTexQuad& q) {
    const uint32_t idx = static_cast<uint32_t>(tc.tex_quads.size());
    tc.tex_quads.push_back(q);
    if (!tc.steps.empty() && tc.steps.back().is_tex == 1 &&
        tc.steps.back().tex_idx == q.tex_idx &&
        tc.steps.back().nearest == q.nearest &&
        tc.steps.back().first + tc.steps.back().count == idx) {
      tc.steps.back().count += 1;
    } else {
      tc.steps.push_back({1, q.tex_idx, q.nearest, idx, 1});
    }
  }

  WireShape MakeShape(uint32_t kind,
                      float l,
                      float t,
                      float r,
                      float b,
                      std::array<float, 4> rgba,
                      bool aa = true,
                      float stroke_width = 0.0f) const {
    WireShape s = {};
    s.kind = kind;
    s.aa = aa ? 1u : 0u;
    s.clip_first = active_clip_first_;
    s.clip_count = active_clip_count_;
    WriteRect(s.rect, l, t, r, b);
    std::memcpy(s.rgba, rgba.data(), sizeof(s.rgba));
    s.stroke_width = stroke_width;
    s.opacity = active_opacity_;
    return s;
  }

  void ClearBg(float r, float g, float b, float a) {
    AddRect(0, 0, static_cast<float>(tc.width), static_cast<float>(tc.height),
            {r, g, b, a}, false);
  }

  void AddRect(float l,
               float t,
               float r,
               float b,
               std::array<float, 4> rgba,
               bool aa = true) {
    dl.DrawRect(DlRect::MakeLTRB(l, t, r, b), MakePaint(rgba, aa));
    PushShape(MakeShape(0, l, t, r, b, rgba, aa));
  }

  void AddRRect(float l,
                float t,
                float r,
                float b,
                std::array<float, 8> radii,
                std::array<float, 4> rgba,
                float stroke_width = 0.0f,
                bool aa = true) {
    DlRoundingRadii dl_radii = {
        .top_left = DlSize(radii[0], radii[1]),
        .top_right = DlSize(radii[2], radii[3]),
        .bottom_left = DlSize(radii[6], radii[7]),
        .bottom_right = DlSize(radii[4], radii[5]),
    };
    dl.DrawRoundRect(
        DlRoundRect::MakeRectRadii(DlRect::MakeLTRB(l, t, r, b), dl_radii),
        MakePaint(rgba, aa, stroke_width));
    WireShape s = MakeShape(1, l, t, r, b, rgba, aa, stroke_width);
    std::memcpy(s.radii, radii.data(), sizeof(s.radii));
    PushShape(s);
  }

  void AddUniformRRect(float l,
                       float t,
                       float r,
                       float b,
                       float rad,
                       std::array<float, 4> rgba,
                       float stroke_width = 0.0f,
                       bool aa = true) {
    AddRRect(l, t, r, b, {rad, rad, rad, rad, rad, rad, rad, rad}, rgba,
             stroke_width, aa);
  }

  void AddCircle(float cx,
                 float cy,
                 float rad,
                 std::array<float, 4> rgba,
                 float stroke_width = 0.0f,
                 bool aa = true) {
    dl.DrawCircle(DlPoint(cx, cy), rad, MakePaint(rgba, aa, stroke_width));
    WireShape s = MakeShape(2, cx - rad, cy - rad, cx + rad, cy + rad, rgba, aa,
                            stroke_width);
    std::fill(std::begin(s.radii), std::end(s.radii), rad);
    PushShape(s);
  }

  void AddOval(float l,
               float t,
               float r,
               float b,
               std::array<float, 4> rgba,
               float stroke_width = 0.0f,
               bool aa = true) {
    dl.DrawOval(DlRect::MakeLTRB(l, t, r, b),
                MakePaint(rgba, aa, stroke_width));
    PushShape(MakeShape(3, l, t, r, b, rgba, aa, stroke_width));
  }

  void AddRRectLinearGrad(float l,
                          float t,
                          float r,
                          float b,
                          float rad,
                          DlPoint start,
                          DlPoint end,
                          const std::vector<std::array<float, 4>>& colors,
                          const std::vector<float>& stops,
                          DlTileMode tile_mode = DlTileMode::kClamp,
                          float paint_alpha = 1.0f) {
    std::vector<DlColor> dl_colors;
    dl_colors.reserve(colors.size());
    for (const auto& c : colors) {
      dl_colors.push_back(DlColor::RGBA(c[0], c[1], c[2], c[3]));
    }
    auto source =
        DlColorSource::MakeLinear(start, end, dl_colors.size(),
                                  dl_colors.data(), stops.data(), tile_mode);
    DlPaint paint;
    paint.setAntiAlias(true);
    paint.setOpacity(paint_alpha);
    paint.setColorSource(source);
    dl.DrawRoundRect(
        DlRoundRect::MakeRectRadius(DlRect::MakeLTRB(l, t, r, b), rad), paint);

    const uint32_t g_first = static_cast<uint32_t>(tc.grad_stops.size());
    for (size_t i = 0; i < colors.size(); ++i) {
      WireGradStop gs = {};
      std::memcpy(gs.rgba, colors[i].data(), sizeof(gs.rgba));
      gs.stop = stops[i];
      tc.grad_stops.push_back(gs);
    }

    WireShape s = MakeShape(1, l, t, r, b, {0.0f, 0.0f, 0.0f, paint_alpha});
    s.tile_mode = static_cast<uint32_t>(tile_mode);
    s.grad_first = g_first;
    s.grad_count = static_cast<uint32_t>(colors.size());
    std::fill(std::begin(s.radii), std::end(s.radii), rad);
    WriteRect(s.grad_pts, start.x, start.y, end.x, end.y);
    PushShape(s);
  }

  void AddRRectBlur(float l,
                    float t,
                    float r,
                    float b,
                    float rad,
                    float sigma,
                    std::array<float, 4> rgba) {
    DlPaint paint = MakePaint(rgba);
    paint.setMaskFilter(DlBlurMaskFilter::Make(DlBlurStyle::kNormal, sigma));
    dl.DrawRoundRect(
        DlRoundRect::MakeRectRadius(DlRect::MakeLTRB(l, t, r, b), rad), paint);

    WireShape s = MakeShape(4, l, t, r, b, rgba);
    std::fill(std::begin(s.radii), std::end(s.radii), rad);
    s.blur_sigma = sigma;
    PushShape(s);
  }

  void AddPath(const DlPath& path, std::array<float, 4> rgba, bool aa = true) {
    dl.DrawPath(path, MakePaint(rgba, aa));
    const auto [e_first, e_count] = TessellatePathToEdges(path, tc.edges);
    const DlRect bounds = path.GetBounds();
    WireShape s = MakeShape(5, bounds.GetLeft(), bounds.GetTop(),
                            bounds.GetRight(), bounds.GetBottom(), rgba, aa);
    s.even_odd = path.GetFillType() == DlPathFillType::kOdd ? 1 : 0;
    s.edge_first = e_first;
    s.edge_count = e_count;
    PushShape(s);
  }

  void AddImageRect(const sk_sp<DlImage>& img,
                    uint32_t tex_idx,
                    DlRect src,
                    DlRect dst,
                    float opacity = 1.0f,
                    bool nearest = false) {
    DlPaint paint;
    paint.setAntiAlias(true);
    paint.setOpacity(opacity);
    dl.DrawImageRect(
        img, src, dst,
        nearest ? DlImageSampling::kNearestNeighbor : DlImageSampling::kLinear,
        &paint, DlSrcRectConstraint::kStrict);

    WireTexQuad q = {};
    q.mode = 0;
    q.tex_idx = tex_idx;
    q.nearest = nearest ? 1 : 0;
    q.strict = 1;
    q.clip_first = active_clip_first_;
    q.clip_count = active_clip_count_;
    WriteRect(q.dst, dst);
    WriteRect(q.src, src);
    q.rgba[0] = 1.0f;
    q.rgba[1] = 1.0f;
    q.rgba[2] = 1.0f;
    q.rgba[3] = opacity * active_opacity_;
    PushTexQuad(q);
  }

  void AddText(const std::string& text,
               float font_size,
               float x,
               float y,
               std::array<float, 4> rgba,
               float blur_sigma = 0.0f) {
    SkFont sk_font(typeface, font_size);
    sk_font.setSubpixel(true);
    auto blob = SkTextBlob::MakeFromString(text.c_str(), sk_font);
    auto frame = MakeTextFrameFromTextBlobSkia(blob);

    DlPaint paint = MakePaint(rgba);
    if (blur_sigma > 0.0f) {
      paint.setMaskFilter(
          DlBlurMaskFilter::Make(DlBlurStyle::kNormal, blur_sigma));
    }
    dl.DrawText(DlTextImpeller::Make(frame), x, y, paint);

    // Reserve a placeholder step that ResolvePendingTexts fills once Impeller
    // populates the glyph atlas for this case.
    const size_t step_idx = tc.steps.size();
    tc.steps.push_back({1, 0, blur_sigma > 0.0f ? 0u : 1u, 0, 0});
    auto folded = rgba;
    folded[3] *= active_opacity_;
    tc.pending_texts.push_back({.frame = std::move(frame),
                                .x = x,
                                .y = y,
                                .rgba = folded,
                                .blur_sigma = blur_sigma,
                                .clip_first = active_clip_first_,
                                .clip_count = active_clip_count_,
                                .step_placeholder = step_idx});
  }

  void BeginClipRect(float l, float t, float r, float b) {
    PushClipScope(0, l, t, r, b);
    dl.Save();
    dl.ClipRect(DlRect::MakeLTRB(l, t, r, b), DlClipOp::kIntersect, false);
  }

  void BeginClipRRect(float l, float t, float r, float b, float rad) {
    const uint32_t idx = PushClipScope(1, l, t, r, b);
    std::fill(std::begin(tc.clips[idx].radii), std::end(tc.clips[idx].radii),
              rad);
    dl.Save();
    dl.ClipRoundRect(
        DlRoundRect::MakeRectRadius(DlRect::MakeLTRB(l, t, r, b), rad),
        DlClipOp::kIntersect, true);
  }

  void BeginClipOval(float l, float t, float r, float b) {
    PushClipScope(2, l, t, r, b);
    dl.Save();
    dl.ClipOval(DlRect::MakeLTRB(l, t, r, b), DlClipOp::kIntersect, true);
  }

  void BeginClipPath(const DlPath& path) {
    const auto [e_first, e_count] = TessellatePathToEdges(path, tc.edges);
    const DlRect bounds = path.GetBounds();
    const uint32_t idx = PushClipScope(3, bounds.GetLeft(), bounds.GetTop(),
                                       bounds.GetRight(), bounds.GetBottom());
    tc.clips[idx].even_odd = path.GetFillType() == DlPathFillType::kOdd ? 1 : 0;
    tc.clips[idx].edge_first = e_first;
    tc.clips[idx].edge_count = e_count;
    dl.Save();
    dl.ClipPath(path, DlClipOp::kIntersect, false);
  }

  void EndClip() {
    dl.Restore();
    const ClipScope prev = clip_stack_.back();
    clip_stack_.pop_back();
    active_clip_first_ = prev.first;
    active_clip_count_ = prev.count;
  }

  void BeginOpacityLayer(float l, float t, float r, float b, float opacity) {
    DlPaint layer_paint;
    layer_paint.setOpacity(opacity);
    dl.SaveLayer(DlRect::MakeLTRB(l, t, r, b), &layer_paint);
    opacity_stack_.push_back(active_opacity_);
    active_opacity_ *= opacity;
  }

  void EndOpacityLayer() {
    dl.Restore();
    active_opacity_ = opacity_stack_.back();
    opacity_stack_.pop_back();
  }

  TestCase Finish() {
    tc.dl = dl.Build();
    return std::move(tc);
  }

 private:
  struct ClipScope {
    uint32_t first = 0;
    uint32_t count = 0;
  };

  uint32_t PushClipScope(uint32_t kind, float l, float t, float r, float b) {
    const uint32_t idx = static_cast<uint32_t>(tc.clips.size());
    WireClip c = {};
    c.kind = kind;
    WriteRect(c.rect, l, t, r, b);
    tc.clips.push_back(c);
    clip_stack_.push_back({active_clip_first_, active_clip_count_});
    if (active_clip_count_ == 0) {
      active_clip_first_ = idx;
      active_clip_count_ = 1;
    } else {
      active_clip_count_ += 1;
    }
    return idx;
  }

  std::vector<ClipScope> clip_stack_;
  uint32_t active_clip_first_ = 0;
  uint32_t active_clip_count_ = 0;
  std::vector<float> opacity_stack_;
  float active_opacity_ = 1.0f;
};

// Extracts Impeller's populated alpha GlyphAtlas texture and resolves all
// pending text draws in `tc` into exact `WireTexQuad`s matching
// `TextContents::ComputeVertexData`.
void ResolvePendingTexts(TestCase& tc,
                         const std::shared_ptr<ContextVK>& context,
                         ContentContext& renderer) {
  if (tc.pending_texts.empty()) {
    return;
  }
  // Use a dedicated LazyGlyphAtlas so we never disturb Impeller's renderer
  // atlas.
  LazyGlyphAtlas local_atlas(TypographerContextSkia::Make());
  for (PendingTextDraw& pt : tc.pending_texts) {
    const Color c(pt.rgba[0], pt.rgba[1], pt.rgba[2], pt.rgba[3]);
    pt.props.tone_or_color = GlyphProperties::ComputeTone(c);
    local_atlas.AddTextFrame(pt.frame, Point(pt.x, pt.y), Matrix(), pt.props);
  }
  const std::shared_ptr<GlyphAtlas>& atlas = local_atlas.CreateOrGetGlyphAtlas(
      *context, renderer.GetTransientsDataBuffer(),
      GlyphAtlas::Type::kAlphaBitmap);
  [[maybe_unused]] auto flushed = context->FlushCommandBuffers();
  [[maybe_unused]] auto wait_atlas = context->GetDevice().waitIdle();
  renderer.ResetTransientsBuffers();
  if (!atlas || !atlas->IsValid() || !atlas->GetTexture()) {
    std::cerr << "GlyphAtlas missing for " << tc.name << "\n";
    std::exit(1);
  }
  auto atlas_tex = atlas->GetTexture();
  const ISize asize = atlas_tex->GetSize();
  const PixelFormat fmt = atlas_tex->GetTextureDescriptor().format;
  const size_t bpp =
      (fmt == PixelFormat::kA8UNormInt || fmt == PixelFormat::kR8UNormInt) ? 1u
                                                                           : 4u;
  const size_t raw_bytes =
      static_cast<size_t>(asize.width) * asize.height * bpp;
  std::vector<uint8_t> raw =
      ReadbackTexture(context, atlas_tex, raw_bytes, tc.name);

  WireTexture wt;
  wt.width = asize.width;
  wt.height = asize.height;
  if (bpp == 1u) {
    wt.rgba8.resize(raw.size() * 4u);
    for (size_t i = 0; i < raw.size(); ++i) {
      std::fill_n(&wt.rgba8[i * 4], 4, raw[i]);
    }
  } else {
    wt.rgba8 = std::move(raw);
  }
  const uint32_t atlas_tex_idx = static_cast<uint32_t>(tc.textures.size());
  tc.textures.push_back(std::move(wt));

  for (const PendingTextDraw& pt : tc.pending_texts) {
    const uint32_t q_first = static_cast<uint32_t>(tc.tex_quads.size());
    const Matrix frame_transform = Matrix::MakeTranslation({pt.x, pt.y, 0});
    const Rational rounded_scale =
        TextFrame::RoundScaledFontSize(frame_transform.GetMaxBasisLengthXY());
    const Point screen_offset(pt.x, pt.y);

    for (const TextRun& run : pt.frame->GetRuns()) {
      const impeller::Font& font = run.GetFont();
      const ScaledFont scaled_font{.font = font, .scale = rounded_scale};
      const FontGlyphAtlas* font_atlas = atlas->GetFontGlyphAtlas(scaled_font);
      if (!font_atlas) {
        continue;
      }
      const auto align = font.GetAxisAlignment();
      const Point subpixel_adj(
          (align == AxisAlignment::kX || align == AxisAlignment::kAll) ? 0.125f
                                                                       : 0.5f,
          (align == AxisAlignment::kY || align == AxisAlignment::kAll) ? 0.125f
                                                                       : 0.5f);
      for (const TextRun::GlyphPosition& gp : run.GetGlyphPositions()) {
        SubpixelPosition subpixel =
            TextFrame::ComputeSubpixelPosition(gp, align, frame_transform);
        SubpixelGlyph sg(gp.glyph, subpixel, pt.props);
        auto maybe_fb = font_atlas->FindGlyphBounds(sg);
        if (!maybe_fb.has_value() || maybe_fb->is_placeholder) {
          continue;
        }
        const FrameBounds& fb = *maybe_fb;
        const Point unrounded = fb.glyph_bounds.GetLeftTop() + gp.position;
        const Point origin = (screen_offset + unrounded + subpixel_adj).Floor();
        const Point p0 = origin.Round();
        const Point p1 = (origin + Point(fb.glyph_bounds.GetSize().width,
                                         fb.glyph_bounds.GetSize().height))
                             .Round();

        WireTexQuad q = {};
        q.mode = pt.blur_sigma > 0.0f ? 3u : 1u;
        q.tex_idx = atlas_tex_idx;
        q.nearest = pt.blur_sigma > 0.0f ? 0u : 1u;
        q.strict = 1;
        q.clip_first = pt.clip_first;
        q.clip_count = pt.clip_count;
        q.use_alpha_channel = 0;  // read .r
        q.gamma_correct = pt.blur_sigma > 0.0f ? 0u : 1u;
        WriteRect(q.dst, p0.x, p0.y, p1.x, p1.y);
        WriteRect(q.src, fb.atlas_bounds);
        std::memcpy(q.rgba, pt.rgba.data(), sizeof(q.rgba));
        q.blur_sigma = pt.blur_sigma;
        tc.tex_quads.push_back(q);
      }
    }
    const uint32_t q_count =
        static_cast<uint32_t>(tc.tex_quads.size()) - q_first;
    tc.steps[pt.step_placeholder] = {
        1, atlas_tex_idx, pt.blur_sigma > 0.0f ? 0u : 1u, q_first, q_count};
  }
}

DlPath MakeStarPath(float cx,
                    float cy,
                    float r_outer,
                    float r_inner,
                    int points,
                    DlPathFillType fill_type) {
  DlPathBuilder pb;
  pb.SetFillType(fill_type);
  const float pi = 3.14159265358979323846f;
  for (int i = 0; i < points * 2; ++i) {
    const float angle = -pi * 0.5f + static_cast<float>(i) * pi / points;
    const float rad = (i % 2 == 0) ? r_outer : r_inner;
    const DlPoint p(cx + rad * std::cos(angle), cy + rad * std::sin(angle));
    if (i == 0) {
      pb.MoveTo(p);
    } else {
      pb.LineTo(p);
    }
  }
  pb.Close();
  return pb.TakePath();
}

DlPath MakeChevronPath(float x, float y, float s) {
  DlPathBuilder pb;
  pb.MoveTo({x, y});
  pb.LineTo({x + s * 0.25f, y});
  pb.LineTo({x + s, y + s * 0.5f});
  pb.LineTo({x + s * 0.25f, y + s});
  pb.LineTo({x, y + s});
  pb.LineTo({x + s * 0.72f, y + s * 0.5f});
  pb.Close();
  return pb.TakePath();
}

std::vector<TestCase> BuildAllCases(const std::shared_ptr<ContextVK>& ctx,
                                    const sk_sp<SkTypeface>& typeface) {
  std::vector<TestCase> cases;

  // 1. drawRect
  {
    CaseBuilder b("01_drawRect_solid_alpha_subpixel");
    b.ClearBg(0.08f, 0.10f, 0.14f, 1.0f);
    b.AddRect(24, 24, 220, 140, {0.92f, 0.28f, 0.24f, 1.0f}, true);
    b.AddRect(160, 80, 400, 260, {0.20f, 0.65f, 0.95f, 0.55f}, true);
    b.AddRect(30.3f, 290.7f, 240.6f, 380.2f, {0.35f, 0.88f, 0.45f, 0.85f},
              true);
    b.AddRect(280, 300, 480, 301, {1.0f, 1.0f, 1.0f, 0.9f}, true);
    b.AddRect(280, 340, 470, 460, {0.95f, 0.75f, 0.20f, 0.75f}, false);
    cases.push_back(b.Finish());
  }

  // 2. drawRoundRect
  {
    CaseBuilder b("02_drawRoundRect_uniform_asym_pill");
    b.ClearBg(0.07f, 0.08f, 0.11f, 1.0f);
    b.AddUniformRRect(24, 24, 230, 180, 28, {0.95f, 0.95f, 0.98f, 0.95f});
    b.AddRRect(260, 24, 488, 180, {48, 20, 12, 40, 36, 36, 8, 8},
               {0.25f, 0.55f, 0.98f, 0.90f});
    b.AddUniformRRect(32, 220, 480, 296, 120, {0.96f, 0.35f, 0.50f, 0.85f});
    b.AddUniformRRect(120, 260, 392, 460, 36, {0.20f, 0.85f, 0.72f, 0.50f});
    cases.push_back(b.Finish());
  }

  // 3. drawCircle + drawOval
  {
    CaseBuilder b("03_drawCircle_and_drawOval");
    b.ClearBg(0.06f, 0.07f, 0.09f, 1.0f);
    b.AddCircle(90, 90, 64, {0.96f, 0.42f, 0.22f, 1.0f});
    b.AddCircle(165, 130, 52, {0.22f, 0.70f, 0.98f, 0.60f});
    b.AddCircle(280, 70, 14, {0.95f, 0.95f, 0.95f, 1.0f});
    b.AddOval(280, 130, 488, 250, {0.45f, 0.88f, 0.40f, 0.90f});
    b.AddOval(40, 260, 190, 480, {0.82f, 0.40f, 0.95f, 0.85f});
    b.AddOval(220, 290, 470, 460, {0.98f, 0.82f, 0.25f, 0.55f});
    cases.push_back(b.Finish());
  }

  // 4. strokes
  {
    CaseBuilder b("04_strokes_rrect_and_circle");
    b.ClearBg(0.08f, 0.09f, 0.12f, 1.0f);
    b.AddUniformRRect(28, 28, 240, 210, 28, {0.20f, 0.24f, 0.30f, 0.85f});
    b.AddUniformRRect(28, 28, 240, 210, 28, {1.0f, 1.0f, 1.0f, 0.35f}, 1.0f);
    b.AddUniformRRect(272, 28, 484, 210, 32, {0.30f, 0.78f, 1.0f, 0.95f}, 2.0f);
    b.AddUniformRRect(28, 250, 240, 460, 40, {0.98f, 0.45f, 0.35f, 0.80f},
                      6.0f);
    b.AddCircle(330, 320, 56, {0.95f, 0.95f, 0.95f, 0.85f}, 1.0f);
    b.AddCircle(420, 360, 52, {0.35f, 0.92f, 0.55f, 0.90f}, 3.0f);
    b.AddCircle(350, 425, 42, {0.98f, 0.78f, 0.20f, 0.70f}, 8.0f);
    cases.push_back(b.Finish());
  }

  // 5. linear gradient basic
  {
    CaseBuilder b("05_linear_gradient_basic_and_alpha");
    b.ClearBg(0.10f, 0.10f, 0.12f, 1.0f);
    b.AddRRectLinearGrad(24, 24, 488, 120, 24, {24, 72}, {488, 72},
                         {{0.98f, 0.25f, 0.35f, 1.0f},
                          {0.98f, 0.80f, 0.20f, 1.0f},
                          {0.20f, 0.85f, 0.55f, 1.0f},
                          {0.22f, 0.50f, 0.98f, 1.0f}},
                         {0.0f, 0.33f, 0.66f, 1.0f});
    b.AddRRectLinearGrad(
        24, 150, 240, 480, 28, {132, 150}, {132, 480},
        {{1.0f, 0.40f, 0.80f, 0.95f}, {0.20f, 0.90f, 1.0f, 0.15f}},
        {0.0f, 1.0f});
    b.AddRRectLinearGrad(
        268, 150, 488, 480, 36, {268, 150}, {488, 480},
        {{0.15f, 0.20f, 0.95f, 1.0f}, {0.95f, 0.50f, 0.15f, 1.0f}},
        {0.0f, 1.0f}, DlTileMode::kClamp, 0.8f);
    cases.push_back(b.Finish());
  }

  // 6. linear gradient tile modes
  {
    CaseBuilder b("06_linear_gradient_tile_modes");
    b.ClearBg(0.08f, 0.08f, 0.10f, 1.0f);
    const std::vector<std::array<float, 4>> cols = {
        {0.95f, 0.25f, 0.30f, 1.0f}, {0.20f, 0.70f, 0.98f, 1.0f}};
    const std::vector<float> stops = {0.0f, 1.0f};
    b.AddRRectLinearGrad(24, 24, 488, 118, 18, {150, 70}, {320, 70}, cols,
                         stops, DlTileMode::kClamp);
    b.AddRRectLinearGrad(24, 140, 488, 234, 18, {150, 187}, {260, 187}, cols,
                         stops, DlTileMode::kRepeat);
    b.AddRRectLinearGrad(24, 256, 488, 350, 18, {150, 303}, {260, 303}, cols,
                         stops, DlTileMode::kMirror);
    b.AddRRectLinearGrad(24, 372, 488, 466, 18, {160, 419}, {350, 419}, cols,
                         stops, DlTileMode::kDecal);
    cases.push_back(b.Finish());
  }

  // 7. rrect blur mask shadows
  {
    CaseBuilder b("07_rrect_blur_mask_shadows");
    b.ClearBg(0.88f, 0.90f, 0.93f, 1.0f);
    b.AddRRectBlur(48, 48, 224, 184, 24, 4.0f, {0.0f, 0.0f, 0.0f, 0.55f});
    b.AddUniformRRect(48, 40, 224, 176, 24, {1.0f, 1.0f, 1.0f, 1.0f});
    b.AddRRectBlur(284, 56, 464, 196, 36, 12.0f, {0.05f, 0.15f, 0.45f, 0.65f});
    b.AddUniformRRect(284, 44, 464, 184, 36, {0.97f, 0.98f, 1.0f, 1.0f});
    b.AddRRectBlur(80, 280, 432, 432, 32, 22.0f, {0.0f, 0.0f, 0.0f, 0.50f});
    b.AddUniformRRect(80, 268, 432, 420, 32, {0.16f, 0.19f, 0.24f, 1.0f});
    cases.push_back(b.Finish());
  }

  // 8. drawPath
  {
    CaseBuilder b("08_drawPath_icons_and_winding");
    b.ClearBg(0.07f, 0.08f, 0.11f, 1.0f);
    b.AddPath(MakeChevronPath(40, 40, 140), {0.95f, 0.96f, 0.98f, 0.95f});
    b.AddPath(MakeStarPath(350, 120, 90, 38, 5, DlPathFillType::kNonZero),
              {0.98f, 0.78f, 0.22f, 1.0f});
    {
      DlPathBuilder pb;
      pb.SetFillType(DlPathFillType::kOdd);
      pb.AddOval(DlRect::MakeLTRB(48, 248, 228, 428));
      pb.AddOval(DlRect::MakeLTRB(96, 296, 180, 380));
      b.AddPath(pb.TakePath(), {0.25f, 0.78f, 0.98f, 0.90f});
    }
    {
      DlPathBuilder pb;
      pb.SetFillType(DlPathFillType::kOdd);
      pb.AddRoundRect(DlRoundRect::MakeRectRadius(
          DlRect::MakeLTRB(268, 248, 468, 448), 28));
      pb.AddRoundRect(DlRoundRect::MakeRectRadius(
          DlRect::MakeLTRB(308, 288, 428, 408), 16));
      b.AddPath(pb.TakePath(), {0.95f, 0.35f, 0.55f, 0.75f});
    }
    cases.push_back(b.Finish());
  }

  // 9. clips
  {
    CaseBuilder b("09_clips_rect_rrect_oval_path");
    b.ClearBg(0.06f, 0.07f, 0.10f, 1.0f);
    b.BeginClipRect(28, 28, 220, 180);
    b.AddCircle(124, 104, 120, {0.95f, 0.35f, 0.25f, 0.90f});
    b.EndClip();
    b.BeginClipRRect(272, 28, 484, 210, 36);
    b.AddRRectLinearGrad(
        250, 10, 500, 230, 0, {272, 28}, {484, 210},
        {{0.20f, 0.85f, 0.70f, 1.0f}, {0.25f, 0.35f, 0.98f, 1.0f}},
        {0.0f, 1.0f});
    b.EndClip();
    b.BeginClipOval(32, 250, 236, 470);
    b.AddRect(20, 240, 250, 480, {0.96f, 0.72f, 0.22f, 0.90f});
    b.AddRect(20, 340, 250, 390, {0.15f, 0.20f, 0.30f, 0.85f});
    b.EndClip();
    b.BeginClipPath(
        MakeStarPath(378, 360, 110, 48, 5, DlPathFillType::kNonZero));
    b.BeginClipRect(310, 280, 480, 460);
    b.AddRect(260, 240, 490, 480, {0.75f, 0.35f, 0.98f, 0.92f});
    b.EndClip();
    b.EndClip();
    cases.push_back(b.Finish());
  }

  // 10. drawImageRect: 1:1, upscale, downscale, sub-rect crop, alpha,
  // clipRoundRect.
  {
    CaseBuilder b("10_drawImageRect_scale_crop_clip");
    b.ClearBg(0.07f, 0.08f, 0.11f, 1.0f);
    auto [img, wt] = MakeTestImage(ctx, 128, 128);
    b.tc.textures.push_back(std::move(wt));
    // 1:1 copy.
    b.AddImageRect(img, 0, DlRect::MakeWH(128, 128),
                   DlRect::MakeXYWH(24, 24, 128, 128), 1.0f, true);
    // Upscale with linear filter + clipRoundRect (app icon!).
    b.BeginClipRRect(184, 24, 488, 240, 36);
    b.AddImageRect(img, 0, DlRect::MakeWH(128, 128),
                   DlRect::MakeLTRB(184, 24, 488, 240), 0.90f, false);
    b.EndClip();
    // Sub-rect crop + downscale + translucent.
    b.AddImageRect(img, 0, DlRect::MakeLTRB(16, 16, 112, 112),
                   DlRect::MakeXYWH(24, 280, 200, 196), 0.65f, false);
    b.AddImageRect(img, 0, DlRect::MakeWH(128, 128),
                   DlRect::MakeXYWH(264, 280, 224, 196), 1.0f, false);
    cases.push_back(b.Finish());
  }

  // 11. drawText: crisp NotoSans at 14px, 24px, 48px, white/dark/colored/alpha
  // + clipRect.
  {
    CaseBuilder b("11_drawText_crisp_colors_and_clip", typeface);
    b.ClearBg(0.06f, 0.07f, 0.10f, 1.0f);
    b.AddUniformRRect(24, 24, 488, 140, 24, {0.14f, 0.17f, 0.24f, 1.0f});
    b.AddText("12:34", 56.0f, 48.0f, 104.0f, {1.0f, 1.0f, 1.0f, 1.0f});
    b.AddText("Denial OS", 28.0f, 236.0f, 96.0f, {0.35f, 0.78f, 1.0f, 0.95f});
    b.AddText("Wi-Fi  Bluetooth  5G  Battery 94%", 16.0f, 32.0f, 190.0f,
              {0.92f, 0.94f, 0.98f, 0.85f});
    b.AddUniformRRect(24, 224, 488, 340, 20, {0.94f, 0.95f, 0.97f, 1.0f});
    b.AddText("Dark text on light card", 24.0f, 44.0f, 290.0f,
              {0.08f, 0.10f, 0.14f, 1.0f});
    // Clipped text.
    b.BeginClipRect(32, 370, 300, 470);
    b.AddText("Clipped scrolling label text overflow", 22.0f, 36.0f, 425.0f,
              {0.98f, 0.65f, 0.25f, 0.90f});
    b.EndClip();
    cases.push_back(b.Finish());
  }

  // 12. drawText[blur_mask]: shadowed app labels (exact Denial home_app_tile
  // style!).
  {
    CaseBuilder b("12_drawText_blur_mask_shadows", typeface);
    b.ClearBg(0.28f, 0.44f, 0.68f, 1.0f);
    // Row 1: sigma=3.0 dark drop shadow + crisp white text.
    b.AddText("Settings", 22.0f, 48.0f, 102.0f, {0.0f, 0.0f, 0.0f, 0.65f},
              3.0f);
    b.AddText("Settings", 22.0f, 48.0f, 100.0f, {1.0f, 1.0f, 1.0f, 1.0f});
    b.AddText("Browser", 22.0f, 240.0f, 102.0f, {0.0f, 0.0f, 0.0f, 0.65f},
              3.0f);
    b.AddText("Browser", 22.0f, 240.0f, 100.0f, {1.0f, 1.0f, 1.0f, 1.0f});
    // Row 2: sigma=5.0 lock-screen clock shadow + crisp white clock.
    b.AddText("12:34", 72.0f, 130.0f, 284.0f, {0.0f, 0.0f, 0.0f, 0.55f}, 5.0f);
    b.AddText("12:34", 72.0f, 130.0f, 280.0f, {1.0f, 1.0f, 1.0f, 1.0f});
    // Row 3: sigma=2.0 small 14px app grid labels.
    b.AddText("Camera   Gallery   Terminal   Files", 14.0f, 48.0f, 402.0f,
              {0.0f, 0.0f, 0.0f, 0.70f}, 2.0f);
    b.AddText("Camera   Gallery   Terminal   Files", 14.0f, 48.0f, 400.0f,
              {1.0f, 1.0f, 1.0f, 1.0f});
    cases.push_back(b.Finish());
  }

  // 13. saveLayer[opacity] (non-overlapping children folded zero-offscreen!).
  {
    CaseBuilder b("13_saveLayer_opacity_folded", typeface);
    b.ClearBg(0.08f, 0.10f, 0.14f, 1.0f);
    b.BeginOpacityLayer(20, 20, 492, 492, 0.45f);
    b.AddUniformRRect(32, 32, 224, 180, 24, {0.95f, 0.35f, 0.30f, 1.0f});
    b.AddUniformRRect(264, 32, 480, 180, 24, {0.25f, 0.75f, 0.98f, 0.80f});
    b.AddCircle(128, 320, 72, {0.40f, 0.92f, 0.55f, 1.0f});
    b.AddPath(MakeChevronPath(290, 260, 120), {0.98f, 0.80f, 0.25f, 1.0f});
    b.AddText("Faded Layer Text", 26.0f, 120.0f, 456.0f,
              {1.0f, 1.0f, 1.0f, 1.0f});
    b.EndOpacityLayer();
    cases.push_back(b.Finish());
  }

  // 14. Full Ivan Resolution (1080x2400) Realistic Home + App Drawer Stress
  // Benchmark combining ALL op families (shapes + borders + gradients + shadows
  // + icons + images + text + shadowed text labels = 200+ ops!).
  {
    CaseBuilder b("14_bench_ivan_1080x2400_full_ui", typeface, 1080, 2400);
    b.tc.warmup_iters = 5;
    b.tc.bench_iters = 30;
    auto [img, wt] = MakeTestImage(ctx, 128, 128);
    b.tc.textures.push_back(std::move(wt));
    b.ClearBg(0.04f, 0.05f, 0.08f, 1.0f);
    // Status bar text.
    b.AddText("12:34", 34.0f, 48.0f, 76.0f, {1.0f, 1.0f, 1.0f, 0.95f});
    b.AddText("5G  94%", 30.0f, 890.0f, 76.0f, {1.0f, 1.0f, 1.0f, 0.90f});
    // Drawer sheet + border.
    b.AddUniformRRect(24, 140, 1056, 2360, 48, {0.10f, 0.12f, 0.16f, 0.94f});
    b.AddUniformRRect(24, 140, 1056, 2360, 48, {1.0f, 1.0f, 1.0f, 0.16f}, 1.5f);
    // Search bar with shadow + linear gradient + border + label.
    b.AddRRectBlur(56, 184, 1024, 284, 32, 10.0f, {0.0f, 0.0f, 0.0f, 0.40f});
    b.AddRRectLinearGrad(
        56, 180, 1024, 280, 32, {56, 230}, {1024, 230},
        {{0.16f, 0.19f, 0.26f, 0.95f}, {0.20f, 0.24f, 0.34f, 0.95f}},
        {0.0f, 1.0f});
    b.AddUniformRRect(56, 180, 1024, 280, 32, {1.0f, 1.0f, 1.0f, 0.22f}, 1.0f);
    b.AddText("Search apps...", 32.0f, 96.0f, 242.0f,
              {1.0f, 1.0f, 1.0f, 0.55f});
    // 5x7 = 35 app tiles with image icon, border, badge, and shadowed label!
    const char* labels[5] = {"Settings", "Browser", "Camera", "Files", "Music"};
    for (int row = 0; row < 7; ++row) {
      for (int col = 0; col < 5; ++col) {
        const float x = 58.0f + col * 198.0f;
        const float y = 320.0f + row * 280.0f;
        b.BeginClipRRect(x, y, x + 168, y + 168, 36);
        b.AddImageRect(img, 0, DlRect::MakeWH(128, 128),
                       DlRect::MakeLTRB(x, y, x + 168, y + 168));
        b.EndClip();
        b.AddUniformRRect(x, y, x + 168, y + 168, 36, {1.0f, 1.0f, 1.0f, 0.20f},
                          1.0f);
        if ((row + col) % 3 == 0) {
          b.AddPath(MakeChevronPath(x + 116, y + 116, 36),
                    {1.0f, 1.0f, 1.0f, 0.85f});
        }
        b.AddText(labels[col], 26.0f, x + 16.0f, y + 210.0f,
                  {0.0f, 0.0f, 0.0f, 0.65f}, 2.5f);
        b.AddText(labels[col], 26.0f, x + 16.0f, y + 208.0f,
                  {1.0f, 1.0f, 1.0f, 0.95f});
      }
    }
    cases.push_back(b.Finish());
  }

  return cases;
}

template <typename T>
void WritePod(std::ofstream& out, const T& val) {
  out.write(reinterpret_cast<const char*>(&val), sizeof(T));
}

template <typename T>
void WriteVec(std::ofstream& out, const std::vector<T>& v) {
  const uint32_t n = static_cast<uint32_t>(v.size());
  WritePod(out, n);
  if (n > 0) {
    out.write(reinterpret_cast<const char*>(v.data()), n * sizeof(T));
  }
}

}  // namespace

int main(int argc, char** argv) {
  const std::string out_path = argc > 1 ? argv[1] : "/tmp/denial_op_golden.bin";

  void* vk_lib = dlopen("libvulkan.so.1", RTLD_NOW | RTLD_LOCAL);
  if (!vk_lib) {
    std::cerr << "Failed to dlopen libvulkan.so.1: " << dlerror() << "\n";
    return 1;
  }
  auto proc_addr = reinterpret_cast<PFN_vkGetInstanceProcAddr>(
      dlsym(vk_lib, "vkGetInstanceProcAddr"));
  if (!proc_addr) {
    std::cerr << "Failed to find vkGetInstanceProcAddr\n";
    return 1;
  }

  ContextVK::Settings settings;
  settings.proc_address_callback = proc_addr;
  settings.shader_libraries_data = {
      std::make_shared<fml::NonOwnedMapping>(impeller_entity_shaders_vk_data,
                                             impeller_entity_shaders_vk_length),
      std::make_shared<fml::NonOwnedMapping>(impeller_modern_shaders_vk_data,
                                             impeller_modern_shaders_vk_length),
      std::make_shared<fml::NonOwnedMapping>(
          impeller_framebuffer_blend_shaders_vk_data,
          impeller_framebuffer_blend_shaders_vk_length),
  };
  settings.cache_directory = fml::paths::GetCachesDirectory();
  settings.enable_validation = false;

  auto context = ContextVK::Create(std::move(settings));
  if (!context || !context->IsValid()) {
    std::cerr << "Failed to create Impeller ContextVK\n";
    return 1;
  }
  std::cout << "Impeller Vulkan GPU: " << context->DescribeGpuModel() << "\n";

  ContentContext renderer(context, TypographerContextSkia::Make());
  if (!renderer.IsValid()) {
    std::cerr << "Failed to create Impeller ContentContext\n";
    return 1;
  }

  sk_sp<SkFontMgr> font_mgr = txt::GetDefaultFontManager();
  constexpr const char* kFontPaths[] = {
      "/usr/share/fonts/noto/NotoSans-Regular.ttf",
      "/usr/share/fonts/truetype/noto/NotoSans-Regular.ttf",
      "/usr/share/fonts/TTF/DejaVuSans.ttf",
      "/usr/share/fonts/truetype/dejavu/DejaVuSans.ttf",
      "/usr/share/fonts/Adwaita/AdwaitaSans-Regular.ttf",
      "/usr/share/fonts/liberation/LiberationSans-Regular.ttf",
      "/usr/share/fonts/truetype/liberation/LiberationSans-Regular.ttf",
  };
  sk_sp<SkTypeface> typeface;
  for (const char* path : kFontPaths) {
    if (sk_sp<SkData> font_data = SkData::MakeFromFileName(path)) {
      typeface = font_mgr->makeFromData(font_data);
      if (typeface) {
        break;
      }
    }
  }
  if (!typeface) {
    typeface = font_mgr->legacyMakeTypeface(nullptr, SkFontStyle::Normal());
  }
  if (!typeface) {
    std::cerr << "Failed to load sans-serif font (tried " << kFontPaths[0]
              << " and system fallbacks)\n";
    return 1;
  }

  std::vector<TestCase> cases = BuildAllCases(context, typeface);
  std::ofstream out(out_path, std::ios::binary | std::ios::trunc);
  if (!out) {
    std::cerr << "Cannot open output file: " << out_path << "\n";
    return 1;
  }
  WritePod(out, kBundleMagic);
  const uint32_t num_cases = static_cast<uint32_t>(cases.size());
  WritePod(out, num_cases);

  for (TestCase& tc : cases) {
    const ISize size(tc.width, tc.height);
    TextureDescriptor desc;
    desc.storage_mode = StorageMode::kDevicePrivate;
    desc.format = PixelFormat::kR8G8B8A8UNormInt;
    desc.size = size;
    desc.usage = TextureUsage::kRenderTarget | TextureUsage::kShaderRead;
    auto texture = context->GetResourceAllocator()->CreateTexture(desc);
    if (!texture) {
      std::cerr << "Failed to allocate Impeller target for " << tc.name << "\n";
      return 1;
    }

    RenderTargetAllocator allocator(context->GetResourceAllocator());
    RenderTarget target = allocator.CreateOffscreenMSAA(
        *context, size, 1, "GoldenMSAA",
        RenderTarget::AttachmentConfigMSAA{
            .storage_mode = StorageMode::kDeviceTransient,
            .resolve_storage_mode = StorageMode::kDevicePrivate,
            .load_action = LoadAction::kClear,
            .store_action = StoreAction::kMultisampleResolve,
            .clear_color = Color::BlackTransparent()},
        RenderTarget::kDefaultStencilAttachmentConfig, nullptr, texture);

    auto render_once = [&]() -> std::pair<double, double> {
      const auto t0 = std::chrono::steady_clock::now();
      const bool ok =
          RenderToTarget(renderer, target, tc.dl, Rect::MakeSize(size),
                         /*reset_host_buffer=*/true,
                         /*is_onscreen=*/false);
      const auto t1 = std::chrono::steady_clock::now();
      if (!ok) {
        std::cerr << "RenderToTarget failed for " << tc.name << "\n";
        std::exit(1);
      }
      [[maybe_unused]] auto wait_res = context->GetDevice().waitIdle();
      const auto t2 = std::chrono::steady_clock::now();
      const double cpu_us =
          std::chrono::duration<double, std::micro>(t1 - t0).count();
      const double total_us =
          std::chrono::duration<double, std::micro>(t2 - t0).count();
      return {cpu_us, total_us};
    };

    for (uint32_t i = 0; i < tc.warmup_iters; ++i) {
      render_once();
    }
    double sum_cpu = 0.0;
    double sum_total = 0.0;
    for (uint32_t i = 0; i < tc.bench_iters; ++i) {
      const auto [cpu_us, total_us] = render_once();
      sum_cpu += cpu_us;
      sum_total += total_us;
    }
    const double avg_cpu_us = sum_cpu / tc.bench_iters;
    const double avg_total_us = sum_total / tc.bench_iters;

    // Resolve text frames into atlas quads using the populated LazyGlyphAtlas.
    ResolvePendingTexts(tc, context, renderer);

    // Read back golden RGBA8 pixels.
    const size_t byte_len = static_cast<size_t>(tc.width) * tc.height * 4u;
    const std::vector<uint8_t> px =
        ReadbackTexture(context, texture, byte_len, tc.name);

    std::printf(
        "  %-36s %4ux%-4u shapes=%3zu texq=%3zu  Impeller cpu=%6.1f us  "
        "sync=%6.1f us\n",
        tc.name.c_str(), tc.width, tc.height, tc.shapes.size(),
        tc.tex_quads.size(), avg_cpu_us, avg_total_us);

    // Serialize case (DLG2).
    const uint32_t name_len = static_cast<uint32_t>(tc.name.size());
    WritePod(out, name_len);
    out.write(tc.name.data(), name_len);
    WritePod(out, tc.width);
    WritePod(out, tc.height);
    WritePod(out, avg_cpu_us);
    WritePod(out, avg_total_us);
    WriteVec(out, tc.shapes);
    WriteVec(out, tc.grad_stops);
    WriteVec(out, tc.clips);
    WriteVec(out, tc.edges);
    const uint32_t n_tex = static_cast<uint32_t>(tc.textures.size());
    WritePod(out, n_tex);
    for (const WireTexture& wt : tc.textures) {
      WritePod(out, wt.width);
      WritePod(out, wt.height);
      out.write(reinterpret_cast<const char*>(wt.rgba8.data()),
                wt.rgba8.size());
    }
    WriteVec(out, tc.tex_quads);
    WriteVec(out, tc.steps);
    out.write(reinterpret_cast<const char*>(px.data()), byte_len);
  }

  out.flush();
  context->Shutdown();
  std::cout << "Wrote " << cases.size() << " Impeller golden cases to "
            << out_path << "\n";
  return 0;
}
