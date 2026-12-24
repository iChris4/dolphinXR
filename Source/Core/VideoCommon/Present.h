// Copyright 2023 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include "Common/Flag.h"
#include "Common/MathUtil.h"

#include "VideoCommon/OnScreenUIKeyMap.h"
#include "VideoCommon/TextureCacheBase.h"
#include "VideoCommon/TextureConfig.h"
#include "VideoCommon/VideoCommon.h"

#include <array>
#include <memory>
#include <mutex>
#include <tuple>

class AbstractTexture;
struct SurfaceInfo;
enum class DolphinKey;
#ifdef ENABLE_VR
namespace VR
{
class VRMenu;
class VRScreenOverlay;
struct XREyeView;
}  // namespace VR
#endif

namespace VideoCommon
{
class OnScreenUI;
class PostProcessing;

// Presenter is a class that deals with putting the final XFB on the screen.
// It also handles the ImGui UI and post-processing.
class Presenter
{
public:
  using ClearColor = std::array<float, 4>;

  Presenter();
  virtual ~Presenter();

  void ViSwap(u32 xfb_addr, u32 fb_width, u32 fb_stride, u32 fb_height, u64 ticks,
              TimePoint presentation_time);
  void ImmediateSwap(u32 xfb_addr, u32 fb_width, u32 fb_stride, u32 fb_height);

  void SetNextSwapEstimatedTime(u64 ticks, TimePoint host_time);

  void Present(PresentInfo* present_info = nullptr);
  // Re-presents the last frame while emulation is paused (see FifoManager::RunPausedPresent),
  // taking a requested screenshot from it since no new frame will come.
  void PresentWhilePaused();
  void ClearLastXfbId() { m_last_xfb_id = std::numeric_limits<u64>::max(); }

  bool Initialize();

  void ConfigChanged(u32 changed_bits);

  // Window resolution (display resolution if fullscreen)
  int GetBackbufferWidth() const { return m_backbuffer_width; }
  int GetBackbufferHeight() const { return m_backbuffer_height; }
  float GetBackbufferScale() const { return m_backbuffer_scale; }
  u32 AutoIntegralScale() const;
  AbstractTextureFormat GetBackbufferFormat() const { return m_backbuffer_format; }
  void SetSuggestedWindowSize(int width, int height);
  void SetBackbuffer(int backbuffer_width, int backbuffer_height);
  void SetBackbuffer(SurfaceInfo info);
  void OnBackbufferSet(bool size_changed, bool is_first_set);

  void UpdateDrawRectangle();

  // Get the amount of pixels the given rect should be cropped on all sides from custom cropping.
  MathUtil::Rectangle<int> GetCustomCrop(const MathUtil::Rectangle<int>& rect) const;

  // Crop the given rectangle by the custom cropping.
  MathUtil::Rectangle<int> AdjustForCustomCrop(const MathUtil::Rectangle<int>& rect) const;

  // Modify an aspect ratio by the aspect ratio change that custom cropping will apply.
  float AdjustAspectRatioForCustomCrop(float input_aspect_ratio) const;

  // Returns the target aspect ratio the XFB output should be drawn with.
  // apply_stereo_layout = false leaves out the side-by-side / top-and-bottom window layout
  // (full per-eye resolution), giving the aspect of one eye's picture.
  float CalculateDrawAspectRatio(bool allow_stretch = true, bool apply_stereo_layout = true) const;

  // Crops the target rectangle to the framebuffer dimensions, reducing the size of the source
  // rectangle if it is greater. Works even if the source and target rectangles don't have a
  // 1:1 pixel mapping, scaling as appropriate.
  void AdjustRectanglesToFitBounds(MathUtil::Rectangle<int>* target_rect,
                                   MathUtil::Rectangle<int>* source_rect, int fb_width,
                                   int fb_height);

  void ReleaseXFBContentLock();

  // Draws the specified XFB buffer to the screen, performing any post-processing.
  // Assumes that the backbuffer has already been bound and cleared.
  virtual void RenderXFBToScreen(const MathUtil::Rectangle<int>& target_rc,
                                 const AbstractTexture* source_texture,
                                 const MathUtil::Rectangle<int>& source_rc);

  VideoCommon::PostProcessing* GetPostProcessor() const { return m_post_processor.get(); }
  // Final surface changing
  // This is called when the surface is resized (WX) or the window changes (Android).
  void ChangeSurface(void* new_surface_handle);
  void ResizeSurface();
  bool SurfaceResizedTestAndClear() { return m_surface_resized.TestAndClear(); }
  bool SurfaceChangedTestAndClear() { return m_surface_changed.TestAndClear(); }
  void* GetNewSurfaceHandle();

  void SetKeyMap(const DolphinKeyMap& key_map);

  void SetKey(u32 key, bool is_down, const char* chars);
  void SetMousePos(float x, float y);
  void SetMousePress(u32 button_mask);

