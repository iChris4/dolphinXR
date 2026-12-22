// Copyright 2026 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include "VideoCommon/VR/VRLibraryPage.h"

#ifdef ENABLE_VR

#include <algorithm>
#include <cfloat>
#include <cstdlib>
#include <span>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

#include <fmt/format.h>
#include <imgui.h>

#include "Common/Buffer.h"
#include "Common/Config/Config.h"
#include "Common/Config/Layer.h"
#include "Common/FileUtil.h"
#include "Common/Image.h"
#include "Common/Logging/Log.h"
#include "Common/Timer.h"
#include "Common/VR/OpenXRInputState.h"
#include "Core/Config/GraphicsSettings.h"
#include "Core/Config/UISettings.h"

#include "VideoCommon/VR/OpenXRManager.h"
#include "VideoCommon/VR/OpenXRUtilityPage.h"
#include "VideoCommon/VR/VRLaserPanel.h"
#include "VideoCommon/VR/VRMenuActions.h"
#include "VideoCommon/VR/VRMenuTabs.h"
#include "VideoCommon/VR/VRMenuWidgets.h"
#include "VideoCommon/VR/VRPanelMath.h"
#include "VideoCommon/VideoConfig.h"

namespace VR::Library
{
void Link::Reset()
{
  std::lock_guard lock(m_mutex);
  m_start_request.reset();
  m_start_failed = false;
  m_cover_option_changed = false;
}

void Link::SetContent(std::shared_ptr<const Content> content)
{
  std::lock_guard lock(m_mutex);
  m_content = std::move(content);
}

void Link::SetBackendInfo(std::shared_ptr<const BackendInfo> info)
{
  std::lock_guard lock(m_mutex);
  m_backend_info = std::move(info);
}

std::optional<std::string> Link::TakeStartRequest()
{
  std::lock_guard lock(m_mutex);
  return std::exchange(m_start_request, std::nullopt);
}

void Link::NotifyStartFailed()
{
  std::lock_guard lock(m_mutex);
  m_start_failed = true;
}

bool Link::TakeCoverOptionChange()
{
  std::lock_guard lock(m_mutex);
  return std::exchange(m_cover_option_changed, false);
}

std::shared_ptr<const Content> Link::GetContent() const
{
  std::lock_guard lock(m_mutex);
  return m_content;
}

std::shared_ptr<const BackendInfo> Link::GetBackendInfo() const
{
  std::lock_guard lock(m_mutex);
  return m_backend_info;
}

void Link::RequestStart(std::string path)
{
  std::lock_guard lock(m_mutex);
  m_start_request = std::move(path);
}

bool Link::TakeStartFailure()
{
  std::lock_guard lock(m_mutex);
  return std::exchange(m_start_failed, false);
}

void Link::NotifyCoverOptionChanged()
{
  std::lock_guard lock(m_mutex);
  m_cover_option_changed = true;
}

Link::View Link::GetView() const
{
  std::lock_guard lock(m_mutex);
  return m_view;
}

void Link::SetView(const View& view)
{
  std::lock_guard lock(m_mutex);
  m_view = view;
}

namespace
{
// The panel, in pixels and meters: a little farther and wider than the in-game menu, whose text is
// as big to the eye.
constexpr u32 CANVAS_WIDTH = 1920;
constexpr u32 CANVAS_HEIGHT = 1200;
constexpr float PANEL_WIDTH_METERS = 2.2f;
constexpr float PANEL_DISTANCE_METERS = 1.8f;
constexpr float PANEL_VERTICAL_OFFSET_METERS = -0.1f;

// The cards.
constexpr float MIN_COVER_WIDTH = 220.0f;
constexpr float CARD_GAP = 28.0f;
constexpr float CARD_ROUNDING = 12.0f;
// Around the grid, for the card under the laser, which is drawn bigger.
constexpr float GRID_MARGIN = 14.0f;
constexpr float TITLE_FONT_SIZE = 24.0f;
constexpr float MAKER_FONT_SIZE = 20.0f;
constexpr size_t TITLE_LINES = 2;
constexpr float CARD_TEXT_HEIGHT = 10.0f + TITLE_LINES * 27.0f + 24.0f;
constexpr float SCROLLBAR_WIDTH = 24.0f;
// Rows per step of the thumbstick, which makes 8 a second at most.
constexpr float ROWS_PER_WHEEL_STEP = 0.4f;

// How many covers and banners stay in memory, and how large they are at most.
constexpr u32 MAX_PICTURES = 256;
constexpr u32 MAX_PICTURE_SIDE = 640;
// Decoding pictures takes this much of a frame at most.
constexpr u64 DECODE_BUDGET_US = 3'000;
constexpr float PICTURE_FADE_SECONDS = 0.15f;

// A start that takes longer than this waits for something, such as a question in a window.
constexpr u64 SLOW_START_US = 6'000'000;

constexpr ImU32 CARD_COLOR = IM_COL32(30, 36, 47, 255);
constexpr ImU32 HOVER_COLOR = IM_COL32(110, 180, 255, 255);
constexpr ImU32 TITLE_COLOR = IM_COL32(238, 241, 245, 255);
constexpr ImU32 DIM_COLOR = IM_COL32(150, 158, 170, 255);

const char* GetTabName(Tab tab)
{
  switch (tab)
  {
  case Tab::GameCube:
    return "GameCube";
  case Tab::Wii:
    return "Wii";
  case Tab::WiiWare:
    return "WiiWare";
  case Tab::Settings:
    return "Settings";
  case Tab::Controls:
    return "Controls";
  }
  return "";
}

float MeasureText(float size, std::string_view text)
{
  return ImGui::GetFont()
      ->CalcTextSizeA(size, FLT_MAX, 0.0f, text.data(), text.data() + text.size())
      .x;
}

void DrawText(ImDrawList* list, float size, const ImVec2& position, ImU32 color,
              std::string_view text)
{
  if (!text.empty())
    list->AddText(ImGui::GetFont(), size, position, color, text.data(), text.data() + text.size());
}

void DrawCenteredLines(ImDrawList* list, float size, const ImVec2& center, ImU32 color,
                       std::span<const std::string> lines)
{
  const float line_height = size * 1.15f;
  float y = center.y - line_height * static_cast<float>(lines.size()) * 0.5f;
  for (const std::string& line : lines)
  {
    DrawText(list, size, {center.x - MeasureText(size, line) * 0.5f, y}, color, line);
    y += line_height;
  }
}

// The covers and banners on the GPU: made as their cards come near the visible part of the grid,
// a few per frame. The ones not drawn for the longest time make room for others.
class PictureCache
{
public:
  struct Entry
  {
    // Keeps the picture, whose address is the key.
    std::shared_ptr<const Picture> picture;
    // ImTextureID_Invalid for a picture that cannot be shown.
    ImTextureID texture = ImTextureID_Invalid;
    float aspect = 1.0f;
    u64 created_us = 0;
    u64 last_frame = 0;
  };

