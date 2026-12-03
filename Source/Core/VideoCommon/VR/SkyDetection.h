// Copyright 2026 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <array>
#include <unordered_map>
#include <vector>

#include "Common/CommonTypes.h"

// Sky as Passthrough: the skies the at-camera test (IsSkyboxDraw, GeometryShaderManager.h) misses.
//
// A sky surrounds the camera, and its closest vertex is far. Games place it in two ways the
// at-camera test does not take:
// - In the level like its other pieces: its position matrix has the level's translation (Mario
//   Kart: Double Dash!!, Sonic Heroes, SpongeBob's Boating Bash), or the game transforms the
//   vertices itself and every matrix is the identity (Sonic Adventure 2). Its closest vertex is a
//   large fraction of the far plane the scene is drawn with (0.23 to 0.43 in Mario Kart: Double
//   Dash!!, 0.36 in Sonic Adventure DX), where a big room or a level piece around the camera is
//   much nearer (0.017 for Sonic Adventure 2's halls, 0.004 for Super Mario Galaxy's
//   observatory). Sonic Heroes draws its sky with a projection of its own, whose far plane is 33
//   times the scene's: the sky is compared with the scene's far plane, the one most of the
//   previous frame's 3D world used.
// - Centred on the camera across the ground, but above or below it (Wind Waker: 66 units below a
//   dome 16000 units away; Twilight Princess: 2600 units for 15600; Sonic Riders: 4 units across
//   for 930), which the at-camera test allows only with a game's SkyboxMaxOffset.
// The sky is not always the first draw of the scene (Wii Sports Resort draws the island first,
// Super Monkey Ball 2 the stage), and reading every draw's vertices costs too much: the verdicts
// are learned a few draws a frame (SkyVerdictCache).
namespace VR::SkyDetection
{
// The closest vertex of a sky drawn in the level, as a fraction of the scene's far plane.
constexpr float SKY_ENCLOSURE_MIN_FAR_FRACTION = 0.2f;
// And in near planes, as the at-camera test requires (VR_SKYBOX_MIN_NEAR_PLANES).
constexpr float SKY_ENCLOSURE_MIN_NEAR_PLANES = 20.0f;

using Point = std::array<float, 3>;

// The distance from the camera of the closest of these view-space points; negative when empty.
float ClosestDistance(const std::vector<Point>& points);

// Whether view-space bounds (the camera at the origin looking down -z) have points on both sides
// of the camera, across (x) and along the view (z).
bool SurroundsCamera(const Point& view_min, const Point& view_max);

// Whether a draw is as far from the camera as a sky in the level: its closest vertex (`closest`,
// game units) 20 near planes away or more, and at least a fifth of the far plane, its own
// projection's (near_z, far_z) or the one most of the scene is drawn with (scene_far_z, 0 when
// unknown), the nearer of the two.
bool IsSkyFar(float closest, float near_z, float far_z, float scene_far_z);

// A sky in the level: far (IsSkyFar) and around the camera. view_min, view_max: the draw's
// view-space bounds (game units).
bool IsSkyEnclosure(const Point& view_min, const Point& view_max, float closest, float near_z,
                    float far_z, float scene_far_z);

// How far a centred sky's origin may be from the camera across its up axis, as a fraction of its
// closest vertex's distance. A game whose camera moves around a dome fixed in the level changes it
// (SkyMaxRelativeOffset): Melee's camera follows the fighters 270 units off the centre of Peach's
// Castle's dome, whose closest vertex is 1484 units away.
constexpr float SKY_CENTRED_MAX_RELATIVE_OFFSET = 0.1f;

// A sky centred on the camera: `matrix` (3x4 row-major position matrix) puts the model's origin
// within max_relative_offset of the closest vertex's distance across the model's up axis (its Y
// column), and within that distance along it, as SkyboxMaxOffset allows (GetSkyboxOffset), and the
// vertices surround the camera. A rotation-free matrix is not a sky's (draws already in view
// space).
bool IsCentredSky(const float* matrix, const Point& view_min, const Point& view_max, float closest,
                  float near_z, float max_relative_offset = SKY_CENTRED_MAX_RELATIVE_OFFSET);

// Which axis of the sky model points up, for its horizon (VR/SkyHorizon). Most games model their
// world with Y up, Metroid Prime's engine with Z up: its sky's Y axis is horizontal, and the
// horizon was a vertical line. Cameras seldom roll: the world's up axis stays vertical on screen
// (its view-space x is near 0) whatever the camera's pitch, where a horizontal axis swings across
// the screen as the camera turns. Each axis's squared view-space x is averaged over the frames
// with a sky, and the axis that stays vertical is the up axis. Its sign is the side its average
// height is on. It starts on Y, and changes only when another axis stays vertical by a margin
// more, so a camera that looks down for long (Wii Sports Resort's skydiving, where the forward
// axis points up on screen) or rolls for a moment keeps the horizon.
class UpAxisEstimator
{
public:
  // matrix: the sky's 3x4 row-major position matrix, at most once a frame.
  void Observe(const float* matrix);
  // The chosen axis of `matrix` (its column, signed), in the game's view space.
  std::array<float, 3> Up(const float* matrix) const;
  // 0 = X, 1 = Y, 2 = Z.
  int Axis() const { return m_axis; }
  bool Flipped() const { return m_sign < 0.0f; }

