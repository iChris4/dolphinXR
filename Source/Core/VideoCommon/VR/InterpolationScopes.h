// Copyright 2026 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <array>
#include <optional>
#include <span>
#include <vector>

#include "Common/CommonTypes.h"

// Which game object drew each draw, for VR frame interpolation (the PC mods SA2B VR and SADX VR
// hook the games' displayers for it). A VR patch's code caves send a marker into the GPU's command
// stream around the calls of the game's displayers: an XF load into XF memory that nothing uses
// (between the normal and the post matrices), which the GPU ignores. The decoder sees the markers
// in the order of the draws, so each draw gets the scope of the marker before it exactly, and the
// XF load ends the batch being drawn (Dolphin flushes at every XF memory write).
//
// The marker, written to the write-gather pipe (0xCC008000):
//   u8 0x10, u32 ((words - 1) << 16) | 0x04C0, then the words (big-endian):
//   0 MARKER_MAGIC
//   1 kind (bits 24-27; 0 ends the innermost scope) | point present (bit 31) | part (bits 0-15)
//   2 id: the game object (its task)
//   3 owner: the player it belongs to (its task), or 0
//   4 point x, y, z (floats, world space)
// 2 words end a scope, 4 begin one, 7 begin one with a point. An end may carry a point too (7
// words, ids 0): the point of the scope it ends, read after its draws (an effect that copies the
// character's point into its work as it draws). Scopes nest (a shield drawn by the character's
// displayer): an end goes back to the scope around it.
namespace VR::InterpolationScopes
{
enum class Kind : u8
{
  // Not in an object's scope.
  None = 0,
  // A game object (an enemy, a ring, a Chao).
  Object = 1,
  // A player character.
  Player = 2,
  // An effect drawn around a point of a character (a shield, the invincibility stars).
  Anchor = 3,
};

constexpr u16 MARKER_ADDRESS = 0x04C0;
constexpr u32 MARKER_MAGIC = 0x56525343;  // "VRSC"
constexpr u32 MAX_DEPTH = 8;

struct Scope
{
  Kind kind = Kind::None;
  u16 part = 0;
  u32 id = 0;
  u32 owner = 0;
  bool operator==(const Scope&) const = default;
};

// A point a scope carried: the object's, in world space.
struct Point
{
  Scope scope;
  std::array<float, 3> position{};
};

struct Marker
{
  // Kind::None: the end of a scope.
  Scope scope;
  std::optional<std::array<float, 3>> point;
};

// A marker from the words of an XF load at MARKER_ADDRESS (host order), or nothing when they are
// not one (no magic, an unknown kind, too few words for what it says, a point that is not finite).
std::optional<Marker> DecodeMarker(std::span<const u32> words);

// The scopes the markers of a frame open and close.
class Tracker
{
public:
  void Apply(const Marker& marker);
  Scope Current() const;
  // The points the markers since the last call carried.
  std::vector<Point> TakePoints();
  // Markers that did not fit the nesting (an end with no scope open, a scope deeper than
  // MAX_DEPTH, scopes still open at the end of a frame) since the last call.
  u32 TakeUnbalanced();
  // The end of a frame: closes the scopes still open.
  void EndFrame();
  void Reset();

private:
  std::array<Scope, MAX_DEPTH> m_stack{};
  u32 m_depth = 0;
  std::vector<Point> m_points;
  u32 m_unbalanced = 0;
};

// Video thread, all of them.
// An XF load at MARKER_ADDRESS (data big-endian), after the load was applied (it flushed the batch
// drawn before it).
void OnMarkerLoad(u8 words, const u8* data);
// The scope the draws being recorded are in.
Scope Current();
std::vector<Point> TakePoints();
u32 TakeUnbalanced();
// The frame was sealed (its XFB copy), or dropped.
void EndFrame();
void Reset();
}  // namespace VR::InterpolationScopes