  void BeginFrame()
  {
    ++m_frame;
    m_begin_us = Common::Timer::NowUs();
  }

  // Before ImGui::NewFrame(). False once the frame has no time left.
  bool Load(const std::shared_ptr<const Picture>& picture, OpenXRUtilityPictures& pictures)
  {
    if (!picture)
      return true;
    if (const auto it = m_entries.find(picture.get()); it != m_entries.end())
    {
      it->second.last_frame = m_frame;
      return true;
    }
    const u64 now_us = Common::Timer::NowUs();
    if (now_us - m_begin_us > DECODE_BUDGET_US || !MakeRoom(pictures))
      return false;

    Entry entry{.picture = picture, .created_us = now_us, .last_frame = m_frame};
    std::vector<u8> pixels;
    u32 width = 0;
    u32 height = 0;
    if (Decode(*picture, &pixels, &width, &height))
    {
      entry.aspect = static_cast<float>(width) / static_cast<float>(height);
      entry.texture = pictures.Create(pixels, width, height);
    }
    m_entries.emplace(picture.get(), std::move(entry));
    return true;
  }

  // Null until the picture is loaded, and for one that cannot be shown.
  const Entry* Find(const std::shared_ptr<const Picture>& picture) const
  {
    const auto it = m_entries.find(picture.get());
    return it != m_entries.end() && it->second.texture != ImTextureID_Invalid ? &it->second :
                                                                                nullptr;
  }

  // Whether `picture` is still to be loaded, so that its card stays empty meanwhile.
  bool IsPending(const std::shared_ptr<const Picture>& picture) const
  {
    return picture && !m_entries.contains(picture.get());
  }

private:
  static bool Decode(const Picture& picture, std::vector<u8>* pixels, u32* width, u32* height)
  {
    if (picture.png.empty())
    {
      *pixels = picture.pixels;
      *width = picture.width;
      *height = picture.height;
    }
    else
    {
      Common::UniqueBuffer<u8> data;
      if (!Common::LoadPNG(picture.png, &data, width, height))
        return false;
      pixels->assign(data.begin(), data.end());
    }
    if (*width == 0 || *height == 0 || pixels->size() < size_t{*width} * *height * 4)
      return false;
    ShrinkPixels(pixels, width, height, MAX_PICTURE_SIDE);
    return true;
  }

  // A picture used in the last frames may still be on screen.
  bool MakeRoom(OpenXRUtilityPictures& pictures)
  {
    if (m_entries.size() < MAX_PICTURES)
      return true;
    const auto oldest = std::ranges::min_element(
        m_entries, {}, [](const auto& item) { return item.second.last_frame; });
    if (oldest->second.last_frame + 2 >= m_frame)
      return false;
    if (oldest->second.texture != ImTextureID_Invalid)
      pictures.Destroy(oldest->second.texture);
    m_entries.erase(oldest);
    return true;
  }

  std::unordered_map<const Picture*, Entry> m_entries;
  u64 m_frame = 0;
  u64 m_begin_us = 0;
};

class Page final : public OpenXRUtilityPage
{
public:
  explicit Page(std::shared_ptr<Link> link)
      : m_link(std::move(link)), m_panel(CANVAS_WIDTH, CANVAS_HEIGHT), m_view(m_link->GetView()),
        m_controls_tab(CreateControlsTab())
  {
    m_settings_tabs.push_back(CreateVRSettingsTab());
    m_settings_tabs.push_back(CreateGraphicsTab());
    m_settings_tabs.push_back(CreateAudioTab());
  }

