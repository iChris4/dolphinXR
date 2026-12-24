// Copyright 2003 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include <EGL/egl.h>
#include <android/log.h>
#include <android/native_window_jni.h>
#include <fmt/format.h>
#include <jni.h>

#include "Common/Assert.h"
#include "Common/CPUDetect.h"
#include "Common/CommonPaths.h"
#include "Common/CommonTypes.h"
#include "Common/Config/Config.h"
#include "Common/Event.h"
#include "Common/FileUtil.h"
#include "Common/Flag.h"
#include "Common/IOFile.h"
#include "Common/IniFile.h"
#include "Common/Logging/LogManager.h"
#include "Common/MsgHandler.h"
#include "Common/ScopeGuard.h"
#include "Common/Version.h"
#include "Common/WindowSystemInfo.h"

#include "Core/AchievementManager.h"
#include "Core/Boot/Boot.h"
#include "Core/BootManager.h"
#include "Core/CommonTitles.h"
#include "Core/Config/MainSettings.h"
#include "Core/Config/WiimoteSettings.h"
#include "Core/ConfigLoaders/GameConfigLoader.h"
#include "Core/ConfigManager.h"
#include "Core/Core.h"
#include "Core/DolphinAnalytics.h"
#include "Core/HW/DVD/DVDInterface.h"
#include "Core/HW/GCPad.h"
#include "Core/HW/ProcessorInterface.h"
#include "Core/HW/SI/SI_Device.h"
#include "Core/HW/Wiimote.h"
#include "Core/HW/WiimoteReal/WiimoteReal.h"
#include "Core/Host.h"
#include "Core/HotkeyManager.h"
#include "Core/PowerPC/JitInterface.h"
#include "Core/PowerPC/PowerPC.h"
#include "Core/State.h"
#include "Core/System.h"
#include "jni/NetPlay/NetPlayUICallbacks.h"

#include "DiscIO/Blob.h"
#include "DiscIO/Enums.h"
#include "DiscIO/RiivolutionParser.h"
#include "DiscIO/ScrubbedBlob.h"
#include "DiscIO/Volume.h"

#include "InputCommon/ControlReference/ControlReference.h"
#include "InputCommon/ControllerEmu/ControllerEmu.h"
#include "InputCommon/ControllerInterface/ControllerInterface.h"
#include "InputCommon/InputConfig.h"

#include "UICommon/GameFile.h"
#include "UICommon/UICommon.h"

#include "VideoCommon/OnScreenDisplay.h"
#include "VideoCommon/Present.h"
#include "VideoCommon/VideoBackendBase.h"
#ifdef ENABLE_VR
#include "Core/AgentServer/AgentServer.h"
#include "VideoCommon/VR/OpenXRManager.h"
#include "VideoCommon/VR/VRAlerts.h"
#include "VideoCommon/VR/VRTextInput.h"
#if defined(HAS_VULKAN)
#include "VideoCommon/VR/OpenXRUtilitySession.h"
#endif
#endif

#include "jni/AndroidCommon/AndroidCommon.h"
#include "jni/AndroidCommon/IDCache.h"
#include "jni/Input/HotkeyDispatcher.h"

namespace
{
constexpr char DOLPHIN_TAG[] = "DolphinEmuNative";
constexpr char NATIVE_LIBRARY_CLASS[] = "org/dolphinemu/dolphinemu/NativeLibrary";
constexpr char GET_EMULATION_ACTIVITY_METHOD[] = "getEmulationActivity";
constexpr char GET_EMULATION_ACTIVITY_SIG[] =
    "()Lorg/dolphinemu/dolphinemu/activities/EmulationActivity;";

ANativeWindow* s_surf;

Common::Event s_update_main_frame_event;

HotkeyDispatcher s_hotkey_dispatcher;

// This exists to prevent surfaces from being destroyed during the boot process,
// as that can lead to the boot process dereferencing nullptr.
std::mutex s_surface_lock;
std::condition_variable s_surface_cv;

bool s_need_nonblocking_alert_msg;

Common::Flag s_is_booting;
bool s_game_metadata_is_valid = false;

#if defined(ENABLE_VR) && defined(HAS_VULKAN)
std::mutex s_openxr_mapper_mutex;
std::unique_ptr<VR::OpenXRUtilitySession> s_openxr_mapper;
bool s_openxr_mapper_owns_android_app_info = false;
#endif
}  // Anonymous namespace

void UpdatePointer()
{
  // Update touch pointer
  JNIEnv* env = IDCache::GetEnvForThread();
  env->CallStaticVoidMethod(IDCache::GetNativeLibraryClass(), IDCache::GetUpdateTouchPointer());
}

std::vector<std::string> Host_GetPreferredLocales()
{
  // We would like to call ConfigurationCompat.getLocales here, but this function gets called
  // during dynamic initialization, and it seems like that makes us unable to obtain a JNIEnv.
  return {};
}

void Host_PPCSymbolsChanged()
{
}

void Host_PPCBreakpointsChanged()
{
}

bool Host_UIBlocksControllerState()
{
  return false;
}

void Host_Message(HostMessageID id)
{
  if (id == HostMessageID::WMUserJobDispatch)
  {
    s_update_main_frame_event.Set();
  }
  else if (id == HostMessageID::WMUserStop)
  {
    Core::QueueHostJob(&Core::Stop);
  }
}

void Host_UpdateTitle(const std::string& title)
{
  __android_log_write(ANDROID_LOG_INFO, DOLPHIN_TAG, title.c_str());
}

void Host_UpdateDiscordClientID(const std::string& client_id)
{
}

