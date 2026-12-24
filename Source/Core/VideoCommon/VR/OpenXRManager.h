// Copyright 2024 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#ifdef ENABLE_VR

#include <array>
#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

#include <openxr/openxr.h>

#if defined(ANDROID)
#include <jni.h>
#endif

// On Linux the GLX and Vulkan Xlib headers, included before this one, #define None (X.h), which
// MenuRequest below uses as a name, as BPMemory.h undoes it.
#ifdef None
#undef None
#endif

#include "Common/CommonTypes.h"
#include "Common/MathUtil.h"
#include "Common/Matrix.h"
#include "Common/VR/OpenXRInputState.h"
#include "VideoCommon/AbstractFramebuffer.h"
#include "VideoCommon/VR/CameraAnchorMath.h"
#include "VideoCommon/VR/TrackedViews.h"
#include "VideoCommon/VR/VRPanelMath.h"

enum class OpenXRTrackingMode : int;

// OpenXRManager owns the XrInstance, XrSystemId, XrSession, and reference XrSpace.
// It handles the OpenXR session state machine and per-frame timing.
//
// Backend-specific swapchain creation (D3D11, etc.) is handled by the respective
// backend class (e.g. D3DOpenXR), which creates the XrSession with a graphics
// binding and then calls SetSession() + SetSwapchain() to transfer ownership here.

namespace VR
{
// One eye's swapchain image as the flat panel quad samples it (the whole image).
struct FlatQuadSource
{
  XrSwapchain swapchain = XR_NULL_HANDLE;
  uint32_t width = 0;
  uint32_t height = 0;
};

// The pictures of Dolphin's own UI, each in a swapchain of its own and shown as quad layers.
enum class UIPanel : u32
{
  Menu,           // The in-game VR menu (VR::VRMenu).
  ScreenOverlay,  // Messages and statistics over the virtual screen (VR::VRScreenOverlay).
};
constexpr size_t NUM_UI_PANELS = 2;

constexpr const char* GetUIPanelName(UIPanel panel)
{
  return panel == UIPanel::Menu ? "VR menu" : "screen overlay";
}

// Abstract interface for backend-specific per-eye swapchain management.
// Implemented by D3DOpenXR. Used by Presenter::RenderXFBToScreen() to blit game
// frames into the HMD's eye textures without depending on D3D11-specific types.
class IOpenXRSwapchain
{
public:
  virtual ~IOpenXRSwapchain() = default;

  // Acquire the next swapchain image for the given eye (0 = left, 1 = right).
  // Returns an AbstractFramebuffer* to render into, or nullptr on error.
  // Must be paired with ReleaseEyeTexture() after rendering is complete.
  virtual AbstractFramebuffer* AcquireEyeFramebuffer(uint32_t eye) = 0;

  // Signal the runtime that rendering into the given eye's current image is done.
  virtual void ReleaseEyeTexture(uint32_t eye) = 0;

  // Optional fast path for runtimes/backends that can expose both eyes as a
  // two-layer framebuffer. The default implementation preserves the per-eye path.
  virtual bool SupportsLayeredRendering() const { return false; }
  virtual AbstractFramebuffer* AcquireLayeredFramebuffer() { return nullptr; }
  virtual void ReleaseLayeredTexture() {}

  // True when the eye framebuffers carry a fragment density map (Vulkan VR foveation).
  // PostProcessing then compiles pipeline variants against foveated render passes.
  virtual bool HasFoveatedFramebuffers() const { return false; }

  // Whether xrEndFrame may be issued from the XR pacing thread. GL/GLES bindings expect
  // frame calls from the thread owning the context, so the GL backend opts out and
  // keeps the legacy inline frame flow.
  virtual bool SupportsDetachedFrameLoop() const { return true; }

  // ---- Flat panel path (vr_flat_screen) ----
  // The game is shown on a world-locked quad in the VR scene: one quad seen by both eyes, or,
  // when Dolphin's own stereoscopy renders two layers, one quad per eye. The panel reuses the
  // per-eye swapchains (the layered one is made for StereoMode::OpenXR only), so a backend opts in
  // by exposing each eye's raw XrSwapchain handle and size through GetFlatQuadSource().
  virtual FlatQuadSource GetFlatQuadSource(uint32_t eye) const { return {}; }
  virtual bool SupportsFlatScreen() const
  {
    return GetFlatQuadSource(0).swapchain != XR_NULL_HANDLE;
  }
  // Acquire the swapchain image one eye's picture of the panel is blit into.
  virtual AbstractFramebuffer* AcquireFlatFramebuffer(uint32_t eye)
  {
    return AcquireEyeFramebuffer(eye);
  }
  virtual void ReleaseFlatTexture(uint32_t eye) { ReleaseEyeTexture(eye); }
  // Build the panel quads and submit them via xrEndFrame. stereo: both eye images were
  // rendered (a left and a right quad); otherwise only eye 0's (one quad for both eyes).
  // Defined in OpenXRManager.cpp; delegates the quad math to OpenXRManager::SubmitFlatQuadFrame.
  virtual bool SubmitFlatFrame(bool stereo);

  // ---- Panels of Dolphin's own UI (UIPanel) ----
  // Each has an extra non-foveated color swapchain it is drawn into, composited as quad layers.
  // Same format and view handling as the eye swapchains, so the UI's gamma-encoded colors reach
  // the compositor exactly like the game image. Created on first use and kept until the
  // swapchains are torn down.
  virtual bool CreatePanelSwapchain(UIPanel panel, uint32_t width, uint32_t height)
  {
    return false;
  }
  virtual XrSwapchain GetPanelSwapchain(UIPanel panel) const { return XR_NULL_HANDLE; }
  // Acquire the panel's next image (pair with ReleasePanelTexture after drawing into it).
  virtual AbstractFramebuffer* AcquirePanelFramebuffer(UIPanel panel) { return nullptr; }
  // Submit the panel's draws and release the image to the runtime. Returns true once the
  // runtime has a fully rendered image it may composite.
  virtual bool ReleasePanelTexture(UIPanel panel) { return false; }
  // Whether the runtime counts the rows of the images from the bottom one (OpenGL).
  virtual bool UsesLowerLeftOrigin() const { return false; }
  // A part of an image `image_height` pixels high, given from its top left corner, as the runtime
  // takes it.
  XrRect2Di GetImageRect(XrRect2Di rect, int32_t image_height) const
  {
    if (UsesLowerLeftOrigin())
      rect.offset.y = image_height - rect.offset.y - rect.extent.height;
    return rect;
  }

  // ---- Video recording (VR::VideoRecorder), video thread only ----
  // Presents a copy of part of the left eye into an encoder's input surface (an ANativeWindow on
  // Android) every frame, without a CPU readback.
  virtual bool SupportsVideoCapture() const { return false; }
  virtual bool StartVideoCapture(void* native_window, uint32_t width, uint32_t height)
  {
    return false;
  }
  // Scales src_rect of layer 0 of the eye texture into the encoder surface. The eye image must
  // still be acquired from the runtime (call before releasing it); a frame the encoder has no
  // free image for is skipped. Returns false once the surface failed.
  virtual bool CaptureVideoFrame(AbstractTexture* eye_texture,
                                 const MathUtil::Rectangle<int>& src_rect)
  {
    return false;
  }
  // Waits until the GPU is done with the encoder surface and destroys it.
  virtual void StopVideoCapture() {}

  // ---- Live eye resolution change (OpenXRManager::ChangeEyeResolutionScale) ----
  // Replaces the eye swapchains with new ones at the current GetViewConfigViews() size. The old
  // ones are retired, not destroyed: frames already handed to the compositor, and pacing-thread
  // re-submits until the next publish, still reference them. Nothing may be acquired. On
  // failure the old swapchains stay in use.
  virtual bool RecreateEyeSwapchains(u64 retiring_generation) { return false; }
  // Destroys the retired swapchains the compositor and the GPU are done with; all of them with
  // `force` (after the session stopped).
  virtual void CollectRetiredSwapchains(bool force) {}

  // Vulkan-backed OpenXR calls can touch the VkQueue bound to the XrSession. Backends that need
  // external queue synchronization return a held lock here; other backends return an empty lock.
  virtual std::unique_lock<std::mutex> AcquireGraphicsQueueLock() { return {}; }

  // Backends that finish xrEndFrame asynchronously must complete the previous frame before the
  // next xrBeginFrame call. Synchronous backends have no pending work.
  virtual bool WaitForPendingFrameFinalization(std::string_view reason = {}) { return true; }

  // Build the XrCompositionLayerProjection from the current eye poses and submit
  // via xrEndFrame. Call after both eyes have been rendered and released.
  virtual bool SubmitFrame() = 0;

  // Pixel dimensions of the eye render targets (typically HMD recommended resolution).
  virtual uint32_t GetEyeWidth() const = 0;
  virtual uint32_t GetEyeHeight() const = 0;

protected:
  // xrAcquireSwapchainImage + xrWaitSwapchainImage for a swapchain that is not part of the eye
  // set (a UI panel), with the backend's queue lock around the runtime calls that need it.
  // The image is released again if the wait fails.
  bool AcquireExtraSwapchainImage(XrSwapchain swapchain, uint32_t* out_index, const char* what);
  bool ReleaseExtraSwapchainImage(XrSwapchain swapchain, const char* what);
};

class OpenXRManager
{
public:
  OpenXRManager();
  ~OpenXRManager();

