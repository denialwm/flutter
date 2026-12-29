// Copyright 2013 The Flutter Authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#define FML_USED_ON_EMBEDDER

#include <chrono>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <thread>
#include <tuple>
#include <unordered_map>
#include <utility>
#include <vector>

#include "flutter/display_list/dl_builder.h"
#include "flutter/display_list/dl_color.h"
#include "flutter/display_list/dl_paint.h"
#include "flutter/display_list/effects/dl_mask_filter.h"
#include "flutter/display_list/geometry/dl_path_builder.h"
#include "flutter/fml/file.h"
#include "flutter/fml/mapping.h"
#include "flutter/shell/platform/embedder/embedder.h"
#include "flutter/shell/platform/embedder/embedder_external_view_embedder.h"
#include "flutter/shell/platform/embedder/embedder_surface_vulkan_impeller.h"
#include "flutter/testing/testing.h"  // IWYU pragma: keep
#include "gtest/gtest.h"
#include "impeller/entity/contents/content_context.h"
#include "impeller/entity/render_target_cache.h"
#include "impeller/renderer/backend/vulkan/allocator_vk.h"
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

namespace {

// Mock Vulkan hook state for testing real VMA block sizing with realistic
// 1080p MSAA image byte requirements (without allocating actual host memory).
struct VmaSizingHookState {
  PFN_vkGetInstanceProcAddr base_proc_addr = nullptr;
  bool advertise_memoryless = false;
  VkDeviceSize heap_size = VkDeviceSize{4} << 30;  // 4 GiB desktop iGPU heap.
  std::unordered_map<VkImage, VkDeviceSize> image_sizes;
  std::vector<VkDeviceSize> allocate_sizes;
  uintptr_t next_image_handle = 0x10000;
  uintptr_t next_memory_handle = 0x20000;
};

VmaSizingHookState* g_vma_hook = nullptr;

void SizingGetPhysicalDeviceMemoryProperties(
    VkPhysicalDevice,
    VkPhysicalDeviceMemoryProperties* props) {
  *props = {};
  props->memoryHeapCount = 1;
  props->memoryHeaps[0].size = g_vma_hook->heap_size;
  props->memoryHeaps[0].flags = VK_MEMORY_HEAP_DEVICE_LOCAL_BIT;
  props->memoryTypeCount = g_vma_hook->advertise_memoryless ? 2 : 1;
  props->memoryTypes[0].heapIndex = 0;
  props->memoryTypes[0].propertyFlags = VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT |
                                        VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT |
                                        VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
  if (g_vma_hook->advertise_memoryless) {
    props->memoryTypes[1].heapIndex = 0;
    props->memoryTypes[1].propertyFlags =
        VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT |
        VK_MEMORY_PROPERTY_LAZILY_ALLOCATED_BIT;
  }
}

void SizingGetPhysicalDeviceMemoryProperties2(
    VkPhysicalDevice physical_device,
    VkPhysicalDeviceMemoryProperties2* props) {
  SizingGetPhysicalDeviceMemoryProperties(physical_device,
                                          &props->memoryProperties);
}

VkResult SizingCreateImage(VkDevice,
                           const VkImageCreateInfo* info,
                           const VkAllocationCallbacks*,
                           VkImage* out_image) {
  const VkImage handle =
      reinterpret_cast<VkImage>(++g_vma_hook->next_image_handle);
  const VkDeviceSize samples = std::max<VkDeviceSize>(info->samples, 1u);
  const VkDeviceSize byte_size =
      static_cast<VkDeviceSize>(info->extent.width) *
      static_cast<VkDeviceSize>(info->extent.height) * 4u * samples;
  g_vma_hook->image_sizes[handle] = std::max<VkDeviceSize>(byte_size, 4096u);
  *out_image = handle;
  return VK_SUCCESS;
}

void SizingDestroyImage(VkDevice, VkImage image, const VkAllocationCallbacks*) {
  g_vma_hook->image_sizes.erase(image);
}

void SizingGetImageMemoryRequirements2(
    VkDevice,
    const VkImageMemoryRequirementsInfo2* info,
    VkMemoryRequirements2* out_req) {
  auto it = g_vma_hook->image_sizes.find(info->image);
  out_req->memoryRequirements.size =
      it != g_vma_hook->image_sizes.end() ? it->second : 4096u;
  out_req->memoryRequirements.alignment = 4096u;
  out_req->memoryRequirements.memoryTypeBits =
      g_vma_hook->advertise_memoryless ? 3u : 1u;
  for (auto* next = static_cast<VkBaseOutStructure*>(out_req->pNext);
       next != nullptr; next = next->pNext) {
    if (next->sType == VK_STRUCTURE_TYPE_MEMORY_DEDICATED_REQUIREMENTS) {
      auto* ded = reinterpret_cast<VkMemoryDedicatedRequirements*>(next);
      ded->prefersDedicatedAllocation = VK_FALSE;
      ded->requiresDedicatedAllocation = VK_FALSE;
    }
  }
}

void SizingGetImageMemoryRequirements(VkDevice device,
                                      VkImage image,
                                      VkMemoryRequirements* out_req) {
  VkImageMemoryRequirementsInfo2 info = {
      VK_STRUCTURE_TYPE_IMAGE_MEMORY_REQUIREMENTS_INFO_2};
  info.image = image;
  VkMemoryRequirements2 req2 = {VK_STRUCTURE_TYPE_MEMORY_REQUIREMENTS_2};
  SizingGetImageMemoryRequirements2(device, &info, &req2);
  *out_req = req2.memoryRequirements;
}

VkResult SizingAllocateMemory(VkDevice,
                              const VkMemoryAllocateInfo* info,
                              const VkAllocationCallbacks*,
                              VkDeviceMemory* out_memory) {
  g_vma_hook->allocate_sizes.push_back(info->allocationSize);
  *out_memory =
      reinterpret_cast<VkDeviceMemory>(++g_vma_hook->next_memory_handle);
  return VK_SUCCESS;
}

void SizingFreeMemory(VkDevice, VkDeviceMemory, const VkAllocationCallbacks*) {}

PFN_vkVoidFunction LookupSizingDeviceProc(const char* name) {
  if (std::strcmp(name, "vkCreateImage") == 0) {
    return reinterpret_cast<PFN_vkVoidFunction>(SizingCreateImage);
  }
  if (std::strcmp(name, "vkDestroyImage") == 0) {
    return reinterpret_cast<PFN_vkVoidFunction>(SizingDestroyImage);
  }
  if (std::strcmp(name, "vkGetImageMemoryRequirements") == 0) {
    return reinterpret_cast<PFN_vkVoidFunction>(
        SizingGetImageMemoryRequirements);
  }
  if (std::strcmp(name, "vkGetImageMemoryRequirements2") == 0 ||
      std::strcmp(name, "vkGetImageMemoryRequirements2KHR") == 0) {
    return reinterpret_cast<PFN_vkVoidFunction>(
        SizingGetImageMemoryRequirements2);
  }
  if (std::strcmp(name, "vkAllocateMemory") == 0) {
    return reinterpret_cast<PFN_vkVoidFunction>(SizingAllocateMemory);
  }
  if (std::strcmp(name, "vkFreeMemory") == 0) {
    return reinterpret_cast<PFN_vkVoidFunction>(SizingFreeMemory);
  }
  return nullptr;
}

PFN_vkVoidFunction SizingGetDeviceProcAddr(VkDevice device, const char* name) {
  if (auto proc = LookupSizingDeviceProc(name)) {
    return proc;
  }
  auto base_get_device_proc = reinterpret_cast<PFN_vkGetDeviceProcAddr>(
      g_vma_hook->base_proc_addr(VK_NULL_HANDLE, "vkGetDeviceProcAddr"));
  return base_get_device_proc(device, name);
}

PFN_vkVoidFunction SizingGetInstanceProcAddr(VkInstance instance,
                                             const char* name) {
  if (std::strcmp(name, "vkGetInstanceProcAddr") == 0) {
    return reinterpret_cast<PFN_vkVoidFunction>(SizingGetInstanceProcAddr);
  }
  if (std::strcmp(name, "vkGetDeviceProcAddr") == 0) {
    return reinterpret_cast<PFN_vkVoidFunction>(SizingGetDeviceProcAddr);
  }
  if (std::strcmp(name, "vkGetPhysicalDeviceMemoryProperties") == 0) {
    return reinterpret_cast<PFN_vkVoidFunction>(
        SizingGetPhysicalDeviceMemoryProperties);
  }
  if (std::strcmp(name, "vkGetPhysicalDeviceMemoryProperties2") == 0 ||
      std::strcmp(name, "vkGetPhysicalDeviceMemoryProperties2KHR") == 0) {
    return reinterpret_cast<PFN_vkVoidFunction>(
        SizingGetPhysicalDeviceMemoryProperties2);
  }
  if (auto proc = LookupSizingDeviceProc(name)) {
    return proc;
  }
  return g_vma_hook->base_proc_addr(instance, name);
}

struct ScopedVmaSizingHook {
  VmaSizingHookState state;
  std::shared_ptr<impeller::ContextVK> context;

