// Copyright 2026 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include "VideoCommon/VR/CopiedPasses.h"

#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
#include <numbers>

#include <fmt/format.h>

#include "Common/Logging/Log.h"
#include "VideoCommon/XFMemory.h"

namespace VR::CopiedPasses
{
namespace
{
// Distinct keys followed in a frame: a key first drawn when the table is full is not followed,
// and so never becomes a copied pass's (the keys in the table have all their passes).
constexpr size_t MAX_KEYS = 64;
// Passes followed in a frame; the passes after the last one share it, and it is never mapped.
constexpr size_t MAX_PASSES = 32;
constexpr size_t LAST_PASS = MAX_PASSES - 1;
// Copy addresses remembered (the least recently used goes first).
constexpr size_t MAX_COPIES = 32;
// The keys of the pass that made a copy, kept with it: a copy made by a pass of more keys is not
// a candidate (a draw's key could not be told from them).
constexpr size_t MAX_COPY_KEYS = 16;
// Copies of one pass (a pass copied twice, at two sizes).
constexpr size_t MAX_PASS_COPIES = 4;
// A mapped copy address that no perspective draw of another key sampled for this many frames is
// no longer mapped.
constexpr u32 FORGET_FRAMES = 30;
// A copy of a pane: smaller than this part of the displayed frame in width or in height.
constexpr float PANE_FRACTION = 0.9f;

struct KeyInfo
{
  u64 key = 0;
  bool perspective = false;
  std::array<float, 6> projection{};
  float viewport_width = 0.0f;
  float viewport_height = 0.0f;
};

struct KeyUse
{
  KeyInfo info;
  // Bit p: drawn in pass p of the frame.
  u32 passes = 0;
};

struct Copy
{
  u32 address = 0;
  // A depth copy, or a copy of a pane.
  bool candidate = false;
  // A perspective draw of another key sampled it.
  bool mapped = false;
  u32 last_used_frame = 0;
  u32 last_mapped_frame = 0;
  std::array<u64, MAX_COPY_KEYS> keys{};
  size_t key_count = 0;
};

struct Pass
{
  bool drawn = false;
  std::array<u32, MAX_PASS_COPIES> copies{};
  size_t copy_count = 0;
};

std::array<KeyUse, MAX_KEYS> s_keys;
size_t s_key_count = 0;
size_t s_last_key = 0;

std::array<Pass, MAX_PASSES> s_passes;
size_t s_pass = 0;

std::array<Copy, MAX_COPIES> s_copies;
size_t s_copy_count = 0;

std::array<KeyInfo, MAX_KEYS> s_active;
size_t s_active_count = 0;

u32 s_frame = 0;
int s_xfb_width = 0;
int s_xfb_height = 0;

u64 Mix(u64 hash, u64 value)
{
  // splitmix64's finalizer over the running hash.
  hash ^= value + 0x9e3779b97f4a7c15ULL + (hash << 6) + (hash >> 2);
  hash ^= hash >> 30;
  hash *= 0xbf58476d1ce4e5b9ULL;
  hash ^= hash >> 27;
  hash *= 0x94d049bb133111ebULL;
  hash ^= hash >> 31;
  return hash;
}

Copy* FindCopy(u32 address)
{
  for (size_t i = 0; i < s_copy_count; ++i)
  {
    if (s_copies[i].address == address)
      return &s_copies[i];
  }
  return nullptr;
}

KeyUse* FindKey(u64 key)
{
  if (s_last_key < s_key_count && s_keys[s_last_key].info.key == key)
    return &s_keys[s_last_key];
  for (size_t i = 0; i < s_key_count; ++i)
  {
    if (s_keys[i].info.key == key)
    {
      s_last_key = i;
      return &s_keys[i];
    }
  }
  return nullptr;
}

bool IsMappedAddress(u32 address)
{
  const Copy* const copy = FindCopy(address);
  return copy && copy->candidate && copy->mapped;
}

// Ends the pass the draws so far belong to (an empty one ends nothing).
void EndPass()
{
  if (s_passes[s_pass].drawn && s_pass < LAST_PASS)
    ++s_pass;
}

std::string DescribeKey(const KeyInfo& info)
{
  const auto& p = info.projection;
  std::string projection;
  if (info.perspective)
  {
    const float hfov = p[0] != 0.0f ? 2.0f * std::atan(1.0f / std::fabs(p[0])) : 0.0f;
    const float vfov = p[2] != 0.0f ? 2.0f * std::atan(1.0f / std::fabs(p[2])) : 0.0f;
    constexpr float DEGREES = 180.0f / std::numbers::pi_v<float>;
    projection = fmt::format("perspective {:.0f}x{:.0f} deg", hfov * DEGREES, vfov * DEGREES);
  }
  else
  {
    const float left = p[0] != 0.0f ? (-1.0f - p[1]) / p[0] : 0.0f;
    const float right = p[0] != 0.0f ? (1.0f - p[1]) / p[0] : 0.0f;
    const float top = p[2] != 0.0f ? (1.0f - p[3]) / p[2] : 0.0f;
    const float bottom = p[2] != 0.0f ? (-1.0f - p[3]) / p[2] : 0.0f;
    projection = fmt::format("orthographic x {:g}..{:g} y {:g}..{:g}", left, right, top, bottom);
  }
  return fmt::format("{}, viewport {:g}x{:g}", projection, info.viewport_width,
                     info.viewport_height);
}
}  // namespace

u64 GetCurrentDrawKey()
{
  u64 hash = static_cast<u64>(xfmem.projection.type);
  for (const float value : xfmem.projection.rawProjection)
    hash = Mix(hash, std::bit_cast<u32>(value));
  hash = Mix(hash, std::bit_cast<u32>(xfmem.viewport.wd));
  hash = Mix(hash, std::bit_cast<u32>(xfmem.viewport.ht));
  hash = Mix(hash, std::bit_cast<u32>(xfmem.viewport.xOrig));
  hash = Mix(hash, std::bit_cast<u32>(xfmem.viewport.yOrig));
  return hash;
}

void OnDraw(u64 key)
{
  KeyUse* use = FindKey(key);
  if (!use && s_key_count < MAX_KEYS)
  {
    use = &s_keys[s_key_count];
    s_last_key = s_key_count++;
    *use = {};
    use->info.key = key;
    use->info.perspective = xfmem.projection.type == ProjectionType::Perspective;
    use->info.projection = xfmem.projection.rawProjection;
    use->info.viewport_width = 2.0f * std::fabs(xfmem.viewport.wd);
    use->info.viewport_height = 2.0f * std::fabs(xfmem.viewport.ht);
  }
  if (use)
    use->passes |= 1u << s_pass;
  s_passes[s_pass].drawn = true;
}

void OnSampleCopy(u64 key, bool perspective, u32 address)
{
  if (!perspective)
    return;
  Copy* const copy = FindCopy(address);
  if (!copy || !copy->candidate)
    return;
  copy->last_used_frame = s_frame;
  if (std::find(copy->keys.begin(), copy->keys.begin() + copy->key_count, key) !=
      copy->keys.begin() + copy->key_count)
  {
    return;
  }
  copy->mapped = true;
  copy->last_mapped_frame = s_frame;
}

void OnTextureCopy(u32 address, bool depth, int left, int top, int right, int bottom)
{
  // A copy right after another one (the same pass copied twice) belongs to the pass before.
  const size_t pass = !s_passes[s_pass].drawn && s_pass > 0 ? s_pass - 1 : s_pass;

  const bool pane = s_xfb_width > 0 && s_xfb_height > 0 &&
                    (static_cast<float>(right - left) < PANE_FRACTION * s_xfb_width ||
                     static_cast<float>(bottom - top) < PANE_FRACTION * s_xfb_height);

  Copy* copy = FindCopy(address);
  if (!copy)
  {
    if (s_copy_count < MAX_COPIES)
    {
      copy = &s_copies[s_copy_count++];
    }
    else
    {
      copy = &*std::min_element(s_copies.begin(), s_copies.end(), [](const Copy& a, const Copy& b) {
        return a.last_used_frame < b.last_used_frame;
      });
    }
    *copy = {};
    copy->address = address;
  }
  copy->last_used_frame = s_frame;

  // The keys of the pass that made it. Another pass copying to the address (other keys) starts
  // over: what mapped the old one says nothing of the new one.
  std::array<u64, MAX_COPY_KEYS> keys{};
  size_t key_count = 0;
  bool too_many_keys = false;
  for (size_t i = 0; i < s_key_count; ++i)
  {
    if (!(s_keys[i].passes & (1u << pass)))
      continue;
    if (key_count == MAX_COPY_KEYS)
    {
      too_many_keys = true;
      break;
    }
    keys[key_count++] = s_keys[i].info.key;
  }
  std::sort(keys.begin(), keys.begin() + key_count);
  if (key_count != copy->key_count ||
      !std::equal(keys.begin(), keys.begin() + key_count, copy->keys.begin()))
  {
    copy->mapped = false;
  }
  copy->keys = keys;
  copy->key_count = key_count;
  copy->candidate = (depth || pane) && !too_many_keys && pass < LAST_PASS && key_count > 0;
  if (!copy->candidate)
    copy->mapped = false;

  Pass& copied = s_passes[pass];
  if (copied.copy_count < MAX_PASS_COPIES)
    copied.copies[copied.copy_count++] = address;
  EndPass();
}

void OnXFBCopy(int left, int top, int right, int bottom)
{
  s_xfb_width = right - left;
  s_xfb_height = bottom - top;
  EndPass();
}

void OnFrameEnd()
{
  // The passes that end with a mapped copy. The last pass, and a pass not copied, are not.
  u32 mapped_passes = 0;
  for (size_t p = 0; p < LAST_PASS; ++p)
  {
    const Pass& pass = s_passes[p];
    for (size_t c = 0; c < pass.copy_count; ++c)
    {
      if (IsMappedAddress(pass.copies[c]))
      {
        mapped_passes |= 1u << p;
        break;
      }
    }
  }

  std::array<KeyInfo, MAX_KEYS> active;
  size_t active_count = 0;
  for (size_t i = 0; i < s_key_count; ++i)
  {
    const u32 passes = s_keys[i].passes;
    if (passes != 0 && (passes & ~mapped_passes) == 0)
      active[active_count++] = s_keys[i].info;
  }

  const bool changed =
      active_count != s_active_count ||
      !std::equal(active.begin(), active.begin() + active_count, s_active.begin(),
                  [](const KeyInfo& a, const KeyInfo& b) { return a.key == b.key; });
  s_active = active;
  s_active_count = active_count;
  if (changed)
    INFO_LOG_FMT(VIDEO, "VR_COPIED_PASS: {}", DescribeActive());

  // Forget copies the game stopped mapping (a reflection in another room, the next level).
  for (size_t i = 0; i < s_copy_count; ++i)
  {
    if (s_copies[i].mapped && s_frame - s_copies[i].last_mapped_frame > FORGET_FRAMES)
      s_copies[i].mapped = false;
  }

  s_key_count = 0;
  s_last_key = 0;
  s_passes = {};
  s_pass = 0;
  ++s_frame;
}

bool IsCopiedPassKey(u64 key)
{
  for (size_t i = 0; i < s_active_count; ++i)
  {
    if (s_active[i].key == key)
      return true;
  }
  return false;
}

std::string DescribeActive()
{
  if (s_active_count == 0)
    return "no pass drawn natively";
  std::string text =
      fmt::format("{} key(s) drawn natively (passes copied onto the scene):", s_active_count);
  for (size_t i = 0; i < s_active_count; ++i)
    text += fmt::format(" [{}]", DescribeKey(s_active[i]));
  return text;
}

void Reset()
{
  s_key_count = 0;
  s_last_key = 0;
  s_passes = {};
  s_pass = 0;
  s_copies = {};
  s_copy_count = 0;
  s_active_count = 0;
  s_frame = 0;
  s_xfb_width = 0;
  s_xfb_height = 0;
}
}  // namespace VR::CopiedPasses
