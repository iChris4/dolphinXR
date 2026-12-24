// Copyright 2026 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include "DolphinQt/Settings/VRPane.h"

#include <QCheckBox>
#include <QClipboard>
#include <QGridLayout>
#include <QGroupBox>
#include <QGuiApplication>
#include <QHBoxLayout>
#include <QLabel>
#include <QLineEdit>
#include <QMessageBox>
#include <QPushButton>
#include <QTabWidget>
#include <QTimer>
#include <QVBoxLayout>

#include "Common/Config/Config.h"
#ifdef ENABLE_VR
#include "Core/AgentServer/AgentServer.h"
#endif
#include "Core/Config/GraphicsSettings.h"
#include "Core/Config/MainSettings.h"
#include "Core/ConfigManager.h"
#include "Core/Core.h"
#include "Core/System.h"

#include "DolphinQt/Config/ConfigControls/ConfigBool.h"
#include "DolphinQt/Config/ConfigControls/ConfigChoice.h"
#include "DolphinQt/Config/ConfigControls/ConfigFloatSlider.h"
#include "DolphinQt/Config/ConfigControls/ConfigInteger.h"
#include "DolphinQt/Config/ConfigControls/ConfigSlider.h"
#include "DolphinQt/Config/ConfigControls/ConfigText.h"
#include "DolphinQt/Config/HideObjectAddEditDialog.h"
#include "DolphinQt/Debugger/ShaderHunterWidget.h"
#include "DolphinQt/Settings.h"
#include "VideoCommon/HideObjectEngine.h"
#include "VideoCommon/ShaderHunter.h"
#include "VideoCommon/VideoConfig.h"

