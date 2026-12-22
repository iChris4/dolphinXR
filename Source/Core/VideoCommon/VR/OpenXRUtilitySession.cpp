// Copyright 2026 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include "VideoCommon/VR/OpenXRUtilitySession.h"

#ifdef ENABLE_VR

// VulkanLoader.h must come first -- it defines the platform Vulkan types and VK_NO_PROTOTYPES.
#include "VideoBackends/Vulkan/VulkanLoader.h"

#define XR_USE_GRAPHICS_API_VULKAN
#if defined(ANDROID)
#include <jni.h>
#define XR_USE_PLATFORM_ANDROID
#endif

#include <algorithm>
#include <array>
#include <chrono>
#include <ranges>
#include <sstream>
#include <thread>
#include <utility>

#include <imgui.h>
#include <imgui_impl_vulkan.h>
#include <openxr/openxr_platform.h>

// On Linux, VulkanLoader.h defines VK_USE_PLATFORM_XLIB_KHR, so <vulkan/vulkan.h> pulls in
// <X11/Xlib.h>, which #defines None/Bool/Status/etc. as macros. Undo them before including the
// Dolphin headers below that use those names as identifiers (e.g. SettingType::Bool), matching the
// #undef pattern already used in BPMemory.h/XFMemory.h.
#ifdef None
#undef None
#endif
#ifdef Bool
#undef Bool
#endif
#ifdef Status
#undef Status
#endif
#ifdef Success
#undef Success
#endif
#ifdef Always
#undef Always
#endif

#include "Common/CommonPaths.h"
#include "Common/FileUtil.h"
#include "Common/Logging/Log.h"
#include "Common/MsgHandler.h"
#include "Common/ScopeGuard.h"
#include "Common/VR/OpenXRInputState.h"
#include "Core/Core.h"
#include "Core/System.h"
#include "VideoBackends/Vulkan/VKTexture.h"
#include "VideoBackends/Vulkan/VulkanContext.h"
#include "VideoCommon/VR/OpenXRManager.h"
#include "VideoCommon/VR/OpenXRMapperPage.h"
#include "VideoCommon/VR/OpenXRUtilityPage.h"
#include "VideoCommon/VR/OpenXRUtilityTextures.h"
#include "VideoCommon/VideoConfig.h"