  ~Page() override
  {
    if (!m_manager)
      return;
    SaveView();
    if (!m_menu_tabs_open)
      return;
    VRMenuContext context = MakeContext();
    ForEachMenuTab([&](VRMenuTab& tab) { tab.OnClose(context); });
    // As the in-game menu: what was changed goes to the config files at once.
    m_actions.RunInBackground([](Core::System&) {
      if (const auto layer = Config::GetLayer(Config::LayerType::Base))
        layer->Save();
    });
  }

  bool Initialize(std::string* error) override
  {
    m_content = m_link->GetContent();
    if (!m_content)
    {
      *error = "The game library has no content.";
      return false;
    }
    m_view.tab = GetTabToShow(*m_content, m_view.tab);
    m_select_tab = true;
    return true;
  }

  ImageDesc GetImage() const override
  {
    return {.canvas_width = CANVAS_WIDTH,
            .width = m_panel.GetImageWidth(),
            .height = CANVAS_HEIGHT,
            .clear_color = {0.0f, 0.0f, 0.0f, 0.0f},
            .font_size = MenuWidgets::FONT_SIZE,
            .raw_colors = true,
            .max_pictures = MAX_PICTURES};
  }

  void SetStyle(ImGuiStyle* style) override
  {
    MenuWidgets::SetStyle(style);
    // A laser pointer wobbles: be generous before a press turns into a drag.
    ImGui::GetIO().MouseDragThreshold = 12.0f;
  }

  // The headset taken off can stop the session. The library waits for it to come back.
  bool WaitsWhileStopped() const override { return true; }

  void Update(const Frame& frame) override
  {
    if (!m_manager)
    {
      m_manager = &frame.manager;
      frame.manager.KeepMenuOpen();
    }
    frame.manager.SetPanelPassthrough(Config::Get(Config::GFX_VR_FLAT_SCREEN_PASSTHROUGH));

    const u64 now_us = Common::Timer::NowUs();
    ImGuiIO& io = ImGui::GetIO();
    io.DeltaTime =
        m_last_frame_us == 0 ?
            1.0f / 60.0f :
            std::clamp(static_cast<float>(now_us - m_last_frame_us) / 1e6f, 1.0f / 240.0f, 0.25f);
    m_last_frame_us = now_us;

    UpdateContent();
    UpdateFonts();
    LoadPictures(frame.pictures);

    m_snapshot = Common::VR::OpenXRInputState::GetSnapshot();
    UpdatePlacement(frame.manager);
    // The counts of presses start again when the input does.
    if (!m_snapshot.menu.open || m_snapshot.menu.open_serial != m_open_serial)
    {
      m_open_serial = m_snapshot.menu.open_serial;
      m_panel.EndDrag();
      m_panel.ResetInput(m_snapshot, m_panel.GetActiveHand());
    }
    m_panel.UpdateLasers(frame.manager, m_snapshot);
    m_panel.FeedMouse(frame.manager, m_snapshot);

    if (m_starting && m_link->TakeStartFailure())
    {
      m_actions.SetStatus(
          fmt::format("{} did not start. Look at Dolphin's window.", m_starting->title));
      m_starting.reset();
    }
  }

  void Draw(const Frame& frame) override
  {
    DrawPanel(frame.manager);
    m_panel.DrawOverlay();
    if (ImGui::IsMouseClicked(ImGuiMouseButton_Left) && ImGui::IsAnyItemHovered())
      Common::VR::OpenXRInputState::PulseHaptic(m_panel.GetActiveHand(), 0.3f, 15'000'000);
  }

  void AddLayers(const Frame& frame, std::vector<XrCompositionLayerBaseHeader*>* layers) override
  {
    if (!m_placed)
      return;
    m_quad = {XR_TYPE_COMPOSITION_LAYER_QUAD};
    // ImGui's image has premultiplied alpha.
    m_quad.layerFlags = XR_COMPOSITION_LAYER_BLEND_TEXTURE_SOURCE_ALPHA_BIT;
    m_quad.space = frame.manager.GetReferenceSpace();
    m_quad.eyeVisibility = XR_EYE_VISIBILITY_BOTH;
    m_quad.subImage.swapchain = frame.swapchain;
    m_quad.subImage.imageRect.extent = {static_cast<int32_t>(CANVAS_WIDTH),
                                        static_cast<int32_t>(CANVAS_HEIGHT)};
    m_quad.pose = m_panel.GetPose();
    m_quad.size = m_panel.GetSize();
    layers->push_back(reinterpret_cast<XrCompositionLayerBaseHeader*>(&m_quad));

    m_handle = m_panel.MakeHandleLayer(frame.manager, frame.swapchain);
    layers->push_back(reinterpret_cast<XrCompositionLayerBaseHeader*>(&m_handle));

    const uint32_t beam_count = m_panel.MakeBeamLayers(frame.manager, m_snapshot, frame.swapchain,
                                                       std::nullopt, 0.0f, &m_beams);
    for (uint32_t i = 0; i < beam_count; ++i)
      layers->push_back(reinterpret_cast<XrCompositionLayerBaseHeader*>(&m_beams[i]));
  }