  ScopedVmaSizingHook(bool advertise_memoryless,
                      VkDeviceSize heap_size = VkDeviceSize{4} << 30) {
    state.advertise_memoryless = advertise_memoryless;
    state.heap_size = heap_size;
    // Initialize default mock dispatcher first so we have a valid base proc.
    auto seed = impeller::testing::MockVulkanContextBuilder().Build();
    state.base_proc_addr = VULKAN_HPP_DEFAULT_DISPATCHER.vkGetInstanceProcAddr;
    g_vma_hook = &state;
    context =
        impeller::testing::MockVulkanContextBuilder()
            .SetSettingsCallback([](impeller::ContextVK::Settings& settings) {
              settings.proc_address_callback = SizingGetInstanceProcAddr;
            })
            .Build();
  }

  ~ScopedVmaSizingHook() {
    if (context) {
      context->Shutdown();
      context.reset();
    }
    g_vma_hook = nullptr;
  }
};

}  // namespace

TEST(EmbedderSurfaceVulkanImpellerTest,
     AllocatorVKPreferredBlockSizeAndSuballocation) {
  constexpr VkDeviceSize kMiB = 1024 * 1024;
  impeller::vk::PhysicalDeviceMemoryProperties props;
  props.memoryHeapCount = 1;
  props.memoryHeaps[0].flags = impeller::vk::MemoryHeapFlagBits::eDeviceLocal;
  props.memoryHeaps[0].size = 8192 * kMiB;

  // Memoryless mobile GPUs keep 4 MiB blocks.
  EXPECT_EQ(impeller::AllocatorVK::PreferredLargeHeapBlockSize(
                props, /*supports_memoryless_textures=*/true),
            4 * kMiB);
  // Desktop non-memoryless GPUs use 128 MiB blocks (capped at heap / 8).
  EXPECT_EQ(impeller::AllocatorVK::PreferredLargeHeapBlockSize(
                props, /*supports_memoryless_textures=*/false),
            128 * kMiB);
  props.memoryHeaps[0].size = 512 * kMiB;
  EXPECT_EQ(impeller::AllocatorVK::PreferredLargeHeapBlockSize(
                props, /*supports_memoryless_textures=*/false),
            64 * kMiB);
  props.memoryHeaps[0].size = 16 * kMiB;
  EXPECT_EQ(impeller::AllocatorVK::PreferredLargeHeapBlockSize(
                props, /*supports_memoryless_textures=*/false),
            4 * kMiB);

  // Live VMA test on a 4 GiB non-memoryless Vulkan heap:
  // 1. A small slice (1920x128 4x MSAA = 3.75 MiB) starts with a 16 MiB VMA
  //    block (1/8 of 128 MiB), not 64 or 128 MiB.
  // 2. A raw 1080p 4x MSAA offscreen target (1920x1088: 31.875 + 31.875 +
  //    7.97 MiB) suballocates inside a single 64 MiB VMA block (resolve reuses
  //    free space in the 16 MiB block) with zero dedicated allocations.
  // 3. A tile/CCS-aligned 1080p+ 4x MSAA target (2048x1088: 34 + 34 + 8.5 MiB,
  //    each MSAA attachment > 32 MiB) suballocates all three attachments inside
  //    a single 128 MiB VMA block instead of falling back to dedicated
  //    vkAllocateMemory calls (which happened at the old 64 MiB block cap).
  ScopedVmaSizingHook hook(/*advertise_memoryless=*/false,
                           /*heap_size=*/VkDeviceSize{4} << 30);
  ASSERT_TRUE(hook.context && hook.context->IsValid());
  ASSERT_FALSE(
      hook.context->GetCapabilities()->SupportsDeviceTransientTextures());

  auto allocator = hook.context->GetResourceAllocator();
  hook.state.allocate_sizes.clear();

  impeller::TextureDescriptor small_msaa;
  small_msaa.storage_mode = impeller::StorageMode::kDeviceTransient;
  small_msaa.type = impeller::TextureType::kTexture2DMultisample;
  small_msaa.sample_count = impeller::SampleCount::kCount4;
  small_msaa.format = impeller::PixelFormat::kR8G8B8A8UNormInt;
  small_msaa.size = {1920, 128};
  small_msaa.usage = impeller::TextureUsage::kRenderTarget;
  auto small_color = allocator->CreateTexture(small_msaa);
  ASSERT_TRUE(small_color);
  ASSERT_EQ(hook.state.allocate_sizes.size(), 1u);
  EXPECT_EQ(hook.state.allocate_sizes[0], 16 * kMiB);

  hook.state.allocate_sizes.clear();
  impeller::RenderTargetAllocator rt_allocator(allocator);
  auto full_1080p = rt_allocator.CreateOffscreenMSAA(
      *hook.context, {1920, 1088}, /*mip_count=*/1, "1080p saveLayer");
  ASSERT_TRUE(full_1080p.IsValid());
  ASSERT_EQ(hook.state.allocate_sizes.size(), 1u);
  EXPECT_EQ(hook.state.allocate_sizes[0], 64 * kMiB);

  hook.state.allocate_sizes.clear();
  auto aligned_1080p = rt_allocator.CreateOffscreenMSAA(
      *hook.context, {2048, 1088}, /*mip_count=*/1, "aligned 1080p saveLayer");
  ASSERT_TRUE(aligned_1080p.IsValid());
  ASSERT_EQ(hook.state.allocate_sizes.size(), 1u);
  EXPECT_EQ(hook.state.allocate_sizes[0], 128 * kMiB);
}