  int FrameCount() const { return m_frame_count; }

#ifdef ENABLE_VR
  // Video thread: the XFB being presented (two layers in StereoMode::OpenXR) and its source
  // rectangle, for the agent server's screenshot readback.
  const AbstractTexture* GetCurrentXFBTexture() const
  {
    return m_xfb_entry ? m_xfb_entry->texture.get() : nullptr;
  }
  const MathUtil::Rectangle<int>& GetCurrentXFBRect() const { return m_xfb_rect; }
  // VR frame interpolation: blits a replay's two-layer XFB into the eye images and publishes it
  // with the views it was drawn from. Returns whether the frame was published.
  bool SubmitOpenXRReplayFrame(const AbstractTexture* source_texture,
                               const MathUtil::Rectangle<int>& source_rc,
                               const std::array<VR::XREyeView, 2>& views);
  // Frame interpolation on a monitor: shows a replay's XFB in the window, as Present() shows the
  // game's (crop, aspect, post-processing, on-screen messages). Utility drawing must be on.
  bool PresentFrameInterpolationReplay(const AbstractTexture* source_texture,
                                       const MathUtil::Rectangle<int>& source_rc);
#endif

  void DoState(PointerWrap& p);

  const MathUtil::Rectangle<int>& GetTargetRectangle() const { return m_target_rectangle; }

private:
  // Fetches the XFB texture from the texture cache.
  // Returns true the contents have changed since last time
  bool FetchXFB(u32 xfb_addr, u32 fb_width, u32 fb_stride, u32 fb_height, u64 ticks);

  void ProcessFrameDumping(u64 ticks) const;

  void OnBackBufferSizeChanged();

  // Scales a raw XFB resolution to the target (display) aspect ratio,
  // also accounting for crop and other minor adjustments
  std::tuple<int, int> CalculateOutputDimensions(int width, int height,
                                                 bool allow_stretch = true) const;
  std::tuple<float, float> ApplyStandardAspectCrop(float width, float height,
                                                   bool allow_stretch = true) const;
  // Scales a raw XFB resolution to the target (display) aspect ratio
  std::tuple<float, float> ScaleToDisplayAspectRatio(int width, int height,
                                                     bool allow_stretch = true) const;

  // Use this to convert a single target rectangle to two stereo rectangles
  std::tuple<MathUtil::Rectangle<int>, MathUtil::Rectangle<int>>
  ConvertStereoRectangle(const MathUtil::Rectangle<int>& rc) const;

#ifdef ENABLE_VR
  // Legacy synchronous frame flow (UseXRPacingThread = false): runs xrWaitFrame +
  // xrBeginFrame (+ LocateViews) inline on the presenting thread.
  bool StartOpenXRFrameNow(double* wait_frame_ms = nullptr, double* locate_views_ms = nullptr,
                           bool do_locate_views = true);
  // Per-game-frame VR upkeep after a present: refresh eye poses for the next game frame
  // (and, on the legacy path, pre-begin the next XR frame). Also clears the EFB.
  void PrepareNextOpenXRFrame();
  // Sets m_openxr_eyes_rendered when both eye images were rendered and released.
  void BlitCurrentSourceToOpenXREyes(const AbstractTexture* source_texture,
                                     const MathUtil::Rectangle<int>& source_rc);
  // Flat panel path: blit the XFB into the panel image(s), one per eye when Dolphin's
  // stereoscopy rendered two layers, set the quad aspect and m_openxr_flat_stereo.
  void BlitCurrentSourceToOpenXRFlat(const AbstractTexture* source_texture,
                                     const MathUtil::Rectangle<int>& source_rc);
  // True when an OpenXR session is running but the game is shown on a flat panel
  // (vr_flat_screen, any stereo mode but StereoMode::OpenXR) rather than per-eye OpenXR stereo.
  bool IsOpenXRFlat() const;
  bool SubmitOpenXRFrameFromCurrentSource(const AbstractTexture* source_texture,
                                          const MathUtil::Rectangle<int>& source_rc,
                                          bool blit_source);
#endif

  std::mutex m_swap_mutex;

  // Backbuffer (window) size and render area
  int m_backbuffer_width = 0;
  int m_backbuffer_height = 0;
  float m_backbuffer_scale = 1.0f;
  AbstractTextureFormat m_backbuffer_format = AbstractTextureFormat::Undefined;

  void* m_new_surface_handle = nullptr;
  Common::Flag m_surface_changed;
  Common::Flag m_surface_resized;

  // The presentation rectangle.
  // Width and height correspond to the final output resolution.
  // Offsets imply black borders (if the window aspect ratio doesn't match the game's one).
  MathUtil::Rectangle<int> m_target_rectangle = {};

  u32 m_auto_resolution_scale = 1;

  RcTcacheEntry m_xfb_entry;
  // Internal resolution multiplier scaled XFB size
  MathUtil::Rectangle<int> m_xfb_rect{0, 0, MAX_XFB_WIDTH, MAX_XFB_HEIGHT};

  // Tracking of XFB textures so we don't render duplicate frames.
  u64 m_last_xfb_id = std::numeric_limits<u64>::max();