  Result GetResult() const override { return m_closed ? Result::Closed : Result::Running; }

private:
  struct CardText
  {
    std::vector<std::string> title;
    std::vector<std::string> maker;
    // For a card without a picture.
    std::vector<std::string> big_title;
  };
  struct Starting
  {
    std::string title;
    u64 since_us = 0;
  };

  VRMenuContext MakeContext()
  {
    return {.actions = m_actions,
            .touched = m_touched,
            .manager = *m_manager,
            .backend_info = *m_backend_info,
            .in_game = false,
            .game_id = {},
            .flat_screen = Config::Get(Config::GFX_VR_FLAT_SCREEN)};
  }

  template <typename Function>
  void ForEachMenuTab(Function function)
  {
    for (const auto& tab : m_settings_tabs)
      function(*tab);
    function(*m_controls_tab);
  }

  void SaveView()
  {
    for (size_t i = 0; i < GAME_TAB_COUNT; ++i)
    {
      if (m_scrolled_back[i])
        m_view.scroll[i] = m_scrollers[i].Get();
    }
    m_link->SetView(m_view);
  }

  void UpdateContent()
  {
    if (std::shared_ptr<const BackendInfo> info = m_link->GetBackendInfo())
      m_backend_info = std::move(info);
    if (m_backend_info && !m_menu_tabs_open)
    {
      m_menu_tabs_open = true;
      VRMenuContext context = MakeContext();
      ForEachMenuTab([&](VRMenuTab& tab) { tab.OnOpen(context); });
    }

    std::shared_ptr<const Content> content = m_link->GetContent();
    if (content == m_content)
      return;
    m_content = std::move(content);
    m_card_texts.clear();
    // An index in the old list.
    m_pressed_card.reset();
    if (static_cast<size_t>(m_view.tab) < GAME_TAB_COUNT)
    {
      const Tab tab = GetTabToShow(*m_content, m_view.tab);
      m_select_tab |= tab != m_view.tab;
      m_view.tab = tab;
    }
  }

  // The UI font only has the Latin, Greek and Cyrillic letters. Titles in other scripts take the
  // system's fonts, loaded once there are such titles.
  void UpdateFonts()
  {
    if (m_content == m_fonts_content)
      return;
    m_fonts_content = m_content;
    Scripts scripts = m_scripts;
    for (const std::vector<Game>& games : m_content->games)
    {
      for (const Game& game : games)
      {
        FindScripts(game.title, &scripts);
        FindScripts(game.maker, &scripts);
      }
    }
    if (scripts.japanese && !m_scripts.japanese)
      AddSystemFont({{"YuGothM.ttc", "meiryo.ttc", "msgothic.ttc"}});
    if (scripts.korean && !m_scripts.korean)
      AddSystemFont({{"malgun.ttf", "gulim.ttc"}});
    if (scripts.chinese && !m_scripts.chinese)
      AddSystemFont({{"msyh.ttc", "simsun.ttc"}});
    m_scripts = scripts;
  }

  static void AddSystemFont(std::span<const char* const> names)
  {
#ifdef _WIN32
    const char* const windows = std::getenv("SystemRoot");
    if (!windows)
      return;
    for (const char* const name : names)
    {
      const std::string path = fmt::format("{}\\Fonts\\{}", windows, name);
      if (!File::Exists(path))
        continue;
      ImFontConfig config;
      config.MergeMode = true;
      if (ImGui::GetIO().Fonts->AddFontFromFileTTF(path.c_str(), MenuWidgets::FONT_SIZE, &config))
        return;
    }
#endif
  }

  static Grid MakeGrid(float width)
  {
    return Grid(width, MIN_COVER_WIDTH, CARD_GAP, CARD_TEXT_HEIGHT);
  }

  static bool AreCoversOn() { return Config::Get(Config::MAIN_USE_GAME_COVERS); }

  // The picture of a card: the cover, else the banner.
  static const std::shared_ptr<const Picture>& GetPicture(const Game& game)
  {
    return game.cover && AreCoversOn() ? game.cover : game.banner;
  }

  // The visible cards' pictures, then those of the rows around them.
  void LoadPictures(OpenXRUtilityPictures& pictures)
  {
    m_pictures.BeginFrame();
    const size_t tab = static_cast<size_t>(m_view.tab);
    if (tab >= GAME_TAB_COUNT || m_grid_width <= 0.0f)
      return;
    const std::vector<Game>& games = m_content->games[tab];
    const Grid grid = MakeGrid(m_grid_width);
    const float top = m_scrollers[tab].Get();
    const float bottom = top + m_grid_height;
    const float around = 3.0f * grid.GetRowHeight();
    for (const auto& [from, to] :
         {std::pair{top, bottom}, std::pair{bottom, bottom + around}, std::pair{top - around, top}})
    {
      const Grid::Range range = grid.GetCardsBetween(from, to, games.size());
      for (size_t i = range.begin; i < range.end; ++i)
      {
        if (!m_pictures.Load(GetPicture(games[i]), pictures))
          return;
      }
    }
  }