TEST(EmbedderSurfaceVulkanImpellerTest,
     RenderTargetCacheNonMemorylessVulkanBudgetAndExpiry) {
  // Non-memoryless Vulkan context: 192 MiB idle budget retains 1080p 4x MSAA
  // offscreen targets (~71.7 MiB each) across idle frames, enforces LRU at
  // 192 MiB, and drops them cleanly after the 5s idle TTL.
  {
    ScopedVmaSizingHook hook(/*advertise_memoryless=*/false);
    ASSERT_TRUE(hook.context && hook.context->IsValid());
    ASSERT_FALSE(
        hook.context->GetCapabilities()->SupportsDeviceTransientTextures());

    int64_t fake_now_us = 1000000;
    impeller::RenderTargetCache cache(hook.context->GetResourceAllocator(),
                                      /*keep_alive_frame_count=*/0,
                                      /*retain_non_memoryless_vulkan=*/true);
    cache.SetNowUsForTesting([&]() { return fake_now_us; });

    // 1. Single 1080p 4x MSAA target (~71.7 MiB > old 64 MiB budget) stays
    //    retained across idle frames within TTL.
    cache.Start();
    auto t1 = cache.CreateOffscreenMSAA(*hook.context, {1920, 1088}, 1);
    ASSERT_TRUE(t1.IsValid());
    cache.End();
    EXPECT_EQ(cache.CachedTextureCount(), 1u);

    for (int i = 0; i < 6; ++i) {
      fake_now_us += 16000;
      cache.Start();
      cache.End();
      EXPECT_EQ(cache.CachedTextureCount(), 1u);
    }

    // 2. Two distinct 1080p MSAA targets (~143.4 MiB <= 192 MiB) both stay
    //    retained; adding a third (~215.1 MiB > 192 MiB) evicts the oldest.
    fake_now_us += 100000;
    cache.Start();
    auto t2 = cache.CreateOffscreenMSAA(*hook.context, {1920, 1080}, 1);
    ASSERT_TRUE(t2.IsValid());
    cache.End();
    EXPECT_EQ(cache.CachedTextureCount(), 2u);

    fake_now_us += 100000;
    cache.Start();
    auto t3 = cache.CreateOffscreenMSAA(*hook.context, {1920, 1024}, 1);
    ASSERT_TRUE(t3.IsValid());
    cache.End();
    EXPECT_EQ(cache.CachedTextureCount(), 3u);

    // Next idle frame: all 3 enter motion_idle; oldest (t1) is evicted to stay
    // within 192 MiB, leaving the 2 most recent.
    fake_now_us += 16000;
    cache.Start();
    cache.End();
    EXPECT_EQ(cache.CachedTextureCount(), 2u);

    // 3. Advancing past the 5s idle TTL drops all idle targets cleanly.
    fake_now_us += 6000000;
    cache.Start();
    cache.End();
    EXPECT_EQ(cache.CachedTextureCount(), 0u);
  }

  // Memoryless mobile Vulkan context: zero regression (no extra motion
  // retention after keep_alive_frame_count expires).
  {
    ScopedVmaSizingHook hook(/*advertise_memoryless=*/true);
    ASSERT_TRUE(hook.context && hook.context->IsValid());
    ASSERT_TRUE(
        hook.context->GetCapabilities()->SupportsDeviceTransientTextures());

    int64_t fake_now_us = 1000000;
    impeller::RenderTargetCache cache(hook.context->GetResourceAllocator(),
                                      /*keep_alive_frame_count=*/0,
                                      /*retain_non_memoryless_vulkan=*/true);
    cache.SetNowUsForTesting([&]() { return fake_now_us; });

    cache.Start();
    auto t1 = cache.CreateOffscreenMSAA(*hook.context, {1920, 1088}, 1);
    ASSERT_TRUE(t1.IsValid());
    cache.End();
    EXPECT_EQ(cache.CachedTextureCount(), 1u);

    fake_now_us += 16000;
    cache.Start();
    cache.End();
    EXPECT_EQ(cache.CachedTextureCount(), 0u);
  }
}

