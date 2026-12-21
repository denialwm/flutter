// Copyright 2013 The Flutter Authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include <chrono>
#include <cstring>
#include <memory>
#include <thread>
#include <vector>

#include "flutter/fml/file.h"
#include "flutter/fml/mapping.h"
#include "flutter/testing/testing.h"  // IWYU pragma: keep
#include "gtest/gtest.h"
#include "impeller/renderer/backend/vulkan/capabilities_vk.h"
#include "impeller/renderer/backend/vulkan/context_vk.h"
#include "impeller/renderer/backend/vulkan/pipeline_cache_data_vk.h"
#include "impeller/renderer/backend/vulkan/pipeline_library_vk.h"
#include "impeller/renderer/backend/vulkan/test/mock_vulkan.h"
#include "impeller/renderer/pipeline_descriptor.h"
#include "impeller/renderer/vertex_descriptor.h"

namespace impeller {
namespace testing {

namespace {

constexpr const char* kCacheFileName = "flutter.impeller.vkcache";

bool WaitForCacheFile(const fml::UniqueFD& dir_fd,
                      std::chrono::milliseconds timeout) {
  const auto deadline = std::chrono::steady_clock::now() + timeout;
  while (std::chrono::steady_clock::now() < deadline) {
    if (fml::FileExists(dir_fd, kCacheFileName)) {
      return true;
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(5));
  }
  return fml::FileExists(dir_fd, kCacheFileName);
}

void CompileDummyPipeline(const std::shared_ptr<ContextVK>& context) {
  PipelineDescriptor desc;
  desc.SetVertexDescriptor(std::make_shared<VertexDescriptor>());
  auto future = context->GetPipelineLibrary()->GetPipeline(desc);
  ASSERT_TRUE(future.Get() != nullptr);
}

}  // namespace

TEST(PipelineCacheVKTest, PersistsAfter50FramesWhenDirty) {
  fml::ScopedTemporaryDirectory temp_dir;
  auto context = MockVulkanContextBuilder()
                     .SetSettingsCallback([&](ContextVK::Settings& settings) {
                       settings.cache_directory =
                           fml::OpenDirectory(temp_dir.path().c_str(), false,
                                              fml::FilePermission::kReadWrite);
                     })
                     .Build();
  ASSERT_TRUE(context && context->IsValid());

  CompileDummyPipeline(context);

  auto& pipeline_library =
      PipelineLibraryVK::Cast(*context->GetPipelineLibrary());
  for (int i = 0; i < 49; ++i) {
    pipeline_library.DidAcquireSurfaceFrame();
  }
  EXPECT_FALSE(fml::FileExists(temp_dir.fd(), kCacheFileName));

  pipeline_library.DidAcquireSurfaceFrame();
  ASSERT_TRUE(WaitForCacheFile(temp_dir.fd(), std::chrono::milliseconds(2000)));

  const auto& caps = CapabilitiesVK::Cast(*context->GetCapabilities());
  auto retrieved = PipelineCacheDataRetrieve(
      temp_dir.fd(), caps.GetPhysicalDeviceProperties());
  ASSERT_NE(retrieved, nullptr);
  EXPECT_EQ(retrieved->GetSize(), 5u);
}

TEST(PipelineCacheVKTest, PersistsSynchronouslyOnShutdownForShortSession) {
  fml::ScopedTemporaryDirectory temp_dir;
  vk::PhysicalDeviceProperties props;

  {
    auto context = MockVulkanContextBuilder()
                       .SetSettingsCallback([&](ContextVK::Settings& settings) {
                         settings.cache_directory = fml::OpenDirectory(
                             temp_dir.path().c_str(), false,
                             fml::FilePermission::kReadWrite);
                       })
                       .Build();
    ASSERT_TRUE(context && context->IsValid());
    props = CapabilitiesVK::Cast(*context->GetCapabilities())
                .GetPhysicalDeviceProperties();

    CompileDummyPipeline(context);

    auto& pipeline_library =
        PipelineLibraryVK::Cast(*context->GetPipelineLibrary());
    for (int i = 0; i < 3; ++i) {
      pipeline_library.DidAcquireSurfaceFrame();
    }
    EXPECT_FALSE(fml::FileExists(temp_dir.fd(), kCacheFileName));
  }

  ASSERT_TRUE(fml::FileExists(temp_dir.fd(), kCacheFileName));
  auto retrieved = PipelineCacheDataRetrieve(temp_dir.fd(), props);
  ASSERT_NE(retrieved, nullptr);
  EXPECT_EQ(retrieved->GetSize(), 5u);
}

TEST(PipelineCacheVKTest, ReadOnlyCacheNeverWrites) {
  fml::ScopedTemporaryDirectory temp_dir;

  {
    auto context = MockVulkanContextBuilder()
                       .SetSettingsCallback([&](ContextVK::Settings& settings) {
                         settings.cache_directory =
                             fml::OpenDirectory(temp_dir.path().c_str(), false,
                                                fml::FilePermission::kRead);
                         settings.cache_read_only = true;
                       })
                       .Build();
    ASSERT_TRUE(context && context->IsValid());

    CompileDummyPipeline(context);

    auto& pipeline_library =
        PipelineLibraryVK::Cast(*context->GetPipelineLibrary());
    EXPECT_TRUE(pipeline_library.GetPSOCache()->IsReadOnly());
    for (int i = 0; i < 50; ++i) {
      pipeline_library.DidAcquireSurfaceFrame();
    }
    pipeline_library.PersistPipelineCacheToDiskSynchronously();
  }

  EXPECT_FALSE(fml::FileExists(temp_dir.fd(), kCacheFileName));
}

TEST(PipelineCacheVKTest, ReadOnlyCachePreservesExistingFile) {
  fml::ScopedTemporaryDirectory temp_dir;
  const std::vector<uint8_t> sentinel = {0xde, 0xad, 0xbe, 0xef};
  {
    fml::NonOwnedMapping mapping(sentinel.data(), sentinel.size());
    ASSERT_TRUE(fml::WriteAtomically(temp_dir.fd(), kCacheFileName, mapping));
  }

  {
    auto context = MockVulkanContextBuilder()
                       .SetSettingsCallback([&](ContextVK::Settings& settings) {
                         settings.cache_directory =
                             fml::OpenDirectory(temp_dir.path().c_str(), false,
                                                fml::FilePermission::kRead);
                         settings.cache_read_only = true;
                       })
                       .Build();
    ASSERT_TRUE(context && context->IsValid());

    CompileDummyPipeline(context);
    auto& pipeline_library =
        PipelineLibraryVK::Cast(*context->GetPipelineLibrary());
    for (int i = 0; i < 50; ++i) {
      pipeline_library.DidAcquireSurfaceFrame();
    }
    pipeline_library.PersistPipelineCacheToDiskSynchronously();
  }

  auto after = fml::FileMapping::CreateReadOnly(temp_dir.fd(), kCacheFileName);
  ASSERT_NE(after, nullptr);
  ASSERT_EQ(after->GetSize(), sentinel.size());
  EXPECT_EQ(std::memcmp(after->GetMapping(), sentinel.data(), sentinel.size()),
            0);
}

TEST(PipelineCacheVKTest, InvalidCacheDirectoryDoesNotFailContext) {
  auto context = MockVulkanContextBuilder().Build();
  ASSERT_TRUE(context && context->IsValid());
  CompileDummyPipeline(context);
  auto& pipeline_library =
      PipelineLibraryVK::Cast(*context->GetPipelineLibrary());
  for (int i = 0; i < 50; ++i) {
    pipeline_library.DidAcquireSurfaceFrame();
  }
  pipeline_library.PersistPipelineCacheToDiskSynchronously();
}

}  // namespace testing
}  // namespace impeller