VRPane::VRPane(QWidget* parent) : QWidget(parent)
{
  auto* main_layout = new QVBoxLayout;
  auto* tabs = new QTabWidget(this);
  auto* general_tab = new QWidget(this);
  auto* general_layout = new QVBoxLayout;
  auto* hack_tab = new QWidget(this);
  auto* hack_layout = new QVBoxLayout;
  auto* tools_tab = new QWidget(this);
  auto* tools_tab_layout = new QVBoxLayout;

  general_tab->setLayout(general_layout);
  hack_tab->setLayout(hack_layout);
  tools_tab->setLayout(tools_tab_layout);
  tabs->addTab(general_tab, tr("General"));
  tabs->addTab(hack_tab, tr("Advanced"));
  tabs->addTab(tools_tab, tr("Tools"));

  auto* openxr_group = new QGroupBox(tr("OpenXR"));
  auto* openxr_layout = new QGridLayout;
  openxr_group->setLayout(openxr_layout);
  auto* camera_group = new QGroupBox(tr("Camera"));
  auto* camera_layout = new QGridLayout;
  camera_group->setLayout(camera_layout);
  auto* virtual_screen_group = new QGroupBox(tr("Virtual Screen"));
  auto* virtual_screen_layout = new QGridLayout;
  virtual_screen_group->setLayout(virtual_screen_layout);
  auto* framerate_group = new QGroupBox(tr("Framerate"));
  auto* framerate_layout = new QGridLayout;
  framerate_group->setLayout(framerate_layout);
  auto* rendering_group = new QGroupBox(tr("Rendering"));
  auto* rendering_layout = new QGridLayout;
  rendering_group->setLayout(rendering_layout);
  auto* passthrough_group = new QGroupBox(tr("Passthrough"));
  auto* passthrough_layout = new QGridLayout;
  passthrough_group->setLayout(passthrough_layout);

  m_enable_openxr = new ConfigBool(tr("Enable VR"), Config::GFX_VR_ENABLE_OPENXR);
  m_flat_screen = new ConfigBool(tr("Flat Screen"), Config::GFX_VR_FLAT_SCREEN);
  m_library_at_start =
      new ConfigBool(tr("Open the Game Library at Start"), Config::GFX_VR_LIBRARY_AT_START);
  m_library_after_game = new ConfigBool(tr("Return to the Game Library After a VR Game"),
                                        Config::GFX_VR_LIBRARY_AFTER_GAME);
  m_reference_space_mode = new ConfigChoiceMap<OpenXRReferenceSpaceMode>(
      {{tr("LOCAL"), OpenXRReferenceSpaceMode::Local},
       {tr("STAGE + Height"), OpenXRReferenceSpaceMode::StageHeight},
       {tr("STAGE"), OpenXRReferenceSpaceMode::Stage}},
      Config::GFX_VR_REFERENCE_SPACE_MODE);
  m_tracking_mode = new ConfigChoiceMap<OpenXRTrackingMode>(
      {{tr("6DoF"), OpenXRTrackingMode::Full6DoF},
       {tr("3DoF"), OpenXRTrackingMode::Rotation3DoF},
       {tr("None"), OpenXRTrackingMode::None}},
      Config::GFX_VR_TRACKING_MODE);
  m_use_vulkan_multiview = new ConfigBool(tr("Use Vulkan Multiview"),
                                          Config::GFX_VR_USE_VULKAN_MULTIVIEW);
  // Exponential scale: precise near the minimum, while still reaching large values at the far end.
  m_units_per_meter = new ConfigFloatSlider(Config::GFX_VR_UNITS_PER_METER_MIN,
                                            Config::GFX_VR_UNITS_PER_METER_MAX,
                                            Config::GFX_VR_UNITS_PER_METER,
                                            Config::GFX_VR_UNITS_PER_METER_STEP, nullptr,
                                            ConfigFloatSlider::ScaleMode::Exponential);
  m_units_per_meter_value = new QLabel();
  m_enable_lean_back_angle =
      new ConfigBool(tr("Lean Back Angle (deg)"), Config::GFX_VR_ENABLE_LEAN_BACK_ANGLE);
  m_enable_lean_back_angle->setToolTip(
      tr("When unchecked, ignores the Lean Back Angle value below and applies no pitch offset."));
  m_lean_back_angle = new ConfigFloatSlider(Config::GFX_VR_LEAN_BACK_ANGLE_MIN,
                                            Config::GFX_VR_LEAN_BACK_ANGLE_MAX,
                                            Config::GFX_VR_LEAN_BACK_ANGLE,
                                            Config::GFX_VR_LEAN_BACK_ANGLE_STEP);
  m_lean_back_angle_value = new QLabel();
  m_enable_camera_forward =
      new ConfigBool(tr("Camera Forward (m)"), Config::GFX_VR_ENABLE_CAMERA_FORWARD);
  m_enable_camera_forward->setToolTip(
      tr("When unchecked, ignores the Camera Forward value below and applies no "
         "forward/backward offset."));
  m_camera_forward = new ConfigFloatSlider(Config::GFX_VR_CAMERA_FORWARD_MIN,
                                           Config::GFX_VR_CAMERA_FORWARD_MAX,
                                           Config::GFX_VR_CAMERA_FORWARD,
                                           Config::GFX_VR_CAMERA_FORWARD_STEP);
  m_camera_forward_value = new QLabel();
  m_enable_camera_height =
      new ConfigBool(tr("Camera Height (m)"), Config::GFX_VR_ENABLE_CAMERA_HEIGHT);
  m_enable_camera_height->setToolTip(
      tr("When unchecked, ignores the Camera Height value below and applies no vertical "
         "offset."));
  m_camera_height = new ConfigFloatSlider(Config::GFX_VR_CAMERA_HEIGHT_MIN,
                                          Config::GFX_VR_CAMERA_HEIGHT_MAX,
                                          Config::GFX_VR_CAMERA_HEIGHT,
                                          Config::GFX_VR_CAMERA_HEIGHT_STEP);
  m_camera_height_value = new QLabel();
  m_enable_camera_anchor = new ConfigBool(tr("Camera Anchor"), Config::GFX_VR_ENABLE_CAMERA_ANCHOR);
  m_enable_camera_anchor->setToolTip(
      tr("Let a \"Camera Anchor\" Elements Group Override move the VR camera to a game\n"
         "element's position (e.g. a character's head for first-person view). When no\n"
         "anchor override matches, or this is disabled, the camera stays at the default\n"
         "position."));
  m_camera_anchor_smoothing = new ConfigFloatSlider(Config::GFX_VR_CAMERA_ANCHOR_SMOOTHING_MIN,
                                                    Config::GFX_VR_CAMERA_ANCHOR_SMOOTHING_MAX,
                                                    Config::GFX_VR_CAMERA_ANCHOR_SMOOTHING,
                                                    Config::GFX_VR_CAMERA_ANCHOR_SMOOTHING_STEP);
  m_camera_anchor_smoothing->setToolTip(
      tr("How much the anchored camera resists the element's movement each frame.\n"
         "0.00 follows the element rigidly (transmits every animation bob);\n"
         "higher values smooth the motion for comfort."));
  m_camera_anchor_smoothing_value = new QLabel();
  m_enable_controller_anchor =
      new ConfigBool(tr("Controller Anchor"), Config::GFX_VR_ENABLE_CONTROLLER_ANCHOR);
  m_enable_controller_anchor->setToolTip(
      tr("Let \"Controller Anchor\" Elements Group Overrides reposition game elements to a\n"
         "VR controller (e.g. a sword on the right hand). Position only; the element keeps\n"
         "its game orientation. When no override matches, or this is disabled, elements\n"
         "render where the game put them."));

  openxr_layout->addWidget(m_enable_openxr, 0, 0, 1, 3);

  m_passthrough = new ConfigBool(tr("Enable Passthrough"), Config::GFX_VR_PASSTHROUGH);
  m_passthrough_remove_black_bg =
      new ConfigBool(tr("Reveal Unrendered Areas"), Config::GFX_VR_PASSTHROUGH_REMOVE_BLACK_BG);
  m_passthrough_remove_black_clears = new ConfigBool(
      tr("Remove Black EFB Clears"), Config::GFX_VR_PASSTHROUGH_REMOVE_BLACK_CLEARS);
  m_passthrough_sky = new ConfigBool(tr("Sky as Passthrough"), Config::GFX_VR_PASSTHROUGH_SKY);
  m_passthrough_scene_opacity =
      new ConfigFloatSlider(Config::GFX_VR_PASSTHROUGH_SCENE_OPACITY_MIN,
                            Config::GFX_VR_PASSTHROUGH_SCENE_OPACITY_MAX,
                            Config::GFX_VR_PASSTHROUGH_SCENE_OPACITY,
                            Config::GFX_VR_PASSTHROUGH_SCENE_OPACITY_STEP);
  m_passthrough_scene_opacity_value = new QLabel();
  m_passthrough_scene_opacity_value->setText(
      QString::asprintf("%.2f", m_passthrough_scene_opacity->GetValue()));
  connect(m_passthrough_scene_opacity, &ConfigFloatSlider::valueChanged, this, [this] {
    m_passthrough_scene_opacity_value->setText(
        QString::asprintf("%.2f", m_passthrough_scene_opacity->GetValue()));
  });
  m_passthrough_coverage_mode = new ConfigChoiceMap<VRPassthroughCoverageMode>(
      {{tr("Exact"), VRPassthroughCoverageMode::Exact},
       {tr("Fast"), VRPassthroughCoverageMode::Fast}},
      Config::GFX_VR_PASSTHROUGH_COVERAGE_MODE);

  openxr_layout->addWidget(new ConfigFloatLabel(tr("Units per Meter:"), m_units_per_meter), 1, 0);
  openxr_layout->addWidget(m_units_per_meter, 1, 1);
  openxr_layout->addWidget(m_units_per_meter_value, 1, 2);

  m_mirror_view = new ConfigChoiceMap<OpenXRMirrorView>(
      {{tr("Both Eyes"), OpenXRMirrorView::BothEyes},
       {tr("Left Eye"), OpenXRMirrorView::LeftEye},
       {tr("Right Eye"), OpenXRMirrorView::RightEye},
       {tr("None"), OpenXRMirrorView::None}},
      Config::GFX_VR_MIRROR_VIEW);
  openxr_layout->addWidget(new QLabel(tr("Desktop Mirror View:")), 2, 0);
  openxr_layout->addWidget(m_mirror_view, 2, 1, 1, 2);

  openxr_layout->addWidget(m_flat_screen, 3, 0, 1, 3);
#if defined(ENABLE_VR) && defined(HAS_VULKAN) && defined(_WIN32)
  openxr_layout->addWidget(m_library_at_start, 4, 0, 1, 3);
  openxr_layout->addWidget(m_library_after_game, 5, 0, 1, 3);
#else
  // The library only opens from the Tools menu (VR::WouldOpenXRStartSteamVR).
  m_library_at_start->hide();
  m_library_after_game->hide();
#endif

  camera_layout->addWidget(m_enable_lean_back_angle, 0, 0);
  camera_layout->addWidget(m_lean_back_angle, 0, 1);
  camera_layout->addWidget(m_lean_back_angle_value, 0, 2);
  camera_layout->addWidget(m_enable_camera_forward, 1, 0);
  camera_layout->addWidget(m_camera_forward, 1, 1);
  camera_layout->addWidget(m_camera_forward_value, 1, 2);
  camera_layout->addWidget(m_enable_camera_height, 2, 0);
  camera_layout->addWidget(m_camera_height, 2, 1);
  camera_layout->addWidget(m_camera_height_value, 2, 2);
  camera_layout->addWidget(m_enable_camera_anchor, 3, 0);
  camera_layout->addWidget(m_camera_anchor_smoothing, 3, 1);
  camera_layout->addWidget(m_camera_anchor_smoothing_value, 3, 2);
  camera_layout->addWidget(m_enable_controller_anchor, 4, 0);

  // With the exponential scale, small values need more decimals to read meaningfully while large
  // values don't; adapt the precision to the magnitude.
  const auto units_per_meter_text = [](float value) {
    return QString::asprintf(value < 10.0f ? "%.2f" : (value < 100.0f ? "%.1f" : "%.0f"), value);
  };
  m_units_per_meter_value->setText(units_per_meter_text(m_units_per_meter->GetValue()));
  connect(m_units_per_meter, &ConfigFloatSlider::valueChanged, this,
          [this, units_per_meter_text] {
            m_units_per_meter_value->setText(units_per_meter_text(m_units_per_meter->GetValue()));
          });
  m_lean_back_angle_value->setText(QString::asprintf("%.1f", m_lean_back_angle->GetValue()));
  connect(m_lean_back_angle, &ConfigFloatSlider::valueChanged, this, [this] {
    m_lean_back_angle_value->setText(QString::asprintf("%.1f", m_lean_back_angle->GetValue()));
  });
  m_camera_forward_value->setText(QString::asprintf("%.1f", m_camera_forward->GetValue()));
  connect(m_camera_forward, &ConfigFloatSlider::valueChanged, this, [this] {
    m_camera_forward_value->setText(QString::asprintf("%.1f", m_camera_forward->GetValue()));
  });
  m_camera_height_value->setText(QString::asprintf("%.1f", m_camera_height->GetValue()));
  connect(m_camera_height, &ConfigFloatSlider::valueChanged, this, [this] {
    m_camera_height_value->setText(QString::asprintf("%.1f", m_camera_height->GetValue()));
  });
  m_camera_anchor_smoothing_value->setText(
      QString::asprintf("%.2f", m_camera_anchor_smoothing->GetValue()));
  connect(m_camera_anchor_smoothing, &ConfigFloatSlider::valueChanged, this, [this] {
    m_camera_anchor_smoothing_value->setText(
        QString::asprintf("%.2f", m_camera_anchor_smoothing->GetValue()));
  });

  // Virtual screen settings
  m_virtual_screen =
      new ConfigBool(tr("Virtual Screen for 2D Content"), Config::GFX_VR_VIRTUAL_SCREEN);
  virtual_screen_layout->addWidget(m_virtual_screen, 0, 0, 1, 3);

  m_screen_distance = new ConfigFloatSlider(Config::GFX_VR_SCREEN_DISTANCE_MIN,
                                            Config::GFX_VR_SCREEN_DISTANCE_MAX,
                                            Config::GFX_VR_SCREEN_DISTANCE,
                                            Config::GFX_VR_SCREEN_DISTANCE_STEP);
  m_screen_distance_value = new QLabel();
  m_screen_size = new ConfigFloatSlider(Config::GFX_VR_SCREEN_SIZE_MIN,
                                        Config::GFX_VR_SCREEN_SIZE_MAX,
                                        Config::GFX_VR_SCREEN_SIZE,
                                        Config::GFX_VR_SCREEN_SIZE_STEP);
  m_screen_size_value = new QLabel();
  m_head_locked_curvature =
      new ConfigFloatSlider(Config::GFX_VR_HEAD_LOCKED_CURVATURE_MIN,
                            Config::GFX_VR_HEAD_LOCKED_CURVATURE_MAX,
                            Config::GFX_VR_HEAD_LOCKED_CURVATURE,
                            Config::GFX_VR_HEAD_LOCKED_CURVATURE_STEP);
  m_head_locked_curvature_value = new QLabel();

  virtual_screen_layout->addWidget(
      new ConfigFloatLabel(tr("Screen Distance (m):"), m_screen_distance), 3, 0);
  virtual_screen_layout->addWidget(m_screen_distance, 3, 1);
  virtual_screen_layout->addWidget(m_screen_distance_value, 3, 2);
  virtual_screen_layout->addWidget(new ConfigFloatLabel(tr("Screen Size (m):"), m_screen_size), 4,
                                   0);
  virtual_screen_layout->addWidget(m_screen_size, 4, 1);
  virtual_screen_layout->addWidget(m_screen_size_value, 4, 2);
  virtual_screen_layout->addWidget(
      new ConfigFloatLabel(tr("Head Locked Curvature:"), m_head_locked_curvature), 6, 0);
  virtual_screen_layout->addWidget(m_head_locked_curvature, 6, 1);
  virtual_screen_layout->addWidget(m_head_locked_curvature_value, 6, 2);

  m_show_messages = new ConfigBool(tr("Show Messages"), Config::GFX_VR_SHOW_MESSAGES);
  virtual_screen_layout->addWidget(m_show_messages, 7, 0, 1, 3);
  m_show_performance =
      new ConfigBool(tr("Show Performance Statistics"), Config::GFX_VR_SHOW_PERFORMANCE);
  virtual_screen_layout->addWidget(m_show_performance, 8, 0, 1, 3);

  m_screen_distance_value->setText(QString::asprintf("%.1f", m_screen_distance->GetValue()));
  connect(m_screen_distance, &ConfigFloatSlider::valueChanged, this, [this] {
    m_screen_distance_value->setText(QString::asprintf("%.1f", m_screen_distance->GetValue()));
  });
  m_screen_size_value->setText(QString::asprintf("%.1f", m_screen_size->GetValue()));
  connect(m_screen_size, &ConfigFloatSlider::valueChanged, this, [this] {
    m_screen_size_value->setText(QString::asprintf("%.1f", m_screen_size->GetValue()));
  });
  m_head_locked_curvature_value->setText(
      QString::asprintf("%.2f", m_head_locked_curvature->GetValue()));
  connect(m_head_locked_curvature, &ConfigFloatSlider::valueChanged, this, [this] {
    m_head_locked_curvature_value->setText(
        QString::asprintf("%.2f", m_head_locked_curvature->GetValue()));
  });

  // Sub-refresh-rate games are paced by the XR pacing thread, which re-submits the
  // last frame at HMD cadence for ATW reprojection (replaced the legacy Opcode Replay).
  m_forced_vbi_frequency = new ConfigChoiceMap<int>(
      {{tr("Auto"), Config::GFX_VR_FORCED_VBI_FREQUENCY_AUTO},
       {tr("Off"), Config::GFX_VR_FORCED_VBI_FREQUENCY_OFF},
       {tr("72 Hz"), Config::GFX_VR_FORCED_VBI_FREQUENCY_72},
       {tr("90 Hz"), Config::GFX_VR_FORCED_VBI_FREQUENCY_90},
       {tr("120 Hz"), Config::GFX_VR_FORCED_VBI_FREQUENCY_120}},
      Config::GFX_VR_FORCED_VBI_FREQUENCY);
  framerate_layout->addWidget(new QLabel(tr("Forced VBI Frequency:")), 2, 0);
  framerate_layout->addWidget(m_forced_vbi_frequency, 2, 1, 1, 2);
  connect(m_forced_vbi_frequency, &QComboBox::currentIndexChanged, this,
          [](int) { Config::SetBaseOrCurrent(Config::GFX_VR_AUTO_VBI_FROM_HMD, false); });

  m_eager_heartbeat =
      new ConfigBool(tr("Eager Frame Heartbeat"), Config::GFX_VR_EAGER_HEARTBEAT);
  m_eager_heartbeat->setToolTip(
      tr("Controls how the VR pacing thread fills the headset's refresh rate when the game "
         "renders slower than the display.<br><br>"
         "<b>On</b> resubmits the last frame every headset refresh so every slot is filled. "
         "Meant for standalone runtimes with no motion smoothing (Quest). On PC, this also "
         "prevents the runtime's own motion smoothing (SteamVR reprojection, Virtual Desktop "
         "SSW, Meta Link ASW) from engaging in the first place, which avoids that smoothing's "
         "own warping/ghosting artifacts — useful if you find those more distracting than the "
         "judder it's meant to hide.<br><br>"
         "<b>Off</b> paces submissions to the game's real frame rate so the PC runtime's own "
         "motion smoothing can engage — this removes head-tracking judder on PC at the cost of "
         "possible smoothing artifacts.<br><br>"
         "Can be toggled while a game is running."));
  framerate_layout->addWidget(m_eager_heartbeat, 3, 1, 1, 2);

  m_frame_interpolation =
      new ConfigBool(tr("Frame Interpolation"), Config::GFX_VR_FRAME_INTERPOLATION);
  m_frame_interpolation->setToolTip(
      tr("Gives every headset refresh (72, 90 or 120 Hz) a new image: the last game frame is "
         "drawn again from the head pose of that refresh, with the moving objects and the camera "
         "blended between the game's last two frames. The game still runs at its own rate, and "
         "the scene is shown one game frame late.<br><br>"
         "Costs one more drawing of the scene per headset refresh. When the GPU cannot keep up, "
         "or a frame cannot be drawn again (pixels the game writes with the CPU, bounding box), "
         "the headset shows the game's frames as without this option.<br><br>"
         "Show FPS and the VR menu's Stats tab also display the images it shows per second "
         "(IFPS).<br><br>"
         "D3D12 and Vulkan (PC), without passthrough. Can be toggled while a game is running."));
  framerate_layout->addWidget(m_frame_interpolation, 4, 1, 1, 2);

  m_clear_efb_slider = new ConfigSlider(Config::GFX_VR_CLEAR_EFB_MIN,
                                        Config::GFX_VR_CLEAR_EFB_MAX,
                                        Config::GFX_VR_CLEAR_EFB_COPIES,
                                        Config::GFX_VR_CLEAR_EFB_STEP);
  m_clear_efb_value = new QLabel();
  rendering_layout->addWidget(
      new ConfigSliderLabel(tr("Clear EFB (min width):"), m_clear_efb_slider), 0, 0);
  rendering_layout->addWidget(m_clear_efb_slider, 0, 1);
  rendering_layout->addWidget(m_clear_efb_value, 0, 2);

  auto update_clear_efb_label = [this] {
    const int val = m_clear_efb_slider->value();
    m_clear_efb_value->setText(val == 0 ? tr("Off") : QString::number(val));
  };
  update_clear_efb_label();
  connect(m_clear_efb_slider, &ConfigSlider::valueChanged, this, update_clear_efb_label);

  // VR Gamma
  m_vr_gamma = new ConfigFloatSlider(Config::GFX_VR_GAMMA_MIN, Config::GFX_VR_GAMMA_MAX,
                                     Config::GFX_VR_GAMMA, Config::GFX_VR_GAMMA_STEP);
  m_vr_gamma_value = new QLabel();
  rendering_layout->addWidget(new ConfigFloatLabel(tr("VR Gamma:"), m_vr_gamma), 1, 0);
  rendering_layout->addWidget(m_vr_gamma, 1, 1);
  rendering_layout->addWidget(m_vr_gamma_value, 1, 2);

  auto update_gamma_label = [this] {
    const float val = m_vr_gamma->GetValue();
    m_vr_gamma_value->setText(val <= 1.01f ? tr("Off") : QString::asprintf("%.1f", val));
  };
  update_gamma_label();
  connect(m_vr_gamma, &ConfigFloatSlider::valueChanged, this, update_gamma_label);

  // Eye buffer resolution scale (applied at session start)
  m_resolution_scale = new ConfigFloatSlider(Config::GFX_VR_RESOLUTION_SCALE_MIN,
                                             Config::GFX_VR_RESOLUTION_SCALE_MAX,
                                             Config::GFX_VR_RESOLUTION_SCALE,
                                             Config::GFX_VR_RESOLUTION_SCALE_STEP);
  m_resolution_scale_value = new QLabel();
  rendering_layout->addWidget(new ConfigFloatLabel(tr("Resolution Scale:"), m_resolution_scale),
                              2, 0);
  rendering_layout->addWidget(m_resolution_scale, 2, 1);
  rendering_layout->addWidget(m_resolution_scale_value, 2, 2);

  auto update_resolution_scale_label = [this] {
    m_resolution_scale_value->setText(
        QString::asprintf("%.2fx", m_resolution_scale->GetValue()));
  };
  update_resolution_scale_label();
  connect(m_resolution_scale, &ConfigFloatSlider::valueChanged, this,
          update_resolution_scale_label);

  // Fixed foveated rendering (XR_FB_foveation; needs a runtime that exposes it, applied
  // at session start)
  m_foveation_level = new ConfigChoiceMap<int>(
      {{tr("Off"), 0}, {tr("Low"), 1}, {tr("Medium"), 2}, {tr("High"), 3}},
      Config::GFX_VR_FOVEATION_LEVEL);
  m_dynamic_foveation = new ConfigBool(tr("Dynamic"), Config::GFX_VR_FOVEATION_DYNAMIC);
  rendering_layout->addWidget(new QLabel(tr("Foveated Rendering:")), 3, 0);
  rendering_layout->addWidget(m_foveation_level, 3, 1);
  rendering_layout->addWidget(m_dynamic_foveation, 3, 2);

  m_foveate_efb = new ConfigBool(tr("Smart Foveated EFB"), Config::GFX_VR_EFB_FOVEATION);
  m_foveate_efb->setToolTip(
      tr("Also foveates the game's own render passes (the EFB), not just the eye buffers "
         "(Vulkan). Each pass is tried with and without foveation and keeps it only where the "
         "frame renders faster, counting its effect on the passes after it. The results are "
         "remembered per game and re-checked as scenes change. Takes effect on the next "
         "launch."));
  rendering_layout->addWidget(m_foveate_efb, 4, 1, 1, 2);

  // Exact Screen Depth
  m_exact_screen_depth =
      new ConfigBool(tr("Exact Screen Depth"), Config::GFX_VR_EXACT_SCREEN_DEPTH);
  m_exact_screen_depth->setToolTip(
      tr("Writes the game's original depth values on the 2D Virtual Screen instead of "
         "synthesized per-draw layers.<br><br>"
         "This restores the console's exact depth-test behavior for menus and HUDs, which "
         "eliminates z-fighting between overlapping 2D elements by construction. With this "
         "enabled, Auto Layer Spread / Layer Offset / Element Depth are no longer needed for "
         "correctness.<br><br>"
         "Disable only to fall back to the legacy layer system for troubleshooting."));
  virtual_screen_layout->addWidget(m_exact_screen_depth, 1, 0, 1, 3);

  // Auto-Exclude EFB Effects
  m_auto_native_efb_effects =
      new ConfigBool(tr("Auto-Exclude EFB Effects"), Config::GFX_VR_AUTO_NATIVE_EFB_EFFECTS);
  m_auto_native_efb_effects->setToolTip(
      tr("Automatically keeps full-screen EFB effects (bloom, motion blur, heat distortion and "
         "other post-processing) off the 2D Virtual Screen.<br><br>"
         "These effects draw as 2D quads sampling a copy of the rendered frame, so the virtual "
         "screen would otherwise capture them and smear the whole-scene effect across the 2D "
         "screen. Detected draws render natively over each eye instead, exactly as if they had "
         "a manual Fullscreen override.<br><br>"
         "Genuine 2D content that samples a frame copy opaquely (e.g. a frozen pause-menu "
         "background) stays on the virtual screen, unless the game draws the copy back where it "
         "took it, in the same frame, to restore it. Disable this if a game's 2D element is "
         "misdetected and leaves the screen."));
  virtual_screen_layout->addWidget(m_auto_native_efb_effects, 2, 0, 1, 3);

  m_hud_thickness = new ConfigFloatSlider(Config::GFX_VR_HUD_THICKNESS_MIN,
                                          Config::GFX_VR_HUD_THICKNESS_MAX,
                                          Config::GFX_VR_HUD_THICKNESS,
                                          Config::GFX_VR_HUD_THICKNESS_STEP);
  m_hud_thickness_value = new QLabel();
  virtual_screen_layout->addWidget(new ConfigFloatLabel(tr("Screen Depth:"), m_hud_thickness), 5,
                                   0);
  virtual_screen_layout->addWidget(m_hud_thickness, 5, 1);
  virtual_screen_layout->addWidget(m_hud_thickness_value, 5, 2);

  auto update_hud_thickness_label = [this] {
    const float val = m_hud_thickness->GetValue();
    m_hud_thickness_value->setText(val <= 0.001f ? tr("Off") : QString::asprintf("%.2f m", val));
  };
  update_hud_thickness_label();
  connect(m_hud_thickness, &ConfigFloatSlider::valueChanged, this, update_hud_thickness_label);

  general_layout->addWidget(openxr_group);
  general_layout->addWidget(camera_group);
  general_layout->addWidget(virtual_screen_group);
  general_layout->addWidget(rendering_group);
  auto* general_actions_layout = new QHBoxLayout;
  general_actions_layout->addStretch();
  m_reset_general_settings = new QPushButton(tr("Reset VR Settings"));
  connect(m_reset_general_settings, &QPushButton::clicked, this, &VRPane::ResetGeneralSettings);
  general_actions_layout->addWidget(m_reset_general_settings);
  general_layout->addLayout(general_actions_layout);

  auto* hacks_group = new QGroupBox(tr("VR Hacks"));
  auto* hacks_group_layout = new QVBoxLayout;
  hacks_group->setLayout(hacks_group_layout);

  m_dont_clear_screen =
      new ConfigBool(tr("Don't Clear Screen"), Config::GFX_VR_DONT_CLEAR_SCREEN);
  m_head_cpu_cull = new ConfigBool(tr("Head-Rotated CPU Culling"), Config::GFX_VR_HEAD_CPU_CULL);
  m_nonblocking_efb_access =
      new ConfigBool(tr("Non-Blocking EFB Reads"), Config::GFX_VR_NONBLOCKING_EFB_ACCESS);
  m_async_efb_copies =
      new ConfigBool(tr("Non-Blocking EFB Copies"), Config::GFX_VR_ASYNC_EFB_COPIES);
  m_nonblocking_perf_queries =
      new ConfigBool(tr("Non-Blocking Perf Queries"), Config::GFX_VR_NONBLOCKING_PERF_QUERIES);
  m_remove_bars = new ConfigBool(tr("Remove Cinematic Bars"), Config::GFX_VR_REMOVE_BARS);
  m_frame_size_from_xfb =
      new ConfigBool(tr("Frame Size from XFB Copy"), Config::GFX_VR_FRAME_SIZE_FROM_XFB);
  m_frame_size_from_xfb->setToolTip(
      tr("Match the composed scene to the EFB-to-XFB display copy without changing the game's\n"
         "EFB viewport. This preserves Metroid Prime Trilogy blur/visor effects and corrects\n"
         "Mario Golf's 480-line scene to 448-line display mismatch. Turn off for the legacy\n"
         "clear-based behavior."));
  m_panes_on_screen =
      new ConfigBool(tr("Small 3D Viewports on Screen"), Config::GFX_VR_PANES_ON_SCREEN);
  m_panes_on_screen->setToolTip(
      tr("Draw 3D models rendered into small menu panes (e.g. the Mario Kart: Double Dash!!\n"
         "character select boxes) on the 2D virtual screen instead of head-tracking them.\n"
         "Stops them swaying and stretching when you move your head."));
  m_detect_render_targets =
      new ConfigBool(tr("Detect Render-to-Texture Viewports"), Config::GFX_VR_DETECT_RENDER_TARGETS);
  m_detect_render_targets->setToolTip(
      tr("Exclude square render-to-texture passes (shadow/environment maps) from VR\n"
         "reprojection so their output textures don't bake in the head pose. Experimental."));
  m_ortho_scissor_fix =
      new ConfigBool(tr("Ortho Scissor Fix"), Config::GFX_VR_ORTHO_SCISSOR_FIX);
  m_detect_skybox = new ConfigBool(tr("Detect Skybox"), Config::GFX_VR_DETECT_SKYBOX);
  m_skip_background_fill =
      new ConfigBool(tr("Skip Background Fill"), Config::GFX_VR_SKIP_BACKGROUND_FILL);
  m_layered_palette_conversion_path =
      new ConfigBool(tr("Layered Palette Conversion Path"),
                     Config::GFX_VR_METROID_THERMAL_VISOR_FIX);
  const auto update_layered_palette_conversion_path = [](bool checked) {
    if (Config::Get(Config::GFX_VR_METROID_D3D_THERMAL_PALETTE_FIX) != checked)
      Config::SetBaseOrCurrent(Config::GFX_VR_METROID_D3D_THERMAL_PALETTE_FIX, checked);
  };
  connect(m_layered_palette_conversion_path, &QCheckBox::toggled, this,
          [update_layered_palette_conversion_path](bool checked) {
            update_layered_palette_conversion_path(checked);
          });
  update_layered_palette_conversion_path(m_layered_palette_conversion_path->isChecked());
  m_gaze_ram_copies = new ConfigChoiceMap<int>(
      {{tr("Off"), Config::GFX_VR_GAZE_RAM_COPIES_OFF},
       {tr("Reticle on a Head-Locked HUD"), Config::GFX_VR_GAZE_RAM_COPIES_HEAD},
       {tr("Reticle in the 3D Scene"), Config::GFX_VR_GAZE_RAM_COPIES_VIEW}},
      Config::GFX_VR_GAZE_RAM_COPIES);
  auto* gaze_ram_copies_layout = new QHBoxLayout;
  gaze_ram_copies_layout->addWidget(new QLabel(tr("Screen Read-Backs:")));
  gaze_ram_copies_layout->addWidget(m_gaze_ram_copies, 1);
  m_per_eye_screen_copies =
      new ConfigBool(tr("Screen Copies Follow Each Eye"), Config::GFX_VR_PER_EYE_SCREEN_COPIES);

  hacks_group_layout->addWidget(m_use_vulkan_multiview);
  hacks_group_layout->addWidget(m_dont_clear_screen);
  hacks_group_layout->addWidget(m_head_cpu_cull);
  hacks_group_layout->addWidget(m_nonblocking_efb_access);
  hacks_group_layout->addWidget(m_async_efb_copies);
  hacks_group_layout->addWidget(m_nonblocking_perf_queries);
  hacks_group_layout->addWidget(m_remove_bars);
  hacks_group_layout->addWidget(m_frame_size_from_xfb);
  hacks_group_layout->addWidget(m_panes_on_screen);
  hacks_group_layout->addWidget(m_detect_render_targets);
  hacks_group_layout->addWidget(m_ortho_scissor_fix);
  hacks_group_layout->addWidget(m_detect_skybox);
  hacks_group_layout->addWidget(m_skip_background_fill);
  hacks_group_layout->addWidget(m_layered_palette_conversion_path);
  hacks_group_layout->addLayout(gaze_ram_copies_layout);
  hacks_group_layout->addWidget(m_per_eye_screen_copies);
  hack_layout->addWidget(hacks_group);
  hack_layout->addWidget(framerate_group);

  auto* shaders_group = new QGroupBox(tr("Shaders"));
  auto* shaders_group_layout = new QVBoxLayout;
  shaders_group->setLayout(shaders_group_layout);

  m_load_custom_shaders =
      new ConfigBool(tr("Load Custom Shaders"), Config::GFX_VR_LOAD_CUSTOM_SHADERS);
  shaders_group_layout->addWidget(m_load_custom_shaders);
  hack_layout->addWidget(shaders_group);

  passthrough_layout->addWidget(m_passthrough, 0, 0, 1, 3);
  passthrough_layout->addWidget(m_passthrough_remove_black_bg, 1, 0, 1, 3);
  passthrough_layout->addWidget(m_passthrough_remove_black_clears, 2, 0, 1, 3);
  passthrough_layout->addWidget(m_passthrough_sky, 3, 0, 1, 3);
  passthrough_layout->addWidget(
      new ConfigFloatLabel(tr("Scene Opacity:"), m_passthrough_scene_opacity), 4, 0);
  passthrough_layout->addWidget(m_passthrough_scene_opacity, 4, 1);
  passthrough_layout->addWidget(m_passthrough_scene_opacity_value, 4, 2);
  passthrough_layout->addWidget(new QLabel(tr("Coverage Mode:")), 5, 0);
  passthrough_layout->addWidget(m_passthrough_coverage_mode, 5, 1, 1, 2);
#if defined(_WIN32)
  // VR stereo passthrough needs Vulkan's coverage target. The flat screen has its own
  // passthrough, on by default and changed from the in-game VR menu.
  const auto update_passthrough_backend = [passthrough_group] {
    passthrough_group->setEnabled(Config::Get(Config::MAIN_GFX_BACKEND) == "Vulkan");
  };
  connect(&Settings::Instance(), &Settings::ConfigChanged, passthrough_group,
          update_passthrough_backend);
  update_passthrough_backend();
#else
  passthrough_group->setVisible(false);
#endif
  hack_layout->addWidget(passthrough_group);

  auto* tools_group = new QGroupBox(tr("Tools"));
  auto* tools_layout = new QGridLayout;
  tools_group->setLayout(tools_layout);

  auto* add_hide_object_code_btn = new QPushButton(tr("Add Hide Object Code"));
  connect(add_hide_object_code_btn, &QPushButton::clicked, this, [this] {
    const std::string game_id = SConfig::GetInstance().GetGameID();
    if (game_id.empty() || game_id == "00000000")
    {
      QMessageBox::information(this, tr("No Game Running"),
                               tr("Start a game before adding Hide Object codes."));
      return;
    }

    auto codes = HideObjectEngine::LoadFromINI(game_id);
    HideObjectAddEditDialog dialog(this, nullptr, codes);
    if (dialog.exec() == QDialog::Accepted)
    {
      codes.push_back(dialog.GetResult());
      HideObjectEngine::SaveToINI(game_id, codes);
      HideObjectEngine::Engine::GetInstance().ApplyCodes(codes);
    }
    else
    {
      // Restore the active code set if temporary brute-force values were applied.
      HideObjectEngine::Engine::GetInstance().ApplyCodes(codes);
    }
  });
  tools_layout->addWidget(add_hide_object_code_btn, 0, 0);

  auto* shader_hunter_btn = new QPushButton(tr("Shader Hunter"));
  connect(shader_hunter_btn, &QPushButton::clicked, this, [this] {
    const std::string game_id = SConfig::GetInstance().GetGameID();
    if (game_id.empty() || game_id == "00000000")
    {
      QMessageBox::information(this, tr("No Game Running"),
                               tr("Start a game before searching for shaders."));
      return;
    }

    if (m_shader_hunter_widget)
    {
      m_shader_hunter_widget->show();
      m_shader_hunter_widget->raise();
      m_shader_hunter_widget->activateWindow();
      return;
    }

    m_shader_hunter_widget = new ShaderHunterWidget(this);
    m_shader_hunter_widget->setAttribute(Qt::WA_DeleteOnClose, true);
    m_shader_hunter_widget->show();
    connect(m_shader_hunter_widget, &QObject::destroyed, this,
            [this] { m_shader_hunter_widget = nullptr; });
  });
  tools_layout->addWidget(shader_hunter_btn, 1, 0);

#ifdef ENABLE_VR
  auto* agent_group = CreateAgentServerGroup();
#endif

  auto* debug_group = new QGroupBox(tr("Debug"));
  auto* debug_layout = new QGridLayout;
  debug_group->setLayout(debug_layout);

  debug_layout->addWidget(new QLabel(tr("Default VR Position:")), 0, 0);
  debug_layout->addWidget(m_reference_space_mode, 0, 1);
  debug_layout->addWidget(new QLabel(tr("Tracking Mode:")), 1, 0);
  debug_layout->addWidget(m_tracking_mode, 1, 1);

  m_debug_log_draws = new QCheckBox(tr("Debug Log Draws"));
  m_debug_log_draws->setToolTip(
      tr("Log every draw call with projection, viewport, scissor, and shader hashes.\n"
         "Also logs EFB clear operations. Use to identify how visual elements are drawn.\n"
         "Open Log Configuration and enable INFO for Video to see the output.\n"
         "WARNING: generates a LOT of log output — enable briefly, then disable."));
  m_debug_log_draws->setChecked(ShaderHunter::GetInstance().IsDebugLogging());
  connect(m_debug_log_draws, &QCheckBox::toggled, this,
          [](bool checked) { ShaderHunter::GetInstance().SetDebugLogging(checked); });
  debug_layout->addWidget(m_debug_log_draws, 2, 0, 1, 2);

  m_d3d12_dred = new ConfigBool(tr("D3D12 GPU Fault Report (DRED)"), Config::GFX_VR_D3D12_DRED);
  debug_layout->addWidget(m_d3d12_dred, 3, 0, 1, 2);

  m_frame_interpolation_log =
      new ConfigBool(tr("Log Frame Interpolation"), Config::GFX_VR_FRAME_INTERPOLATION_LOG);
  m_frame_interpolation_log->setToolTip(
      tr("Writes an XRInterp line to the log every second: frames recorded, frames that could not "
         "be drawn again and why, replays and their cost.<br><br>Open Log Configuration and "
         "enable INFO for OpenXR to see it."));
  debug_layout->addWidget(m_frame_interpolation_log, 4, 0, 1, 2);

  general_layout->addStretch();
  hack_layout->addStretch();
  tools_tab_layout->addWidget(tools_group);
#ifdef ENABLE_VR
  tools_tab_layout->addWidget(agent_group);
#endif
  tools_tab_layout->addWidget(debug_group);
  tools_tab_layout->addStretch();

  main_layout->addWidget(tabs);

  setLayout(main_layout);

  AddDescriptions();

  connect(&Settings::Instance(), &Settings::EmulationStateChanged, this,
          &VRPane::OnEmulationStateChanged);
  OnEmulationStateChanged(Core::GetState(Core::System::GetInstance()));
}