bool Host_UpdateDiscordPresenceRaw(const std::string& details, const std::string& state,
                                   const std::string& large_image_key,
                                   const std::string& large_image_text,
                                   const std::string& small_image_key,
                                   const std::string& small_image_text,
                                   const int64_t start_timestamp, const int64_t end_timestamp,
                                   const int party_size, const int party_max)
{
  return false;
}

void Host_UpdateDisasmDialog()
{
}

void Host_JitCacheInvalidation()
{
}

void Host_JitProfileDataWiped()
{
}

void Host_RequestRenderWindowSize(int width, int height)
{
  std::thread jnicall(UpdatePointer);
  jnicall.join();
}

bool Host_RendererHasFocus()
{
  return true;
}

bool Host_RendererHasFullFocus()
{
  // Mouse cursor locking actually exists in Android but we don't implement (nor need) that
  return true;
}

bool Host_RendererIsFullscreen()
{
  return false;
}

bool Host_TASInputHasFocus()
{
  return false;
}

void Host_YieldToUI()
{
}

void Host_TitleChanged()
{
  s_game_metadata_is_valid = true;

  JNIEnv* env = IDCache::GetEnvForThread();
  env->CallStaticVoidMethod(IDCache::GetNativeLibraryClass(), IDCache::GetOnTitleChanged());
}

std::unique_ptr<GBAHostInterface> Host_CreateGBAHost(std::weak_ptr<HW::GBA::Core> core)
{
  return nullptr;
}

static bool MsgAlert(const char* caption, const char* text, bool yes_no, Common::MsgType style)
{
  __android_log_print(ANDROID_LOG_ERROR, DOLPHIN_TAG, "[NativeLibrary] Alert: %s", text);

#ifdef ENABLE_VR
  // In the headset the dialog is not visible, and it would block this thread until answered.
  if (VR::ShowAlertInHeadset(caption, text, yes_no, style))
    return true;
#endif

  JNIEnv* env = IDCache::GetEnvForThread();

  jstring j_caption = ToJString(env, caption);
  jstring j_text = ToJString(env, text);

  // Execute the Java method.
  jboolean result = env->CallStaticBooleanMethod(
      IDCache::GetNativeLibraryClass(), IDCache::GetDisplayAlertMsg(), j_caption, j_text, yes_no,
      style == Common::MsgType::Warning, s_need_nonblocking_alert_msg);

  env->DeleteLocalRef(j_caption);
  env->DeleteLocalRef(j_text);

  return result != JNI_FALSE;
}

#ifdef ENABLE_VR
// Keyboard of the VR menus' text fields: the hidden text field of the activity (VRMenuKeyboard),
// which the Quest keyboard overlay edits. Typed text comes back through SetVRMenuText.
static void ShowVRMenuKeyboard(const std::string& text)
{
  JNIEnv* env = IDCache::GetEnvForThread();
  static const jmethodID show_keyboard = env->GetStaticMethodID(
      IDCache::GetNativeLibraryClass(), "showVRMenuKeyboard", "(Ljava/lang/String;)V");

  jstring j_text = ToJString(env, text);
  env->CallStaticVoidMethod(IDCache::GetNativeLibraryClass(), show_keyboard, j_text);
  env->DeleteLocalRef(j_text);
}
#endif

static std::string GetAnalyticValue(const std::string& key)
{
  JNIEnv* env = IDCache::GetEnvForThread();

  jstring j_key = ToJString(env, key);
  auto j_value = reinterpret_cast<jstring>(env->CallStaticObjectMethod(
      IDCache::GetAnalyticsClass(), IDCache::GetAnalyticsValue(), j_key));
  env->DeleteLocalRef(j_key);

  std::string value = GetJString(env, j_value);
  env->DeleteLocalRef(j_value);

  return value;
}

#if defined(ENABLE_VR) && defined(HAS_VULKAN)
// The settings offer the mapper above the list of controllers, whatever they are set to: a mapped
// controller is made one that uses the mapping.
static void UseMappedController(const VR::OpenXRUtilitySessionTarget& target)
{
  if (target.type == VR::OpenXRUtilitySessionTargetType::WiiRemote)
  {
    const auto& source = Config::GetInfoForWiimoteSource(target.port);
    if (Config::Get(source) == WiimoteSource::OpenXR)
      return;
    Config::SetBaseOrCurrent(source, WiimoteSource::OpenXR);
  }
  else if (target.type == VR::OpenXRUtilitySessionTargetType::GameCubeController)
  {
    const auto& device = Config::GetInfoForSIDevice(target.port);
    const SerialInterface::SIDevices type = Config::Get(device);
    if (SerialInterface::SIDevice_IsGCController(type) &&
        type != SerialInterface::SIDEVICE_WIIU_ADAPTER)
    {
      return;
    }
    Config::SetBaseOrCurrent(device, SerialInterface::SIDEVICE_GC_CONTROLLER);
  }
  else
  {
    return;
  }
  Config::Save();
}
#endif