  OpenXRManager(const OpenXRManager&) = delete;
  OpenXRManager& operator=(const OpenXRManager&) = delete;

  // Query which optional controller-profile extensions are available on this system.
  // Returns string literal pointers (valid indefinitely). Call before CreateInstance().
  static std::vector<const char*> GetAvailableControllerExtensions();

  // Returns true if the named OpenXR extension is advertised by the current runtime.
  // Call before CreateInstance(); does not require an active instance.
  static bool IsRuntimeExtensionSupported(std::string_view ext_name);

  // Returns true if the named extension was enabled on this manager's XrInstance.
  bool IsExtensionEnabled(std::string_view ext_name) const;

#if defined(ANDROID)
  static void SetAndroidAppInfo(JavaVM* vm, JNIEnv* env, jobject activity);
  static void ClearAndroidAppInfo(JNIEnv* env);

  enum class AndroidThreadType
  {
    ApplicationMain,
    ApplicationWorker,
    RendererMain,
    RendererWorker,
  };

  // Register the calling thread with runtimes that expose XR_KHR_android_thread_settings.
  // Returns false when the extension is unavailable or the runtime rejects the request.
  bool RegisterCurrentAndroidThread(AndroidThreadType type, std::string_view label = {});

  // Ask Quest/OpenXR runtimes for the highest available CPU/GPU performance level.
  bool RequestAndroidHighPerformanceLevel();
#endif

  // Step 1: Create XrInstance.
  // extra_extensions must include the graphics API extension (e.g. XR_KHR_D3D11_ENABLE_EXTENSION_NAME).
  bool CreateInstance(const std::vector<const char*>& extra_extensions = {});

  // Step 2: Locate the HMD system.
  bool InitializeSystem();

  // Step 2b: Query recommended per-eye render resolution.
  // Must be called before the backend creates swapchains.
  bool EnumerateViewConfigurations();

  // Step 3 (called by backend after creating session with graphics binding).
  void SetSession(XrSession session);

  // Step 3b: Register the backend swapchain implementation for use by the presenter.
  // Raw pointer — the backend object outlives the manager. Starts the XR pacing thread
  // (when enabled); passing nullptr stops it before the backend tears swapchains down.
  void SetSwapchain(IOpenXRSwapchain* swapchain);
  IOpenXRSwapchain* GetSwapchain() const { return m_swapchain; }

  // Gracefully leaves a running session. Stops the frame loop, requests the runtime's
  // STOPPING transition, and pumps events until xrEndSession has been issued or a short
  // timeout expires. Safe to call repeatedly and from the destructor.
  void ShutdownSession();

  // Destroys all objects owned by the current session while retaining the XrInstance and system.
  // This permits a new graphics session to be created without reconnecting the runtime.
  void DestroySession();

  // Step 4: Create the local reference space used for head tracking.
  bool CreateReferenceSpace();

  // ---- Per-frame interface ----

  // Whether a game's session (g_openxr) began since the last call: the game showed in the headset.
  static bool TakeGameSessionStarted();

  // Poll XrEvents and drive the session state machine.
  // Returns false if the render loop should stop.
  bool PollEvents();

  // xrWaitFrame — blocks until the runtime wants a new frame rendered.
  // Call at the start of each rendered frame.
  bool WaitFrame();

  // xrBeginFrame — signals the runtime that rendering has started.
  bool BeginFrame();

  // xrEndFrame — submits the completed layer stack to the compositor.
  bool EndFrame(const std::vector<XrCompositionLayerBaseHeader*>& layers);
  // `content_generation`: swapchain generation the layers were rendered into (default: current).
  bool EndFrameDetached(XrTime display_time, XrEnvironmentBlendMode environment_blend_mode,
                        bool should_render,
                        const std::vector<XrCompositionLayerBaseHeader*>& layers,
                        bool lock_graphics_queue = true,
                        std::optional<u64> content_generation = std::nullopt);

  // ---- XR pacing thread ----
  // Owns the xrWaitFrame → xrBeginFrame → xrEndFrame loop (and the session event pump),
  // running at HMD cadence. Rendered frames are handed over via PublishFrame; when the
  // game runs slower than the display, the thread re-submits the last published layers
  // each cycle and the compositor reprojects them (ATW) with a fresh head pose. This
  // keeps the emulation/video thread free of blocking XR calls — on single-core games
  // every blocked ms was stolen straight from emulation.
  //
  // Started by SetSwapchain() when UseXRPacingThread is enabled; when inactive, the
  // legacy synchronous flow (Presenter calling Wait/Begin/End inline) applies.
  void StartFrameThread();
  void StopFrameThread();
  bool IsFrameThreadActive() const
  {
    return m_frame_thread_running.load(std::memory_order_acquire);
  }

  // Hand the pacing thread a rendered stereo frame. The views (incl. the poses the
  // content was rendered with) are copied; swapchain handles inside must stay valid
  // until StopFrameThread().
  void PublishFrame(const std::array<XrCompositionLayerProjectionView, 2>& views,
                    XrCompositionLayerFlags layer_flags);
  // Flat panel variant: fully built world-locked quad layers (1 for both eyes, or 2 per-eye).
  void PublishQuadFrame(const std::array<XrCompositionLayerQuad, 2>& quads, uint32_t quad_count);

  // Video thread: whether this Present() skips the window present and sends the frame to the
  // headset only (Android direct-to-HMD). Latched by the Presenter so the backend's XR submit,
  // which then has to advance the frame resources in place of PresentBackbuffer, sees the same
  // decision.
  void SetDirectPresentActive(bool active) { m_direct_present_active = active; }
  bool IsDirectPresentActive() const { return m_direct_present_active; }

  // Brackets the video thread's release-swapchain-images → publish-poses sequence.
  // Releasing an eye image flips the compositor's front image immediately, but the
  // matching pose only becomes visible to the pacing thread at PublishFrame — so an
  // eager heartbeat firing in between submits the NEW image with the OLD pose, which
  // ATW warps backwards (a previously shown frame flashes during head motion). The
  // pacing thread waits out this window before its own xrEndFrame. RAII helper below.
  void BeginVideoFrameHandoff() { m_video_handoff_active.fetch_add(1, std::memory_order_release); }
  void EndVideoFrameHandoff() { m_video_handoff_active.fetch_sub(1, std::memory_order_release); }
  class ScopedVideoFrameHandoff
  {
  public:
    explicit ScopedVideoFrameHandoff(OpenXRManager* mgr) : m_mgr(mgr)
    {
      if (m_mgr)
        m_mgr->BeginVideoFrameHandoff();
    }
    ~ScopedVideoFrameHandoff()
    {
      if (m_mgr)
        m_mgr->EndVideoFrameHandoff();
    }
    ScopedVideoFrameHandoff(const ScopedVideoFrameHandoff&) = delete;
    ScopedVideoFrameHandoff& operator=(const ScopedVideoFrameHandoff&) = delete;

  private:
    OpenXRManager* m_mgr;
  };

  // xrLocateViews — fills m_eye_views with the predicted head pose for each eye.
  // Call between BeginFrame and rendering.
  bool LocateViews();

  // Request recentering of the VR home position.
  // Applied on the OpenXR render thread during LocateViews.
  void RequestRecenter();

  // Agent server: a synthetic head rotation in degrees (positive yaw turns right, positive pitch
  // looks up), as if the user turned their head. It applies to the game camera only (the eye
  // projection rows and the head-cone CPU cull), not to the pose submitted to the runtime, the
  // virtual screen or head-locked content. Any thread; used from the next rendered frame.
  void SetAgentLookOffset(float yaw_deg, float pitch_deg, float roll_deg);
  std::array<float, 3> GetAgentLookOffset() const;

  // The game camera's pitch from VR::CameraPitch's source (a VR patch that lets the game tilt its
  // camera), read when a frame starts drawing: the eye rigs remove it, so the world
  // stays where the head looks, while the virtual screen and the Wii pointer, which live in game
  // view space, turn with the game camera. Radians, + up; 0 without a source. Video thread.
  void LatchGameCameraPitch();
  float GetGameCameraPitch() const;

  // Agent server: a head or a hand that replaces the tracked one, to test without wearing the
  // headset. The head replaces the located views, so the game is rendered from it, the frame is
  // submitted with it (in the headset the view stays where the agent looks) and VR patches read
  // it. A hand replaces its controller's aim, grip and pointer poses (still and connected), held
  // relative to the head, so the Wii pointer, the motion and the patches follow it. Angles in
  // degrees, applied yaw then pitch then roll (positive yaw turns right, positive pitch looks up);
  // the head's position in meters from the home position (+X right, +Y up, +Z back), a hand's in
  // the head's axes. Any thread; used from the next located pose.
  enum class AgentPoseTarget
  {
    Head,
    LeftHand,
    RightHand,
  };
  struct AgentPose
  {
    float yaw_deg = 0.0f;
    float pitch_deg = 0.0f;
    float roll_deg = 0.0f;
    std::array<float, 3> position{};
  };
  void SetAgentPose(AgentPoseTarget target, std::optional<AgentPose> pose);
  std::optional<AgentPose> GetAgentPose(AgentPoseTarget target) const;