namespace VR
{
namespace
{
using namespace std::chrono_literals;

std::atomic<bool> s_utility_session_active{false};
// The session whose thread was started and not yet joined. The mutex also orders the joins of
// Stop() and StopRunningSession(), and keeps the session alive while StopRunningSession() uses it:
// the destructor's Stop() waits for it.
std::mutex s_running_session_mutex;
OpenXRUtilitySession* s_running_session = nullptr;
thread_local VkResult s_imgui_vulkan_error = VK_SUCCESS;

void RecordImGuiVulkanResult(VkResult result)
{
  if (result != VK_SUCCESS)
  {
    s_imgui_vulkan_error = result;
    ERROR_LOG_FMT(OPENXR, "OpenXR utility session: ImGui Vulkan operation failed ({})",
                  static_cast<int>(result));
  }
}

struct VulkanRequirements
{
  std::vector<std::string> instance_extensions;
  std::vector<std::string> device_extensions;
  uint32_t min_api_version = 0;
  uint32_t max_api_version = 0;
};

std::vector<std::string> ParseExtensionList(const std::string& list)
{
  std::vector<std::string> extensions;
  std::istringstream stream(list);
  std::string extension;
  while (stream >> extension)
    extensions.emplace_back(std::move(extension));
  return extensions;
}

template <typename T>
T GetXRFunction(XrInstance instance, const char* name)
{
  PFN_xrVoidFunction function = nullptr;
  if (XR_FAILED(xrGetInstanceProcAddr(instance, name, &function)))
    return nullptr;
  return reinterpret_cast<T>(function);
}

bool QueryVulkanRequirements(OpenXRManager& manager, VulkanRequirements* requirements)
{
  const XrInstance instance = manager.GetInstance();
  const XrSystemId system = manager.GetSystemId();

  const auto get_requirements = GetXRFunction<PFN_xrGetVulkanGraphicsRequirementsKHR>(
      instance, "xrGetVulkanGraphicsRequirementsKHR");
  const auto get_instance_extensions = GetXRFunction<PFN_xrGetVulkanInstanceExtensionsKHR>(
      instance, "xrGetVulkanInstanceExtensionsKHR");
  const auto get_device_extensions =
      GetXRFunction<PFN_xrGetVulkanDeviceExtensionsKHR>(instance, "xrGetVulkanDeviceExtensionsKHR");
  if (!get_requirements || !get_instance_extensions || !get_device_extensions)
    return false;

  XrGraphicsRequirementsVulkanKHR graphics_requirements{XR_TYPE_GRAPHICS_REQUIREMENTS_VULKAN_KHR};
  if (XR_FAILED(get_requirements(instance, system, &graphics_requirements)))
    return false;

  requirements->min_api_version =
      VK_MAKE_API_VERSION(0, XR_VERSION_MAJOR(graphics_requirements.minApiVersionSupported),
                          XR_VERSION_MINOR(graphics_requirements.minApiVersionSupported),
                          XR_VERSION_PATCH(graphics_requirements.minApiVersionSupported));
  const uint32_t reported_max =
      VK_MAKE_API_VERSION(0, XR_VERSION_MAJOR(graphics_requirements.maxApiVersionSupported),
                          XR_VERSION_MINOR(graphics_requirements.maxApiVersionSupported),
                          XR_VERSION_PATCH(graphics_requirements.maxApiVersionSupported));
  // XR_KHR_vulkan_enable revision 1 runtimes commonly report 1.0.0 as an unspecified ceiling.
  requirements->max_api_version = reported_max > VK_API_VERSION_1_0 ? reported_max : 0;

  const auto query_list = [instance, system](auto function, std::vector<std::string>* output) {
    uint32_t length = 0;
    if (XR_FAILED(function(instance, system, 0, &length, nullptr)))
      return false;
    if (length == 0)
      return true;
    std::string text(length, '\0');
    if (XR_FAILED(function(instance, system, length, &length, text.data())))
      return false;
    *output = ParseExtensionList(text);
    return true;
  };

  if (!query_list(get_instance_extensions, &requirements->instance_extensions) ||
      !query_list(get_device_extensions, &requirements->device_extensions))
  {
    return false;
  }

  // The bundled ImGui Vulkan renderer loads its optional ImGui_ImplVulkanH desktop swapchain
  // helpers together with the renderer entry points. The mapper does not call those helpers, but
  // some Vulkan loaders return null for them unless these generic extensions are enabled.
  // Neither extension creates a window surface, so the utility remains headless.
  if (std::ranges::find(requirements->instance_extensions, VK_KHR_SURFACE_EXTENSION_NAME) ==
      requirements->instance_extensions.end())
  {
    requirements->instance_extensions.emplace_back(VK_KHR_SURFACE_EXTENSION_NAME);
  }
  if (std::ranges::find(requirements->device_extensions, VK_KHR_SWAPCHAIN_EXTENSION_NAME) ==
      requirements->device_extensions.end())
  {
    requirements->device_extensions.emplace_back(VK_KHR_SWAPCHAIN_EXTENSION_NAME);
  }
  return true;
}

// The Vulkan device of the last session, kept for the next one until the process ends. An OpenXR
// runtime keeps using the first device it was given: destroying it made the next Vulkan VR game
// lose its device (VKMain.cpp keeps the games' own device for the same reason). Never destroyed at
// exit: the runtime may still reference it.
struct KeptVulkanDevice
{
  std::unique_ptr<Vulkan::VulkanContext> context;
  std::vector<std::string> instance_extensions;
  uint32_t api_version = 0;
};

// The mapper runs rarely on Quest, and custom GPU drivers (adrenotools) replace the loader there.
#if defined(ANDROID)
constexpr bool KEEP_VULKAN_DEVICE = false;
#else
constexpr bool KEEP_VULKAN_DEVICE = true;
#endif

// Only the session's thread uses it, and there is one session at a time (s_utility_session_active).
KeptVulkanDevice& GetKeptVulkanDevice()
{
  static KeptVulkanDevice& device = *new KeptVulkanDevice;
  return device;
}

struct RenderImage
{
  VkImage image = VK_NULL_HANDLE;
  VkImageView view = VK_NULL_HANDLE;
  VkFramebuffer framebuffer = VK_NULL_HANDLE;
  VkCommandPool command_pool = VK_NULL_HANDLE;
  VkCommandBuffer command_buffer = VK_NULL_HANDLE;
  VkFence fence = VK_NULL_HANDLE;
  bool initialized = false;
};

VkFormat SelectSwapchainFormat(XrSession session)
{
  uint32_t count = 0;
  if (XR_FAILED(xrEnumerateSwapchainFormats(session, 0, &count, nullptr)) || count == 0)
    return VK_FORMAT_UNDEFINED;
  std::vector<int64_t> formats(count);
  if (XR_FAILED(xrEnumerateSwapchainFormats(session, count, &count, formats.data())))
    return VK_FORMAT_UNDEFINED;
  constexpr std::array preferred = {VK_FORMAT_R8G8B8A8_SRGB, VK_FORMAT_B8G8R8A8_SRGB,
                                    VK_FORMAT_R8G8B8A8_UNORM, VK_FORMAT_B8G8R8A8_UNORM};
  for (VkFormat wanted : preferred)
  {
    if (std::ranges::find(formats, static_cast<int64_t>(wanted)) != formats.end())
      return wanted;
  }
  return VK_FORMAT_UNDEFINED;
}

}  // namespace

struct OpenXRUtilitySession::Impl
{
  explicit Impl(OpenXRUtilitySession& owner_) : owner(owner_) {}

  OpenXRUtilitySession& owner;
  std::thread thread;
  std::atomic<bool> stop_requested{false};
  std::unique_ptr<OpenXRUtilityPage> page;
  OpenXRUtilityPage::ImageDesc image_desc;

  std::unique_ptr<OpenXRManager> manager;
  std::unique_ptr<Vulkan::VulkanContext> vulkan;
  std::vector<std::string> vulkan_instance_extensions;
  uint32_t vulkan_api_version = 0;
  bool vulkan_library_loaded = false;
  bool vulkan_device_lost = false;
  XrSwapchain swapchain = XR_NULL_HANDLE;
  VkFormat format = VK_FORMAT_UNDEFINED;
  // Of the images' views: the format, without its sRGB encoding for ImageDesc::raw_colors.
  VkFormat view_format = VK_FORMAT_UNDEFINED;
  VkRenderPass render_pass = VK_NULL_HANDLE;
  std::vector<XrSwapchainImageVulkanKHR> xr_images;
  std::vector<RenderImage> render_images;
  ImGuiContext* imgui_context = nullptr;
  ImGuiContext* previous_imgui_context = nullptr;
  bool imgui_backend_initialized = false;
  OpenXRUtilityTextures textures;

  void Fail(OpenXRUtilitySessionFailure reason, std::string_view message)
  {
    ERROR_LOG_FMT(OPENXR, "OpenXR utility session: {}", message);
    {
      std::lock_guard lock(owner.m_result_mutex);
      owner.m_failure_message = std::string(message);
    }
    owner.m_failure.store(reason, std::memory_order_release);
    owner.m_state.store(OpenXRUtilitySessionState::Failed, std::memory_order_release);
  }

