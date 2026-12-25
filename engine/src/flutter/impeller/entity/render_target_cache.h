// Copyright 2013 The Flutter Authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#ifndef FLUTTER_IMPELLER_ENTITY_RENDER_TARGET_CACHE_H_
#define FLUTTER_IMPELLER_ENTITY_RENDER_TARGET_CACHE_H_

#include <functional>
#include <string_view>

#include "impeller/renderer/render_target.h"

namespace impeller {

/// @brief An implementation of the [RenderTargetAllocator] that caches all
///        allocated texture data for at least one frame.
///
///        Any textures unused after [keep_alive_frame_count] frames are
///        discarded.
class RenderTargetCache : public RenderTargetAllocator {
 public:
  explicit RenderTargetCache(std::shared_ptr<Allocator> allocator,
                             uint32_t keep_alive_frame_count = 4,
                             bool retain_non_memoryless_vulkan = false);

  ~RenderTargetCache() = default;

  // |RenderTargetAllocator|
  void Start() override;

  // |RenderTargetAllocator|
  void End() override;

  // |RenderTargetAllocator|
  void ReleaseCachedTargets() override;

  // |RenderTargetAllocator|
  void AllowLargerTargetForNextRequest() override;

  // |RenderTargetAllocator|
  void DisableCache() override;

  // |RenderTargetAllocator|
  void EnableCache() override;

  // |RenderTargetAllocator|
  void Clear() override;

  RenderTarget CreateOffscreen(
      const Context& context,
      ISize size,
      int mip_count,
      std::string_view label = "Offscreen",
      RenderTarget::AttachmentConfig color_attachment_config =
          RenderTarget::kDefaultColorAttachmentConfig,
      std::optional<RenderTarget::AttachmentConfig> stencil_attachment_config =
          RenderTarget::kDefaultStencilAttachmentConfig,
      const std::shared_ptr<Texture>& existing_color_texture = nullptr,
      const std::shared_ptr<Texture>& existing_depth_stencil_texture = nullptr,
      std::optional<PixelFormat> target_pixel_format = std::nullopt) override;

  RenderTarget CreateOffscreenMSAA(
      const Context& context,
      ISize size,
      int mip_count,
      std::string_view label = "Offscreen MSAA",
      RenderTarget::AttachmentConfigMSAA color_attachment_config =
          RenderTarget::kDefaultColorAttachmentConfigMSAA,
      std::optional<RenderTarget::AttachmentConfig> stencil_attachment_config =
          RenderTarget::kDefaultStencilAttachmentConfig,
      const std::shared_ptr<Texture>& existing_color_msaa_texture = nullptr,
      const std::shared_ptr<Texture>& existing_color_resolve_texture = nullptr,
      const std::shared_ptr<Texture>& existing_depth_stencil_texture = nullptr,
      std::optional<PixelFormat> target_pixel_format = std::nullopt) override;

  // visible for testing.
  size_t CachedTextureCount() const;

  // Visible for testing. Overrides the monotonic clock (in microseconds) used
  // for idle motion-target TTL expiry.
  void SetNowUsForTesting(std::function<int64_t()> now_us_fn);

 private:
  struct RenderTargetData {
    bool used_this_frame;
    uint32_t keep_alive_frame_count;
    RenderTargetConfig config;
    RenderTarget render_target;
    // Optional short-lived retention of padded glass targets. The normal
    // per-frame cache still owns all other targets exactly as before.
    size_t motion_retained_bytes = 0;
    int64_t motion_last_used_us = 0;
  };

  bool CacheEnabled() const;

  // Returns the unused target to reuse for `config`, preferring an exact
  // size. With `allow_larger`, it may otherwise return the smallest unused
  // target with the same attachments that contains the size and has at most
  // twice its area.
  RenderTargetData* FindReusableTarget(const RenderTargetConfig& config,
                                       bool allow_larger);

  std::vector<RenderTargetData> render_target_data_;
  uint32_t keep_alive_frame_count_;
  bool retain_non_memoryless_vulkan_ = false;
  uint32_t cache_disabled_count_ = 0;
  // Frames open: a canvas replayed inside another (a picture snapshot taken
  // mid-frame) must not mark the outer frame's targets unused.
  uint32_t frame_depth_ = 0;
  bool allow_larger_next_request_ = false;
  std::function<int64_t()> now_us_for_testing_;

  RenderTargetCache(const RenderTargetCache&) = delete;

  RenderTargetCache& operator=(const RenderTargetCache&) = delete;

 public:
  /// Visible for testing.
  std::vector<RenderTargetData>::const_iterator GetRenderTargetDataBegin()
      const {
    return render_target_data_.begin();
  }

  /// Visible for testing.
  std::vector<RenderTargetData>::const_iterator GetRenderTargetDataEnd() const {
    return render_target_data_.end();
  }
};

}  // namespace impeller

#endif  // FLUTTER_IMPELLER_ENTITY_RENDER_TARGET_CACHE_H_
