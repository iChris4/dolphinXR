// Copyright 2024 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#ifdef ENABLE_VR

#include "VideoCommon/VR/OpenXRManager.h"

#if defined(ANDROID)
#ifndef XR_USE_PLATFORM_ANDROID
#define XR_USE_PLATFORM_ANDROID
#endif
#ifndef XR_USE_TIMESPEC
#define XR_USE_TIMESPEC
#endif
#include <ctime>
#include <openxr/openxr_platform.h>
#elif defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <Windows.h>
#include <unknwn.h>
#ifndef XR_USE_PLATFORM_WIN32
#define XR_USE_PLATFORM_WIN32
#endif
#include <openxr/openxr_platform.h>
#elif defined(__APPLE__)
// visionOS provider: XR_KHR_convert_timespec_time from CLOCK_MONOTONIC, as on Android.
#ifndef XR_USE_TIMESPEC
#define XR_USE_TIMESPEC
#endif
#include <ctime>
#include <openxr/openxr_platform.h>
#endif

#include <algorithm>
#include <bit>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <thread>
#if defined(ANDROID)
#include <android/log.h>
#include <mutex>
#include <sys/syscall.h>
#include <unistd.h>
#endif
#include <string_view>

#include <fmt/format.h>

#include "Common/Config/Config.h"
#include "Common/Logging/Log.h"
#include "Common/ScopeGuard.h"
#include "Common/StringUtil.h"
#include "Common/Swap.h"
#include "Common/Thread.h"
#include "Common/Timer.h"
#include "Common/VR/OpenXRInputState.h"
#include "Core/Config/GraphicsSettings.h"
#include "Core/Core.h"
#include "Core/HW/Memmap.h"
#include "Core/System.h"
#include "VideoCommon/CommandProcessor.h"
#include "VideoCommon/Fifo.h"
#include "VideoCommon/GPUFifoDiagnostics.h"
#include "VideoCommon/OnScreenDisplay.h"
#include "VideoCommon/PerformanceMetrics.h"
#include "VideoCommon/VR/CameraAnchorSource.h"
#include "VideoCommon/VR/CameraPitch.h"
#include "VideoCommon/VR/VRStartFailure.h"
#include "VideoCommon/VideoConfig.h"