void VRPane::AddDescriptions()
{
  static constexpr char TR_ENABLE_OPENXR_DESCRIPTION[] = QT_TR_NOOP(
      "Enables VR rendering through OpenXR."
      "<br><br>When enabled, Dolphin uses OpenXR instead of Stereoscopic 3D output modes."
      "<br><br>This setting cannot be changed while emulation is active."
      "<br><br><dolphin_emphasis>If unsure, leave this unchecked.</dolphin_emphasis>");
  static constexpr char TR_FLAT_SCREEN_DESCRIPTION[] = QT_TR_NOOP(
      "Shows the game on a flat screen floating in the VR scene instead of rendering the VR "
      "scene around you."
      "<br><br>Requires Enable VR. The screen takes the game's aspect ratio (4:3 or 16:9, "
      "detected like for the desktop window: Graphics &gt; General &gt; Aspect Ratio). "
      "Graphics &gt; Enhancements &gt; Stereoscopy shows the game in 3D inside the screen, "
      "using its Depth, Convergence and Swap Eyes settings. Your surroundings show around the "
      "screen (passthrough, where the headset supports it); turn that off from the in-game "
      "VR menu."
      "<br><br>Uses the Screen Distance and Screen Size settings below to position and size "
      "the panel. The screen is world-locked; use Recenter to bring it back in front of you."
      "<br><br>This setting cannot be changed here while emulation is active. In the headset, "
      "the in-game VR menu switches it right away (VR tab, Mode), except on OpenGL."
      "<br><br><dolphin_emphasis>If unsure, leave this unchecked.</dolphin_emphasis>");
  static constexpr char TR_LIBRARY_AT_START_DESCRIPTION[] = QT_TR_NOOP(
      "Shows your games in the headset when Dolphin starts: point at a cover and pull the "
      "trigger to play it. The settings and controls are there too."
      "<br><br>Requires Enable VR. Opens only if a headset is ready, and never starts SteamVR "
      "by itself. Tools &gt; Open VR Game Library opens it at any time while no game runs."
      "<br><br><dolphin_emphasis>If unsure, leave this checked.</dolphin_emphasis>");
  static constexpr char TR_LIBRARY_AFTER_GAME_DESCRIPTION[] =
      QT_TR_NOOP("Comes back to the VR game library when a game played in the headset ends."
                 "<br><br><dolphin_emphasis>If unsure, leave this checked.</dolphin_emphasis>");
  static constexpr char TR_USE_VULKAN_MULTIVIEW_DESCRIPTION[] = QT_TR_NOOP(
      "Uses Vulkan multiview for OpenXR stereo rendering, and for the 3D of the Flat Screen, "
      "when the GPU and runtime support it."
      "<br><br>This renders both eyes through a multiview render pass instead of using "
      "geometry-shader stereo expansion, which can be much faster on Quest/Adreno."
      "<br><br>NVIDIA GPUs older than the GeForce 16 and RTX 20 series always use the geometry "
      "shader: their driver renders the right eye wrongly with multiview."
      "<br><br>This setting only affects the Vulkan backend and requires restarting emulation."
      "<br><br><dolphin_emphasis>If unsure on Quest, leave this checked.</dolphin_emphasis>");
  static constexpr char TR_UNITS_PER_METER_DESCRIPTION[] = QT_TR_NOOP(
      "Sets how many game world units correspond to one real-world meter."
      "<br><br>Higher values increase stereo scale and make the world appear smaller."
      "<br><br>Lower values decrease stereo scale and make the world appear larger.");
  static constexpr char TR_REFERENCE_SPACE_MODE_DESCRIPTION[] = QT_TR_NOOP(
      "Selects how Dolphin sets the default VR position when OpenXR starts."
      "<br><br>LOCAL uses OpenXR <code>LOCAL</code> space and keeps the current behavior: Dolphin "
      "sets home from the initial headset position."
      "<br><br>STAGE + Height uses OpenXR <code>STAGE</code> space, keeps the play-space center "
      "for horizontal position, and offsets height by the initial headset height."
      "<br><br>STAGE uses OpenXR <code>STAGE</code> space and uses the play-space origin directly."
      "<br><br>If <code>STAGE</code> is unavailable, Dolphin falls back to <code>LOCAL</code>."
      "<br><br>This setting requires restarting emulation."
      "<br><br><dolphin_emphasis>If unsure, use LOCAL.</dolphin_emphasis>");
  static constexpr char TR_TRACKING_MODE_DESCRIPTION[] = QT_TR_NOOP(
      "Selects how OpenXR headset tracking affects the VR camera."
      "<br><br>6DoF uses full rotation and position tracking."
      "<br><br>3DoF uses head rotation tracking only and ignores headset position movement."
      "<br><br>None disables both head rotation and position tracking."
      "<br><br>This only affects the emulated VR camera; OpenXR still receives frames normally."
      "<br><br><dolphin_emphasis>If unsure, use 6DoF.</dolphin_emphasis>");
  static constexpr char TR_D3D12_DRED_DESCRIPTION[] = QT_TR_NOOP(
      "Creates the D3D12 device with DRED (Device Removed Extended Data): the GPU makes a small "
      "write after each operation (auto-breadcrumbs) and tracks page faults."
      "<br><br>When the GPU device is lost (a driver reset), the report written to "
      "User/Logs/gpu-lost-&lt;time&gt;.txt then lists the operations the GPU had not finished "
      "and the allocations at the faulting address. Without it, the report has the removal "
      "reason and the first logged errors only."
      "<br><br>Slows the GPU down a lot: each operation waits for the one before. In VR, a game "
      "with many draws can take several times its normal GPU time at any resolution (Sonic "
      "Adventure DX: 5 ms a frame instead of 0.6). Only for tracking a GPU crash; only affects "
      "the D3D12 backend, and takes effect the next time emulation starts."
      "<br><br><dolphin_emphasis>If unsure, leave this unchecked.</dolphin_emphasis>");
  static constexpr char TR_LEAN_BACK_ANGLE_DESCRIPTION[] = QT_TR_NOOP(
      "Applies a constant pitch offset (in degrees) to the VR camera."
      "<br><br>Use this to compensate games where the default viewpoint feels tilted."
      "<br><br>Positive values lean the camera back, negative values lean it forward.");
  static constexpr char TR_CAMERA_FORWARD_DESCRIPTION[] = QT_TR_NOOP(
      "Applies a constant forward/backward offset (in meters) to the VR camera."
      "<br><br>Positive values move the camera forward, negative values move it backward.");
  static constexpr char TR_CAMERA_HEIGHT_DESCRIPTION[] = QT_TR_NOOP(
      "Applies a constant vertical offset (in meters) to the VR camera."
      "<br><br>Positive values move the camera up, negative values move it down.");
  static constexpr char TR_VIRTUAL_SCREEN_DESCRIPTION[] = QT_TR_NOOP(
      "Places 2D content (menus, FMV, in-game HUD) on a virtual screen floating in 3D space."
      "<br><br>Disable for games that rely on full-screen EFB effects that don't work with a virtual screen.");
  static constexpr char TR_SCREEN_DISTANCE_DESCRIPTION[] = QT_TR_NOOP(
      "Distance in meters to the virtual screen used for 2D content (menus, FMV, HUD)."
      "<br><br>The screen is fixed in space like a TV — it stays in place when you turn your head.");
  static constexpr char TR_SCREEN_SIZE_DESCRIPTION[] = QT_TR_NOOP(
      "Height in meters of the virtual screen used for 2D content."
      "<br><br>Larger values make the screen bigger, smaller values make it more compact.");
  static constexpr char TR_HEAD_LOCKED_CURVATURE_DESCRIPTION[] = QT_TR_NOOP(
      "Curves the virtual screen used by Head Locked shader overrides."
      "<br><br>0 keeps the screen flat. Higher values increase curvature."
      "<br><br>This only affects shaders using Head Locked handling.");
  static constexpr char TR_SHOW_MESSAGES_DESCRIPTION[] = QT_TR_NOOP(
      "Shows Dolphin's messages in the headset too: at the top left of the virtual screen (or of "
      "the flat screen), as in the game's window. RetroAchievements notifications, challenges and "
      "leaderboards are part of them."
      "<br><br>Needs On-Screen Display &gt; Show Messages."
      "<br><br><dolphin_emphasis>If unsure, leave this checked.</dolphin_emphasis>");
  static constexpr char TR_SHOW_PERFORMANCE_DESCRIPTION[] = QT_TR_NOOP(
      "Shows the performance statistics chosen in the On-Screen Display settings in the headset "
      "too: at the top right of the virtual screen (or of the flat screen), as in the game's "
      "window. The in-game VR menu's Stats tab can turn them on and off while playing."
      "<br><br><dolphin_emphasis>If unsure, leave this unchecked.</dolphin_emphasis>");
  static constexpr char TR_DONT_CLEAR_SCREEN_DESCRIPTION[] = QT_TR_NOOP(
      "Prevents clearing the VR eye framebuffers before rendering each frame."
      "<br><br>By default the screen is cleared to black, which prevents image trails when "
      "looking outside the rendered area. Enable this if clearing causes visual glitches "
      "in specific games."
      "<br><br><dolphin_emphasis>If unsure, leave this unchecked.</dolphin_emphasis>");
  static constexpr char TR_HEAD_CPU_CULL_DESCRIPTION[] = QT_TR_NOOP(
      "Skips draw calls that are entirely outside the view cone that follows your head, before "
      "they reach the GPU. Draws that may end up on the virtual screen or head-locked are only "
      "skipped when they are also outside the game's own view."
      "<br><br>Reduces CPU load in open areas, most noticeably on standalone headsets. Dolphin's "
      "regular CPU culling (per-game CPUCull) is not used in VR: it tests against the game's "
      "camera and would cut holes into the view when you look around."
      "<br><br><dolphin_emphasis>If unsure, leave this checked.</dolphin_emphasis>");
  static constexpr char TR_NONBLOCKING_EFB_ACCESS_DESCRIPTION[] = QT_TR_NOOP(
      "When a game reads the frame buffer from the CPU (EFB access, such as Super Mario Galaxy's "
      "depth reads), answers from the last readback the GPU has completed instead of waiting for "
      "the newest one. An answer can be up to about a frame old."
      "<br><br>Removes the GPU stall that keeps Super Mario Galaxy below full speed in VR. "
      "Uncheck it if an effect driven by such reads (lens flares, cursors, visibility tests) "
      "misbehaves in a game."
      "<br><br><dolphin_emphasis>If unsure, leave this checked.</dolphin_emphasis>");
  static constexpr char TR_ASYNC_EFB_COPIES_DESCRIPTION[] = QT_TR_NOOP(
      "When a game waits for its EFB copies to reach emulated memory (at draw done or a GPU "
      "token), lets it go on and writes each copy as soon as the GPU has made it, instead of "
      "stalling until then. The game can see a copy up to about a frame later."
      "<br><br>Removes the stall that keeps Metroid Prime 3 and Super Mario Sunshine below full "
      "speed in VR; these games turn it on in their VR game settings. Uncheck it if an effect "
      "that reads such copies (visors, goop, screen captures) misbehaves in a game."
      "<br><br><dolphin_emphasis>If unsure, leave this unchecked.</dolphin_emphasis>");
  static constexpr char TR_NONBLOCKING_PERF_QUERIES_DESCRIPTION[] = QT_TR_NOOP(
      "When a game reads its pixel counters (perf queries) right after drawing what it measures, "
      "answers a measurement the GPU has not finished with the same measurement of the previous "
      "frame instead of waiting for the GPU. Vulkan only."
      "<br><br>Removes the stalls that keep Super Mario Sunshine's goop levels below full speed "
      "in VR; the game turns it on in its VR game settings. Uncheck it if a visibility effect "
      "(glare, lens flares) flickers or lags in a game."
      "<br><br><dolphin_emphasis>If unsure, leave this unchecked.</dolphin_emphasis>");
  static constexpr char TR_MIRROR_VIEW_DESCRIPTION[] = QT_TR_NOOP(
      "Selects what the desktop render window shows while OpenXR is active."
      "<br><br>Both Eyes shows the current side-by-side mirror. Left Eye and Right Eye fill the "
      "window with a single eye. None leaves the desktop window blank while continuing to render "
      "normally to the headset."
      "<br><br>This only affects the desktop mirror view; it does not affect the OpenXR headset "
      "output.");
  static constexpr char TR_FORCED_VBI_FREQUENCY_DESCRIPTION[] = QT_TR_NOOP(
      "Forces Dolphin's VBI frequency to the selected rate while OpenXR VR is enabled."
      "<br><br>Auto samples the headset refresh rate once at OpenXR session startup and uses "
      "the closest supported value: 72, 90, or 120 Hz."
      "<br><br>This overrides the Advanced tab's VBI percentage during VR sessions."
      "<br><br><dolphin_emphasis>If unsure, leave this set to Off.</dolphin_emphasis>");
  static constexpr char TR_HUD_THICKNESS_DESCRIPTION[] = QT_TR_NOOP(
      "Gives 2D HUD/menu layers real 3D depth in VR by spreading their elements across this "
      "much world-space thickness (in metres), instead of drawing them flat on a single plane."
      "<br><br>Recreates the layered HUD effect from Dolphin VR Hydra (e.g. the Metroid Prime "
      "visor). Only affects 2D layers whose elements are drawn at different depths; flat menus "
      "and full-motion video are unaffected. Set to 0 (Off) for a completely flat HUD."
      "<br><br><dolphin_emphasis>If unsure, leave this at 0 (off).</dolphin_emphasis>");
  static constexpr char TR_CLEAR_EFB_COPIES_DESCRIPTION[] = QT_TR_NOOP(
      "Clears EFB (Embedded Framebuffer) copy textures to transparent when the copy's native "
      "width is at or above this threshold. Set to 0 to disable."
      "<br><br>Full-screen post-processing effects (bloom, blur) typically use full EFB width "
      "(640). HUD and small UI elements use smaller partial copies. Increasing this value "
      "preserves smaller EFB copies (like HUD textures) while removing large full-screen effects."
      "<br><br>Recommended: 400-640 to clear only full-screen effects, or 0 to disable."
      "<br><br><dolphin_emphasis>If unsure, leave this at 0 (off).</dolphin_emphasis>");
  static constexpr char TR_REMOVE_BARS_DESCRIPTION[] = QT_TR_NOOP(
      "Expands the scissor and viewport to fill the full active rendering area for perspective "
      "draws, removing cinematic letterbox bars."
      "<br><br>Some games (e.g. Metroid Prime) use GX scissor clipping to create cinematic "
      "bars that mask the top and bottom of the screen. In VR these bars are distracting. "
      "This option removes them by expanding the rendered area."
      "<br><br>Disable this if it causes visual artifacts in a specific game."
      "<br><br><dolphin_emphasis>If unsure, leave this checked.</dolphin_emphasis>");
  static constexpr char TR_ORTHO_SCISSOR_FIX_DESCRIPTION[] = QT_TR_NOOP(
      "Expands the scissor to the full active rendering area for orthographic VR draws."
      "<br><br>This fixes 2D content that is reprojected onto the VR virtual screen but still "
      "uses game-side EFB scissor coordinates, such as the item roulette in Mario Kart: "
      "Double Dash!!."
      "<br><br>Disable this if a game needs its original orthographic scissor clipping."
      "<br><br><dolphin_emphasis>If unsure, leave this checked.</dolphin_emphasis>");
  static constexpr char TR_DETECT_SKYBOX_DESCRIPTION[] = QT_TR_NOOP(
      "Assumes any object drawn at the camera origin (translation 0,0,0) is a skybox and locks it "
      "to head rotation only, so it renders at infinity instead of appearing too close."
      "<br><br>Some games (e.g. Metroid Prime) draw the sky as a small box centred on the camera. "
      "In VR the per-eye offset makes that box look only a metre or two away. This option removes "
      "the positional/IPD offset for those draws so both eyes see the same distant sky, which "
      "rotates with your head but does not move when you lean."
      "<br><br>Disable this if it incorrectly affects non-sky geometry in a specific game."
      "<br><br><dolphin_emphasis>If unsure, leave this unchecked.</dolphin_emphasis>");
  static constexpr char TR_SKIP_BACKGROUND_FILL_DESCRIPTION[] = QT_TR_NOOP(
      "Skips the opaque, untextured two-triangle quad some games draw over the whole frame, "
      "depth-tested without writing depth, to colour the background the scene left empty."
      "<br><br>On a TV it only shows where nothing else was drawn. In VR it lands in front of the "
      "scene as an opaque panel, such as the white or cream square in Phantasy Star Online."
      "<br><br>It can also skip a solid-colour shape a game means to show, so turn it on per game."
      "<br><br><dolphin_emphasis>If unsure, leave this unchecked.</dolphin_emphasis>");
  static constexpr char TR_LAYERED_PALETTE_CONVERSION_PATH_DESCRIPTION[] = QT_TR_NOOP(
      "Uses a layered palette conversion path for Metroid Prime's thermal visor EFB copy when "
      "running the Vulkan or D3D11 backend in OpenXR."
      "<br><br>This keeps the thermal source stereo during palette conversion instead of "
      "flattening it to one eye."
      "<br><br>This only changes palette conversion for Metroid Prime thermal-sized stereo EFB "
      "copies. It does not change normal game shaders, X-Ray handling, or non-Metroid games."
      "<br><br><dolphin_emphasis>If unsure, leave this checked.</dolphin_emphasis>");
  static constexpr char TR_GAZE_RAM_COPIES_DESCRIPTION[] = QT_TR_NOOP(
      "Some games find what is under their reticle by copying a small block of the screen to "
      "memory and reading it back, such as the scan visors of Metroid Prime 2 and 3. In VR the "
      "screen they copy is the left eye's view, wider than the game's and turned with your head, "
      "so the block shows something else."
      "<br><br>This reads the block where the left eye's image shows that point of the game's "
      "screen. <b>Reticle on a Head-Locked HUD</b> assumes the reticle stays in front of your "
      "head (Metroid Prime 2). <b>Reticle in the 3D Scene</b> follows the reticle where it is "
      "drawn in the game's world, head turn included (Metroid Prime 3). Set it per game."
      "<br><br><dolphin_emphasis>If unsure, select Off.</dolphin_emphasis>");
  static constexpr char TR_PER_EYE_SCREEN_COPIES_DESCRIPTION[] = QT_TR_NOOP(
      "Some effects copy a small block of the screen around a point of the 3D scene and draw it "
      "back over it, distorted, such as the warp around Metroid Prime's charged shots. In VR each "
      "eye sees that point elsewhere in its image, so the effect landed beside it."
      "<br><br>This takes and draws each eye's block where that eye sees the point. Turn it on "
      "per game."
      "<br><br><dolphin_emphasis>If unsure, leave this unchecked.</dolphin_emphasis>");
  static constexpr char TR_VR_GAMMA_DESCRIPTION[] = QT_TR_NOOP(
      "Adjusts gamma correction for VR eye output."
      "<br><br>1.0 = no correction (default). 2.2 = standard sRGB gamma. "
      "Higher values darken the image further."
      "<br><br>Some headsets expect sRGB-encoded content and appear "
      "too bright without correction. Adjust this slider until the brightness matches "
      "the desktop mirror."
      "<br><br><dolphin_emphasis>If unsure, leave this at 1.0 (Off).</dolphin_emphasis>");
  static constexpr char TR_LOAD_CUSTOM_SHADERS_DESCRIPTION[] = QT_TR_NOOP(
      "Loads custom shader replacements from the Load/Shaders/&lt;GameID&gt;/ directory."
      "<br><br>Place edited shader files (dumped via Shader Hunter) in this folder to override "
      "the game's original shaders. Files must be named &lt;hash&gt;-&lt;vs|ps|gs&gt;.txt."
      "<br><br><dolphin_emphasis>If unsure, leave this unchecked.</dolphin_emphasis>");
  static constexpr char TR_PASSTHROUGH_DESCRIPTION[] = QT_TR_NOOP(
      "Shows the headset camera feed through the dedicated coverage mask. This is supported "
      "only by Windows Vulkan OpenXR."
      "<br><br>These settings are for VR. The Flat Screen shows your surroundings around the "
      "screen by default, on every backend; turn that off from the in-game VR menu."
      "<br><br>Meta Horizon Link uses <code>XR_FB_passthrough</code> when <b>Passthrough over "
      "Meta Horizon Link</b> is enabled. Other runtimes may use the <code>ALPHA_BLEND</code> "
      "environment blend mode."
      "<br><br><dolphin_emphasis>If unsure, leave this unchecked.</dolphin_emphasis>");
  static constexpr char TR_PASSTHROUGH_REMOVE_BLACK_BG_DESCRIPTION[] = QT_TR_NOOP(
      "Reveals only EFB regions that no accepted game color fragment or color clear touched. "
      "Black game clears remain opaque unless <b>Remove Black EFB Clears</b> is enabled."
      "<br><br>Disable this to keep the whole scene opaque and control passthrough "
      "manually — only elements marked with a <b>Passthrough</b> override (Shader / "
      "Elements Group / Texture Element tools) become camera windows. Useful for games "
      "that explicitly draw their menu backgrounds."
      "<br><br><dolphin_emphasis>If unsure, leave this checked.</dolphin_emphasis>");
  static constexpr char TR_PASSTHROUGH_REMOVE_BLACK_CLEARS_DESCRIPTION[] = QT_TR_NOOP(
      "Treats (near-)black EFB color clears as unrendered instead of covered."
      "<br><br>Most games clear the whole screen to black every frame, which normally "
      "marks everything as covered — the void around menus or behind a removed skybox "
      "stays opaque black. With this enabled, those cleared regions reveal the camera "
      "feed until the game draws over them. Colored clears (skies, white menu "
      "backgrounds) always stay opaque."
      "<br><br>Content the game actually draws — even pure black art, FMVs or letterbox "
      "bars drawn as geometry — is unaffected."
      "<br><br><dolphin_emphasis>If unsure, leave this checked.</dolphin_emphasis>");
  static constexpr char TR_PASSTHROUGH_SKY_DESCRIPTION[] = QT_TR_NOOP(
      "Shows your surroundings in place of the game's sky: the draws the skybox detection finds "
      "(the ones <b>Detect Skybox</b> puts at infinity, around the camera and far away) become "
      "camera windows, whether Detect Skybox is on or not."
      "<br><br>Some games keep their sky off the camera; their profile then sets how far across "
      "the ground (SkyboxMaxOffset)."
      "<br><br><dolphin_emphasis>If unsure, leave this unchecked.</dolphin_emphasis>");
  static constexpr char TR_PASSTHROUGH_SCENE_OPACITY_DESCRIPTION[] = QT_TR_NOOP(
      "Blends the entire rendered scene over the camera feed."
      "<br><br>1.00 shows the game fully opaque; lower values make everything on screen "
      "progressively see-through until only the real world remains at 0.00. Passthrough "
      "windows and the black void are unaffected (they are already fully transparent)."
      "<br><br><dolphin_emphasis>If unsure, leave this at 1.00.</dolphin_emphasis>");
  static constexpr char TR_PASSTHROUGH_COVERAGE_MODE_DESCRIPTION[] = QT_TR_NOOP(
      "Exact preserves game blending and logic operations by using a coverage prepass when "
      "the draw cannot safely write the coverage MRT."
      "<br><br>Fast may disable dual-source blending where required. Incompatible logic and "
      "custom draws still use a prepass."
      "<br><br><dolphin_emphasis>If unsure, select Exact.</dolphin_emphasis>");

  m_enable_openxr->SetDescription(tr(TR_ENABLE_OPENXR_DESCRIPTION));
  m_flat_screen->SetDescription(tr(TR_FLAT_SCREEN_DESCRIPTION));
  m_library_at_start->SetDescription(tr(TR_LIBRARY_AT_START_DESCRIPTION));
  m_library_after_game->SetDescription(tr(TR_LIBRARY_AFTER_GAME_DESCRIPTION));
  m_use_vulkan_multiview->SetDescription(tr(TR_USE_VULKAN_MULTIVIEW_DESCRIPTION));
  m_reference_space_mode->SetDescription(tr(TR_REFERENCE_SPACE_MODE_DESCRIPTION));
  m_tracking_mode->SetDescription(tr(TR_TRACKING_MODE_DESCRIPTION));
  m_d3d12_dred->SetDescription(tr(TR_D3D12_DRED_DESCRIPTION));
  m_units_per_meter->SetDescription(tr(TR_UNITS_PER_METER_DESCRIPTION));
  m_lean_back_angle->SetDescription(tr(TR_LEAN_BACK_ANGLE_DESCRIPTION));
  m_camera_forward->SetDescription(tr(TR_CAMERA_FORWARD_DESCRIPTION));
  m_camera_height->SetDescription(tr(TR_CAMERA_HEIGHT_DESCRIPTION));
  m_virtual_screen->SetDescription(tr(TR_VIRTUAL_SCREEN_DESCRIPTION));
  m_screen_distance->SetDescription(tr(TR_SCREEN_DISTANCE_DESCRIPTION));
  m_screen_size->SetDescription(tr(TR_SCREEN_SIZE_DESCRIPTION));
  m_head_locked_curvature->SetDescription(tr(TR_HEAD_LOCKED_CURVATURE_DESCRIPTION));
  m_show_messages->SetDescription(tr(TR_SHOW_MESSAGES_DESCRIPTION));
  m_show_performance->SetDescription(tr(TR_SHOW_PERFORMANCE_DESCRIPTION));
  m_dont_clear_screen->SetDescription(tr(TR_DONT_CLEAR_SCREEN_DESCRIPTION));
  m_head_cpu_cull->SetDescription(tr(TR_HEAD_CPU_CULL_DESCRIPTION));
  m_nonblocking_efb_access->SetDescription(tr(TR_NONBLOCKING_EFB_ACCESS_DESCRIPTION));
  m_async_efb_copies->SetDescription(tr(TR_ASYNC_EFB_COPIES_DESCRIPTION));
  m_nonblocking_perf_queries->SetDescription(tr(TR_NONBLOCKING_PERF_QUERIES_DESCRIPTION));
  m_mirror_view->SetDescription(tr(TR_MIRROR_VIEW_DESCRIPTION));
  m_forced_vbi_frequency->SetDescription(tr(TR_FORCED_VBI_FREQUENCY_DESCRIPTION));
  m_clear_efb_slider->SetDescription(tr(TR_CLEAR_EFB_COPIES_DESCRIPTION));
  m_remove_bars->SetDescription(tr(TR_REMOVE_BARS_DESCRIPTION));
  m_ortho_scissor_fix->SetDescription(tr(TR_ORTHO_SCISSOR_FIX_DESCRIPTION));
  m_detect_skybox->SetDescription(tr(TR_DETECT_SKYBOX_DESCRIPTION));
  m_skip_background_fill->SetDescription(tr(TR_SKIP_BACKGROUND_FILL_DESCRIPTION));
  m_gaze_ram_copies->SetDescription(tr(TR_GAZE_RAM_COPIES_DESCRIPTION));
  m_per_eye_screen_copies->SetDescription(tr(TR_PER_EYE_SCREEN_COPIES_DESCRIPTION));
  m_layered_palette_conversion_path->SetDescription(
      tr(TR_LAYERED_PALETTE_CONVERSION_PATH_DESCRIPTION));
  m_vr_gamma->SetDescription(tr(TR_VR_GAMMA_DESCRIPTION));
  m_hud_thickness->SetDescription(tr(TR_HUD_THICKNESS_DESCRIPTION));
  m_load_custom_shaders->SetDescription(tr(TR_LOAD_CUSTOM_SHADERS_DESCRIPTION));
  m_passthrough->SetDescription(tr(TR_PASSTHROUGH_DESCRIPTION));
  m_passthrough_remove_black_bg->SetDescription(tr(TR_PASSTHROUGH_REMOVE_BLACK_BG_DESCRIPTION));
  m_passthrough_sky->SetDescription(tr(TR_PASSTHROUGH_SKY_DESCRIPTION));
  m_passthrough_remove_black_clears->SetDescription(
      tr(TR_PASSTHROUGH_REMOVE_BLACK_CLEARS_DESCRIPTION));
  m_passthrough_scene_opacity->SetDescription(tr(TR_PASSTHROUGH_SCENE_OPACITY_DESCRIPTION));
  m_passthrough_coverage_mode->SetDescription(
      tr(TR_PASSTHROUGH_COVERAGE_MODE_DESCRIPTION));
}