TEST(EmbedderSurfaceVulkanImpellerTest,
     DenialSliceAttachmentsBucketReuseAndTrim) {
  std::map<std::tuple<int64_t, int64_t, bool>,
           EmbedderExternalViewEmbedder::DenialSliceAttachments>
      kept;
  const DlISize frame_1080p(1920, 1080);

  // 1. Tiny top-bar MSAA slice (1920x64) allocates 1920x128, NOT full
  // 1920x1080.
  auto top_bar =
      EmbedderExternalViewEmbedder::DenialSelectSliceAttachmentsForTesting(
          kept, DlISize(1920, 64), frame_1080p, /*msaa=*/true,
          /*reuse_larger_msaa=*/true);
  EXPECT_EQ(top_bar.alloc_size, DlISize(1920, 128));
  EXPECT_EQ(kept.size(), 1u);

  // Smaller slice covered by 1920x128 reuses it without allocating.
  auto popup =
      EmbedderExternalViewEmbedder::DenialSelectSliceAttachmentsForTesting(
          kept, DlISize(320, 64), frame_1080p, /*msaa=*/true,
          /*reuse_larger_msaa=*/true);
  EXPECT_EQ(popup.attachments, top_bar.attachments);
  EXPECT_EQ(popup.alloc_size, DlISize(1920, 128));
  EXPECT_EQ(kept.size(), 1u);

  // 2. Near-full-screen slice (1920x960) snaps to rounded 1080p (1920x1088),
  //    and full-screen rounded slice (1920x1088) reuses the exact same slot.
  auto large =
      EmbedderExternalViewEmbedder::DenialSelectSliceAttachmentsForTesting(
          kept, DlISize(1920, 960), frame_1080p, /*msaa=*/true,
          /*reuse_larger_msaa=*/true);
  EXPECT_EQ(large.alloc_size, DlISize(1920, 1088));
  EXPECT_EQ(kept.size(), 2u);

  auto full =
      EmbedderExternalViewEmbedder::DenialSelectSliceAttachmentsForTesting(
          kept, DlISize(1920, 1088), frame_1080p, /*msaa=*/true,
          /*reuse_larger_msaa=*/true);
  EXPECT_EQ(full.attachments, large.attachments);
  EXPECT_EQ(full.alloc_size, DlISize(1920, 1088));
  EXPECT_EQ(kept.size(), 2u);

  // 3. Shrinking animation allocates zero new slots; small slices still prefer
  //    the smaller covering slot (1920x128) so 1920x1088 can expire at idle.
  auto mid_shrink =
      EmbedderExternalViewEmbedder::DenialSelectSliceAttachmentsForTesting(
          kept, DlISize(1280, 704), frame_1080p, /*msaa=*/true,
          /*reuse_larger_msaa=*/true);
  EXPECT_EQ(mid_shrink.attachments, large.attachments);
  EXPECT_EQ(kept.size(), 2u);

  auto bar_again =
      EmbedderExternalViewEmbedder::DenialSelectSliceAttachmentsForTesting(
          kept, DlISize(1920, 64), frame_1080p, /*msaa=*/true,
          /*reuse_larger_msaa=*/true);
  EXPECT_EQ(bar_again.attachments, top_bar.attachments);

  // 4. Growing animation from empty uses O(log N) stepped buckets (no thrash).
  kept.clear();
  const DlISize growth[] = {
      {128, 64},  {192, 64},  {256, 128},  {384, 192},   {512, 256},
      {704, 384}, {960, 512}, {1280, 704}, {1920, 1088},
  };
  for (const DlISize& s : growth) {
    auto slot =
        EmbedderExternalViewEmbedder::DenialSelectSliceAttachmentsForTesting(
            kept, s, frame_1080p, /*msaa=*/true, /*reuse_larger_msaa=*/true);
    EXPECT_GE(slot.alloc_size.width, s.width);
    EXPECT_GE(slot.alloc_size.height, s.height);
  }
  EXPECT_LE(kept.size(), 4u);

  // 5. Memoryless mobile mode (reuse_larger_msaa = false) keeps exact MSAA
  //    slice sizes (zero mobile regression).
  kept.clear();
  auto mobile_small =
      EmbedderExternalViewEmbedder::DenialSelectSliceAttachmentsForTesting(
          kept, DlISize(320, 64), frame_1080p, /*msaa=*/true,
          /*reuse_larger_msaa=*/false);
  EXPECT_EQ(mobile_small.alloc_size, DlISize(320, 64));

  // 6. Idle TTL expiry drops stale slots cleanly.
  const fml::TimePoint t0 =
      fml::TimePoint::FromEpochDelta(fml::TimeDelta::FromSeconds(100));
  mobile_small.attachments->last_used = t0;
  EmbedderExternalViewEmbedder::DenialTrimSliceAttachmentsForTesting(
      kept, t0 + fml::TimeDelta::FromSeconds(7),
      fml::TimeDelta::FromSeconds(8));
  EXPECT_EQ(kept.size(), 1u);
  EmbedderExternalViewEmbedder::DenialTrimSliceAttachmentsForTesting(
      kept, t0 + fml::TimeDelta::FromSeconds(9),
      fml::TimeDelta::FromSeconds(8));
  EXPECT_TRUE(kept.empty());
}