  bool InitializeOpenXR()
  {
    manager = std::make_unique<OpenXRManager>();
    std::vector<const char*> extensions{XR_KHR_VULKAN_ENABLE_EXTENSION_NAME};
#if defined(ANDROID)
    extensions.push_back(XR_KHR_ANDROID_CREATE_INSTANCE_EXTENSION_NAME);
#endif
    const auto controller_extensions = OpenXRManager::GetAvailableControllerExtensions();
    extensions.insert(extensions.end(), controller_extensions.begin(), controller_extensions.end());
    if (image_desc.raw_colors && OpenXRManager::IsRuntimeExtensionSupported(
                                     XR_KHR_VULKAN_SWAPCHAIN_FORMAT_LIST_EXTENSION_NAME))
    {
      extensions.push_back(XR_KHR_VULKAN_SWAPCHAIN_FORMAT_LIST_EXTENSION_NAME);
    }
    if (!manager->CreateInstance(extensions))
    {
      Fail(OpenXRUtilitySessionFailure::RuntimeUnavailable,
           Common::GetStringT("No usable OpenXR runtime was found. Install your headset's runtime "
                              "and make it the active one."));
      return false;
    }
    if (!manager->InitializeSystem() || !manager->EnumerateViewConfigurations())
    {
      Fail(OpenXRUtilitySessionFailure::NoHeadset,
           Common::GetStringT("The OpenXR runtime sees no headset. Connect and turn on the "
                              "headset, wait until its software shows it, then try again."));
      return false;
    }
    return true;
  }

  bool InitializeVulkan()
  {
    VulkanRequirements requirements;
    if (!QueryVulkanRequirements(*manager, &requirements))
      return false;
    // The desktop's graphics settings unload the library when they query the Vulkan backend, which
    // they can do while this session runs.
    Vulkan::KeepVulkanLibraryLoaded(Vulkan::VulkanLibraryUser::UtilitySession, true);
    vulkan_library_loaded = true;
    if (!Vulkan::LoadVulkanLibrary())
      return false;

    if (ReuseVulkanDevice(requirements))
      return true;

    // The Vulkan backend's code notes two features of the device in the backend info of the next
    // game, whose backend can be another one. That info also belongs to the GUI thread.
    const bool supports_object_names = g_backend_info.bSupportsSettingObjectNames;
    const bool supports_unrestricted_depth = g_backend_info.bSupportsUnrestrictedDepthRange;
    Common::ScopeGuard backend_info_guard{[=] {
      g_backend_info.bSupportsSettingObjectNames = supports_object_names;
      g_backend_info.bSupportsUnrestrictedDepthRange = supports_unrestricted_depth;
    }};

    uint32_t api_version = 0;
    VkInstance instance = Vulkan::VulkanContext::CreateVulkanInstance(
        WindowSystemType::Headless, false, false, &api_version, requirements.instance_extensions,
        requirements.max_api_version);
    if (instance == VK_NULL_HANDLE)
      return false;
    if (!Vulkan::LoadVulkanInstanceFunctions(instance))
    {
      vkDestroyInstance(instance, nullptr);
      return false;
    }
    if (api_version < requirements.min_api_version)
    {
      vkDestroyInstance(instance, nullptr);
      return false;
    }

    const VkPhysicalDevice physical_device = GetRuntimePhysicalDevice(instance);
    if (physical_device == VK_NULL_HANDLE)
    {
      vkDestroyInstance(instance, nullptr);
      return false;
    }

    vulkan = Vulkan::VulkanContext::Create(instance, physical_device, VK_NULL_HANDLE, false, false,
                                           api_version, requirements.device_extensions);
    vulkan_instance_extensions = std::move(requirements.instance_extensions);
    vulkan_api_version = api_version;
    return vulkan != nullptr;
  }

  // The GPU the runtime wants the session on, among the instance's.
  VkPhysicalDevice GetRuntimePhysicalDevice(VkInstance instance) const
  {
    const auto get_graphics_device = GetXRFunction<PFN_xrGetVulkanGraphicsDeviceKHR>(
        manager->GetInstance(), "xrGetVulkanGraphicsDeviceKHR");
    VkPhysicalDevice physical_device = VK_NULL_HANDLE;
    if (!get_graphics_device ||
        XR_FAILED(get_graphics_device(manager->GetInstance(), manager->GetSystemId(), instance,
                                      &physical_device)))
    {
      return VK_NULL_HANDLE;
    }
    return physical_device;
  }

  // Takes the device the last session kept, if it suits this runtime. Destroys it if not: the
  // runtime can have changed since, and extensions cannot be added to a device.
  bool ReuseVulkanDevice(const VulkanRequirements& requirements)
  {
    KeptVulkanDevice& kept = GetKeptVulkanDevice();
    if (!kept.context)
      return false;

    std::unique_ptr<Vulkan::VulkanContext> context = std::move(kept.context);
    // The global functions are those of the last game's device, or of none.
    if (!Vulkan::LoadVulkanInstanceFunctions(context->GetVulkanInstance()) ||
        !Vulkan::LoadVulkanDeviceFunctions(context->GetDevice()))
    {
      WARN_LOG_FMT(OPENXR, "OpenXR utility session: the kept Vulkan device cannot be used again");
      // Nothing can destroy it: leave it to the end of the process.
      static_cast<void>(context.release());
      return false;
    }

    const bool compatible =
        kept.api_version >= requirements.min_api_version &&
        std::ranges::all_of(requirements.instance_extensions,
                            [&](const std::string& extension) {
                              return std::ranges::find(kept.instance_extensions, extension) !=
                                     kept.instance_extensions.end();
                            }) &&
        std::ranges::all_of(requirements.device_extensions,
                            [&](const std::string& extension) {
                              return context->SupportsDeviceExtension(extension.c_str());
                            }) &&
        // Required before xrCreateSession, also for a device that already had a session.
        GetRuntimePhysicalDevice(context->GetVulkanInstance()) == context->GetPhysicalDevice();
    if (!compatible)
    {
      INFO_LOG_FMT(OPENXR, "OpenXR utility session: the runtime needs a new Vulkan device");
      return false;
    }

    INFO_LOG_FMT(OPENXR, "OpenXR utility session: using the kept Vulkan device");
    vulkan = std::move(context);
    vulkan_instance_extensions = std::move(kept.instance_extensions);
    vulkan_api_version = kept.api_version;
    return true;
  }