  void UpdatePlacement(const OpenXRManager& manager)
  {
    const auto& views = manager.GetEyeViews();
    const std::optional<PanelMath::YawAnchor> head =
        PanelMath::HeadYawAnchor(views[0].pose, views[1].pose);
    // Not tracked yet.
    if (!head)
      return;

    // A click of a thumbstick brings the panel back, wherever it is.
    bool recenter = false;
    for (size_t hand = 0; hand < m_thumbstick_held.size(); ++hand)
    {
      const bool held = m_snapshot.controllers[hand].thumbstick_button;
      recenter |= held && !m_thumbstick_held[hand] && !m_snapshot.menu.binding_capture;
      m_thumbstick_held[hand] = held;
    }
    if (recenter)
      m_manager->RequestRecenter();

    m_used |= m_panel.GetHandleState() != PanelHandle::State::Idle ||
              ImGui::IsMousePosValid(&ImGui::GetIO().MousePos);
    if (m_panel.TakeRecenter(manager) || !m_placed ||
        (!m_used && PanelMath::IsAstray(*head, m_panel.GetPose().position, PANEL_DISTANCE_METERS)))
    {
      m_panel.Place(manager, PANEL_WIDTH_METERS, PANEL_DISTANCE_METERS,
                    PANEL_VERTICAL_OFFSET_METERS);
      m_placed = true;
    }
  }

  void DrawPanel(OpenXRManager& manager)
  {
    ImGui::SetNextWindowPos({0.0f, 0.0f});
    ImGui::SetNextWindowSize({static_cast<float>(CANVAS_WIDTH), static_cast<float>(CANVAS_HEIGHT)});
    constexpr ImGuiWindowFlags window_flags =
        ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoResize |
        ImGuiWindowFlags_NoSavedSettings | ImGuiWindowFlags_NoBringToFrontOnFocus |
        ImGuiWindowFlags_NoScrollWithMouse | ImGuiWindowFlags_NoNav;
    if (ImGui::Begin("##vr_library", nullptr, window_flags))
    {
      DrawHeader(manager);
      ImGui::BeginDisabled(m_starting.has_value());
      DrawTabs();
      ImGui::EndDisabled();
      DrawFooter();
      DrawStarting();
    }
    ImGui::End();
  }

  void DrawHeader(OpenXRManager& manager)
  {
    ImGui::PushFont(nullptr, MenuWidgets::FONT_SIZE * 1.3f);
    ImGui::AlignTextToFramePadding();
    ImGui::TextUnformatted("DolphinXR");
    ImGui::PopFont();
    if (const size_t count = m_content->GetGameCount(); count > 0)
    {
      ImGui::SameLine();
      ImGui::AlignTextToFramePadding();
      ImGui::TextDisabled("%s", fmt::format("{} game{}", count, count == 1 ? "" : "s").c_str());
    }

    const ImGuiStyle& style = ImGui::GetStyle();
    const float recenter_width = ImGui::CalcTextSize("Recenter").x + style.FramePadding.x * 2.0f;
    const float close_width = ImGui::CalcTextSize("Close").x + style.FramePadding.x * 2.0f;
    ImGui::SameLine(ImGui::GetWindowWidth() - style.WindowPadding.x - recenter_width - close_width -
                    style.ItemSpacing.x);
    if (ImGui::Button("Recenter"))
      manager.RequestRecenter();
    ImGui::SameLine();
    if (ImGui::Button("Close"))
      m_closed = true;
  }

  void DrawTabs()
  {
    ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, {26.0f, 13.0f});
    const bool open = ImGui::BeginTabBar("##library_tabs");
    ImGui::PopStyleVar();
    if (!open)
      return;
    const bool select = std::exchange(m_select_tab, false);
    for (const Tab tab : {Tab::GameCube, Tab::Wii, Tab::WiiWare, Tab::Settings, Tab::Controls})
    {
      if (static_cast<size_t>(tab) < GAME_TAB_COUNT && !IsTabShown(*m_content, tab))
        continue;
      ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, {26.0f, 13.0f});
      const bool shown = ImGui::BeginTabItem(
          GetTabName(tab), nullptr,
          select && tab == m_view.tab ? ImGuiTabItemFlags_SetSelected : ImGuiTabItemFlags_None);
      ImGui::PopStyleVar();
      if (!shown)
        continue;
      // The tab bar still shows another tab in the frame that selects one.
      if (!select)
        m_view.tab = tab;
      const float footer_height =
          ImGui::GetFrameHeightWithSpacing() + ImGui::GetStyle().ItemSpacing.y;
      const float height = ImGui::GetContentRegionAvail().y - footer_height;
      if (tab == Tab::Settings)
        DrawSettings(height);
      else if (tab == Tab::Controls)
        DrawMenuTab(*m_controls_tab, height);
      else
        DrawGames(static_cast<size_t>(tab), height);
      ImGui::EndTabItem();
    }
    ImGui::EndTabBar();
  }

  void DrawMenuTab(VRMenuTab& tab, float height)
  {
    ImGui::BeginChild(tab.GetName(), {0.0f, height});
    if (m_menu_tabs_open)
    {
      VRMenuContext context = MakeContext();
      tab.Draw(context);
    }
    ImGui::EndChild();
  }