TEST(EmbedderSurfaceVulkanImpellerTest,
     DirectDrawAnisotropicRRectBlurAndZeroScaleClips) {
  auto host_context = impeller::testing::MockVulkanContextBuilder().Build();
  ASSERT_TRUE(host_context && host_context->IsValid());
  auto surface = MakeMockVulkanImpellerSurface(
      host_context, MakeMockDispatchTable(), MakeDummyExternalViewEmbedder(),
      "", /*is_persistent_cache_read_only=*/true);
  ASSERT_TRUE(IsSurfaceValid(surface));
  auto impeller_context = surface->CreateImpellerContext();
  ASSERT_TRUE(impeller_context);
  impeller::ContentContext content_context(impeller_context, nullptr);
  ASSERT_TRUE(content_context.IsValid());

  const DlRect bounds = DlRect::MakeWH(1920, 1080);

  // 1a. Uniform circular rrect blur under anisotropic scale (window open/close
  //     shadow: r = 18, sigma = 16.5, scale = (1.0, 0.7)) stays on direct-draw.
  {
    DisplayListBuilder builder;
    builder.Scale(1.0f, 0.7f);
    DlPaint paint;
    paint.setColor(DlColor::kBlack());
    paint.setMaskFilter(DlBlurMaskFilter::Make(DlBlurStyle::kNormal, 16.5f));
    builder.DrawRoundRect(DlRoundRect::MakeRectXY(
                              DlRect::MakeXYWH(40, 40, 800, 600), 18.0f, 18.0f),
                          paint);
    EmbedderExternalViewEmbedder::DenialDirectSlice out;
    const char* fail = nullptr;
    EXPECT_TRUE(
        EmbedderExternalViewEmbedder::DenialTryCaptureDirectSliceForTesting(
            content_context, impeller_context, builder.Build(), bounds, out,
            &fail))
        << "unexpected fallback: " << (fail ? fail : "");
    ASSERT_EQ(out.shapes.size(), 1u);
    EXPECT_EQ(out.shapes[0].kind, 4u);
    EXPECT_FLOAT_EQ(out.shapes[0].blur_sigma, 16.5f);
    EXPECT_NEAR(out.shapes[0].radii[0], 0.5f * (18.0f + 12.6f), 1e-3f);
  }

  // 1b. Stronger anisotropic window open/close (r = 20, sigma = 16.5,
  //     scale = (1.0, 0.15) -> |rx - ry| = 17 <= 1.5 * 16.5) stays on direct.
  {
    DisplayListBuilder builder;
    builder.Scale(1.0f, 0.15f);
    DlPaint paint;
    paint.setColor(DlColor::kBlack());
    paint.setMaskFilter(DlBlurMaskFilter::Make(DlBlurStyle::kNormal, 16.5f));
    builder.DrawRoundRect(DlRoundRect::MakeRectXY(
                              DlRect::MakeXYWH(40, 40, 800, 600), 20.0f, 20.0f),
                          paint);
    EmbedderExternalViewEmbedder::DenialDirectSlice out;
    const char* fail = nullptr;
    EXPECT_TRUE(
        EmbedderExternalViewEmbedder::DenialTryCaptureDirectSliceForTesting(
            content_context, impeller_context, builder.Build(), bounds, out,
            &fail))
        << "unexpected fallback: " << (fail ? fail : "");
    ASSERT_EQ(out.shapes.size(), 1u);
    EXPECT_EQ(out.shapes[0].kind, 4u);
  }

  // 1c. Genuinely mismatched corners (top rounded, bottom sharp) still fail.
  {
    DisplayListBuilder builder;
    DlPaint paint;
    paint.setColor(DlColor::kBlack());
    paint.setMaskFilter(DlBlurMaskFilter::Make(DlBlurStyle::kNormal, 16.5f));
    DlRoundingRadii asymmetric;
    asymmetric.top_left = DlSize(16.0f, 16.0f);
    asymmetric.top_right = DlSize(16.0f, 16.0f);
    asymmetric.bottom_right = DlSize(0.0f, 0.0f);
    asymmetric.bottom_left = DlSize(0.0f, 0.0f);
    builder.DrawRoundRect(DlRoundRect::MakeRectRadii(
                              DlRect::MakeXYWH(40, 40, 400, 300), asymmetric),
                          paint);
    EmbedderExternalViewEmbedder::DenialDirectSlice out;
    const char* fail = nullptr;
    EXPECT_FALSE(
        EmbedderExternalViewEmbedder::DenialTryCaptureDirectSliceForTesting(
            content_context, impeller_context, builder.Build(), bounds, out,
            &fail));
    ASSERT_NE(fail, nullptr);
    EXPECT_STREQ(fail, "rrect-blur-nonuniform");
  }

  // 1d. Sharp / lightly-blurred elliptical corners (sigma = 1.0, rx = 24,
  //     ry = 4) still fail back to Impeller.
  {
    DisplayListBuilder builder;
    builder.Scale(1.0f, 4.0f / 24.0f);
    DlPaint paint;
    paint.setColor(DlColor::kBlack());
    paint.setMaskFilter(DlBlurMaskFilter::Make(DlBlurStyle::kNormal, 1.0f));
    builder.DrawRoundRect(DlRoundRect::MakeRectXY(
                              DlRect::MakeXYWH(40, 40, 400, 300), 24.0f, 24.0f),
                          paint);
    EmbedderExternalViewEmbedder::DenialDirectSlice out;
    const char* fail = nullptr;
    EXPECT_FALSE(
        EmbedderExternalViewEmbedder::DenialTryCaptureDirectSliceForTesting(
            content_context, impeller_context, builder.Build(), bounds, out,
            &fail));
    ASSERT_NE(fail, nullptr);
    EXPECT_STREQ(fail, "rrect-blur-nonuniform");
  }

  // 1e. Intentionally elliptical local rrect with large eccentricity (rx = 40,
  //     ry = 10, sigma = 16.5 -> diff = 30 > 0.5 * 16.5) still fails.
  {
    DisplayListBuilder builder;
    DlPaint paint;
    paint.setColor(DlColor::kBlack());
    paint.setMaskFilter(DlBlurMaskFilter::Make(DlBlurStyle::kNormal, 16.5f));
    builder.DrawRoundRect(DlRoundRect::MakeRectXY(
                              DlRect::MakeXYWH(40, 40, 400, 300), 40.0f, 10.0f),
                          paint);
    EmbedderExternalViewEmbedder::DenialDirectSlice out;
    const char* fail = nullptr;
    EXPECT_FALSE(
        EmbedderExternalViewEmbedder::DenialTryCaptureDirectSliceForTesting(
            content_context, impeller_context, builder.Build(), bounds, out,
            &fail));
    ASSERT_NE(fail, nullptr);
    EXPECT_STREQ(fail, "rrect-blur-nonuniform");
  }

  // 2a. Zero-scale clipRect / clipRRect / clipOval / clipPath (scaleX == 0 or
  //     scaleY == 0) marks the scope clipped out cleanly instead of failing
  //     with clipRect-xform, and restores cleanly outside the save block.
  //     Use fractional translation + is_aa = true (where DisplayListBuilder's
  //     RoundOut keeps a 1 px cull rect and genuinely records the clip ops)
  //     plus an unbounded DrawColor inside the clipped scope so none of the
  //     ops are stripped before Dispatch.
  DlPaint white_paint;
  white_paint.setColor(DlColor::kWhite());

  const std::pair<float, float> zero_scales[] = {
      {0.0f, 1.0f},
      {1.0f, 0.0f},
      {0.0f, 0.0f},
  };
  for (const auto [sx, sy] : zero_scales) {
    DisplayListBuilder builder;

    builder.Save();
    builder.Translate(100.5f, 50.5f);
    builder.Scale(sx, sy);
    builder.ClipRect(DlRect::MakeWH(300, 200), DlClipOp::kIntersect, true);
    // Unsupported draw inside a zero-scale clipped-out scope is skipped too
    // (and keeps DisplayListBuilder from pruning the preceding clip).
    builder.DrawColor(DlColor::kRed(), DlBlendMode::kSrcOver);
    builder.Restore();

    builder.Save();
    builder.Translate(100.5f, 50.5f);
    builder.Scale(sx, sy);
    builder.ClipRoundRect(
        DlRoundRect::MakeRectXY(DlRect::MakeWH(100, 100), 8, 8),
        DlClipOp::kIntersect, true);
    builder.DrawColor(DlColor::kRed(), DlBlendMode::kSrcOver);
    builder.Restore();

    builder.Save();
    builder.Translate(100.5f, 50.5f);
    builder.Scale(sx, sy);
    builder.ClipOval(DlRect::MakeWH(100, 100), DlClipOp::kIntersect, true);
    builder.DrawColor(DlColor::kRed(), DlBlendMode::kSrcOver);
    builder.Restore();

    builder.Save();
    builder.Translate(100.5f, 50.5f);
    builder.Scale(sx, sy);
    DlPathBuilder path_builder;
    path_builder.MoveTo(DlPoint(0, 0));
    path_builder.LineTo(DlPoint(50, 0));
    path_builder.LineTo(DlPoint(25, 50));
    path_builder.Close();
    builder.ClipPath(path_builder.TakePath(), DlClipOp::kIntersect, true);
    builder.DrawColor(DlColor::kRed(), DlBlendMode::kSrcOver);
    builder.Restore();

    // Visible rect outside the collapsed scopes must still be captured.
    builder.DrawRect(DlRect::MakeXYWH(10, 20, 80, 40), white_paint);

    auto dl = builder.Build();
    // Confirm all four zero-scale clipped blocks actually reached the DL.
    ASSERT_GT(dl->op_count(true), 4u);

    EmbedderExternalViewEmbedder::DenialDirectSlice out;
    const char* fail = nullptr;
    EXPECT_TRUE(
        EmbedderExternalViewEmbedder::DenialTryCaptureDirectSliceForTesting(
            content_context, impeller_context, dl, bounds, out, &fail))
        << "sx=" << sx << " sy=" << sy << " fail=" << (fail ? fail : "");
    ASSERT_EQ(out.shapes.size(), 1u);
    EXPECT_FLOAT_EQ(out.shapes[0].rect[0], 10.0f);
    EXPECT_FLOAT_EQ(out.shapes[0].rect[1], 20.0f);
    EXPECT_FLOAT_EQ(out.shapes[0].rect[2], 90.0f);
    EXPECT_FLOAT_EQ(out.shapes[0].rect[3], 60.0f);
  }

  // 2b. kDifference clip under zero scale is a no-op (does not fail with
  //     clip-diff or clipRect-xform, and does not clip out subsequent draws).
  {
    DisplayListBuilder builder;
    builder.Save();
    builder.Scale(0.0f, 1.0f);
    builder.ClipRect(DlRect::MakeWH(100, 100), DlClipOp::kDifference, false);
    builder.DrawRect(DlRect::MakeWH(100, 100), white_paint);
    builder.Restore();
    builder.DrawRect(DlRect::MakeXYWH(5, 5, 20, 20), white_paint);

    auto dl = builder.Build();
    EmbedderExternalViewEmbedder::DenialDirectSlice out;
    const char* fail = nullptr;
    EXPECT_TRUE(
        EmbedderExternalViewEmbedder::DenialTryCaptureDirectSliceForTesting(
            content_context, impeller_context, dl, bounds, out, &fail))
        << "unexpected fallback: " << (fail ? fail : "");
    EXPECT_EQ(out.shapes.size(), 1u);
  }

  // 2c. Rotations, skews, and negative scales (including negative + zero) still
  //     fail clipRect-xform.
  auto expect_clip_xform_fail = [&](auto apply_transform) {
    DisplayListBuilder builder;
    builder.Translate(100.5f, 50.5f);
    apply_transform(builder);
    builder.ClipRect(DlRect::MakeWH(100, 100), DlClipOp::kIntersect, true);
    builder.DrawColor(DlColor::kWhite(), DlBlendMode::kSrcOver);
    auto dl = builder.Build();
    ASSERT_GT(dl->op_count(true), 0u);
    EmbedderExternalViewEmbedder::DenialDirectSlice out;
    const char* fail = nullptr;
    EXPECT_FALSE(
        EmbedderExternalViewEmbedder::DenialTryCaptureDirectSliceForTesting(
            content_context, impeller_context, dl, bounds, out, &fail));
    ASSERT_NE(fail, nullptr);
    EXPECT_STREQ(fail, "clipRect-xform");
  };
  expect_clip_xform_fail([](DisplayListBuilder& b) { b.Rotate(15.0f); });
  expect_clip_xform_fail([](DisplayListBuilder& b) { b.Skew(0.2f, 0.0f); });
  expect_clip_xform_fail([](DisplayListBuilder& b) { b.Scale(-1.0f, 1.0f); });
  expect_clip_xform_fail([](DisplayListBuilder& b) { b.Scale(-1.0f, 0.0f); });
}