  // Keeps the device for the next session, or destroys it.
  void ReleaseVulkan()
  {
    if (vulkan && KEEP_VULKAN_DEVICE && !vulkan_device_lost)
    {
      GetKeptVulkanDevice() = {std::move(vulkan), std::move(vulkan_instance_extensions),
                               vulkan_api_version};
      // The library stays loaded for it.
      vulkan_library_loaded = false;
    }
    vulkan.reset();
    vulkan_instance_extensions.clear();
    vulkan_device_lost = false;
    if (vulkan_library_loaded)
    {
      Vulkan::KeepVulkanLibraryLoaded(Vulkan::VulkanLibraryUser::UtilitySession, false);
      Vulkan::UnloadVulkanLibrary();
      vulkan_library_loaded = false;
    }
  }

  // Notes a lost device, which the next session must not use.
  bool CheckVulkan(VkResult result)
  {
    if (result == VK_ERROR_DEVICE_LOST)
      vulkan_device_lost = true;
    return result == VK_SUCCESS;
  }

  bool CreateXRSession()
  {
    XrGraphicsBindingVulkanKHR binding{XR_TYPE_GRAPHICS_BINDING_VULKAN_KHR};
    binding.instance = vulkan->GetVulkanInstance();
    binding.physicalDevice = vulkan->GetPhysicalDevice();
    binding.device = vulkan->GetDevice();
    binding.queueFamilyIndex = vulkan->GetGraphicsQueueFamilyIndex();
    binding.queueIndex = 0;

    XrSessionCreateInfo info{XR_TYPE_SESSION_CREATE_INFO};
    info.next = &binding;
    info.systemId = manager->GetSystemId();
    XrSession session = XR_NULL_HANDLE;
    const XrResult create_result = xrCreateSession(manager->GetInstance(), &info, &session);
    if (XR_FAILED(create_result))
    {
      ERROR_LOG_FMT(OPENXR, "OpenXR utility session: xrCreateSession failed ({})",
                    static_cast<int>(create_result));
      return false;
    }
    manager->SetSession(session);
    if (!manager->CreateReferenceSpace())
    {
      ERROR_LOG_FMT(OPENXR, "OpenXR utility session: reference-space creation failed");
      return false;
    }
    return true;
  }

  bool CreateRenderPass()
  {
    VkAttachmentDescription attachment{};
    attachment.format = view_format;
    attachment.samples = VK_SAMPLE_COUNT_1_BIT;
    attachment.loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR;
    attachment.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
    attachment.stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
    attachment.stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
    attachment.initialLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
    attachment.finalLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;

    VkAttachmentReference reference{0, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL};
    VkSubpassDescription subpass{};
    subpass.pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS;
    subpass.colorAttachmentCount = 1;
    subpass.pColorAttachments = &reference;

    VkSubpassDependency dependency{};
    dependency.srcSubpass = VK_SUBPASS_EXTERNAL;
    dependency.dstSubpass = 0;
    dependency.srcStageMask = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
    dependency.dstStageMask = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
    dependency.dstAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;

    VkRenderPassCreateInfo info{VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO};
    info.attachmentCount = 1;
    info.pAttachments = &attachment;
    info.subpassCount = 1;
    info.pSubpasses = &subpass;
    info.dependencyCount = 1;
    info.pDependencies = &dependency;
    const VkResult result = vkCreateRenderPass(vulkan->GetDevice(), &info, nullptr, &render_pass);
    if (result != VK_SUCCESS)
    {
      ERROR_LOG_FMT(OPENXR, "OpenXR utility session: vkCreateRenderPass failed ({})",
                    static_cast<int>(result));
      return false;
    }
    return true;
  }