  // Agent server: a controller's thumbstick, triggers and buttons, in place of the real ones (the
  // pose stays the tracked one or SetAgentPose's). The controller reads as connected, and
  // everything that reads the VR controllers follows: VR patches, the user's bindings of the
  // "OpenXR Controller" device, and DolphinXR's VR menu (a left thumbstick click opens it). Any
  // thread; used from the next input poll.
  struct AgentControls
  {
    float thumbstick_x = 0.0f;
    float thumbstick_y = 0.0f;
    float trigger = 0.0f;
    float squeeze = 0.0f;
    bool primary = false;
    bool secondary = false;
    bool button_3 = false;
    bool button_4 = false;
    bool menu = false;
    bool shoulder = false;
    bool thumbstick = false;
  };
  void SetAgentControls(size_t hand, std::optional<AgentControls> controls);
  std::optional<AgentControls> GetAgentControls(size_t hand) const;

  // ---- Flat mono panel (vr_flat_screen) ----

  // Aspect ratio (width / height) of the flat game panel. Set by the presenter each frame
  // before SubmitFlatFrame so the quad's world size matches the game's output. The input thread
  // reads it to map the controller ray onto the panel.
  void SetFlatScreenAspect(float aspect);

  // Build the world-locked panel quad(s) from already-rendered swapchain images and submit them
  // via EndFrame(). Without a right image, one quad shows the left image to both eyes; with
  // one, the left and right quads share the pose and size and each is seen by its own eye.
  // Distance/size come from vr_screen_distance/vr_screen_size; the pose is captured on first use
  // and recomputed on recenter. Backends call this from SubmitFlatFrame(); passthrough layers
  // are prepended centrally in EndFrameDetached.
  bool SubmitFlatQuadFrame(const FlatQuadSource& left, const std::optional<FlatQuadSource>& right);

  // ---- In-game VR menu (VR::VRMenu) ----
  // The input thread decides when the menu is open (UpdateMenuGate, published in the input
  // snapshot), the video thread draws the panel into the backend's menu swapchain at present
  // time, and EndFrameDetached composites it on top of every submitted frame, including the
  // pacing thread's re-submits.
  struct MenuLayerDesc
  {
    XrPosef pose{{0.f, 0.f, 0.f, 1.f}, {0.f, 0.f, 0.f}};
    XrExtent2Df size{};
    XrSwapchain swapchain = XR_NULL_HANDLE;
    XrExtent2Di image_size{};
    // The grab bar under the panel (VR::PanelHandle).
    std::optional<XrCompositionLayerQuad> handle;
    // The controllers' laser beams (VR::Laser), composited over the panel.
    std::array<XrCompositionLayerQuad, 2> beams{};
    uint32_t beam_count = 0;
  };
  // Video thread, once a panel image was released: show it at this placement. Ignored when the
  // menu closed or reopened since `open_serial` was read from the input snapshot.
  void SetMenuLayer(const MenuLayerDesc& layer, uint32_t open_serial);
  // Removes the panel from the submitted frames. Any thread.
  void HideMenuLayer();

  // ---- Overlay on the virtual screen (VR::VRScreenOverlay) ----
  // Messages and statistics drawn over the screen the game's 2D shows on, as the desktop draws
  // them over its window. The video thread draws the picture and places it at present time;
  // EndFrameDetached composites it over the game and under the menu in every submitted frame.
  enum class ScreenAnchor
  {
    World,         // The screen stands in the room (reference space).
    HeadPosition,  // It follows the head's position, with the reference space's axes (3DoF).
    Head,          // It follows the head (no tracking).
  };
  // The screen: its centre and size in metres. The pose is relative to its anchor.
  struct ScreenPlacement
  {
    XrPosef pose{{0.f, 0.f, 0.f, 1.f}, {0.f, 0.f, 0.f}};
    XrExtent2Df size{};
    ScreenAnchor anchor = ScreenAnchor::World;
  };
  // Where the headset shows the game's 2D: the flat panel, or the virtual screen of the stereo
  // frames. Video thread.
  ScreenPlacement GetScreenPlacement(bool flat_panel) const;

  static constexpr size_t MAX_SCREEN_OVERLAY_QUADS = 4;
  // One part of the overlay's picture, and where it goes: its centre relative to the screen's
  // (metres, right and up) and its size.
  struct ScreenOverlayQuad
  {
    XrRect2Di image_rect{};
    XrVector2f center{};
    XrExtent2Df size{};
  };
  struct ScreenOverlay
  {
    ScreenPlacement placement;
    XrSwapchain swapchain = XR_NULL_HANDLE;
    std::array<ScreenOverlayQuad, MAX_SCREEN_OVERLAY_QUADS> quads{};
    uint32_t quad_count = 0;
  };
  // Shows the overlay in the frames submitted from now on, until HideScreenOverlay.
  void SetScreenOverlay(const ScreenOverlay& overlay);
  void HideScreenOverlay();

  // Open or close the menu from the UI (Close button) or debug hooks. Any thread; applied by
  // the input thread like a button press.
  void RequestMenuOpen(bool open);
  // Video thread, every present. The panel is drawn at present time, so the menu only opens
  // while presents keep coming (not while paused or stuck loading).
  void NotifyMenuPresent();
  // While the menu captures a controller input to bind (see OpenXRMenuInput::binding_capture),
  // its toggle, close and select buttons are ignored so any button can be bound. Any thread.
  void SetMenuBindingCapture(bool active)
  {
    m_menu_binding_capture.store(active, std::memory_order_release);
  }
  // Keeps the menu open as long as the session runs: its buttons do not close it, and no present is
  // awaited. For a session that shows nothing but a panel (the game library). Any thread.
  void KeepMenuOpen() { m_menu_kept_open.store(true, std::memory_order_release); }
  // The menu selects with the triggers, and not with A / X: the page it shows is where to try what
  // the other buttons do. Any thread.
  void SetMenuTriggersOnly(bool triggers_only)
  {
    m_menu_triggers_only.store(triggers_only, std::memory_order_relaxed);
  }
  // Increments whenever a recenter is applied. Video thread only, like LocateViews.
  u64 GetRecenterGeneration() const { return m_recenter_generation; }
  // Debug hook (Android adb): a pointer on the menu panel (u, v in 0..1 from the top left) the
  // menu uses for a few seconds while no controller points at it; `click` presses there once.
  struct MenuDebugPointer
  {
    bool active = false;
    float u = 0.0f;
    float v = 0.0f;
    bool click = false;
  };
  void InjectMenuDebugPointer(float u, float v, bool click);
  // Video thread: the current debug pointer; consumes its click.
  MenuDebugPointer TakeMenuDebugPointer();

  // ---- Live eye resolution (GFX_VR_RESOLUTION_SCALE) ----
  // Video thread, at a present that will publish a frame: rebuilds the eye swapchains at the
  // given scale, with the pacing thread parked meanwhile. Returns false and keeps the old
  // swapchains (and scale) on failure.
  bool ChangeEyeResolutionScale(float scale);
  // Generation of the eye swapchains; increments with every recreation.
  u64 GetSwapchainGeneration() const { return m_swapchain_generation.load(); }
  // True once frames rendered into newer swapchains were submitted for long enough that the
  // compositor can no longer reference swapchains of `generation`.
  bool IsSwapchainGenerationRetired(u64 generation) const;

  // ---- Live switch between VR stereo and the flat screen (GFX_VR_FLAT_SCREEN) ----
  // Video thread, at a present: when the eye swapchains were made for the other mode (VR stereo
  // uses layered and foveated images), rebuilds them like a resolution change. Switching to the
  // flat screen places the panel in front of the head again. Returns false and keeps the old
  // swapchains on failure (the caller retries at a later present).
  bool UpdateSwapchainMode(bool flat_screen);
  // Video thread: the flat panel images of the current swapchain generation were rendered, so
  // the panel quads may reference them.
  void NoteFlatImagesRendered() { m_flat_rendered_generation = m_swapchain_generation.load(); }
  // Drops the flat panel's anchor: GetFlatScreenPose places the panel in front of the head again
  // at its next use (a recenter, a switch to the flat screen, a mono stretch in VR stereo).
  void ResetFlatScreenAnchor();

  // ---- Accessors ----

  XrInstance GetInstance() const { return m_instance; }
  XrSystemId GetSystemId() const { return m_system_id; }
  XrSession GetSession() const { return m_session; }
  XrSpace GetReferenceSpace() const { return m_reference_space; }