TEST(EmbedderSurfaceVulkanImpellerTest, DirectDrawKeepsTheClipADrawCrosses) {
  auto host_context = impeller::testing::MockVulkanContextBuilder().Build();
  ASSERT_TRUE(host_context && host_context->IsValid());
  auto surface = MakeMockVulkanImpellerSurface(
      host_context, MakeMockDispatchTable(), MakeDummyExternalViewEmbedder(),
      "", /*is_persistent_cache_read_only=*/true);
  ASSERT_TRUE(IsSurfaceValid(surface));
  auto impeller_context = surface->CreateImpellerContext();
  ASSERT_TRUE(impeller_context);
  impeller::ContentContext content_context(impeller_context, nullptr);
  ASSERT_TRUE(content_context.IsValid());

  const DlRect frame = DlRect::MakeWH(400, 800);
  const DlRect list = DlRect::MakeLTRB(0, 200, 400, 600);

  // A card scrolled over a list's top edge, and one inside the list. The
  // clip around the whole frame cuts neither.
  DisplayListBuilder builder;
  builder.ClipRect(frame);
  builder.ClipRect(list);
  DlPaint paint;
  paint.setColor(DlColor::kBlue());
  builder.DrawRect(DlRect::MakeXYWH(20, 150, 300, 100), paint);
  builder.DrawRect(DlRect::MakeXYWH(20, 260, 300, 100), paint);
  EmbedderExternalViewEmbedder::DenialDirectSlice out;
  const char* fail = nullptr;
  ASSERT_TRUE(
      EmbedderExternalViewEmbedder::DenialTryCaptureDirectSliceForTesting(
          content_context, impeller_context, builder.Build(), frame, out,
          &fail))
      << "unexpected fallback: " << (fail ? fail : "");
  ASSERT_EQ(out.shapes.size(), 2u);
  ASSERT_EQ(out.shapes[0].clip_count, 1u);
  const DenialFlutterDirectClip& clip = out.clips[out.shapes[0].clip_first];
  EXPECT_EQ(clip.kind, 0u);
  EXPECT_FLOAT_EQ(clip.rect[1], 200.0f);
  EXPECT_FLOAT_EQ(clip.rect[3], 600.0f);
  EXPECT_EQ(out.shapes[1].clip_count, 0u);

  // A captured slice moves in place only while it stays clear of the edges it
  // moves towards, though its own bounds, cut by the clip, never leave it. As
  // wide as the list, it still scrolls.
  auto shifts = [&](DlScalar from, DlScalar to) {
    using Embedder = EmbedderExternalViewEmbedder;
    auto group_at = [&](DlScalar y) {
      Embedder::DenialPictureGroup group;
      group.items.emplace_back();
      group.matrix = DlMatrix::MakeTranslation({0, y});
      group.clip = list;
      group.bounds = DlRect::MakeWH(420, 100);
      return group;
    };
    auto bounds_at = [&](DlScalar y) {
      return DlIRect::RoundOut(
          DlRect::MakeXYWH(0, y, 420, 100).IntersectionOrEmpty(list));
    };
    Embedder::DenialSlice slot;
    slot.direct.emplace();
    slot.group = group_at(from);
    slot.bounds = bounds_at(from);
    return Embedder::DenialTryShiftDirectSliceForTesting(slot, bounds_at(to),
                                                         group_at(to), frame);
  };
  EXPECT_TRUE(shifts(300, 280));
  EXPECT_FALSE(shifts(170, 169));
  EXPECT_FALSE(shifts(201, 199.5));
}