  bool CreateSwapchainAndImages()
  {
    format = SelectSwapchainFormat(manager->GetSession());
    if (format == VK_FORMAT_UNDEFINED)
    {
      ERROR_LOG_FMT(OPENXR, "OpenXR utility session: no supported RGBA swapchain format");
      return false;
    }

    XrSwapchainCreateInfo info{XR_TYPE_SWAPCHAIN_CREATE_INFO};
    info.usageFlags = XR_SWAPCHAIN_USAGE_COLOR_ATTACHMENT_BIT;
    info.format = static_cast<int64_t>(format);
    info.sampleCount = 1;
    info.width = image_desc.width;
    info.height = image_desc.height;
    info.faceCount = 1;
    info.arraySize = 1;
    info.mipCount = 1;

    view_format = image_desc.raw_colors ? Vulkan::VKTexture::GetLinearFormat(format) : format;
    const std::array<VkFormat, 2> view_formats = {format, view_format};
    XrVulkanSwapchainFormatListCreateInfoKHR format_list{
        XR_TYPE_VULKAN_SWAPCHAIN_FORMAT_LIST_CREATE_INFO_KHR};
    if (view_format != format)
    {
      info.usageFlags |= XR_SWAPCHAIN_USAGE_MUTABLE_FORMAT_BIT;
      if (manager->IsExtensionEnabled(XR_KHR_VULKAN_SWAPCHAIN_FORMAT_LIST_EXTENSION_NAME))
      {
        format_list.viewFormatCount = static_cast<uint32_t>(view_formats.size());
        format_list.viewFormats = view_formats.data();
        info.next = &format_list;
      }
    }
    const XrResult create_result = xrCreateSwapchain(manager->GetSession(), &info, &swapchain);
    if (XR_FAILED(create_result))
    {
      ERROR_LOG_FMT(OPENXR, "OpenXR utility session: xrCreateSwapchain failed ({})",
                    static_cast<int>(create_result));
      return false;
    }

    uint32_t count = 0;
    const XrResult count_result = xrEnumerateSwapchainImages(swapchain, 0, &count, nullptr);
    if (XR_FAILED(count_result) || count == 0)
    {
      ERROR_LOG_FMT(OPENXR,
                    "OpenXR utility session: swapchain image count query failed ({}, count {})",
                    static_cast<int>(count_result), count);
      return false;
    }
    INFO_LOG_FMT(OPENXR, "OpenXR utility session: swapchain format {} with {} image(s)",
                 static_cast<int>(format), count);
    xr_images.resize(count, {XR_TYPE_SWAPCHAIN_IMAGE_VULKAN_KHR});
    const XrResult images_result = xrEnumerateSwapchainImages(
        swapchain, count, &count, reinterpret_cast<XrSwapchainImageBaseHeader*>(xr_images.data()));
    if (XR_FAILED(images_result))
    {
      ERROR_LOG_FMT(OPENXR, "OpenXR utility session: swapchain image enumeration failed ({})",
                    static_cast<int>(images_result));
      return false;
    }
    if (!CreateRenderPass())
      return false;

    render_images.resize(count);
    for (uint32_t i = 0; i < count; ++i)
    {
      auto& image = render_images[i];
      image.image = xr_images[i].image;

      VkImageViewCreateInfo view_info{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
      view_info.image = image.image;
      view_info.viewType = VK_IMAGE_VIEW_TYPE_2D;
      view_info.format = view_format;
      view_info.subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
      view_info.subresourceRange.levelCount = 1;
      view_info.subresourceRange.layerCount = 1;
      const VkResult view_result =
          vkCreateImageView(vulkan->GetDevice(), &view_info, nullptr, &image.view);
      if (view_result != VK_SUCCESS)
      {
        ERROR_LOG_FMT(OPENXR, "OpenXR utility session: vkCreateImageView failed ({})",
                      static_cast<int>(view_result));
        return false;
      }

      VkFramebufferCreateInfo framebuffer_info{VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO};
      framebuffer_info.renderPass = render_pass;
      framebuffer_info.attachmentCount = 1;
      framebuffer_info.pAttachments = &image.view;
      framebuffer_info.width = image_desc.width;
      framebuffer_info.height = image_desc.height;
      framebuffer_info.layers = 1;
      const VkResult framebuffer_result =
          vkCreateFramebuffer(vulkan->GetDevice(), &framebuffer_info, nullptr, &image.framebuffer);
      if (framebuffer_result != VK_SUCCESS)
      {
        ERROR_LOG_FMT(OPENXR, "OpenXR utility session: vkCreateFramebuffer failed ({})",
                      static_cast<int>(framebuffer_result));
        return false;
      }

      VkCommandPoolCreateInfo pool_info{VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO};
      pool_info.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
      pool_info.queueFamilyIndex = vulkan->GetGraphicsQueueFamilyIndex();
      const VkResult pool_result =
          vkCreateCommandPool(vulkan->GetDevice(), &pool_info, nullptr, &image.command_pool);
      if (pool_result != VK_SUCCESS)
      {
        ERROR_LOG_FMT(OPENXR, "OpenXR utility session: vkCreateCommandPool failed ({})",
                      static_cast<int>(pool_result));
        return false;
      }

      VkCommandBufferAllocateInfo allocate_info{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
      allocate_info.commandPool = image.command_pool;
      allocate_info.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
      allocate_info.commandBufferCount = 1;
      const VkResult command_result =
          vkAllocateCommandBuffers(vulkan->GetDevice(), &allocate_info, &image.command_buffer);
      if (command_result != VK_SUCCESS)
      {
        ERROR_LOG_FMT(OPENXR, "OpenXR utility session: command-buffer allocation failed ({})",
                      static_cast<int>(command_result));
        return false;
      }

      VkFenceCreateInfo fence_info{VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
      fence_info.flags = VK_FENCE_CREATE_SIGNALED_BIT;
      const VkResult fence_result =
          vkCreateFence(vulkan->GetDevice(), &fence_info, nullptr, &image.fence);
      if (fence_result != VK_SUCCESS)
      {
        ERROR_LOG_FMT(OPENXR, "OpenXR utility session: vkCreateFence failed ({})",
                      static_cast<int>(fence_result));
        return false;
      }
    }
    return true;
  }

  bool InitializeImGui()
  {
    previous_imgui_context = ImGui::GetCurrentContext();
    imgui_context = ImGui::CreateContext();
    ImGui::SetCurrentContext(imgui_context);
    ImGuiIO& io = ImGui::GetIO();
    io.IniFilename = nullptr;
    io.LogFilename = nullptr;
    io.DisplaySize = {static_cast<float>(image_desc.width), static_cast<float>(image_desc.height)};
    std::string font_path = File::GetUserPath(D_LOAD_IDX) + "OSD_Font.ttf";
    if (!File::Exists(font_path))
      font_path = File::GetSysDirectory() + DIR_SEP + RESOURCES_DIR + DIR_SEP + "OSD_Font.ttf";
    if (File::Exists(font_path))
      io.Fonts->AddFontFromFileTTF(font_path.c_str(), image_desc.font_size);
    else
      io.Fonts->AddFontDefault();

    if (!ImGui_ImplVulkan_LoadFunctions(
            VK_API_VERSION_1_1,
            [](const char* name, void* user_data) {
              return vkGetInstanceProcAddr(reinterpret_cast<VkInstance>(user_data), name);
            },
            vulkan->GetVulkanInstance()))
    {
      ERROR_LOG_FMT(
          OPENXR, "OpenXR utility session: ImGui Vulkan function loading failed (surface/swapchain "
                  "entry points may be unavailable)");
      return false;
    }

    ImGui_ImplVulkan_InitInfo info{};
    info.ApiVersion = vulkan->GetDeviceInfo().apiVersion;
    info.Instance = vulkan->GetVulkanInstance();
    info.PhysicalDevice = vulkan->GetPhysicalDevice();
    info.Device = vulkan->GetDevice();
    info.QueueFamily = vulkan->GetGraphicsQueueFamilyIndex();
    info.Queue = vulkan->GetGraphicsQueue();
    info.RenderPass = render_pass;
    // ImGui uses this count only for its rotating transient buffers. OpenXR is allowed to expose
    // a one-image swapchain, while the renderer backend requires at least two transient slots.
    info.MinImageCount = std::max(2u, static_cast<uint32_t>(render_images.size()));
    info.ImageCount = info.MinImageCount;
    info.MSAASamples = VK_SAMPLE_COUNT_1_BIT;
    info.DescriptorPoolSize =
        IMGUI_IMPL_VULKAN_MINIMUM_IMAGE_SAMPLER_POOL_SIZE +
        image_desc.max_pictures * OpenXRUtilityTextures::DESCRIPTORS_PER_PICTURE;
    info.CheckVkResultFn = RecordImGuiVulkanResult;
    s_imgui_vulkan_error = VK_SUCCESS;
    if (!ImGui_ImplVulkan_Init(&info))
    {
      ERROR_LOG_FMT(OPENXR, "OpenXR utility session: ImGui Vulkan initialization failed");
      return false;
    }
    if (s_imgui_vulkan_error != VK_SUCCESS)
      return false;
    imgui_backend_initialized = true;
    if (!textures.Initialize(vulkan.get(), image_desc.max_pictures))
      return false;

    ImGuiStyle& style = ImGui::GetStyle();
    page->SetStyle(&style);
    // Popups and tooltips stay on the canvas, off the textures beside it.
    style.DisplaySafeAreaPadding.x =
        static_cast<float>(image_desc.width - image_desc.canvas_width) + 4.0f;
    return true;
  }

  bool Render(uint32_t index, const OpenXRUtilityPage::Frame& frame)
  {
    auto& image = render_images[index];
    const VkDevice device = vulkan->GetDevice();
    if (!CheckVulkan(vkWaitForFences(device, 1, &image.fence, VK_TRUE, UINT64_MAX)) ||
        !CheckVulkan(vkResetFences(device, 1, &image.fence)) ||
        !CheckVulkan(vkResetCommandPool(device, image.command_pool, 0)))
    {
      return false;
    }

    VkCommandBufferBeginInfo begin{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
    begin.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    if (vkBeginCommandBuffer(image.command_buffer, &begin) != VK_SUCCESS)
      return false;

    if (!image.initialized)
    {
      VkImageMemoryBarrier barrier{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
      barrier.srcAccessMask = 0;
      barrier.dstAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
      barrier.oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
      barrier.newLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
      barrier.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
      barrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
      barrier.image = image.image;
      barrier.subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
      barrier.subresourceRange.levelCount = 1;
      barrier.subresourceRange.layerCount = 1;
      vkCmdPipelineBarrier(image.command_buffer, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,
                           VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT, 0, 0, nullptr, 0, nullptr,
                           1, &barrier);
      image.initialized = true;
    }

    ImGui::SetCurrentContext(imgui_context);
    textures.BeginFrame(image.command_buffer);
    page->Update(frame);
    ImGui_ImplVulkan_NewFrame();
    ImGui::NewFrame();
    page->Draw(frame);
    ImGui::Render();

    VkClearValue clear{};
    clear.color = {{image_desc.clear_color.x, image_desc.clear_color.y, image_desc.clear_color.z,
                    image_desc.clear_color.w}};
    VkRenderPassBeginInfo render_info{VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO};
    render_info.renderPass = render_pass;
    render_info.framebuffer = image.framebuffer;
    render_info.renderArea.extent = {image_desc.width, image_desc.height};
    render_info.clearValueCount = 1;
    render_info.pClearValues = &clear;
    vkCmdBeginRenderPass(image.command_buffer, &render_info, VK_SUBPASS_CONTENTS_INLINE);
    // The panel's background stops at the canvas: the textures beside it start clear.
    VkClearAttachment strip_clear{};
    strip_clear.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
    strip_clear.colorAttachment = 0;
    strip_clear.clearValue.color = {{0.0f, 0.0f, 0.0f, 0.0f}};
    VkClearRect strip_rect{};
    strip_rect.rect.offset = {static_cast<int32_t>(image_desc.canvas_width), 0};
    strip_rect.rect.extent = {image_desc.width - image_desc.canvas_width, image_desc.height};
    strip_rect.baseArrayLayer = 0;
    strip_rect.layerCount = 1;
    vkCmdClearAttachments(image.command_buffer, 1, &strip_clear, 1, &strip_rect);
    ImGui_ImplVulkan_RenderDrawData(ImGui::GetDrawData(), image.command_buffer);
    vkCmdEndRenderPass(image.command_buffer);
    if (vkEndCommandBuffer(image.command_buffer) != VK_SUCCESS)
      return false;

    VkSubmitInfo submit{VK_STRUCTURE_TYPE_SUBMIT_INFO};
    submit.commandBufferCount = 1;
    submit.pCommandBuffers = &image.command_buffer;
    if (!CheckVulkan(vkQueueSubmit(vulkan->GetGraphicsQueue(), 1, &submit, image.fence)) ||
        !CheckVulkan(vkWaitForFences(device, 1, &image.fence, VK_TRUE, UINT64_MAX)))
    {
      return false;
    }
    textures.EndFrame();
    return true;
  }

  bool RunFrame()
  {
    if (!manager->WaitFrame() || !manager->BeginFrame())
      return false;

    std::vector<XrCompositionLayerBaseHeader*> layers;
    if (manager->ShouldRender())
    {
      manager->LocateViews();
      const OpenXRUtilityPage::Frame frame{*manager, textures, swapchain};
      uint32_t index = 0;
      XrSwapchainImageAcquireInfo acquire{XR_TYPE_SWAPCHAIN_IMAGE_ACQUIRE_INFO};
      if (XR_FAILED(xrAcquireSwapchainImage(swapchain, &acquire, &index)))
        return false;
      XrSwapchainImageWaitInfo wait{XR_TYPE_SWAPCHAIN_IMAGE_WAIT_INFO};
      wait.timeout = XR_INFINITE_DURATION;
      const bool rendered = XR_SUCCEEDED(xrWaitSwapchainImage(swapchain, &wait)) &&
                            index < render_images.size() && Render(index, frame);
      XrSwapchainImageReleaseInfo release{XR_TYPE_SWAPCHAIN_IMAGE_RELEASE_INFO};
      if (XR_FAILED(xrReleaseSwapchainImage(swapchain, &release)) || !rendered)
        return false;
      page->AddLayers(frame, &layers);
    }
    return manager->EndFrame(layers);
  }

  void Cleanup()
  {
    if (vulkan)
      CheckVulkan(vkDeviceWaitIdle(vulkan->GetDevice()));
    if (imgui_context)
    {
      ImGui::SetCurrentContext(imgui_context);
      textures.Shutdown();
      if (imgui_backend_initialized)
        ImGui_ImplVulkan_Shutdown();
      ImGui::DestroyContext(imgui_context);
      imgui_context = nullptr;
      ImGui::SetCurrentContext(previous_imgui_context);
      previous_imgui_context = nullptr;
      imgui_backend_initialized = false;
    }
    if (vulkan)
    {
      for (auto& image : render_images)
      {
        if (image.fence)
          vkDestroyFence(vulkan->GetDevice(), image.fence, nullptr);
        if (image.command_pool)
          vkDestroyCommandPool(vulkan->GetDevice(), image.command_pool, nullptr);
        if (image.framebuffer)
          vkDestroyFramebuffer(vulkan->GetDevice(), image.framebuffer, nullptr);
        if (image.view)
          vkDestroyImageView(vulkan->GetDevice(), image.view, nullptr);
      }
      if (render_pass)
        vkDestroyRenderPass(vulkan->GetDevice(), render_pass, nullptr);
    }
    render_images.clear();
    xr_images.clear();
    if (swapchain != XR_NULL_HANDLE)
    {
      xrDestroySwapchain(swapchain);
      swapchain = XR_NULL_HANDLE;
    }
    render_pass = VK_NULL_HANDLE;
    page.reset();
    manager.reset();
    ReleaseVulkan();
    Common::VR::OpenXRInputState::Reset();
    s_utility_session_active.store(false, std::memory_order_release);
  }

  void ThreadMain()
  {
    Common::VR::OpenXRInputState::Reset();
    if (std::string error; !page->Initialize(&error))
    {
      Fail(OpenXRUtilitySessionFailure::InitializationFailed, error);
      Cleanup();
      return;
    }
    image_desc = page->GetImage();
    if (!InitializeOpenXR())
    {
      Cleanup();
      return;
    }
    if (!InitializeVulkan())
    {
      Fail(OpenXRUtilitySessionFailure::VulkanUnavailable,
           "Vulkan initialization or runtime GPU selection failed");
      Cleanup();
      return;
    }
    if (!CreateXRSession())
    {
      Fail(OpenXRUtilitySessionFailure::InitializationFailed,
           "OpenXR Vulkan session creation failed. See the OpenXR log for the runtime result.");
      Cleanup();
      return;
    }
    if (!CreateSwapchainAndImages())
    {
      Fail(OpenXRUtilitySessionFailure::InitializationFailed,
           "OpenXR quad swapchain creation failed. See the OpenXR log for the exact "
           "Vulkan or runtime result.");
      Cleanup();
      return;
    }
    if (!InitializeImGui())
    {
      Fail(OpenXRUtilitySessionFailure::InitializationFailed,
           "OpenXR UI initialization failed. See the OpenXR log for the exact Vulkan "
           "result.");
      Cleanup();
      return;
    }

    owner.m_state.store(OpenXRUtilitySessionState::Running, std::memory_order_release);
    bool session_failed = false;
    bool session_was_running = false;
    while (!stop_requested.load(std::memory_order_acquire))
    {
      if (!manager->PollEvents())
      {
        session_failed = true;
        break;
      }
      if (!manager->IsSessionRunning())
      {
        // READY is asynchronous, so an initially non-running session is expected. Once a
        // session has begun, however, STOPPING must end the mapper rather than leaving it
        // indefinitely in the Running state without a frame loop.
        if (session_was_running && !page->WaitsWhileStopped())
        {
          session_failed = true;
          break;
        }
        std::this_thread::sleep_for(10ms);
        continue;
      }
      session_was_running = true;
      if (!RunFrame())
      {
        session_failed = true;
        break;
      }

      const OpenXRUtilityPage::Result result = page->GetResult();
      if (result == OpenXRUtilityPage::Result::ApplyPending)
      {
        owner.m_state.store(OpenXRUtilitySessionState::ApplyPending, std::memory_order_release);
        break;
      }
      if (result == OpenXRUtilityPage::Result::Closed)
      {
        owner.m_state.store(OpenXRUtilitySessionState::Cancelled, std::memory_order_release);
        break;
      }
    }

    if (session_failed && !stop_requested.load(std::memory_order_acquire))
      Fail(OpenXRUtilitySessionFailure::SessionLost, "OpenXR session ended unexpectedly");
    else if (stop_requested.load(std::memory_order_acquire) &&
             owner.m_state.load(std::memory_order_acquire) == OpenXRUtilitySessionState::Running)
      owner.m_state.store(OpenXRUtilitySessionState::Cancelled, std::memory_order_release);
    Cleanup();
  }
};

OpenXRUtilitySession::OpenXRUtilitySession() : m_impl(std::make_unique<Impl>(*this))
{
}

OpenXRUtilitySession::~OpenXRUtilitySession()
{
  Stop();
}

bool OpenXRUtilitySession::Start(OpenXRUtilitySessionTarget target)
{
  if (target.port < 0 || target.port >= 4 ||
      (target.type == OpenXRUtilitySessionTargetType::Hotkeys && target.port != 0))
  {
    Stop();
    m_failure.store(OpenXRUtilitySessionFailure::SessionBusy, std::memory_order_release);
    m_state.store(OpenXRUtilitySessionState::Failed, std::memory_order_release);
    return false;
  }

  return Start(CreateOpenXRMapperPage(target, [this](OpenXRPendingBindings bindings) {
    std::lock_guard lock(m_result_mutex);
    m_pending_bindings = std::move(bindings);
  }));
}

bool OpenXRUtilitySession::Start(int wiimote_port)
{
  return Start({OpenXRUtilitySessionTargetType::WiiRemote, wiimote_port});
}

bool OpenXRUtilitySession::Start(std::unique_ptr<OpenXRUtilityPage> page)
{
  Stop();
  {
    std::lock_guard lock(m_result_mutex);
    m_failure_message.clear();
    m_pending_bindings = {};
  }
  m_failure.store(OpenXRUtilitySessionFailure::None, std::memory_order_release);
  m_state.store(OpenXRUtilitySessionState::Starting, std::memory_order_release);

  bool expected = false;
  if (Core::GetState(Core::System::GetInstance()) != Core::State::Uninitialized || g_openxr ||
      !s_utility_session_active.compare_exchange_strong(expected, true))
  {
    m_failure.store(OpenXRUtilitySessionFailure::SessionBusy, std::memory_order_release);
    m_state.store(OpenXRUtilitySessionState::Failed, std::memory_order_release);
    return false;
  }

  m_impl->page = std::move(page);
  m_impl->stop_requested.store(false, std::memory_order_release);
  std::lock_guard lock(s_running_session_mutex);
  m_impl->thread = std::thread(&Impl::ThreadMain, m_impl.get());
  s_running_session = this;
  return true;
}

void OpenXRUtilitySession::RequestStop()
{
  m_impl->stop_requested.store(true, std::memory_order_release);
}

void OpenXRUtilitySession::Stop()
{
  std::lock_guard lock(s_running_session_mutex);
  StopThread();
}

void OpenXRUtilitySession::StopRunningSession()
{
  std::lock_guard lock(s_running_session_mutex);
  if (!s_running_session)
    return;
  INFO_LOG_FMT(OPENXR, "OpenXR utility session: closed, another one starts.");
  s_running_session->StopThread();
}

void OpenXRUtilitySession::StopThread()
{
  RequestStop();
  if (m_impl->thread.joinable())
    m_impl->thread.join();
  if (s_running_session == this)
    s_running_session = nullptr;
  if (m_state.load(std::memory_order_acquire) == OpenXRUtilitySessionState::Starting)
    m_state.store(OpenXRUtilitySessionState::Idle, std::memory_order_release);
}

OpenXRUtilitySessionState OpenXRUtilitySession::GetState() const
{
  return m_state.load(std::memory_order_acquire);
}

OpenXRUtilitySessionFailure OpenXRUtilitySession::GetFailureReason() const
{
  return m_failure.load(std::memory_order_acquire);
}

std::string OpenXRUtilitySession::GetFailureMessage() const
{
  {
    std::lock_guard lock(m_result_mutex);
    if (!m_failure_message.empty())
      return m_failure_message;
  }

  switch (GetFailureReason())
  {
  case OpenXRUtilitySessionFailure::None:
    return {};
  case OpenXRUtilitySessionFailure::RuntimeUnavailable:
    return Common::GetStringT("No usable OpenXR runtime was found.");
  case OpenXRUtilitySessionFailure::NoHeadset:
    return Common::GetStringT("The OpenXR runtime sees no headset.");
  case OpenXRUtilitySessionFailure::VulkanUnavailable:
    return Common::GetStringT("The OpenXR runtime could not create a compatible Vulkan device.");
  case OpenXRUtilitySessionFailure::SessionBusy:
    return Common::GetStringT("Another game or OpenXR session is already running.");
  case OpenXRUtilitySessionFailure::InitializationFailed:
    return Common::GetStringT("The OpenXR session could not be initialized.");
  case OpenXRUtilitySessionFailure::SessionLost:
    return Common::GetStringT("The OpenXR session was lost.");
  }
  return {};
}

OpenXRPendingBindings OpenXRUtilitySession::TakePendingBindings()
{
  std::lock_guard lock(m_result_mutex);
  return std::exchange(m_pending_bindings, {});
}

void OpenXRUtilitySession::MarkApplied()
{
  if (GetState() == OpenXRUtilitySessionState::ApplyPending)
    m_state.store(OpenXRUtilitySessionState::Applied, std::memory_order_release);
}
}  // namespace VR

#endif