  // Frame-state snapshots. Written by whichever thread runs WaitFrame (the pacing
  // thread when active, the presenting thread otherwise) and readable from any thread.
  XrTime GetPredictedDisplayTime() const
  {
    return m_predicted_display_time_snapshot.load(std::memory_order_acquire);
  }
  double GetEstimatedDisplayPeriodMs() const
  {
    return m_estimated_display_period_ms.load(std::memory_order_acquire);
  }
  // The runtime's and the headset's names (empty before the instance and the system exist), and
  // the eye images' size the session renders (0 before it), for the issue reports. Set once per
  // instance; read from any thread.
  const std::string& GetRuntimeName() const { return m_runtime_name; }
  const std::string& GetSystemName() const { return m_system_name; }
  std::array<u32, 2> GetEyeImageSize() const
  {
    return {m_view_config_views[0].recommendedImageRectWidth,
            m_view_config_views[0].recommendedImageRectHeight};
  }
  // The headset's refresh rate when the session started; 0 until the runtime reports it. Any
  // thread (the VBI override and the VR patches read it on the CPU thread).
  float GetStartupDisplayRefreshRateHz() const
  {
    return m_startup_display_refresh_rate_hz.load(std::memory_order_acquire);
  }
  // HMD's native display period from XrFrameState (e.g. 11.11ms for 90Hz)
  double GetNativeDisplayPeriodMs() const
  {
    return static_cast<double>(m_predicted_display_period_snapshot.load(
               std::memory_order_acquire)) /
           1000000.0;
  }
  bool IsSessionRunning() const { return m_session_running.load(std::memory_order_acquire); }
  bool IsSessionFocused() const { return m_session_focused.load(std::memory_order_acquire); }

  // A session the runtime ended without Dolphin asking: the headset goes dark and the game goes on
  // without VR, in the desktop window (SetVRStopped). Told once (log and on screen) and kept until
  // the session is destroyed.
  enum class SessionEnd : u8
  {
    None,
    Exited,       // XR_SESSION_STATE_EXITING: the runtime closed the app (its dashboard, its exit).
    Lost,         // XR_SESSION_STATE_LOSS_PENDING: the headset was lost.
    RuntimeLost,  // XR_TYPE_EVENT_DATA_INSTANCE_LOSS_PENDING: the runtime is going away.
  };
  SessionEnd GetSessionEnd() const { return m_session_end.load(std::memory_order_acquire); }
  // What happened, as a clause ("the headset was lost"); empty for SessionEnd::None.
  static std::string_view DescribeSessionEnd(SessionEnd end);

  bool ShouldRender() const { return m_should_render_snapshot.load(std::memory_order_acquire); }

  const std::array<XREyeView, 2>& GetEyeViews() const { return m_eye_views; }
  // The pose actually used by the GS cache to render the current game frame.
  const std::array<XREyeView, 2>& GetRenderedEyeViews() const { return m_rendered_eye_views; }
  // The pose submitted to OpenXR for the current game frame. Usually this matches
  // GetRenderedEyeViews(), but no-tracking mode submits the real HMD pose so the
  // fixed rendered view stays locked to the headset instead of the play space.
  const std::array<XREyeView, 2>& GetSubmittedEyeViews() const { return m_submitted_eye_views; }
  void RecordRenderedEyeViews();
  // XFB pose stamping. With deferred (VI-time) presentation the XFB being presented
  // finished rendering earlier — by present time the next game frame's first draw may
  // already have overwritten m_submitted_eye_views with ITS pose, so submitting the
  // live snapshot pairs old content with a newer pose and the compositor's ATW warps
  // it to the wrong place (world jumps between "old" and "new" positions per publish).
  // StampXFBPose() runs at the XFB copy (video thread, FIFO-ordered — the completed
  // frame's pose is still current there); SelectPresentPoseForXFB() runs when the
  // presenter fetches an XFB for display; GetPresentEyeViews() is what SubmitFrame
  // must publish. All three are video-thread-only, like m_submitted_eye_views.
  void StampXFBPose(uint32_t xfb_addr);
  void SelectPresentPoseForXFB(uint32_t xfb_addr);
  const std::array<XREyeView, 2>& GetPresentEyeViews() const
  {
    if (m_replay_submit_views)
      return *m_replay_submit_views;
    return m_present_eye_views_valid ? m_present_eye_views : m_submitted_eye_views;
  }

  // ---- VR frame interpolation (VR::FrameInterpolation) ----
  // A sealed game frame is drawn again for each headset frame, from a newer head pose. The eye
  // rows' inputs other than the head pose are the ones the frame's draws used, taken when the
  // frame is sealed (video thread, before the frame end commits the next Camera Anchor).
  struct RigSnapshot
  {
    XrVector3f home_position{};
    float camera_pitch = 0.0f;
    bool anchor_rotation_active = false;
    std::array<float, 9> anchor_rotation{1.0f, 0.0f, 0.0f, 0.0f, 1.0f, 0.0f, 0.0f, 0.0f, 1.0f};
    std::array<float, 3> anchor_position{};
  };
  RigSnapshot CaptureRigSnapshot() const;
  // What maps an aim pose into the camera rig and the game view as the eyes are rendered
  // (MapAimPoseToGameView): the eyes' centre located and with the tracking mode, the rig and the
  // settings the chain reads. The input thread maps the controllers from the copy the video thread
  // publishes (PublishAimMapping): the live pose state is the video thread's, and the input
  // thread read it while it changed (and could set the home position itself).
  struct AimMapping
  {
    // Published since the session's first located views.
    bool valid = false;
    XrVector3f raw_center{};
    XrVector3f adjusted_center{};
    RigSnapshot rig;
    float units_per_meter = 0.0f;
    bool flat_screen = false;
    bool tracking_none = false;
    // Camera Height and Camera Forward in meters, Lean Back Angle in radians: 0 when off.
    float camera_height = 0.0f;
    float camera_forward = 0.0f;
    float lean_back = 0.0f;
    float screen_distance = 0.0f;
    float screen_size = 0.0f;
  };
  // Video thread.
  AimMapping CaptureAimMapping() const;
  void PublishAimMapping();
  AimMapping GetPublishedAimMapping() const;
  mutable std::mutex m_aim_mapping_mutex;
  AimMapping m_published_aim_mapping;  // Guarded by m_aim_mapping_mutex.
  // Views of a replay from raw views the pacing thread located: the agent's head pose applied,
  // then the tracking mode (rendered) and the views submitted with the image (the raw ones in
  // tracking mode None, as RecordRenderedEyeViews). Video thread.
  struct ReplayViews
  {
    std::array<XREyeView, 2> rendered{};
    std::array<XREyeView, 2> submitted{};
  };
  ReplayViews PrepareReplayViews(const std::array<XREyeView, 2>& raw) const;
  // GetEyeProjectionRows (apply_game_camera) or GetTrackedEyeProjectionRows for given rendered
  // views and rig snapshot, without touching the live pose state. Free Look is not applied.
  void GetReplayEyeProjectionRows(const std::array<XREyeView, 2>& rendered, const RigSnapshot& rig,
                                  float units_per_meter, bool apply_game_camera,
                                  std::array<std::array<float, 4>, 4>& out_proj_rows,
                                  std::array<std::array<float, 4>, 2>& out_z_rows) const;
  // While set, SubmitFrame publishes these views (GetPresentEyeViews). Video thread.
  void SetReplaySubmitViews(const std::array<XREyeView, 2>* views)
  {
    m_replay_submit_views = views;
  }

  // Replay requests, from the pacing thread to the video thread. In frame-first mode the pacing
  // thread begins each headset frame, locates the views for its display time and asks the video
  // thread for a replay of the sealed frame drawn from them; it ends the frame with the newest
  // published one when the replay is late.
  struct ReplayRequest
  {
    u64 serial = 0;
    XrTime display_time = 0;
    std::array<XREyeView, 2> views{};
    u64 swapchain_generation = 0;
  };
  // Video thread: whether a sealed frame can be replayed (frame-first pacing).
  void SetReplayAvailable(bool available);
  bool IsReplayAvailable() const { return m_replay_available.load(std::memory_order_acquire); }
  // Video thread: the pending request, taken out of the mailbox.
  bool HasPendingReplayRequest() const
  {
    return m_replay_request_pending.load(std::memory_order_acquire);
  }
  std::optional<ReplayRequest> TakeReplayRequest();
  // Video thread: the request was served, published or not.
  void AnswerReplayRequest(u64 serial);
  const std::array<XrViewConfigurationView, 2>& GetViewConfigViews() const
  {
    return m_view_config_views;
  }
  // The eye resolution scale (GFX_VR_RESOLUTION_SCALE) baked into GetViewConfigViews().
  float GetEyeResolutionScale() const { return m_eye_resolution_scale; }
  // Scale whose swapchain recreation failed; not retried until the setting changes. 0 = none.
  float GetFailedEyeResolutionScale() const { return m_failed_eye_resolution_scale; }

  // Compute per-eye projection rows with head rotation and eye position baked in.
  //
  // out_proj_rows[0..1] = left-eye rows 0,1; [2..3] = right-eye rows 0,1.
  //   x_clip = dot(row0, viewPos),  y_clip = dot(row1, viewPos)
  //   Head rotation and eye position (scaled by units_per_meter) are baked in.
  //
  // out_z_rows[0..1] = left/right eye z-axis row.
  //   z_eye = dot(z_row, viewPos) gives eye-space depth for perspective divide
  //   (f.pos.w = -z_eye) and depth buffer recomputation.
  void GetEyeProjectionRows(
      float units_per_meter,
      std::array<std::array<float, 4>, 4>& out_proj_rows,
      std::array<std::array<float, 4>, 2>& out_z_rows) const;