  // How fast the averages follow (per observed frame: about 2 seconds), by how much another axis
  // must stay more vertical (a Z-up world is found in about 1.5 seconds of turning), and how far
  // from the horizontal the chosen axis's average height must be to set its sign.
  static constexpr float RATE = 1.0f / 120.0f;
  static constexpr float MARGIN = 0.25f;
  static constexpr float SIGN_MARGIN = 0.25f;

private:
  std::array<float, 3> m_across{};
  std::array<float, 3> m_height{};
  int m_axis = 1;
  float m_sign = 1.0f;
};

// Sky as Passthrough's verdicts for the scene's 3D draws, by a key of how they are drawn (their
// shaders, first texture and index count): a sky is drawn the same way from frame to frame. A
// draw without a verdict is tested when the frame's budget allows it (its vertices are read), and
// the verdicts are tested again after a while, the camera having moved. A sky stays one until two
// tests in a row say otherwise, so a dome near a threshold does not blink.
class SkyVerdictCache
{
public:
  enum class Verdict
  {
    Test,
    Sky,
    NotSky,
  };

  // Each frame starts with a new budget of tests.
  void BeginFrame();
  // The verdict of a draw with this key. Test: the caller tests the draw and calls Store.
  Verdict Lookup(u64 key);
  void Store(u64 key, bool sky);
  void Clear();
  size_t Size() const;

  // Tests per frame, and how many frames a verdict holds (about 3 seconds at 60 fps).
  static constexpr u32 TESTS_PER_FRAME = 4;
  static constexpr u32 VERDICT_FRAMES = 180;
  static constexpr size_t MAX_ENTRIES = 4096;

private:
  struct Entry
  {
    u32 tested_frame = 0;
    bool sky = false;
    bool missed = false;
  };
  std::unordered_map<u64, Entry> m_entries;
  u32 m_frame = 0;
  u32 m_budget = TESTS_PER_FRAME;
};

// The far plane most of a frame's 3D world is drawn with, from the frame before.
class SceneFarTracker
{
public:
  void AddWorldDraw(float far_z);
  // The frame's most used far plane becomes Get()'s, and counting starts again.
  void EndFrame();
  // 0 when no 3D world was drawn in the frame before.
  float Get() const { return m_scene_far; }

private:
  struct Count
  {
    float far_z = 0.0f;
    u32 draws = 0;
  };
  std::array<Count, 8> m_counts{};
  u32 m_used = 0;
  float m_scene_far = 0.0f;
};
}  // namespace VR::SkyDetection
