// Copyright 2013 The Flutter Authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "impeller/entity/render_target_cache.h"

#include <algorithm>
#include <array>
#include <chrono>
#include <cstdlib>
#include <utility>

#include "impeller/core/formats.h"
#include "impeller/renderer/context.h"
#include "impeller/renderer/render_target.h"

namespace impeller {

namespace {

bool IsGlassTargetRetentionRequested() {
  static const bool requested = [] {
    const char* value = std::getenv("DENIA_GLASS_RETAIN_TARGETS");
    return value && value[0] == '1' && value[1] == '\0';
  }();
  return requested;
}

bool IsGlassTargetRetentionByBudgetRequested() {
  static const bool requested = [] {
    const char* value = std::getenv("DENIA_GLASS_RETAIN_TARGETS_BY_BUDGET");
    return value && value[0] == '1' && value[1] == '\0';
  }();
  return requested;
}

size_t AttachmentBytes(const RenderTarget& target) {
  const auto color = target.GetColorAttachment(0);
  const auto& depth = target.GetDepthAttachment();
  const auto& stencil = target.GetStencilAttachment();
  const std::array<std::shared_ptr<Texture>, 4> textures = {
      color.texture, color.resolve_texture, depth ? depth->texture : nullptr,
      stencil ? stencil->texture : nullptr};
  size_t bytes = 0;
  for (size_t i = 0; i < textures.size(); i++) {
    if (!textures[i] || std::find(textures.begin(), textures.begin() + i,
                                  textures[i]) != textures.begin() + i) {
      continue;
    }
    const auto& desc = textures[i]->GetTextureDescriptor();
    // Include the sample count, but count aliased depth/stencil and implicit
    // resolve views only once. This is a storage estimate, not a driver query.
    bytes += desc.GetByteSizeOfAllMipLevels() *
             static_cast<size_t>(desc.sample_count);
  }
  return bytes;
}

size_t MotionRetentionBytes(const Context& context,
                            std::string_view label,
                            const RenderTarget& target,
                            bool retain_non_memoryless_vulkan) {
  if (retain_non_memoryless_vulkan &&
      context.GetBackendType() == Context::BackendType::kVulkan &&
      !context.GetCapabilities()->SupportsDeviceTransientTextures()) {
    return AttachmentBytes(target);
  }
  return IsGlassTargetRetentionRequested() &&
                 (label == "Denial pooled glass layer" ||
                  label == "Denial pooled glass material") &&
                 context.GetBackendType() == Context::BackendType::kOpenGLES
             ? AttachmentBytes(target)
             : 0;
}

}  // namespace

RenderTargetCache::RenderTargetCache(std::shared_ptr<Allocator> allocator,
                                     uint32_t keep_alive_frame_count,
                                     bool retain_non_memoryless_vulkan)
    : RenderTargetAllocator(std::move(allocator)),
      keep_alive_frame_count_(keep_alive_frame_count),
      retain_non_memoryless_vulkan_(retain_non_memoryless_vulkan) {}

void RenderTargetCache::Start() {
  if (frame_depth_++ > 0) {
    return;
  }
  cache_disabled_count_ = 0;
  allow_larger_next_request_ = false;
  for (auto& td : render_target_data_) {
    td.used_this_frame = false;
  }
}

void RenderTargetCache::End() {
  if (frame_depth_ > 0 && --frame_depth_ > 0) {
    return;
  }
  cache_disabled_count_ = 0;
  std::vector<RenderTargetData> retain;
  std::vector<RenderTargetData*> motion_idle;
  int64_t now_us = 0;
  auto now = [&] {
    if (now_us == 0) {
      now_us = now_us_for_testing_
                   ? now_us_for_testing_()
                   : std::chrono::duration_cast<std::chrono::microseconds>(
                         std::chrono::steady_clock::now().time_since_epoch())
                         .count();
    }
    return now_us;
  };

  const int64_t motion_idle_ttl_us =
      retain_non_memoryless_vulkan_ ? 5000000 : 2500000;
  for (RenderTargetData& td : render_target_data_) {
    if (td.used_this_frame) {
      if (td.motion_retained_bytes > 0) {
        td.motion_last_used_us = now();
      }
      retain.push_back(td);
    } else if (td.keep_alive_frame_count > 0) {
      td.keep_alive_frame_count--;
      retain.push_back(td);
    } else if (td.motion_retained_bytes > 0 &&
               (IsGlassTargetRetentionByBudgetRequested() ||
                now() - td.motion_last_used_us <= motion_idle_ttl_us)) {
      motion_idle.push_back(&td);
    }
  }
  // A moving clipped layer revisits a small set of padded sizes. Keeping
  // these GPU objects across animations avoids relying on a driver's
  // whole-second BO cache expiry and prevents synchronous kernel page-zeroing
  // stalls on shmem-backed iGPUs. Limit extra retention independently of the
  // existing active/four-frame cache, and prefer the most recently used sizes.
  std::sort(motion_idle.begin(), motion_idle.end(),
            [](const auto* a, const auto* b) {
              return a->motion_last_used_us > b->motion_last_used_us;
            });
  // A single 1080p 4x MSAA offscreen saveLayer target is ~71-75 MiB (color +
  // depth/stencil + resolve), so match DenialTrimSliceAttachments's 192 MiB
  // budget on non-memoryless desktop Vulkan while keeping idle TTL expiry so
  // idle RAM drops back cleanly.
  const size_t motion_idle_budget = retain_non_memoryless_vulkan_
                                        ? (192u * 1024u * 1024u)
                                        : (256u * 1024u * 1024u);
  size_t retained_bytes = 0;
  for (const auto* td : motion_idle) {
    if (td->motion_retained_bytes <= motion_idle_budget - retained_bytes) {
      retained_bytes += td->motion_retained_bytes;
      retain.push_back(*td);
    }
  }
  render_target_data_.swap(retain);
}

void RenderTargetCache::ReleaseCachedTargets() {
  render_target_data_.clear();
}

void RenderTargetCache::AllowLargerTargetForNextRequest() {
  allow_larger_next_request_ = true;
}

RenderTargetCache::RenderTargetData* RenderTargetCache::FindReusableTarget(
    const RenderTargetConfig& config,
    bool allow_larger) {
  RenderTargetData* larger = nullptr;
  for (RenderTargetData& render_target_data : render_target_data_) {
    if (render_target_data.used_this_frame) {
      continue;
    }
    const RenderTargetConfig& other = render_target_data.config;
    if (other == config) {
      return &render_target_data;
    }
    if (!allow_larger || other.size.width < config.size.width ||
        other.size.height < config.size.height ||
        other.size.Area() > 2 * config.size.Area()) {
      continue;
    }
    RenderTargetConfig resized = other;
    resized.size = config.size;
    if (resized == config &&
        (larger == nullptr || other.size.Area() < larger->config.size.Area())) {
      larger = &render_target_data;
    }
  }
  return larger;
}

void RenderTargetCache::DisableCache() {
  cache_disabled_count_++;
}

bool RenderTargetCache::CacheEnabled() const {
  return cache_disabled_count_ == 0;
}

void RenderTargetCache::EnableCache() {
  FML_DCHECK(cache_disabled_count_ > 0);
  if (cache_disabled_count_ == 0) {
    return;
  }
  cache_disabled_count_--;
}

void RenderTargetCache::Clear() {
  render_target_data_.clear();
}

RenderTarget RenderTargetCache::CreateOffscreen(
    const Context& context,
    ISize size,
    int mip_count,
    std::string_view label,
    RenderTarget::AttachmentConfig color_attachment_config,
    std::optional<RenderTarget::AttachmentConfig> stencil_attachment_config,
    const std::shared_ptr<Texture>& existing_color_texture,
    const std::shared_ptr<Texture>& existing_depth_stencil_texture,
    std::optional<PixelFormat> target_pixel_format) {
  const bool allow_larger = std::exchange(allow_larger_next_request_, false) &&
                            PooledTargetPaddingEnabled();
  if (size.IsEmpty()) {
    return {};
  }

  FML_DCHECK(existing_color_texture == nullptr &&
             existing_depth_stencil_texture == nullptr);
  auto config = RenderTargetConfig{
      .size = size,
      .mip_count = static_cast<size_t>(mip_count),
      .has_msaa = false,
      .has_depth_stencil = stencil_attachment_config.has_value(),
      .depth_stencil_storage_mode =
          stencil_attachment_config.has_value()
              ? stencil_attachment_config->storage_mode
              : StorageMode::kDeviceTransient,
  };

  if (CacheEnabled()) {
    if (RenderTargetData* render_target_data =
            FindReusableTarget(config, allow_larger)) {
      render_target_data->used_this_frame = true;
      render_target_data->keep_alive_frame_count = keep_alive_frame_count_;
      ColorAttachment color0 =
          render_target_data->render_target.GetColorAttachment(0);
      std::optional<DepthAttachment> depth =
          render_target_data->render_target.GetDepthAttachment();
      std::shared_ptr<Texture> depth_tex = depth ? depth->texture : nullptr;
      return RenderTargetAllocator::CreateOffscreen(
          context, render_target_data->config.size, mip_count, label,
          color_attachment_config, stencil_attachment_config, color0.texture,
          depth_tex, target_pixel_format);
    }
  }
  RenderTarget created_target = RenderTargetAllocator::CreateOffscreen(
      context, size, mip_count, label, color_attachment_config,
      stencil_attachment_config, nullptr, nullptr, target_pixel_format);
  if (!created_target.IsValid()) {
    return created_target;
  }
  if (CacheEnabled()) {
    render_target_data_.push_back(RenderTargetData{
        .used_this_frame = true,                            //
        .keep_alive_frame_count = keep_alive_frame_count_,  //
        .config = config,                                   //
        .render_target = created_target,                    //
        .motion_retained_bytes = MotionRetentionBytes(
            context, label, created_target, retain_non_memoryless_vulkan_),
    });
  }
  return created_target;
}

RenderTarget RenderTargetCache::CreateOffscreenMSAA(
    const Context& context,
    ISize size,
    int mip_count,
    std::string_view label,
    RenderTarget::AttachmentConfigMSAA color_attachment_config,
    std::optional<RenderTarget::AttachmentConfig> stencil_attachment_config,
    const std::shared_ptr<Texture>& existing_color_msaa_texture,
    const std::shared_ptr<Texture>& existing_color_resolve_texture,
    const std::shared_ptr<Texture>& existing_depth_stencil_texture,
    std::optional<PixelFormat> target_pixel_format) {
  const bool allow_larger = std::exchange(allow_larger_next_request_, false) &&
                            PooledTargetPaddingEnabled();
  if (size.IsEmpty()) {
    return {};
  }

  FML_DCHECK(existing_color_msaa_texture == nullptr &&
             existing_color_resolve_texture == nullptr &&
             existing_depth_stencil_texture == nullptr);
  auto config = RenderTargetConfig{
      .size = size,
      .mip_count = static_cast<size_t>(mip_count),
      .has_msaa = true,
      .has_depth_stencil = stencil_attachment_config.has_value(),
      .depth_stencil_storage_mode =
          stencil_attachment_config.has_value()
              ? stencil_attachment_config->storage_mode
              : StorageMode::kDeviceTransient,
  };
  if (CacheEnabled()) {
    if (RenderTargetData* render_target_data =
            FindReusableTarget(config, allow_larger)) {
      render_target_data->used_this_frame = true;
      render_target_data->keep_alive_frame_count = keep_alive_frame_count_;
      ColorAttachment color0 =
          render_target_data->render_target.GetColorAttachment(0);
      std::optional<DepthAttachment> depth =
          render_target_data->render_target.GetDepthAttachment();
      std::shared_ptr<Texture> depth_tex = depth ? depth->texture : nullptr;
      return RenderTargetAllocator::CreateOffscreenMSAA(
          context, render_target_data->config.size, mip_count, label,
          color_attachment_config, stencil_attachment_config, color0.texture,
          color0.resolve_texture, depth_tex, target_pixel_format);
    }
  }
  RenderTarget created_target = RenderTargetAllocator::CreateOffscreenMSAA(
      context, size, mip_count, label, color_attachment_config,
      stencil_attachment_config, nullptr, nullptr, nullptr,
      target_pixel_format);
  if (!created_target.IsValid()) {
    return created_target;
  }
  if (CacheEnabled()) {
    render_target_data_.push_back(RenderTargetData{
        .used_this_frame = true,                            //
        .keep_alive_frame_count = keep_alive_frame_count_,  //
        .config = config,                                   //
        .render_target = created_target,                    //
        .motion_retained_bytes = MotionRetentionBytes(
            context, label, created_target, retain_non_memoryless_vulkan_),
    });
  }
  return created_target;
}

size_t RenderTargetCache::CachedTextureCount() const {
  return render_target_data_.size();
}

void RenderTargetCache::SetNowUsForTesting(std::function<int64_t()> now_us_fn) {
  now_us_for_testing_ = std::move(now_us_fn);
}

}  // namespace impeller