extern "C" {

JNIEXPORT void JNICALL Java_org_dolphinemu_dolphinemu_NativeLibrary_UnPauseEmulation(JNIEnv*,
                                                                                     jclass)
{
  Core::SetState(Core::System::GetInstance(), Core::State::Running);
}

JNIEXPORT void JNICALL Java_org_dolphinemu_dolphinemu_NativeLibrary_PauseEmulation(
    JNIEnv*, jclass, bool override_achievement_restrictions)
{
  Core::SetState(Core::System::GetInstance(), Core::State::Paused, true,
                 override_achievement_restrictions);
}

JNIEXPORT void JNICALL Java_org_dolphinemu_dolphinemu_NativeLibrary_ResetEmulation(JNIEnv*, jclass)
{
  Core::System::GetInstance().GetProcessorInterface().ResetButton_Tap();
}

JNIEXPORT void JNICALL Java_org_dolphinemu_dolphinemu_NativeLibrary_StopEmulation(JNIEnv*, jclass)
{
  Core::Stop(Core::System::GetInstance());

  // Kick the waiting event
  s_update_main_frame_event.Set();
}

JNIEXPORT void JNICALL Java_org_dolphinemu_dolphinemu_NativeLibrary_RequestOpenXRRecenter(JNIEnv*,
                                                                                          jclass)
{
#ifdef ENABLE_VR
  if (VR::g_openxr)
    VR::g_openxr->RequestRecenter();
#endif
}

// Debug hook for the in-game VR menu (EmulationActivity's adb receiver). action: 0 = close,
// 1 = open, 2 = toggle, anything else = leave as is. With u/v in [0, 1] it also points at the
// panel (and clicks) as if a controller did.
JNIEXPORT void JNICALL Java_org_dolphinemu_dolphinemu_NativeLibrary_DebugVRMenu(
    JNIEnv*, jclass, jint action, jfloat u, jfloat v, jboolean click)
{
#ifdef ENABLE_VR
  if (!VR::g_openxr)
    return;
  if (action == 0 || action == 1)
    VR::g_openxr->RequestMenuOpen(action == 1);
  else if (action == 2)
    VR::g_openxr->RequestMenuOpen(!Common::VR::OpenXRInputState::GetSnapshot().menu.open);
  if (u >= 0.0f && v >= 0.0f)
    VR::g_openxr->InjectMenuDebugPointer(u, v, click);
#endif
}

// Text of the VR menu's keyboard field after each edit (see ShowVRMenuKeyboard); `done` when
// the keyboard's Enter key finished it.
JNIEXPORT void JNICALL Java_org_dolphinemu_dolphinemu_NativeLibrary_SetVRMenuText(JNIEnv* env,
                                                                                   jclass,
                                                                                   jstring text,
                                                                                   jboolean done)
{
#ifdef ENABLE_VR
  VR::TextInput::SetText(GetJString(env, text), done != JNI_FALSE);
#endif
}

JNIEXPORT jboolean JNICALL Java_org_dolphinemu_dolphinemu_NativeLibrary_StartOpenXRControllerMapper(
    JNIEnv* env, jclass, jobject activity, jint controller_port, jint target_type)
{
#if defined(ENABLE_VR) && defined(HAS_VULKAN)
  std::lock_guard lock(s_openxr_mapper_mutex);
  if (s_openxr_mapper)
    return JNI_FALSE;

  VR::OpenXRUtilitySessionTargetType target;
  switch (target_type)
  {
  case 0:
    target = VR::OpenXRUtilitySessionTargetType::WiiRemote;
    break;
  case 1:
    target = VR::OpenXRUtilitySessionTargetType::GameCubeController;
    break;
  case 2:
    target = VR::OpenXRUtilitySessionTargetType::Hotkeys;
    break;
  default:
    return JNI_FALSE;
  }

  s_openxr_mapper = std::make_unique<VR::OpenXRUtilitySession>();
  const VR::OpenXRUtilitySessionTarget mapper_target{target, controller_port};
  if (controller_port < 0 || controller_port >= 4 ||
      Core::GetState(Core::System::GetInstance()) != Core::State::Uninitialized || VR::g_openxr)
  {
    return static_cast<jboolean>(s_openxr_mapper->Start(mapper_target));
  }

  JavaVM* vm = nullptr;
  env->GetJavaVM(&vm);
  VR::OpenXRManager::SetAndroidAppInfo(vm, env, activity);
  s_openxr_mapper_owns_android_app_info = true;
  return static_cast<jboolean>(s_openxr_mapper->Start(mapper_target));
#else
  return JNI_FALSE;
#endif
}

JNIEXPORT jint JNICALL
Java_org_dolphinemu_dolphinemu_NativeLibrary_GetOpenXRControllerMapperState(JNIEnv*, jclass)
{
#if defined(ENABLE_VR) && defined(HAS_VULKAN)
  std::lock_guard lock(s_openxr_mapper_mutex);
  return s_openxr_mapper ? static_cast<jint>(s_openxr_mapper->GetState()) : 0;
#else
  return 7;
#endif
}

JNIEXPORT jstring JNICALL
Java_org_dolphinemu_dolphinemu_NativeLibrary_GetOpenXRControllerMapperFailure(JNIEnv* env, jclass)
{
#if defined(ENABLE_VR) && defined(HAS_VULKAN)
  std::lock_guard lock(s_openxr_mapper_mutex);
  return ToJString(env, s_openxr_mapper ? s_openxr_mapper->GetFailureMessage() :
                                          "The OpenXR controller mapper is not running.");
#else
  return ToJString(env, "This build does not include OpenXR support.");
#endif
}

JNIEXPORT jboolean JNICALL
Java_org_dolphinemu_dolphinemu_NativeLibrary_ApplyOpenXRControllerMapper(JNIEnv*, jclass)
{
#if defined(ENABLE_VR) && defined(HAS_VULKAN)
  std::lock_guard lock(s_openxr_mapper_mutex);
  if (!s_openxr_mapper ||
      s_openxr_mapper->GetState() != VR::OpenXRUtilitySessionState::ApplyPending)
  {
    return JNI_FALSE;
  }

  VR::OpenXRPendingBindings pending = s_openxr_mapper->TakePendingBindings();
  InputConfig* config = nullptr;
  switch (pending.target.type)
  {
  case VR::OpenXRUtilitySessionTargetType::WiiRemote:
    config = Wiimote::GetConfig();
    break;
  case VR::OpenXRUtilitySessionTargetType::GameCubeController:
    config = Pad::GetConfig();
    break;
  case VR::OpenXRUtilitySessionTargetType::Hotkeys:
    config = HotkeyManagerEmu::GetConfig();
    break;
  default:
    return JNI_FALSE;
  }
  auto* controller = config && pending.target.port >= 0 &&
                             pending.target.port < config->GetControllerCount() ?
                         config->GetController(pending.target.port) :
                         nullptr;
  if (!controller)
    return JNI_FALSE;

  controller->LoadConfig(&pending.config);
  controller->UpdateReferences(g_controller_interface);
  config->SaveConfig();
  UseMappedController(pending.target);
  s_openxr_mapper->MarkApplied();
  return JNI_TRUE;
#else
  return JNI_FALSE;
#endif
}

JNIEXPORT void JNICALL
Java_org_dolphinemu_dolphinemu_NativeLibrary_StopOpenXRControllerMapper(JNIEnv* env, jclass)
{
#if defined(ENABLE_VR) && defined(HAS_VULKAN)
  std::lock_guard lock(s_openxr_mapper_mutex);
  if (s_openxr_mapper)
  {
    s_openxr_mapper->Stop();
    s_openxr_mapper.reset();
  }
  if (s_openxr_mapper_owns_android_app_info)
  {
    VR::OpenXRManager::ClearAndroidAppInfo(env);
    s_openxr_mapper_owns_android_app_info = false;
  }
#endif
}

JNIEXPORT void JNICALL Java_org_dolphinemu_dolphinemu_NativeLibrary_SetIsBooting(JNIEnv*, jclass)
{
  s_is_booting.Set();
}

JNIEXPORT jboolean JNICALL Java_org_dolphinemu_dolphinemu_NativeLibrary_IsRunning(JNIEnv*, jclass)
{
  return static_cast<jboolean>(Core::IsRunning(Core::System::GetInstance()));
}

JNIEXPORT jboolean JNICALL
Java_org_dolphinemu_dolphinemu_NativeLibrary_IsRunningAndUnpaused(JNIEnv*, jclass)
{
  return static_cast<jboolean>(Core::GetState(Core::System::GetInstance()) == Core::State::Running);
}

JNIEXPORT jboolean JNICALL Java_org_dolphinemu_dolphinemu_NativeLibrary_IsUninitialized(JNIEnv*,
                                                                                        jclass)
{
  return static_cast<jboolean>(Core::IsUninitialized(Core::System::GetInstance()) &&
                               !s_is_booting.IsSet());
}

JNIEXPORT jstring JNICALL Java_org_dolphinemu_dolphinemu_NativeLibrary_GetVersionString(JNIEnv* env,
                                                                                        jclass)
{
  return ToJString(env, Common::GetScmRevStr());
}

JNIEXPORT jstring JNICALL Java_org_dolphinemu_dolphinemu_NativeLibrary_GetGitRevision(JNIEnv* env,
                                                                                      jclass)
{
  return ToJString(env, Common::GetScmRevGitStr());
}

JNIEXPORT void JNICALL Java_org_dolphinemu_dolphinemu_NativeLibrary_SaveScreenShot(JNIEnv*, jclass)
{
  Core::SaveScreenShot();
}

JNIEXPORT void JNICALL Java_org_dolphinemu_dolphinemu_NativeLibrary_eglBindAPI(JNIEnv*, jclass,
                                                                               jint api)
{
  eglBindAPI(api);
}

JNIEXPORT void JNICALL Java_org_dolphinemu_dolphinemu_NativeLibrary_SaveState(JNIEnv*, jclass,
                                                                              jint slot)
{
  State::Save(Core::System::GetInstance(), slot);
}

JNIEXPORT void JNICALL Java_org_dolphinemu_dolphinemu_NativeLibrary_SaveStateAs(JNIEnv* env, jclass,
                                                                                jstring path)
{
  State::SaveAs(Core::System::GetInstance(), GetJString(env, path));
}

JNIEXPORT void JNICALL Java_org_dolphinemu_dolphinemu_NativeLibrary_LoadState(JNIEnv*, jclass,
                                                                              jint slot)
{
  State::Load(Core::System::GetInstance(), slot);
}

JNIEXPORT void JNICALL Java_org_dolphinemu_dolphinemu_NativeLibrary_LoadStateAs(JNIEnv* env, jclass,
                                                                                jstring path)
{
  State::LoadAs(Core::System::GetInstance(), GetJString(env, path));
}

JNIEXPORT jlong JNICALL
Java_org_dolphinemu_dolphinemu_NativeLibrary_GetUnixTimeOfStateSlot(JNIEnv*, jclass, jint slot)
{
  return static_cast<jlong>(State::GetUnixTimeOfSlot(slot));
}

JNIEXPORT void JNICALL Java_org_dolphinemu_dolphinemu_utils_DirectoryInitialization_SetSysDirectory(
    JNIEnv* env, jclass, jstring jPath)
{
  const std::string path = GetJString(env, jPath);
  File::SetSysDirectory(path);
}

JNIEXPORT void JNICALL
Java_org_dolphinemu_dolphinemu_utils_DirectoryInitialization_SetGpuDriverDirectories(
    JNIEnv* env, jclass, jstring jPath, jstring jLibPath)
{
  const std::string path = GetJString(env, jPath);
  const std::string lib_path = GetJString(env, jLibPath);
  File::SetGpuDriverDirectories(path, lib_path);
}

JNIEXPORT void JNICALL Java_org_dolphinemu_dolphinemu_NativeLibrary_SetUserDirectory(
    JNIEnv* env, jclass, jstring jDirectory)
{
  UICommon::SetUserDirectory(GetJString(env, jDirectory));
}

JNIEXPORT jstring JNICALL Java_org_dolphinemu_dolphinemu_NativeLibrary_GetUserDirectory(JNIEnv* env,
                                                                                        jclass)
{
  return ToJString(env, File::GetUserPath(D_USER_IDX));
}

JNIEXPORT void JNICALL Java_org_dolphinemu_dolphinemu_NativeLibrary_SetCacheDirectory(
    JNIEnv* env, jclass, jstring jDirectory)
{
  File::SetUserPath(D_CACHE_IDX, GetJString(env, jDirectory));
}

JNIEXPORT jstring JNICALL
Java_org_dolphinemu_dolphinemu_NativeLibrary_GetCacheDirectory(JNIEnv* env, jclass)
{
  return ToJString(env, File::GetUserPath(D_CACHE_IDX));
}

JNIEXPORT jint JNICALL Java_org_dolphinemu_dolphinemu_NativeLibrary_DefaultCPUCore(JNIEnv*, jclass)
{
  return static_cast<jint>(PowerPC::DefaultCPUCore());
}

JNIEXPORT jstring JNICALL
Java_org_dolphinemu_dolphinemu_NativeLibrary_GetDefaultGraphicsBackendConfigName(JNIEnv* env,
                                                                                 jclass)
{
  return ToJString(env, VideoBackendBase::GetDefaultBackendConfigName());
}

JNIEXPORT jint JNICALL Java_org_dolphinemu_dolphinemu_NativeLibrary_GetMaxLogLevel(JNIEnv*, jclass)
{
  return static_cast<jint>(Common::Log::MAX_EFFECTIVE_LOGLEVEL);
}

JNIEXPORT void JNICALL Java_org_dolphinemu_dolphinemu_NativeLibrary_WipeJitBlockProfilingData(
    JNIEnv* env, jclass native_library_class)
{
  auto& system = Core::System::GetInstance();
  auto& jit_interface = system.GetJitInterface();
  const Core::CPUThreadGuard cpu_guard(system);
  if (jit_interface.GetCore() == nullptr)
  {
    env->CallStaticVoidMethod(native_library_class, IDCache::GetDisplayToastMsg(),
                              ToJString(env, Common::GetStringT("JIT is not active")), JNI_FALSE);
    return;
  }
  jit_interface.WipeBlockProfilingData(cpu_guard);
}

JNIEXPORT void JNICALL Java_org_dolphinemu_dolphinemu_NativeLibrary_WriteJitBlockLogDump(
    JNIEnv* env, jclass native_library_class)
{
  auto& system = Core::System::GetInstance();
  auto& jit_interface = system.GetJitInterface();
  const Core::CPUThreadGuard cpu_guard(system);
  if (jit_interface.GetCore() == nullptr)
  {
    env->CallStaticVoidMethod(native_library_class, IDCache::GetDisplayToastMsg(),
                              ToJString(env, Common::GetStringT("JIT is not active")), JNI_FALSE);
    return;
  }
  const std::string filename = fmt::format("{}{}.txt", File::GetUserPath(D_DUMPDEBUG_JITBLOCKS_IDX),
                                           SConfig::GetInstance().GetGameID());
  File::IOFile f(filename, "w");
  if (!f)
  {
    env->CallStaticVoidMethod(
        native_library_class, IDCache::GetDisplayToastMsg(),
        ToJString(env, Common::FmtFormatT("Failed to open \"{0}\" for writing.", filename)),
        JNI_FALSE);
    return;
  }
  jit_interface.JitBlockLogDump(cpu_guard, f.GetHandle());
  env->CallStaticVoidMethod(native_library_class, IDCache::GetDisplayToastMsg(),
                            ToJString(env, Common::FmtFormatT("Wrote to \"{0}\".", filename)),
                            JNI_FALSE);
}

// Surface Handling
JNIEXPORT void JNICALL Java_org_dolphinemu_dolphinemu_NativeLibrary_SurfaceChanged(JNIEnv* env,
                                                                                   jclass,
                                                                                   jobject surf)
{
  std::lock_guard<std::mutex> guard(s_surface_lock);

  s_surf = ANativeWindow_fromSurface(env, surf);
  if (s_surf == nullptr)
    __android_log_print(ANDROID_LOG_ERROR, DOLPHIN_TAG, "Error: Surface is null.");

  if (g_presenter)
    g_presenter->ChangeSurface(s_surf);

  s_surface_cv.notify_all();
}

JNIEXPORT void JNICALL Java_org_dolphinemu_dolphinemu_NativeLibrary_SurfaceDestroyed(JNIEnv*,
                                                                                     jclass)
{
  {
    // If emulation continues running without a valid surface, we will probably crash,
    // so pause emulation until we get a valid surface again. EmulationFragment handles resuming.
    while (s_is_booting.IsSet())
    {
      // Need to wait for boot to finish before we can pause
      std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    if (Core::GetState(Core::System::GetInstance()) == Core::State::Running)
      Core::SetState(Core::System::GetInstance(), Core::State::Paused);
  }

  std::lock_guard surface_guard(s_surface_lock);

  if (g_presenter)
    g_presenter->ChangeSurface(nullptr);

  if (s_surf)
  {
    ANativeWindow_release(s_surf);
    s_surf = nullptr;
  }

  s_surface_cv.notify_all();
}

JNIEXPORT jboolean JNICALL Java_org_dolphinemu_dolphinemu_NativeLibrary_HasSurface(JNIEnv*, jclass)
{
  std::lock_guard guard(s_surface_lock);

  return s_surf ? JNI_TRUE : JNI_FALSE;
}

JNIEXPORT jfloat JNICALL Java_org_dolphinemu_dolphinemu_NativeLibrary_GetGameAspectRatio(JNIEnv*,
                                                                                         jclass)
{
  return g_presenter->CalculateDrawAspectRatio();
}

JNIEXPORT void JNICALL Java_org_dolphinemu_dolphinemu_NativeLibrary_RefreshWiimotes(JNIEnv*, jclass)
{
  WiimoteReal::Refresh();
}

JNIEXPORT void JNICALL Java_org_dolphinemu_dolphinemu_NativeLibrary_ReloadConfig(JNIEnv*, jclass)
{
  SConfig::GetInstance().LoadSettings();
}

JNIEXPORT void JNICALL Java_org_dolphinemu_dolphinemu_NativeLibrary_ResetDolphinSettings(JNIEnv*,
                                                                                         jclass)
{
  SConfig::ResetAllSettings();
  UICommon::SetUserDirectory(File::GetUserPath(D_USER_IDX));
}

JNIEXPORT void JNICALL Java_org_dolphinemu_dolphinemu_NativeLibrary_Initialize(JNIEnv*, jclass)
{
  UICommon::CreateDirectories();
  Common::RegisterMsgAlertHandler(&MsgAlert);
  DolphinAnalytics::AndroidSetGetValFunc(&GetAnalyticValue);
#ifdef ENABLE_VR
  VR::TextInput::SetShowKeyboardFunction(&ShowVRMenuKeyboard);
#endif

  WiimoteReal::InitAdapterClass();
  UICommon::Init();
  UICommon::InitControllers(WindowSystemInfo(WindowSystemType::Android, nullptr, nullptr, nullptr));

  AchievementManager::GetInstance().Init(nullptr);
}

JNIEXPORT void JNICALL Java_org_dolphinemu_dolphinemu_NativeLibrary_ReportStartToAnalytics(JNIEnv*,
                                                                                           jclass)
{
  DolphinAnalytics::Instance().ReportDolphinStart(GetAnalyticValue("DEVICE_TYPE"));
}

JNIEXPORT void JNICALL Java_org_dolphinemu_dolphinemu_NativeLibrary_GenerateNewStatisticsId(JNIEnv*,
                                                                                            jclass)
{
  DolphinAnalytics::Instance().GenerateNewIdentity();
}

// Returns the scale factor for imgui rendering.
// Based on the scaledDensity of the device's display metrics.
static float GetRenderSurfaceScale(JNIEnv* env)
{
  jclass native_library_class = env->FindClass("org/dolphinemu/dolphinemu/NativeLibrary");
  jmethodID get_render_surface_scale_method =
      env->GetStaticMethodID(native_library_class, "getRenderSurfaceScale", "()F");
  return env->CallStaticFloatMethod(native_library_class, get_render_surface_scale_method);
}

#ifdef ENABLE_VR
static jobject GetEmulationActivity(JNIEnv* env)
{
  jclass native_library_class = env->FindClass(NATIVE_LIBRARY_CLASS);
  jmethodID get_emulation_activity = env->GetStaticMethodID(
      native_library_class, GET_EMULATION_ACTIVITY_METHOD, GET_EMULATION_ACTIVITY_SIG);
  jobject activity = env->CallStaticObjectMethod(native_library_class, get_emulation_activity);
  env->DeleteLocalRef(native_library_class);
  return activity;
}

static bool IsQuestRecenterOnLaunchEnabled()
{
  static const Config::Info<bool> quest_recenter_on_launch{
      {Config::System::Main, "Android", "QuestRecenterOnLaunch"}, true};
  return Config::Get(quest_recenter_on_launch);
}
#endif

static void Run(JNIEnv* env, std::unique_ptr<BootParameters>&& boot, bool riivolution)
{
  if (riivolution && std::holds_alternative<BootParameters::Disc>(boot->parameters))
  {
    const std::string& riivolution_dir = File::GetUserPath(D_RIIVOLUTION_IDX);
    const DiscIO::Volume& volume = *std::get<BootParameters::Disc>(boot->parameters).volume;

    AddRiivolutionPatches(boot.get(), DiscIO::Riivolution::GenerateRiivolutionPatchesFromConfig(
                                          riivolution_dir, volume.GetGameID(), volume.GetRevision(),
                                          volume.GetDiscNumber()));
  }

  s_need_nonblocking_alert_msg = true;
  std::unique_lock<std::mutex> surface_guard(s_surface_lock);

  s_surface_cv.wait(surface_guard, []() { return s_surf != nullptr; });

  WindowSystemInfo wsi(WindowSystemType::Android, nullptr, s_surf, s_surf);
  wsi.render_surface_scale = GetRenderSurfaceScale(env);

#ifdef ENABLE_VR
  JavaVM* vm = nullptr;
  env->GetJavaVM(&vm);
  jobject activity = GetEmulationActivity(env);
  if (activity)
  {
    VR::OpenXRManager::SetAndroidAppInfo(vm, env, activity);
    env->DeleteLocalRef(activity);
  }
#endif

  if (BootManager::BootCore(Core::System::GetInstance(), std::move(boot), wsi))
  {
    static constexpr int WAIT_STEP = 25;
    while (Core::GetState(Core::System::GetInstance()) == Core::State::Starting)
      std::this_thread::sleep_for(std::chrono::milliseconds(WAIT_STEP));

#ifdef ENABLE_VR
    if (IsQuestRecenterOnLaunchEnabled() && VR::g_openxr)
      VR::g_openxr->RequestRecenter();
#endif

    // Start the hotkey dispatcher once boot has settled. Reads HotkeyManagerEmu and dispatches
    // bound actions (pause, save state, VR adjustments, etc.) on a low-priority background
    // thread. Stopped below before Core::Shutdown so it never reads a torn-down
    // ControllerInterface.
    s_hotkey_dispatcher.Start([] { s_update_main_frame_event.Set(); });

#ifdef ENABLE_VR
    // The agent server (off unless enabled in the VR settings) runs while the game does; reach it
    // from a PC with adb forward tcp:<port> tcp:<port>.
    AgentServer::Server::GetInstance().ApplyConfig();
#endif
  }

  s_is_booting.Clear();
  s_need_nonblocking_alert_msg = false;
  surface_guard.unlock();

  while (Core::IsRunning(Core::System::GetInstance()))
  {
    s_update_main_frame_event.Wait();
    Core::HostDispatchJobs(Core::System::GetInstance());
  }

  // Must stop before Core::Shutdown so the dispatcher thread doesn't poll a torn-down
  // ControllerInterface. Worst-case join latency is one poll period (~11ms).
  s_hotkey_dispatcher.Stop();
#ifdef ENABLE_VR
  AgentServer::Server::GetInstance().Shutdown();
#endif

  s_game_metadata_is_valid = false;
  Core::Shutdown(Core::System::GetInstance());
#ifdef ENABLE_VR
  VR::OpenXRManager::ClearAndroidAppInfo(env);
#endif

  env->CallStaticVoidMethod(IDCache::GetNativeLibraryClass(),
                            IDCache::GetFinishEmulationActivity());
}

static void Run(JNIEnv* env, const std::vector<std::string>& paths, bool riivolution,
                BootSessionData boot_session_data = BootSessionData())
{
  ASSERT(!paths.empty());
  __android_log_print(ANDROID_LOG_INFO, DOLPHIN_TAG, "Running : %s", paths[0].c_str());

  Run(env, BootParameters::GenerateFromFile(paths, std::move(boot_session_data)), riivolution);
}

JNIEXPORT void JNICALL Java_org_dolphinemu_dolphinemu_NativeLibrary_Run___3Ljava_lang_String_2Z(
    JNIEnv* env, jclass, jobjectArray jPaths, jboolean jRiivolution)
{
  Run(env, JStringArrayToVector(env, jPaths), jRiivolution);
}

JNIEXPORT void JNICALL
Java_org_dolphinemu_dolphinemu_NativeLibrary_Run___3Ljava_lang_String_2ZLjava_lang_String_2Z(
    JNIEnv* env, jclass, jobjectArray jPaths, jboolean jRiivolution, jstring jSavestate,
    jboolean jDeleteSavestate)
{
  DeleteSavestateAfterBoot delete_state =
      jDeleteSavestate ? DeleteSavestateAfterBoot::Yes : DeleteSavestateAfterBoot::No;
  Run(env, JStringArrayToVector(env, jPaths), jRiivolution,
      BootSessionData(GetJString(env, jSavestate), delete_state));
}

JNIEXPORT void JNICALL Java_org_dolphinemu_dolphinemu_NativeLibrary_RunNetPlay(
    JNIEnv* env, jclass, jobjectArray jPaths, jboolean jRiivolution, jlong jBootSessionData)
{
  auto boot_session_data =
      std::unique_ptr<BootSessionData>(reinterpret_cast<BootSessionData*>(jBootSessionData));
  if (!boot_session_data)
  {
    env->CallStaticVoidMethod(IDCache::GetNativeLibraryClass(), IDCache::GetDisplayToastMsg(),
                              ToJString(env, "Netplay: no boot session data"), JNI_TRUE);
    env->CallStaticVoidMethod(IDCache::GetNativeLibraryClass(),
                              IDCache::GetFinishEmulationActivity());
    return;
  }
  Run(env, JStringArrayToVector(env, jPaths), jRiivolution, std::move(*boot_session_data));
}

JNIEXPORT void JNICALL Java_org_dolphinemu_dolphinemu_NativeLibrary_RunSystemMenu(JNIEnv* env,
                                                                                  jclass)
{
  Run(env, std::make_unique<BootParameters>(BootParameters::NANDTitle{Titles::SYSTEM_MENU}), false);
}

JNIEXPORT void JNICALL Java_org_dolphinemu_dolphinemu_NativeLibrary_ChangeDisc(JNIEnv* env, jclass,
                                                                               jstring jFile)
{
  const std::string path = GetJString(env, jFile);
  __android_log_print(ANDROID_LOG_INFO, DOLPHIN_TAG, "Change Disc: %s", path.c_str());
  auto& system = Core::System::GetInstance();
  system.GetDVDInterface().ChangeDisc(Core::CPUThreadGuard{system}, path);
}

JNIEXPORT jobjectArray JNICALL
Java_org_dolphinemu_dolphinemu_NativeLibrary_GetLogTypeNames(JNIEnv* env, jclass)
{
  using LogManager = Common::Log::LogManager;

  return VectorToJObjectArray(
      env, LogManager::GetInstance()->GetLogTypes(), IDCache::GetPairClass(),
      [](JNIEnv* env_, const LogManager::LogContainer& log_container) {
        jstring short_name = ToJString(env_, log_container.m_short_name);
        jstring full_name = ToJString(env_, log_container.m_full_name);

        jobject pair = env_->NewObject(IDCache::GetPairClass(), IDCache::GetPairConstructor(),
                                       short_name, full_name);

        env_->DeleteLocalRef(short_name);
        env_->DeleteLocalRef(full_name);

        return pair;
      });
}

JNIEXPORT void JNICALL Java_org_dolphinemu_dolphinemu_NativeLibrary_ReloadLoggerConfig(JNIEnv*,
                                                                                       jclass)
{
  Common::Log::LogManager::Init();
}

JNIEXPORT jboolean JNICALL Java_org_dolphinemu_dolphinemu_NativeLibrary_ConvertDiscImage(
    JNIEnv* env, jclass, jstring jInPath, jstring jOutPath, jint jPlatform, jint jFormat,
    jint jBlockSize, jint jCompression, jint jCompressionLevel, jboolean jScrub, jobject jCallback)
{
  const std::string in_path = GetJString(env, jInPath);
  const std::string out_path = GetJString(env, jOutPath);
  const DiscIO::Platform platform = static_cast<DiscIO::Platform>(jPlatform);
  const DiscIO::BlobType format = static_cast<DiscIO::BlobType>(jFormat);
  const DiscIO::WIARVZCompressionType compression =
      static_cast<DiscIO::WIARVZCompressionType>(jCompression);
  const bool scrub = static_cast<bool>(jScrub);

  std::unique_ptr<DiscIO::BlobReader> blob_reader;
  if (scrub)
    blob_reader = DiscIO::ScrubbedBlob::Create(in_path);
  else
    blob_reader = DiscIO::CreateBlobReader(in_path);

  if (!blob_reader)
    return JNI_FALSE;

  jobject jCallbackGlobal = env->NewGlobalRef(jCallback);
  Common::ScopeGuard scope_guard([jCallbackGlobal, env] { env->DeleteGlobalRef(jCallbackGlobal); });

  const auto callback = [&jCallbackGlobal](const std::string& text, float completion) {
    JNIEnv* env = IDCache::GetEnvForThread();

    jstring j_text = ToJString(env, text);
    jboolean result = env->CallBooleanMethod(jCallbackGlobal, IDCache::GetCompressCallbackRun(),
                                             j_text, completion);
    env->DeleteLocalRef(j_text);

    return static_cast<bool>(result);
  };

  bool success = false;

  switch (format)
  {
  case DiscIO::BlobType::PLAIN:
    success = DiscIO::ConvertToPlain(blob_reader.get(), in_path, out_path, callback);
    break;

  case DiscIO::BlobType::GCZ:
    success =
        DiscIO::ConvertToGCZ(blob_reader.get(), in_path, out_path,
                             platform == DiscIO::Platform::WiiDisc ? 1 : 0, jBlockSize, callback);
    break;

  case DiscIO::BlobType::WIA:
  case DiscIO::BlobType::RVZ:
    success = DiscIO::ConvertToWIAOrRVZ(blob_reader.get(), in_path, out_path,
                                        format == DiscIO::BlobType::RVZ, compression,
                                        jCompressionLevel, jBlockSize, callback);
    break;

  default:
    ASSERT(false);
    break;
  }

  return static_cast<jboolean>(success);
}

JNIEXPORT jstring JNICALL Java_org_dolphinemu_dolphinemu_NativeLibrary_FormatSize(JNIEnv* env,
                                                                                  jclass,
                                                                                  jlong bytes,
                                                                                  jint decimals)
{
  return ToJString(env, UICommon::FormatSize(bytes, decimals));
}

JNIEXPORT void JNICALL
Java_org_dolphinemu_dolphinemu_NativeLibrary_SetObscuredPixelsLeft(JNIEnv*, jclass, jint width)
{
  OSD::SetObscuredPixelsLeft(width);
}

JNIEXPORT void JNICALL
Java_org_dolphinemu_dolphinemu_NativeLibrary_SetObscuredPixelsTop(JNIEnv*, jclass, jint height)
{
  OSD::SetObscuredPixelsTop(height);
}

JNIEXPORT jboolean JNICALL Java_org_dolphinemu_dolphinemu_NativeLibrary_IsGameMetadataValid(JNIEnv*,
                                                                                            jclass)
{
  return s_game_metadata_is_valid;
}

JNIEXPORT jboolean JNICALL
Java_org_dolphinemu_dolphinemu_NativeLibrary_IsEmulatingWiiUnchecked(JNIEnv*, jclass)
{
  return Core::System::GetInstance().IsWii();
}

JNIEXPORT jstring JNICALL
Java_org_dolphinemu_dolphinemu_NativeLibrary_GetCurrentGameIDUnchecked(JNIEnv* env, jclass)
{
  return ToJString(env, SConfig::GetInstance().GetGameID());
}

JNIEXPORT jstring JNICALL
Java_org_dolphinemu_dolphinemu_NativeLibrary_GetCurrentTitleDescriptionUnchecked(JNIEnv* env,
                                                                                 jclass)
{
  // Prefer showing just the name. If no name is available, show just the game ID.
  std::string description = SConfig::GetInstance().GetTitleName();
  if (description.empty())
    description = SConfig::GetInstance().GetTitleDescription();

  return ToJString(env, description);
}
}