TEST(EmbedderSurfaceVulkanImpellerTest, DirectDrawCapturesOrthogonalRotations) {
  auto host_context = impeller::testing::MockVulkanContextBuilder().Build();
  ASSERT_TRUE(host_context && host_context->IsValid());
  auto surface = MakeMockVulkanImpellerSurface(
      host_context, MakeMockDispatchTable(), MakeDummyExternalViewEmbedder(),
      "", /*is_persistent_cache_read_only=*/true);
  ASSERT_TRUE(IsSurfaceValid(surface));
  auto impeller_context = surface->CreateImpellerContext();
  ASSERT_TRUE(impeller_context);
  impeller::ContentContext content_context(impeller_context, nullptr);
  ASSERT_TRUE(content_context.IsValid());

  const DlRect frame = DlRect::MakeWH(2944, 1840);
  DlPaint paint;
  paint.setColor(DlColor::kWhite());

  // 90-degree CCW output transform: local (x, y) -> scene (y, 1840 - x),
  // scaled by 2x (matching a portrait logical output on a landscape panel).
  // Column-major: col 0 = (0, -2), col 1 = (2, 0), col 3 = (0, 1840).
  const DlMatrix rot90_ccw(0.0f, -2.0f, 0.0f, 0.0f, 2.0f, 0.0f, 0.0f, 0.0f,
                           0.0f, 0.0f, 1.0f, 0.0f, 0.0f, 1840.0f, 0.0f, 1.0f);
  // 180-degree rotation: local (x, y) -> scene (2944 - 2x, 1840 - 2y).
  const DlMatrix rot180(-2.0f, 0.0f, 0.0f, 0.0f, 0.0f, -2.0f, 0.0f, 0.0f, 0.0f,
                        0.0f, 1.0f, 0.0f, 2944.0f, 1840.0f, 0.0f, 1.0f);
  // 270-degree CCW (90 CW): local (x, y) -> scene (2944 - 2y, 2x).
  const DlMatrix rot270(0.0f, 2.0f, 0.0f, 0.0f, -2.0f, 0.0f, 0.0f, 0.0f, 0.0f,
                        0.0f, 1.0f, 0.0f, 2944.0f, 0.0f, 0.0f, 1.0f);

  // Asymmetric corner radii verify exact corner permutation and (rx, ry) swap.
  DlRoundingRadii radii;
  radii.top_left = DlSize(2.0f, 3.0f);
  radii.top_right = DlSize(4.0f, 5.0f);
  radii.bottom_right = DlSize(6.0f, 7.0f);
  radii.bottom_left = DlSize(8.0f, 9.0f);
  const DlRoundRect local_rr =
      DlRoundRect::MakeRectRadii(DlRect::MakeXYWH(10, 20, 100, 50), radii);

  // 1. 90-degree CCW: local TR -> scene TL, BR -> TR, BL -> BR, TL -> BL,
  //    and (rx, ry) swap to (height * 2, width * 2).
  {
    DisplayListBuilder builder;
    builder.Transform(rot90_ccw);
    builder.ClipRect(DlRect::MakeXYWH(0, 0, 920, 1472));
    builder.DrawRoundRect(local_rr, paint);
    EmbedderExternalViewEmbedder::DenialDirectSlice out;
    const char* fail = nullptr;
    ASSERT_TRUE(
        EmbedderExternalViewEmbedder::DenialTryCaptureDirectSliceForTesting(
            content_context, impeller_context, builder.Build(), frame, out,
            &fail))
        << "rot90_ccw failed: " << (fail ? fail : "");
    ASSERT_EQ(out.shapes.size(), 1u);
    const auto& s = out.shapes[0];
    EXPECT_FLOAT_EQ(s.rect[0], 40.0f);    // 2 * 20
    EXPECT_FLOAT_EQ(s.rect[1], 1620.0f);  // 1840 - 2 * 110
    EXPECT_FLOAT_EQ(s.rect[2], 140.0f);   // 2 * 70
    EXPECT_FLOAT_EQ(s.rect[3], 1820.0f);  // 1840 - 2 * 10
    // Scene TL <- local TR (4, 5) swapped & *2 -> (10, 8)
    EXPECT_FLOAT_EQ(s.radii[0], 10.0f);
    EXPECT_FLOAT_EQ(s.radii[1], 8.0f);
    // Scene TR <- local BR (6, 7) swapped & *2 -> (14, 12)
    EXPECT_FLOAT_EQ(s.radii[2], 14.0f);
    EXPECT_FLOAT_EQ(s.radii[3], 12.0f);
    // Scene BR <- local BL (8, 9) swapped & *2 -> (18, 16)
    EXPECT_FLOAT_EQ(s.radii[4], 18.0f);
    EXPECT_FLOAT_EQ(s.radii[5], 16.0f);
    // Scene BL <- local TL (2, 3) swapped & *2 -> (6, 4)
    EXPECT_FLOAT_EQ(s.radii[6], 6.0f);
    EXPECT_FLOAT_EQ(s.radii[7], 4.0f);
  }

  // 2. 180-degree: local BR -> scene TL, BL -> TR, TL -> BR, TR -> BL.
  {
    DisplayListBuilder builder;
    builder.Transform(rot180);
    builder.DrawRoundRect(local_rr, paint);
    EmbedderExternalViewEmbedder::DenialDirectSlice out;
    const char* fail = nullptr;
    ASSERT_TRUE(
        EmbedderExternalViewEmbedder::DenialTryCaptureDirectSliceForTesting(
            content_context, impeller_context, builder.Build(), frame, out,
            &fail))
        << "rot180 failed: " << (fail ? fail : "");
    ASSERT_EQ(out.shapes.size(), 1u);
    const auto& s = out.shapes[0];
    EXPECT_FLOAT_EQ(s.radii[0], 12.0f);  // local BR.w * 2
    EXPECT_FLOAT_EQ(s.radii[1], 14.0f);  // local BR.h * 2
    EXPECT_FLOAT_EQ(s.radii[2], 16.0f);  // local BL.w * 2
    EXPECT_FLOAT_EQ(s.radii[3], 18.0f);  // local BL.h * 2
    EXPECT_FLOAT_EQ(s.radii[4], 4.0f);   // local TL.w * 2
    EXPECT_FLOAT_EQ(s.radii[5], 6.0f);   // local TL.h * 2
    EXPECT_FLOAT_EQ(s.radii[6], 8.0f);   // local TR.w * 2
    EXPECT_FLOAT_EQ(s.radii[7], 10.0f);  // local TR.h * 2
  }

  // 3. 270-degree CCW (90 CW): local BL -> scene TL, TL -> TR, TR -> BR, BR ->
  // BL.
  {
    DisplayListBuilder builder;
    builder.Transform(rot270);
    builder.DrawRoundRect(local_rr, paint);
    EmbedderExternalViewEmbedder::DenialDirectSlice out;
    const char* fail = nullptr;
    ASSERT_TRUE(
        EmbedderExternalViewEmbedder::DenialTryCaptureDirectSliceForTesting(
            content_context, impeller_context, builder.Build(), frame, out,
            &fail))
        << "rot270 failed: " << (fail ? fail : "");
    ASSERT_EQ(out.shapes.size(), 1u);
    const auto& s = out.shapes[0];
    EXPECT_FLOAT_EQ(s.radii[0], 18.0f);  // local BL.h * 2
    EXPECT_FLOAT_EQ(s.radii[1], 16.0f);  // local BL.w * 2
    EXPECT_FLOAT_EQ(s.radii[2], 6.0f);   // local TL.h * 2
    EXPECT_FLOAT_EQ(s.radii[3], 4.0f);   // local TL.w * 2
    EXPECT_FLOAT_EQ(s.radii[4], 10.0f);  // local TR.h * 2
    EXPECT_FLOAT_EQ(s.radii[5], 8.0f);   // local TR.w * 2
    EXPECT_FLOAT_EQ(s.radii[6], 14.0f);  // local BR.h * 2
    EXPECT_FLOAT_EQ(s.radii[7], 12.0f);  // local BR.w * 2
  }
}

}  // namespace testing
}  // namespace flutter