  // Compute projection rows from the same tracked HMD pose without applying game-camera
  // adjustments (Free Look is applied by GeometryShaderManager, while Camera Forward/Height and
  // Camera Anchor are applied in GetEyeProjectionRows).  World-fixed screen/HUD routes use these
  // rows so moving the game camera does not also move the virtual screen.
  void GetTrackedEyeProjectionRows(
      float units_per_meter,
      std::array<std::array<float, 4>, 4>& out_proj_rows,
      std::array<std::array<float, 4>, 2>& out_z_rows) const;

  // Changes whenever the inputs of the projection rows above may have changed: a new
  // LocateViews (including recenters), a session reset or a Camera Anchor commit. Projection
  // rows built from one generation stay valid until the next. Video thread only.
  u64 GetPoseGeneration() const { return m_pose_generation; }

  // CPU culling volume of the game-camera rig (same pose as GetEyeProjectionRows): a symmetric
  // frustum, as four row-major float4 rows (clip = rows * viewPos, x/y against w), that
  // contains both eyes' frusta plus a small margin. Returns false while no pose is available
  // or the eyes diverge too far for a single frustum.
  bool GetHeadCullProjection(float units_per_meter,
                             std::array<std::array<float, 4>, 4>& out_rows) const;

  // ---- Camera Anchor (Elements Group Override "CameraAnchor" handling) ----
  // Anchors the VR camera to a game element's view-space origin (e.g. a character's
  // head for first-person view). Video-thread only, like m_submitted_eye_views.
  // SetPendingCameraAnchor is called at flush time when an anchor element draws
  // (first call per frame wins); CommitCameraAnchorFrame runs once per frame at
  // VertexManagerBase::OnEndFrame and latches + smooths the position, so the offset
  // GetEyeProjectionRows applies never changes mid-frame (all draws of a frame must
  // share one camera). Position is in game units, game view space — the same space
  // and units as the ex/ey/ez eye offsets in GetEyeProjectionRows.
  //
  // rotation is a row-major 3x3 whose columns are the camera rig's axes expressed in
  // view space (identity = camera stays aligned with the game camera). It may carry
  // the raw scale of the element's matrix — it is orthonormalized at commit time.
  //
  // units_per_meter is the anchor's own world scale (<= 0 = keep the global setting), so a
  // first-person anchor can have a different scale than the game's configured value.
  void SetPendingCameraAnchor(float x, float y, float z, const std::array<float, 9>& rotation,
                              float units_per_meter);
  void CommitCameraAnchorFrame();
  // A VR patch's anchor (VR::CameraAnchorSource), taken when a game frame starts drawing, with the
  // camera pitch: that frame is drawn from it. It wins over a draw's anchor in the commit, and is
  // applied without the view-space smoothing (the patch smoothed it in world space). Video thread.
  void LatchCameraAnchorSource();
  // A Camera Anchor holds the camera: engaged, held while its source is missing, or gliding home.
  bool IsCameraAnchorEngaged() const;
  // The frame took a patch's anchor that hides the draws skinned to its bone (the head the view is
  // in), until the frame ends. Video thread.
  bool HasCameraAnchorBoneHide() const { return m_camera_anchor_hide.hide_radius > 0.0f; }
  // The hide region of the frame's patch anchor (CameraAnchorMath::IsInHideRegion). Video thread.
  const CameraAnchorMath::Anchor& GetCameraAnchorHide() const { return m_camera_anchor_hide; }

  // World scale everything VR-side must use this frame: the active camera anchor's scale while
  // one is engaged (smoothed, so engaging/releasing glides), else the live global setting.
  float GetEffectiveUnitsPerMeter() const;

  // ---- Controller Anchor (Elements Group Override "ControllerAnchor" handling) ----
  // Maps a VR controller's aim pose into game view space (game units) by replaying the
  // eye-position chain of GetEyeProjectionRows with the controller substituted for the
  // eye, so an element repositioned to the result appears at the physical controller.
  // out_rotation (optional) receives the controller's orientation in view space as a
  // row-major 3x3 (camera-anchor rig rotation included): directions map identically
  // between reference space and game view space — the same identification the position
  // path relies on. Video-thread only. While the head-pose lock is effective the result
  // is latched per game frame (same cadence as the GS eye-projection cache) so an
  // anchored element never moves mid-frame; InvalidateControllerAnchorCache() must be
  // called wherever GeometryShaderManager::InvalidateVRHeadPose() is. Returns false
  // when the controller pose is unavailable (the element then renders untouched).
  bool GetControllerAnchorViewPose(int hand, float units_per_meter,
                                   std::array<float, 3>* out_position,
                                   std::array<float, 9>* out_rotation);
  void InvalidateControllerAnchorCache();

  // Compute per-eye projection rows WITHOUT head rotation (for head-locked content).
  // Same layout as GetEyeProjectionRows but only includes the raw asymmetric frustum
  // projection and per-eye IPD offset. Content rendered with these rows follows
  // the user's head movements.
  void GetRawEyeProjectionRows(
      float units_per_meter,
      std::array<std::array<float, 4>, 4>& out_proj_rows) const;

  // True for Virtual Desktop / Quest-class runtimes (strict about runtime-owned Vulkan
  // swapchain image synchronization). Used to scope the release-path GPU-drain fallback.
  bool IsQuestOrVirtualDesktopRuntime() const;

  // ---- XR_FB_foveation (fixed foveated rendering) ----

  // Foveation extensions the runtime advertises, for the backend's CreateInstance list:
  // XR_FB_foveation, XR_FB_foveation_configuration, XR_FB_swapchain_update_state, and
  // (when for_vulkan) XR_FB_foveation_vulkan. Empty when the base extensions are missing.
  // Call before CreateInstance().
  static std::vector<const char*> GetAvailableFoveationExtensions(bool for_vulkan);

  // True when the foveation extensions are enabled on this instance and the user's
  // FoveationLevel setting is not Off. Backends check this before creating swapchains
  // with a foveation profile request.
  bool IsFoveationUsable() const;

  // Create a foveation profile from the FoveationLevel/DynamicFoveation settings and
  // apply it to the swapchain via xrUpdateSwapchainFB. Call after xrCreateSwapchain
  // (the swapchain must have been created with XrSwapchainCreateInfoFoveationFB).
  bool ApplyFoveationToSwapchain(XrSwapchain swapchain);

  // True when the runtime supports XR_ENVIRONMENT_BLEND_MODE_ALPHA_BLEND.
  bool SupportsAlphaBlend() const;

  // True when the headset can show its camera feed behind transparent projection-layer
  // pixels, either via XR_FB_passthrough (Quest family, standalone and Link) or via the
  // ALPHA_BLEND environment blend mode (Varjo, HoloLens, ...).
  bool SupportsPassthrough() const;

  // Whether a session without a game shows the camera feed around its panel. Without this call the
  // feed follows the game's settings, and only starts with a game. Same thread as EndFrame().
  void SetPanelPassthrough(bool enable) { m_panel_passthrough = enable; }

  // Blend mode for xrEndFrame. ALPHA_BLEND only when passthrough is on and the runtime
  // has no XR_FB_passthrough (the FB layer composites behind an OPAQUE projection layer).
  XrEnvironmentBlendMode GetActiveBlendMode() const;

  // Extra XrCompositionLayerFlags the backends must set on the projection layer so the
  // compositor reads its per-pixel alpha. 0 when passthrough is off or unsupported.
  XrCompositionLayerFlags GetProjectionLayerExtraFlags() const;

private:
  // One eye of the camera rig in game view space: eye-local -> view rotation (row-major; its
  // columns are the eye's axes, the eye looking down -Z), eye position in game units and the
  // eye's FOV. Shared by the GS projection rows and the CPU culling frustum.
  struct EyeRig
  {
    std::array<std::array<float, 3>, 3> m;
    std::array<float, 3> e;
    XrFovf fov;
  };
  std::array<EyeRig, 2> ComputeEyeRigs(float units_per_meter, bool apply_game_camera) const;
  // ComputeEyeRigs from explicit tracking-adjusted views and rig inputs (the live ones are
  // GetTrackingAdjustedEyeViews and CaptureRigSnapshot).
  std::array<EyeRig, 2> ComputeEyeRigsFrom(const std::array<XREyeView, 2>& eye_views,
                                           const RigSnapshot& rig, float units_per_meter,
                                           bool apply_game_camera) const;
  static void ProjectionRowsFromRigs(const std::array<EyeRig, 2>& rigs,
                                     std::array<std::array<float, 4>, 4>& out_proj_rows,
                                     std::array<std::array<float, 4>, 2>& out_z_rows);
  void GetEyeProjectionRowsImpl(
      float units_per_meter, bool apply_game_camera,
      std::array<std::array<float, 4>, 4>& out_proj_rows,
      std::array<std::array<float, 4>, 2>& out_z_rows) const;
  // The tracking mode applied to views (GetTrackingAdjustedEyeViews without the home position
  // setup).
  static std::array<XREyeView, 2> AdjustViewsForTracking(const std::array<XREyeView, 2>& views,
                                                         OpenXRTrackingMode mode,
                                                         const XrVector3f& home_position);

