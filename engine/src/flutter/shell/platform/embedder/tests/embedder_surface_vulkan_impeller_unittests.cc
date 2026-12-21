// Copyright 2013 The Flutter Authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#define FML_USED_ON_EMBEDDER

#include <chrono>
#include <cstring>
#include <filesystem>
#include <memory>
#include <optional>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "flutter/fml/file.h"
#include "flutter/fml/mapping.h"
#include "flutter/shell/platform/embedder/embedder.h"
#include "flutter/shell/platform/embedder/embedder_external_view_embedder.h"
#include "flutter/shell/platform/embedder/embedder_surface_vulkan_impeller.h"
#include "flutter/testing/testing.h"  // IWYU pragma: keep
#include "gtest/gtest.h"
#include "impeller/renderer/backend/vulkan/context_vk.h"
#include "impeller/renderer/backend/vulkan/pipeline_library_vk.h"
#include "impeller/renderer/backend/vulkan/queue_vk.h"
#include "impeller/renderer/backend/vulkan/test/mock_vulkan.h"
#include "impeller/renderer/pipeline_descriptor.h"
#include "impeller/renderer/vertex_descriptor.h"

namespace flutter {
namespace testing {

namespace {

constexpr const char* kImpellerVkCacheFileName = "flutter.impeller.vkcache";

bool WaitForFileExists(const fml::UniqueFD& dir_fd,
                       const char* file_name,
                       std::chrono::milliseconds timeout) {
  const auto deadline = std::chrono::steady_clock::now() + timeout;
  while (std::chrono::steady_clock::now() < deadline) {
    if (fml::FileExists(dir_fd, file_name)) {
      return true;
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(5));
  }
  return fml::FileExists(dir_fd, file_name);
}

std::shared_ptr<EmbedderExternalViewEmbedder> MakeDummyExternalViewEmbedder() {
  return std::make_shared<EmbedderExternalViewEmbedder>(
      /*avoid_backing_store_cache=*/false,
      [](GrDirectContext*, const std::shared_ptr<impeller::AiksContext>&,
         const FlutterBackingStoreConfig&) { return nullptr; },
      [](FlutterViewId, const std::vector<const FlutterLayer*>&) {
        return false;
      });
}

PFN_vkGetInstanceProcAddr g_base_mock_proc_addr = nullptr;

VkResult TestAllocateMemory(VkDevice,
                            const VkMemoryAllocateInfo* pAllocateInfo,
                            const VkAllocationCallbacks*,
                            VkDeviceMemory* pMemory) {
  auto* backing = new std::vector<uint8_t>(
      static_cast<size_t>(pAllocateInfo->allocationSize), 0u);
  *pMemory = reinterpret_cast<VkDeviceMemory>(backing);
  return VK_SUCCESS;
}

void TestFreeMemory(VkDevice,
                    VkDeviceMemory memory,
                    const VkAllocationCallbacks*) {
  delete reinterpret_cast<std::vector<uint8_t>*>(memory);
}

VkResult TestMapMemory(VkDevice,
                       VkDeviceMemory memory,
                       VkDeviceSize offset,
                       VkDeviceSize,
                       VkMemoryMapFlags,
                       void** ppData) {
  auto* backing = reinterpret_cast<std::vector<uint8_t>*>(memory);
  *ppData = backing->data() + offset;
  return VK_SUCCESS;
}

void TestUnmapMemory(VkDevice, VkDeviceMemory) {}

PFN_vkVoidFunction TestMockGetDeviceProcAddr(VkDevice device,
                                             const char* pName) {
  if (std::strcmp(pName, "vkAllocateMemory") == 0) {
    return reinterpret_cast<PFN_vkVoidFunction>(TestAllocateMemory);
  }
  if (std::strcmp(pName, "vkFreeMemory") == 0) {
    return reinterpret_cast<PFN_vkVoidFunction>(TestFreeMemory);
  }
  if (std::strcmp(pName, "vkMapMemory") == 0) {
    return reinterpret_cast<PFN_vkVoidFunction>(TestMapMemory);
  }
  if (std::strcmp(pName, "vkUnmapMemory") == 0) {
    return reinterpret_cast<PFN_vkVoidFunction>(TestUnmapMemory);
  }
  auto base_get_device_proc = reinterpret_cast<PFN_vkGetDeviceProcAddr>(
      g_base_mock_proc_addr(VK_NULL_HANDLE, "vkGetDeviceProcAddr"));
  return base_get_device_proc(device, pName);
}

PFN_vkVoidFunction TestMockGetInstanceProcAddr(VkInstance instance,
                                               const char* pName) {
  if (std::strcmp(pName, "vkGetInstanceProcAddr") == 0) {
    return reinterpret_cast<PFN_vkVoidFunction>(TestMockGetInstanceProcAddr);
  }
  if (std::strcmp(pName, "vkGetDeviceProcAddr") == 0) {
    return reinterpret_cast<PFN_vkVoidFunction>(TestMockGetDeviceProcAddr);
  }
  if (std::strcmp(pName, "vkAllocateMemory") == 0) {
    return reinterpret_cast<PFN_vkVoidFunction>(TestAllocateMemory);
  }
  if (std::strcmp(pName, "vkFreeMemory") == 0) {
    return reinterpret_cast<PFN_vkVoidFunction>(TestFreeMemory);
  }
  if (std::strcmp(pName, "vkMapMemory") == 0) {
    return reinterpret_cast<PFN_vkVoidFunction>(TestMapMemory);
  }
  if (std::strcmp(pName, "vkUnmapMemory") == 0) {
    return reinterpret_cast<PFN_vkVoidFunction>(TestUnmapMemory);
  }
  return g_base_mock_proc_addr(instance, pName);
}

EmbedderSurfaceVulkanImpeller::VulkanDispatchTable MakeMockDispatchTable(
    int* begin_count = nullptr,
    int* present_count = nullptr) {
  if (VULKAN_HPP_DEFAULT_DISPATCHER.vkGetInstanceProcAddr !=
      TestMockGetInstanceProcAddr) {
    g_base_mock_proc_addr = VULKAN_HPP_DEFAULT_DISPATCHER.vkGetInstanceProcAddr;
  }
  EmbedderSurfaceVulkanImpeller::VulkanDispatchTable table = {};
  table.get_instance_proc_address = TestMockGetInstanceProcAddr;
  table.get_next_image = [](const DlISize&) {
    return FlutterVulkanImage{.struct_size = sizeof(FlutterVulkanImage)};
  };
  table.present_image = [](VkImage, VkFormat) { return true; };
  if (begin_count != nullptr && present_count != nullptr) {
    table.denial_begin_frame = [begin_count]() {
      ++(*begin_count);
      return true;
    };
    table.denial_present = [present_count](const std::optional<DlRegion>&,
                                           const std::optional<DlRegion>&) {
      ++(*present_count);
      return true;
    };
  }
  return table;
}

std::unique_ptr<EmbedderSurfaceVulkanImpeller> MakeMockVulkanImpellerSurface(
    const std::shared_ptr<impeller::ContextVK>& host_context,
    const EmbedderSurfaceVulkanImpeller::VulkanDispatchTable& table,
    std::shared_ptr<EmbedderExternalViewEmbedder> view_embedder,
    std::string persistent_cache_path,
    bool is_persistent_cache_read_only) {
  static const char* kInstanceExtensions[] = {
      "VK_KHR_surface",
      "VK_MVK_macos_surface",
  };
  static const char* kDeviceExtensions[] = {
      "VK_KHR_swapchain",
  };
  const uint32_t queue_family =
      host_context->GetGraphicsQueue()->GetIndex().family;
  VkQueue queue =
      static_cast<VkQueue>(host_context->GetDevice().getQueue(queue_family, 0));
  return std::make_unique<EmbedderSurfaceVulkanImpeller>(
      VK_API_VERSION_1_1, static_cast<VkInstance>(host_context->GetInstance()),
      std::size(kInstanceExtensions), kInstanceExtensions,
      std::size(kDeviceExtensions), kDeviceExtensions,
      static_cast<VkPhysicalDevice>(host_context->GetPhysicalDevice()),
      static_cast<VkDevice>(host_context->GetDevice()), queue_family, queue,
      table, std::move(view_embedder), impeller::Flags{},
      std::move(persistent_cache_path), is_persistent_cache_read_only);
}

void CompileMockPipeline(const std::shared_ptr<impeller::Context>& context) {
  impeller::PipelineDescriptor desc;
  desc.SetVertexDescriptor(std::make_shared<impeller::VertexDescriptor>());
  auto future = context->GetPipelineLibrary()->GetPipeline(desc);
  ASSERT_TRUE(future.Get() != nullptr);
}

bool IsSurfaceValid(const std::unique_ptr<EmbedderSurfaceVulkanImpeller>& s) {
  return s && static_cast<const EmbedderSurface*>(s.get())->IsValid();
}

}  // namespace

TEST(EmbedderSurfaceVulkanImpellerTest,
     OpenPipelineCacheDirectoryHandlesEdgeCases) {
  // Empty path falls back cleanly.
  EXPECT_FALSE(EmbedderSurfaceVulkanImpeller::OpenPipelineCacheDirectory(
                   "", /*is_persistent_cache_read_only=*/false)
                   .is_valid());
  EXPECT_FALSE(EmbedderSurfaceVulkanImpeller::OpenPipelineCacheDirectory(
                   "", /*is_persistent_cache_read_only=*/true)
                   .is_valid());

  fml::ScopedTemporaryDirectory temp_dir;

  // Existing directory opens in both read-write and read-only modes.
  EXPECT_TRUE(EmbedderSurfaceVulkanImpeller::OpenPipelineCacheDirectory(
                  temp_dir.path(), /*is_persistent_cache_read_only=*/false)
                  .is_valid());
  EXPECT_TRUE(EmbedderSurfaceVulkanImpeller::OpenPipelineCacheDirectory(
                  temp_dir.path(), /*is_persistent_cache_read_only=*/true)
                  .is_valid());

  // Missing directory is not created when read-only.
  const std::string ro_missing = temp_dir.path() + "/ro_missing";
  EXPECT_FALSE(EmbedderSurfaceVulkanImpeller::OpenPipelineCacheDirectory(
                   ro_missing, /*is_persistent_cache_read_only=*/true)
                   .is_valid());
  EXPECT_FALSE(std::filesystem::exists(ro_missing));

  // Missing nested directory is created when writable.
  const std::string nested_path = temp_dir.path() + "/nested/impeller/cache";
  EXPECT_TRUE(EmbedderSurfaceVulkanImpeller::OpenPipelineCacheDirectory(
                  nested_path, /*is_persistent_cache_read_only=*/false)
                  .is_valid());
  EXPECT_TRUE(std::filesystem::is_directory(nested_path));

  // Regular file path fails gracefully without crashing.
  const std::string file_path = temp_dir.path() + "/not_a_dir";
  {
    const char kData[] = "x";
    fml::NonOwnedMapping mapping(reinterpret_cast<const uint8_t*>(kData), 1u);
    ASSERT_TRUE(fml::WriteAtomically(temp_dir.fd(), "not_a_dir", mapping));
  }
  EXPECT_FALSE(EmbedderSurfaceVulkanImpeller::OpenPipelineCacheDirectory(
                   file_path, /*is_persistent_cache_read_only=*/false)
                   .is_valid());
  EXPECT_FALSE(EmbedderSurfaceVulkanImpeller::OpenPipelineCacheDirectory(
                   file_path, /*is_persistent_cache_read_only=*/true)
                   .is_valid());
}

TEST(EmbedderSurfaceVulkanImpellerTest,
     PersistsCacheOnDenialFramesAndShutdown) {
  auto host_context = impeller::testing::MockVulkanContextBuilder().Build();
  ASSERT_TRUE(host_context && host_context->IsValid());

  // 1. Denial carrier frames trigger periodic persistence at 50 frames.
  {
    fml::ScopedTemporaryDirectory temp_dir;
    const std::string cache_path = temp_dir.path() + "/denial/vkcache";
    int begin_count = 0;
    int present_count = 0;
    auto surface = MakeMockVulkanImpellerSurface(
        host_context, MakeMockDispatchTable(&begin_count, &present_count),
        MakeDummyExternalViewEmbedder(), cache_path,
        /*is_persistent_cache_read_only=*/false);
    ASSERT_TRUE(IsSurfaceValid(surface));
    ASSERT_TRUE(surface->DenialCarriesFrames());

    auto cache_fd = fml::OpenDirectory(cache_path.c_str(), false,
                                       fml::FilePermission::kRead);
    ASSERT_TRUE(cache_fd.is_valid());

    CompileMockPipeline(surface->CreateImpellerContext());

    std::unique_ptr<Surface> gpu_surface =
        static_cast<EmbedderSurface*>(surface.get())->CreateGPUSurface();
    ASSERT_TRUE(gpu_surface && gpu_surface->IsValid());

    for (int i = 0; i < 49; ++i) {
      auto frame = gpu_surface->AcquireFrame(DlISize(64, 64));
      ASSERT_NE(frame, nullptr);
      EXPECT_TRUE(frame->Submit());
    }
    EXPECT_FALSE(fml::FileExists(cache_fd, kImpellerVkCacheFileName));

    {
      auto frame = gpu_surface->AcquireFrame(DlISize(64, 64));
      ASSERT_NE(frame, nullptr);
      EXPECT_TRUE(frame->Submit());
    }
    EXPECT_EQ(begin_count, 50);
    EXPECT_EQ(present_count, 50);
    EXPECT_TRUE(WaitForFileExists(cache_fd, kImpellerVkCacheFileName,
                                  std::chrono::milliseconds(2000)));
  }

  // 2. Short session (< 50 frames) persists synchronously on teardown.
  {
    fml::ScopedTemporaryDirectory temp_dir;
    {
      int begin_count = 0;
      int present_count = 0;
      auto surface = MakeMockVulkanImpellerSurface(
          host_context, MakeMockDispatchTable(&begin_count, &present_count),
          MakeDummyExternalViewEmbedder(), temp_dir.path(),
          /*is_persistent_cache_read_only=*/false);
      ASSERT_TRUE(IsSurfaceValid(surface));
      CompileMockPipeline(surface->CreateImpellerContext());
      EXPECT_FALSE(fml::FileExists(temp_dir.fd(), kImpellerVkCacheFileName));
    }
    EXPECT_TRUE(fml::FileExists(temp_dir.fd(), kImpellerVkCacheFileName));
  }

  // 3. Read-only cache never writes on 50 Denial frames or teardown.
  {
    fml::ScopedTemporaryDirectory temp_dir;
    {
      int begin_count = 0;
      int present_count = 0;
      auto surface = MakeMockVulkanImpellerSurface(
          host_context, MakeMockDispatchTable(&begin_count, &present_count),
          MakeDummyExternalViewEmbedder(), temp_dir.path(),
          /*is_persistent_cache_read_only=*/true);
      ASSERT_TRUE(IsSurfaceValid(surface));
      CompileMockPipeline(surface->CreateImpellerContext());

      std::unique_ptr<Surface> gpu_surface =
          static_cast<EmbedderSurface*>(surface.get())->CreateGPUSurface();
      ASSERT_TRUE(gpu_surface && gpu_surface->IsValid());
      for (int i = 0; i < 50; ++i) {
        auto frame = gpu_surface->AcquireFrame(DlISize(64, 64));
        ASSERT_NE(frame, nullptr);
        EXPECT_TRUE(frame->Submit());
      }
    }
    EXPECT_FALSE(fml::FileExists(temp_dir.fd(), kImpellerVkCacheFileName));
  }

  // 4. Empty and unwritable/invalid paths never fail Vulkan context creation.
  {
    fml::ScopedTemporaryDirectory temp_dir;
    const std::string file_path = temp_dir.path() + "/regular_file";
    const char kData[] = "x";
    fml::NonOwnedMapping mapping(reinterpret_cast<const uint8_t*>(kData), 1u);
    ASSERT_TRUE(fml::WriteAtomically(temp_dir.fd(), "regular_file", mapping));

    auto empty_surface = MakeMockVulkanImpellerSurface(
        host_context, MakeMockDispatchTable(), nullptr, "", false);
    EXPECT_TRUE(IsSurfaceValid(empty_surface));

    auto invalid_surface = MakeMockVulkanImpellerSurface(
        host_context, MakeMockDispatchTable(), nullptr, file_path, false);
    EXPECT_TRUE(IsSurfaceValid(invalid_surface));
  }
}

TEST(EmbedderSurfaceVulkanImpellerTest,
     EngineInitializeForwardsPersistentCachePath) {
  auto host_context = impeller::testing::MockVulkanContextBuilder().Build();
  ASSERT_TRUE(host_context && host_context->IsValid());

  static const char* kInstanceExtensions[] = {
      "VK_KHR_surface",
      "VK_MVK_macos_surface",
  };
  static const char* kDeviceExtensions[] = {
      "VK_KHR_swapchain",
  };

  FlutterRendererConfig config = {};
  config.type = kVulkan;
  config.vulkan.struct_size = sizeof(FlutterVulkanRendererConfig);
  config.vulkan.version = VK_API_VERSION_1_1;
  config.vulkan.instance = static_cast<VkInstance>(host_context->GetInstance());
  config.vulkan.physical_device =
      static_cast<VkPhysicalDevice>(host_context->GetPhysicalDevice());
  config.vulkan.device = static_cast<VkDevice>(host_context->GetDevice());
  const uint32_t queue_family =
      host_context->GetGraphicsQueue()->GetIndex().family;
  config.vulkan.queue_family_index = queue_family;
  config.vulkan.queue =
      static_cast<VkQueue>(host_context->GetDevice().getQueue(queue_family, 0));
  config.vulkan.enabled_instance_extension_count =
      std::size(kInstanceExtensions);
  config.vulkan.enabled_instance_extensions = kInstanceExtensions;
  config.vulkan.enabled_device_extension_count = std::size(kDeviceExtensions);
  config.vulkan.enabled_device_extensions = kDeviceExtensions;
  config.vulkan.get_instance_proc_address_callback =
      [](void*, FlutterVulkanInstanceHandle instance,
         const char* name) -> void* {
    return reinterpret_cast<void*>(
        VULKAN_HPP_DEFAULT_DISPATCHER.vkGetInstanceProcAddr(
            static_cast<VkInstance>(instance), name));
  };
  config.vulkan.get_next_image_callback = [](void*, const FlutterFrameInfo*) {
    return FlutterVulkanImage{.struct_size = sizeof(FlutterVulkanImage)};
  };
  config.vulkan.present_image_callback = [](void*, const FlutterVulkanImage*) {
    return true;
  };

  fml::ScopedTemporaryDirectory assets_dir;
  const char* argv[] = {"embedder_unittest", "--enable-impeller",
                        "--disable-vm-service"};

  // Writable nested persistent_cache_path is forwarded and created by
  // EmbedderSurfaceVulkanImpeller during FlutterEngineInitialize.
  {
    fml::ScopedTemporaryDirectory temp_dir;
    const std::string nested_cache = temp_dir.path() + "/embedder/vkcache";

    FlutterProjectArgs args = {};
    args.struct_size = sizeof(FlutterProjectArgs);
    args.assets_path = assets_dir.path().c_str();
    args.command_line_argc = std::size(argv);
    args.command_line_argv = argv;
    args.shutdown_dart_vm_when_done = true;
    args.persistent_cache_path = nested_cache.c_str();
    args.is_persistent_cache_read_only = false;

    FlutterEngine engine = nullptr;
    const auto result = FlutterEngineInitialize(FLUTTER_ENGINE_VERSION, &config,
                                                &args, nullptr, &engine);
    if (result == kSuccess && engine != nullptr) {
      EXPECT_EQ(FlutterEngineShutdown(engine), kSuccess);
    }
    EXPECT_TRUE(std::filesystem::is_directory(nested_cache));
  }

  // Read-only missing persistent_cache_path is forwarded without creating dir.
  {
    fml::ScopedTemporaryDirectory temp_dir;
    const std::string ro_missing = temp_dir.path() + "/ro_missing";

    FlutterProjectArgs args = {};
    args.struct_size = sizeof(FlutterProjectArgs);
    args.assets_path = assets_dir.path().c_str();
    args.command_line_argc = std::size(argv);
    args.command_line_argv = argv;
    args.shutdown_dart_vm_when_done = true;
    args.persistent_cache_path = ro_missing.c_str();
    args.is_persistent_cache_read_only = true;

    FlutterEngine engine = nullptr;
    const auto result = FlutterEngineInitialize(FLUTTER_ENGINE_VERSION, &config,
                                                &args, nullptr, &engine);
    if (result == kSuccess && engine != nullptr) {
      EXPECT_EQ(FlutterEngineShutdown(engine), kSuccess);
    }
    EXPECT_FALSE(std::filesystem::exists(ro_missing));
  }
}

}  // namespace testing
}  // namespace flutter