namespace VR
{
std::unique_ptr<OpenXRManager> g_openxr;

namespace
{
constexpr char INDEX_CONTROLLER_PROFILE[] = "/interaction_profiles/valve/index_controller";

const char* ReferenceSpaceTypeName(XrReferenceSpaceType type)
{
  switch (type)
  {
  case XR_REFERENCE_SPACE_TYPE_LOCAL:
    return "LOCAL";
  case XR_REFERENCE_SPACE_TYPE_STAGE:
    return "STAGE";
  case XR_REFERENCE_SPACE_TYPE_VIEW:
    return "VIEW";
  default:
    return "UNKNOWN";
  }
}

#if defined(ANDROID)
std::mutex s_android_openxr_mutex;
JavaVM* s_android_vm = nullptr;
jobject s_android_activity = nullptr;
jobject s_android_application_context = nullptr;
bool s_android_loader_initialized = false;

static bool EnsureAndroidOpenXRLoaderInitialized()
{
  std::lock_guard guard{s_android_openxr_mutex};

  if (s_android_loader_initialized)
    return true;

  if (!s_android_vm || (!s_android_activity && !s_android_application_context))
  {
    ERROR_LOG_FMT(OPENXR, "OpenXR: Android VM/context not set before loader initialization.");
    return false;
  }

  XrLoaderInitInfoAndroidKHR loader_init{XR_TYPE_LOADER_INIT_INFO_ANDROID_KHR};
  loader_init.applicationVM = s_android_vm;
  // Pass the ACTIVITY as the loader-init context (an Activity is a Context), matching
  // Meta's samples and known-working GLES OpenXR apps (Lambda1VR, Quake2Quest). Meta's
  // legacy GLES session path hooks this context for activity-readiness/launch-id
  // tracking; with a plain Application context the runtime skips the launch-id query,
  // assigns no volumetric-window token, and parks the session in IDLE forever.
  loader_init.applicationContext =
      s_android_activity ? s_android_activity : s_android_application_context;

  PFN_xrInitializeLoaderKHR initialize_loader = nullptr;
  XrResult result = xrGetInstanceProcAddr(
      XR_NULL_HANDLE, "xrInitializeLoaderKHR",
      reinterpret_cast<PFN_xrVoidFunction*>(&initialize_loader));
  if (XR_FAILED(result) || initialize_loader == nullptr)
  {
    ERROR_LOG_FMT(OPENXR, "OpenXR: Could not load xrInitializeLoaderKHR ({}).",
                  static_cast<int>(result));
    return false;
  }

  result = initialize_loader(reinterpret_cast<const XrLoaderInitInfoBaseHeaderKHR*>(&loader_init));
  if (XR_FAILED(result))
  {
    ERROR_LOG_FMT(OPENXR, "OpenXR: xrInitializeLoaderKHR failed ({}).", static_cast<int>(result));
    return false;
  }

  s_android_loader_initialized = true;
  INFO_LOG_FMT(OPENXR, "OpenXR: Android loader initialized.");
  return true;
}

static uint32_t GetCurrentAndroidThreadId()
{
#if defined(SYS_gettid)
  const long tid = syscall(SYS_gettid);
#elif defined(__NR_gettid)
  const long tid = syscall(__NR_gettid);
#else
  const long tid = gettid();
#endif
  return tid > 0 ? static_cast<uint32_t>(tid) : 0;
}

static XrAndroidThreadTypeKHR ToXrAndroidThreadType(OpenXRManager::AndroidThreadType type)
{
  switch (type)
  {
  case OpenXRManager::AndroidThreadType::ApplicationMain:
    return XR_ANDROID_THREAD_TYPE_APPLICATION_MAIN_KHR;
  case OpenXRManager::AndroidThreadType::ApplicationWorker:
    return XR_ANDROID_THREAD_TYPE_APPLICATION_WORKER_KHR;
  case OpenXRManager::AndroidThreadType::RendererMain:
    return XR_ANDROID_THREAD_TYPE_RENDERER_MAIN_KHR;
  case OpenXRManager::AndroidThreadType::RendererWorker:
    return XR_ANDROID_THREAD_TYPE_RENDERER_WORKER_KHR;
  }

  return XR_ANDROID_THREAD_TYPE_APPLICATION_WORKER_KHR;
}

static const char* AndroidThreadTypeName(OpenXRManager::AndroidThreadType type)
{
  switch (type)
  {
  case OpenXRManager::AndroidThreadType::ApplicationMain:
    return "application-main";
  case OpenXRManager::AndroidThreadType::ApplicationWorker:
    return "application-worker";
  case OpenXRManager::AndroidThreadType::RendererMain:
    return "renderer-main";
  case OpenXRManager::AndroidThreadType::RendererWorker:
    return "renderer-worker";
  }

  return "unknown";
}

static bool HasAndroidThreadTypeFallback(OpenXRManager::AndroidThreadType type)
{
  return type == OpenXRManager::AndroidThreadType::RendererWorker;
}

static OpenXRManager::AndroidThreadType GetAndroidThreadTypeFallback(
    OpenXRManager::AndroidThreadType type)
{
  // Some Quest runtime builds advertise XR_KHR_android_thread_settings but reject
  // XR_ANDROID_THREAD_TYPE_RENDERER_WORKER_KHR. The Vulkan submit thread still does
  // renderer work, so retry as renderer-main instead of leaving it untagged.
  if (type == OpenXRManager::AndroidThreadType::RendererWorker)
    return OpenXRManager::AndroidThreadType::RendererMain;

  return type;
}

static bool TrySetAndroidApplicationThread(XrInstance instance, XrSession session,
                                           PFN_xrSetAndroidApplicationThreadKHR set_thread,
                                           OpenXRManager::AndroidThreadType requested_type,
                                           OpenXRManager::AndroidThreadType type,
                                           uint32_t thread_id, std::string_view label,
                                           bool fallback)
{
  const XrResult result = set_thread(session, ToXrAndroidThreadType(type), thread_id);
  const char* label_data = label.empty() ? "" : label.data();
  if (XR_FAILED(result))
  {
    char result_string[XR_MAX_RESULT_STRING_SIZE]{};
    xrResultToString(instance, result, result_string);
    WARN_LOG_FMT(OPENXR,
                 "OpenXR: xrSetAndroidApplicationThreadKHR failed for {} thread '{}' "
                 "(requested {}, tid={}): {}",
                 AndroidThreadTypeName(type), label, AndroidThreadTypeName(requested_type),
                 thread_id, result_string);
    __android_log_print(ANDROID_LOG_WARN, "DolphinXR",
                        "OpenXR: xrSetAndroidApplicationThreadKHR failed for %s thread '%.*s' "
                        "(requested %s, tid=%u): %s",
                        AndroidThreadTypeName(type), static_cast<int>(label.size()), label_data,
                        AndroidThreadTypeName(requested_type), thread_id, result_string);
    return false;
  }

  INFO_LOG_FMT(OPENXR,
               "OpenXR: Registered Android {} thread '{}' (requested {}, tid={}{}).",
               AndroidThreadTypeName(type), label, AndroidThreadTypeName(requested_type),
               thread_id, fallback ? ", fallback" : "");
  __android_log_print(ANDROID_LOG_INFO, "DolphinXR",
                      "OpenXR: registered Android %s thread '%.*s' (requested %s, tid=%u%s)",
                      AndroidThreadTypeName(type), static_cast<int>(label.size()), label_data,
                      AndroidThreadTypeName(requested_type), thread_id,
                      fallback ? ", fallback" : "");
  return true;
}

static bool SetAndroidApplicationThreadWithFallback(
    XrInstance instance, XrSession session, PFN_xrSetAndroidApplicationThreadKHR set_thread,
    OpenXRManager::AndroidThreadType type, uint32_t thread_id, std::string_view label)
{
  if (TrySetAndroidApplicationThread(instance, session, set_thread, type, type, thread_id, label,
                                     false))
  {
    return true;
  }

  if (!HasAndroidThreadTypeFallback(type))
    return false;

  const OpenXRManager::AndroidThreadType fallback_type = GetAndroidThreadTypeFallback(type);
  WARN_LOG_FMT(OPENXR, "OpenXR: Retrying Android thread '{}' registration as {}.", label,
               AndroidThreadTypeName(fallback_type));
  __android_log_print(ANDROID_LOG_WARN, "DolphinXR",
                      "OpenXR: retrying Android thread '%.*s' registration as %s",
                      static_cast<int>(label.size()), label.empty() ? "" : label.data(),
                      AndroidThreadTypeName(fallback_type));
  return TrySetAndroidApplicationThread(instance, session, set_thread, type, fallback_type,
                                        thread_id, label, true);
}

static const char* PerfSettingsDomainName(XrPerfSettingsDomainEXT domain)
{
  switch (domain)
  {
  case XR_PERF_SETTINGS_DOMAIN_CPU_EXT:
    return "CPU";
  case XR_PERF_SETTINGS_DOMAIN_GPU_EXT:
    return "GPU";
  default:
    return "unknown";
  }
}
#endif

static XrQuaternionf MultiplyQuaternions(const XrQuaternionf& a, const XrQuaternionf& b)
{
  return {a.w * b.x + a.x * b.w + a.y * b.z - a.z * b.y,
          a.w * b.y - a.x * b.z + a.y * b.w + a.z * b.x,
          a.w * b.z + a.x * b.y - a.y * b.x + a.z * b.w,
          a.w * b.w - a.x * b.x - a.y * b.y - a.z * b.z};
}

static XrVector3f RotateVector(const XrQuaternionf& q, const XrVector3f& v)
{
  // v + 2w(u x v) + 2u x (u x v), u = (x, y, z).
  const float tx = 2.0f * (q.y * v.z - q.z * v.y);
  const float ty = 2.0f * (q.z * v.x - q.x * v.z);
  const float tz = 2.0f * (q.x * v.y - q.y * v.x);
  return {v.x + q.w * tx + (q.y * tz - q.z * ty), v.y + q.w * ty + (q.z * tx - q.x * tz),
          v.z + q.w * tz + (q.x * ty - q.y * tx)};
}

static bool IsZeroQuaternion(const XrQuaternionf& q)
{
  return q.x == 0.0f && q.y == 0.0f && q.z == 0.0f && q.w == 0.0f;
}

static void CopyOpenXRName(char* dst, size_t dst_size, std::string_view src)
{
  std::memset(dst, 0, dst_size);
  const size_t copy_size = std::min(dst_size - 1, src.size());
  std::memcpy(dst, src.data(), copy_size);
}

static std::string PathToString(XrInstance instance, XrPath path)
{
  if (instance == XR_NULL_HANDLE || path == XR_NULL_PATH)
    return {};

  uint32_t required_size = 0;
  if (XR_FAILED(xrPathToString(instance, path, 0, &required_size, nullptr)) || required_size == 0)
    return {};

  std::string result(required_size, '\0');
  if (XR_FAILED(xrPathToString(instance, path, required_size, &required_size, result.data())))
    return {};

  if (!result.empty() && result.back() == '\0')
    result.pop_back();
  return result;
}

}  // namespace

// Checks an XrResult and returns false (with an error log) on failure.
// Requires m_instance to be valid for error string lookup.
#define XR_CHECK(expr)                                                                             \
  do                                                                                               \
  {                                                                                                \
    const XrResult _r = (expr);                                                                    \
    if (XR_FAILED(_r))                                                                             \
    {                                                                                              \
      char _buf[XR_MAX_RESULT_STRING_SIZE]{};                                                      \
      xrResultToString(m_instance, _r, _buf);                                                      \
      ERROR_LOG_FMT(OPENXR, "OpenXR: {} failed: {}", #expr, _buf);                                  \
      return false;                                                                                 \
    }                                                                                              \
  } while (false)

std::vector<const char*> OpenXRManager::GetAvailableControllerExtensions()
{
#if defined(ANDROID)
  if (!EnsureAndroidOpenXRLoaderInitialized())
    return {};
#endif

  static const std::array<const char*, 4> s_optional = {
      XR_FB_TOUCH_CONTROLLER_PRO_EXTENSION_NAME,
      XR_META_TOUCH_CONTROLLER_PLUS_EXTENSION_NAME,
      XR_BD_CONTROLLER_INTERACTION_EXTENSION_NAME,
      "XR_VALVE_frame_controller_interaction",
  };

  uint32_t ext_count = 0;
  xrEnumerateInstanceExtensionProperties(nullptr, 0, &ext_count, nullptr);
  std::vector<XrExtensionProperties> exts(ext_count, {XR_TYPE_EXTENSION_PROPERTIES});
  xrEnumerateInstanceExtensionProperties(nullptr, ext_count, &ext_count, exts.data());

  std::vector<const char*> result;
  for (const char* wanted : s_optional)
  {
    if (std::any_of(exts.begin(), exts.end(), [wanted](const XrExtensionProperties& e) {
          return std::string_view{e.extensionName} == wanted;
        }))
    {
      result.push_back(wanted);
    }
  }
  return result;
}

std::vector<const char*> OpenXRManager::GetAvailableFoveationExtensions(bool for_vulkan)
{
#if defined(ANDROID)
  if (!EnsureAndroidOpenXRLoaderInitialized())
    return {};
#endif

  // All three are needed to configure and apply a foveation profile; foveation_vulkan
  // additionally exposes the runtime's fragment density map images to the app.
  if (!IsRuntimeExtensionSupported(XR_FB_FOVEATION_EXTENSION_NAME) ||
      !IsRuntimeExtensionSupported(XR_FB_FOVEATION_CONFIGURATION_EXTENSION_NAME) ||
      !IsRuntimeExtensionSupported(XR_FB_SWAPCHAIN_UPDATE_STATE_EXTENSION_NAME))
  {
    return {};
  }

  std::vector<const char*> result = {XR_FB_FOVEATION_EXTENSION_NAME,
                                     XR_FB_FOVEATION_CONFIGURATION_EXTENSION_NAME,
                                     XR_FB_SWAPCHAIN_UPDATE_STATE_EXTENSION_NAME};
  if (for_vulkan)
  {
    // Spelled out because the XR_FB_FOVEATION_VULKAN_EXTENSION_NAME macro lives in
    // openxr_platform.h behind XR_USE_GRAPHICS_API_VULKAN, which this file doesn't define.
    static constexpr const char* kFoveationVulkanExt = "XR_FB_foveation_vulkan";
    if (!IsRuntimeExtensionSupported(kFoveationVulkanExt))
      return {};
    result.push_back(kFoveationVulkanExt);
  }
  return result;
}

bool OpenXRManager::IsFoveationUsable() const
{
  return m_xrCreateFoveationProfileFB != nullptr && m_xrUpdateSwapchainFB != nullptr &&
         Config::Get(Config::GFX_VR_FOVEATION_LEVEL) > Config::GFX_VR_FOVEATION_LEVEL_OFF;
}

bool OpenXRManager::ApplyFoveationToSwapchain(XrSwapchain swapchain)
{
  if (!IsFoveationUsable() || m_session == XR_NULL_HANDLE || swapchain == XR_NULL_HANDLE)
    return false;

  const int level = std::clamp(Config::Get(Config::GFX_VR_FOVEATION_LEVEL),
                               Config::GFX_VR_FOVEATION_LEVEL_OFF,
                               Config::GFX_VR_FOVEATION_LEVEL_MAX);
  const bool dynamic = Config::Get(Config::GFX_VR_FOVEATION_DYNAMIC);

  XrFoveationLevelProfileCreateInfoFB level_info{XR_TYPE_FOVEATION_LEVEL_PROFILE_CREATE_INFO_FB};
  level_info.level = static_cast<XrFoveationLevelFB>(level);
  level_info.verticalOffset = 0.0f;
  level_info.dynamic =
      dynamic ? XR_FOVEATION_DYNAMIC_LEVEL_ENABLED_FB : XR_FOVEATION_DYNAMIC_DISABLED_FB;

  XrFoveationProfileCreateInfoFB profile_info{XR_TYPE_FOVEATION_PROFILE_CREATE_INFO_FB};
  profile_info.next = &level_info;

  XrFoveationProfileFB profile = XR_NULL_HANDLE;
  XrResult result = m_xrCreateFoveationProfileFB(m_session, &profile_info, &profile);
  if (XR_FAILED(result))
  {
    WARN_LOG_FMT(OPENXR, "OpenXR: xrCreateFoveationProfileFB failed ({}).",
                 static_cast<int>(result));
    return false;
  }

  XrSwapchainStateFoveationFB foveation_state{XR_TYPE_SWAPCHAIN_STATE_FOVEATION_FB};
  foveation_state.flags = 0;
  foveation_state.profile = profile;
  result = m_xrUpdateSwapchainFB(
      swapchain, reinterpret_cast<const XrSwapchainStateBaseHeaderFB*>(&foveation_state));

  // The runtime snapshots the profile during the update; ours can go away immediately.
  if (m_xrDestroyFoveationProfileFB != nullptr)
    m_xrDestroyFoveationProfileFB(profile);

  if (XR_FAILED(result))
  {
    WARN_LOG_FMT(OPENXR, "OpenXR: xrUpdateSwapchainFB (foveation) failed ({}).",
                 static_cast<int>(result));
    return false;
  }

  INFO_LOG_FMT(OPENXR, "OpenXR: Foveation applied: level {} ({}dynamic).", level,
               dynamic ? "" : "non-");
  return true;
}

bool OpenXRManager::IsExtensionEnabled(std::string_view ext_name) const
{
  return std::any_of(m_enabled_extensions.begin(), m_enabled_extensions.end(),
                     [ext_name](const std::string& e) { return e == ext_name; });
}

bool OpenXRManager::IsRuntimeExtensionSupported(std::string_view ext_name)
{
#if defined(ANDROID)
  if (!EnsureAndroidOpenXRLoaderInitialized())
    return false;
#endif

  uint32_t ext_count = 0;
  xrEnumerateInstanceExtensionProperties(nullptr, 0, &ext_count, nullptr);
  std::vector<XrExtensionProperties> exts(ext_count, {XR_TYPE_EXTENSION_PROPERTIES});
  xrEnumerateInstanceExtensionProperties(nullptr, ext_count, &ext_count, exts.data());

  return std::any_of(exts.begin(), exts.end(), [ext_name](const XrExtensionProperties& e) {
    return std::string_view{e.extensionName} == ext_name;
  });
}

OpenXRManager::OpenXRManager() = default;

OpenXRManager::~OpenXRManager()
{
  DestroySession();

  if (m_instance != XR_NULL_HANDLE)
    xrDestroyInstance(m_instance);
}

bool OpenXRManager::CreateInstance(const std::vector<const char*>& extra_extensions)
{
#if defined(ANDROID)
  if (!EnsureAndroidOpenXRLoaderInitialized())
  {
    SetVRStartFailure("the OpenXR loader did not start");
    return false;
  }
#endif

  // Log available API layers.
  uint32_t layer_count = 0;
  xrEnumerateApiLayerProperties(0, &layer_count, nullptr);
  std::vector<XrApiLayerProperties> layers(layer_count, {XR_TYPE_API_LAYER_PROPERTIES});
  xrEnumerateApiLayerProperties(layer_count, &layer_count, layers.data());
  for (const auto& layer : layers)
    INFO_LOG_FMT(OPENXR, "OpenXR: Available API layer: {}", layer.layerName);

  // Enumerate and verify extensions.
  uint32_t ext_count = 0;
  const XrResult ext_result =
      xrEnumerateInstanceExtensionProperties(nullptr, 0, &ext_count, nullptr);
  if (XR_FAILED(ext_result))
  {
    // The loader found no active runtime, or could not load it.
    ERROR_LOG_FMT(OPENXR, "OpenXR: No runtime: xrEnumerateInstanceExtensionProperties failed ({}).",
                  static_cast<int>(ext_result));
    SetVRStartFailure(
        fmt::format("no OpenXR runtime was found (error {})", static_cast<int>(ext_result)),
        "Install your headset's OpenXR runtime (SteamVR, Meta Horizon Link...) "
        "and make it the active one");
    return false;
  }
  std::vector<XrExtensionProperties> exts(ext_count, {XR_TYPE_EXTENSION_PROPERTIES});
  xrEnumerateInstanceExtensionProperties(nullptr, ext_count, &ext_count, exts.data());
  for (const auto& ext : exts)
    INFO_LOG_FMT(OPENXR, "OpenXR: Available extension: {}", ext.extensionName);

  const auto runtime_has = [&exts](std::string_view name) {
    return std::any_of(exts.begin(), exts.end(), [name](const XrExtensionProperties& e) {
      return std::string_view{e.extensionName} == name;
    });
  };

  for (const char* required : extra_extensions)
  {
    if (!runtime_has(required))
    {
      ERROR_LOG_FMT(OPENXR, "OpenXR: Required extension '{}' not available.", required);
      SetMissingExtensionFailure(required);
      return false;
    }
  }

  // XR_FB_passthrough: Windows (Meta Horizon Link exposes it when passthrough over Link
  // is enabled) and Quest standalone, with every graphics binding. Stereo passthrough also
  // needs the coverage target that produces the projection layer's alpha, a Vulkan feature
  // (bSupportsVRPassthroughCoverage); the flat screen only composites the camera feed around
  // its opaque panel, which works on any backend.
  std::vector<const char*> enabled_extensions(extra_extensions);
#if defined(_WIN32) || defined(ANDROID)
  if (runtime_has(XR_FB_PASSTHROUGH_EXTENSION_NAME))
    enabled_extensions.push_back(XR_FB_PASSTHROUGH_EXTENSION_NAME);
#endif

  // Time-domain conversion: lets input sampling locate controller poses at measured "now"
  // instead of the predicted display time. Prediction extrapolates fast-moving controllers
  // several frames ahead, which sprays the aim ray during fast wrist motion.
#if defined(_WIN32)
  if (runtime_has(XR_KHR_WIN32_CONVERT_PERFORMANCE_COUNTER_TIME_EXTENSION_NAME))
    enabled_extensions.push_back(XR_KHR_WIN32_CONVERT_PERFORMANCE_COUNTER_TIME_EXTENSION_NAME);
#elif defined(ANDROID) || defined(__APPLE__)
  if (runtime_has(XR_KHR_CONVERT_TIMESPEC_TIME_EXTENSION_NAME))
    enabled_extensions.push_back(XR_KHR_CONVERT_TIMESPEC_TIME_EXTENSION_NAME);
#endif

  XrVersion requested_api_version = XR_CURRENT_API_VERSION;
  INFO_LOG_FMT(OPENXR, "OpenXR: Requesting API version {}.{}.{}.",
               XR_VERSION_MAJOR(requested_api_version), XR_VERSION_MINOR(requested_api_version),
               XR_VERSION_PATCH(requested_api_version));

  XrApplicationInfo app_info{};
  std::strncpy(app_info.applicationName, "Dolphin Emulator", XR_MAX_APPLICATION_NAME_SIZE - 1);
  app_info.applicationVersion = 1;
  std::strncpy(app_info.engineName, "Dolphin", XR_MAX_ENGINE_NAME_SIZE - 1);
  app_info.engineVersion = 1;
  app_info.apiVersion = requested_api_version;

  // Record which extensions we are enabling for later profile gating.
  m_enabled_extensions.clear();
  for (const char* ext : enabled_extensions)
    m_enabled_extensions.emplace_back(ext);

  XrInstanceCreateInfo create_info{XR_TYPE_INSTANCE_CREATE_INFO};
  create_info.applicationInfo = app_info;
  create_info.enabledExtensionCount = static_cast<uint32_t>(enabled_extensions.size());
  create_info.enabledExtensionNames = enabled_extensions.data();

#if defined(ANDROID)
  XrInstanceCreateInfoAndroidKHR android_create_info{XR_TYPE_INSTANCE_CREATE_INFO_ANDROID_KHR};
  {
    std::lock_guard guard{s_android_openxr_mutex};
    if (!s_android_vm || !s_android_activity)
    {
      ERROR_LOG_FMT(OPENXR, "OpenXR: Android VM/activity not set before xrCreateInstance.");
      return false;
    }
    android_create_info.applicationVM = s_android_vm;
    android_create_info.applicationActivity = s_android_activity;
  }
  create_info.next = &android_create_info;
#endif

  XrResult result = xrCreateInstance(&create_info, &m_instance);
  if (result == XR_ERROR_API_VERSION_UNSUPPORTED && requested_api_version != XR_API_VERSION_1_0)
  {
    WARN_LOG_FMT(OPENXR,
                 "OpenXR: Runtime rejected API version {}.{}.{}; retrying with 1.0.",
                 XR_VERSION_MAJOR(requested_api_version), XR_VERSION_MINOR(requested_api_version),
                 XR_VERSION_PATCH(requested_api_version));
    app_info.apiVersion = XR_API_VERSION_1_0;
    create_info.applicationInfo = app_info;
    result = xrCreateInstance(&create_info, &m_instance);
  }

  if (XR_FAILED(result))
  {
    ERROR_LOG_FMT(OPENXR,
                  "OpenXR: xrCreateInstance failed ({}).",
                  static_cast<int>(result));
    SetVRStartFailure(
        fmt::format("the OpenXR runtime did not start (error {})", static_cast<int>(result)),
        "Check that your headset's software is running, then start the game again");
    return false;
  }

  XrInstanceProperties props{XR_TYPE_INSTANCE_PROPERTIES};
  xrGetInstanceProperties(m_instance, &props);
  m_runtime_name = props.runtimeName;
  m_quest_or_vd_runtime.reset();
  INFO_LOG_FMT(OPENXR, "OpenXR: Runtime '{}' version {}.{}.{}", props.runtimeName,
               XR_VERSION_MAJOR(props.runtimeVersion), XR_VERSION_MINOR(props.runtimeVersion),
               XR_VERSION_PATCH(props.runtimeVersion));

  if (IsExtensionEnabled(XR_FB_DISPLAY_REFRESH_RATE_EXTENSION_NAME))
  {
    XrResult refresh_rate_result =
        xrGetInstanceProcAddr(m_instance, "xrGetDisplayRefreshRateFB",
                              reinterpret_cast<PFN_xrVoidFunction*>(&m_xrGetDisplayRefreshRateFB));
    if (XR_FAILED(refresh_rate_result) || m_xrGetDisplayRefreshRateFB == nullptr)
    {
      WARN_LOG_FMT(OPENXR,
                   "OpenXR: XR_FB_display_refresh_rate enabled but "
                   "xrGetDisplayRefreshRateFB could not be loaded ({}).",
                   static_cast<int>(refresh_rate_result));
      m_xrGetDisplayRefreshRateFB = nullptr;
    }

    else
    {
      INFO_LOG_FMT(OPENXR, "OpenXR: XR_FB_display_refresh_rate enabled.");
    }
  }

  if (IsExtensionEnabled(XR_FB_FOVEATION_EXTENSION_NAME) &&
      IsExtensionEnabled(XR_FB_SWAPCHAIN_UPDATE_STATE_EXTENSION_NAME))
  {
    const auto load_foveation_pfn = [this](const char* name, auto* out_pfn) {
      const XrResult r = xrGetInstanceProcAddr(m_instance, name,
                                               reinterpret_cast<PFN_xrVoidFunction*>(out_pfn));
      if (XR_FAILED(r) || *out_pfn == nullptr)
      {
        WARN_LOG_FMT(OPENXR, "OpenXR: XR_FB_foveation enabled but {} could not be loaded ({}).",
                     name, static_cast<int>(r));
        *out_pfn = nullptr;
        return false;
      }
      return true;
    };

    if (load_foveation_pfn("xrCreateFoveationProfileFB", &m_xrCreateFoveationProfileFB) &&
        load_foveation_pfn("xrDestroyFoveationProfileFB", &m_xrDestroyFoveationProfileFB) &&
        load_foveation_pfn("xrUpdateSwapchainFB", &m_xrUpdateSwapchainFB))
    {
      INFO_LOG_FMT(OPENXR, "OpenXR: XR_FB_foveation enabled.");
    }
    else
    {
      m_xrCreateFoveationProfileFB = nullptr;
      m_xrDestroyFoveationProfileFB = nullptr;
      m_xrUpdateSwapchainFB = nullptr;
    }
  }

#if defined(_WIN32) || defined(ANDROID)
  if (IsExtensionEnabled(XR_FB_PASSTHROUGH_EXTENSION_NAME))
  {
    const auto load_pfn = [this](const char* name, auto* out_pfn) {
      const XrResult r = xrGetInstanceProcAddr(m_instance, name,
                                               reinterpret_cast<PFN_xrVoidFunction*>(out_pfn));
      if (XR_FAILED(r) || *out_pfn == nullptr)
      {
        WARN_LOG_FMT(OPENXR, "OpenXR: XR_FB_passthrough enabled but {} could not be loaded ({}).",
                     name, static_cast<int>(r));
        *out_pfn = nullptr;
        return false;
      }
      return true;
    };

    const bool loaded = load_pfn("xrCreatePassthroughFB", &m_xrCreatePassthroughFB) &&
                        load_pfn("xrDestroyPassthroughFB", &m_xrDestroyPassthroughFB) &&
                        load_pfn("xrPassthroughStartFB", &m_xrPassthroughStartFB) &&
                        load_pfn("xrPassthroughPauseFB", &m_xrPassthroughPauseFB) &&
                        load_pfn("xrCreatePassthroughLayerFB", &m_xrCreatePassthroughLayerFB) &&
                        load_pfn("xrDestroyPassthroughLayerFB", &m_xrDestroyPassthroughLayerFB) &&
                        load_pfn("xrPassthroughLayerPauseFB", &m_xrPassthroughLayerPauseFB) &&
                        load_pfn("xrPassthroughLayerResumeFB", &m_xrPassthroughLayerResumeFB);
    if (loaded)
    {
      INFO_LOG_FMT(OPENXR, "OpenXR: XR_FB_passthrough enabled.");
    }
    else
    {
      m_xrCreatePassthroughFB = nullptr;
      m_xrDestroyPassthroughFB = nullptr;
      m_xrPassthroughStartFB = nullptr;
      m_xrPassthroughPauseFB = nullptr;
      m_xrCreatePassthroughLayerFB = nullptr;
      m_xrDestroyPassthroughLayerFB = nullptr;
      m_xrPassthroughLayerPauseFB = nullptr;
      m_xrPassthroughLayerResumeFB = nullptr;
    }
  }
#endif

#if defined(ANDROID)
  if (IsExtensionEnabled(XR_KHR_ANDROID_THREAD_SETTINGS_EXTENSION_NAME))
  {
    XrResult thread_settings_result =
        xrGetInstanceProcAddr(m_instance, "xrSetAndroidApplicationThreadKHR",
                              &m_xrSetAndroidApplicationThreadKHR);
    if (XR_FAILED(thread_settings_result) || m_xrSetAndroidApplicationThreadKHR == nullptr)
    {
      WARN_LOG_FMT(OPENXR,
                   "OpenXR: XR_KHR_android_thread_settings enabled but "
                   "xrSetAndroidApplicationThreadKHR could not be loaded ({}).",
                   static_cast<int>(thread_settings_result));
      m_xrSetAndroidApplicationThreadKHR = nullptr;
    }
    else
    {
      INFO_LOG_FMT(OPENXR, "OpenXR: XR_KHR_android_thread_settings enabled.");
    }
  }

  if (IsExtensionEnabled(XR_EXT_PERFORMANCE_SETTINGS_EXTENSION_NAME))
  {
    XrResult perf_settings_result =
        xrGetInstanceProcAddr(m_instance, "xrPerfSettingsSetPerformanceLevelEXT",
                              &m_xrPerfSettingsSetPerformanceLevelEXT);
    if (XR_FAILED(perf_settings_result) || m_xrPerfSettingsSetPerformanceLevelEXT == nullptr)
    {
      WARN_LOG_FMT(OPENXR,
                   "OpenXR: XR_EXT_performance_settings enabled but "
                   "xrPerfSettingsSetPerformanceLevelEXT could not be loaded ({}).",
                   static_cast<int>(perf_settings_result));
      m_xrPerfSettingsSetPerformanceLevelEXT = nullptr;
    }
    else
    {
      INFO_LOG_FMT(OPENXR, "OpenXR: XR_EXT_performance_settings enabled.");
    }
  }
#endif

  return true;
}

#if defined(ANDROID)
void OpenXRManager::SetAndroidAppInfo(JavaVM* vm, JNIEnv* env, jobject activity)
{
  std::lock_guard guard{s_android_openxr_mutex};

  if (s_android_activity)
    env->DeleteGlobalRef(s_android_activity);
  if (s_android_application_context)
    env->DeleteGlobalRef(s_android_application_context);

  s_android_vm = vm;
  s_android_loader_initialized = false;
  s_android_activity = activity ? env->NewGlobalRef(activity) : nullptr;
  s_android_application_context = nullptr;

  if (!activity)
    return;

  jclass activity_class = env->GetObjectClass(activity);
  jmethodID get_application_context =
      env->GetMethodID(activity_class, "getApplicationContext", "()Landroid/content/Context;");
  jobject application_context = env->CallObjectMethod(activity, get_application_context);
  if (application_context)
  {
    s_android_application_context = env->NewGlobalRef(application_context);
    env->DeleteLocalRef(application_context);
  }
  env->DeleteLocalRef(activity_class);
}

void OpenXRManager::ClearAndroidAppInfo(JNIEnv* env)
{
  std::lock_guard guard{s_android_openxr_mutex};

  if (s_android_activity)
  {
    env->DeleteGlobalRef(s_android_activity);
    s_android_activity = nullptr;
  }
  if (s_android_application_context)
  {
    env->DeleteGlobalRef(s_android_application_context);
    s_android_application_context = nullptr;
  }

  s_android_vm = nullptr;
  s_android_loader_initialized = false;
}

bool OpenXRManager::RegisterCurrentAndroidThread(AndroidThreadType type, std::string_view label)
{
  if (m_xrSetAndroidApplicationThreadKHR == nullptr)
    return false;

  const uint32_t thread_id = GetCurrentAndroidThreadId();
  if (thread_id == 0)
  {
    WARN_LOG_FMT(OPENXR, "OpenXR: Could not determine Android thread id for '{}'.", label);
    return false;
  }

  {
    // Threads spawn before the video backend creates the XrSession (Core.cpp:344/506
    // both fire from emu/GPU thread bootstrap, before SetSession runs). Queue and
    // replay from SetSession so Meta's runtime sees the thread tags it needs to
    // grant big.LITTLE scheduling and DVFS escalation.
    //
    // The m_session check and the push must be inside the same lock the flush uses,
    // otherwise SetSession's flush could run between our check and our push and leave
    // the entry orphaned.
    std::lock_guard guard(m_pending_thread_registrations_mutex);
    if (m_session == XR_NULL_HANDLE)
    {
      m_pending_thread_registrations.push_back({thread_id, type, std::string(label)});
      INFO_LOG_FMT(OPENXR,
                   "OpenXR: Deferring Android {} thread '{}' (tid={}) — session not yet "
                   "created.",
                   AndroidThreadTypeName(type), label, thread_id);
      return false;
    }
  }

  const auto set_thread = reinterpret_cast<PFN_xrSetAndroidApplicationThreadKHR>(
      m_xrSetAndroidApplicationThreadKHR);
  return SetAndroidApplicationThreadWithFallback(m_instance, m_session, set_thread, type,
                                                 thread_id, label);
}

void OpenXRManager::FlushPendingAndroidThreadRegistrations()
{
  if (m_session == XR_NULL_HANDLE || m_xrSetAndroidApplicationThreadKHR == nullptr)
    return;

  std::vector<PendingAndroidThreadRegistration> to_flush;
  {
    std::lock_guard guard(m_pending_thread_registrations_mutex);
    to_flush.swap(m_pending_thread_registrations);
  }

  if (to_flush.empty())
    return;

  const auto set_thread = reinterpret_cast<PFN_xrSetAndroidApplicationThreadKHR>(
      m_xrSetAndroidApplicationThreadKHR);

  for (const auto& pending : to_flush)
  {
    SetAndroidApplicationThreadWithFallback(m_instance, m_session, set_thread, pending.type,
                                            pending.thread_id, pending.label);
  }
}

bool OpenXRManager::RequestAndroidHighPerformanceLevel()
{
  if (m_session == XR_NULL_HANDLE || m_xrPerfSettingsSetPerformanceLevelEXT == nullptr)
    return false;

  if (!Config::Get(Config::GFX_VR_QUEST_CPU_LEVEL_5_HINT))
  {
    INFO_LOG_FMT(OPENXR,
                 "OpenXR: Quest CPU level 5 hint disabled; not requesting sustained high.");
    return false;
  }

  const auto set_performance_level = reinterpret_cast<PFN_xrPerfSettingsSetPerformanceLevelEXT>(
      m_xrPerfSettingsSetPerformanceLevelEXT);

  const auto request_domain = [&](XrPerfSettingsDomainEXT domain) {
    constexpr XrPerfSettingsLevelEXT level = XR_PERF_SETTINGS_LEVEL_SUSTAINED_HIGH_EXT;
    const XrResult result = set_performance_level(m_session, domain, level);
    if (XR_FAILED(result))
    {
      char result_string[XR_MAX_RESULT_STRING_SIZE]{};
      xrResultToString(m_instance, result, result_string);
      WARN_LOG_FMT(OPENXR,
                   "OpenXR: xrPerfSettingsSetPerformanceLevelEXT failed for {}: {}",
                   PerfSettingsDomainName(domain), result_string);
      return false;
    }

    INFO_LOG_FMT(OPENXR, "OpenXR: Requested {} performance level SUSTAINED_HIGH.",
                 PerfSettingsDomainName(domain));
    return true;
  };

  const bool cpu_ok = request_domain(XR_PERF_SETTINGS_DOMAIN_CPU_EXT);
  const bool gpu_ok = request_domain(XR_PERF_SETTINGS_DOMAIN_GPU_EXT);
  return cpu_ok && gpu_ok;
}
#endif

bool OpenXRManager::InitializeSystem()
{
  XrSystemGetInfo system_info{XR_TYPE_SYSTEM_GET_INFO};
  system_info.formFactor = XR_FORM_FACTOR_HEAD_MOUNTED_DISPLAY;

  const XrResult result = xrGetSystem(m_instance, &system_info, &m_system_id);
  if (XR_FAILED(result))
  {
    ERROR_LOG_FMT(OPENXR,
                  "OpenXR: xrGetSystem failed ({}). Is a headset connected?",
                  static_cast<int>(result));
    const std::string runtime = m_runtime_name.empty() ? "the OpenXR runtime" : m_runtime_name;
    if (result == XR_ERROR_FORM_FACTOR_UNAVAILABLE)
    {
      SetVRStartFailure(fmt::format("{} sees no headset", runtime),
                        "Connect and turn on the headset, wait until its software shows it, then "
                        "start the game again");
    }
    else
    {
      SetVRStartFailure(
          fmt::format("{} found no headset (error {})", runtime, static_cast<int>(result)),
          "Check that the headset is connected and on");
    }
    return false;
  }

  XrSystemProperties props{XR_TYPE_SYSTEM_PROPERTIES};
#if defined(_WIN32) || defined(ANDROID)
  XrSystemPassthroughPropertiesFB passthrough_props{XR_TYPE_SYSTEM_PASSTHROUGH_PROPERTIES_FB};
  if (m_xrCreatePassthroughFB != nullptr)
    props.next = &passthrough_props;
#endif
  xrGetSystemProperties(m_instance, m_system_id, &props);
  m_system_name = props.systemName;
  m_quest_or_vd_runtime.reset();
  m_system_vendor_id = props.vendorId;
#if defined(_WIN32) || defined(ANDROID)
  m_system_supports_fb_passthrough = passthrough_props.supportsPassthrough == XR_TRUE;
#else
  m_system_supports_fb_passthrough = false;
#endif
  INFO_LOG_FMT(OPENXR, "OpenXR: System '{}' (vendor {:08x})", props.systemName, props.vendorId);
  if (m_xrCreatePassthroughFB != nullptr)
  {
    INFO_LOG_FMT(OPENXR, "OpenXR: XR_FB_passthrough system support: {}",
                 m_system_supports_fb_passthrough ? "yes" : "no");
  }

  return true;
}

bool OpenXRManager::EnumerateViewConfigurations()
{
  uint32_t view_count = 0;
  XrResult result = xrEnumerateViewConfigurationViews(
      m_instance, m_system_id, XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO, 0, &view_count, nullptr);

  if (XR_FAILED(result) || view_count != 2)
  {
    ERROR_LOG_FMT(OPENXR,
                  "OpenXR: Failed to enumerate view configs or unexpected count ({}). "
                  "Expected 2 views for stereo.",
                  view_count);
    return false;
  }

  m_view_config_views.fill({XR_TYPE_VIEW_CONFIGURATION_VIEW});
  XR_CHECK(xrEnumerateViewConfigurationViews(m_instance, m_system_id,
                                             XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO,
                                             view_count, &view_count, m_view_config_views.data()));

  // Bake the user's resolution scale into the recommended sizes so every consumer
  // (swapchain creation, per-eye blit rects, GetEyeWidth/Height) stays consistent.
  // Read through Config::Get: this can run before g_ActiveConfig is populated.
  m_recommended_view_config_views = m_view_config_views;
  m_failed_eye_resolution_scale = 0.0f;
  ApplyEyeResolutionScale(Config::Get(Config::GFX_VR_RESOLUTION_SCALE));

  uint32_t blend_count = 0;
  xrEnumerateEnvironmentBlendModes(m_instance, m_system_id,
                                   XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO, 0, &blend_count,
                                   nullptr);
  m_supported_blend_modes.resize(blend_count);
  xrEnumerateEnvironmentBlendModes(m_instance, m_system_id,
                                   XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO, blend_count,
                                   &blend_count, m_supported_blend_modes.data());
  INFO_LOG_FMT(OPENXR, "OpenXR: {} environment blend mode(s) supported", blend_count);
  if (SupportsAlphaBlend())
    INFO_LOG_FMT(OPENXR, "OpenXR: Alpha-blend passthrough (AR) is available");

  return true;
}

void OpenXRManager::SetSession(XrSession session)
{
  // The input thread polls the previous session's actions.
  StopInputThread();
  // Passthrough objects are children of the previous session; drop them before switching.
  DestroyFBPassthrough();

  m_session = session;

  if (m_session == XR_NULL_HANDLE)
  {
    DestroyInputActions();
    ResetInputActionsState();
    return;
  }

  CaptureStartupDisplayRefreshRateFromExtension();

#if defined(ANDROID)
  // Replay any thread tags that were deferred while the session was being created.
  FlushPendingAndroidThreadRegistrations();
#endif

  if (!InitializeInputActions())
  {
    WARN_LOG_FMT(OPENXR, "OpenXR: Controller input actions unavailable.");
    ResetInputActionsState();
    return;
  }
  StartInputThread();
}

void OpenXRManager::ApplyEyeResolutionScale(float scale)
{
  const float resolution_scale =
      std::isfinite(scale) ? std::clamp(scale, Config::GFX_VR_RESOLUTION_SCALE_MIN,
                                        Config::GFX_VR_RESOLUTION_SCALE_MAX) :
                             1.0f;
  m_eye_resolution_scale = resolution_scale;

  for (size_t i = 0; i < m_view_config_views.size(); ++i)
  {
    auto& view = m_view_config_views[i];
    view = m_recommended_view_config_views[i];
    const uint32_t recommended_w = view.recommendedImageRectWidth;
    const uint32_t recommended_h = view.recommendedImageRectHeight;

    if (std::abs(resolution_scale - 1.0f) > 0.001f)
    {
      // Round to a multiple of 4 and clamp to the runtime's limits.
      const auto scale_dim = [resolution_scale](uint32_t dim, uint32_t max_dim) {
        const auto scaled = static_cast<uint32_t>(std::lround(dim * resolution_scale / 4.0)) * 4;
        // std::clamp needs lo <= hi; a runtime maximum below 64 wins.
        return std::clamp<uint32_t>(scaled, std::min<uint32_t>(64, max_dim), max_dim);
      };
      view.recommendedImageRectWidth = scale_dim(recommended_w, view.maxImageRectWidth);
      view.recommendedImageRectHeight = scale_dim(recommended_h, view.maxImageRectHeight);
    }

    INFO_LOG_FMT(OPENXR, "OpenXR: Eye {} recommended {}x{} (max {}x{}), using {}x{} (scale {})", i,
                 recommended_w, recommended_h, view.maxImageRectWidth, view.maxImageRectHeight,
                 view.recommendedImageRectWidth, view.recommendedImageRectHeight,
                 resolution_scale);
  }
}

bool OpenXRManager::ChangeEyeResolutionScale(float scale)
{
  if (!m_swapchain)
    return false;

  // Android finalizes frames on the submit worker, which still references the eye images.
  if (!m_swapchain->WaitForPendingFrameFinalization("eye resolution change"))
    return false;

  const float old_scale = m_eye_resolution_scale;
  const std::array<XrViewConfigurationView, 2> old_views = m_view_config_views;
  ApplyEyeResolutionScale(scale);
  bool size_changed = false;
  for (size_t i = 0; i < old_views.size(); ++i)
  {
    size_changed |= old_views[i].recommendedImageRectWidth !=
                        m_view_config_views[i].recommendedImageRectWidth ||
                    old_views[i].recommendedImageRectHeight !=
                        m_view_config_views[i].recommendedImageRectHeight;
  }
  if (!size_changed)
    return true;

  const u64 start_us = Common::Timer::NowUs();
  const bool paused = PauseFrameThread();
  const u64 generation = m_swapchain_generation.load();
  // Never swap swapchains under a running pacing thread.
  const bool recreated = (paused || !IsFrameThreadActive()) &&
                         m_swapchain->RecreateEyeSwapchains(generation);
  if (recreated)
  {
    m_swapchain_generation.store(generation + 1);
    m_failed_eye_resolution_scale = 0.0f;
  }
  else
  {
    m_view_config_views = old_views;
    m_eye_resolution_scale = old_scale;
    m_failed_eye_resolution_scale = scale;
  }
  if (paused)
    ResumeFrameThread();

  if (recreated)
  {
    INFO_LOG_FMT(OPENXR, "XRResize: eye swapchains {}x{} -> {}x{} (scale {:.2f} -> {:.2f}), "
                         "generation {} -> {}, {} us",
                 old_views[0].recommendedImageRectWidth, old_views[0].recommendedImageRectHeight,
                 m_view_config_views[0].recommendedImageRectWidth,
                 m_view_config_views[0].recommendedImageRectHeight, old_scale, scale, generation,
                 generation + 1, Common::Timer::NowUs() - start_us);
  }
  else
  {
    ERROR_LOG_FMT(OPENXR, "XRResize: could not recreate the eye swapchains at scale {:.2f}; "
                          "keeping {:.2f}",
                  scale, old_scale);
  }
  return recreated;
}

bool OpenXRManager::UpdateSwapchainMode(bool flat_screen)
{
  if (!m_swapchain || flat_screen == m_swapchains_flat)
    return true;

  // Android finalizes frames on the submit worker, which still references the eye images.
  if (!m_swapchain->WaitForPendingFrameFinalization("VR mode switch"))
    return false;

  // CreateSwapchainSet reads the new mode from the config: layered and foveated images are for
  // VR stereo only, the flat panel uses one plain swapchain per eye.
  const u64 start_us = Common::Timer::NowUs();
  const bool paused = PauseFrameThread();
  const u64 generation = m_swapchain_generation.load();
  // Never swap swapchains under a running pacing thread.
  const bool recreated =
      (paused || !IsFrameThreadActive()) && m_swapchain->RecreateEyeSwapchains(generation);
  if (recreated)
  {
    m_swapchain_generation.store(generation + 1);
    m_swapchains_flat = flat_screen;
  }
  if (paused)
    ResumeFrameThread();

  if (!recreated)
  {
    if (!m_swapchain_mode_switch_failed)
    {
      ERROR_LOG_FMT(OPENXR, "OpenXR: could not recreate the eye swapchains for the {}; retrying.",
                    flat_screen ? "flat screen" : "VR stereo");
    }
    m_swapchain_mode_switch_failed = true;
    return false;
  }

  m_swapchain_mode_switch_failed = false;
  // The panel appears in front of the head, as when a game starts on the flat screen.
  if (flat_screen)
    ResetFlatScreenAnchor();
  INFO_LOG_FMT(OPENXR, "OpenXR: switched to the {}: eye swapchains generation {} -> {}, {} us",
               flat_screen ? "flat screen" : "VR stereo", generation, generation + 1,
               Common::Timer::NowUs() - start_us);
  return true;
}

bool OpenXRManager::IsSwapchainGenerationRetired(u64 generation) const
{
  // Once a newer generation was submitted the pacing thread never re-submits older content.
  // A few more frames cover compositors that still sample the last image of the old one.
  constexpr u32 GRACE_END_FRAMES = 8;
  std::lock_guard lock(m_generation_mutex);
  return m_last_submitted_generation > generation &&
         m_end_frames_with_generation >= GRACE_END_FRAMES;
}

bool OpenXRManager::PauseFrameThread()
{
  if (!IsFrameThreadActive())
    return false;

  std::unique_lock<std::mutex> lock(m_publish_mutex);
  m_frame_thread_pause_requested.store(true, std::memory_order_release);
  m_publish_cv.notify_all();
  // The thread finishes its current frame first; a frame takes at most a few display periods.
  const bool paused = m_publish_cv.wait_for(lock, std::chrono::milliseconds(250), [&] {
    return m_frame_thread_paused || !m_frame_thread_running.load(std::memory_order_acquire);
  });
  if (!paused || !m_frame_thread_paused)
  {
    WARN_LOG_FMT(OPENXR, "OpenXR: pacing thread did not pause in time.");
    m_frame_thread_pause_requested.store(false, std::memory_order_release);
    m_publish_cv.notify_all();
    return false;
  }
  return true;
}

void OpenXRManager::ResumeFrameThread()
{
  std::lock_guard<std::mutex> lock(m_publish_mutex);
  m_frame_thread_pause_requested.store(false, std::memory_order_release);
  m_publish_cv.notify_all();
}

void OpenXRManager::SetSwapchain(IOpenXRSwapchain* swapchain)
{
  if (swapchain == nullptr)
  {
    // Stop before the backend destroys the swapchains: the pacing thread's heartbeat
    // layers reference swapchain handles, and EndFrame takes the graphics queue lock.
    StopFrameThread();
    HideScreenOverlay();
    m_swapchain = nullptr;
    // XFB pose stamps hold poses in the (possibly outgoing) session's reference space.
    m_xfb_pose_stamps = {};
    m_xfb_pose_stamp_next = 0;
    m_present_eye_views_valid = false;
    return;
  }

  m_swapchain = swapchain;
  // The backend just made the eye swapchains for the current mode.
  m_swapchains_flat =
      g_ActiveConfig.vr_flat_screen && g_ActiveConfig.stereo_mode != StereoMode::OpenXR;
  m_swapchain_mode_switch_failed = false;
  m_flat_rendered_generation = ~u64{0};
  if (!swapchain->SupportsDetachedFrameLoop())
  {
    INFO_LOG_FMT(OPENXR, "OpenXR: backend requires the inline frame flow (no pacing thread).");
  }
  else if (Config::Get(Config::GFX_VR_USE_XR_PACING_THREAD))
  {
    StartFrameThread();
  }
  else
  {
    INFO_LOG_FMT(OPENXR, "OpenXR: XR pacing thread disabled by config (legacy frame flow).");
  }
}

void OpenXRManager::StartFrameThread()
{
  if (m_frame_thread.joinable())
    return;

  m_frame_thread_should_exit.store(false, std::memory_order_release);
  m_frame_thread_running.store(true, std::memory_order_release);
  m_frame_thread = std::thread(&OpenXRManager::FrameThreadLoop, this);
  INFO_LOG_FMT(OPENXR, "OpenXR: XR pacing thread started.");
}

void OpenXRManager::StopFrameThread()
{
  if (!m_frame_thread.joinable())
    return;

  m_frame_thread_should_exit.store(true, std::memory_order_release);
  {
    std::lock_guard<std::mutex> lock(m_publish_mutex);
    m_publish_cv.notify_all();
  }
  m_frame_thread.join();
  m_frame_thread_running.store(false, std::memory_order_release);
  {
    // Nobody asks for replays without the pacing thread.
    std::lock_guard<std::mutex> lock(m_publish_mutex);
    m_replay_request_pending.store(false, std::memory_order_release);
    m_replay_answer_serial = m_replay_request_serial;
  }
  INFO_LOG_FMT(OPENXR, "OpenXR: XR pacing thread stopped.");
}

void OpenXRManager::StartInputThread()
{
  if (m_input_thread.joinable())
    return;

  const int poll_hz = Config::Get(Config::GFX_VR_INPUT_POLL_HZ);
  if (poll_hz <= 0)
  {
    INFO_LOG_FMT(OPENXR, "OpenXR: XR input thread disabled by config (input polled per frame).");
    return;
  }

  m_input_thread_should_exit.store(false, std::memory_order_release);
  m_input_thread_running.store(true, std::memory_order_release);
  m_input_thread = std::thread(&OpenXRManager::InputThreadLoop, this);
  INFO_LOG_FMT(OPENXR, "OpenXR: XR input thread started ({} Hz).", poll_hz);
}

void OpenXRManager::StopInputThread()
{
  if (!m_input_thread.joinable())
    return;

  m_input_thread_should_exit.store(true, std::memory_order_release);
  m_input_thread.join();
  m_input_thread_running.store(false, std::memory_order_release);
  INFO_LOG_FMT(OPENXR, "OpenXR: XR input thread stopped.");
}

void OpenXRManager::InputThreadLoop()
{
  Common::SetCurrentThreadName("OpenXR Input");
#if defined(ANDROID)
  RegisterCurrentAndroidThread(AndroidThreadType::ApplicationWorker, "OpenXR Input");
#endif

  // xrSyncActions and xrLocateSpace have no external synchronization requirement, so they can
  // run here while the pacing thread is inside the frame protocol.
  bool reset_pending = false;
  while (!m_input_thread_should_exit.load(std::memory_order_acquire))
  {
    if (!m_session_running.load(std::memory_order_acquire))
    {
      if (reset_pending)
      {
        ResetInputActionsState();
        reset_pending = false;
      }
      std::this_thread::sleep_for(std::chrono::milliseconds(5));
      continue;
    }

    const int poll_hz = std::clamp(g_ActiveConfig.vr_input_poll_hz, 30, 1000);
    const auto period = std::chrono::microseconds(1'000'000 / poll_hz);
    const auto start = std::chrono::steady_clock::now();
    UpdateInputActions();
    reset_pending = true;
    std::this_thread::sleep_until(start + period);
  }
}

void OpenXRManager::ShutdownSession()
{
  StopFrameThread();
  StopInputThread();

  if (m_session == XR_NULL_HANDLE || !m_session_running.load(std::memory_order_acquire))
    return;

  INFO_LOG_FMT(OPENXR, "OpenXR: Requesting running session exit before teardown.");
  m_exit_requested.store(true, std::memory_order_release);
  const XrResult request_result = xrRequestExitSession(m_session);
  if (XR_FAILED(request_result))
  {
    WARN_LOG_FMT(OPENXR, "OpenXR: xrRequestExitSession failed during teardown ({}).",
                 static_cast<int>(request_result));
    return;
  }

  // xrRequestExitSession is asynchronous. Give the runtime enough time to report STOPPING,
  // whose event handler performs the only spec-valid xrEndSession call, and then EXITING. Waiting
  // for the terminal event is important on PC runtimes: the compositor can still be consuming the
  // last submitted swapchain image after xrEndSession has merely made the session non-running.
  // Destruction remains legal from any state, so a misbehaving runtime cannot hang shutdown.
  constexpr auto shutdown_timeout = std::chrono::milliseconds(500);
  const auto deadline = std::chrono::steady_clock::now() + shutdown_timeout;
  while (m_session_state != XR_SESSION_STATE_EXITING &&
         m_session_state != XR_SESSION_STATE_LOSS_PENDING &&
         std::chrono::steady_clock::now() < deadline)
  {
    PollEvents();
    if (m_session_state != XR_SESSION_STATE_EXITING &&
        m_session_state != XR_SESSION_STATE_LOSS_PENDING)
      std::this_thread::sleep_for(std::chrono::milliseconds(1));
  }

  if (m_session_state != XR_SESSION_STATE_EXITING &&
      m_session_state != XR_SESSION_STATE_LOSS_PENDING)
  {
    WARN_LOG_FMT(OPENXR,
                 "OpenXR: Runtime did not finish session exit within 500 ms (state={}); "
                 "continuing bounded teardown.",
                 static_cast<int>(m_session_state));
  }
}

void OpenXRManager::DestroySession()
{
  SetSwapchain(nullptr);
  ShutdownSession();
  DestroyInputActions();
  ResetInputActionsState();
  DestroyFBPassthrough();

  if (m_reference_space != XR_NULL_HANDLE)
  {
    xrDestroySpace(m_reference_space);
    m_reference_space = XR_NULL_HANDLE;
  }
  if (m_view_space != XR_NULL_HANDLE)
  {
    xrDestroySpace(m_view_space);
    m_view_space = XR_NULL_HANDLE;
  }

  if (m_session != XR_NULL_HANDLE)
  {
    xrDestroySession(m_session);
    m_session = XR_NULL_HANDLE;
  }

  // Everything below belongs to a session or its frame loop. Keep only the instance/system and
  // instance-level extension state so a subsequent game starts from the same state as a newly
  // constructed manager without forcing the runtime through VR_Shutdown/VR_Init again.
  m_session_state = XR_SESSION_STATE_UNKNOWN;
  m_session_running.store(false, std::memory_order_release);
  m_session_focused.store(false, std::memory_order_release);
  m_exit_render_loop = false;
  m_session_end.store(SessionEnd::None, std::memory_order_release);
  m_exit_requested.store(false, std::memory_order_release);
  m_frame_state = {XR_TYPE_FRAME_STATE};
  m_view_state_flags = 0;
  m_predicted_display_time_snapshot.store(0, std::memory_order_release);
  m_predicted_display_period_snapshot.store(0, std::memory_order_release);
  m_should_render_snapshot.store(false, std::memory_order_release);
  m_last_predicted_display_time = 0;
  m_estimated_display_period_ms.store(0.0, std::memory_order_release);
  m_startup_display_refresh_rate_hz.store(0.0f, std::memory_order_release);

  {
    std::lock_guard<std::mutex> lock(m_publish_mutex);
    m_published_frame = {};
    m_publish_serial = 0;
    m_replay_request = {};
    m_replay_request_serial = 0;
    m_replay_answer_serial = 0;
    m_replay_request_pending.store(false, std::memory_order_release);
  }
  m_replay_available.store(false, std::memory_order_release);
  m_replay_submit_views = nullptr;
  m_video_handoff_active.store(0, std::memory_order_release);

  {
    std::lock_guard lock(m_aim_mapping_mutex);
    m_published_aim_mapping = {};
  }
  m_views = {};
  m_views_located = false;
  m_tracked_views = {};
  m_replay_tracked_views = {};
  m_eye_views = {};
  ++m_pose_generation;
  {
    std::lock_guard lock(m_input_head_pose_mutex);
    m_input_head_pose = {};
    m_input_head_center = {};
    m_input_eye_views = {};
  }
  m_rendered_eye_views = {};
  m_submitted_eye_views = {};
  m_present_eye_views = {};
  m_present_eye_views_valid = false;
  m_xfb_pose_stamps = {};
  m_xfb_pose_stamp_next = 0;
  m_xfb_pose_stamp_serial = 0;
  m_logged_interaction_profiles = {XR_NULL_PATH, XR_NULL_PATH};
  m_home_set = false;
  m_home_position = {0.f, 0.f, 0.f};
  m_recenter_requested.store(false, std::memory_order_release);
  ResetFlatScreenAnchor();
  m_flat_quad_layers = {{{XR_TYPE_COMPOSITION_LAYER_QUAD}, {XR_TYPE_COMPOSITION_LAYER_QUAD}}};
  m_controller_anchor_cache_valid = {false, false};
}

void OpenXRManager::PublishFrame(const std::array<XrCompositionLayerProjectionView, 2>& views,
                                 XrCompositionLayerFlags layer_flags)
{
  // Frames rendered before the first LocateViews of a session carry unseeded (all-zero
  // orientation) poses; submitting or heartbeating those gets XR_ERROR_POSE_INVALID.
  const auto valid_orientation = [](const XrQuaternionf& q) {
    return q.x != 0.0f || q.y != 0.0f || q.z != 0.0f || q.w != 0.0f;
  };
  if (!valid_orientation(views[0].pose.orientation) ||
      !valid_orientation(views[1].pose.orientation))
  {
    return;
  }

  std::lock_guard<std::mutex> lock(m_publish_mutex);
  m_published_frame.generation = m_swapchain_generation.load();
  m_published_frame.is_quad = false;
  m_published_frame.views = views;
  m_published_frame.layer_flags = layer_flags;
  m_publish_serial++;
  m_publish_cv.notify_all();
}

void OpenXRManager::SetReplayAvailable(bool available)
{
  if (m_replay_available.exchange(available, std::memory_order_acq_rel) == available)
    return;
  std::lock_guard<std::mutex> lock(m_publish_mutex);
  // A request nobody will draw now is answered, so the pacing thread does not wait for it.
  if (!available && m_replay_request_pending.exchange(false, std::memory_order_acq_rel))
    m_replay_answer_serial = std::max(m_replay_answer_serial, m_replay_request.serial);
  m_publish_cv.notify_all();
}

std::optional<OpenXRManager::ReplayRequest> OpenXRManager::TakeReplayRequest()
{
  std::lock_guard<std::mutex> lock(m_publish_mutex);
  if (!m_replay_request_pending.exchange(false, std::memory_order_acq_rel))
    return std::nullopt;
  return m_replay_request;
}

void OpenXRManager::AnswerReplayRequest(u64 serial)
{
  std::lock_guard<std::mutex> lock(m_publish_mutex);
  m_replay_answer_serial = std::max(m_replay_answer_serial, serial);
  m_publish_cv.notify_all();
}

bool OpenXRManager::RequestReplayForFrame(XrTime display_time, u64* out_serial)
{
  *out_serial = 0;
  // The views this headset frame will be shown from. Only xrLocateViews: the video thread owns
  // the live pose state (m_eye_views, the home position, recentering).
  XrViewLocateInfo locate_info{XR_TYPE_VIEW_LOCATE_INFO};
  locate_info.viewConfigurationType = XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO;
  locate_info.displayTime = display_time;
  locate_info.space = m_reference_space;
  XrViewState view_state{XR_TYPE_VIEW_STATE};
  std::array<XrView, 2> views{{{XR_TYPE_VIEW}, {XR_TYPE_VIEW}}};
  uint32_t view_count = static_cast<uint32_t>(views.size());
  if (XR_FAILED(xrLocateViews(m_session, &locate_info, &view_state, view_count, &view_count,
                              views.data())) ||
      view_count < 2 || (view_state.viewStateFlags & XR_VIEW_STATE_ORIENTATION_VALID_BIT) == 0)
  {
    return false;
  }
  // Without a valid position the eyes turn around their last tracked one, as in LocateViews.
  m_replay_tracked_views.Update(views.data(), view_count, view_state.viewStateFlags);

  std::lock_guard<std::mutex> lock(m_publish_mutex);
  // One request at a time. One the video thread already took is being drawn: wait for it. One
  // still in the mailbox takes this frame's views instead.
  const bool outstanding = m_replay_answer_serial < m_replay_request_serial;
  if (outstanding && !m_replay_request_pending.load(std::memory_order_acquire))
  {
    *out_serial = m_replay_request_serial;
    return false;
  }
  if (!outstanding)
    ++m_replay_request_serial;
  m_replay_request.serial = m_replay_request_serial;
  m_replay_request.display_time = display_time;
  m_replay_request.views = m_replay_tracked_views.GetViews();
  m_replay_request.swapchain_generation = m_swapchain_generation.load();
  m_replay_request_pending.store(true, std::memory_order_release);
  *out_serial = m_replay_request_serial;
  return true;
}

void OpenXRManager::PublishQuadFrame(const std::array<XrCompositionLayerQuad, 2>& quads,
                                     uint32_t quad_count)
{
  std::lock_guard<std::mutex> lock(m_publish_mutex);
  m_published_frame.generation = m_swapchain_generation.load();
  m_published_frame.is_quad = true;
  m_published_frame.quads = quads;
  m_published_frame.quad_count = std::min<uint32_t>(quad_count, 2);
  m_publish_serial++;
  m_publish_cv.notify_all();
}

void OpenXRManager::FrameThreadLoop()
{
  Common::SetCurrentThreadName("OpenXR Pacing");
#if defined(ANDROID)
  // Meta's runtime applies big.LITTLE pinning / DVFS escalation to tagged threads.
  RegisterCurrentAndroidThread(AndroidThreadType::RendererWorker, "OpenXR Pacing");
  // A fast core, but off the CPU/Video cores so the wakeup-heavy pacing loop doesn't
  // steal cycles from the emulator's hot threads.
  if (Config::Get(Config::GFX_VR_PIN_EMULATION_CORES))
  {
    const int core =
        Common::PinCurrentThreadToPerformanceCore(Common::ThreadCoreRole::VRPacing);
    if (core >= 0)
      INFO_LOG_FMT(OPENXR, "OpenXR: Pinned pacing thread to performance core cpu{}.", core);
  }
#endif

  // Last content handed over by the game; re-submitted every display period while no
  // fresh frame arrives ("heartbeat"). The compositor reprojects it with the current
  // head pose (ATW), which is what makes sub-refresh-rate games feel smooth — the job
  // the old Opcode Replay re-rendering used to do, at zero GPU cost.
  PublishedXRFrame last_frame;
  bool have_frame = false;
  uint64_t consumed_serial = 0;

  // Rolling 5s instrumentation window.
  u64 stats_start_us = Common::Timer::NowUs();
  u32 stat_cycles = 0, stat_fresh = 0, stat_repeat = 0, stat_empty = 0;
  u32 stat_handoff_waited = 0;  // 50us slices spent waiting out a video-thread handoff
  // Frame-first cycles that asked for a replay, and those whose replay was not ready in time.
  u32 stat_replays_requested = 0, stat_replays_late = 0;
  double stat_wait_ms = 0.0, stat_end_ms = 0.0, stat_content_wait_ms = 0.0;
  // The emulation speed seen at each cycle (1.0 = full speed), to tell a slower game from a
  // slower display.
  double stat_speed_sum = 0.0, stat_speed_min = 0.0;

  // Smoothed xrEndFrame cost. Cheap on Quest (~0.5ms) but 1–5ms on PC runtimes like
  // Virtual Desktop; the content-wait budget must shrink accordingly or a full pacing
  // cycle exceeds the display period and the thread can no longer hold refresh rate.
  double endframe_ema_us = 500.0;
  u64 last_cycle_us = 0;

  // Heartbeat mode (g_ActiveConfig.vr_eager_heartbeat, read live each cycle so it can be
  // toggled mid-session for A/B testing):
  //
  // Eager (opt-in): run one cycle per display period and re-submit the last
  // frame whenever the game is slower — there is no runtime motion smoothing on Quest,
  // so filling every compositor slot is a straight win (measured: 72/72, 0 stales).
  //
  // Lazy (the default): wait for the game to publish BEFORE starting a frame cycle, so the
  // runtime sees the app's true cadence. PC runtimes (Virtual Desktop, SteamVR, Meta
  // Link) key their motion smoothing (SSW/ASW) off the app frame rate — a full-rate
  // heartbeat makes them disable it and exposes the raw sub-refresh cadence beat as
  // head-tracking judder. Heartbeat then fires only as a keep-alive when content stops
  // flowing entirely (loading screens, shader compilation).

  while (!m_frame_thread_should_exit.load(std::memory_order_acquire))
  {
    // Parked by PauseFrameThread (eye swapchain recreation): between frames, keeping last_frame.
    if (m_frame_thread_pause_requested.load(std::memory_order_acquire))
    {
      std::unique_lock<std::mutex> lock(m_publish_mutex);
      m_frame_thread_paused = true;
      m_publish_cv.notify_all();
      m_publish_cv.wait(lock, [&] {
        return !m_frame_thread_pause_requested.load(std::memory_order_acquire) ||
               m_frame_thread_should_exit.load(std::memory_order_acquire);
      });
      m_frame_thread_paused = false;
      continue;
    }

    const bool eager_heartbeat = g_ActiveConfig.vr_eager_heartbeat;
    const u64 cycle_start_us = Common::Timer::NowUs();
    if (!PollEvents())
      break;

    if (!m_session_running.load(std::memory_order_acquire))
    {
      std::this_thread::sleep_for(std::chrono::milliseconds(5));
      continue;
    }

    // Frame-first (VR frame interpolation): a sealed game frame can be drawn again for any
    // headset frame, so every display period gets a frame drawn from its own head pose. The
    // cycle starts without waiting for the game, then asks the video thread for a replay.
    const bool frame_first = m_replay_available.load(std::memory_order_acquire);
    if (!eager_heartbeat && !frame_first)
    {
      // Pace to the game: block here (outside the XR frame protocol) until a frame is
      // published or the keep-alive interval elapses.
      std::unique_lock<std::mutex> lock(m_publish_mutex);
      m_publish_cv.wait_for(lock, std::chrono::milliseconds(150), [&] {
        return m_publish_serial != consumed_serial ||
               m_replay_available.load(std::memory_order_acquire) ||
               m_frame_thread_should_exit.load(std::memory_order_acquire) ||
               m_frame_thread_pause_requested.load(std::memory_order_acquire);
      });
      if (m_frame_thread_should_exit.load(std::memory_order_acquire))
        break;
      if (m_frame_thread_pause_requested.load(std::memory_order_acquire))
        continue;
    }

    const u64 t0 = Common::Timer::NowUs();
    if (!WaitFrame())
    {
      std::this_thread::sleep_for(std::chrono::milliseconds(2));
      continue;
    }
    const u64 t1 = Common::Timer::NowUs();
    if (!BeginFrame())
      continue;

    const bool should_render = m_should_render_snapshot.load(std::memory_order_acquire);
    const int64_t period_ns = m_predicted_display_period_snapshot.load(std::memory_order_acquire);

    // Wait for the game to hand over a fresh frame for as long as this cycle can afford:
    // one display period minus the time already spent since xrWaitFrame returned, minus
    // the (smoothed) xrEndFrame cost on this runtime, minus a scheduling margin. This is
    // the longest pickup window that still keeps the full cycle within one period — a
    // shorter window makes frames slip a whole cycle (visible judder), a longer one
    // makes the pacing thread miss compositor deadlines (VDXR's xrEndFrame alone costs
    // 1–5 ms, vs ~0.5 ms on Quest).
    const u64 t2 = Common::Timer::NowUs();
    bool fresh = false;
    if (should_render)
    {
      const int64_t since_wait_ns = static_cast<int64_t>(t2 - t1) * 1000;
      int64_t budget_ns = period_ns - since_wait_ns -
                          static_cast<int64_t>(endframe_ema_us * 1000.0) - 1'000'000;
      budget_ns = std::clamp<int64_t>(budget_ns, 0, period_ns);
      // Catch-up: a healthy cycle equals one period (xrWaitFrame throttles), so only
      // treat >125% of a period as an overrun worth skipping the content wait for.
      if (static_cast<int64_t>(last_cycle_us) * 1000 > period_ns + period_ns / 4)
        budget_ns = 0;
      // Lazy mode already waited for content before the cycle started; just consume.
      if (!eager_heartbeat && !frame_first)
        budget_ns = 0;

      // Frame-first: the replay for this display time, waited for as long as the content
      // wait above allows. A late one is shown by a later cycle (it is never dropped: once its
      // image is released, the views of the frame shown must be its own).
      u64 replay_serial = 0;
      if (frame_first)
      {
        if (RequestReplayForFrame(m_frame_state.predictedDisplayTime, &replay_serial))
          Core::System::GetInstance().GetFifo().WakeGpuThread();
        if (replay_serial != 0)
          stat_replays_requested++;
      }

      std::unique_lock<std::mutex> lock(m_publish_mutex);
      const auto content_ready = [&] {
        return replay_serial != 0 ? m_replay_answer_serial >= replay_serial :
                                    m_publish_serial != consumed_serial;
      };
      if (budget_ns > 0 && !content_ready())
      {
        m_publish_cv.wait_for(lock, std::chrono::nanoseconds(budget_ns), [&] {
          return content_ready() || m_frame_thread_should_exit.load(std::memory_order_acquire) ||
                 m_frame_thread_pause_requested.load(std::memory_order_acquire);
        });
      }
      if (replay_serial != 0 && !content_ready())
        stat_replays_late++;
      if (m_publish_serial != consumed_serial)
      {
        last_frame = m_published_frame;
        consumed_serial = m_publish_serial;
        have_frame = true;
        fresh = true;
      }
    }

    // Never submit while the video thread is swapping the front swapchain image and
    // publishing its matching pose — landing in that window submits the new image with
    // the old pose (backwards ATW warp = a previously shown frame flashes). Bounded so
    // a stuck video thread can never hang the pacing loop; on the last iteration we
    // proceed anyway (a rare single-frame mismatch beats missing the compositor).
    for (int spins = 0;
         m_video_handoff_active.load(std::memory_order_acquire) > 0 && spins < 40; ++spins)
    {
      stat_handoff_waited++;
      std::this_thread::sleep_for(std::chrono::microseconds(50));
    }
    // On Android, Vulkan releases a frame's images and publishes its poses later, on the
    // submit worker (VulkanOpenXR::FinalizePendingXRFrame), outside the handoff bracket above.
    // It does both under the graphics queue lock; holding that lock from the last snapshot
    // through xrEndFrame keeps the submitted pose matched to the front image. Other backends
    // return an empty lock. PC keeps its unlocked path: its images are released per eye on
    // the video thread inside the handoff bracket.
    std::unique_lock<std::mutex> queue_lock;
#if defined(ANDROID)
    if (m_swapchain)
      queue_lock = m_swapchain->AcquireGraphicsQueueLock();
#endif
    // A publish may have completed during that wait; consume it so the pose we submit
    // matches the image the video thread just made front.
    {
      std::unique_lock<std::mutex> lock(m_publish_mutex);
      if (m_publish_serial != consumed_serial)
      {
        last_frame = m_published_frame;
        consumed_serial = m_publish_serial;
        have_frame = true;
        fresh = true;
      }
    }
    const u64 t3 = Common::Timer::NowUs();

    // Build the layer stack from the newest content we have. Passthrough layer
    // prepending, blend mode, and the graphics queue lock live in EndFrameDetached.
    XrCompositionLayerProjection projection_layer{XR_TYPE_COMPOSITION_LAYER_PROJECTION};
    std::vector<XrCompositionLayerBaseHeader*> layers;
    const bool submit_content = should_render && have_frame;
    if (submit_content)
    {
      if (last_frame.is_quad)
      {
        for (uint32_t i = 0; i < last_frame.quad_count; ++i)
        {
          layers.push_back(reinterpret_cast<XrCompositionLayerBaseHeader*>(&last_frame.quads[i]));
        }
      }
      else
      {
        projection_layer.layerFlags = last_frame.layer_flags;
        projection_layer.space = m_reference_space;
        projection_layer.viewCount = 2;
        projection_layer.views = last_frame.views.data();
        layers.push_back(reinterpret_cast<XrCompositionLayerBaseHeader*>(&projection_layer));
      }
    }

    EndFrameDetached(m_frame_state.predictedDisplayTime, GetActiveBlendMode(), submit_content,
                     layers, !queue_lock.owns_lock(), last_frame.generation);
    if (queue_lock.owns_lock())
      queue_lock.unlock();
    const u64 t4 = Common::Timer::NowUs();
    endframe_ema_us = endframe_ema_us * 0.8 + static_cast<double>(t4 - t3) * 0.2;
    last_cycle_us = t4 - cycle_start_us;

    stat_cycles++;
    if (fresh)
      stat_fresh++;
    else if (submit_content)
      stat_repeat++;
    else
      stat_empty++;
    stat_wait_ms += (t1 - t0) / 1000.0;
    stat_content_wait_ms += (t3 - t2) / 1000.0;
    stat_end_ms += (t4 - t3) / 1000.0;
    {
      const double speed = Core::System::GetInstance().GetPerfMetrics().GetSpeed();
      stat_speed_sum += speed;
      stat_speed_min = stat_cycles == 1 ? speed : std::min(stat_speed_min, speed);
    }

    const u64 now_us = Common::Timer::NowUs();
    if (now_us - stats_start_us >= 5'000'000 && stat_cycles > 0)
    {
      INFO_LOG_FMT(OPENXR,
                   "XRPacing: {:.1f} cycles/s (fresh={} repeat={} empty={}) | per cycle: "
                   "xrWaitFrame={:.2f}ms content_wait={:.2f}ms xrEndFrame={:.2f}ms | "
                   "handoff_waits={} (x50us) | replays requested={} late={} | "
                   "display period {:.2f}ms | game speed {:.0f}% (min {:.0f}%)",
                   stat_cycles / ((now_us - stats_start_us) / 1'000'000.0), stat_fresh, stat_repeat,
                   stat_empty, stat_wait_ms / stat_cycles, stat_content_wait_ms / stat_cycles,
                   stat_end_ms / stat_cycles, stat_handoff_waited, stat_replays_requested,
                   stat_replays_late, period_ns / 1'000'000.0,
                   100.0 * stat_speed_sum / stat_cycles, 100.0 * stat_speed_min);
      LogGameStall(stat_fresh == 0);
      stats_start_us = now_us;
      stat_cycles = stat_fresh = stat_repeat = stat_empty = 0;
      stat_handoff_waited = 0;
      stat_replays_requested = stat_replays_late = 0;
      stat_wait_ms = stat_end_ms = stat_content_wait_ms = 0.0;
      stat_speed_sum = stat_speed_min = 0.0;
    }
  }

  m_frame_thread_running.store(false, std::memory_order_release);
  INFO_LOG_FMT(OPENXR, "OpenXR: XR pacing thread exiting.");
}

void OpenXRManager::LogGameStall(bool no_fresh_frame)
{
  // A game that waits for the GPU forever (a frame-end breakpoint or a draw-done that never
  // comes) leaves the headset repeating its last frame. Log the GPU FIFO state then: the first
  // 5 s window without a new frame, and every 30 s while the stall lasts.
  auto& system = Core::System::GetInstance();
  if (!no_fresh_frame || Core::GetState(system) != Core::State::Running)
  {
    m_stall_windows = 0;
    return;
  }
  if (m_stall_windows++ % 6 != 0)
    return;
  WARN_LOG_FMT(OPENXR, "XRPacing: no new frame from the game for {} s. GPU FIFO state:\n{}",
               m_stall_windows * 5,
               VideoCommon::DescribeGPUFifoState(VideoCommon::GetGPUFifoState(system)));
}

void OpenXRManager::CaptureStartupDisplayRefreshRateFromExtension()
{
  if (GetStartupDisplayRefreshRateHz() > 0.0f || m_session == XR_NULL_HANDLE ||
      m_xrGetDisplayRefreshRateFB == nullptr)
  {
    return;
  }

  float refresh_rate_hz = 0.0f;
  const XrResult result = m_xrGetDisplayRefreshRateFB(m_session, &refresh_rate_hz);
  if (XR_FAILED(result))
  {
    WARN_LOG_FMT(OPENXR, "OpenXR: xrGetDisplayRefreshRateFB failed ({}).",
                 static_cast<int>(result));
    return;
  }

  SetStartupDisplayRefreshRate(refresh_rate_hz, "XR_FB_display_refresh_rate");
}

void OpenXRManager::SetStartupDisplayRefreshRate(float refresh_rate_hz, std::string_view source)
{
  if (GetStartupDisplayRefreshRateHz() > 0.0f || refresh_rate_hz <= 0.0f)
    return;

  m_startup_display_refresh_rate_hz.store(refresh_rate_hz, std::memory_order_release);
  INFO_LOG_FMT(OPENXR, "OpenXR: Startup display refresh rate is {:.2f} Hz from {}.",
               refresh_rate_hz, source);
  Config::OnConfigChanged();
}

bool OpenXRManager::InitializeInputActions()
{
  if (m_input_action_set != XR_NULL_HANDLE)
    return true;

  if (m_instance == XR_NULL_HANDLE || m_session == XR_NULL_HANDLE)
    return false;

  auto to_path = [this](const char* path) -> XrPath {
    XrPath xr_path = XR_NULL_PATH;
    if (XR_FAILED(xrStringToPath(m_instance, path, &xr_path)))
      return XR_NULL_PATH;
    return xr_path;
  };

  m_input_hand_paths[0] = to_path("/user/hand/left");
  m_input_hand_paths[1] = to_path("/user/hand/right");
  m_index_controller_profile = to_path(INDEX_CONTROLLER_PROFILE);
  if (m_input_hand_paths[0] == XR_NULL_PATH || m_input_hand_paths[1] == XR_NULL_PATH)
  {
    ERROR_LOG_FMT(OPENXR, "OpenXR: Failed to create hand subaction paths.");
    return false;
  }

  XrActionSetCreateInfo action_set_info{XR_TYPE_ACTION_SET_CREATE_INFO};
  CopyOpenXRName(action_set_info.actionSetName, XR_MAX_ACTION_SET_NAME_SIZE, "dolphin_input");
  CopyOpenXRName(action_set_info.localizedActionSetName, XR_MAX_LOCALIZED_ACTION_SET_NAME_SIZE,
                 "Dolphin Input");
  action_set_info.priority = 0;

  XrResult result = xrCreateActionSet(m_instance, &action_set_info, &m_input_action_set);
  if (XR_FAILED(result))
  {
    ERROR_LOG_FMT(OPENXR, "OpenXR: xrCreateActionSet failed ({}).", static_cast<int>(result));
    return false;
  }

  const auto create_action = [this](XrAction* action, const char* name, const char* localized_name,
                                    XrActionType type) -> bool {
    XrActionCreateInfo action_info{XR_TYPE_ACTION_CREATE_INFO};
    CopyOpenXRName(action_info.actionName, XR_MAX_ACTION_NAME_SIZE, name);
    CopyOpenXRName(action_info.localizedActionName, XR_MAX_LOCALIZED_ACTION_NAME_SIZE,
                   localized_name);
    action_info.actionType = type;
    action_info.countSubactionPaths = static_cast<uint32_t>(m_input_hand_paths.size());
    action_info.subactionPaths = m_input_hand_paths.data();

    const XrResult create_result = xrCreateAction(m_input_action_set, &action_info, action);
    if (XR_FAILED(create_result))
    {
      ERROR_LOG_FMT(OPENXR, "OpenXR: xrCreateAction('{}') failed ({}).", name,
                    static_cast<int>(create_result));
      return false;
    }
    return true;
  };

  if (!create_action(&m_action_primary_click, "primary_click", "Primary Button",
                     XR_ACTION_TYPE_BOOLEAN_INPUT) ||
      !create_action(&m_action_secondary_click, "secondary_click", "Secondary Button",
                     XR_ACTION_TYPE_BOOLEAN_INPUT) ||
      !create_action(&m_action_button_3_click, "button_3_click", "Button 3",
                     XR_ACTION_TYPE_BOOLEAN_INPUT) ||
      !create_action(&m_action_button_4_click, "button_4_click", "Button 4",
                     XR_ACTION_TYPE_BOOLEAN_INPUT) ||
      !create_action(&m_action_menu_click, "menu_click", "Menu Button",
                     XR_ACTION_TYPE_BOOLEAN_INPUT) ||
      !create_action(&m_action_shoulder_click, "shoulder_click", "Shoulder Button",
                     XR_ACTION_TYPE_BOOLEAN_INPUT) ||
      !create_action(&m_action_thumbstick_click, "thumbstick_click", "Thumbstick Click",
                     XR_ACTION_TYPE_BOOLEAN_INPUT) ||
      !create_action(&m_action_trigger_click, "trigger_click", "Trigger Click",
                     XR_ACTION_TYPE_BOOLEAN_INPUT) ||
      !create_action(&m_action_squeeze_click, "squeeze_click", "Squeeze Click",
                     XR_ACTION_TYPE_BOOLEAN_INPUT) ||
      !create_action(&m_action_trigger_value, "trigger_value", "Trigger Value",
                     XR_ACTION_TYPE_FLOAT_INPUT) ||
      !create_action(&m_action_squeeze_value, "squeeze_value", "Squeeze Value",
                     XR_ACTION_TYPE_FLOAT_INPUT) ||
      !create_action(&m_action_squeeze_force, "squeeze_force", "Squeeze Force",
                     XR_ACTION_TYPE_FLOAT_INPUT) ||
      !create_action(&m_action_thumbstick_x, "thumbstick_x", "Thumbstick X",
                     XR_ACTION_TYPE_FLOAT_INPUT) ||
      !create_action(&m_action_thumbstick_y, "thumbstick_y", "Thumbstick Y",
                     XR_ACTION_TYPE_FLOAT_INPUT) ||
      !create_action(&m_action_trackpad_x, "trackpad_x", "Trackpad X",
                     XR_ACTION_TYPE_FLOAT_INPUT) ||
      !create_action(&m_action_trackpad_y, "trackpad_y", "Trackpad Y",
                     XR_ACTION_TYPE_FLOAT_INPUT) ||
      !create_action(&m_action_trackpad_force, "trackpad_force", "Trackpad Force",
                     XR_ACTION_TYPE_FLOAT_INPUT) ||
      !create_action(&m_action_aim_pose, "aim_pose", "Aim Pose", XR_ACTION_TYPE_POSE_INPUT) ||
      !create_action(&m_action_grip_pose, "grip_pose", "Grip Pose", XR_ACTION_TYPE_POSE_INPUT) ||
      !create_action(&m_action_haptic, "haptic", "Haptic Output", XR_ACTION_TYPE_VIBRATION_OUTPUT))
  {
    DestroyInputActions();
    return false;
  }

  struct BindingDef
  {
    XrAction action = XR_NULL_HANDLE;
    const char* path = nullptr;
  };

  const auto suggest_bindings = [this, &to_path](const char* profile,
                                                 std::initializer_list<BindingDef> defs) {
    const XrPath profile_path = to_path(profile);
    if (profile_path == XR_NULL_PATH)
      return;

    std::vector<XrActionSuggestedBinding> bindings;
    bindings.reserve(defs.size());
    for (const auto& def : defs)
    {
      if (def.action == XR_NULL_HANDLE || def.path == nullptr)
        continue;
      const XrPath binding_path = to_path(def.path);
      if (binding_path == XR_NULL_PATH)
        continue;
      bindings.push_back({def.action, binding_path});
    }

    if (bindings.empty())
      return;

    XrInteractionProfileSuggestedBinding suggested{
        XR_TYPE_INTERACTION_PROFILE_SUGGESTED_BINDING};
    suggested.interactionProfile = profile_path;
    suggested.countSuggestedBindings = static_cast<uint32_t>(bindings.size());
    suggested.suggestedBindings = bindings.data();
    const XrResult suggest_result = xrSuggestInteractionProfileBindings(m_instance, &suggested);
    if (XR_FAILED(suggest_result))
    {
      WARN_LOG_FMT(OPENXR,
                   "OpenXR: xrSuggestInteractionProfileBindings('{}') failed ({}). "
                   "This profile may not be supported by the active runtime.",
                   profile, static_cast<int>(suggest_result));
    }
    else
    {
      INFO_LOG_FMT(OPENXR, "OpenXR: Suggested {} bindings for profile '{}'.",
                   bindings.size(), profile);
    }
  };

  suggest_bindings("/interaction_profiles/khr/simple_controller",
                   {
                       {m_action_primary_click, "/user/hand/left/input/select/click"},
                       {m_action_primary_click, "/user/hand/right/input/select/click"},
                       {m_action_menu_click, "/user/hand/left/input/menu/click"},
                       {m_action_menu_click, "/user/hand/right/input/menu/click"},
                       {m_action_aim_pose, "/user/hand/left/input/aim/pose"},
                       {m_action_aim_pose, "/user/hand/right/input/aim/pose"},
                       {m_action_grip_pose, "/user/hand/left/input/grip/pose"},
                       {m_action_grip_pose, "/user/hand/right/input/grip/pose"},
                       {m_action_haptic, "/user/hand/left/output/haptic"},
                       {m_action_haptic, "/user/hand/right/output/haptic"},
                   });

  // Oculus Touch: NO trigger/click or squeeze/click in spec (only trigger/value + squeeze/value).
  suggest_bindings("/interaction_profiles/oculus/touch_controller",
                   {
                       {m_action_primary_click, "/user/hand/left/input/x/click"},
                       {m_action_secondary_click, "/user/hand/left/input/y/click"},
                       {m_action_menu_click, "/user/hand/left/input/menu/click"},
                       {m_action_thumbstick_click, "/user/hand/left/input/thumbstick/click"},
                       {m_action_thumbstick_x, "/user/hand/left/input/thumbstick/x"},
                       {m_action_thumbstick_y, "/user/hand/left/input/thumbstick/y"},
                       {m_action_trigger_value, "/user/hand/left/input/trigger/value"},
                       {m_action_squeeze_value, "/user/hand/left/input/squeeze/value"},
                       {m_action_aim_pose, "/user/hand/left/input/aim/pose"},
                       {m_action_grip_pose, "/user/hand/left/input/grip/pose"},
                       {m_action_primary_click, "/user/hand/right/input/a/click"},
                       {m_action_secondary_click, "/user/hand/right/input/b/click"},
                       {m_action_menu_click, "/user/hand/right/input/system/click"},
                       {m_action_thumbstick_click, "/user/hand/right/input/thumbstick/click"},
                       {m_action_thumbstick_x, "/user/hand/right/input/thumbstick/x"},
                       {m_action_thumbstick_y, "/user/hand/right/input/thumbstick/y"},
                       {m_action_trigger_value, "/user/hand/right/input/trigger/value"},
                       {m_action_squeeze_value, "/user/hand/right/input/squeeze/value"},
                       {m_action_aim_pose, "/user/hand/right/input/aim/pose"},
                       {m_action_grip_pose, "/user/hand/right/input/grip/pose"},
                       {m_action_haptic, "/user/hand/left/output/haptic"},
                       {m_action_haptic, "/user/hand/right/output/haptic"},
                   });

  // Meta Touch Plus (promoted from touch_controller_plus in 1.1): NO trigger/click or squeeze/click.
  // Requires XR_META_touch_controller_plus extension (or 1.1 runtime).
  if (IsExtensionEnabled(XR_META_TOUCH_CONTROLLER_PLUS_EXTENSION_NAME))
  {
  suggest_bindings("/interaction_profiles/meta/touch_plus_controller",
                   {
                       {m_action_primary_click, "/user/hand/left/input/x/click"},
                       {m_action_secondary_click, "/user/hand/left/input/y/click"},
                       {m_action_menu_click, "/user/hand/left/input/menu/click"},
                       {m_action_thumbstick_click, "/user/hand/left/input/thumbstick/click"},
                       {m_action_thumbstick_x, "/user/hand/left/input/thumbstick/x"},
                       {m_action_thumbstick_y, "/user/hand/left/input/thumbstick/y"},
                       {m_action_trigger_value, "/user/hand/left/input/trigger/value"},
                       {m_action_squeeze_value, "/user/hand/left/input/squeeze/value"},
                       {m_action_aim_pose, "/user/hand/left/input/aim/pose"},
                       {m_action_grip_pose, "/user/hand/left/input/grip/pose"},
                       {m_action_primary_click, "/user/hand/right/input/a/click"},
                       {m_action_secondary_click, "/user/hand/right/input/b/click"},
                       {m_action_menu_click, "/user/hand/right/input/system/click"},
                       {m_action_thumbstick_click, "/user/hand/right/input/thumbstick/click"},
                       {m_action_thumbstick_x, "/user/hand/right/input/thumbstick/x"},
                       {m_action_thumbstick_y, "/user/hand/right/input/thumbstick/y"},
                       {m_action_trigger_value, "/user/hand/right/input/trigger/value"},
                       {m_action_squeeze_value, "/user/hand/right/input/squeeze/value"},
                       {m_action_aim_pose, "/user/hand/right/input/aim/pose"},
                       {m_action_grip_pose, "/user/hand/right/input/grip/pose"},
                       {m_action_haptic, "/user/hand/left/output/haptic"},
                       {m_action_haptic, "/user/hand/right/output/haptic"},
                   });

  // Meta Touch Controller Plus (Quest 3): NO trigger/click or squeeze/click.
  // Same extension gates both touch_plus_controller and touch_controller_plus.
  suggest_bindings("/interaction_profiles/meta/touch_controller_plus",
                   {
                       {m_action_primary_click, "/user/hand/left/input/x/click"},
                       {m_action_secondary_click, "/user/hand/left/input/y/click"},
                       {m_action_menu_click, "/user/hand/left/input/menu/click"},
                       {m_action_thumbstick_click, "/user/hand/left/input/thumbstick/click"},
                       {m_action_thumbstick_x, "/user/hand/left/input/thumbstick/x"},
                       {m_action_thumbstick_y, "/user/hand/left/input/thumbstick/y"},
                       {m_action_trigger_value, "/user/hand/left/input/trigger/value"},
                       {m_action_squeeze_value, "/user/hand/left/input/squeeze/value"},
                       {m_action_aim_pose, "/user/hand/left/input/aim/pose"},
                       {m_action_grip_pose, "/user/hand/left/input/grip/pose"},
                       {m_action_primary_click, "/user/hand/right/input/a/click"},
                       {m_action_secondary_click, "/user/hand/right/input/b/click"},
                       {m_action_menu_click, "/user/hand/right/input/system/click"},
                       {m_action_thumbstick_click, "/user/hand/right/input/thumbstick/click"},
                       {m_action_thumbstick_x, "/user/hand/right/input/thumbstick/x"},
                       {m_action_thumbstick_y, "/user/hand/right/input/thumbstick/y"},
                       {m_action_trigger_value, "/user/hand/right/input/trigger/value"},
                       {m_action_squeeze_value, "/user/hand/right/input/squeeze/value"},
                       {m_action_aim_pose, "/user/hand/right/input/aim/pose"},
                       {m_action_grip_pose, "/user/hand/right/input/grip/pose"},
                       {m_action_haptic, "/user/hand/left/output/haptic"},
                       {m_action_haptic, "/user/hand/right/output/haptic"},
                   });
  }  // XR_META_touch_controller_plus

  // Meta Quest 2 controller (1.1 core profile): NO trigger/click or squeeze/click.
  // Available on 1.1 runtimes without extension; will gracefully fail on 1.0.
  suggest_bindings("/interaction_profiles/meta/touch_controller_quest_2",
                   {
                       {m_action_primary_click, "/user/hand/left/input/x/click"},
                       {m_action_secondary_click, "/user/hand/left/input/y/click"},
                       {m_action_menu_click, "/user/hand/left/input/menu/click"},
                       {m_action_thumbstick_click, "/user/hand/left/input/thumbstick/click"},
                       {m_action_thumbstick_x, "/user/hand/left/input/thumbstick/x"},
                       {m_action_thumbstick_y, "/user/hand/left/input/thumbstick/y"},
                       {m_action_trigger_value, "/user/hand/left/input/trigger/value"},
                       {m_action_squeeze_value, "/user/hand/left/input/squeeze/value"},
                       {m_action_aim_pose, "/user/hand/left/input/aim/pose"},
                       {m_action_grip_pose, "/user/hand/left/input/grip/pose"},
                       {m_action_primary_click, "/user/hand/right/input/a/click"},
                       {m_action_secondary_click, "/user/hand/right/input/b/click"},
                       {m_action_menu_click, "/user/hand/right/input/system/click"},
                       {m_action_thumbstick_click, "/user/hand/right/input/thumbstick/click"},
                       {m_action_thumbstick_x, "/user/hand/right/input/thumbstick/x"},
                       {m_action_thumbstick_y, "/user/hand/right/input/thumbstick/y"},
                       {m_action_trigger_value, "/user/hand/right/input/trigger/value"},
                       {m_action_squeeze_value, "/user/hand/right/input/squeeze/value"},
                       {m_action_aim_pose, "/user/hand/right/input/aim/pose"},
                       {m_action_grip_pose, "/user/hand/right/input/grip/pose"},
                       {m_action_haptic, "/user/hand/left/output/haptic"},
                       {m_action_haptic, "/user/hand/right/output/haptic"},
                   });

  // Valve Index: has trigger/click but NOT squeeze/click (has squeeze/value + squeeze/force), nor
  // trackpad/click (has trackpad/force).
  suggest_bindings(INDEX_CONTROLLER_PROFILE,
                   {
                       {m_action_primary_click, "/user/hand/left/input/a/click"},
                       {m_action_secondary_click, "/user/hand/left/input/b/click"},
                       {m_action_thumbstick_click, "/user/hand/left/input/thumbstick/click"},
                       {m_action_trigger_click, "/user/hand/left/input/trigger/click"},
                       {m_action_thumbstick_x, "/user/hand/left/input/thumbstick/x"},
                       {m_action_thumbstick_y, "/user/hand/left/input/thumbstick/y"},
                       {m_action_trigger_value, "/user/hand/left/input/trigger/value"},
                       {m_action_squeeze_value, "/user/hand/left/input/squeeze/value"},
                       {m_action_squeeze_force, "/user/hand/left/input/squeeze/force"},
                       {m_action_trackpad_x, "/user/hand/left/input/trackpad/x"},
                       {m_action_trackpad_y, "/user/hand/left/input/trackpad/y"},
                       {m_action_trackpad_force, "/user/hand/left/input/trackpad/force"},
                       {m_action_aim_pose, "/user/hand/left/input/aim/pose"},
                       {m_action_grip_pose, "/user/hand/left/input/grip/pose"},
                       {m_action_primary_click, "/user/hand/right/input/a/click"},
                       {m_action_secondary_click, "/user/hand/right/input/b/click"},
                       {m_action_thumbstick_click, "/user/hand/right/input/thumbstick/click"},
                       {m_action_trigger_click, "/user/hand/right/input/trigger/click"},
                       {m_action_thumbstick_x, "/user/hand/right/input/thumbstick/x"},
                       {m_action_thumbstick_y, "/user/hand/right/input/thumbstick/y"},
                       {m_action_trigger_value, "/user/hand/right/input/trigger/value"},
                       {m_action_squeeze_value, "/user/hand/right/input/squeeze/value"},
                       {m_action_squeeze_force, "/user/hand/right/input/squeeze/force"},
                       {m_action_trackpad_x, "/user/hand/right/input/trackpad/x"},
                       {m_action_trackpad_y, "/user/hand/right/input/trackpad/y"},
                       {m_action_trackpad_force, "/user/hand/right/input/trackpad/force"},
                       {m_action_aim_pose, "/user/hand/right/input/aim/pose"},
                       {m_action_grip_pose, "/user/hand/right/input/grip/pose"},
                       {m_action_haptic, "/user/hand/left/output/haptic"},
                       {m_action_haptic, "/user/hand/right/output/haptic"},
                   });

  if (IsExtensionEnabled("XR_VALVE_frame_controller_interaction"))
  {
    suggest_bindings("/interaction_profiles/valve/frame_controller_valve",
                     {
                         {m_action_primary_click, "/user/hand/left/input/dpad_right/click"},
                         {m_action_secondary_click, "/user/hand/left/input/dpad_up/click"},
                         {m_action_button_3_click, "/user/hand/left/input/dpad_down/click"},
                         {m_action_button_4_click, "/user/hand/left/input/dpad_left/click"},
                         {m_action_menu_click, "/user/hand/left/input/view/click"},
                         {m_action_shoulder_click, "/user/hand/left/input/shoulder/click"},
                         {m_action_thumbstick_click, "/user/hand/left/input/thumbstick/click"},
                         {m_action_thumbstick_x, "/user/hand/left/input/thumbstick/x"},
                         {m_action_thumbstick_y, "/user/hand/left/input/thumbstick/y"},
                         {m_action_trigger_click, "/user/hand/left/input/trigger/click"},
                         {m_action_trigger_value, "/user/hand/left/input/trigger/value"},
                         {m_action_squeeze_click, "/user/hand/left/input/squeeze/click"},
                         {m_action_squeeze_value, "/user/hand/left/input/squeeze/value"},
                         {m_action_aim_pose, "/user/hand/left/input/aim/pose"},
                         {m_action_grip_pose, "/user/hand/left/input/grip/pose"},
                         {m_action_primary_click, "/user/hand/right/input/a/click"},
                         {m_action_secondary_click, "/user/hand/right/input/b/click"},
                         {m_action_button_3_click, "/user/hand/right/input/y/click"},
                         {m_action_button_4_click, "/user/hand/right/input/x/click"},
                         {m_action_menu_click, "/user/hand/right/input/menu/click"},
                         {m_action_shoulder_click, "/user/hand/right/input/shoulder/click"},
                         {m_action_thumbstick_click, "/user/hand/right/input/thumbstick/click"},
                         {m_action_thumbstick_x, "/user/hand/right/input/thumbstick/x"},
                         {m_action_thumbstick_y, "/user/hand/right/input/thumbstick/y"},
                         {m_action_trigger_click, "/user/hand/right/input/trigger/click"},
                         {m_action_trigger_value, "/user/hand/right/input/trigger/value"},
                         {m_action_squeeze_click, "/user/hand/right/input/squeeze/click"},
                         {m_action_squeeze_value, "/user/hand/right/input/squeeze/value"},
                         {m_action_aim_pose, "/user/hand/right/input/aim/pose"},
                         {m_action_grip_pose, "/user/hand/right/input/grip/pose"},
                         {m_action_haptic, "/user/hand/left/output/haptic"},
                         {m_action_haptic, "/user/hand/right/output/haptic"},
                     });
  }

  // ByteDance Pico controllers require XR_BD_controller_interaction extension.
  if (IsExtensionEnabled(XR_BD_CONTROLLER_INTERACTION_EXTENSION_NAME))
  {
  suggest_bindings("/interaction_profiles/bytedance/pico4_controller",
                   {
                       {m_action_primary_click, "/user/hand/left/input/x/click"},
                       {m_action_secondary_click, "/user/hand/left/input/y/click"},
                       {m_action_menu_click, "/user/hand/left/input/menu/click"},
                       {m_action_thumbstick_click, "/user/hand/left/input/thumbstick/click"},
                       {m_action_trigger_click, "/user/hand/left/input/trigger/click"},
                       {m_action_thumbstick_x, "/user/hand/left/input/thumbstick/x"},
                       {m_action_thumbstick_y, "/user/hand/left/input/thumbstick/y"},
                       {m_action_trigger_value, "/user/hand/left/input/trigger/value"},
                       {m_action_squeeze_click, "/user/hand/left/input/squeeze/click"},
                       {m_action_squeeze_value, "/user/hand/left/input/squeeze/value"},
                       {m_action_aim_pose, "/user/hand/left/input/aim/pose"},
                       {m_action_grip_pose, "/user/hand/left/input/grip/pose"},
                       {m_action_primary_click, "/user/hand/right/input/a/click"},
                       {m_action_secondary_click, "/user/hand/right/input/b/click"},
                       {m_action_menu_click, "/user/hand/right/input/system/click"},
                       {m_action_thumbstick_click, "/user/hand/right/input/thumbstick/click"},
                       {m_action_trigger_click, "/user/hand/right/input/trigger/click"},
                       {m_action_thumbstick_x, "/user/hand/right/input/thumbstick/x"},
                       {m_action_thumbstick_y, "/user/hand/right/input/thumbstick/y"},
                       {m_action_trigger_value, "/user/hand/right/input/trigger/value"},
                       {m_action_squeeze_click, "/user/hand/right/input/squeeze/click"},
                       {m_action_squeeze_value, "/user/hand/right/input/squeeze/value"},
                       {m_action_aim_pose, "/user/hand/right/input/aim/pose"},
                       {m_action_grip_pose, "/user/hand/right/input/grip/pose"},
                       {m_action_haptic, "/user/hand/left/output/haptic"},
                       {m_action_haptic, "/user/hand/right/output/haptic"},
                   });

  suggest_bindings("/interaction_profiles/bytedance/pico_neo3_controller",
                   {
                       {m_action_primary_click, "/user/hand/left/input/x/click"},
                       {m_action_secondary_click, "/user/hand/left/input/y/click"},
                       {m_action_menu_click, "/user/hand/left/input/menu/click"},
                       {m_action_thumbstick_click, "/user/hand/left/input/thumbstick/click"},
                       {m_action_trigger_click, "/user/hand/left/input/trigger/click"},
                       {m_action_thumbstick_x, "/user/hand/left/input/thumbstick/x"},
                       {m_action_thumbstick_y, "/user/hand/left/input/thumbstick/y"},
                       {m_action_trigger_value, "/user/hand/left/input/trigger/value"},
                       {m_action_squeeze_click, "/user/hand/left/input/squeeze/click"},
                       {m_action_squeeze_value, "/user/hand/left/input/squeeze/value"},
                       {m_action_aim_pose, "/user/hand/left/input/aim/pose"},
                       {m_action_grip_pose, "/user/hand/left/input/grip/pose"},
                       {m_action_primary_click, "/user/hand/right/input/a/click"},
                       {m_action_secondary_click, "/user/hand/right/input/b/click"},
                       {m_action_menu_click, "/user/hand/right/input/system/click"},
                       {m_action_thumbstick_click, "/user/hand/right/input/thumbstick/click"},
                       {m_action_trigger_click, "/user/hand/right/input/trigger/click"},
                       {m_action_thumbstick_x, "/user/hand/right/input/thumbstick/x"},
                       {m_action_thumbstick_y, "/user/hand/right/input/thumbstick/y"},
                       {m_action_trigger_value, "/user/hand/right/input/trigger/value"},
                       {m_action_squeeze_click, "/user/hand/right/input/squeeze/click"},
                       {m_action_squeeze_value, "/user/hand/right/input/squeeze/value"},
                       {m_action_aim_pose, "/user/hand/right/input/aim/pose"},
                       {m_action_grip_pose, "/user/hand/right/input/grip/pose"},
                       {m_action_haptic, "/user/hand/left/output/haptic"},
                       {m_action_haptic, "/user/hand/right/output/haptic"},
                   });
  }  // XR_BD_controller_interaction

  suggest_bindings("/interaction_profiles/microsoft/motion_controller",
                   {
                       {m_action_menu_click, "/user/hand/left/input/menu/click"},
                       {m_action_thumbstick_click, "/user/hand/left/input/thumbstick/click"},
                       {m_action_thumbstick_x, "/user/hand/left/input/thumbstick/x"},
                       {m_action_thumbstick_y, "/user/hand/left/input/thumbstick/y"},
                       {m_action_trigger_value, "/user/hand/left/input/trigger/value"},
                       {m_action_squeeze_click, "/user/hand/left/input/squeeze/click"},
                       {m_action_aim_pose, "/user/hand/left/input/aim/pose"},
                       {m_action_grip_pose, "/user/hand/left/input/grip/pose"},
                       {m_action_menu_click, "/user/hand/right/input/menu/click"},
                       {m_action_thumbstick_click, "/user/hand/right/input/thumbstick/click"},
                       {m_action_thumbstick_x, "/user/hand/right/input/thumbstick/x"},
                       {m_action_thumbstick_y, "/user/hand/right/input/thumbstick/y"},
                       {m_action_trigger_value, "/user/hand/right/input/trigger/value"},
                       {m_action_squeeze_click, "/user/hand/right/input/squeeze/click"},
                       {m_action_aim_pose, "/user/hand/right/input/aim/pose"},
                       {m_action_grip_pose, "/user/hand/right/input/grip/pose"},
                       {m_action_haptic, "/user/hand/left/output/haptic"},
                       {m_action_haptic, "/user/hand/right/output/haptic"},
                   });

  suggest_bindings("/interaction_profiles/htc/vive_controller",
                   {
                       {m_action_menu_click, "/user/hand/left/input/menu/click"},
                       {m_action_thumbstick_click, "/user/hand/left/input/trackpad/click"},
                       {m_action_thumbstick_x, "/user/hand/left/input/trackpad/x"},
                       {m_action_thumbstick_y, "/user/hand/left/input/trackpad/y"},
                       {m_action_trigger_value, "/user/hand/left/input/trigger/value"},
                       {m_action_squeeze_click, "/user/hand/left/input/squeeze/click"},
                       {m_action_aim_pose, "/user/hand/left/input/aim/pose"},
                       {m_action_grip_pose, "/user/hand/left/input/grip/pose"},
                       {m_action_menu_click, "/user/hand/right/input/menu/click"},
                       {m_action_thumbstick_click, "/user/hand/right/input/trackpad/click"},
                       {m_action_thumbstick_x, "/user/hand/right/input/trackpad/x"},
                       {m_action_thumbstick_y, "/user/hand/right/input/trackpad/y"},
                       {m_action_trigger_value, "/user/hand/right/input/trigger/value"},
                       {m_action_squeeze_click, "/user/hand/right/input/squeeze/click"},
                       {m_action_aim_pose, "/user/hand/right/input/aim/pose"},
                       {m_action_grip_pose, "/user/hand/right/input/grip/pose"},
                       {m_action_haptic, "/user/hand/left/output/haptic"},
                       {m_action_haptic, "/user/hand/right/output/haptic"},
                   });

  XrSessionActionSetsAttachInfo attach_info{XR_TYPE_SESSION_ACTION_SETS_ATTACH_INFO};
  const XrActionSet action_set = m_input_action_set;
  attach_info.countActionSets = 1;
  attach_info.actionSets = &action_set;
  result = xrAttachSessionActionSets(m_session, &attach_info);
  if (XR_FAILED(result))
  {
    ERROR_LOG_FMT(OPENXR, "OpenXR: xrAttachSessionActionSets failed ({}).", static_cast<int>(result));
    DestroyInputActions();
    return false;
  }
  INFO_LOG_FMT(OPENXR, "OpenXR: xrAttachSessionActionSets succeeded.");

  auto create_action_space = [this](XrAction action, XrPath subaction_path, XrSpace* out_space,
                                    const char* label) {
    if (action == XR_NULL_HANDLE || subaction_path == XR_NULL_PATH)
      return;

    XrActionSpaceCreateInfo space_info{XR_TYPE_ACTION_SPACE_CREATE_INFO};
    space_info.action = action;
    space_info.subactionPath = subaction_path;
    space_info.poseInActionSpace = {{0.f, 0.f, 0.f, 1.f}, {0.f, 0.f, 0.f}};
    const XrResult space_result = xrCreateActionSpace(m_session, &space_info, out_space);
    if (XR_FAILED(space_result))
    {
      WARN_LOG_FMT(OPENXR, "OpenXR: xrCreateActionSpace('{}') failed ({}).", label,
                   static_cast<int>(space_result));
    }
  };

  for (size_t hand = 0; hand < m_input_hand_paths.size(); ++hand)
  {
    create_action_space(m_action_aim_pose, m_input_hand_paths[hand], &m_aim_spaces[hand], "aim");
    create_action_space(m_action_grip_pose, m_input_hand_paths[hand], &m_grip_spaces[hand],
                        "grip");
  }

  INFO_LOG_FMT(OPENXR,
               "OpenXR: Input action system initialized — "
               "action set 'dolphin_input' with 20 actions, spaces created for both hands.");
  return true;
}

void OpenXRManager::DestroyInputActions()
{
  for (auto& space : m_aim_spaces)
  {
    if (space != XR_NULL_HANDLE)
      xrDestroySpace(space);
    space = XR_NULL_HANDLE;
  }
  for (auto& space : m_grip_spaces)
  {
    if (space != XR_NULL_HANDLE)
      xrDestroySpace(space);
    space = XR_NULL_HANDLE;
  }

  if (m_input_action_set != XR_NULL_HANDLE)
  {
    xrDestroyActionSet(m_input_action_set);
    m_input_action_set = XR_NULL_HANDLE;
  }

  m_input_hand_paths = {XR_NULL_PATH, XR_NULL_PATH};
  m_action_primary_click = XR_NULL_HANDLE;
  m_action_secondary_click = XR_NULL_HANDLE;
  m_action_button_3_click = XR_NULL_HANDLE;
  m_action_button_4_click = XR_NULL_HANDLE;
  m_action_menu_click = XR_NULL_HANDLE;
  m_action_shoulder_click = XR_NULL_HANDLE;
  m_action_thumbstick_click = XR_NULL_HANDLE;
  m_action_trigger_click = XR_NULL_HANDLE;
  m_action_squeeze_click = XR_NULL_HANDLE;
  m_action_trigger_value = XR_NULL_HANDLE;
  m_action_squeeze_value = XR_NULL_HANDLE;
  m_action_squeeze_force = XR_NULL_HANDLE;
  m_action_thumbstick_x = XR_NULL_HANDLE;
  m_action_thumbstick_y = XR_NULL_HANDLE;
  m_action_trackpad_x = XR_NULL_HANDLE;
  m_action_trackpad_y = XR_NULL_HANDLE;
  m_action_trackpad_force = XR_NULL_HANDLE;
  m_action_aim_pose = XR_NULL_HANDLE;
  m_action_grip_pose = XR_NULL_HANDLE;
  m_action_haptic = XR_NULL_HANDLE;
  m_haptics_active = {false, false};
}

void OpenXRManager::ResetInputActionsState()
{
  m_haptics_active = {false, false};
  m_haptic_pulse_until_us = {};
  ResetMenuGate();
  Common::VR::OpenXRInputState::Reset();
}

void OpenXRManager::ResetInputActionsStateUnlessPolling()
{
  if (!IsInputThreadActive())
    ResetInputActionsState();
}

void OpenXRManager::ResetMenuGate()
{
  if (m_menu_gate.input.open)
    HideMenuLayer();
  // Keep the open serial counting up across resets so a stale SetMenuLayer can never match.
  const uint32_t open_serial = m_menu_gate.input.open_serial;
  m_menu_gate = {};
  m_menu_gate.input.open_serial = open_serial;
}

void OpenXRManager::UpdateMenuGate(
    const std::array<Common::VR::OpenXRControllerState, 2>& controllers)
{
  MenuGateState& gate = m_menu_gate;
  Common::VR::OpenXRMenuInput& menu = gate.input;

  // Time since the previous update: the input thread calls this far more often than once per
  // frame, so the display period would scroll several times too fast.
  const u64 update_now_us = Common::Timer::NowUs();
  const double period_s =
      gate.last_update_us == 0 ?
          0.0 :
          std::clamp(static_cast<double>(update_now_us - gate.last_update_us) / 1e6, 0.0, 0.1);
  gate.last_update_us = update_now_us;

  bool toggle = false;
  switch (Config::Get(Config::GFX_VR_MENU_TOGGLE_BUTTON))
  {
  case VRMenuToggleButton::LeftThumbstick:
    toggle = controllers[0].thumbstick_button;
    break;
  case VRMenuToggleButton::RightThumbstick:
    toggle = controllers[1].thumbstick_button;
    break;
  case VRMenuToggleButton::LeftMenu:
    toggle = controllers[0].menu_button;
    break;
  case VRMenuToggleButton::Disabled:
  default:
    break;
  }
  // The left menu button also closes the menu (the right one is reserved by most runtimes).
  const bool close = controllers[0].menu_button;
  const bool toggle_pressed = toggle && !gate.previous_toggle;
  const bool close_pressed = close && !gate.previous_close;
  gate.previous_toggle = toggle;
  gate.previous_close = close;

  const MenuRequest request = m_menu_request.exchange(MenuRequest::None);
  const bool capture = menu.open && m_menu_binding_capture.load(std::memory_order_acquire);
  menu.binding_capture = capture;
  bool open = menu.open;
  const bool kept_open = m_menu_kept_open.load(std::memory_order_acquire);
  const bool triggers_only = m_menu_triggers_only.load(std::memory_order_relaxed);
  if (kept_open)
  {
    open = true;
  }
  else if (!open)
  {
    // The panel is drawn at present time: refuse to open over a paused or stalled game, it
    // would never appear.
    constexpr u64 present_timeout_us = 500'000;
    const u64 last_present_us = m_menu_last_present_us.load(std::memory_order_acquire);
    const bool presents_alive =
        last_present_us != 0 && Common::Timer::NowUs() - last_present_us < present_timeout_us;
    if ((toggle_pressed || request == MenuRequest::Open) && presents_alive)
      open = true;
  }
  else if ((!capture && (toggle_pressed || close_pressed)) || request == MenuRequest::Close)
  {
    open = false;
  }

  const auto select_pressed = [&](size_t hand) {
    const Common::VR::OpenXRControllerState& controller = controllers[hand];
    // Hysteresis keeps a half-pulled trigger from chattering.
    const float threshold = gate.select_held[hand] ? 0.45f : 0.6f;
    return controller.connected &&
           (controller.trigger_value > threshold || (controller.primary_button && !triggers_only));
  };

  if (open != menu.open)
  {
    menu.open = open;
    if (open)
    {
      ++menu.open_serial;
      for (size_t hand = 0; hand < controllers.size(); ++hand)
      {
        gate.select_held[hand] = false;
        gate.select_armed[hand] = !select_pressed(hand);
      }
      std::lock_guard lock(m_menu_layer_mutex);
      m_menu_layer_serial = menu.open_serial;
      m_menu_layer_visible = false;
      INFO_LOG_FMT(OPENXR, "VRMenu: opened (serial {})", menu.open_serial);
    }
    else
    {
      // Hide right away rather than waiting for the video thread, which may be stalled.
      HideMenuLayer();
      for (size_t hand = 0; hand < controllers.size(); ++hand)
      {
        if (gate.select_held[hand])
          ++menu.select_releases[hand];
        gate.select_held[hand] = false;
      }
      INFO_LOG_FMT(OPENXR, "VRMenu: closed");
    }
    // Whatever opened or closed the menu is still held; keep it from the game until released.
    gate.release_pending = true;
  }

  if (menu.open)
  {
    for (size_t hand = 0; hand < controllers.size(); ++hand)
    {
      const bool pressed = select_pressed(hand);
      if (capture)
      {
        // The buttons being bound are not menu input. Re-arm only once released.
        if (gate.select_held[hand])
          ++menu.select_releases[hand];
        gate.select_held[hand] = false;
        gate.select_armed[hand] = false;
        continue;
      }
      if (!gate.select_armed[hand])
      {
        gate.select_armed[hand] = !pressed;
      }
      else if (pressed != gate.select_held[hand])
      {
        gate.select_held[hand] = pressed;
        if (pressed)
          ++menu.select_presses[hand];
        else
          ++menu.select_releases[hand];
      }

      // Scroll: thumbstick Y past a dead zone, up to 8 wheel steps per second.
      const float y = controllers[hand].thumbstick_y;
      const float magnitude = std::max(0.0f, (std::abs(y) - 0.25f) / 0.75f);
      if (magnitude > 0.0f)
      {
        menu.wheel_steps[hand] +=
            std::copysign(magnitude, y) * 8.0f * static_cast<float>(period_s);
      }
    }
  }
  else if (gate.release_pending)
  {
    bool any_held = false;
    for (const Common::VR::OpenXRControllerState& controller : controllers)
    {
      any_held |= controller.AnyButtonPressed() || controller.trigger_value > 0.2f ||
                  controller.squeeze_value > 0.2f || controller.trackpad_force > 0.2f;
    }
    gate.release_pending = any_held;
  }

  menu.input_withheld = menu.open || gate.release_pending;
}

void OpenXRManager::SetMenuLayer(const MenuLayerDesc& layer, uint32_t open_serial)
{
  std::lock_guard lock(m_menu_layer_mutex);
  if (open_serial == 0 || open_serial != m_menu_layer_serial)
    return;

  m_menu_layer = {XR_TYPE_COMPOSITION_LAYER_QUAD};
  // The panel is rendered with premultiplied alpha (see ImGuiRenderer::TargetDesc::write_alpha).
  m_menu_layer.layerFlags = XR_COMPOSITION_LAYER_BLEND_TEXTURE_SOURCE_ALPHA_BIT;
  m_menu_layer.space = m_reference_space;
  m_menu_layer.eyeVisibility = XR_EYE_VISIBILITY_BOTH;
  m_menu_layer.pose = layer.pose;
  m_menu_layer.size = layer.size;
  m_menu_layer.subImage.swapchain = layer.swapchain;
  m_menu_layer.subImage.imageArrayIndex = 0;
  m_menu_layer.subImage.imageRect.offset = {0, 0};
  m_menu_layer.subImage.imageRect.extent = layer.image_size;
  m_menu_layer_visible = layer.swapchain != XR_NULL_HANDLE;
  m_menu_handle = layer.handle;
  m_menu_beams = layer.beams;
  m_menu_beam_count =
      std::min<uint32_t>(layer.beam_count, static_cast<uint32_t>(m_menu_beams.size()));
}

void OpenXRManager::HideMenuLayer()
{
  std::lock_guard lock(m_menu_layer_mutex);
  m_menu_layer_visible = false;
  m_menu_layer_serial = 0;
}

OpenXRManager::ScreenPlacement OpenXRManager::GetScreenPlacement(bool flat_panel) const
{
  const float height = g_ActiveConfig.vr_screen_size;
  if (flat_panel)
  {
    const float panel_aspect = m_flat_screen_aspect.load(std::memory_order_relaxed);
    return {GetFlatScreenPose(),
            {height * (panel_aspect > 0.0f ? panel_aspect : 16.0f / 9.0f), height},
            ScreenAnchor::World};
  }

  // The virtual screen of the stereo frames is always 16:9 (GeometryShaderManager's vr_screen).
  ScreenPlacement placement{
      GetVirtualScreenPose(m_game_camera_pitch.load(std::memory_order_relaxed)),
      {height * (16.0f / 9.0f), height},
      ScreenAnchor::World};
  const OpenXRTrackingMode mode = g_ActiveConfig.vr_tracking_mode;
  if (mode == OpenXRTrackingMode::Full6DoF || m_view_space == XR_NULL_HANDLE)
    return placement;

  // The screen goes with the head: placed when the frame is submitted, as the compositor moves
  // the game's images then.
  placement.anchor =
      mode == OpenXRTrackingMode::None ? ScreenAnchor::Head : ScreenAnchor::HeadPosition;
  placement.pose.position.x -=
      0.5f * (m_eye_views[0].pose.position.x + m_eye_views[1].pose.position.x);
  placement.pose.position.y -=
      0.5f * (m_eye_views[0].pose.position.y + m_eye_views[1].pose.position.y);
  placement.pose.position.z -=
      0.5f * (m_eye_views[0].pose.position.z + m_eye_views[1].pose.position.z);
  return placement;
}

void OpenXRManager::SetScreenOverlay(const ScreenOverlay& overlay)
{
  std::lock_guard lock(m_screen_overlay_mutex);
  m_screen_overlay = overlay;
}

void OpenXRManager::HideScreenOverlay()
{
  std::lock_guard lock(m_screen_overlay_mutex);
  m_screen_overlay.quad_count = 0;
}

uint32_t OpenXRManager::BuildScreenOverlayLayers(
    XrTime display_time, std::array<XrCompositionLayerQuad, MAX_SCREEN_OVERLAY_QUADS>* layers)
{
  std::lock_guard lock(m_screen_overlay_mutex);
  const ScreenOverlay& overlay = m_screen_overlay;
  if (overlay.quad_count == 0 || overlay.swapchain == XR_NULL_HANDLE)
    return 0;

  XrPosef screen = overlay.placement.pose;
  if (overlay.placement.anchor == ScreenAnchor::HeadPosition)
  {
    XrSpaceLocation location{XR_TYPE_SPACE_LOCATION};
    if (XR_SUCCEEDED(xrLocateSpace(m_view_space, m_reference_space, display_time, &location)) &&
        (location.locationFlags & XR_SPACE_LOCATION_POSITION_VALID_BIT) != 0)
    {
      m_screen_overlay_head = location.pose.position;
    }
    screen.position.x += m_screen_overlay_head.x;
    screen.position.y += m_screen_overlay_head.y;
    screen.position.z += m_screen_overlay_head.z;
  }

  const uint32_t count =
      std::min(overlay.quad_count, static_cast<uint32_t>(MAX_SCREEN_OVERLAY_QUADS));
  for (uint32_t i = 0; i < count; ++i)
  {
    const ScreenOverlayQuad& quad = overlay.quads[i];
    XrCompositionLayerQuad& layer = (*layers)[i];
    layer = {XR_TYPE_COMPOSITION_LAYER_QUAD};
    // Drawn with premultiplied alpha, like the menu.
    layer.layerFlags = XR_COMPOSITION_LAYER_BLEND_TEXTURE_SOURCE_ALPHA_BIT;
    layer.space = overlay.placement.anchor == ScreenAnchor::Head ? m_view_space : m_reference_space;
    layer.eyeVisibility = XR_EYE_VISIBILITY_BOTH;
    const XrVector3f offset =
        PanelMath::RotateVector(screen.orientation, {quad.center.x, quad.center.y, 0.0f});
    layer.pose = {
        screen.orientation,
        {screen.position.x + offset.x, screen.position.y + offset.y, screen.position.z + offset.z}};
    layer.size = quad.size;
    layer.subImage.swapchain = overlay.swapchain;
    layer.subImage.imageArrayIndex = 0;
    layer.subImage.imageRect = quad.image_rect;
  }
  return count;
}

void OpenXRManager::RequestMenuOpen(bool open)
{
  m_menu_request.store(open ? MenuRequest::Open : MenuRequest::Close, std::memory_order_release);
}

void OpenXRManager::InjectMenuDebugPointer(float u, float v, bool click)
{
  std::lock_guard lock(m_menu_debug_pointer_mutex);
  m_menu_debug_pointer = {true, std::clamp(u, 0.0f, 1.0f), std::clamp(v, 0.0f, 1.0f), click};
  m_menu_debug_pointer_time_us = Common::Timer::NowUs();
}

OpenXRManager::MenuDebugPointer OpenXRManager::TakeMenuDebugPointer()
{
  constexpr u64 DEBUG_POINTER_DURATION_US = 5'000'000;
  std::lock_guard lock(m_menu_debug_pointer_mutex);
  if (!m_menu_debug_pointer.active ||
      Common::Timer::NowUs() - m_menu_debug_pointer_time_us > DEBUG_POINTER_DURATION_US)
  {
    m_menu_debug_pointer.active = false;
    return {};
  }
  const MenuDebugPointer pointer = m_menu_debug_pointer;
  m_menu_debug_pointer.click = false;
  return pointer;
}

void OpenXRManager::NotifyMenuPresent()
{
  m_menu_last_present_us.store(Common::Timer::NowUs(), std::memory_order_release);
}

void OpenXRManager::UpdateHaptics()
{
  if (!m_session_running || m_session == XR_NULL_HANDLE || m_action_haptic == XR_NULL_HANDLE)
    return;

  const u64 now_us = Common::Timer::NowUs();
  // The input thread calls this hundreds of times a second: re-sending the 50 ms rumble pulse
  // on every call would flood the runtime, so game rumble is refreshed every 10 ms. One-shot
  // UI pulses go out at once.
  constexpr u64 RUMBLE_REFRESH_INTERVAL_US = 10'000;
  if (now_us - m_last_haptics_update_us < RUMBLE_REFRESH_INTERVAL_US)
  {
    const auto pending = Common::VR::OpenXRInputState::GetHaptics();
    if (pending.pulse_amplitude[0] <= 0.001f && pending.pulse_amplitude[1] <= 0.001f)
      return;
  }
  m_last_haptics_update_us = now_us;
  const auto haptics = Common::VR::OpenXRInputState::TakeHaptics();

  // Re-send short pulses while active to approximate continuous rumble.
  constexpr XrDuration vibration_duration_ns = 50'000'000;

  for (size_t hand = 0; hand < m_input_hand_paths.size(); ++hand)
  {
    const XrPath hand_path = m_input_hand_paths[hand];
    if (hand_path == XR_NULL_PATH)
      continue;

    // Game rumble pauses while the in-game VR menu is open.
    const float amplitude =
        m_menu_gate.input.open ? 0.0f : std::clamp(haptics.amplitude[hand], 0.0f, 1.0f);

    XrHapticActionInfo action_info{XR_TYPE_HAPTIC_ACTION_INFO};
    action_info.action = m_action_haptic;
    action_info.subactionPath = hand_path;

    // One-shot UI pulse (VR menu click feedback).
    if (haptics.pulse_amplitude[hand] > 0.001f && haptics.pulse_duration_ns[hand] > 0)
    {
      XrHapticVibration vibration{XR_TYPE_HAPTIC_VIBRATION};
      vibration.amplitude = haptics.pulse_amplitude[hand];
      vibration.frequency = XR_FREQUENCY_UNSPECIFIED;
      vibration.duration = haptics.pulse_duration_ns[hand];
      xrApplyHapticFeedback(
          m_session, &action_info, reinterpret_cast<const XrHapticBaseHeader*>(&vibration));
      m_haptics_active[hand] = true;
      m_haptic_pulse_until_us[hand] =
          now_us + static_cast<u64>(haptics.pulse_duration_ns[hand] / 1000);
      continue;
    }
    if (amplitude <= 0.001f && now_us < m_haptic_pulse_until_us[hand])
      continue;

    if (amplitude > 0.001f)
    {
      XrHapticVibration vibration{XR_TYPE_HAPTIC_VIBRATION};
      vibration.amplitude = amplitude;
      vibration.frequency = XR_FREQUENCY_UNSPECIFIED;
      vibration.duration = vibration_duration_ns;

      xrApplyHapticFeedback(
          m_session, &action_info, reinterpret_cast<const XrHapticBaseHeader*>(&vibration));
      m_haptics_active[hand] = true;
    }
    else if (m_haptics_active[hand])
    {
      xrStopHapticFeedback(m_session, &action_info);
      m_haptics_active[hand] = false;
    }
  }
}

XrTime OpenXRManager::GetNowTime()
{
  constexpr XrTime unavailable = 0;
#if defined(_WIN32)
  if (!IsExtensionEnabled(XR_KHR_WIN32_CONVERT_PERFORMANCE_COUNTER_TIME_EXTENSION_NAME))
    return unavailable;
  if (!m_pfn_convert_now_to_time)
  {
    xrGetInstanceProcAddr(m_instance, "xrConvertWin32PerformanceCounterToTimeKHR",
                          &m_pfn_convert_now_to_time);
  }
  if (m_pfn_convert_now_to_time)
  {
    LARGE_INTEGER qpc{};
    QueryPerformanceCounter(&qpc);
    XrTime now_time = 0;
    if (XR_SUCCEEDED(reinterpret_cast<PFN_xrConvertWin32PerformanceCounterToTimeKHR>(
            m_pfn_convert_now_to_time)(m_instance, &qpc, &now_time)) &&
        now_time > 0)
    {
      return now_time;
    }
  }
#elif defined(ANDROID) || defined(__APPLE__)
  if (!IsExtensionEnabled(XR_KHR_CONVERT_TIMESPEC_TIME_EXTENSION_NAME))
    return unavailable;
  if (!m_pfn_convert_now_to_time)
  {
    xrGetInstanceProcAddr(m_instance, "xrConvertTimespecTimeToTimeKHR",
                          &m_pfn_convert_now_to_time);
  }
  if (m_pfn_convert_now_to_time)
  {
    timespec ts{};
    clock_gettime(CLOCK_MONOTONIC, &ts);
    XrTime now_time = 0;
    if (XR_SUCCEEDED(reinterpret_cast<PFN_xrConvertTimespecTimeToTimeKHR>(
            m_pfn_convert_now_to_time)(m_instance, &ts, &now_time)) &&
        now_time > 0)
    {
      return now_time;
    }
  }
#endif
  return unavailable;
}

XrTime OpenXRManager::GetInputSampleTime()
{
  const XrTime display_time = GetPredictedDisplayTime();
  const XrTime now = GetNowTime();
  if (now <= 0)
    return display_time;
  return display_time > 0 ? std::min(display_time, now) : now;
}

void OpenXRManager::UpdateInputActions()
{
  if (!m_session_running || m_session == XR_NULL_HANDLE || m_input_action_set == XR_NULL_HANDLE)
  {
    ResetInputActionsState();
    return;
  }

  const XrActiveActionSet active_action_set{m_input_action_set, XR_NULL_PATH};
  XrActionsSyncInfo sync_info{XR_TYPE_ACTIONS_SYNC_INFO};
  sync_info.countActiveActionSets = 1;
  sync_info.activeActionSets = &active_action_set;

  // Rendering-coupled consumers (Controller Anchor) need poses at the predicted display
  // time so anchored elements stay glued to the rendered frame; pure input consumers (the
  // Wii pointer, motion) want measured poses at "now" — prediction extrapolates fast
  // controller motion several frames ahead and sprays the aim ray.
  // The input thread polls between frames and wants the measured pose of each poll. The
  // per-frame fallback never samples later than the frame's display time.
  const auto get_input_time = [this] {
    if (IsInputThreadActive())
    {
      if (const XrTime now = GetNowTime(); now > 0)
        return now;
    }
    return GetInputSampleTime();
  };

  const XrResult sync_result = xrSyncActions(m_session, &sync_info);
  if (sync_result == XR_SESSION_NOT_FOCUSED)
  {
    // XR_SESSION_NOT_FOCUSED is a success code: the runtime has the input (its system menu,
    // another app) and every action reads inactive. Keep the controllers connected at their last
    // poses, so that the UI does not flicker, but at rest: a button or stick held as focus left
    // must not stay held in the game until focus returns. The sample time still advances, so
    // the Wii Remote's motion reads the frozen poses as still.
    Common::VR::OpenXRInputSnapshot snapshot = Common::VR::OpenXRInputState::GetSnapshot();
    for (Common::VR::OpenXRControllerState& controller : snapshot.controllers)
      controller.ReleaseControls();
    UpdateMenuGate(snapshot.controllers);
    Common::VR::OpenXRInputState::SetControllers(
        snapshot.controllers, snapshot.runtime_active, snapshot.head_pose, snapshot.head_view_pose,
        snapshot.interaction_profiles, false, get_input_time(), m_menu_gate.input,
        snapshot.view_units_per_meter, snapshot.head_rig_pose, snapshot.eye_views);
    return;
  }
  if (XR_FAILED(sync_result))
  {
    ResetInputActionsState();
    return;
  }

  std::array<Common::VR::OpenXRControllerState, 2> controllers{};
  // The rig and the game view as the video thread last published them: its live pose state
  // changes while this runs.
  const AimMapping mapping = GetPublishedAimMapping();

  const XrTime input_time = get_input_time();
  const XrTime predicted_display_time = GetPredictedDisplayTime();
  const XrTime display_time = predicted_display_time > 0 ? predicted_display_time : input_time;

  const auto locate_space_state = [this](XrSpace space, XrTime time,
                                         Common::VR::OpenXRPoseState* pose_state,
                                         Common::VR::OpenXRVelocityState* velocity_state) {
    if (space == XR_NULL_HANDLE || m_reference_space == XR_NULL_HANDLE)
      return;

    XrSpaceVelocity velocity{XR_TYPE_SPACE_VELOCITY};
    XrSpaceLocation location{XR_TYPE_SPACE_LOCATION};
    location.next = &velocity;

    if (XR_FAILED(xrLocateSpace(space, m_reference_space, time, &location)))
    {
      return;
    }

    constexpr XrSpaceLocationFlags required_flags = XR_SPACE_LOCATION_POSITION_VALID_BIT |
                                                    XR_SPACE_LOCATION_ORIENTATION_VALID_BIT;
    pose_state->valid = (location.locationFlags & required_flags) == required_flags;
    if (pose_state->valid)
    {
      pose_state->position = {location.pose.position.x, location.pose.position.y,
                              location.pose.position.z};
      pose_state->orientation = {location.pose.orientation.x, location.pose.orientation.y,
                                 location.pose.orientation.z, location.pose.orientation.w};
    }

    if (velocity_state)
    {
      velocity_state->linear_valid =
          (velocity.velocityFlags & XR_SPACE_VELOCITY_LINEAR_VALID_BIT) != 0;
      if (velocity_state->linear_valid)
      {
        velocity_state->linear = {velocity.linearVelocity.x, velocity.linearVelocity.y,
                                  velocity.linearVelocity.z};
      }

      velocity_state->angular_valid =
          (velocity.velocityFlags & XR_SPACE_VELOCITY_ANGULAR_VALID_BIT) != 0;
      if (velocity_state->angular_valid)
      {
        velocity_state->angular = {velocity.angularVelocity.x, velocity.angularVelocity.y,
                                   velocity.angularVelocity.z};
      }
    }
  };

  for (size_t hand = 0; hand < controllers.size(); ++hand)
  {
    const XrPath hand_path = m_input_hand_paths[hand];
    auto& controller = controllers[hand];

    XrInteractionProfileState interaction_profile_state{XR_TYPE_INTERACTION_PROFILE_STATE};
    if (hand_path != XR_NULL_PATH &&
        XR_SUCCEEDED(xrGetCurrentInteractionProfile(m_session, hand_path, &interaction_profile_state)) &&
        interaction_profile_state.interactionProfile != m_logged_interaction_profiles[hand])
    {
      m_logged_interaction_profiles[hand] = interaction_profile_state.interactionProfile;
      const std::string profile_string =
          PathToString(m_instance, interaction_profile_state.interactionProfile);
      INFO_LOG_FMT(OPENXR, "OpenXR: Hand {} interaction profile: {}",
                   hand == 0 ? "left" : "right",
                   profile_string.empty() ? "<none>" : profile_string);
    }

    bool action_seen = false;
    const auto get_boolean = [this, hand_path, &action_seen](XrAction action) -> bool {
      XrActionStateGetInfo get_info{XR_TYPE_ACTION_STATE_GET_INFO};
      get_info.action = action;
      get_info.subactionPath = hand_path;
      XrActionStateBoolean state{XR_TYPE_ACTION_STATE_BOOLEAN};
      if (XR_FAILED(xrGetActionStateBoolean(m_session, &get_info, &state)))
        return false;
      action_seen |= (state.isActive == XR_TRUE);
      return state.currentState == XR_TRUE;
    };

    const auto get_float = [this, hand_path, &action_seen](XrAction action) -> float {
      XrActionStateGetInfo get_info{XR_TYPE_ACTION_STATE_GET_INFO};
      get_info.action = action;
      get_info.subactionPath = hand_path;
      XrActionStateFloat state{XR_TYPE_ACTION_STATE_FLOAT};
      if (XR_FAILED(xrGetActionStateFloat(m_session, &get_info, &state)))
        return 0.0f;
      action_seen |= (state.isActive == XR_TRUE);
      return state.currentState;
    };

    controller.primary_button = get_boolean(m_action_primary_click);
    controller.secondary_button = get_boolean(m_action_secondary_click);
    controller.button_3 = get_boolean(m_action_button_3_click);
    controller.button_4 = get_boolean(m_action_button_4_click);
    controller.menu_button = get_boolean(m_action_menu_click);
    controller.shoulder_button = get_boolean(m_action_shoulder_click);
    controller.thumbstick_button = get_boolean(m_action_thumbstick_click);

    const bool trigger_click = get_boolean(m_action_trigger_click);
    const bool squeeze_click = get_boolean(m_action_squeeze_click);

    controller.trigger_value = std::clamp(get_float(m_action_trigger_value), 0.0f, 1.0f);
    controller.squeeze_value = std::clamp(get_float(m_action_squeeze_value), 0.0f, 1.0f);
    controller.squeeze_force = std::clamp(get_float(m_action_squeeze_force), 0.0f, 1.0f);
    if (m_index_controller_profile != XR_NULL_PATH &&
        m_logged_interaction_profiles[hand] == m_index_controller_profile)
    {
      // Its squeeze/value is how far the fingers close: 1 as soon as the controller is held.
      controller.squeeze_value = controller.squeeze_force;
      controller.has_trackpad = true;
      controller.trackpad_x = std::clamp(get_float(m_action_trackpad_x), -1.0f, 1.0f);
      controller.trackpad_y = std::clamp(get_float(m_action_trackpad_y), -1.0f, 1.0f);
      controller.trackpad_force = std::clamp(get_float(m_action_trackpad_force), 0.0f, 1.0f);
    }
    controller.thumbstick_x = std::clamp(get_float(m_action_thumbstick_x), -1.0f, 1.0f);
    controller.thumbstick_y = std::clamp(get_float(m_action_thumbstick_y), -1.0f, 1.0f);

    locate_space_state(m_aim_spaces[hand], display_time, &controller.aim_pose, nullptr);
    locate_space_state(m_grip_spaces[hand], input_time, &controller.grip_pose,
                       &controller.grip_velocity);
    // The agent's hand (SetAgentPose): still, one pose for the aim, the grip and the pointer.
    const std::optional<XrPosef> agent_hand = GetAgentHandPose(hand);
    if (agent_hand)
    {
      controller.aim_pose.valid = true;
      controller.aim_pose.position = {agent_hand->position.x, agent_hand->position.y,
                                      agent_hand->position.z};
      controller.aim_pose.orientation = {agent_hand->orientation.x, agent_hand->orientation.y,
                                         agent_hand->orientation.z, agent_hand->orientation.w};
      controller.grip_pose = controller.aim_pose;
      controller.grip_velocity = {.linear_valid = true, .angular_valid = true};
    }
    // For VR game patches: the display-time aim seen from the game camera, like the Controller
    // Anchor (a patch writes game memory that is rendered at about that time).
    ComputeViewPose(mapping, controller.aim_pose, &controller.view_pose);
    ComputeRigPose(mapping, controller.aim_pose, &controller.rig_pose);
    if (m_game_camera_pitch.load(std::memory_order_relaxed) != 0.0f)
      ComputeViewPose(mapping, controller.aim_pose, &controller.level_view_pose, false);
    else
      controller.level_view_pose = controller.view_pose;
    controller.screen_up = ComputeScreenUp(mapping);

    // Absolute pointing target for the emulated Wii Remote IR: where the aim ray meets
    // the virtual screen the renderer is actually displaying. Uses a dedicated measured
    // "now" locate of the aim pose — the display-time aim above stays reserved for the
    // Controller Anchor, which must match the rendered frame.
    Common::VR::OpenXRPoseState input_aim;
    locate_space_state(m_aim_spaces[hand], input_time, &input_aim, nullptr);
    controller.pointer_pose = input_aim.valid && !agent_hand ? input_aim : controller.aim_pose;
    ComputeVirtualScreenHit(mapping, controller.pointer_pose, &controller.screen_hit);

    controller.trigger_button = trigger_click || controller.trigger_value > 0.5f;
    controller.squeeze_button =
        squeeze_click || std::max(controller.squeeze_value, controller.squeeze_force) > 0.5f;
    controller.connected = action_seen || controller.aim_pose.valid || controller.grip_pose.valid;

    // The agent's controls (SetAgentControls) in place of the controller's.
    if (const std::optional<AgentControls> agent = GetAgentControls(hand))
    {
      controller.thumbstick_x = std::clamp(agent->thumbstick_x, -1.0f, 1.0f);
      controller.thumbstick_y = std::clamp(agent->thumbstick_y, -1.0f, 1.0f);
      controller.trigger_value = std::clamp(agent->trigger, 0.0f, 1.0f);
      controller.squeeze_value = std::clamp(agent->squeeze, 0.0f, 1.0f);
      controller.squeeze_force = controller.squeeze_value;
      controller.trackpad_x = 0.0f;
      controller.trackpad_y = 0.0f;
      controller.trackpad_force = 0.0f;
      controller.primary_button = agent->primary;
      controller.secondary_button = agent->secondary;
      controller.button_3 = agent->button_3;
      controller.button_4 = agent->button_4;
      controller.menu_button = agent->menu;
      controller.shoulder_button = agent->shoulder;
      controller.thumbstick_button = agent->thumbstick;
      controller.trigger_button = controller.trigger_value > 0.5f;
      controller.squeeze_button = controller.squeeze_value > 0.5f;
      controller.connected = true;
    }
  }

  // Throttled periodic diagnostic log.
  const u64 log_now_us = Common::Timer::NowUs();
  if (log_now_us - m_last_input_log_us >= 5'000'000)
  {
    m_last_input_log_us = log_now_us;
    INFO_LOG_FMT(OPENXR,
                 "OpenXR input: sync={}, focused={}, left_connected={}, right_connected={}",
                 static_cast<int>(sync_result), m_session_focused.load(),
                 controllers[0].connected, controllers[1].connected);
  }

  // Provide HMD head orientation for IR pointer reference direction.
  // Use left eye orientation as a proxy for head center (negligible difference from averaged).
  // This runs on the pacing thread, so read LocateViews' snapshot rather than m_eye_views.
  XrPosef eye_pose;
  XrPosef eye_center;
  std::array<Common::VR::OpenXREyeViewState, 2> eye_views;
  {
    std::lock_guard lock(m_input_head_pose_mutex);
    eye_pose = m_input_head_pose;
    eye_center = m_input_head_center;
    eye_views = m_input_eye_views;
  }
  Common::VR::OpenXRPoseState head_pose;
  Common::VR::OpenXRPoseState head_view_pose;
  Common::VR::OpenXRPoseState head_rig_pose;
  if (eye_pose.orientation.w != 0.0f || eye_pose.orientation.x != 0.0f ||
      eye_pose.orientation.y != 0.0f || eye_pose.orientation.z != 0.0f)
  {
    head_pose.valid = true;
    head_pose.orientation = {eye_pose.orientation.x, eye_pose.orientation.y, eye_pose.orientation.z,
                             eye_pose.orientation.w};
    head_pose.position = {eye_pose.position.x, eye_pose.position.y, eye_pose.position.z};
    // For VR game patches: the eyes' center seen from the game camera, e.g. to cast a ray from
    // the eyes through a point of the virtual screen. Without tracking the eyes are rendered at
    // the home orientation (GetTrackingAdjustedEyeViews), whatever the head does.
    Common::VR::OpenXRPoseState center = head_pose;
    center.position = {eye_center.position.x, eye_center.position.y, eye_center.position.z};
    if (mapping.tracking_none)
      center.orientation = {0.0f, 0.0f, 0.0f, 1.0f};
    ComputeViewPose(mapping, center, &head_view_pose);
    ComputeRigPose(mapping, center, &head_rig_pose);
  }

  std::array<std::string, 2> profile_strings;
  for (size_t hand = 0; hand < 2; ++hand)
    profile_strings[hand] = PathToString(m_instance, m_logged_interaction_profiles[hand]);

  UpdateMenuGate(controllers);

  Common::VR::OpenXRInputState::SetControllers(
      controllers, true, head_pose, head_view_pose, profile_strings, m_session_focused, input_time,
      m_menu_gate.input, mapping.units_per_meter, head_rig_pose, eye_views);

  UpdateHaptics();
}

bool OpenXRManager::CreateReferenceSpace()
{
  XrReferenceSpaceCreateInfo space_info{XR_TYPE_REFERENCE_SPACE_CREATE_INFO};
  // Identity pose: origin at (0,0,0), no rotation.
  space_info.poseInReferenceSpace = {{0.f, 0.f, 0.f, 1.f}, {0.f, 0.f, 0.f}};

  const OpenXRReferenceSpaceMode reference_space_mode = g_ActiveConfig.vr_reference_space_mode;
  const XrReferenceSpaceType requested_type =
      reference_space_mode == OpenXRReferenceSpaceMode::Local ? XR_REFERENCE_SPACE_TYPE_LOCAL :
                                                                XR_REFERENCE_SPACE_TYPE_STAGE;

  space_info.referenceSpaceType = requested_type;
  XrResult result = xrCreateReferenceSpace(m_session, &space_info, &m_reference_space);
  if (XR_FAILED(result) && requested_type == XR_REFERENCE_SPACE_TYPE_STAGE)
  {
    WARN_LOG_FMT(OPENXR,
                 "OpenXR: STAGE reference space unavailable for default VR position mode; "
                 "falling back to LOCAL.");
    space_info.referenceSpaceType = XR_REFERENCE_SPACE_TYPE_LOCAL;
    result = xrCreateReferenceSpace(m_session, &space_info, &m_reference_space);
  }

  if (XR_FAILED(result))
  {
    char result_string[XR_MAX_RESULT_STRING_SIZE]{};
    xrResultToString(m_instance, result, result_string);
    ERROR_LOG_FMT(OPENXR, "OpenXR: xrCreateReferenceSpace({}) failed: {}",
                  ReferenceSpaceTypeName(space_info.referenceSpaceType), result_string);
    return false;
  }

  XrReferenceSpaceCreateInfo view_space_info{XR_TYPE_REFERENCE_SPACE_CREATE_INFO};
  view_space_info.poseInReferenceSpace = {{0.f, 0.f, 0.f, 1.f}, {0.f, 0.f, 0.f}};
  view_space_info.referenceSpaceType = XR_REFERENCE_SPACE_TYPE_VIEW;
  if (XR_FAILED(xrCreateReferenceSpace(m_session, &view_space_info, &m_view_space)))
  {
    WARN_LOG_FMT(OPENXR, "OpenXR: no VIEW reference space; the overlay on the virtual screen "
                         "does not follow the head.");
    m_view_space = XR_NULL_HANDLE;
  }

  m_reference_space_type = space_info.referenceSpaceType;
  m_home_set = false;
  m_home_position = {0.f, 0.f, 0.f};
  INFO_LOG_FMT(OPENXR, "OpenXR: Created {} reference space.",
               ReferenceSpaceTypeName(m_reference_space_type));
  return true;
}

static std::atomic<bool> s_game_session_started = false;

bool OpenXRManager::TakeGameSessionStarted()
{
  return s_game_session_started.exchange(false);
}

bool OpenXRManager::PollEvents()
{
  XrEventDataBuffer event{XR_TYPE_EVENT_DATA_BUFFER};

  while (xrPollEvent(m_instance, &event) == XR_SUCCESS)
  {
    switch (event.type)
    {
    case XR_TYPE_EVENT_DATA_SESSION_STATE_CHANGED:
    {
      const auto& ev = *reinterpret_cast<const XrEventDataSessionStateChanged*>(&event);
      HandleSessionStateChange(ev.state);
      break;
    }
    case XR_TYPE_EVENT_DATA_INSTANCE_LOSS_PENDING:
      WARN_LOG_FMT(OPENXR, "OpenXR: Instance loss pending — stopping VR.");
      NoteSessionEnd(SessionEnd::RuntimeLost);
      m_exit_render_loop = true;
      ResetInputActionsStateUnlessPolling();
      return false;

    case XR_TYPE_EVENT_DATA_REFERENCE_SPACE_CHANGE_PENDING:
      INFO_LOG_FMT(OPENXR, "OpenXR: Reference space change pending.");
      break;

    default:
      break;
    }

    // Reset for next poll.
    event = {XR_TYPE_EVENT_DATA_BUFFER};
  }

  return !m_exit_render_loop;
}

void OpenXRManager::HandleSessionStateChange(XrSessionState new_state)
{
  const char* state_name = "UNKNOWN";
  switch (new_state)
  {
  case XR_SESSION_STATE_UNKNOWN: state_name = "UNKNOWN"; break;
  case XR_SESSION_STATE_IDLE: state_name = "IDLE"; break;
  case XR_SESSION_STATE_READY: state_name = "READY"; break;
  case XR_SESSION_STATE_SYNCHRONIZED: state_name = "SYNCHRONIZED"; break;
  case XR_SESSION_STATE_VISIBLE: state_name = "VISIBLE"; break;
  case XR_SESSION_STATE_FOCUSED: state_name = "FOCUSED"; break;
  case XR_SESSION_STATE_STOPPING: state_name = "STOPPING"; break;
  case XR_SESSION_STATE_LOSS_PENDING: state_name = "LOSS_PENDING"; break;
  case XR_SESSION_STATE_EXITING: state_name = "EXITING"; break;
  default: break;
  }
  INFO_LOG_FMT(OPENXR, "OpenXR: Session state -> {} ({})", state_name, static_cast<int>(new_state));
  m_session_state = new_state;

  switch (new_state)
  {
  case XR_SESSION_STATE_READY:
  {
    XrSessionBeginInfo begin_info{XR_TYPE_SESSION_BEGIN_INFO};
    begin_info.primaryViewConfigurationType = XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO;
    if (XR_SUCCEEDED(xrBeginSession(m_session, &begin_info)))
    {
      m_session_running = true;
      if (g_openxr.get() == this)
        s_game_session_started = true;
      INFO_LOG_FMT(OPENXR, "OpenXR: Session running.");
#if defined(ANDROID)
      // Quest 3/3S expose the extra sustained CPU level through the manifest
      // CPU-for-GPU trade hint. Request sustained high when the session starts,
      // then re-issue after FOCUSED below for runtimes that defer perf changes.
      RequestAndroidHighPerformanceLevel();
#endif
    }
    else
    {
      ERROR_LOG_FMT(OPENXR, "OpenXR: xrBeginSession failed.");
    }
    break;
  }
  case XR_SESSION_STATE_SYNCHRONIZED:
    m_session_focused = false;
    break;

  case XR_SESSION_STATE_VISIBLE:
    m_session_focused = false;
    break;

  case XR_SESSION_STATE_FOCUSED:
    m_session_focused = true;
    INFO_LOG_FMT(OPENXR, "OpenXR: Session FOCUSED — controller input is now active.");
#if defined(ANDROID)
    // Meta Quest may ignore perf settings before the session is FOCUSED. Re-issue
    // here so the sustained-high request is applied to the active immersive app.
    RequestAndroidHighPerformanceLevel();
#endif
    break;

  case XR_SESSION_STATE_STOPPING:
  {
    const XrResult end_result = xrEndSession(m_session);
    if (XR_FAILED(end_result))
    {
      WARN_LOG_FMT(OPENXR, "OpenXR: xrEndSession failed in STOPPING state ({}).",
                   static_cast<int>(end_result));
    }
    m_session_running = false;
    m_session_focused = false;
    ResetInputActionsStateUnlessPolling();
    INFO_LOG_FMT(OPENXR, "OpenXR: Session stopped.");
    break;
  }

  case XR_SESSION_STATE_LOSS_PENDING:
  case XR_SESSION_STATE_EXITING:
    NoteSessionEnd(new_state == XR_SESSION_STATE_LOSS_PENDING ? SessionEnd::Lost :
                                                                SessionEnd::Exited);
    m_exit_render_loop = true;
    m_session_running = false;
    m_session_focused = false;
    ResetInputActionsStateUnlessPolling();
    break;

  default:
    break;
  }
}

std::string_view OpenXRManager::DescribeSessionEnd(SessionEnd end)
{
  switch (end)
  {
  case SessionEnd::Exited:
    return "the OpenXR runtime closed the session";
  case SessionEnd::Lost:
    return "the headset was lost";
  case SessionEnd::RuntimeLost:
    return "the OpenXR runtime is shutting down";
  case SessionEnd::None:
    break;
  }
  return {};
}

void OpenXRManager::NoteSessionEnd(SessionEnd end)
{
  if (m_session == XR_NULL_HANDLE || m_exit_requested.load(std::memory_order_acquire))
    return;
  SessionEnd expected = SessionEnd::None;
  if (!m_session_end.compare_exchange_strong(expected, end, std::memory_order_acq_rel))
    return;

  // The game goes on: stopping it could lose progress, and a new session on the same graphics
  // device is not something every runtime and backend survives. A new start returns to VR.
  const bool in_game = g_openxr.get() == this;
  WARN_LOG_FMT(OPENXR, "OpenXR: VR ended: {}.{}", DescribeSessionEnd(end),
               in_game ? " The game goes on without VR." : "");
  // Not for a session without a game, such as the controller mapping dialogs'.
  if (in_game)
  {
    // Rendered as without VR from the next frame: without a session the frames were black.
    SetVRStopped(true);
    OSD::AddMessage(WrapForOSD(fmt::format("VR ended: {}.\nThe game goes on in this window: stop "
                                           "it and start it again to return to VR.",
                                           DescribeSessionEnd(end))),
                    60000, OSD::Color::RED);
  }
}

bool OpenXRManager::WaitFrame()
{
  XrFrameWaitInfo wait_info{XR_TYPE_FRAME_WAIT_INFO};
  m_frame_state = {XR_TYPE_FRAME_STATE};
  XR_CHECK(xrWaitFrame(m_session, &wait_info, &m_frame_state));

  // Cross-thread snapshots: LocateViews/blit gating on the video thread read these
  // while the pacing thread owns m_frame_state itself.
  m_predicted_display_time_snapshot.store(m_frame_state.predictedDisplayTime,
                                          std::memory_order_release);
  m_predicted_display_period_snapshot.store(m_frame_state.predictedDisplayPeriod,
                                            std::memory_order_release);
  m_should_render_snapshot.store(m_frame_state.shouldRender == XR_TRUE,
                                 std::memory_order_release);

  if (GetStartupDisplayRefreshRateHz() <= 0.0f && m_frame_state.predictedDisplayPeriod > 0)
  {
    constexpr double ns_per_second = 1000000000.0;
    SetStartupDisplayRefreshRate(
        static_cast<float>(ns_per_second /
                           static_cast<double>(m_frame_state.predictedDisplayPeriod)),
        "first xrWaitFrame predicted display period");
  }

  if (m_last_predicted_display_time != 0 &&
      m_frame_state.predictedDisplayTime > m_last_predicted_display_time)
  {
    const XrTime delta = m_frame_state.predictedDisplayTime - m_last_predicted_display_time;
    constexpr double ns_to_ms = 1.0 / 1000000.0;
    const double delta_ms = static_cast<double>(delta) * ns_to_ms;
    if (delta_ms > 0.5 && delta_ms < 50.0)
    {
      const double prev = m_estimated_display_period_ms.load(std::memory_order_relaxed);
      m_estimated_display_period_ms.store(
          prev <= 0.0 ? delta_ms : (prev * 0.75) + (delta_ms * 0.25), std::memory_order_release);
    }
  }

  m_last_predicted_display_time = m_frame_state.predictedDisplayTime;
  if (!IsInputThreadActive())
    UpdateInputActions();
  return true;
}

bool OpenXRManager::BeginFrame()
{
  // The inline flow ends the previous frame in its pending finalization, which must finish
  // before the next xrBeginFrame. With the pacing thread the finalization only publishes, so
  // the pacing loop never blocks on it; the video thread waits before acquiring images instead.
  if (m_swapchain && !IsFrameThreadActive() &&
      !m_swapchain->WaitForPendingFrameFinalization("before xrBeginFrame"))
  {
    return false;
  }

  XrFrameBeginInfo begin_info{XR_TYPE_FRAME_BEGIN_INFO};
  {
    std::unique_lock<std::mutex> queue_lock;
    if (m_swapchain)
      queue_lock = m_swapchain->AcquireGraphicsQueueLock();
    const XrResult begin_result = xrBeginFrame(m_session, &begin_info);
    if (XR_FAILED(begin_result))
    {
      char buf[XR_MAX_RESULT_STRING_SIZE]{};
      xrResultToString(m_instance, begin_result, buf);
      ERROR_LOG_FMT(OPENXR, "OpenXR: xrBeginFrame failed: {}", buf);
      return false;
    }
  }
  return true;
}

bool OpenXRManager::SupportsAlphaBlend() const
{
  return std::find(m_supported_blend_modes.begin(), m_supported_blend_modes.end(),
                   XR_ENVIRONMENT_BLEND_MODE_ALPHA_BLEND) != m_supported_blend_modes.end();
}

bool OpenXRManager::IsFBPassthroughUsable() const
{
  return m_xrCreatePassthroughFB != nullptr && m_system_supports_fb_passthrough;
}

bool OpenXRManager::SupportsPassthrough() const
{
  return IsFBPassthroughUsable() || SupportsAlphaBlend();
}

XrEnvironmentBlendMode OpenXRManager::GetActiveBlendMode() const
{
  // XR_FB_passthrough composites its own layer behind an OPAQUE projection layer, so
  // ALPHA_BLEND is only the fallback for runtimes without the extension.
  const bool active = m_panel_passthrough.value_or(g_ActiveConfig.VRPassthroughLayerActive());
  if (active && !IsFBPassthroughUsable() && SupportsAlphaBlend())
  {
    return XR_ENVIRONMENT_BLEND_MODE_ALPHA_BLEND;
  }
  return XR_ENVIRONMENT_BLEND_MODE_OPAQUE;
}

XrCompositionLayerFlags OpenXRManager::GetProjectionLayerExtraFlags() const
{
  // Per-pixel alpha lets the compositor reveal whatever sits behind the projection layer
  // (the FB passthrough layer, or the real world in an ALPHA_BLEND environment).
  if (g_ActiveConfig.VRPassthroughEnabled() && SupportsPassthrough())
  {
    return XR_COMPOSITION_LAYER_BLEND_TEXTURE_SOURCE_ALPHA_BIT |
           XR_COMPOSITION_LAYER_UNPREMULTIPLIED_ALPHA_BIT;
  }
  return 0;
}

void OpenXRManager::DisablePassthrough(std::string_view reason)
{
  // The panel of a session without a game just stays on black: the setting is the games'.
  if (m_panel_passthrough)
    return;
  OSD::AddMessage(fmt::format("Passthrough disabled: {}", reason), OSD::Duration::VERY_LONG);
  Config::SetBaseOrCurrent(Config::GFX_VR_PASSTHROUGH, false);
  g_ActiveConfig.vr_passthrough = false;
}

void OpenXRManager::UpdateFBPassthrough(bool enable)
{
  if (!IsFBPassthroughUsable() || m_session == XR_NULL_HANDLE)
    return;

  if (enable && m_fb_passthrough == XR_NULL_HANDLE)
  {
    if (m_fb_passthrough_create_failed)
      return;

    XrPassthroughCreateInfoFB create_info{XR_TYPE_PASSTHROUGH_CREATE_INFO_FB};
    create_info.flags = XR_PASSTHROUGH_IS_RUNNING_AT_CREATION_BIT_FB;
    XrResult result = m_xrCreatePassthroughFB(m_session, &create_info, &m_fb_passthrough);
    if (XR_FAILED(result))
    {
      ERROR_LOG_FMT(OPENXR,
                    "OpenXR: xrCreatePassthroughFB failed ({}). Check that passthrough is "
                    "allowed in the headset settings (and 'Passthrough over Meta Horizon "
                    "Link' for Link).",
                    static_cast<int>(result));
      m_fb_passthrough = XR_NULL_HANDLE;
      m_fb_passthrough_create_failed = true;
      DisablePassthrough("the OpenXR runtime rejected passthrough creation.");
      return;
    }

    XrPassthroughLayerCreateInfoFB layer_info{XR_TYPE_PASSTHROUGH_LAYER_CREATE_INFO_FB};
    layer_info.passthrough = m_fb_passthrough;
    layer_info.flags = XR_PASSTHROUGH_IS_RUNNING_AT_CREATION_BIT_FB;
    layer_info.purpose = XR_PASSTHROUGH_LAYER_PURPOSE_RECONSTRUCTION_FB;
    result = m_xrCreatePassthroughLayerFB(m_session, &layer_info, &m_fb_passthrough_layer);
    if (XR_FAILED(result))
    {
      ERROR_LOG_FMT(OPENXR, "OpenXR: xrCreatePassthroughLayerFB failed ({}).",
                    static_cast<int>(result));
      m_xrDestroyPassthroughFB(m_fb_passthrough);
      m_fb_passthrough = XR_NULL_HANDLE;
      m_fb_passthrough_layer = XR_NULL_HANDLE;
      m_fb_passthrough_create_failed = true;
      DisablePassthrough("the OpenXR runtime rejected the passthrough layer.");
      return;
    }

    m_fb_passthrough_running = true;
    INFO_LOG_FMT(OPENXR, "OpenXR: XR_FB_passthrough feed started.");
    return;
  }

  if (m_fb_passthrough == XR_NULL_HANDLE || m_fb_passthrough_layer == XR_NULL_HANDLE)
    return;

  if (enable && !m_fb_passthrough_running)
  {
    const XrResult start_result = m_xrPassthroughStartFB(m_fb_passthrough);
    const XrResult resume_result = m_xrPassthroughLayerResumeFB(m_fb_passthrough_layer);
    m_fb_passthrough_running = XR_SUCCEEDED(start_result) && XR_SUCCEEDED(resume_result);
    if (m_fb_passthrough_running)
    {
      INFO_LOG_FMT(OPENXR, "OpenXR: XR_FB_passthrough feed resumed.");
    }
    else
    {
      WARN_LOG_FMT(OPENXR, "OpenXR: Failed to resume XR_FB_passthrough (start={} resume={}).",
                   static_cast<int>(start_result), static_cast<int>(resume_result));
      if (!m_fb_passthrough_create_failed)
      {
        m_fb_passthrough_create_failed = true;
        DisablePassthrough("the OpenXR runtime stopped passthrough support.");
      }
    }
  }
  else if (!enable && m_fb_passthrough_running)
  {
    m_xrPassthroughLayerPauseFB(m_fb_passthrough_layer);
    m_xrPassthroughPauseFB(m_fb_passthrough);
    m_fb_passthrough_running = false;
    INFO_LOG_FMT(OPENXR, "OpenXR: XR_FB_passthrough feed paused.");
  }
}

void OpenXRManager::DestroyFBPassthrough()
{
  if (m_fb_passthrough_layer != XR_NULL_HANDLE && m_xrDestroyPassthroughLayerFB != nullptr)
    m_xrDestroyPassthroughLayerFB(m_fb_passthrough_layer);
  m_fb_passthrough_layer = XR_NULL_HANDLE;

  if (m_fb_passthrough != XR_NULL_HANDLE && m_xrDestroyPassthroughFB != nullptr)
    m_xrDestroyPassthroughFB(m_fb_passthrough);
  m_fb_passthrough = XR_NULL_HANDLE;

  m_fb_passthrough_running = false;
  m_fb_passthrough_create_failed = false;
}

bool OpenXRManager::EndFrame(const std::vector<XrCompositionLayerBaseHeader*>& layers)
{
  return EndFrameDetached(m_frame_state.predictedDisplayTime, GetActiveBlendMode(),
                          m_frame_state.shouldRender == XR_TRUE, layers);
}

bool OpenXRManager::EndFrameDetached(XrTime display_time,
                                     XrEnvironmentBlendMode environment_blend_mode,
                                     bool should_render,
                                     const std::vector<XrCompositionLayerBaseHeader*>& layers,
                                     bool lock_graphics_queue,
                                     std::optional<u64> content_generation)
{
  // Keep the FB passthrough feed in sync with the Passthrough setting. Gated on a
  // registered swapchain so the controller-binding utility session never starts it.
  UpdateFBPassthrough(m_panel_passthrough.value_or(g_ActiveConfig.VRPassthroughLayerActive() &&
                                                   m_swapchain != nullptr));

  // The passthrough layer composites first (behind the game layers), replacing the black void
  // with the camera feed wherever the projection layer's alpha is 0, or around the opaque flat
  // screen quads.
  // The in-game VR menu panel composites last, over the game. Copied under its lock: this runs
  // on the pacing thread, the video thread or the Android submit worker.
  XrCompositionLayerQuad menu_layer{XR_TYPE_COMPOSITION_LAYER_QUAD};
  std::optional<XrCompositionLayerQuad> menu_handle;
  std::array<XrCompositionLayerQuad, 2> menu_beams{};
  uint32_t menu_beam_count = 0;
  bool show_menu_layer = false;
  {
    std::lock_guard lock(m_menu_layer_mutex);
    show_menu_layer = m_menu_layer_visible;
    if (show_menu_layer)
    {
      menu_layer = m_menu_layer;
      menu_handle = m_menu_handle;
      menu_beams = m_menu_beams;
      menu_beam_count = m_menu_beam_count;
    }
  }

  // The messages and statistics on the virtual screen, over the game and under the menu.
  std::array<XrCompositionLayerQuad, MAX_SCREEN_OVERLAY_QUADS> overlay_layers;
  const uint32_t overlay_layer_count =
      layers.empty() ? 0 : BuildScreenOverlayLayers(display_time, &overlay_layers);

  std::vector<XrCompositionLayerBaseHeader*> submit_layers;
  submit_layers.reserve(layers.size() + 3 + overlay_layers.size() + menu_beams.size());
  if (m_fb_passthrough_running && m_fb_passthrough_layer != XR_NULL_HANDLE)
  {
    m_fb_passthrough_composition_layer = {XR_TYPE_COMPOSITION_LAYER_PASSTHROUGH_FB};
    m_fb_passthrough_composition_layer.flags = XR_COMPOSITION_LAYER_BLEND_TEXTURE_SOURCE_ALPHA_BIT;
    m_fb_passthrough_composition_layer.space = XR_NULL_HANDLE;
    m_fb_passthrough_composition_layer.layerHandle = m_fb_passthrough_layer;
    submit_layers.push_back(
        reinterpret_cast<XrCompositionLayerBaseHeader*>(&m_fb_passthrough_composition_layer));
  }
  submit_layers.insert(submit_layers.end(), layers.begin(), layers.end());
  for (uint32_t i = 0; i < overlay_layer_count; ++i)
    submit_layers.push_back(reinterpret_cast<XrCompositionLayerBaseHeader*>(&overlay_layers[i]));
  if (show_menu_layer)
  {
    submit_layers.push_back(reinterpret_cast<XrCompositionLayerBaseHeader*>(&menu_layer));
    if (menu_handle)
      submit_layers.push_back(reinterpret_cast<XrCompositionLayerBaseHeader*>(&*menu_handle));
    // The controllers' laser beams, over the panel they point at.
    for (uint32_t i = 0; i < menu_beam_count; ++i)
      submit_layers.push_back(reinterpret_cast<XrCompositionLayerBaseHeader*>(&menu_beams[i]));
  }

  XrFrameEndInfo end_info{XR_TYPE_FRAME_END_INFO};
  end_info.displayTime = display_time;
  end_info.environmentBlendMode = environment_blend_mode;

  // Only submit layers when the runtime requests rendering; otherwise submit 0 layers
  // (this handles the VISIBLE/SYNCHRONIZED states correctly).
  if (should_render)
  {
    end_info.layerCount = static_cast<uint32_t>(submit_layers.size());
    end_info.layers = submit_layers.data();
  }

  {
    std::unique_lock<std::mutex> queue_lock;
    if (lock_graphics_queue && m_swapchain)
      queue_lock = m_swapchain->AcquireGraphicsQueueLock();
    XR_CHECK(xrEndFrame(m_session, &end_info));
  }

  // Track which swapchain generation the compositor last received (IsSwapchainGenerationRetired).
  if (should_render && !layers.empty())
  {
    const u64 generation = content_generation.value_or(m_swapchain_generation.load());
    std::lock_guard lock(m_generation_mutex);
    if (generation > m_last_submitted_generation)
    {
      m_last_submitted_generation = generation;
      m_end_frames_with_generation = 0;
    }
    else if (generation == m_last_submitted_generation)
    {
      ++m_end_frames_with_generation;
    }
  }
  return true;
}

bool OpenXRManager::LocateViews()
{
  // Runs on the video/emu thread. With the pacing thread active, m_frame_state belongs
  // to that thread — use the cross-thread snapshot instead, one display period ahead
  // (the frame being rendered now will reach the compositor no earlier than that).
  const XrTime snapshot_time = m_predicted_display_time_snapshot.load(std::memory_order_acquire);
  if (snapshot_time == 0)
    return false;  // No xrWaitFrame yet this session.
  const XrTime display_time =
      IsFrameThreadActive() ?
          snapshot_time + m_predicted_display_period_snapshot.load(std::memory_order_acquire) :
          snapshot_time;

  XrViewLocateInfo locate_info{XR_TYPE_VIEW_LOCATE_INFO};
  locate_info.viewConfigurationType = XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO;
  locate_info.displayTime = display_time;
  locate_info.space = m_reference_space;

  XrViewState view_state{XR_TYPE_VIEW_STATE};
  uint32_t view_count = static_cast<uint32_t>(m_views.size());
  m_views.fill({XR_TYPE_VIEW});

  XR_CHECK(xrLocateViews(m_session, &locate_info, &view_state,
                          view_count, &view_count, m_views.data()));
  m_view_state_flags = view_state.viewStateFlags;

  // An untracked headset keeps its last tracked pose (TrackedViews).
  const bool position_valid =
      m_tracked_views.Update(m_views.data(), view_count, view_state.viewStateFlags);
  m_eye_views = m_tracked_views.GetViews();
  m_views_located = true;
  ApplyAgentHeadPose();
  ++m_pose_generation;
  {
    std::lock_guard lock(m_input_head_pose_mutex);
    m_input_head_pose = m_eye_views[0].pose;
    m_input_head_center.orientation = m_eye_views[0].pose.orientation;
    m_input_head_center.position = {
        0.5f * (m_eye_views[0].pose.position.x + m_eye_views[1].pose.position.x),
        0.5f * (m_eye_views[0].pose.position.y + m_eye_views[1].pose.position.y),
        0.5f * (m_eye_views[0].pose.position.z + m_eye_views[1].pose.position.z)};
    // Each eye relative to the left eye's orientation (the head's in the input snapshot):
    // conjugate(q0) * qi.
    const XrQuaternionf& q0 = m_eye_views[0].pose.orientation;
    for (size_t i = 0; i < m_input_eye_views.size(); ++i)
    {
      const XrQuaternionf& q = m_eye_views[i].pose.orientation;
      const XrFovf& fov = m_eye_views[i].fov;
      Common::VR::OpenXREyeViewState& eye = m_input_eye_views[i];
      eye.valid = m_tracked_views.HasOrientation() && fov.angleRight > fov.angleLeft &&
                  fov.angleUp > fov.angleDown;
      eye.angle_left = fov.angleLeft;
      eye.angle_right = fov.angleRight;
      eye.angle_up = fov.angleUp;
      eye.angle_down = fov.angleDown;
      eye.orientation = {q0.w * q.x - q0.x * q.w - q0.y * q.z + q0.z * q.y,
                         q0.w * q.y + q0.x * q.z - q0.y * q.w - q0.z * q.x,
                         q0.w * q.z - q0.x * q.y + q0.y * q.x - q0.z * q.w,
                         q0.w * q.w + q0.x * q.x + q0.y * q.y + q0.z * q.z};
    }
  }

  // Diagnostic: log raw xrLocateViews output every ~2 seconds.  We want to know if the
  // OpenXR runtime is actually returning different positions per eye (real IPD) or if
  // it's collapsing both eyes to the same point.  Real IPD ~ 0.060-0.070 m for adults.
  if (view_count >= 2)
  {
    static int s_locate_views_log_counter = 0;
    if ((s_locate_views_log_counter++ % 180) == 0)
    {
      const XrVector3f& p0 = m_views[0].pose.position;
      const XrVector3f& p1 = m_views[1].pose.position;
      const XrQuaternionf& o0 = m_views[0].pose.orientation;
      const XrQuaternionf& o1 = m_views[1].pose.orientation;
      const float dx = p1.x - p0.x;
      const float dy = p1.y - p0.y;
      const float dz = p1.z - p0.z;
      const float ipd = std::sqrt(dx * dx + dy * dy + dz * dz);
      const XrFovf& f0 = m_views[0].fov;
      const XrFovf& f1 = m_views[1].fov;
      INFO_LOG_FMT(
          OPENXR,
          "VR_IPD_DBG: view_flags=0x{:x} | L_pos=({:.5f},{:.5f},{:.5f}) "
          "R_pos=({:.5f},{:.5f},{:.5f}) delta=({:.5f},{:.5f},{:.5f}) ipd={:.5f} m | "
          "L_quat=({:.4f},{:.4f},{:.4f},{:.4f}) R_quat=({:.4f},{:.4f},{:.4f},{:.4f}) | "
          "L_fov(L={:.4f},R={:.4f},U={:.4f},D={:.4f}) "
          "R_fov(L={:.4f},R={:.4f},U={:.4f},D={:.4f})",
          static_cast<uint32_t>(view_state.viewStateFlags),
          p0.x, p0.y, p0.z, p1.x, p1.y, p1.z, dx, dy, dz, ipd,
          o0.x, o0.y, o0.z, o0.w, o1.x, o1.y, o1.z, o1.w,
          f0.angleLeft, f0.angleRight, f0.angleUp, f0.angleDown,
          f1.angleLeft, f1.angleRight, f1.angleUp, f1.angleDown);
    }
  }

  // Seed the render/submit pose snapshots on the very first locate so SubmitFrame has
  // a valid pose even before any VR draw has refreshed the GS cache.
  if (m_rendered_eye_views[0].pose.orientation.w == 0.0f &&
      m_rendered_eye_views[0].pose.orientation.x == 0.0f &&
      m_rendered_eye_views[0].pose.orientation.y == 0.0f &&
      m_rendered_eye_views[0].pose.orientation.z == 0.0f)
  {
    RecordRenderedEyeViews();
  }

  // A recenter waits for a tracked position: the home position came from an undefined one.
  if (position_valid && m_recenter_requested.exchange(false, std::memory_order_acq_rel))
  {
    m_home_position.x = 0.5f * (m_eye_views[0].pose.position.x + m_eye_views[1].pose.position.x);
    m_home_position.y = 0.5f * (m_eye_views[0].pose.position.y + m_eye_views[1].pose.position.y);
    m_home_position.z = 0.5f * (m_eye_views[0].pose.position.z + m_eye_views[1].pose.position.z);
    m_home_set = true;
    ++m_recenter_generation;
    // Re-place the flat panel in front of the newly recentered head pose.
    ResetFlatScreenAnchor();
    INFO_LOG_FMT(OPENXR, "OpenXR: Recentered home position to ({:.4f},{:.4f},{:.4f})",
                 m_home_position.x, m_home_position.y, m_home_position.z);
  }

  PublishAimMapping();
  return true;
}

void OpenXRManager::RequestRecenter()
{
  m_recenter_requested.store(true, std::memory_order_release);
}

void OpenXRManager::SetAgentLookOffset(float yaw_deg, float pitch_deg, float roll_deg)
{
  m_agent_look_yaw_deg.store(yaw_deg, std::memory_order_relaxed);
  m_agent_look_pitch_deg.store(pitch_deg, std::memory_order_relaxed);
  m_agent_look_roll_deg.store(roll_deg, std::memory_order_relaxed);
}

std::array<float, 3> OpenXRManager::GetAgentLookOffset() const
{
  return {m_agent_look_yaw_deg.load(std::memory_order_relaxed),
          m_agent_look_pitch_deg.load(std::memory_order_relaxed),
          m_agent_look_roll_deg.load(std::memory_order_relaxed)};
}

void OpenXRManager::SetAgentPose(AgentPoseTarget target, std::optional<AgentPose> pose)
{
  std::lock_guard lock(m_agent_pose_mutex);
  m_agent_poses[static_cast<size_t>(target)] = pose;
  m_agent_poses_active.store(
      std::ranges::any_of(m_agent_poses, [](const auto& p) { return p.has_value(); }),
      std::memory_order_release);
}

std::optional<OpenXRManager::AgentPose> OpenXRManager::GetAgentPose(AgentPoseTarget target) const
{
  std::lock_guard lock(m_agent_pose_mutex);
  return m_agent_poses[static_cast<size_t>(target)];
}

void OpenXRManager::SetAgentControls(size_t hand, std::optional<AgentControls> controls)
{
  std::lock_guard lock(m_agent_pose_mutex);
  m_agent_controls[hand] = controls;
  m_agent_controls_active.store(m_agent_controls[0].has_value() || m_agent_controls[1].has_value(),
                                std::memory_order_release);
}

std::optional<OpenXRManager::AgentControls> OpenXRManager::GetAgentControls(size_t hand) const
{
  if (!m_agent_controls_active.load(std::memory_order_acquire))
    return std::nullopt;
  std::lock_guard lock(m_agent_pose_mutex);
  return m_agent_controls[hand];
}

namespace
{
// Yaw (positive turns right, about +Y), then pitch (positive looks up, about +X), then roll:
// Ry(-yaw) * Rx(pitch) * Rz(roll), as the look offset.
XrQuaternionf AgentRotation(const OpenXRManager::AgentPose& pose)
{
  constexpr float HALF_DEG_TO_RAD = 0.5f * 0.01745329252f;
  const float y = -pose.yaw_deg * HALF_DEG_TO_RAD;
  const float p = pose.pitch_deg * HALF_DEG_TO_RAD;
  const float r = pose.roll_deg * HALF_DEG_TO_RAD;
  const XrQuaternionf yaw = {0.0f, std::sin(y), 0.0f, std::cos(y)};
  const XrQuaternionf pitch = {std::sin(p), 0.0f, 0.0f, std::cos(p)};
  const XrQuaternionf roll = {0.0f, 0.0f, std::sin(r), std::cos(r)};
  return MultiplyQuaternions(MultiplyQuaternions(yaw, pitch), roll);
}

// The Lean Back Angle in radians, 0 when off. The eyes turn down by it (ComputeEyeRigsFrom), so
// the game's forward, the virtual screen and the flat panel stand that much higher in the room.
float LeanBackRadians()
{
  constexpr float DEG_TO_RAD = 0.01745329252f;
  return g_ActiveConfig.vr_enable_lean_back_angle ? g_ActiveConfig.vr_lean_back_angle * DEG_TO_RAD :
                                                    0.0f;
}
}  // namespace

void OpenXRManager::ApplyAgentHeadPose()
{
  ApplyAgentHeadPoseTo(m_eye_views);
}

void OpenXRManager::ApplyAgentHeadPoseTo(std::array<XREyeView, 2>& views) const
{
  if (!m_agent_poses_active.load(std::memory_order_acquire))
    return;
  const std::optional<AgentPose> head = GetAgentPose(AgentPoseTarget::Head);
  if (!head)
    return;

  // The tracked head: the eyes' centre and the left eye's orientation, or no rotation and a
  // 64 mm IPD when nothing is tracked. The eyes keep their offsets and rotations from it.
  const XrPosef left = views[0].pose;
  const XrPosef right = views[1].pose;
  const bool tracked = !IsZeroQuaternion(left.orientation);
  const XrQuaternionf tracked_rotation =
      tracked ? left.orientation : XrQuaternionf{0.0f, 0.0f, 0.0f, 1.0f};
  const XrVector3f center = {0.5f * (left.position.x + right.position.x),
                             0.5f * (left.position.y + right.position.y),
                             0.5f * (left.position.z + right.position.z)};
  const XrQuaternionf inverse = {-tracked_rotation.x, -tracked_rotation.y, -tracked_rotation.z,
                                 tracked_rotation.w};
  const XrQuaternionf rotation = AgentRotation(*head);
  const XrVector3f home = m_home_set ? m_home_position : center;
  const XrVector3f head_position = {home.x + head->position[0], home.y + head->position[1],
                                    home.z + head->position[2]};
  for (size_t eye = 0; eye < 2; ++eye)
  {
    XrPosef& pose = views[eye].pose;
    const XrVector3f offset =
        tracked ? RotateVector(inverse, {pose.position.x - center.x, pose.position.y - center.y,
                                         pose.position.z - center.z}) :
                  XrVector3f{eye == 0 ? -0.032f : 0.032f, 0.0f, 0.0f};
    const XrQuaternionf eye_rotation = tracked ? MultiplyQuaternions(inverse, pose.orientation) :
                                                 XrQuaternionf{0.0f, 0.0f, 0.0f, 1.0f};
    const XrVector3f turned = RotateVector(rotation, offset);
    pose.position = {head_position.x + turned.x, head_position.y + turned.y,
                     head_position.z + turned.z};
    pose.orientation = MultiplyQuaternions(rotation, eye_rotation);
  }
}

std::optional<XrPosef> OpenXRManager::GetAgentHandPose(size_t hand) const
{
  if (!m_agent_poses_active.load(std::memory_order_acquire))
    return std::nullopt;
  const std::optional<AgentPose> pose =
      GetAgentPose(hand == 0 ? AgentPoseTarget::LeftHand : AgentPoseTarget::RightHand);
  if (!pose)
    return std::nullopt;
  XrPosef head;
  {
    std::lock_guard lock(m_input_head_pose_mutex);
    head = m_input_head_center;
  }
  if (IsZeroQuaternion(head.orientation))
    head.orientation = {0.0f, 0.0f, 0.0f, 1.0f};
  const XrVector3f offset =
      RotateVector(head.orientation, {pose->position[0], pose->position[1], pose->position[2]});
  XrPosef result;
  result.orientation = MultiplyQuaternions(head.orientation, AgentRotation(*pose));
  result.position = {head.position.x + offset.x, head.position.y + offset.y,
                     head.position.z + offset.z};
  return result;
}

void OpenXRManager::ResetFlatScreenAnchor()
{
  std::lock_guard lock(m_flat_screen_anchor_mutex);
  m_flat_screen_anchor.reset();
}

XrPosef OpenXRManager::GetVirtualScreenPose(float camera_pitch) const
{
  // The virtual screen is centred vr_screen_distance in front of the origin of its view space,
  // facing back (GeometryShaderManager's vr_screen). That space has its origin at the home
  // position and the reference space's axes, without the game camera's Height and Forward, and
  // the eyes are turned down in it by the Lean Back Angle (ComputeEyeRigsFrom): a point V of it
  // shows at eye + Rx(lean) (V - eye_in_view), where eye_in_view is the eye relative to the home
  // position, after a tracking mode that pins the head. With the game camera's pitch removed, the
  // game's view space is that one turned up by the pitch around the origin: V = Rx(pitch) (0, 0,
  // -distance).
  const std::array<XREyeView, 2> adjusted = GetTrackingAdjustedEyeViews();
  XrVector3f eye{};
  XrVector3f eye_in_view{};
  for (u32 i = 0; i < 2; ++i)
  {
    eye.x += 0.5f * m_eye_views[i].pose.position.x;
    eye.y += 0.5f * m_eye_views[i].pose.position.y;
    eye.z += 0.5f * m_eye_views[i].pose.position.z;
    eye_in_view.x += 0.5f * (adjusted[i].pose.position.x - m_home_position.x);
    eye_in_view.y += 0.5f * (adjusted[i].pose.position.y - m_home_position.y);
    eye_in_view.z += 0.5f * (adjusted[i].pose.position.z - m_home_position.z);
  }
  const float lean = LeanBackRadians();
  const float cos_lean = std::cos(lean), sin_lean = std::sin(lean);
  const float distance = g_ActiveConfig.vr_screen_distance;
  const float to_y = distance * std::sin(camera_pitch) - eye_in_view.y;
  const float to_z = -distance * std::cos(camera_pitch) - eye_in_view.z;
  const float half_turn = 0.5f * (lean + camera_pitch);
  XrPosef pose;
  pose.orientation = {std::sin(half_turn), 0.0f, 0.0f, std::cos(half_turn)};
  pose.position = {eye.x - eye_in_view.x, eye.y + cos_lean * to_y - sin_lean * to_z,
                   eye.z + sin_lean * to_y + cos_lean * to_z};
  return pose;
}

XrPosef OpenXRManager::GetFlatScreenPose() const
{
  // A VR stereo session shows the frames a game composes in RAM on the panel (Presenter): they
  // go where the virtual screen shows the game's 2D.
  if (g_ActiveConfig.stereo_mode == StereoMode::OpenXR)
    return GetVirtualScreenPose();

  const float distance = g_ActiveConfig.vr_screen_distance;

  // Head center and yaw-only heading, so the panel sits in front of the user, upright (no roll)
  // and level, matching PPSSPP's flat-screen placement; the Lean Back Angle raises it around the
  // head and tilts it to face the head, as it does the virtual screen. Only the anchor is cached:
  // the distance and the lean apply on every call so the settings change live.
  std::lock_guard lock(m_flat_screen_anchor_mutex);
  if (!m_flat_screen_anchor)
  {
    // Fall back to a world-origin panel until xrLocateViews produced a valid pose; don't
    // anchor to that.
    m_flat_screen_anchor =
        PanelMath::HeadYawAnchor(m_eye_views[0].pose, m_eye_views[1].pose);
    if (!m_flat_screen_anchor)
      return {{0.f, 0.f, 0.f, 1.f}, {0.f, 0.f, -distance}};
  }
  return PanelMath::PoseInFront(*m_flat_screen_anchor, distance, 0.0f, LeanBackRadians());
}

std::optional<XrPosef> OpenXRManager::GetAnchoredFlatScreenPose(float distance,
                                                                float lean_back) const
{
  std::lock_guard lock(m_flat_screen_anchor_mutex);
  if (!m_flat_screen_anchor)
    return std::nullopt;
  return PanelMath::PoseInFront(*m_flat_screen_anchor, distance, 0.0f, lean_back);
}

void OpenXRManager::SetFlatScreenAspect(float aspect)
{
  const float previous = m_flat_screen_aspect.exchange(aspect, std::memory_order_relaxed);
  if (std::abs(previous - aspect) > 0.005f)
    INFO_LOG_FMT(OPENXR, "OpenXR: Flat screen aspect ratio {:.3f} (was {:.3f}).", aspect, previous);
}

bool OpenXRManager::SubmitFlatQuadFrame(const FlatQuadSource& left,
                                        const std::optional<FlatQuadSource>& right)
{
  const auto valid = [](const FlatQuadSource& source) {
    return source.swapchain != XR_NULL_HANDLE && source.width != 0 && source.height != 0;
  };
  // Nothing to show until the panel images of the current swapchain generation were rendered
  // once (session start, or a switch from VR stereo): with the pacing thread the last content
  // stays up, the legacy flow ends the frame empty.
  if (!valid(left) || m_flat_rendered_generation != m_swapchain_generation.load())
    return IsFrameThreadActive() ? true : EndFrame({});
  // A right image that can't be shown leaves a single quad both eyes see.
  const bool stereo = right.has_value() && valid(*right);

  const float height_m = g_ActiveConfig.vr_screen_size;
  const float panel_aspect = m_flat_screen_aspect.load(std::memory_order_relaxed);
  const float aspect =
      panel_aspect > 0.f ? panel_aspect : static_cast<float>(left.width) / left.height;
  const XrPosef pose = GetFlatScreenPose();

  const auto build_quad = [&](XrCompositionLayerQuad* quad, const FlatQuadSource& source,
                              XrEyeVisibility eye_visibility) {
    *quad = {XR_TYPE_COMPOSITION_LAYER_QUAD};
    quad->layerFlags = 0;
    quad->space = m_reference_space;
    quad->eyeVisibility = eye_visibility;
    quad->pose = pose;
    quad->size = {height_m * aspect, height_m};
    quad->subImage.swapchain = source.swapchain;
    quad->subImage.imageArrayIndex = 0;
    quad->subImage.imageRect.offset = {0, 0};
    quad->subImage.imageRect.extent = {static_cast<int32_t>(source.width),
                                       static_cast<int32_t>(source.height)};
  };

  uint32_t quad_count = 1;
  if (stereo)
  {
    // Same pose and size for both eyes: the picture's own parallax (Dolphin's stereoscopy)
    // gives the depth inside the panel.
    build_quad(&m_flat_quad_layers[0], left, XR_EYE_VISIBILITY_LEFT);
    build_quad(&m_flat_quad_layers[1], *right, XR_EYE_VISIBILITY_RIGHT);
    quad_count = 2;
  }
  else
  {
    build_quad(&m_flat_quad_layers[0], left, XR_EYE_VISIBILITY_BOTH);
  }

  if (IsFrameThreadActive())
  {
    PublishQuadFrame(m_flat_quad_layers, quad_count);
    return true;
  }

  std::vector<XrCompositionLayerBaseHeader*> layers;
  for (uint32_t i = 0; i < quad_count; ++i)
    layers.push_back(reinterpret_cast<XrCompositionLayerBaseHeader*>(&m_flat_quad_layers[i]));
  return EndFrame(layers);
}

bool IOpenXRSwapchain::AcquireExtraSwapchainImage(XrSwapchain swapchain, uint32_t* out_index,
                                                  const char* what)
{
  if (swapchain == XR_NULL_HANDLE)
    return false;

  XrSwapchainImageAcquireInfo acquire_info{XR_TYPE_SWAPCHAIN_IMAGE_ACQUIRE_INFO};
  XrResult result = XR_SUCCESS;
  {
    auto queue_lock = AcquireGraphicsQueueLock();
    result = xrAcquireSwapchainImage(swapchain, &acquire_info, out_index);
  }
  if (XR_FAILED(result))
  {
    ERROR_LOG_FMT(OPENXR, "OpenXR: xrAcquireSwapchainImage failed for {} ({}).", what,
                  static_cast<int>(result));
    return false;
  }

  XrSwapchainImageWaitInfo wait_info{XR_TYPE_SWAPCHAIN_IMAGE_WAIT_INFO};
  wait_info.timeout = XR_INFINITE_DURATION;
  result = xrWaitSwapchainImage(swapchain, &wait_info);
  if (XR_FAILED(result))
  {
    ERROR_LOG_FMT(OPENXR, "OpenXR: xrWaitSwapchainImage failed for {} ({}).", what,
                  static_cast<int>(result));
    ReleaseExtraSwapchainImage(swapchain, what);
    return false;
  }
  return true;
}

bool IOpenXRSwapchain::ReleaseExtraSwapchainImage(XrSwapchain swapchain, const char* what)
{
  XrSwapchainImageReleaseInfo release_info{XR_TYPE_SWAPCHAIN_IMAGE_RELEASE_INFO};
  XrResult result = XR_SUCCESS;
  {
    auto queue_lock = AcquireGraphicsQueueLock();
    result = xrReleaseSwapchainImage(swapchain, &release_info);
  }
  if (XR_FAILED(result))
  {
    WARN_LOG_FMT(OPENXR, "OpenXR: xrReleaseSwapchainImage failed for {} ({}).", what,
                 static_cast<int>(result));
    return false;
  }
  return true;
}

bool IOpenXRSwapchain::SubmitFlatFrame(bool stereo)
{
  if (!g_openxr)
    return false;
  std::optional<FlatQuadSource> right;
  if (stereo)
    right = GetFlatQuadSource(1);
  return g_openxr->SubmitFlatQuadFrame(GetFlatQuadSource(0), right);
}

void OpenXRManager::RecordRenderedEyeViews()
{
  m_rendered_eye_views = GetTrackingAdjustedEyeViews();
  if (g_ActiveConfig.vr_tracking_mode == OpenXRTrackingMode::None)
    m_submitted_eye_views = m_eye_views;
  else
    m_submitted_eye_views = m_rendered_eye_views;
}

void OpenXRManager::StampXFBPose(uint32_t xfb_addr)
{
  // Runs at the XFB copy in FIFO order: the just-copied XFB is the completed frame,
  // and m_submitted_eye_views still holds the pose its draws used — the next frame's
  // first draw (RecordRenderedEyeViews via the GS cache refresh) is what overwrites it.
  XFBPoseStamp* slot = nullptr;
  for (auto& stamp : m_xfb_pose_stamps)
  {
    if (stamp.serial != 0 && stamp.xfb_addr == xfb_addr)
    {
      slot = &stamp;
      break;
    }
  }
  if (!slot)
  {
    slot = &m_xfb_pose_stamps[m_xfb_pose_stamp_next];
    m_xfb_pose_stamp_next = (m_xfb_pose_stamp_next + 1) % m_xfb_pose_stamps.size();
  }
  slot->xfb_addr = xfb_addr;
  slot->serial = ++m_xfb_pose_stamp_serial;
  slot->views = m_submitted_eye_views;
}

void OpenXRManager::SelectPresentPoseForXFB(uint32_t xfb_addr)
{
  // Exact address match first: a VI duplicate present of an older XFB must keep that
  // XFB's own pose even after a newer copy stamped a different buffer. Fall back to
  // the newest stamp (stitched hybrid XFBs can present an address no single copy
  // used); with no stamps at all GetPresentEyeViews falls through to the live
  // snapshot, which is the pre-stamping behavior.
  const XFBPoseStamp* match = nullptr;
  const XFBPoseStamp* newest = nullptr;
  for (const auto& stamp : m_xfb_pose_stamps)
  {
    if (stamp.serial == 0)
      continue;
    if (stamp.xfb_addr == xfb_addr)
      match = &stamp;
    if (!newest || stamp.serial > newest->serial)
      newest = &stamp;
  }
  if (!match)
    match = newest;
  if (match)
  {
    m_present_eye_views = match->views;
    m_present_eye_views_valid = true;
  }
}

void OpenXRManager::EnsureHomePositionFromCurrentViews() const
{
  if (m_home_set)
    return;

  const float center_x = 0.5f * (m_eye_views[0].pose.position.x + m_eye_views[1].pose.position.x);
  const float center_y = 0.5f * (m_eye_views[0].pose.position.y + m_eye_views[1].pose.position.y);
  const float center_z = 0.5f * (m_eye_views[0].pose.position.z + m_eye_views[1].pose.position.z);

  switch (g_ActiveConfig.vr_reference_space_mode)
  {
  case OpenXRReferenceSpaceMode::Stage:
    // In play-space center mode, Dolphin's VR origin follows the OpenXR reference-space origin.
    // With STAGE space this is the runtime's play area center; with fallback LOCAL space it is
    // the runtime-provided local origin.
    m_home_position = {0.f, 0.f, 0.f};
    m_home_set = true;
    INFO_LOG_FMT(OPENXR, "OpenXR: Home position set to reference-space origin ({})",
                 ReferenceSpaceTypeName(m_reference_space_type));
    return;

  case OpenXRReferenceSpaceMode::StageHeight:
    if (!m_session_focused || (m_view_state_flags & XR_VIEW_STATE_POSITION_VALID_BIT) == 0 ||
        (m_reference_space_type == XR_REFERENCE_SPACE_TYPE_STAGE && std::fabs(center_y) < 0.05f))
    {
      return;
    }
    m_home_position = {0.f, center_y, 0.f};
    m_home_set = true;
    INFO_LOG_FMT(OPENXR,
                 "OpenXR: Home position set to reference-space origin with headset height "
                 "({:.4f}) ({})",
                 m_home_position.y, ReferenceSpaceTypeName(m_reference_space_type));
    return;

  case OpenXRReferenceSpaceMode::Local:
    break;
  }

  if (!m_session_focused || (m_view_state_flags & XR_VIEW_STATE_POSITION_VALID_BIT) == 0)
    return;

  m_home_position = {center_x, center_y, center_z};
  m_home_set = true;
  INFO_LOG_FMT(OPENXR, "OpenXR: Home position set to initial headset position ({:.4f},{:.4f},{:.4f})",
               m_home_position.x, m_home_position.y, m_home_position.z);
}

std::array<XREyeView, 2> OpenXRManager::GetTrackingAdjustedEyeViews() const
{
  EnsureHomePositionFromCurrentViews();
  return AdjustViewsForTracking(m_eye_views, g_ActiveConfig.vr_tracking_mode, m_home_position);
}

std::array<XREyeView, 2>
OpenXRManager::AdjustViewsForTracking(const std::array<XREyeView, 2>& views,
                                      OpenXRTrackingMode mode, const XrVector3f& home_position)
{
  std::array<XREyeView, 2> eye_views = views;
  if (mode == OpenXRTrackingMode::Full6DoF)
    return eye_views;

  const float center_x = 0.5f * (views[0].pose.position.x + views[1].pose.position.x);
  const float center_y = 0.5f * (views[0].pose.position.y + views[1].pose.position.y);
  const float center_z = 0.5f * (views[0].pose.position.z + views[1].pose.position.z);

  if (mode == OpenXRTrackingMode::Rotation3DoF)
  {
    for (uint32_t eye = 0; eye < 2; ++eye)
    {
      eye_views[eye].pose.position.x = home_position.x + (views[eye].pose.position.x - center_x);
      eye_views[eye].pose.position.y = home_position.y + (views[eye].pose.position.y - center_y);
      eye_views[eye].pose.position.z = home_position.z + (views[eye].pose.position.z - center_z);
    }
    return eye_views;
  }

  const float dx = views[1].pose.position.x - views[0].pose.position.x;
  const float dy = views[1].pose.position.y - views[0].pose.position.y;
  const float dz = views[1].pose.position.z - views[0].pose.position.z;
  const float half_ipd = 0.5f * std::sqrt(dx * dx + dy * dy + dz * dz);

  eye_views[0].pose.orientation = {0.0f, 0.0f, 0.0f, 1.0f};
  eye_views[1].pose.orientation = {0.0f, 0.0f, 0.0f, 1.0f};
  eye_views[0].pose.position = {home_position.x - half_ipd, home_position.y, home_position.z};
  eye_views[1].pose.position = {home_position.x + half_ipd, home_position.y, home_position.z};
  return eye_views;
}

OpenXRManager::ReplayViews
OpenXRManager::PrepareReplayViews(const std::array<XREyeView, 2>& raw) const
{
  ReplayViews views;
  std::array<XREyeView, 2> located = raw;
  ApplyAgentHeadPoseTo(located);
  views.rendered =
      AdjustViewsForTracking(located, g_ActiveConfig.vr_tracking_mode, m_home_position);
  views.submitted =
      g_ActiveConfig.vr_tracking_mode == OpenXRTrackingMode::None ? located : views.rendered;
  return views;
}

namespace
{
constexpr std::array<float, 9> CAMERA_ANCHOR_IDENTITY{1.0f, 0.0f, 0.0f, 0.0f, 1.0f,
                                                      0.0f, 0.0f, 0.0f, 1.0f};

// Rebuild a right-handed orthonormal basis from the columns of a row-major 3x3
// (Gram-Schmidt via cross products, X column authoritative). Removes the element
// matrix's scale and repairs drift from per-entry smoothing. Returns false and
// leaves the matrix untouched when a column is degenerate.
bool OrthonormalizeAnchorRotation(std::array<float, 9>& m)
{
  float xx = m[0], xy = m[3], xz = m[6];
  const float yx = m[1], yy = m[4], yz = m[7];
  const float x_len = std::sqrt(xx * xx + xy * xy + xz * xz);
  if (x_len < 1e-5f)
    return false;
  xx /= x_len;
  xy /= x_len;
  xz /= x_len;
  // z = x cross y, then y = z cross x.
  float zx = xy * yz - xz * yy;
  float zy = xz * yx - xx * yz;
  float zz = xx * yy - xy * yx;
  const float z_len = std::sqrt(zx * zx + zy * zy + zz * zz);
  if (z_len < 1e-5f)
    return false;
  zx /= z_len;
  zy /= z_len;
  zz /= z_len;
  const float nyx = zy * xz - zz * xy;
  const float nyy = zz * xx - zx * xz;
  const float nyz = zx * xy - zy * xx;
  m = {xx, nyx, zx, xy, nyy, zy, xz, nyz, zz};
  return true;
}
}  // namespace

void OpenXRManager::SetPendingCameraAnchor(float x, float y, float z,
                                           const std::array<float, 9>& rotation,
                                           float units_per_meter)
{
  // First anchor draw of the frame wins; later matches (e.g. a second character
  // sharing the element signature) are ignored for determinism.
  if (m_camera_anchor_pending_valid)
    return;
  m_camera_anchor_pending_valid = true;
  m_camera_anchor_pending = {x, y, z};
  m_camera_anchor_pending_rotation = rotation;
  m_camera_anchor_pending_upm = units_per_meter > 0.0f ? units_per_meter : 0.0f;
}

float OpenXRManager::GetEffectiveUnitsPerMeter() const
{
  return m_camera_anchor_upm > 0.0f ? m_camera_anchor_upm : g_ActiveConfig.vr_units_per_meter;
}

void OpenXRManager::CommitCameraAnchorFrame()
{
  // The input thread maps the controllers by the anchor this commits.
  Common::ScopeGuard publish{[this] { PublishAimMapping(); }};
  // Frames the last target survives without a matching draw before the camera
  // glides back to the default position (rides out transient culling).
  constexpr int HOLD_FRAMES = 15;

  // The bone hide lasts the frame it was latched for.
  m_camera_anchor_hide.hide_radius = 0.0f;
  // The frame was drawn from a VR patch's anchor, already latched as the current one: it wins
  // over an anchor draw of the same frame, and there is nothing to blend.
  if (m_camera_anchor_from_source)
  {
    m_camera_anchor_from_source = false;
    m_camera_anchor_pending_valid = false;
    return;
  }

  // No anchor draw this frame and the camera back at rest (the end state of a return glide):
  // nothing to blend.
  if (!m_camera_anchor_pending_valid && !m_camera_anchor_has_target &&
      !m_camera_anchor_rotation_active && m_camera_anchor_upm <= 0.0f &&
      m_camera_anchor_position == std::array<float, 3>{})
  {
    return;
  }

  if (m_camera_anchor_pending_valid)
  {
    m_camera_anchor_target = m_camera_anchor_pending;
    m_camera_anchor_target_rotation = m_camera_anchor_pending_rotation;
    if (!OrthonormalizeAnchorRotation(m_camera_anchor_target_rotation))
      m_camera_anchor_target_rotation = CAMERA_ANCHOR_IDENTITY;
    m_camera_anchor_target_upm = m_camera_anchor_pending_upm;
    m_camera_anchor_has_target = true;
    m_camera_anchor_missing_frames = 0;
  }
  else if (m_camera_anchor_has_target && ++m_camera_anchor_missing_frames > HOLD_FRAMES)
  {
    m_camera_anchor_has_target = false;
    m_camera_anchor_target = {};
    m_camera_anchor_target_rotation = CAMERA_ANCHOR_IDENTITY;
    m_camera_anchor_target_upm = 0.0f;
  }
  m_camera_anchor_pending_valid = false;

  // Exponential smoothing: fraction of the previous position kept each frame
  // (0 = hard lock to the element, which transmits every animation bob to the head).
  const float k = std::clamp(g_ActiveConfig.vr_camera_anchor_smoothing, 0.0f, 0.95f);
  for (size_t i = 0; i < 3; ++i)
  {
    m_camera_anchor_position[i] =
        k * m_camera_anchor_position[i] + (1.0f - k) * m_camera_anchor_target[i];
  }

  // Rotation: per-entry blend toward the target, then re-orthonormalize. For the small
  // per-frame deltas smoothing produces this behaves like a quaternion nlerp; if the
  // blend passes through a degenerate configuration (target ~180 degrees away), snap.
  for (size_t i = 0; i < 9; ++i)
  {
    m_camera_anchor_rotation[i] =
        k * m_camera_anchor_rotation[i] + (1.0f - k) * m_camera_anchor_target_rotation[i];
  }
  if (!OrthonormalizeAnchorRotation(m_camera_anchor_rotation))
    m_camera_anchor_rotation = m_camera_anchor_target_rotation;

  // World scale: glide toward the anchor's own scale while engaged, and back to the global
  // setting on release. Once it lands back on the global value the scale disengages entirely
  // (m_camera_anchor_upm = 0) so the global slider stays immediate when no anchor scale is set.
  const float global_upm = std::max(g_ActiveConfig.vr_units_per_meter, 0.0001f);
  if (m_camera_anchor_target_upm > 0.0f)
  {
    if (m_camera_anchor_upm <= 0.0f)
      m_camera_anchor_upm = global_upm;  // engage from the scale currently on screen
    m_camera_anchor_upm = k * m_camera_anchor_upm + (1.0f - k) * m_camera_anchor_target_upm;
  }
  else if (m_camera_anchor_upm > 0.0f)
  {
    m_camera_anchor_upm = k * m_camera_anchor_upm + (1.0f - k) * global_upm;
    if (std::abs(m_camera_anchor_upm - global_upm) <= 0.001f * global_upm)
      m_camera_anchor_upm = 0.0f;
  }

  bool rotation_active = false;
  for (size_t i = 0; i < 9; ++i)
  {
    if (std::abs(m_camera_anchor_rotation[i] - CAMERA_ANCHOR_IDENTITY[i]) > 1e-4f)
    {
      rotation_active = true;
      break;
    }
  }
  m_camera_anchor_rotation_active = rotation_active;

  if (!m_camera_anchor_has_target)
  {
    // Snap the tail of the return glide so a released anchor leaves exactly zero offset.
    const float d2 = m_camera_anchor_position[0] * m_camera_anchor_position[0] +
                     m_camera_anchor_position[1] * m_camera_anchor_position[1] +
                     m_camera_anchor_position[2] * m_camera_anchor_position[2];
    if (d2 < 1e-6f)
      m_camera_anchor_position = {};
    if (!rotation_active)
      m_camera_anchor_rotation = CAMERA_ANCHOR_IDENTITY;
  }

  // An engaged or gliding anchor moves the game-camera rig every frame.
  if (IsCameraAnchorEngaged())
    ++m_pose_generation;
}

// The frame pair recorded before the command being decoded (CameraAnchorMath::FramePairs), read
// from the ring in the game's memory. Video thread.
static std::optional<CameraAnchorMath::FramePair>
FramePairOfThisFrame(const CameraAnchorMath::FramePairs& pairs)
{
  auto& system = Core::System::GetInstance();
  const u32 entries = std::min(pairs.entries, CameraAnchorMath::MAX_FRAME_PAIRS);
  const u8* ring = system.GetMemory().GetPointerForRange(
      pairs.ring_address, entries * CameraAnchorMath::FRAME_PAIR_SIZE);
  if (!ring || entries == 0)
    return std::nullopt;
  std::array<CameraAnchorMath::FramePair, CameraAnchorMath::MAX_FRAME_PAIRS> decoded;
  size_t count = 0;
  for (u32 e = 0; e < entries; ++e)
  {
    std::array<u32, CameraAnchorMath::FRAME_PAIR_WORDS> words;
    for (u32 w = 0; w < words.size(); ++w)
      words[w] = Common::swap32(ring + e * CameraAnchorMath::FRAME_PAIR_SIZE + w * 4);
    if (const auto pair = CameraAnchorMath::DecodeFramePair(words))
      decoded[count++] = *pair;
  }
  const auto& fifo = system.GetCommandProcessor().GetFifo();
  const u32 base = fifo.CPBase.load(std::memory_order_acquire);
  const u32 end = fifo.CPEnd.load(std::memory_order_acquire);
  if (end <= base)
    return std::nullopt;
  const u32 size = end - base + 32;
  // The GPU thread copies the FIFO ahead of decoding it.
  const u32 pending =
      static_cast<u32>(std::min<size_t>(system.GetFifo().GetVideoBufferPendingBytes(), size));
  const u32 copied = (fifo.CPReadPointer.load(std::memory_order_acquire) - base) % size;
  const u32 decode = (copied + size - pending) % size;
  const u32 unread =
      std::min(fifo.CPReadWriteDistance.load(std::memory_order_acquire), size - pending) + pending;
  const std::optional<size_t> pick =
      CameraAnchorMath::PickFramePair(std::span(decoded.data(), count), base, size, decode, unread);
  if (!pick)
    return std::nullopt;
  return decoded[*pick];
}

void OpenXRManager::LatchCameraAnchorSource()
{
  Common::ScopeGuard publish{[this] { PublishAimMapping(); }};
  // The anchor published before this frame's commands, not the newest: with dual core the CPU
  // thread may already have published the next field's.
  int newer = 0;
  std::optional<CameraAnchorMath::FramePairs> pairs;
  std::optional<CameraAnchorMath::Anchor> anchor = CameraAnchorSource::GetAt(
      Core::System::GetInstance().GetCommandProcessor().GetFifoBytesRead(), &newer, &pairs);
  // Then onto the camera this frame is drawn with, when the patch records the frames' pairs.
  if (anchor && pairs)
  {
    const std::optional<CameraAnchorMath::FramePair> pair = FramePairOfThisFrame(*pairs);
    if (pair && (pair->view != pairs->view || pair->root != pairs->root))
    {
      if (const auto rebased = CameraAnchorMath::RebaseAnchor(*anchor, pairs->view, pairs->root,
                                                              pair->view, pair->root))
      {
        anchor = rebased;
        ++m_camera_anchor_latches_rebased;
      }
    }
  }
  ++m_camera_anchor_latches;
  if (newer > 0)
    ++m_camera_anchor_latches_behind;
  if (m_camera_anchor_latches >= 600)
  {
    DEBUG_LOG_FMT(OPENXR,
                  "CameraAnchor: {} of {} frames drawn after the next field's anchor, {} moved "
                  "onto their own frame's camera",
                  m_camera_anchor_latches_behind, m_camera_anchor_latches,
                  m_camera_anchor_latches_rebased);
    m_camera_anchor_latches = 0;
    m_camera_anchor_latches_behind = 0;
    m_camera_anchor_latches_rebased = 0;
  }
  // The same gate as an anchor draw's capture: without it the camera glides home.
  if (!anchor || !g_ActiveConfig.vr_enable_camera_anchor || g_ActiveConfig.vr_flat_screen)
    return;

  m_camera_anchor_target = anchor->position;
  m_camera_anchor_target_rotation = anchor->rotation;
  if (!OrthonormalizeAnchorRotation(m_camera_anchor_target_rotation))
    m_camera_anchor_target_rotation = CAMERA_ANCHOR_IDENTITY;
  m_camera_anchor_target_upm = anchor->units_per_meter > 0.0f ? anchor->units_per_meter : 0.0f;
  m_camera_anchor_has_target = true;
  m_camera_anchor_missing_frames = 0;
  // Applied as is: the patch smoothed it in world space, and a blend here, in the game camera's
  // view space, would lag behind the game camera's turns (the world would sway with them).
  m_camera_anchor_position = m_camera_anchor_target;
  m_camera_anchor_rotation = m_camera_anchor_target_rotation;
  m_camera_anchor_upm = m_camera_anchor_target_upm;
  m_camera_anchor_rotation_active = false;
  for (size_t i = 0; i < 9; ++i)
  {
    if (std::abs(m_camera_anchor_rotation[i] - CAMERA_ANCHOR_IDENTITY[i]) > 1e-4f)
    {
      m_camera_anchor_rotation_active = true;
      break;
    }
  }
  m_camera_anchor_from_source = true;
  m_camera_anchor_hide = *anchor;
  ++m_pose_generation;
}

bool OpenXRManager::IsCameraAnchorEngaged() const
{
  return m_camera_anchor_has_target || m_camera_anchor_rotation_active ||
         m_camera_anchor_upm > 0.0f || m_camera_anchor_position != std::array<float, 3>{};
}

bool OpenXRManager::GetControllerAnchorViewPose(int hand, float units_per_meter,
                                                std::array<float, 3>* out_position,
                                                std::array<float, 9>* out_rotation)
{
  if (hand < 0 || hand > 1 || !out_position)
    return false;

  // Under the head-pose lock the eye projection is frozen for the whole game frame, so
  // the hand pose must be too — a fresher hand than head would jitter against the
  // world. Without the lock the GS refetches per draw and so do we.
  const bool lock = g_ActiveConfig.VRLockHeadPosePerFrame();
  if (lock && m_controller_anchor_cache_valid[hand] &&
      std::abs(m_controller_anchor_cache_upm[hand] - units_per_meter) <= 0.0001f)
  {
    *out_position = m_controller_anchor_cache[hand];
    if (out_rotation)
      *out_rotation = m_controller_anchor_cache_rot[hand];
    return true;
  }

  const Common::VR::OpenXRInputSnapshot snapshot = Common::VR::OpenXRInputState::GetSnapshot();
  const Common::VR::OpenXRPoseState& aim = snapshot.controllers[hand].aim_pose;
  std::array<float, 9> rot{};
  if (!MapAimPoseToGameView(CaptureAimMapping(), aim, units_per_meter, out_position, &rot))
    return false;
  if (out_rotation)
    *out_rotation = rot;

  if (lock)
  {
    m_controller_anchor_cache_valid[hand] = true;
    m_controller_anchor_cache[hand] = *out_position;
    m_controller_anchor_cache_rot[hand] = rot;
    m_controller_anchor_cache_upm[hand] = units_per_meter;
  }
  return true;
}

OpenXRManager::AimMapping OpenXRManager::CaptureAimMapping() const
{
  AimMapping mapping;
  mapping.valid = m_views_located;
  // GetTrackingAdjustedEyeViews first: it may set the home position the rig snapshot reads.
  const std::array<XREyeView, 2> adjusted = GetTrackingAdjustedEyeViews();
  const auto center = [](const std::array<XREyeView, 2>& views) {
    const XrVector3f& left = views[0].pose.position;
    const XrVector3f& right = views[1].pose.position;
    return XrVector3f{0.5f * (left.x + right.x), 0.5f * (left.y + right.y),
                      0.5f * (left.z + right.z)};
  };
  mapping.raw_center = center(m_eye_views);
  mapping.adjusted_center = center(adjusted);
  mapping.rig = CaptureRigSnapshot();
  mapping.units_per_meter = GetEffectiveUnitsPerMeter();
  mapping.flat_screen = g_ActiveConfig.vr_flat_screen;
  mapping.tracking_none = g_ActiveConfig.vr_tracking_mode == OpenXRTrackingMode::None;
  mapping.camera_height =
      g_ActiveConfig.vr_enable_camera_height ? g_ActiveConfig.vr_camera_height : 0.0f;
  mapping.camera_forward =
      g_ActiveConfig.vr_enable_camera_forward ? g_ActiveConfig.vr_camera_forward : 0.0f;
  mapping.lean_back = LeanBackRadians();
  mapping.screen_distance = g_ActiveConfig.vr_screen_distance;
  mapping.screen_size = g_ActiveConfig.vr_screen_size;
  return mapping;
}

void OpenXRManager::PublishAimMapping()
{
  const AimMapping mapping = CaptureAimMapping();
  std::lock_guard lock(m_aim_mapping_mutex);
  m_published_aim_mapping = mapping;
}

OpenXRManager::AimMapping OpenXRManager::GetPublishedAimMapping() const
{
  std::lock_guard lock(m_aim_mapping_mutex);
  return m_published_aim_mapping;
}

XrPosef OpenXRManager::RigAimPose(const AimMapping& mapping, const Common::VR::OpenXRPoseState& aim,
                                  bool apply_game_camera)
{
  // Tracking-mode adjustment via the eye-center delta: adjusted_center + (raw − raw_center)
  // reproduces GetTrackingAdjustedEyeViews() for every tracking mode without duplicating
  // its switch (exact identity in Full6DoF) and keeps the hand attached to a pinned head
  // in the 3DoF/no-tracking modes.
  XrVector3f offset = {aim.position[0] - mapping.raw_center.x,
                       aim.position[1] - mapping.raw_center.y,
                       aim.position[2] - mapping.raw_center.z};
  XrQuaternionf orientation = {aim.orientation[0], aim.orientation[1], aim.orientation[2],
                               aim.orientation[3]};
  const float lean_back = mapping.lean_back;
  if (lean_back != 0.0f)
  {
    // The Lean Back Angle turns the eyes down about X (ComputeEyeRigsFrom): the hand turns with
    // them around the eyes' centre, so that it stays where it is seen.
    const XrQuaternionf turn = {std::sin(-0.5f * lean_back), 0.0f, 0.0f,
                                std::cos(-0.5f * lean_back)};
    offset = RotateVector(turn, offset);
    orientation = MultiplyQuaternions(turn, orientation);
  }
  XrPosef pose;
  pose.orientation = orientation;
  pose.position = {mapping.adjusted_center.x + offset.x - mapping.rig.home_position.x,
                   mapping.adjusted_center.y + offset.y - mapping.rig.home_position.y,
                   mapping.adjusted_center.z + offset.z - mapping.rig.home_position.z};
  if (apply_game_camera)
  {
    pose.position.y += mapping.camera_height;
    pose.position.z -= mapping.camera_forward;
  }
  return pose;
}

void OpenXRManager::ComputeRigPose(const AimMapping& mapping,
                                   const Common::VR::OpenXRPoseState& aim,
                                   Common::VR::OpenXRPoseState* out_pose)
{
  *out_pose = {};
  if (!aim.valid || !mapping.valid || mapping.flat_screen)
    return;
  const XrPosef pose = RigAimPose(mapping, aim, true);
  out_pose->valid = true;
  out_pose->position = {pose.position.x, pose.position.y, pose.position.z};
  out_pose->orientation = {pose.orientation.x, pose.orientation.y, pose.orientation.z,
                           pose.orientation.w};
}

bool OpenXRManager::MapAimPoseToGameView(const AimMapping& mapping,
                                         const Common::VR::OpenXRPoseState& aim,
                                         float units_per_meter, std::array<float, 3>* out_position,
                                         std::array<float, 9>* out_rotation,
                                         bool remove_camera_pitch, bool apply_camera_anchor) const
{
  if (!aim.valid || !mapping.valid || !out_position)
    return false;
  const bool anchor_rotation = apply_camera_anchor && mapping.rig.anchor_rotation_active;

  // Replay of the GetEyeProjectionRows eye-position chain (home offset, camera
  // height/forward, lean back, anchor rotation, anchor position) with the controller
  // substituted for the eye. Any divergence between the two shows up as the element swimming
  // against the hand under head motion — keep them in lockstep.
  const float s = std::max(units_per_meter, 0.0001f);
  const XrPosef rig = RigAimPose(mapping, aim, apply_camera_anchor);
  float px = rig.position.x * s;
  float py = rig.position.y * s;
  float pz = rig.position.z * s;
  if (anchor_rotation)
  {
    const std::array<float, 9>& A = mapping.rig.anchor_rotation;
    const float rx = px, ry = py, rz = pz;
    px = A[0] * rx + A[1] * ry + A[2] * rz;
    py = A[3] * rx + A[4] * ry + A[5] * rz;
    pz = A[6] * rx + A[7] * ry + A[8] * rz;
  }
  // The game camera's pitch, as in ComputeEyeRigs.
  const float camera_pitch =
      remove_camera_pitch ? m_game_camera_pitch.load(std::memory_order_relaxed) : 0.0f;
  const float pitch_cos = std::cos(camera_pitch), pitch_sin = std::sin(camera_pitch);
  if (camera_pitch != 0.0f)
  {
    const float ry = py, rz = pz;
    py = pitch_cos * ry + pitch_sin * rz;
    pz = -pitch_sin * ry + pitch_cos * rz;
  }
  if (apply_camera_anchor)
  {
    px += mapping.rig.anchor_position[0];
    py += mapping.rig.anchor_position[1];
    pz += mapping.rig.anchor_position[2];
  }

  // Controller orientation in view space. Standard quaternion-to-matrix, columns =
  // controller-local axes in rig space (X right, Y up, -Z the aim direction);
  // directions carry over to view space unchanged — validated by the position path —
  // and the camera-anchor rig rotation applies exactly as it does to the eye offsets.
  const float qx = rig.orientation.x, qy = rig.orientation.y;
  const float qz = rig.orientation.z, qw = rig.orientation.w;
  const float x2 = 2.0f * qx * qx, y2 = 2.0f * qy * qy, z2 = 2.0f * qz * qz;
  const float xy = 2.0f * qx * qy, xz = 2.0f * qx * qz, yz = 2.0f * qy * qz;
  const float wx = 2.0f * qw * qx, wy = 2.0f * qw * qy, wz = 2.0f * qw * qz;
  std::array<float, 9> rot = {1.0f - y2 - z2, xy - wz,        xz + wy,
                              xy + wz,        1.0f - x2 - z2, yz - wx,
                              xz - wy,        yz + wx,        1.0f - x2 - y2};
  if (anchor_rotation)
  {
    const std::array<float, 9>& A = mapping.rig.anchor_rotation;
    const std::array<float, 9> c = rot;
    for (int r = 0; r < 3; ++r)
    {
      for (int col = 0; col < 3; ++col)
      {
        rot[r * 3 + col] =
            A[r * 3 + 0] * c[0 + col] + A[r * 3 + 1] * c[3 + col] + A[r * 3 + 2] * c[6 + col];
      }
    }
  }
  if (camera_pitch != 0.0f)
  {
    for (int col = 0; col < 3; ++col)
    {
      const float r1 = rot[3 + col], r2 = rot[6 + col];
      rot[3 + col] = pitch_cos * r1 + pitch_sin * r2;
      rot[6 + col] = -pitch_sin * r1 + pitch_cos * r2;
    }
  }

  *out_position = {px, py, pz};
  if (out_rotation)
    *out_rotation = rot;
  return true;
}

void OpenXRManager::ComputeViewPose(const AimMapping& mapping,
                                    const Common::VR::OpenXRPoseState& aim,
                                    Common::VR::OpenXRPoseState* out_pose,
                                    bool remove_camera_pitch) const
{
  *out_pose = {};
  if (!aim.valid || !mapping.valid || mapping.flat_screen)
    return;
  const float upm = std::max(mapping.units_per_meter, 0.0001f);
  std::array<float, 3> position{};
  std::array<float, 9> m{};
  if (!MapAimPoseToGameView(mapping, aim, upm, &position, &m, remove_camera_pitch))
    return;

  // Rotation matrix (columns = controller axes in view space) to a quaternion.
  float x, y, z, w;
  const float trace = m[0] + m[4] + m[8];
  if (trace > 0.0f)
  {
    const float s = 0.5f / std::sqrt(trace + 1.0f);
    w = 0.25f / s;
    x = (m[7] - m[5]) * s;
    y = (m[2] - m[6]) * s;
    z = (m[3] - m[1]) * s;
  }
  else if (m[0] > m[4] && m[0] > m[8])
  {
    const float s = 2.0f * std::sqrt(1.0f + m[0] - m[4] - m[8]);
    w = (m[7] - m[5]) / s;
    x = 0.25f * s;
    y = (m[1] + m[3]) / s;
    z = (m[2] + m[6]) / s;
  }
  else if (m[4] > m[8])
  {
    const float s = 2.0f * std::sqrt(1.0f + m[4] - m[0] - m[8]);
    w = (m[2] - m[6]) / s;
    x = (m[1] + m[3]) / s;
    y = 0.25f * s;
    z = (m[5] + m[7]) / s;
  }
  else
  {
    const float s = 2.0f * std::sqrt(1.0f + m[8] - m[0] - m[4]);
    w = (m[3] - m[1]) / s;
    x = (m[2] + m[6]) / s;
    y = (m[5] + m[7]) / s;
    z = 0.25f * s;
  }
  const float length = std::sqrt(x * x + y * y + z * z + w * w);
  if (!std::isfinite(length) || length < 1e-6f)
    return;
  out_pose->valid = true;
  out_pose->position = {position[0] / upm, position[1] / upm, position[2] / upm};
  out_pose->orientation = {x / length, y / length, z / length, w / length};
}

void OpenXRManager::LatchGameCameraPitch()
{
  float pitch = 0.0f;
  const std::optional<u32> address = CameraPitch::GetSource();
  if (address && !g_ActiveConfig.vr_flat_screen && (*address & 3) == 0)
  {
    // Checked first: the memory manager raises an alert for an address outside the RAM.
    const Memory::MemoryManager& memory = Core::System::GetInstance().GetMemory();
    const u32 physical = *address & 0x3FFFFFFF;
    const bool in_mem1 = physical + 4 <= memory.GetRamSizeReal();
    const bool in_mem2 = memory.GetExRamSizeReal() != 0 && (physical >> 28) == 1 &&
                         (physical & 0x0FFFFFFF) + 4 <= memory.GetExRamSizeReal();
    if (in_mem1 || in_mem2)
    {
      if (const u8* bytes = memory.GetPointerForRange(*address, 4))
      {
        u32 word;
        std::memcpy(&word, bytes, sizeof(word));
        const float sine = std::bit_cast<float>(Common::swap32(word));
        if (std::isfinite(sine) && std::abs(sine) <= 1.0f)
          pitch = std::asin(sine);
      }
    }
  }
  m_game_camera_pitch.store(pitch, std::memory_order_relaxed);
}

float OpenXRManager::GetGameCameraPitch() const
{
  return m_game_camera_pitch.load(std::memory_order_relaxed);
}

void OpenXRManager::ComputeVirtualScreenHit(const AimMapping& mapping,
                                            const Common::VR::OpenXRPoseState& aim,
                                            Common::VR::OpenXRScreenHit* out_hit) const
{
  *out_hit = {};
  if (!aim.valid || !mapping.valid)
    return;

  if (mapping.flat_screen)
  {
    // Flat panel: a world-locked quad in reference space (meters), heading and lean only.
    const std::optional<XrPosef> quad =
        GetAnchoredFlatScreenPose(mapping.screen_distance, mapping.lean_back);
    if (!quad)
      return;
    const std::optional<PanelMath::QuadHit> hit =
        PanelMath::IntersectRayQuad(PanelMath::ToXrPose(aim), *quad);
    if (!hit)
      return;

    const float half_h = std::max(mapping.screen_size * 0.5f, 1e-4f);
    const float panel_aspect = m_flat_screen_aspect.load(std::memory_order_relaxed);
    const float aspect = panel_aspect > 0.0f ? panel_aspect : (16.0f / 9.0f);
    const float half_w = half_h * aspect;
    out_hit->valid = true;
    out_hit->u = hit->x / half_w;
    out_hit->v = hit->y / half_h;
    // Perpendicular distance, not ray length: rotating the controller must not change
    // the emulated sensor-bar distance (ray length grows toward the screen corners).
    out_hit->distance_m = hit->plane_distance;
    return;
  }

  // Immersive mode: the ortho virtual screen lives in game view space at z = -distance,
  // extents {half_h * 16/9, half_h} (see GeometryShaderManager's cvr_screen constants).
  // Map the aim pose through the same chain the eye takes so the hit matches what is drawn.
  const float upm = std::max(mapping.units_per_meter, 0.0001f);
  std::array<float, 3> pos{};
  std::array<float, 9> rot{};
  if (!MapAimPoseToGameView(mapping, aim, upm, &pos, &rot, true, false))
    return;

  // Aim forward in view space = -third column of the rotation.
  const float dx = -rot[2], dy = -rot[5], dz = -rot[8];
  if (std::abs(dz) < 1e-6f)
    return;

  const float dist = upm * mapping.screen_distance;
  const float half_h = std::max(upm * mapping.screen_size * 0.5f, 1e-4f);
  const float half_w = half_h * (16.0f / 9.0f);

  const float t = (-dist - pos[2]) / dz;
  if (t <= 0.0f)
    return;

  out_hit->valid = true;
  out_hit->u = (pos[0] + t * dx) / half_w;
  out_hit->v = (pos[1] + t * dy) / half_h;
  // Perpendicular distance to the screen plane (see the flat-mode note above).
  out_hit->distance_m = (pos[2] + dist) / upm;
}

std::array<float, 3> OpenXRManager::ComputeScreenUp(const AimMapping& mapping) const
{
  if (mapping.flat_screen)
  {
    // The flat panel is raised around its anchor by the Lean Back Angle, facing the anchor.
    const std::optional<XrPosef> quad =
        GetAnchoredFlatScreenPose(mapping.screen_distance, mapping.lean_back);
    if (!quad)
      return {0.0f, 1.0f, 0.0f};
    const XrVector3f up = RotateVector(quad->orientation, {0.0f, 1.0f, 0.0f});
    return {up.x, up.y, up.z};
  }
  // The eye rows of the virtual screen are turned down about X by the Lean Back Angle and by the
  // game camera's pitch (ComputeEyeRigsFrom), which raises the screen by as much.
  const float pitch = mapping.lean_back + m_game_camera_pitch.load(std::memory_order_relaxed);
  return {0.0f, std::cos(pitch), std::sin(pitch)};
}

void OpenXRManager::InvalidateControllerAnchorCache()
{
  m_controller_anchor_cache_valid = {false, false};
}

void OpenXRManager::GetEyeProjectionRows(
    float units_per_meter,
    std::array<std::array<float, 4>, 4>& out_proj_rows,
    std::array<std::array<float, 4>, 2>& out_z_rows) const
{
  GetEyeProjectionRowsImpl(units_per_meter, true, out_proj_rows, out_z_rows);
}

void OpenXRManager::GetTrackedEyeProjectionRows(
    float units_per_meter,
    std::array<std::array<float, 4>, 4>& out_proj_rows,
    std::array<std::array<float, 4>, 2>& out_z_rows) const
{
  GetEyeProjectionRowsImpl(units_per_meter, false, out_proj_rows, out_z_rows);
}

std::array<OpenXRManager::EyeRig, 2> OpenXRManager::ComputeEyeRigs(float units_per_meter,
                                                                   bool apply_game_camera) const
{
  // GetTrackingAdjustedEyeViews first: it may set the home position the snapshot reads.
  const std::array<XREyeView, 2> eye_views = GetTrackingAdjustedEyeViews();
  return ComputeEyeRigsFrom(eye_views, CaptureRigSnapshot(), units_per_meter, apply_game_camera);
}

OpenXRManager::RigSnapshot OpenXRManager::CaptureRigSnapshot() const
{
  RigSnapshot rig;
  rig.home_position = m_home_position;
  rig.camera_pitch = m_game_camera_pitch.load(std::memory_order_relaxed);
  rig.anchor_rotation_active = m_camera_anchor_rotation_active;
  rig.anchor_rotation = m_camera_anchor_rotation;
  rig.anchor_position = m_camera_anchor_position;
  return rig;
}

std::array<OpenXRManager::EyeRig, 2>
OpenXRManager::ComputeEyeRigsFrom(const std::array<XREyeView, 2>& eye_views, const RigSnapshot& rig,
                                  float units_per_meter, bool apply_game_camera) const
{
  const float s = std::max(units_per_meter, 0.0001f);
  constexpr float DEG_TO_RAD = 0.01745329252f;
  // The Lean Back Angle turns the eyes down for both rows, the game camera's and the virtual
  // screen's: a reclined player sees the screen and the HUD with the scene.
  const float lean_back_rad = LeanBackRadians();
  // Positive UI values should move the camera forward.
  // In this projection path, decreasing eye-space Z corresponds to moving forward.
  const float camera_forward_units =
      apply_game_camera && g_ActiveConfig.vr_enable_camera_forward ?
          -g_ActiveConfig.vr_camera_forward * s :
          0.0f;
  // Positive UI values should move the camera upward.
  const float camera_height_units =
      apply_game_camera && g_ActiveConfig.vr_enable_camera_height ?
          g_ActiveConfig.vr_camera_height * s :
          0.0f;

  const float camera_pitch = rig.camera_pitch;
  const float pitch_cos = std::cos(camera_pitch), pitch_sin = std::sin(camera_pitch);

  // Agent look offset (SetAgentLookOffset): L = Ry(-yaw) * Rx(pitch) * Rz(roll), applied like a
  // turn of the rig around the head: it rotates the eye axes (L*R) and the head-relative eye
  // offsets, not the fixed camera offsets, so the view pivots around the camera. It turns the
  // tracked rig too, like a real head turn: the virtual screen stays in place in the room, so it
  // moves in the eye images, while head-locked draws do not.
  std::array<float, 9> look{};
  bool look_offset = false;
  {
    const float yaw = m_agent_look_yaw_deg.load(std::memory_order_relaxed) * DEG_TO_RAD;
    const float pitch = m_agent_look_pitch_deg.load(std::memory_order_relaxed) * DEG_TO_RAD;
    const float roll = m_agent_look_roll_deg.load(std::memory_order_relaxed) * DEG_TO_RAD;
    look_offset = yaw != 0.0f || pitch != 0.0f || roll != 0.0f;
    if (look_offset)
    {
      const float cy = std::cos(-yaw), sy = std::sin(-yaw);
      const float cp = std::cos(pitch), sp = std::sin(pitch);
      const float cr = std::cos(roll), sr = std::sin(roll);
      // Ry * Rx
      const std::array<float, 9> yx = {cy, sy * sp, sy * cp, 0.0f, cp, -sp, -sy, cy * sp, cy * cp};
      // (Ry * Rx) * Rz
      look = {yx[0] * cr + yx[1] * sr, -yx[0] * sr + yx[1] * cr, yx[2],
              yx[3] * cr + yx[4] * sr, -yx[3] * sr + yx[4] * cr, yx[5],
              yx[6] * cr + yx[7] * sr, -yx[6] * sr + yx[7] * cr, yx[8]};
    }
  }

  std::array<EyeRig, 2> rigs{};
  for (uint32_t eye = 0; eye < 2; ++eye)
  {
    const XrQuaternionf& q_xr = eye_views[eye].pose.orientation;
    const XrVector3f& eye_pos_xr = eye_views[eye].pose.position;
    XrQuaternionf q = {-q_xr.x, -q_xr.y, -q_xr.z, q_xr.w};
    if (lean_back_rad != 0.0f)
    {
      const float half_angle = 0.5f * lean_back_rad;
      const XrQuaternionf lean_back_quat = {std::sin(half_angle), 0.0f, 0.0f,
                                            std::cos(half_angle)};
      q = MultiplyQuaternions(q, lean_back_quat);
    }

    // --- Quaternion to 3x3 rotation matrix R ---
    // R transforms from eye-local frame to reference space (standard quaternion convention).
    // Columns of R are the eye's local axes expressed in reference-space coordinates.
    // To go reference→local we use R^T, but it's never needed explicitly: see below.
    const float x2 = 2.0f * q.x * q.x, y2 = 2.0f * q.y * q.y, z2 = 2.0f * q.z * q.z;
    const float xy = 2.0f * q.x * q.y, xz = 2.0f * q.x * q.z, yz = 2.0f * q.y * q.z;
    const float wx = 2.0f * q.w * q.x, wy = 2.0f * q.w * q.y, wz = 2.0f * q.w * q.z;

    // R rows (R[row][col]):
    // R[0] = { 1-y2-z2,  xy+wz,   xz-wy  }
    // R[1] = { xy-wz,    1-x2-z2, yz+wx   }
    // R[2] = { xz+wy,    yz-wx,   1-x2-y2 }
    //
    // R^T maps reference-space positions into eye-local coords:
    //   eye_local = R^T * (viewPos - eye_pos_game)
    //
    // clip_x = P_row0 · eye_local = P_row0 · R^T · d
    //        = Σ_j d_j · (Σ_i P_i · R[j][i])
    //        = (R * P_col0) · d
    //
    // So combined_row = R * proj_col  (NOT R^T * proj_col — that would be wrong).

    // R matrix elements (row, col)
    float r00 = 1.0f - y2 - z2, r01 = xy + wz, r02 = xz - wy;
    float r10 = xy - wz, r11 = 1.0f - x2 - z2, r12 = yz + wx;
    float r20 = xz + wy, r21 = yz - wx, r22 = 1.0f - x2 - y2;
    if (look_offset)
    {
      const float t00 = r00, t01 = r01, t02 = r02;
      const float t10 = r10, t11 = r11, t12 = r12;
      const float t20 = r20, t21 = r21, t22 = r22;
      r00 = look[0] * t00 + look[1] * t10 + look[2] * t20;
      r01 = look[0] * t01 + look[1] * t11 + look[2] * t21;
      r02 = look[0] * t02 + look[1] * t12 + look[2] * t22;
      r10 = look[3] * t00 + look[4] * t10 + look[5] * t20;
      r11 = look[3] * t01 + look[4] * t11 + look[5] * t21;
      r12 = look[3] * t02 + look[4] * t12 + look[5] * t22;
      r20 = look[6] * t00 + look[7] * t10 + look[8] * t20;
      r21 = look[6] * t01 + look[7] * t11 + look[8] * t21;
      r22 = look[6] * t02 + look[7] * t12 + look[8] * t22;
    }

    // Camera anchor rotation: attach the camera rig to the anchor element's frame.
    // A's columns are the rig axes in view space, so the full eye-local -> view
    // rotation is A*R (HMD rotation composes inside the rig frame, and the user can
    // still look around freely from the element-oriented base).
    float m00 = r00, m01 = r01, m02 = r02;
    float m10 = r10, m11 = r11, m12 = r12;
    float m20 = r20, m21 = r21, m22 = r22;
    if (apply_game_camera && rig.anchor_rotation_active)
    {
      const std::array<float, 9>& A = rig.anchor_rotation;
      m00 = A[0] * r00 + A[1] * r10 + A[2] * r20;
      m01 = A[0] * r01 + A[1] * r11 + A[2] * r21;
      m02 = A[0] * r02 + A[1] * r12 + A[2] * r22;
      m10 = A[3] * r00 + A[4] * r10 + A[5] * r20;
      m11 = A[3] * r01 + A[4] * r11 + A[5] * r21;
      m12 = A[3] * r02 + A[4] * r12 + A[5] * r22;
      m20 = A[6] * r00 + A[7] * r10 + A[8] * r20;
      m21 = A[6] * r01 + A[7] * r11 + A[8] * r21;
      m22 = A[6] * r02 + A[7] * r12 + A[8] * r22;
    }

    // Eye position relative to home, in game units.
    // Includes both IPD offset (per-eye) and head positional tracking (shared).
    float ex = (eye_pos_xr.x - rig.home_position.x) * s;
    float ey = (eye_pos_xr.y - rig.home_position.y) * s;
    float ez = (eye_pos_xr.z - rig.home_position.z) * s;
    if (look_offset)
    {
      const float rx = ex, ry = ey, rz = ez;
      ex = look[0] * rx + look[1] * ry + look[2] * rz;
      ey = look[3] * rx + look[4] * ry + look[5] * rz;
      ez = look[6] * rx + look[7] * ry + look[8] * rz;
    }
    if (camera_height_units != 0.0f)
      ey += camera_height_units;
    if (camera_forward_units != 0.0f)
    {
      // Apply a fixed camera-space forward offset without coupling it to current
      // head orientation. This keeps head tracking anchored like freelook offsets.
      ez += camera_forward_units;
    }
    if (apply_game_camera && rig.anchor_rotation_active)
    {
      // The offsets above are rig-space; rotate them into view space so IPD, room
      // tracking and the fixed camera offsets stay aligned with the turned rig.
      const std::array<float, 9>& A = rig.anchor_rotation;
      const float rx = ex, ry = ey, rz = ez;
      ex = A[0] * rx + A[1] * ry + A[2] * rz;
      ey = A[3] * rx + A[4] * ry + A[5] * rz;
      ez = A[6] * rx + A[7] * ry + A[8] * rz;
    }
    // The game camera's pitch (LatchGameCameraPitch): its view space is the level one turned up
    // by the pitch, so the rig, expressed in it, turns down by as much: C = Rx(-pitch). The
    // world then stays where the head looks. It applies to the virtual-screen rows too
    // (apply_game_camera false): the screen and the Wii pointer turn with the game camera.
    if (camera_pitch != 0.0f)
    {
      const float t10 = m10, t11 = m11, t12 = m12;
      m10 = pitch_cos * t10 + pitch_sin * m20;
      m11 = pitch_cos * t11 + pitch_sin * m21;
      m12 = pitch_cos * t12 + pitch_sin * m22;
      m20 = -pitch_sin * t10 + pitch_cos * m20;
      m21 = -pitch_sin * t11 + pitch_cos * m21;
      m22 = -pitch_sin * t12 + pitch_cos * m22;
      const float ry = ey, rz = ez;
      ey = pitch_cos * ry + pitch_sin * rz;
      ez = -pitch_sin * ry + pitch_cos * rz;
    }
    // Camera anchor: committed element position, already in game units and game view
    // space (see CommitCameraAnchorFrame). Zero when no anchor override is active;
    // capture is gated on the enable toggle, so disabling glides the camera home.
    if (apply_game_camera)
    {
      ex += rig.anchor_position[0];
      ey += rig.anchor_position[1];
      ez += rig.anchor_position[2];
    }

    rigs[eye].m = {{{m00, m01, m02}, {m10, m11, m12}, {m20, m21, m22}}};
    rigs[eye].e = {ex, ey, ez};
    rigs[eye].fov = eye_views[eye].fov;
  }
  return rigs;
}

void OpenXRManager::GetEyeProjectionRowsImpl(float units_per_meter, bool apply_game_camera,
                                             std::array<std::array<float, 4>, 4>& out_proj_rows,
                                             std::array<std::array<float, 4>, 2>& out_z_rows) const
{
  ProjectionRowsFromRigs(ComputeEyeRigs(units_per_meter, apply_game_camera), out_proj_rows,
                         out_z_rows);
}

void OpenXRManager::GetReplayEyeProjectionRows(
    const std::array<XREyeView, 2>& rendered, const RigSnapshot& rig, float units_per_meter,
    bool apply_game_camera, std::array<std::array<float, 4>, 4>& out_proj_rows,
    std::array<std::array<float, 4>, 2>& out_z_rows) const
{
  ProjectionRowsFromRigs(ComputeEyeRigsFrom(rendered, rig, units_per_meter, apply_game_camera),
                         out_proj_rows, out_z_rows);
}

void OpenXRManager::ProjectionRowsFromRigs(const std::array<EyeRig, 2>& rigs,
                                           std::array<std::array<float, 4>, 4>& out_proj_rows,
                                           std::array<std::array<float, 4>, 2>& out_z_rows)
{
  for (uint32_t eye = 0; eye < 2; ++eye)
  {
    const EyeRig& rig = rigs[eye];
    const XrFovf& fov = rig.fov;
    const float m00 = rig.m[0][0], m01 = rig.m[0][1], m02 = rig.m[0][2];
    const float m10 = rig.m[1][0], m11 = rig.m[1][1], m12 = rig.m[1][2];
    const float m20 = rig.m[2][0], m21 = rig.m[2][1], m22 = rig.m[2][2];
    const float ex = rig.e[0], ey = rig.e[1], ez = rig.e[2];

    // --- Asymmetric projection from FOV tangent angles ---
    const float tanL = tanf(fov.angleLeft);       // negative
    const float tanR_val = tanf(fov.angleRight);  // positive
    const float tanU = tanf(fov.angleUp);         // positive
    const float tanD = tanf(fov.angleDown);       // negative

    const float inv_w = 1.0f / (tanR_val - tanL);
    const float inv_h = 1.0f / (tanU - tanD);

    // Raw projection rows (before head rotation):
    //   proj_row0 = { 2*inv_w,  0,        (tanR+tanL)*inv_w }
    //   proj_row1 = { 0,        2*inv_h,  (tanU+tanD)*inv_h }
    const float p0x = 2.0f * inv_w;
    const float p0z = (tanR_val + tanL) * inv_w;
    const float p1y = 2.0f * inv_h;
    const float p1z = (tanU + tanD) * inv_h;

    // --- Bake rotation: combined = (A*R) * proj_row ---
    // combined_row0 = (A*R) * {p0x, 0, p0z}
    const float c0x = m00 * p0x + m02 * p0z;
    const float c0y = m10 * p0x + m12 * p0z;
    const float c0z = m20 * p0x + m22 * p0z;

    // combined_row1 = (A*R) * {0, p1y, p1z}
    const float c1x = m01 * p1y + m02 * p1z;
    const float c1y = m11 * p1y + m12 * p1z;
    const float c1z = m21 * p1y + m22 * p1z;

    // W component: -dot(combined_xyz, eye_pos) using the ROTATED projection rows.
    // This gives the correct full view transform: P · R^T · (viewPos - eye_pos).
    const float c0w = -(c0x * ex + c0y * ey + c0z * ez);
    const float c1w = -(c1x * ex + c1y * ey + c1z * ez);

    out_proj_rows[eye * 2 + 0] = {c0x, c0y, c0z, c0w};
    out_proj_rows[eye * 2 + 1] = {c1x, c1y, c1z, c1w};

    // --- Z-axis row for depth/w computation ---
    // z_eye = ((A*R)^T * (viewPos - eye_pos)).z = dot((A*R)_col2, viewPos - eye_pos)
    // (A*R)_col2 = {m02, m12, m22}
    const float zw = -(m02 * ex + m12 * ey + m22 * ez);
    out_z_rows[eye] = {m02, m12, m22, zw};
  }
}

bool OpenXRManager::GetHeadCullProjection(float units_per_meter,
                                          std::array<std::array<float, 4>, 4>& out_rows) const
{
  const XrQuaternionf& q0 = m_eye_views[0].pose.orientation;
  if (q0.x == 0.0f && q0.y == 0.0f && q0.z == 0.0f && q0.w == 0.0f)
    return false;  // No located pose yet.

  const std::array<EyeRig, 2> rigs = ComputeEyeRigs(units_per_meter, true);

  // Reference frame: the left eye's axes in view space (the eye looks down -Z).
  const auto column = [](const EyeRig& rig, int c) {
    return std::array<float, 3>{rig.m[0][c], rig.m[1][c], rig.m[2][c]};
  };
  const auto dot = [](const std::array<float, 3>& a, const std::array<float, 3>& b) {
    return a[0] * b[0] + a[1] * b[1] + a[2] * b[2];
  };
  const std::array<float, 3> right = column(rigs[0], 0);
  const std::array<float, 3> up = column(rigs[0], 1);
  const std::array<float, 3> back = column(rigs[0], 2);

  // Widest corner direction of either eye's frustum, as tangents in the reference frame.
  // Canted displays and both eyes' FOVs are covered this way.
  float tan_x = 0.0f;
  float tan_y = 0.0f;
  for (const EyeRig& rig : rigs)
  {
    const float tan_l = std::tan(rig.fov.angleLeft);
    const float tan_r = std::tan(rig.fov.angleRight);
    const float tan_d = std::tan(rig.fov.angleDown);
    const float tan_u = std::tan(rig.fov.angleUp);
    for (const float lx : {tan_l, tan_r})
    {
      for (const float ly : {tan_d, tan_u})
      {
        // Corner direction (lx, ly, -1) in eye-local space, rotated into view space.
        const std::array<float, 3> dir = {rig.m[0][0] * lx + rig.m[0][1] * ly - rig.m[0][2],
                                          rig.m[1][0] * lx + rig.m[1][1] * ly - rig.m[1][2],
                                          rig.m[2][0] * lx + rig.m[2][1] * ly - rig.m[2][2]};
        const float forward = -dot(back, dir);
        if (forward < 0.01f)
          return false;
        tan_x = std::max(tan_x, std::abs(dot(right, dir)) / forward);
        tan_y = std::max(tan_y, std::abs(dot(up, dir)) / forward);
      }
    }
  }

  // About two degrees of margin on every side. Views wider than that allows (very wide FOV
  // headsets) get no culling rather than a cone narrower than what is displayed.
  constexpr float MARGIN_RAD = 2.0f * 0.01745329252f;
  constexpr float MAX_HALF_ANGLE_RAD = 85.0f * 0.01745329252f;
  const float half_angle_x = std::atan(tan_x) + MARGIN_RAD;
  const float half_angle_y = std::atan(tan_y) + MARGIN_RAD;
  if (half_angle_x > MAX_HALF_ANGLE_RAD || half_angle_y > MAX_HALF_ANGLE_RAD)
    return false;
  tan_x = std::tan(half_angle_x);
  tan_y = std::tan(half_angle_y);

  // Apex: the midpoint between the eyes, pulled back along the view direction until both
  // eye positions are inside the pyramid. Each eye's frustum is then contained in it too.
  const std::array<float, 3> mid = {0.5f * (rigs[0].e[0] + rigs[1].e[0]),
                                    0.5f * (rigs[0].e[1] + rigs[1].e[1]),
                                    0.5f * (rigs[0].e[2] + rigs[1].e[2])};
  float pull_back = 0.0f;
  for (const EyeRig& rig : rigs)
  {
    const std::array<float, 3> offset = {rig.e[0] - mid[0], rig.e[1] - mid[1], rig.e[2] - mid[2]};
    const float forward = -dot(back, offset);
    pull_back = std::max(pull_back, std::abs(dot(right, offset)) / tan_x - forward);
    pull_back = std::max(pull_back, std::abs(dot(up, offset)) / tan_y - forward);
  }
  const std::array<float, 3> apex = {mid[0] + pull_back * back[0], mid[1] + pull_back * back[1],
                                     mid[2] + pull_back * back[2]};

  // x = right.(v - apex) / tan_x, y = up.(v - apex) / tan_y, w = -back.(v - apex). CPUCull only
  // tests x and y against w; z just mirrors w.
  out_rows[0] = {right[0] / tan_x, right[1] / tan_x, right[2] / tan_x, -dot(right, apex) / tan_x};
  out_rows[1] = {up[0] / tan_y, up[1] / tan_y, up[2] / tan_y, -dot(up, apex) / tan_y};
  out_rows[3] = {-back[0], -back[1], -back[2], dot(back, apex)};
  out_rows[2] = out_rows[3];
  return true;
}

void OpenXRManager::GetRawEyeProjectionRows(
    float units_per_meter,
    std::array<std::array<float, 4>, 4>& out_proj_rows) const
{
  const float s = std::max(units_per_meter, 0.0001f);
  const std::array<XREyeView, 2> eye_views = GetTrackingAdjustedEyeViews();

  // Compute head center (average of both eyes) for extracting per-eye local offset.
  const float hx = 0.5f * (eye_views[0].pose.position.x + eye_views[1].pose.position.x);
  const float hy = 0.5f * (eye_views[0].pose.position.y + eye_views[1].pose.position.y);
  const float hz = 0.5f * (eye_views[0].pose.position.z + eye_views[1].pose.position.z);

  // Get head rotation to compute R^T * (eye_world - head_center) = local eye offset.
  const XrQuaternionf& q_xr = eye_views[0].pose.orientation;
  const XrQuaternionf q = {-q_xr.x, -q_xr.y, -q_xr.z, q_xr.w};
  const float x2 = 2.0f * q.x * q.x, y2 = 2.0f * q.y * q.y, z2 = 2.0f * q.z * q.z;
  const float xy = 2.0f * q.x * q.y, xz = 2.0f * q.x * q.z, yz = 2.0f * q.y * q.z;
  const float wx = 2.0f * q.w * q.x, wy = 2.0f * q.w * q.y, wz = 2.0f * q.w * q.z;

  // R^T rows (= R columns) for transforming world offset to head-local space
  const float rt00 = 1.0f - y2 - z2, rt01 = xy - wz, rt02 = xz + wy;
  const float rt10 = xy + wz, rt11 = 1.0f - x2 - z2, rt12 = yz - wx;

  for (uint32_t eye = 0; eye < 2; ++eye)
  {
    const XrFovf& fov = eye_views[eye].fov;
    const XrVector3f& eye_pos_xr = eye_views[eye].pose.position;

    // --- Asymmetric projection from FOV tangent angles (same as rotated version) ---
    const float tanL = tanf(fov.angleLeft);
    const float tanR_val = tanf(fov.angleRight);
    const float tanU = tanf(fov.angleUp);
    const float tanD = tanf(fov.angleDown);

    const float inv_w = 1.0f / (tanR_val - tanL);
    const float inv_h = 1.0f / (tanU - tanD);

    // Raw (unrotated) projection rows
    const float p0x = 2.0f * inv_w;
    const float p0z = (tanR_val + tanL) * inv_w;
    const float p1y = 2.0f * inv_h;
    const float p1z = (tanU + tanD) * inv_h;

    // Per-eye offset in head-local space: R^T * (eye_world - head_center)
    const float dx = eye_pos_xr.x - hx;
    const float dy = eye_pos_xr.y - hy;
    const float dz = eye_pos_xr.z - hz;

    const float local_ex = (rt00 * dx + rt01 * dy + rt02 * dz) * s;
    const float local_ey = (rt10 * dx + rt11 * dy + rt12 * dz) * s;

    // W component using raw (unrotated) P rows and head-local eye offset
    const float pw0 = -(p0x * local_ex + p0z * 0.0f);  // p0z * local_ez ≈ 0
    const float pw1 = -(p1y * local_ey + p1z * 0.0f);  // p1z * local_ez ≈ 0

    out_proj_rows[eye * 2 + 0] = {p0x, 0.0f, p0z, pw0};
    out_proj_rows[eye * 2 + 1] = {0.0f, p1y, p1z, pw1};
  }
}

bool OpenXRManager::IsQuestOrVirtualDesktopRuntime() const
{
  // Cached: queried per draw on the Vulkan path; the case-insensitive name scans must not
  // run hundreds of thousands of times per frame. Names are fixed after instance/system
  // init (the cache is reset where they are assigned).
  if (!m_quest_or_vd_runtime.has_value())
  {
    const bool virtual_desktop_runtime =
        Common::CaseInsensitiveContains(m_runtime_name, "virtualdesktop") ||
        Common::CaseInsensitiveContains(m_runtime_name, "virtual desktop");
    const bool quest_class_system =
        Common::CaseInsensitiveContains(m_system_name, "quest") ||
        Common::CaseInsensitiveContains(m_system_name, "oculus") ||
        Common::CaseInsensitiveContains(m_system_name, "meta");
    m_quest_or_vd_runtime = virtual_desktop_runtime || quest_class_system;
  }
  return *m_quest_or_vd_runtime;
}

}  // namespace VR

#endif  // ENABLE_VR