  // XR_FB_passthrough: usable when the extension loaded and the system reports support.
  bool IsFBPassthroughUsable() const;
  // Create/start or pause the FB passthrough feed to match the Passthrough setting.
  // Requires an XrSession; called once per submitted frame from EndFrameDetached.
  void UpdateFBPassthrough(bool enable);
  // Turns the Passthrough setting off after the runtime refused it, and says why.
  void DisablePassthrough(std::string_view reason);
  void DestroyFBPassthrough();

  bool InitializeInputActions();
  void DestroyInputActions();
  void UpdateInputActions();
  void UpdateHaptics();
  // In-game VR menu: open/close edges, release latch, select and scroll accumulation from the
  // raw controller state. Input thread only.
  void UpdateMenuGate(const std::array<Common::VR::OpenXRControllerState, 2>& controllers);
  void ResetMenuGate();
  // Core of GetControllerAnchorViewPose without the per-frame cache: maps an aim pose
  // (reference space) into game view space, by `mapping` (the live CaptureAimMapping on the video
  // thread, the published one on the input thread).
  // `remove_camera_pitch` false: relative to the game camera's level frame (no
  // LatchGameCameraPitch).
  // apply_camera_anchor false: as the virtual screen is drawn (the tracked eye rows), in front of
  // the head whatever the Camera Anchor, Camera Height and Forward do.
  bool MapAimPoseToGameView(const AimMapping& mapping, const Common::VR::OpenXRPoseState& aim,
                            float units_per_meter, std::array<float, 3>* out_position,
                            std::array<float, 9>* out_rotation, bool remove_camera_pitch = true,
                            bool apply_camera_anchor = true) const;
  // Computes the intersection of the aim ray with the virtual screen (flat panel quad in
  // flat-screen mode, ortho virtual screen otherwise), using the same transform chain the
  // renderer uses to place that screen.
  void ComputeVirtualScreenHit(const AimMapping& mapping, const Common::VR::OpenXRPoseState& aim,
                               Common::VR::OpenXRScreenHit* out_hit) const;
  // The up axis of that screen in the reference space (OpenXRControllerState::screen_up).
  std::array<float, 3> ComputeScreenUp(const AimMapping& mapping) const;
  // The aim pose relative to the game camera in meters (OpenXRControllerState::view_pose), from
  // MapAimPoseToGameView. Invalid in flat-screen mode.
  void ComputeViewPose(const AimMapping& mapping, const Common::VR::OpenXRPoseState& aim,
                       Common::VR::OpenXRPoseState* out_pose,
                       bool remove_camera_pitch = true) const;
  // MapAimPoseToGameView's first step: the aim pose relative to the camera rig, its position in
  // meters (from the eyes' home position, with the tracking mode), before the Camera Anchor's
  // rotation and position, turned with the eyes by the Lean Back Angle. apply_game_camera: as the
  // eyes are rendered from the game camera, with Camera Height and Forward.
  static XrPosef RigAimPose(const AimMapping& mapping, const Common::VR::OpenXRPoseState& aim,
                            bool apply_game_camera);
  // LatchCameraAnchorSource: the frames latched, those the CPU thread had already published a
  // newer field's anchor for (the GPU thread's lag), and those moved onto their own frame's camera
  // (a patch's frame pairs), logged every 600 frames.
  int m_camera_anchor_latches = 0;
  int m_camera_anchor_latches_behind = 0;
  int m_camera_anchor_latches_rebased = 0;
  // OpenXRControllerState::rig_pose: RigAimPose as the eyes are rendered from the game camera.
  // Invalid in flat-screen mode.
  static void ComputeRigPose(const AimMapping& mapping, const Common::VR::OpenXRPoseState& aim,
                             Common::VR::OpenXRPoseState* out_pose);
  // XrTime of "now" via the platform time-conversion extension, 0 when unavailable.
  XrTime GetNowTime();
  // Input wants measured poses — locating at the predicted display time extrapolates fast
  // controller motion several frames ahead. "Now", but never later than the frame's display
  // time; the display time when the conversion is unavailable.
  XrTime GetInputSampleTime();
  void EnsureHomePositionFromCurrentViews() const;
  std::array<XREyeView, 2> GetTrackingAdjustedEyeViews() const;
  void ResetInputActionsState();
  void HandleSessionStateChange(XrSessionState new_state);
  // Records and tells the end of the session, unless Dolphin asked for it (ShutdownSession).
  void NoteSessionEnd(SessionEnd end);
  // World-locked quad pose for the flat panel, in reference space. Anchored lazily to the
  // current head pose (video thread) and re-anchored after a recenter; raised around the head by
  // the Lean Back Angle. In a VR stereo session (the frames a game composes in RAM), the virtual
  // screen's pose instead.
  XrPosef GetFlatScreenPose() const;
  // Where the virtual screen is, in reference space: vr_screen_distance in front of the home
  // position, raised by the Lean Back Angle, as GeometryShaderManager places it in the game's view
  // (video thread). `camera_pitch` (radians): the game camera's pitch the view removes, which
  // raises the screen of the frames drawn in stereo (LatchGameCameraPitch).
  XrPosef GetVirtualScreenPose(float camera_pitch = 0.0f) const;
  // The overlay's layers for a frame shown at `display_time`. Returns how many it wrote.
  uint32_t
  BuildScreenOverlayLayers(XrTime display_time,
                           std::array<XrCompositionLayerQuad, MAX_SCREEN_OVERLAY_QUADS>* layers);
  // The flat panel's pose for the input thread, which must not capture the anchor (eye views
  // belong to the video thread), with the distance and lean (radians) of its aim mapping. Returns
  // nullopt until the video thread has anchored the panel.
  std::optional<XrPosef> GetAnchoredFlatScreenPose(float distance, float lean_back) const;
  void CaptureStartupDisplayRefreshRateFromExtension();
  // XR pacing thread: logs the GPU FIFO state when the game stops sending frames.
  void LogGameStall(bool no_fresh_frame);
  void SetStartupDisplayRefreshRate(float refresh_rate_hz, std::string_view source);

  XrInstance m_instance = XR_NULL_HANDLE;
  XrSystemId m_system_id = XR_NULL_SYSTEM_ID;
  XrSession m_session = XR_NULL_HANDLE;
  XrSpace m_reference_space = XR_NULL_HANDLE;
  // The head (XR_REFERENCE_SPACE_TYPE_VIEW). Null if the runtime refused it.
  XrSpace m_view_space = XR_NULL_HANDLE;
  XrReferenceSpaceType m_reference_space_type = XR_REFERENCE_SPACE_TYPE_LOCAL;

  // Non-owning pointer; lifetime managed by the backend (D3DOpenXR).
  IOpenXRSwapchain* m_swapchain = nullptr;

  std::vector<std::string> m_enabled_extensions;
  std::string m_runtime_name;
  std::string m_system_name;
  // Cached IsQuestOrVirtualDesktopRuntime() result. Derived from the runtime/system names
  // (fixed after instance/system init) and queried per draw on the Vulkan path — the name
  // scans must not run per draw (profiled hot).
  mutable std::optional<bool> m_quest_or_vd_runtime;
  uint32_t m_system_vendor_id = 0;
  PFN_xrGetDisplayRefreshRateFB m_xrGetDisplayRefreshRateFB = nullptr;

  // XR_FB_foveation entry points (null when the extension is unavailable).
  PFN_xrCreateFoveationProfileFB m_xrCreateFoveationProfileFB = nullptr;
  PFN_xrDestroyFoveationProfileFB m_xrDestroyFoveationProfileFB = nullptr;
  PFN_xrUpdateSwapchainFB m_xrUpdateSwapchainFB = nullptr;

  // XR_FB_passthrough entry points (null when the extension is unavailable).
  PFN_xrCreatePassthroughFB m_xrCreatePassthroughFB = nullptr;
  PFN_xrDestroyPassthroughFB m_xrDestroyPassthroughFB = nullptr;
  PFN_xrPassthroughStartFB m_xrPassthroughStartFB = nullptr;
  PFN_xrPassthroughPauseFB m_xrPassthroughPauseFB = nullptr;
  PFN_xrCreatePassthroughLayerFB m_xrCreatePassthroughLayerFB = nullptr;
  PFN_xrDestroyPassthroughLayerFB m_xrDestroyPassthroughLayerFB = nullptr;
  PFN_xrPassthroughLayerPauseFB m_xrPassthroughLayerPauseFB = nullptr;
  PFN_xrPassthroughLayerResumeFB m_xrPassthroughLayerResumeFB = nullptr;

