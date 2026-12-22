// Copyright 2026 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include "VideoCommon/VR/VRLibraryModel.h"

#ifdef ENABLE_VR

#include <algorithm>
#include <cmath>
#include <utility>

#include "DiscIO/Enums.h"

namespace VR::Library
{
namespace
{
// The box art of both consoles, as GameTDB's pictures.
constexpr float COVER_ASPECT = 224.0f / 160.0f;

constexpr std::string_view ELLIPSIS = "...";

bool IsDigit(char c)
{
  return c >= '0' && c <= '9';
}

char ToLower(char c)
{
  return c >= 'A' && c <= 'Z' ? static_cast<char>(c - 'A' + 'a') : c;
}

// How many bytes the UTF-8 character at `position` takes.
size_t GetCharacterSize(std::string_view text, size_t position)
{
  size_t size = 1;
  while (position + size < text.size() && (static_cast<u8>(text[position + size]) & 0xC0) == 0x80)
  {
    ++size;
  }
  return size;
}

std::string_view TrimSpaces(std::string_view text)
{
  const size_t begin = text.find_first_not_of(" \n\r\t");
  if (begin == std::string_view::npos)
    return {};
  return text.substr(begin, text.find_last_not_of(" \n\r\t") - begin + 1);
}

// How much of `text` fits into `max_width`, in bytes: up to a space, or up to any character when
// the first word is too long. At least one character.
size_t GetLineSize(std::string_view text, float max_width,
                   const std::function<float(std::string_view)>& measure)
{
  size_t last_break = 0;
  size_t size = 0;
  while (size < text.size())
  {
    const size_t next = size + GetCharacterSize(text, size);
    if (text[size] == ' ')
      last_break = size;
    if (size > 0 && measure(text.substr(0, next)) > max_width)
      return last_break > 0 ? last_break : size;
    size = next;
  }
  return size;
}
}  // namespace

Tab GetTabForPlatform(DiscIO::Platform platform)
{
  switch (platform)
  {
  case DiscIO::Platform::WiiDisc:
    return Tab::Wii;
  case DiscIO::Platform::WiiWAD:
  case DiscIO::Platform::ELFOrDOL:
    return Tab::WiiWare;
  case DiscIO::Platform::GameCubeDisc:
  case DiscIO::Platform::Triforce:
  default:
    return Tab::GameCube;
  }
}

size_t Content::GetGameCount() const
{
  size_t count = 0;
  for (const std::vector<Game>& tab : games)
    count += tab.size();
  return count;
}

std::weak_ordering CompareTitles(std::string_view a, std::string_view b)
{
  size_t i = 0;
  size_t j = 0;
  while (i < a.size() && j < b.size())
  {
    if (IsDigit(a[i]) && IsDigit(b[j]))
    {
      while (i < a.size() && a[i] == '0')
        ++i;
      while (j < b.size() && b[j] == '0')
        ++j;
      const size_t begin_a = i;
      const size_t begin_b = j;
      while (i < a.size() && IsDigit(a[i]))
        ++i;
      while (j < b.size() && IsDigit(b[j]))
        ++j;
      // The longer number is the bigger one.
      if (const auto order = (i - begin_a) <=> (j - begin_b); order != 0)
        return order;
      if (const auto order = a.substr(begin_a, i - begin_a) <=> b.substr(begin_b, j - begin_b);
          order != 0)
      {
        return order;
      }
      continue;
    }
    const u8 char_a = static_cast<u8>(ToLower(a[i++]));
    const u8 char_b = static_cast<u8>(ToLower(b[j++]));
    if (char_a != char_b)
      return char_a <=> char_b;
  }
  return (a.size() - i) <=> (b.size() - j);
}

void SortGames(std::vector<Game>* games)
{
  std::ranges::stable_sort(*games, [](const Game& a, const Game& b) {
    const std::weak_ordering order = CompareTitles(a.title, b.title);
    return order != 0 ? order < 0 : a.path < b.path;
  });
}

bool IsTabShown(const Content& content, Tab tab)
{
  return tab != Tab::WiiWare || !content.games[static_cast<size_t>(Tab::WiiWare)].empty();
}

Tab GetTabToShow(const Content& content, Tab wanted)
{
  const size_t index = static_cast<size_t>(wanted);
  if (index >= GAME_TAB_COUNT || !content.games[index].empty())
    return wanted;
  for (size_t i = 0; i < GAME_TAB_COUNT; ++i)
  {
    if (!content.games[i].empty())
      return static_cast<Tab>(i);
  }
  return IsTabShown(content, wanted) ? wanted : Tab::GameCube;
}

bool ShrinkPixels(std::vector<u8>* pixels, u32* width, u32* height, u32 max_side)
{
  const u32 side = std::max(*width, *height);
  if (side <= max_side || max_side == 0)
    return false;
  const u32 factor = (side + max_side - 1) / max_side;
  const u32 new_width = std::max(*width / factor, 1u);
  const u32 new_height = std::max(*height / factor, 1u);
  std::vector<u8> result(size_t{new_width} * new_height * 4);
  for (u32 y = 0; y < new_height; ++y)
  {
    for (u32 x = 0; x < new_width; ++x)
    {
      std::array<u32, 4> sum{};
      u32 count = 0;
      for (u32 v = y * factor; v < std::min((y + 1) * factor, *height); ++v)
      {
        for (u32 u = x * factor; u < std::min((x + 1) * factor, *width); ++u)
        {
          const u8* const pixel = &(*pixels)[(size_t{v} * *width + u) * 4];
          for (size_t i = 0; i < sum.size(); ++i)
            sum[i] += pixel[i];
          ++count;
        }
      }
      for (size_t i = 0; i < sum.size(); ++i)
      {
        result[(size_t{y} * new_width + x) * 4 + i] = static_cast<u8>((sum[i] + count / 2) / count);
      }
    }
  }
  *pixels = std::move(result);
  *width = new_width;
  *height = new_height;
  return true;
}

std::vector<std::string> WrapText(std::string_view text, float max_width, size_t max_lines,
                                  const std::function<float(std::string_view)>& measure)
{
  std::vector<std::string> lines;
  text = TrimSpaces(text);
  while (!text.empty() && lines.size() < max_lines)
  {
    const size_t size = GetLineSize(text, max_width, measure);
    if (size < text.size() && lines.size() + 1 == max_lines)
    {
      // The last line, and there is more: as many characters as fit with the dots.
      std::string line;
      for (size_t position = 0; position < text.size();)
      {
        const size_t next = position + GetCharacterSize(text, position);
        std::string longer = std::string(TrimSpaces(text.substr(0, next)));
        longer += ELLIPSIS;
        if (position > 0 && measure(longer) > max_width)
          break;
        line = std::move(longer);
        position = next;
      }
      lines.push_back(std::move(line));
      break;
    }
    lines.emplace_back(TrimSpaces(text.substr(0, size)));
    text = TrimSpaces(text.substr(size));
  }
  return lines;
}

void FindScripts(std::string_view text, Scripts* scripts)
{
  bool ideographs = false;
  bool kana_or_hangul = false;
  for (size_t i = 0; i < text.size();)
  {
    const size_t size = GetCharacterSize(text, i);
    // The scripts looked for take three bytes or more.
    if (size >= 3)
    {
      u32 code = static_cast<u8>(text[i]) & (size == 3 ? 0x0F : 0x07);
      for (size_t j = 1; j < size; ++j)
        code = (code << 6) | (static_cast<u8>(text[i + j]) & 0x3F);
      if ((code >= 0x3040 && code <= 0x30FF) || (code >= 0xFF65 && code <= 0xFF9F))
      {
        scripts->japanese = true;
        kana_or_hangul = true;
      }
      else if ((code >= 0xAC00 && code <= 0xD7AF) || (code >= 0x1100 && code <= 0x11FF) ||
               (code >= 0x3130 && code <= 0x318F))
      {
        scripts->korean = true;
        kana_or_hangul = true;
      }
      // CJK punctuation, ideographs and full-width letters.
      else if ((code >= 0x2E80 && code <= 0x9FFF) || (code >= 0xF900 && code <= 0xFAFF) ||
               (code >= 0xFF00 && code <= 0xFFEF) || code >= 0x20000)
      {
        ideographs = true;
      }
    }
    i += size;
  }
  // Without kana, a title in ideographs can be Japanese or Chinese. The Japanese fonts have most
  // of the characters of both; the Chinese ones have the others.
  if (ideographs && !kana_or_hangul)
  {
    scripts->japanese = true;
    scripts->chinese = true;
  }
  else if (ideographs)
  {
    scripts->japanese = true;
  }
}

Grid::Grid(float width, float min_cover_width, float gap, float text_height)
    : m_gap(gap), m_text_height(text_height)
{
  m_columns = std::max(static_cast<int>((width + gap) / (min_cover_width + gap)), 1);
  m_cover_width =
      std::floor((width - gap * static_cast<float>(m_columns - 1)) / static_cast<float>(m_columns));
  m_cover_height = std::floor(m_cover_width * COVER_ASPECT);
}

float Grid::GetContentHeight(size_t count) const
{
  const size_t rows = (count + m_columns - 1) / m_columns;
  return static_cast<float>(rows) * GetRowHeight();
}

Rect Grid::GetCover(size_t index) const
{
  const float column = static_cast<float>(index % m_columns);
  const float row = static_cast<float>(index / m_columns);
  return {column * (m_cover_width + m_gap), row * GetRowHeight(), m_cover_width, m_cover_height};
}

std::optional<size_t> Grid::GetCardAt(float x, float y, size_t count) const
{
  if (x < 0.0f || y < 0.0f)
    return std::nullopt;
  const size_t column = static_cast<size_t>(x / (m_cover_width + m_gap));
  const size_t row = static_cast<size_t>(y / GetRowHeight());
  const size_t index = row * m_columns + column;
  if (column >= static_cast<size_t>(m_columns) || index >= count)
    return std::nullopt;
  const Rect cover = GetCover(index);
  if (x > cover.x + cover.width || y > cover.y + cover.height + m_text_height)
    return std::nullopt;
  return index;
}

Grid::Range Grid::GetCardsBetween(float top, float bottom, size_t count) const
{
  const float row_height = GetRowHeight();
  const auto get_row = [&](float y) {
    return static_cast<size_t>(std::max(std::floor(y / row_height), 0.0f));
  };
  if (bottom <= 0.0f || bottom <= top)
    return {};
  const size_t begin = std::min(get_row(top) * m_columns, count);
  const size_t end = std::min((get_row(bottom) + 1) * m_columns, count);
  return {begin, end};
}

void Scroller::Set(float position)
{
  m_position = std::clamp(position, 0.0f, m_end);
}

void Scroller::SetEnd(float end)
{
  m_end = std::max(end, 0.0f);
  Set(m_position);
}

void Scroller::Scroll(float distance)
{
  m_speed = 0.0f;
  Set(m_position + distance);
}

void Scroller::Press(float x, float y)
{
  m_pressed = true;
  // A press on cards still moving stops them, and is no click.
  m_dragging = std::abs(m_speed) > 100.0f;
  m_speed = 0.0f;
  m_press_x = x;
  m_press_y = y;
  m_last_y = y;
}

void Scroller::Move(float x, float y, float delta_time)
{
  if (!m_pressed)
    return;
  if (!m_dragging)
  {
    if (std::hypot(x - m_press_x, y - m_press_y) <= DRAG_THRESHOLD)
      return;
    // From here on, so that the cards do not jump by the threshold.
    m_dragging = true;
    m_last_y = y;
    return;
  }
  const float distance = m_last_y - y;
  m_last_y = y;
  Set(m_position + distance);
  if (delta_time > 0.0f)
  {
    // The mean of the last tenth of a second or so.
    const float weight = 1.0f - std::exp(-delta_time / 0.05f);
    m_speed += (distance / delta_time - m_speed) * weight;
  }
}

bool Scroller::Release()
{
  const bool clicked = m_pressed && !m_dragging;
  m_pressed = false;
  m_dragging = false;
  return clicked;
}

void Scroller::Update(float delta_time)
{
  if (m_pressed || m_speed == 0.0f)
    return;
  Set(m_position + m_speed * delta_time);
  m_speed *= std::exp(-delta_time / 0.35f);
  if (std::abs(m_speed) < 20.0f || m_position <= 0.0f || m_position >= m_end)
    m_speed = 0.0f;
}
}  // namespace VR::Library

#endif  // ENABLE_VR