#ifdef ENABLE_VR
QGroupBox* VRPane::CreateAgentServerGroup()
{
  auto* group = new QGroupBox(tr("Agent Server (MCP)"));
  auto* layout = new QGridLayout;
  group->setLayout(layout);

  auto* description = new QLabel(
      tr("Lets an AI agent (Claude Code or another MCP client) see the game, try VR overrides and "
         "search for codes with you. Listens on 127.0.0.1 only. On Quest, forward the port with "
         "adb forward tcp:PORT tcp:PORT."));
  description->setWordWrap(true);
  layout->addWidget(description, 0, 0, 1, 3);

  layout->addWidget(new ConfigBool(tr("Enable Agent Server"), Config::GFX_VR_AGENT_SERVER), 1, 0, 1,
                    3);
  layout->addWidget(new QLabel(tr("Port:")), 2, 0);
  layout->addWidget(new ConfigInteger(Config::GFX_VR_AGENT_SERVER_PORT_MIN,
                                      Config::GFX_VR_AGENT_SERVER_PORT_MAX,
                                      Config::GFX_VR_AGENT_SERVER_PORT),
                    2, 1, 1, 2);
  layout->addWidget(new QLabel(tr("Token (optional):")), 3, 0);
  auto* token = new ConfigText(Config::GFX_VR_AGENT_SERVER_TOKEN);
  token->setPlaceholderText(tr("Bearer token the client must send"));
  layout->addWidget(token, 3, 1, 1, 2);

  m_agent_server_status = new QLabel;
  layout->addWidget(new QLabel(tr("Status:")), 4, 0);
  layout->addWidget(m_agent_server_status, 4, 1, 1, 2);

  m_agent_server_command = new QLineEdit;
  m_agent_server_command->setReadOnly(true);
  auto* copy = new QPushButton(tr("Copy"));
  connect(copy, &QPushButton::clicked, this,
          [this] { QGuiApplication::clipboard()->setText(m_agent_server_command->text()); });
  layout->addWidget(new QLabel(tr("Claude Code:")), 5, 0);
  layout->addWidget(m_agent_server_command, 5, 1);
  layout->addWidget(copy, 5, 2);

  // The server restarts from a host job after the setting changes: refresh a moment later.
  connect(&Settings::Instance(), &Settings::ConfigChanged, this,
          [this] { QTimer::singleShot(500, this, &VRPane::UpdateAgentServerStatus); });
  UpdateAgentServerStatus();
  return group;
}