  void DrawSettings(float height)
  {
    if (!ImGui::BeginTabBar("##settings_tabs"))
      return;
    const float content_height = height - ImGui::GetFrameHeightWithSpacing();
    if (ImGui::BeginTabItem("Library"))
    {
      ImGui::BeginChild("##library_settings", {0.0f, content_height});
      DrawLibrarySettings();
      ImGui::EndChild();
      ImGui::EndTabItem();
    }
    for (const auto& tab : m_settings_tabs)
    {
      if (!ImGui::BeginTabItem(tab->GetName()))
        continue;
      DrawMenuTab(*tab, content_height);
      ImGui::EndTabItem();
    }
    ImGui::EndTabBar();
  }

  void DrawLibrarySettings()
  {
#ifdef _WIN32
    MenuWidgets::SectionHeader("Open This Library");
    MenuWidgets::Checkbox("When Dolphin Starts",
                          "Opens the library as Dolphin starts, if a headset is ready. It never "
                          "starts SteamVR by itself. Tools > Open VR Game Library opens it at any "
                          "time while no game runs.",
                          Config::GFX_VR_LIBRARY_AT_START, nullptr);
    MenuWidgets::Checkbox("After a VR Game",
                          "Comes back to the library when a game played in the headset ends.",
                          Config::GFX_VR_LIBRARY_AFTER_GAME, nullptr);
#endif

    MenuWidgets::SectionHeader("Look");
    if (MenuWidgets::Checkbox("Download Covers",
                              "Downloads the games' covers from GameTDB.com and shows them here "
                              "and in the desktop's grid. Without it, the games' own banners show.",
                              Config::MAIN_USE_GAME_COVERS, nullptr))
    {
      m_link->NotifyCoverOptionChanged();
    }
    if (m_manager->SupportsPassthrough())
    {
      MenuWidgets::Checkbox("Passthrough",
                            "Shows your room around the library, and around the flat screen in "
                            "games. Black without it.",
                            Config::GFX_VR_FLAT_SCREEN_PASSTHROUGH, nullptr);
    }
  }

  void DrawGames(size_t tab, float height)
  {
    const std::vector<Game>& games = m_content->games[tab];
    if (games.empty())
    {
      DrawNoGames(tab, height);
      return;
    }
    if (!AreCoversOn())
    {
      ImGui::TextDisabled("Covers are off: Settings > Library > Download Covers.");
      height -= ImGui::GetTextLineHeightWithSpacing();
    }

    const ImVec2 origin = ImGui::GetCursorScreenPos();
    const ImVec2 size{ImGui::GetContentRegionAvail().x, height};
    m_grid_width = size.x - SCROLLBAR_WIDTH - 3.0f * GRID_MARGIN;
    m_grid_height = size.y;
    const Grid grid = MakeGrid(m_grid_width);
    Scroller& scroller = m_scrollers[tab];
    scroller.SetEnd(grid.GetContentHeight(games.size()) + GRID_MARGIN - size.y);
    if (!m_scrolled_back[tab])
    {
      m_scrolled_back[tab] = true;
      scroller.Set(m_view.scroll[tab]);
    }
    const ImGuiIO& io = ImGui::GetIO();
    if (io.MouseWheel != 0.0f && !m_starting)
    {
      scroller.Scroll(-io.MouseWheel * grid.GetRowHeight() * ROWS_PER_WHEEL_STEP);
    }

    ImGui::InvisibleButton("##games", {size.x - SCROLLBAR_WIDTH - GRID_MARGIN, size.y});
    const auto get_card = [&] {
      return grid.GetCardAt(io.MousePos.x - origin.x - GRID_MARGIN,
                            io.MousePos.y - origin.y - GRID_MARGIN + scroller.Get(), games.size());
    };
    if (ImGui::IsItemActivated())
    {
      scroller.Press(io.MousePos.x, io.MousePos.y);
      m_pressed_card = get_card();
    }
    if (ImGui::IsItemActive())
      scroller.Move(io.MousePos.x, io.MousePos.y, io.DeltaTime);
    const std::optional<size_t> hovered = ImGui::IsItemHovered() ? get_card() : std::nullopt;
    if (ImGui::IsItemDeactivated() && scroller.Release() && m_pressed_card &&
        m_pressed_card == hovered)
    {
      Start(games[*hovered]);
    }
    scroller.Update(io.DeltaTime);

    ImDrawList* const list = ImGui::GetWindowDrawList();
    list->PushClipRect(origin, {origin.x + size.x, origin.y + size.y}, true);
    const Grid::Range range =
        grid.GetCardsBetween(scroller.Get() - GRID_MARGIN, scroller.Get() + size.y, games.size());
    const std::optional<size_t> raised = scroller.IsDragging() ? std::nullopt : hovered;
    for (size_t i = range.begin; i < range.end; ++i)
    {
      const Rect cover = grid.GetCover(i);
      const ImVec2 position{origin.x + GRID_MARGIN + cover.x,
                            origin.y + GRID_MARGIN + cover.y - scroller.Get()};
      DrawCard(list, games[i], position, {cover.width, cover.height}, i == raised);
    }
    list->PopClipRect();

    ImGui::SameLine(0.0f, GRID_MARGIN);
    DrawScrollbar(&scroller, size.y);
  }