  // Camera anchor state (video thread only; game units, game view space).
  // pending: raw capture from this frame's anchor draw. target: latched value the
  // smoothed position converges to — held for a few frames when the anchor element
  // temporarily disappears (culling), then released so the camera glides back to
  // the default position ({0,0,0} = no offset).
  bool m_camera_anchor_pending_valid = false;
  std::array<float, 3> m_camera_anchor_pending{};
  bool m_camera_anchor_has_target = false;
  std::array<float, 3> m_camera_anchor_target{};
  int m_camera_anchor_missing_frames = 0;
  std::array<float, 3> m_camera_anchor_position{};
  // Anchor rotation (row-major 3x3, columns = rig axes in view space). The smoothed
  // matrix is re-orthonormalized every commit; m_camera_anchor_rotation_active caches
  // whether it differs from identity so GetEyeProjectionRows can skip the multiplies.
  std::array<float, 9> m_camera_anchor_pending_rotation{1.0f, 0.0f, 0.0f, 0.0f, 1.0f,
                                                        0.0f, 0.0f, 0.0f, 1.0f};
  std::array<float, 9> m_camera_anchor_target_rotation{1.0f, 0.0f, 0.0f, 0.0f, 1.0f,
                                                       0.0f, 0.0f, 0.0f, 1.0f};
  std::array<float, 9> m_camera_anchor_rotation{1.0f, 0.0f, 0.0f, 0.0f, 1.0f,
                                                0.0f, 0.0f, 0.0f, 1.0f};
  bool m_camera_anchor_rotation_active = false;
  // Per-anchor world scale. *_target is the override's requested value (0 = none); the smoothed
  // current value is 0 while disengaged so GetEffectiveUnitsPerMeter passes the global setting
  // through untouched (dragging the global slider must not lag).
  float m_camera_anchor_pending_upm = 0.0f;
  float m_camera_anchor_target_upm = 0.0f;
  float m_camera_anchor_upm = 0.0f;
  // The frame being drawn took a VR patch's anchor (LatchCameraAnchorSource), and its bone hide.
  bool m_camera_anchor_from_source = false;
  CameraAnchorMath::Anchor m_camera_anchor_hide;

  // Cached xrGetInstanceProcAddr result for the platform time-conversion function
  // (xrConvertWin32PerformanceCounterToTimeKHR / xrConvertTimespecTimeToTimeKHR).
  PFN_xrVoidFunction m_pfn_convert_now_to_time = nullptr;

  // Controller Anchor per-frame cache (video-thread only). Under the head-pose lock a
  // valid entry is reused until InvalidateControllerAnchorCache() so all draws of a game
  // frame see one hand pose; the upm is stored because it scales the position.
  std::array<bool, 2> m_controller_anchor_cache_valid{false, false};
  std::array<std::array<float, 3>, 2> m_controller_anchor_cache{};
  std::array<std::array<float, 9>, 2> m_controller_anchor_cache_rot{};
  std::array<float, 2> m_controller_anchor_cache_upm{};

  // XR_FB_passthrough state. The composition layer member gives the struct stable
  // storage across the xrEndFrame call that references it.
  bool m_system_supports_fb_passthrough = false;
  XrPassthroughFB m_fb_passthrough = XR_NULL_HANDLE;
  XrPassthroughLayerFB m_fb_passthrough_layer = XR_NULL_HANDLE;
  bool m_fb_passthrough_running = false;
  bool m_fb_passthrough_create_failed = false;
  std::optional<bool> m_panel_passthrough;
  XrCompositionLayerPassthroughFB m_fb_passthrough_composition_layer{
      XR_TYPE_COMPOSITION_LAYER_PASSTHROUGH_FB};

#if defined(ANDROID)
  PFN_xrVoidFunction m_xrSetAndroidApplicationThreadKHR = nullptr;
  PFN_xrVoidFunction m_xrPerfSettingsSetPerformanceLevelEXT = nullptr;

  // Threads that called RegisterCurrentAndroidThread before the XrSession existed.
  // Replayed by FlushPendingAndroidThreadRegistrations() from SetSession().
  // Reason: Meta's runtime needs threads tagged via XR_KHR_android_thread_settings to
  // apply big.LITTLE pinning + DVFS escalation; without tags it keeps clocks idle.
  struct PendingAndroidThreadRegistration
  {
    uint32_t thread_id;
    AndroidThreadType type;
    std::string label;
  };
  std::mutex m_pending_thread_registrations_mutex;
  std::vector<PendingAndroidThreadRegistration> m_pending_thread_registrations;

  void FlushPendingAndroidThreadRegistrations();
#endif

  XrSessionState m_session_state = XR_SESSION_STATE_UNKNOWN;
  std::atomic<bool> m_session_running{false};
  std::atomic<bool> m_session_focused{false};
  bool m_exit_render_loop = false;
  std::atomic<SessionEnd> m_session_end{SessionEnd::None};
  // Set by ShutdownSession() before xrRequestExitSession: the EXITING that follows is Dolphin's.
  std::atomic<bool> m_exit_requested{false};
  bool m_direct_present_active = false;  // Video thread only; see SetDirectPresentActive.
  u64 m_pose_generation = 0;             // Video thread only; see GetPoseGeneration.

  XrFrameState m_frame_state{XR_TYPE_FRAME_STATE};
  XrViewStateFlags m_view_state_flags = 0;

  // Cross-thread snapshots of the latest xrWaitFrame result (see accessors above).
  std::atomic<XrTime> m_predicted_display_time_snapshot{0};
  std::atomic<int64_t> m_predicted_display_period_snapshot{0};
  std::atomic<bool> m_should_render_snapshot{false};

  // ---- XR input thread ----
  // Polls the controllers (xrSyncActions and the pose locates) at GFX_VR_INPUT_POLL_HZ on its
  // own thread. The frame loop only runs at the game's frame rate (30 Hz in Skyward Sword on
  // PC), far too slow for a MotionPlus sword swing. Started with the session's input actions;
  // while it is not running, WaitFrame polls once per frame instead.
  void StartInputThread();
  void StopInputThread();
  bool IsInputThreadActive() const
  {
    return m_input_thread_running.load(std::memory_order_acquire);
  }
  void InputThreadLoop();
  // The input thread owns the input state while it runs and resets it itself when the session
  // stops; the frame thread's session-state handling resets it otherwise.
  void ResetInputActionsStateUnlessPolling();
  std::thread m_input_thread;
  std::atomic<bool> m_input_thread_running{false};
  std::atomic<bool> m_input_thread_should_exit{false};
  // Polling thread only: UpdateHaptics and the diagnostic log are throttled by time.
  u64 m_last_haptics_update_us = 0;
  u64 m_last_input_log_us = 0;

  // ---- XR pacing thread state ----
  void FrameThreadLoop();

  struct PublishedXRFrame
  {
    // Swapchain generation the content was rendered into.
    u64 generation = 0;
    bool is_quad = false;
    std::array<XrCompositionLayerProjectionView, 2> views{};
    XrCompositionLayerFlags layer_flags = 0;
    // Flat panel: quad_count quads (1 for both eyes, or left + right).
    std::array<XrCompositionLayerQuad, 2> quads{
        {{XR_TYPE_COMPOSITION_LAYER_QUAD}, {XR_TYPE_COMPOSITION_LAYER_QUAD}}};
    uint32_t quad_count = 0;
  };

  std::thread m_frame_thread;
  std::atomic<bool> m_frame_thread_running{false};
  // 5 s pacing windows in a row without a new frame from the running game (pacing thread only).
  u32 m_stall_windows = 0;
  std::atomic<bool> m_frame_thread_should_exit{false};
  std::mutex m_publish_mutex;
  std::condition_variable m_publish_cv;
  PublishedXRFrame m_published_frame;  // guarded by m_publish_mutex
  uint64_t m_publish_serial = 0;       // guarded by m_publish_mutex
  // >0 while the video thread is mid release-images/publish-poses (see handoff helpers).
  std::atomic<int> m_video_handoff_active{0};

  // Frame interpolation replays (see ReplayRequest). The request and the serials are guarded by
  // m_publish_mutex; m_replay_request_pending lets the video thread poll without the lock.
  std::atomic<bool> m_replay_available{false};
  std::atomic<bool> m_replay_request_pending{false};
  ReplayRequest m_replay_request;
  u64 m_replay_request_serial = 0;
  u64 m_replay_answer_serial = 0;
  // Pacing thread, frame-first mode: asks the video thread for a replay drawn from this headset
  // frame's views. Returns whether the GPU thread must be woken for a new request;
  // *out_serial is the request to wait for (0 = none, the views could not be located).
  bool RequestReplayForFrame(XrTime display_time, u64* out_serial);
  // The replays' views through tracking loss (RequestReplayForFrame's thread only).
  TrackedViews m_replay_tracked_views;
  // Set while the video thread submits a replay (GetPresentEyeViews).
  const std::array<XREyeView, 2>* m_replay_submit_views = nullptr;