void VRPane::UpdateAgentServerStatus()
{
  const int port = Config::Get(Config::GFX_VR_AGENT_SERVER_PORT);
  const std::string token = Config::Get(Config::GFX_VR_AGENT_SERVER_TOKEN);
  QString command =
      QStringLiteral("claude mcp add --transport http dolphinxr http://127.0.0.1:%1/mcp").arg(port);
  if (!token.empty())
  {
    command +=
        QStringLiteral(" --header \"Authorization: Bearer %1\"").arg(QString::fromStdString(token));
  }
  m_agent_server_command->setText(command);
  m_agent_server_status->setText(
      QString::fromStdString(AgentServer::Server::GetInstance().GetStatusText()));
}
#endif

void VRPane::OnEmulationStateChanged(Core::State state)
{
  const bool running = state != Core::State::Uninitialized;
  m_enable_openxr->setEnabled(!running);
  m_flat_screen->setEnabled(!running);
  m_reference_space_mode->setEnabled(!running);
  m_use_vulkan_multiview->setEnabled(!running);
  m_d3d12_dred->setEnabled(!running);
}

void VRPane::ResetGeneralSettings()
{
  Config::ConfigChangeCallbackGuard guard;

  Config::SetBaseOrCurrent(Config::GFX_VR_ENABLE_OPENXR,
                           Config::GFX_VR_ENABLE_OPENXR.GetDefaultValue());
  Config::SetBaseOrCurrent(Config::GFX_VR_FLAT_SCREEN,
                           Config::GFX_VR_FLAT_SCREEN.GetDefaultValue());
  Config::SetBaseOrCurrent(Config::GFX_VR_LIBRARY_AT_START,
                           Config::GFX_VR_LIBRARY_AT_START.GetDefaultValue());
  Config::SetBaseOrCurrent(Config::GFX_VR_LIBRARY_AFTER_GAME,
                           Config::GFX_VR_LIBRARY_AFTER_GAME.GetDefaultValue());
  Config::SetBaseOrCurrent(Config::GFX_VR_REFERENCE_SPACE_MODE,
                           Config::GFX_VR_REFERENCE_SPACE_MODE.GetDefaultValue());
  Config::SetBaseOrCurrent(Config::GFX_VR_TRACKING_MODE,
                           Config::GFX_VR_TRACKING_MODE.GetDefaultValue());
  Config::SetBaseOrCurrent(Config::GFX_VR_D3D12_DRED, Config::GFX_VR_D3D12_DRED.GetDefaultValue());
  Config::SetBaseOrCurrent(Config::GFX_VR_UNITS_PER_METER,
                           Config::GFX_VR_UNITS_PER_METER.GetDefaultValue());
  Config::SetBaseOrCurrent(Config::GFX_VR_ENABLE_LEAN_BACK_ANGLE,
                           Config::GFX_VR_ENABLE_LEAN_BACK_ANGLE.GetDefaultValue());
  Config::SetBaseOrCurrent(Config::GFX_VR_LEAN_BACK_ANGLE,
                           Config::GFX_VR_LEAN_BACK_ANGLE.GetDefaultValue());
  Config::SetBaseOrCurrent(Config::GFX_VR_ENABLE_CAMERA_FORWARD,
                           Config::GFX_VR_ENABLE_CAMERA_FORWARD.GetDefaultValue());
  Config::SetBaseOrCurrent(Config::GFX_VR_CAMERA_FORWARD,
                           Config::GFX_VR_CAMERA_FORWARD.GetDefaultValue());
  Config::SetBaseOrCurrent(Config::GFX_VR_ENABLE_CAMERA_HEIGHT,
                           Config::GFX_VR_ENABLE_CAMERA_HEIGHT.GetDefaultValue());
  Config::SetBaseOrCurrent(Config::GFX_VR_CAMERA_HEIGHT,
                           Config::GFX_VR_CAMERA_HEIGHT.GetDefaultValue());
  Config::SetBaseOrCurrent(Config::GFX_VR_ENABLE_CAMERA_ANCHOR,
                           Config::GFX_VR_ENABLE_CAMERA_ANCHOR.GetDefaultValue());
  Config::SetBaseOrCurrent(Config::GFX_VR_CAMERA_ANCHOR_SMOOTHING,
                           Config::GFX_VR_CAMERA_ANCHOR_SMOOTHING.GetDefaultValue());
  Config::SetBaseOrCurrent(Config::GFX_VR_ENABLE_CONTROLLER_ANCHOR,
                           Config::GFX_VR_ENABLE_CONTROLLER_ANCHOR.GetDefaultValue());
  Config::SetBaseOrCurrent(Config::GFX_VR_VIRTUAL_SCREEN,
                           Config::GFX_VR_VIRTUAL_SCREEN.GetDefaultValue());
  Config::SetBaseOrCurrent(Config::GFX_VR_SCREEN_DISTANCE,
                           Config::GFX_VR_SCREEN_DISTANCE.GetDefaultValue());
  Config::SetBaseOrCurrent(Config::GFX_VR_SCREEN_SIZE,
                           Config::GFX_VR_SCREEN_SIZE.GetDefaultValue());
  Config::SetBaseOrCurrent(Config::GFX_VR_HEAD_LOCKED_CURVATURE,
                           Config::GFX_VR_HEAD_LOCKED_CURVATURE.GetDefaultValue());
  Config::SetBaseOrCurrent(Config::GFX_VR_SHOW_MESSAGES,
                           Config::GFX_VR_SHOW_MESSAGES.GetDefaultValue());
  Config::SetBaseOrCurrent(Config::GFX_VR_SHOW_PERFORMANCE,
                           Config::GFX_VR_SHOW_PERFORMANCE.GetDefaultValue());
  Config::SetBaseOrCurrent(Config::GFX_VR_MIRROR_VIEW,
                           Config::GFX_VR_MIRROR_VIEW.GetDefaultValue());
  Config::SetBaseOrCurrent(Config::GFX_VR_FORCED_VBI_FREQUENCY,
                           Config::GFX_VR_FORCED_VBI_FREQUENCY.GetDefaultValue());
  Config::SetBaseOrCurrent(Config::GFX_VR_AUTO_VBI_FROM_HMD,
                           Config::GFX_VR_AUTO_VBI_FROM_HMD.GetDefaultValue());
  Config::SetBaseOrCurrent(Config::GFX_VR_CLEAR_EFB_COPIES,
                           Config::GFX_VR_CLEAR_EFB_COPIES.GetDefaultValue());
  Config::SetBaseOrCurrent(Config::GFX_VR_GAMMA, Config::GFX_VR_GAMMA.GetDefaultValue());
  Config::SetBaseOrCurrent(Config::GFX_VR_EXACT_SCREEN_DEPTH,
                           Config::GFX_VR_EXACT_SCREEN_DEPTH.GetDefaultValue());
  Config::SetBaseOrCurrent(Config::GFX_VR_AUTO_NATIVE_EFB_EFFECTS,
                           Config::GFX_VR_AUTO_NATIVE_EFB_EFFECTS.GetDefaultValue());
  Config::SetBaseOrCurrent(Config::GFX_VR_HUD_THICKNESS,
                           Config::GFX_VR_HUD_THICKNESS.GetDefaultValue());
  Config::SetBaseOrCurrent(Config::GFX_VR_METROID_THERMAL_VISOR_FIX,
                           Config::GFX_VR_METROID_THERMAL_VISOR_FIX.GetDefaultValue());
  Config::SetBaseOrCurrent(Config::GFX_VR_METROID_D3D_THERMAL_PALETTE_FIX,
                           Config::GFX_VR_METROID_D3D_THERMAL_PALETTE_FIX.GetDefaultValue());
  Config::SetBaseOrCurrent(Config::GFX_VR_GAZE_RAM_COPIES,
                           Config::GFX_VR_GAZE_RAM_COPIES.GetDefaultValue());
  Config::SetBaseOrCurrent(Config::GFX_VR_PER_EYE_SCREEN_COPIES,
                           Config::GFX_VR_PER_EYE_SCREEN_COPIES.GetDefaultValue());

  // Advanced tab
  Config::SetBaseOrCurrent(Config::GFX_VR_USE_VULKAN_MULTIVIEW,
                           Config::GFX_VR_USE_VULKAN_MULTIVIEW.GetDefaultValue());
  Config::SetBaseOrCurrent(Config::GFX_VR_DONT_CLEAR_SCREEN,
                           Config::GFX_VR_DONT_CLEAR_SCREEN.GetDefaultValue());
  Config::SetBaseOrCurrent(Config::GFX_VR_HEAD_CPU_CULL,
                           Config::GFX_VR_HEAD_CPU_CULL.GetDefaultValue());
  Config::SetBaseOrCurrent(Config::GFX_VR_NONBLOCKING_EFB_ACCESS,
                           Config::GFX_VR_NONBLOCKING_EFB_ACCESS.GetDefaultValue());
  Config::SetBaseOrCurrent(Config::GFX_VR_ASYNC_EFB_COPIES,
                           Config::GFX_VR_ASYNC_EFB_COPIES.GetDefaultValue());
  Config::SetBaseOrCurrent(Config::GFX_VR_NONBLOCKING_PERF_QUERIES,
                           Config::GFX_VR_NONBLOCKING_PERF_QUERIES.GetDefaultValue());
  Config::SetBaseOrCurrent(Config::GFX_VR_REMOVE_BARS,
                           Config::GFX_VR_REMOVE_BARS.GetDefaultValue());
  Config::SetBaseOrCurrent(Config::GFX_VR_FRAME_SIZE_FROM_XFB,
                           Config::GFX_VR_FRAME_SIZE_FROM_XFB.GetDefaultValue());
  Config::SetBaseOrCurrent(Config::GFX_VR_PANES_ON_SCREEN,
                           Config::GFX_VR_PANES_ON_SCREEN.GetDefaultValue());
  Config::SetBaseOrCurrent(Config::GFX_VR_DETECT_RENDER_TARGETS,
                           Config::GFX_VR_DETECT_RENDER_TARGETS.GetDefaultValue());
  Config::SetBaseOrCurrent(Config::GFX_VR_ORTHO_SCISSOR_FIX,
                           Config::GFX_VR_ORTHO_SCISSOR_FIX.GetDefaultValue());
  Config::SetBaseOrCurrent(Config::GFX_VR_DETECT_SKYBOX,
                           Config::GFX_VR_DETECT_SKYBOX.GetDefaultValue());
  Config::SetBaseOrCurrent(Config::GFX_VR_SKIP_BACKGROUND_FILL,
                           Config::GFX_VR_SKIP_BACKGROUND_FILL.GetDefaultValue());
  Config::SetBaseOrCurrent(Config::GFX_VR_EAGER_HEARTBEAT,
                           Config::GFX_VR_EAGER_HEARTBEAT.GetDefaultValue());
  Config::SetBaseOrCurrent(Config::GFX_VR_FRAME_INTERPOLATION,
                           Config::GFX_VR_FRAME_INTERPOLATION.GetDefaultValue());
  Config::SetBaseOrCurrent(Config::GFX_VR_FRAME_INTERPOLATION_CAMERA_ESTIMATE,
                           Config::GFX_VR_FRAME_INTERPOLATION_CAMERA_ESTIMATE.GetDefaultValue());
  Config::SetBaseOrCurrent(Config::GFX_VR_FRAME_INTERPOLATION_VERTEX_BLENDS,
                           Config::GFX_VR_FRAME_INTERPOLATION_VERTEX_BLENDS.GetDefaultValue());
  Config::SetBaseOrCurrent(Config::GFX_VR_LOAD_CUSTOM_SHADERS,
                           Config::GFX_VR_LOAD_CUSTOM_SHADERS.GetDefaultValue());
  Config::SetBaseOrCurrent(Config::GFX_VR_PASSTHROUGH,
                           Config::GFX_VR_PASSTHROUGH.GetDefaultValue());
  Config::SetBaseOrCurrent(Config::GFX_VR_PASSTHROUGH_REMOVE_BLACK_BG,
                           Config::GFX_VR_PASSTHROUGH_REMOVE_BLACK_BG.GetDefaultValue());
  Config::SetBaseOrCurrent(Config::GFX_VR_PASSTHROUGH_REMOVE_BLACK_CLEARS,
                           Config::GFX_VR_PASSTHROUGH_REMOVE_BLACK_CLEARS.GetDefaultValue());
  Config::SetBaseOrCurrent(Config::GFX_VR_PASSTHROUGH_SKY,
                           Config::GFX_VR_PASSTHROUGH_SKY.GetDefaultValue());
  Config::SetBaseOrCurrent(Config::GFX_VR_PASSTHROUGH_SCENE_OPACITY,
                           Config::GFX_VR_PASSTHROUGH_SCENE_OPACITY.GetDefaultValue());
  Config::SetBaseOrCurrent(Config::GFX_VR_PASSTHROUGH_COVERAGE_MODE,
                           Config::GFX_VR_PASSTHROUGH_COVERAGE_MODE.GetDefaultValue());
}