  static void DrawNoGames(size_t tab, float height)
  {
    ImGui::BeginChild("##no_games", {0.0f, height});
    ImGui::Dummy({0.0f, height * 0.35f});
    const auto center = [](const std::string& text) {
      ImGui::SetCursorPosX((ImGui::GetWindowWidth() - ImGui::CalcTextSize(text.c_str()).x) * 0.5f);
      ImGui::TextUnformatted(text.c_str());
    };
    center(fmt::format("No {} games.", GetTabName(static_cast<Tab>(tab))));
    center("Add your game folders in Dolphin's window: Config > Paths.");
    ImGui::EndChild();
  }

  void DrawCard(ImDrawList* list, const Game& game, ImVec2 position, ImVec2 size, bool hovered)
  {
    const CardText& text = GetCardText(game, size.x);
    const float text_top = position.y + size.y + 10.0f;
    for (size_t i = 0; i < text.title.size(); ++i)
    {
      DrawText(list, TITLE_FONT_SIZE, {position.x, text_top + 27.0f * static_cast<float>(i)},
               TITLE_COLOR, text.title[i]);
    }
    if (!text.maker.empty())
    {
      DrawText(list, MAKER_FONT_SIZE,
               {position.x, text_top + 27.0f * static_cast<float>(text.title.size())}, DIM_COLOR,
               text.maker[0]);
    }

    if (hovered)
    {
      constexpr float GROWTH = 6.0f;
      position = {position.x - GROWTH, position.y - GROWTH};
      size = {size.x + 2.0f * GROWTH, size.y + 2.0f * GROWTH};
    }
    const ImVec2 end{position.x + size.x, position.y + size.y};
    list->AddRectFilled(position, end, CARD_COLOR, CARD_ROUNDING);

    const std::shared_ptr<const Picture>& picture = GetPicture(game);
    if (const PictureCache::Entry* const entry = m_pictures.Find(picture))
    {
      const float age = static_cast<float>(m_last_frame_us - entry->created_us) / 1e6f;
      const float alpha = std::clamp(age / PICTURE_FADE_SECONDS, 0.0f, 1.0f);
      const ImU32 color = IM_COL32(255, 255, 255, static_cast<int>(alpha * 255.0f));
      // As big as it fits, for covers of another shape too.
      const bool is_cover = picture == game.cover;
      const float border = is_cover ? 0.0f : 10.0f;
      float width = size.x - 2.0f * border;
      float height = width / entry->aspect;
      if (height > size.y)
      {
        height = size.y;
        width = height * entry->aspect;
      }
      else if (is_cover && height > size.y * 0.97f)
      {
        // Nearly the card's shape: no line of the card shows beside it.
        height = size.y;
      }
      const ImVec2 begin{position.x + (size.x - width) * 0.5f,
                         position.y + (size.y - height) * 0.5f};
      list->AddImageRounded(entry->texture, begin, {begin.x + width, begin.y + height},
                            {0.0f, 0.0f}, {1.0f, 1.0f}, color,
                            is_cover ? CARD_ROUNDING : CARD_ROUNDING * 0.5f);
    }
    else if (!m_pictures.IsPending(picture))
    {
      DrawCenteredLines(list, MenuWidgets::FONT_SIZE,
                        {position.x + size.x * 0.5f, position.y + size.y * 0.5f}, TITLE_COLOR,
                        text.big_title);
    }
    if (hovered)
      list->AddRect(position, end, HOVER_COLOR, CARD_ROUNDING, 0, 5.0f);
  }

  const CardText& GetCardText(const Game& game, float width)
  {
    const auto [it, is_new] = m_card_texts.try_emplace(&game);
    CardText& text = it->second;
    if (is_new)
    {
      const auto measure = [](float size) {
        return [size](std::string_view piece) { return MeasureText(size, piece); };
      };
      text.title = WrapText(game.title, width, TITLE_LINES, measure(TITLE_FONT_SIZE));
      text.maker = WrapText(game.maker, width, 1, measure(MAKER_FONT_SIZE));
      text.big_title = WrapText(game.title, width - 28.0f, 6, measure(MenuWidgets::FONT_SIZE));
    }
    return text;
  }

  static void DrawScrollbar(Scroller* scroller, float height)
  {
    const ImVec2 origin = ImGui::GetCursorScreenPos();
    ImGui::InvisibleButton("##scrollbar", {SCROLLBAR_WIDTH, height});
    if (scroller->GetEnd() <= 0.0f)
      return;
    const float grab_height = std::max(height * height / (height + scroller->GetEnd()), 60.0f);
    const float room = height - grab_height;
    if (ImGui::IsItemActive())
    {
      const float y = ImGui::GetIO().MousePos.y - origin.y - grab_height * 0.5f;
      scroller->Scroll(std::clamp(y / room, 0.0f, 1.0f) * scroller->GetEnd() - scroller->Get());
    }
    const ImGuiCol color = ImGui::IsItemActive()  ? ImGuiCol_ScrollbarGrabActive :
                           ImGui::IsItemHovered() ? ImGuiCol_ScrollbarGrabHovered :
                                                    ImGuiCol_ScrollbarGrab;
    ImDrawList* const list = ImGui::GetWindowDrawList();
    const float top = origin.y + room * scroller->Get() / scroller->GetEnd();
    list->AddRectFilled({origin.x + 4.0f, top},
                        {origin.x + SCROLLBAR_WIDTH - 4.0f, top + grab_height},
                        ImGui::GetColorU32(color), 8.0f);
  }