  // OpenXR input action set used to expose VR controller input to Dolphin's
  // regular controller mapping UI.
  XrActionSet m_input_action_set = XR_NULL_HANDLE;
  std::array<XrPath, 2> m_input_hand_paths{XR_NULL_PATH, XR_NULL_PATH};
  XrPath m_index_controller_profile = XR_NULL_PATH;
  XrAction m_action_primary_click = XR_NULL_HANDLE;
  XrAction m_action_secondary_click = XR_NULL_HANDLE;
  XrAction m_action_button_3_click = XR_NULL_HANDLE;
  XrAction m_action_button_4_click = XR_NULL_HANDLE;
  XrAction m_action_menu_click = XR_NULL_HANDLE;
  XrAction m_action_shoulder_click = XR_NULL_HANDLE;
  XrAction m_action_thumbstick_click = XR_NULL_HANDLE;
  XrAction m_action_trigger_click = XR_NULL_HANDLE;
  XrAction m_action_squeeze_click = XR_NULL_HANDLE;
  XrAction m_action_trigger_value = XR_NULL_HANDLE;
  XrAction m_action_squeeze_value = XR_NULL_HANDLE;
  XrAction m_action_squeeze_force = XR_NULL_HANDLE;
  XrAction m_action_thumbstick_x = XR_NULL_HANDLE;
  XrAction m_action_thumbstick_y = XR_NULL_HANDLE;
  XrAction m_action_trackpad_x = XR_NULL_HANDLE;
  XrAction m_action_trackpad_y = XR_NULL_HANDLE;
  XrAction m_action_trackpad_force = XR_NULL_HANDLE;
  XrAction m_action_aim_pose = XR_NULL_HANDLE;
  XrAction m_action_grip_pose = XR_NULL_HANDLE;
  XrAction m_action_haptic = XR_NULL_HANDLE;
  std::array<XrSpace, 2> m_aim_spaces{XR_NULL_HANDLE, XR_NULL_HANDLE};
  std::array<XrSpace, 2> m_grip_spaces{XR_NULL_HANDLE, XR_NULL_HANDLE};
  std::array<bool, 2> m_haptics_active{false, false};
  // Until when (Common::Timer::NowUs) a one-shot UI pulse is playing; game rumble must not
  // stop it early.
  std::array<u64, 2> m_haptic_pulse_until_us{};

  // In-game VR menu gate (input thread only, see UpdateMenuGate).
  struct MenuGateState
  {
    Common::VR::OpenXRMenuInput input;
    bool release_pending = false;
    bool previous_toggle = false;
    bool previous_close = false;
    std::array<bool, 2> select_held{};
    // A hand's select only counts after it was seen released while the menu is open, so a
    // trigger held in game does not click the moment the panel appears.
    std::array<bool, 2> select_armed{};
    // Common::Timer::NowUs of the previous update, for the time-based scroll.
    u64 last_update_us = 0;
  };
  MenuGateState m_menu_gate;
  enum class MenuRequest : int
  {
    None,
    Open,
    Close,
  };
  std::atomic<MenuRequest> m_menu_request{MenuRequest::None};
  std::atomic<bool> m_menu_binding_capture{false};
  std::atomic<bool> m_menu_kept_open{false};
  std::atomic<bool> m_menu_triggers_only{false};
  std::atomic<u64> m_menu_last_present_us{0};
  // Panel layer shown by EndFrameDetached. m_menu_layer_serial is the open serial the layer may
  // be shown for (0 = closed); SetMenuLayer calls for an older serial are dropped.
  std::mutex m_menu_debug_pointer_mutex;
  MenuDebugPointer m_menu_debug_pointer;
  u64 m_menu_debug_pointer_time_us = 0;
  std::mutex m_menu_layer_mutex;
  bool m_menu_layer_visible = false;
  uint32_t m_menu_layer_serial = 0;
  XrCompositionLayerQuad m_menu_layer{XR_TYPE_COMPOSITION_LAYER_QUAD};
  std::optional<XrCompositionLayerQuad> m_menu_handle;
  std::array<XrCompositionLayerQuad, 2> m_menu_beams{};
  uint32_t m_menu_beam_count = 0;
  // Shown by EndFrameDetached while it has quads.
  std::mutex m_screen_overlay_mutex;
  ScreenOverlay m_screen_overlay;
  // The head's position at the last frame it could be located for (ScreenAnchor::HeadPosition).
  XrVector3f m_screen_overlay_head{};
  u64 m_recenter_generation = 0;  // Video thread only.
  std::array<XrPath, 2> m_logged_interaction_profiles{XR_NULL_PATH, XR_NULL_PATH};

  std::array<XrViewConfigurationView, 2> m_view_config_views{};
  // The runtime's recommended sizes before the resolution scale.
  std::array<XrViewConfigurationView, 2> m_recommended_view_config_views{};
  float m_eye_resolution_scale = 1.0f;
  float m_failed_eye_resolution_scale = 0.0f;  // Video thread only.
  // The mode the eye swapchains were made for (see UpdateSwapchainMode). Video thread only.
  bool m_swapchains_flat = false;
  bool m_swapchain_mode_switch_failed = false;
  // Swapchain generation whose flat panel images were rendered (NoteFlatImagesRendered).
  u64 m_flat_rendered_generation = ~u64{0};
  void ApplyEyeResolutionScale(float scale);

  // Eye swapchain generations (see IsSwapchainGenerationRetired).
  std::atomic<u64> m_swapchain_generation{0};
  mutable std::mutex m_generation_mutex;
  u64 m_last_submitted_generation = 0;
  u32 m_end_frames_with_generation = 0;

  // Parks the pacing thread between frames (outside the Wait/Begin/End protocol) so the video
  // thread can swap swapchains. The thread keeps its last frame to re-submit afterwards.
  bool PauseFrameThread();
  void ResumeFrameThread();
  std::atomic<bool> m_frame_thread_pause_requested{false};
  bool m_frame_thread_paused = false;  // Guarded by m_publish_mutex.
  std::array<XrView, 2> m_views{};
  std::vector<XrEnvironmentBlendMode> m_supported_blend_modes;
  // LocateViews' views through tracking loss; m_eye_views adds the agent's head pose to them.
  TrackedViews m_tracked_views;
  // LocateViews ran in this session (AimMapping::valid).
  bool m_views_located = false;
  std::array<XREyeView, 2> m_eye_views{};
  // Copy of m_eye_views[0].pose for UpdateInputActions, which runs on the pacing thread while
  // LocateViews rewrites m_eye_views on the video thread.
  mutable std::mutex m_input_head_pose_mutex;
  XrPosef m_input_head_pose{};
  // The head's centre (between the eyes) with the left eye's orientation, for the agent's hands.
  XrPosef m_input_head_center{};
  // The eyes' fields of view and orientations relative to m_input_head_pose's (for the patches'
  // vr.eye_view), with the poses.
  std::array<Common::VR::OpenXREyeViewState, 2> m_input_eye_views{};
  std::array<XREyeView, 2> m_rendered_eye_views{};
  std::array<XREyeView, 2> m_submitted_eye_views{};

  // XFB pose stamps (see StampXFBPose). Small ring keyed by XFB address: games cycle
  // 2-3 XFB buffers, and VI duplicate presents must find the pose of an OLDER XFB
  // even after a newer copy landed. serial == 0 marks an empty slot.
  struct XFBPoseStamp
  {
    uint32_t xfb_addr = 0;
    uint64_t serial = 0;
    std::array<XREyeView, 2> views{};
  };
  std::array<XFBPoseStamp, 8> m_xfb_pose_stamps{};
  size_t m_xfb_pose_stamp_next = 0;
  uint64_t m_xfb_pose_stamp_serial = 0;
  std::array<XREyeView, 2> m_present_eye_views{};
  bool m_present_eye_views_valid = false;
  XrTime m_last_predicted_display_time = 0;
  std::atomic<double> m_estimated_display_period_ms{0.0};
  std::atomic<float> m_startup_display_refresh_rate_hz{0.0f};

  // "Home" head-center position, recorded from the first stable tracked pose.
  // All positional tracking is relative to this to avoid floor-level offsets.
  mutable bool m_home_set{false};
  mutable XrVector3f m_home_position{0.f, 0.f, 0.f};
  std::atomic<bool> m_recenter_requested{false};
  std::atomic<float> m_agent_look_yaw_deg{0.0f};
  std::atomic<float> m_agent_look_pitch_deg{0.0f};
  std::atomic<float> m_agent_look_roll_deg{0.0f};
  // LatchGameCameraPitch: read on the video thread, used on the input thread too.
  std::atomic<float> m_game_camera_pitch{0.0f};

  // SetAgentPose: the head, then the left and right hands.
  void ApplyAgentHeadPose();
  // The agent's head pose applied to given views (m_eye_views for ApplyAgentHeadPose).
  void ApplyAgentHeadPoseTo(std::array<XREyeView, 2>& views) const;
  std::optional<XrPosef> GetAgentHandPose(size_t hand) const;
  mutable std::mutex m_agent_pose_mutex;
  std::array<std::optional<AgentPose>, 3> m_agent_poses;
  std::atomic<bool> m_agent_poses_active{false};
  std::array<std::optional<AgentControls>, 2> m_agent_controls;
  std::atomic<bool> m_agent_controls_active{false};

  // Flat panel state. The anchor (head center + heading) is captured lazily on the video
  // thread and invalidated on recenter; the pose is rebuilt from it with the live screen
  // distance. Guarded by a mutex because the input thread raycasts against it. The composition
  // layer members give stable storage across the xrEndFrame call that references them.
  std::atomic<float> m_flat_screen_aspect{16.0f / 9.0f};
  mutable std::mutex m_flat_screen_anchor_mutex;
  mutable std::optional<PanelMath::YawAnchor> m_flat_screen_anchor;
  std::array<XrCompositionLayerQuad, 2> m_flat_quad_layers{
      {{XR_TYPE_COMPOSITION_LAYER_QUAD}, {XR_TYPE_COMPOSITION_LAYER_QUAD}}};
};

// Global instance — created by the backend during VideoBackend::Initialize().
extern std::unique_ptr<OpenXRManager> g_openxr;

}  // namespace VR

#endif  // ENABLE_VR
