// Copyright 2026 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#ifdef ENABLE_VR

#include <array>
#include <compare>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "Common/CommonTypes.h"

namespace DiscIO
{
enum class Platform;
}

// The game library shown in the headset while no game runs (VRLibraryPage): its games, where their
// cards are, and how the grid scrolls. No drawing, no OpenXR.
namespace VR::Library
{
enum class Tab : u8
{
  GameCube,
  Wii,
  WiiWare,
  Settings,
  Controls,
};
constexpr size_t GAME_TAB_COUNT = 3;

// Triforce games go with the GameCube's, and homebrew with WiiWare, as in the Quest launcher.
Tab GetTabForPlatform(DiscIO::Platform platform);

struct Picture
{
  // A PNG file, or else RGBA pixels.
  std::vector<u8> png;
  std::vector<u8> pixels;
  u32 width = 0;
  u32 height = 0;

  bool operator==(const Picture&) const = default;
};

struct Game
{
  // What the launcher is asked to start.
  std::string path;
  std::string title;
  std::string maker;
  // Either can be null.
  std::shared_ptr<const Picture> cover;
  std::shared_ptr<const Picture> banner;
};

struct Content
{
  // By tab, sorted (SortGames).
  std::array<std::vector<Game>, GAME_TAB_COUNT> games;

  size_t GetGameCount() const;
};

// Orders titles as the desktop's list: without case, and numbers by their value.
std::weak_ordering CompareTitles(std::string_view a, std::string_view b);
void SortGames(std::vector<Game>* games);

// The tab to show: `wanted` if it has something to show, else the first tab with games, else the
// GameCube's.
Tab GetTabToShow(const Content& content, Tab wanted);
// The GameCube and Wii tabs always show, the WiiWare tab once it has games.
bool IsTabShown(const Content& content, Tab tab);

// Pixels scaled down by averaging whole blocks, so that neither side is over `max_side`. False when
// they are small enough already. RGBA.
bool ShrinkPixels(std::vector<u8>* pixels, u32* width, u32* height, u32 max_side);

// `text` in at most `max_lines` lines of `max_width`, broken at spaces, or anywhere in a word too
// long for a line. "..." ends the last line when the text does not fit. `measure` gives the width
// of a piece of text.
std::vector<std::string> WrapText(std::string_view text, float max_width, size_t max_lines,
                                  const std::function<float(std::string_view)>& measure);

// The scripts the UI font lacks, for the fonts to add.
struct Scripts
{
  bool japanese = false;
  bool korean = false;
  bool chinese = false;

  bool operator==(const Scripts&) const = default;
};
// Adds the scripts of `text` (UTF-8) to `scripts`. Ideographs alone count as Japanese.
void FindScripts(std::string_view text, Scripts* scripts);

struct Rect
{
  float x = 0.0f;
  float y = 0.0f;
  float width = 0.0f;
  float height = 0.0f;
};

// The cards of a tab: rows of covers with text under them. In pixels, from the grid's top left.
class Grid
{
public:
  // As many columns as fit `width` with covers at least `min_cover_width` wide.
  Grid(float width, float min_cover_width, float gap, float text_height);

  int GetColumns() const { return m_columns; }
  float GetRowHeight() const { return m_cover_height + m_text_height + m_gap; }
  float GetContentHeight(size_t count) const;
  // The cover of a card. Its text is below, as wide.
  Rect GetCover(size_t index) const;
  // The card at a point, among `count`. The gaps between cards are no card.
  std::optional<size_t> GetCardAt(float x, float y, size_t count) const;

  struct Range
  {
    size_t begin = 0;
    size_t end = 0;
  };
  // The cards of the rows between two heights.
  Range GetCardsBetween(float top, float bottom, size_t count) const;

private:
  int m_columns = 1;
  float m_gap = 0.0f;
  float m_cover_width = 0.0f;
  float m_cover_height = 0.0f;
  float m_text_height = 0.0f;
};

// How far a tab is scrolled, by the thumbstick or by dragging the cards, which keep moving for a
// moment once let go.
class Scroller
{
public:
  // A press that moved farther than this (in pixels) drags, and is no click. A laser pointer
  // wobbles by a few pixels.
  static constexpr float DRAG_THRESHOLD = 24.0f;

  float Get() const { return m_position; }
  void Set(float position);
  // The farthest it scrolls. Moves back if it is farther.
  void SetEnd(float end);
  float GetEnd() const { return m_end; }

  void Scroll(float distance);

  void Press(float x, float y);
  // While pressed.
  void Move(float x, float y, float delta_time);
  // True if the press was a click.
  bool Release();
  bool IsPressed() const { return m_pressed; }
  bool IsDragging() const { return m_dragging; }

  // Once a frame.
  void Update(float delta_time);

private:
  float m_position = 0.0f;
  float m_end = 0.0f;
  float m_speed = 0.0f;
  bool m_pressed = false;
  bool m_dragging = false;
  float m_press_x = 0.0f;
  float m_press_y = 0.0f;
  float m_last_y = 0.0f;
};
}  // namespace VR::Library

#endif  // ENABLE_VR