  void DrawFooter()
  {
    ImGui::SetCursorPosY(ImGui::GetWindowHeight() - ImGui::GetStyle().WindowPadding.y -
                         ImGui::GetFrameHeight());
    ImGui::AlignTextToFramePadding();
    const std::string status = m_actions.GetStatus();
    if (m_panel.GetHandleState() != PanelHandle::State::Idle)
      ImGui::TextDisabled("Hold the trigger to move the library    Thumbstick: farther / nearer");
    else if (!status.empty())
      ImGui::TextUnformatted(status.c_str());
    else if (static_cast<size_t>(m_view.tab) < GAME_TAB_COUNT)
      ImGui::TextDisabled("Trigger: play    Thumbstick: scroll    Thumbstick click: recenter");
    else
      ImGui::TextDisabled("Trigger: select    Thumbstick: scroll    Thumbstick click: recenter");
  }

  void Start(const Game& game)
  {
    INFO_LOG_FMT(OPENXR, "VR library: starting a game");
    m_starting = {game.title, Common::Timer::NowUs()};
    m_link->RequestStart(game.path);
  }

  // Over the tabs, until the game's own session replaces this one.
  void DrawStarting()
  {
    if (!m_starting)
      return;
    ImDrawList* const list = ImGui::GetForegroundDrawList();
    const ImVec2 center{CANVAS_WIDTH * 0.5f, CANVAS_HEIGHT * 0.5f};
    const bool slow = Common::Timer::NowUs() - m_starting->since_us > SLOW_START_US;
    const float size = MenuWidgets::FONT_SIZE * 1.3f;
    std::vector<std::string> lines =
        WrapText(fmt::format("Starting {}...", m_starting->title), 900.0f, 3,
                 [size](std::string_view piece) { return MeasureText(size, piece); });
    if (slow)
      lines.emplace_back("Look at Dolphin's window: it may ask something.");
    list->AddRectFilled({0.0f, 100.0f}, {CANVAS_WIDTH, CANVAS_HEIGHT}, IM_COL32(9, 11, 15, 190),
                        16.0f, ImDrawFlags_RoundCornersBottom);
    list->AddRectFilled({center.x - 540.0f, center.y - 130.0f},
                        {center.x + 540.0f, center.y + 130.0f}, CARD_COLOR, 20.0f);
    DrawCenteredLines(list, size, center, TITLE_COLOR, lines);
  }

  const std::shared_ptr<Link> m_link;
  LaserPanel m_panel;
  Link::View m_view;
  VRMenuActions m_actions{true};
  MenuWidgets::TouchedKeys m_touched;
  std::vector<std::unique_ptr<VRMenuTab>> m_settings_tabs;
  std::unique_ptr<VRMenuTab> m_controls_tab;
  // From the first frame on. The session destroys it after the page.
  OpenXRManager* m_manager = nullptr;
  // The settings' and controls' tabs had their OnOpen().
  bool m_menu_tabs_open = false;

  std::shared_ptr<const Content> m_content;
  std::shared_ptr<const BackendInfo> m_backend_info;
  std::shared_ptr<const Content> m_fonts_content;
  Scripts m_scripts;
  PictureCache m_pictures;
  // Of the games of m_content.
  std::unordered_map<const Game*, CardText> m_card_texts;

  Common::VR::OpenXRInputSnapshot m_snapshot;
  uint32_t m_open_serial = 0;
  std::array<bool, 2> m_thumbstick_held{};
  u64 m_last_frame_us = 0;
  bool m_placed = false;
  // Pointed at since it was placed.
  bool m_used = false;
  bool m_closed = false;

  bool m_select_tab = false;
  std::array<Scroller, GAME_TAB_COUNT> m_scrollers;
  // Whether each tab went back to where it was in the last session.
  std::array<bool, GAME_TAB_COUNT> m_scrolled_back{};
  float m_grid_width = 0.0f;
  float m_grid_height = 0.0f;
  std::optional<size_t> m_pressed_card;
  std::optional<Starting> m_starting;

  XrCompositionLayerQuad m_quad{XR_TYPE_COMPOSITION_LAYER_QUAD};
  XrCompositionLayerQuad m_handle{XR_TYPE_COMPOSITION_LAYER_QUAD};
  std::array<XrCompositionLayerQuad, 2> m_beams{};
};
}  // namespace

std::unique_ptr<OpenXRUtilityPage> CreatePage(std::shared_ptr<Link> link)
{
  return std::make_unique<Page>(std::move(link));
}
}  // namespace VR::Library

#endif  // ENABLE_VR