  // These will be set on the first call to SetSuggestedWindowSize.
  int m_last_window_request_width = 0;
  int m_last_window_request_height = 0;

  std::unique_ptr<VideoCommon::PostProcessing> m_post_processor;
  std::unique_ptr<VideoCommon::OnScreenUI> m_onscreen_ui;

  u64 m_frame_count = 0;
  u64 m_present_count = 0;

  // XFB tracking
  u64 m_last_xfb_ticks = 0;
  u32 m_last_xfb_addr = 0;
  // Native XFB width
  u32 m_last_xfb_width = MAX_XFB_WIDTH;
  u32 m_last_xfb_stride = 0;
  // Native XFB height
  u32 m_last_xfb_height = MAX_XFB_HEIGHT;

  Common::EventHook m_config_changed;
  Common::EventHook m_end_field_hook;

  // Updates state for the SmoothEarlyPresentation setting if enabled.
  // Returns the desired presentation time regardless.
  TimePoint GetUpdatedPresentationTime(TimePoint intended_presentation_time);

  // Used by the SmoothEarlyPresentation setting.
  DT m_presentation_time_offset{};

  // Calculated from the previous swap time and current refresh rate.
  // Can be used for presentation of ImmediateXFB swaps which don't have timing information.
  u64 m_next_swap_estimated_ticks = 0;
  TimePoint m_next_swap_estimated_time{Clock::now()};

  std::atomic_bool m_immediate_swap_happened_this_field{};

#ifdef ENABLE_VR
  // Legacy synchronous flow: true when the next XR frame was already pre-begun after
  // the previous present.
  bool m_openxr_frame_prepared = false;
  // This present rendered the eye images (BlitCurrentSourceToOpenXREyes). Without them there
  // is nothing new to publish: no XFB, or a mono one such as the XFB a savestate rebuilds from
  // RAM while paused (a mono XFB the game keeps presenting goes to the flat panel instead, see
  // m_openxr_mono_frames). The eye swapchains of D3D12's layered path never hold a released
  // image, so publishing them would get XR_ERROR_LAYER_INVALID at every paused present.
  bool m_openxr_eyes_rendered = false;
  // The flat panel images last rendered were a stereo pair (one per eye swapchain), so the
  // panel is submitted as a left and a right quad. Kept while a present renders no panel image.
  bool m_openxr_flat_stereo = false;
  // New frames in a row (VI duplicates not counted) whose XFB has one layer, and how many of them
  // make a VR stereo session show the mono frame on the flat panel
  // (SubmitOpenXRFrameFromCurrentSource): two in play, ten after a savestate load. A load presents
  // a few mono XFBs rebuilt from RAM: the one it re-displays, then the game's other XFB buffers
  // until it has copied a frame into each again (Rogue Leader: two more).
  static constexpr u32 OPENXR_MONO_PANEL_FRAMES = 2;
  static constexpr u32 OPENXR_MONO_PANEL_FRAMES_AFTER_LOAD = 10;
  u32 m_openxr_mono_frames = 0;
  u32 m_openxr_mono_frames_needed = OPENXR_MONO_PANEL_FRAMES;
  // While the panel shows them, the frames are drawn as the console draws them
  // (VR::SetVRNativeFrames), so the first two-layer frames after the panel were drawn that way
  // too, the second in part when the XFB is presented after the next frame began: the panel shows
  // this many of them before the session goes back to stereo.
  static constexpr u32 OPENXR_PANEL_EXIT_FRAMES = 2;
  u32 m_openxr_panel_exit_frames = 0;
  double m_last_openxr_wait_frame_ms = 0.0;
  double m_last_openxr_locate_views_ms = 0.0;
  // Rolling 5s window measuring how long the presenting (video/emu) thread spends
  // inside blocking XR calls; logged so the pacing-thread gain is quantifiable.
  u64 m_openxr_timing_window_start_us = 0;
  u32 m_openxr_timing_frames = 0;
  double m_openxr_timing_wait_ms = 0.0;
  double m_openxr_timing_locate_ms = 0.0;
  // In-game VR settings menu, created with the first VR present.
  std::unique_ptr<VR::VRMenu> m_vr_menu;
  std::unique_ptr<VR::VRScreenOverlay> m_vr_screen_overlay;
  // Live eye resolution changes (GFX_VR_RESOLUTION_SCALE): applied once the value has been
  // stable for a moment, since the desktop slider writes every step while it is dragged.
  void UpdateEyeResolutionScale();
  float m_pending_eye_resolution_scale = 0.0f;
  u64 m_pending_eye_resolution_since_us = 0;
  // Live switch between VR stereo and the flat screen: rebuilds the eye swapchains for the new
  // mode (see OpenXRManager::UpdateSwapchainMode).
  void UpdateOpenXRSwapchainMode();
#endif
};

}  // namespace VideoCommon

extern std::unique_ptr<VideoCommon::Presenter> g_presenter;
