// Copyright 2026 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

// The shipped first-person patch of Twilight Princess (Data/Sys/VRPatches/GZ2E01/first-person.lua)
// against fake memory laid out like the game's: Link's actor and J3DModel, his joints' matrices
// and the camera's view matrix. The anchor it publishes is level and turned with Link, whatever the
// camera.

#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
#include <initializer_list>
#include <limits>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <utility>

#include "Common/CommonPaths.h"
#include "Common/FileUtil.h"
#include "Core/VRPatch/MemoryAccess.h"
#include "Core/VRPatch/PatchScript.h"
#include "VideoCommon/VR/CameraAnchorMath.h"

using namespace VRPatch;
using VR::CameraAnchorMath::Mat33;
using VR::CameraAnchorMath::Mtx34;

namespace
{
class Memory final : public MemoryAccess
{
public:
  bool IsRAM(u32 address, u32 size) const override
  {
    return size != 0 && address >= 0x80000000 && static_cast<u64>(address) + size <= 0x81800000;
  }
  std::optional<u8> Read8(u32 a) const override { return Read<u8>(a); }
  std::optional<u16> Read16(u32 a) const override { return Read<u16>(a); }
  std::optional<u32> Read32(u32 a) const override { return Read<u32>(a); }
  std::optional<u64> Read64(u32 a) const override { return Read<u64>(a); }
  bool Write8(u32 a, u8 v) override { return Write<u8>(a, v); }
  bool Write16(u32 a, u16 v) override { return Write<u16>(a, v); }
  bool Write32(u32 a, u32 v) override { return Write<u32>(a, v); }
  bool Write64(u32 a, u64 v) override { return Write<u64>(a, v); }
  void InvalidateCode(u32, u32) override {}

  void SetMtx(u32 a, const Mtx34& m)
  {
    for (u32 i = 0; i < 12; ++i)
      Write32(a + i * 4, std::bit_cast<u32>(m[i]));
  }

private:
  template <typename T>
  std::optional<T> Read(u32 address) const
  {
    if (!IsRAM(address, sizeof(T)))
      return std::nullopt;
    u64 value = 0;
    for (u32 i = 0; i < sizeof(T); ++i)
    {
      const auto it = bytes.find(address + i);
      value = value << 8 | (it == bytes.end() ? 0 : it->second);
    }
    return static_cast<T>(value);
  }
  template <typename T>
  bool Write(u32 address, T value)
  {
    if (!IsRAM(address, sizeof(T)))
      return false;
    for (u32 i = 0; i < sizeof(T); ++i)
      bytes[address + i] = static_cast<u8>(static_cast<u64>(value) >> (8 * (sizeof(T) - 1 - i)));
    return true;
  }
  std::map<u32, u8> bytes;
};

constexpr float DEG = 0.01745329252f;
constexpr u32 PLAYER = 0x8040BF6C;
constexpr u32 OTHER_PLAYER = 0x8040B098;
constexpr u32 ACTOR = 0x80A220A0;
constexpr u32 MODEL = 0x81000000;
constexpr u32 MODEL_DATA = 0x81100000;
constexpr u32 MTX_BUFFER = 0x81200000;
constexpr u32 JOINTS = 0x81300000;
constexpr u32 CAMERA = 0x803DCDCC;

Mat33 RotX(float deg)
{
  const float c = std::cos(deg * DEG), s = std::sin(deg * DEG);
  return {1, 0, 0, 0, c, -s, 0, s, c};
}

Mat33 RotY(float deg)
{
  const float c = std::cos(deg * DEG), s = std::sin(deg * DEG);
  return {c, 0, s, 0, 1, 0, -s, 0, c};
}

Mat33 Transpose(const Mat33& m)
{
  return {m[0], m[3], m[6], m[1], m[4], m[7], m[2], m[5], m[8]};
}

Mtx34 Make(const Mat33& r, const std::array<float, 3>& t)
{
  return {r[0], r[1], r[2], t[0], r[3], r[4], r[5], t[1], r[6], r[7], r[8], t[2]};
}

template <size_t N>
void ExpectNear(const std::array<float, N>& actual, const std::array<float, N>& expected)
{
  for (size_t i = 0; i < N; ++i)
  {
    SCOPED_TRACE(i);
    EXPECT_NEAR(actual[i], expected[i], 1e-3f);
  }
}

// The camera looks down 20 degrees from behind Link; Link faces 40 degrees from +Z, his head
// (whose +X faces forward) facing the same way.
const Mtx34 VIEW = Make(VR::CameraAnchorMath::Multiply33(RotX(20), RotY(-30)), {10, -300, -900});
const std::array<float, 3> HEAD_POSITION = {100, 942, -200};

struct TwilightPrincess
{
  TwilightPrincess()
  {
    memory.Write32(PLAYER, ACTOR);
    memory.Write32(OTHER_PLAYER, ACTOR);
    memory.Write32(ACTOR + 0x524, MODEL);
    memory.Write32(MODEL, 0x803CED20);
    memory.Write32(MODEL + 4, MODEL_DATA);
    memory.Write16(MODEL_DATA + 0x2C, 35);
    memory.SetMtx(MODEL + 0x24, Make(RotY(40), {100, 800, -200}));
    memory.Write32(MODEL + 0x84, MTX_BUFFER);
    memory.Write32(MTX_BUFFER + 0xC, JOINTS);
    memory.SetMtx(JOINTS + 4 * 0x30, Make(RotY(40 - 90), HEAD_POSITION));
    memory.SetMtx(CAMERA, VIEW);
    env.memory = &memory;
    env.input = &input;
    env.game_id = "GZ2E01";
    env.field = 100;
    env.units_per_meter = 50;
  }

  ::testing::AssertionResult Load()
  {
    std::string source;
    File::ReadFileToString(File::GetSysDirectory() + VRPATCHES_DIR "/GZ2E01/first-person.lua",
                           source);
    if (!script.Load(source, env) || !script.Call(Hook::OnLoad, env))
      return ::testing::AssertionFailure() << script.Error();
    return ::testing::AssertionSuccess();
  }

  std::optional<VR::CameraAnchorMath::Anchor> Frame()
  {
    EXPECT_TRUE(script.Call(Hook::OnFrame, env)) << script.Error();
    return script.TakeCameraAnchor();
  }

  void SetSetting(const std::string& name, double value)
  {
    ASSERT_TRUE(script.SetSettingValue(*script.GetManifest().FindSetting(name), value));
    ASSERT_TRUE(script.CallSettingChanged(name, value, env)) << script.Error();
  }

  // The rig in the world: the anchor's rotation with the camera's turned back out.
  Mat33 WorldRig(const VR::CameraAnchorMath::Anchor& anchor) const
  {
    return VR::CameraAnchorMath::Multiply33(Transpose(VR::CameraAnchorMath::Basis(VIEW)),
                                            anchor.rotation);
  }

  Memory memory;
  VRInputFrame input;
  ScriptEnvironment env;
  PatchScript script{"first-person"};
};
}  // namespace

TEST(FirstPersonPatch, ManifestIsValid)
{
  TwilightPrincess game;
  ASSERT_TRUE(game.Load());
  const Manifest& manifest = game.script.GetManifest();
  EXPECT_EQ(manifest.games, std::vector<std::string>{"GZ2E01"});
  EXPECT_EQ(manifest.revision, 0);
  ASSERT_EQ(manifest.conflicts.size(), 1u);
  EXPECT_EQ(manifest.conflicts[0].name, "Links Head");
  EXPECT_EQ(manifest.hide_textures.size(), 4u);
  EXPECT_EQ(manifest.hide_textures[0], 0xd7f168afaf5c673aULL);
  EXPECT_TRUE(manifest.FindSetting("heading"));
}

// In the head, level, facing where Link's body faces: the camera's pitch and yaw are gone. (With
// "Link's facing": the VR controls' Fixed view does not turn with him.)
TEST(FirstPersonPatch, LevelInTheHeadWithTheBodysHeading)
{
  TwilightPrincess game;
  ASSERT_TRUE(game.Load());
  game.SetSetting("stick", 0);
  const auto anchor = game.Frame();
  ASSERT_TRUE(anchor);
  ExpectNear(anchor->position, VR::CameraAnchorMath::TransformPoint(VIEW, HEAD_POSITION));
  // The body faces RotY(40) * +Z: the rig is turned 40 + 180 degrees.
  ExpectNear(game.WorldRig(*anchor), RotY(220));
  EXPECT_EQ(anchor->units_per_meter, 0.0f);

  // The head's heading: its +X, which faces where the body faces.
  game.SetSetting("heading", 1);
  const auto from_head = game.Frame();
  ASSERT_TRUE(from_head);
  ExpectNear(game.WorldRig(*from_head), RotY(220));
  // Link looks 30 degrees to his left: the head's heading follows, the body's does not.
  game.memory.SetMtx(JOINTS + 4 * 0x30, Make(RotY(40 - 90 + 30), HEAD_POSITION));
  const auto looking = game.Frame();
  ASSERT_TRUE(looking);
  ExpectNear(game.WorldRig(*looking), RotY(250));
  game.SetSetting("heading", 0);
  const auto body = game.Frame();
  ASSERT_TRUE(body);
  ExpectNear(game.WorldRig(*body), RotY(220));
}

// The old behaviour on request: the game camera's orientation.
TEST(FirstPersonPatch, CameraRotation)
{
  TwilightPrincess game;
  ASSERT_TRUE(game.Load());
  game.SetSetting("stick", 0);
  game.SetSetting("rotation", 3);
  game.SetSetting("upm", 90);
  const auto anchor = game.Frame();
  ASSERT_TRUE(anchor);
  ExpectNear(anchor->rotation, RotY(0));
  EXPECT_EQ(anchor->units_per_meter, 90.0f);
}

// No anchor without Link's 35-joint model (the wolf, loading) or without his actor.
TEST(FirstPersonPatch, OnlyLinksModel)
{
  TwilightPrincess game;
  ASSERT_TRUE(game.Load());
  game.memory.Write16(MODEL_DATA + 0x2C, 41);
  EXPECT_FALSE(game.Frame());
  game.memory.Write16(MODEL_DATA + 0x2C, 35);
  game.memory.Write32(MODEL, 0x803A0000);
  EXPECT_FALSE(game.Frame());
  game.memory.Write32(MODEL, 0x803CED20);
  // The other pointer to Link's actor.
  game.memory.Write32(PLAYER, 0);
  EXPECT_TRUE(game.Frame());
  game.memory.Write32(OTHER_PLAYER, 0);
  EXPECT_FALSE(game.Frame());
  game.memory.Write32(PLAYER, ACTOR);
  EXPECT_TRUE(game.Frame());
}

// Up on the stick walks straight ahead in the view while Link moves freely, not during an event (a
// dialog) or in a menu.
TEST(FirstPersonPatch, StickWalksStraightAheadInFreePlay)
{
  TwilightPrincess game;
  ASSERT_TRUE(game.Load());
  auto anchor = game.Frame();
  ASSERT_TRUE(anchor);
  // The game camera's heading is 30 degrees, Link's 220.
  const std::optional<float> turn = VR::CameraAnchorMath::StickTurn(*anchor, nullptr);
  ASSERT_TRUE(turn);
  EXPECT_NEAR(*turn / DEG, -170.0f, 0.05f);
  for (const u32 busy : {0x8040B16Cu, 0x8040B16Du, 0x8040C075u})
  {
    SCOPED_TRACE(busy);
    game.memory.Write8(busy, 1);
    anchor = game.Frame();
    ASSERT_TRUE(anchor);
    EXPECT_FALSE(VR::CameraAnchorMath::StickTurn(*anchor, nullptr));
    game.memory.Write8(busy, 0);
  }
  anchor = game.Frame();
  ASSERT_TRUE(anchor);
  EXPECT_TRUE(VR::CameraAnchorMath::StickTurn(*anchor, nullptr));
}

// VR controls, the default: the view stays where it engaged while Link turns (Fixed), the stick's
// reference is where the headset looks, and its left and right turn the view at the turn speed.
TEST(FirstPersonPatch, VRControls)
{
  TwilightPrincess game;
  ASSERT_TRUE(game.Load());
  auto anchor = game.Frame();
  ASSERT_TRUE(anchor);
  const Mat33 engaged = game.WorldRig(*anchor);
  EXPECT_EQ(anchor->stick_turn_speed, 180.0f);
  EXPECT_TRUE(anchor->stick_head);
  EXPECT_FALSE(anchor->stick_hold);
  game.memory.SetMtx(MODEL + 0x24, Make(RotY(130), {100, 800, -200}));
  anchor = game.Frame();
  ASSERT_TRUE(anchor);
  ExpectNear(game.WorldRig(*anchor), engaged);
}

// ---- The Wind Waker (Data/Sys/VRPatches/GZLE01/first-person.lua) ----

namespace
{
constexpr u32 WW_PLAYER = 0x803CA74C;
constexpr u32 WW_ACTOR = 0x80AB86BC;
constexpr u32 WW_MODEL = 0x815FEF90;
constexpr u32 WW_MODEL_DATA = 0x8153AAEC;
constexpr u32 WW_NODES = 0x815FF13C;
constexpr u32 WW_CAMERA = 0x803EDA58;

struct WindWaker
{
  WindWaker()
  {
    memory.Write32(WW_PLAYER, WW_ACTOR);
    memory.Write32(WW_ACTOR + 0x32C, WW_MODEL);
    memory.Write32(WW_MODEL, 0x8039EA50);
    memory.Write32(WW_MODEL + 4, WW_MODEL_DATA);
    memory.Write32(WW_MODEL + 0x14, WW_ACTOR);
    memory.Write16(WW_MODEL_DATA + 0x28, 42);
    // Link faces 40 degrees from +Z; his head joint's +Y faces forward, its +X up.
    memory.SetMtx(WW_MODEL + 0x24, Make(RotY(40), {100, 145, -200}));
    memory.Write32(WW_MODEL + 0x8C, WW_NODES);
    const Mat33 head = VR::CameraAnchorMath::Multiply33(RotY(40), {0, 1, 0, 0, 0, 1, 1, 0, 0});
    memory.SetMtx(WW_NODES + 15 * 0x30, Make(head, HEAD_POSITION));
    memory.SetMtx(WW_CAMERA, VIEW);
    env.memory = &memory;
    env.input = &input;
    env.game_id = "GZLE01";
    env.field = 100;
    env.units_per_meter = 100;
  }

  ::testing::AssertionResult Load()
  {
    std::string source;
    File::ReadFileToString(File::GetSysDirectory() + VRPATCHES_DIR "/GZLE01/first-person.lua",
                           source);
    if (!script.Load(source, env) || !script.Call(Hook::OnLoad, env))
      return ::testing::AssertionFailure() << script.Error();
    return ::testing::AssertionSuccess();
  }

  std::optional<VR::CameraAnchorMath::Anchor> Frame()
  {
    EXPECT_TRUE(script.Call(Hook::OnFrame, env)) << script.Error();
    return script.TakeCameraAnchor();
  }

  void SetSetting(const std::string& name, double value)
  {
    ASSERT_TRUE(script.SetSettingValue(*script.GetManifest().FindSetting(name), value));
    ASSERT_TRUE(script.CallSettingChanged(name, value, env)) << script.Error();
  }

  Memory memory;
  VRInputFrame input;
  ScriptEnvironment env;
  PatchScript script{"first-person"};
};
}  // namespace

// In Link's head, level and turned with his body, his head's draws hidden around the head joint.
TEST(WindWakerFirstPersonPatch, LevelInTheHeadWithTheHeadHidden)
{
  WindWaker game;
  ASSERT_TRUE(game.Load());
  EXPECT_EQ(game.script.GetManifest().games, std::vector<std::string>{"GZLE01"});
  const auto anchor = game.Frame();
  ASSERT_TRUE(anchor);
  ExpectNear(anchor->position, VR::CameraAnchorMath::TransformPoint(VIEW, HEAD_POSITION));
  ExpectNear(VR::CameraAnchorMath::Multiply33(Transpose(VR::CameraAnchorMath::Basis(VIEW)),
                                              anchor->rotation),
             RotY(220));
  ExpectNear(anchor->hide_center, VR::CameraAnchorMath::TransformPoint(VIEW, HEAD_POSITION));
  EXPECT_EQ(anchor->hide_radius, 40.0f);
  EXPECT_EQ(anchor->hide_below, 5.0f);
}

// Up on the stick walks straight ahead in the view while Link moves freely; the menus and dialogs
// read it as the game does.
TEST(WindWakerFirstPersonPatch, StickWalksStraightAheadInFreePlay)
{
  constexpr u32 GAME_MODE = 0x803CA80A;
  WindWaker game;
  ASSERT_TRUE(game.Load());
  auto anchor = game.Frame();
  ASSERT_TRUE(anchor);
  // The game camera's heading is 30 degrees, Link's 220.
  const std::optional<float> turn = VR::CameraAnchorMath::StickTurn(*anchor, nullptr);
  ASSERT_TRUE(turn);
  EXPECT_NEAR(*turn / DEG, -170.0f, 0.05f);
  for (const u8 mode : {1, 7})
  {
    game.memory.Write8(GAME_MODE, mode);
    anchor = game.Frame();
    ASSERT_TRUE(anchor);
    EXPECT_FALSE(VR::CameraAnchorMath::StickTurn(*anchor, nullptr));
  }
  game.memory.Write8(GAME_MODE, 0);
  anchor = game.Frame();
  ASSERT_TRUE(anchor);
  EXPECT_TRUE(VR::CameraAnchorMath::StickTurn(*anchor, nullptr));
}

// VR controls, the default: a Fixed view that Link's turns do not move, where the headset looks
// for the stick, whose left and right turn the view at the turn speed.
TEST(WindWakerFirstPersonPatch, VRControls)
{
  WindWaker game;
  ASSERT_TRUE(game.Load());
  auto anchor = game.Frame();
  ASSERT_TRUE(anchor);
  EXPECT_EQ(anchor->stick_turn_speed, 180.0f);
  EXPECT_TRUE(anchor->stick_head);
  EXPECT_FALSE(anchor->stick_hold);
  game.SetSetting("turn_speed", 150);
  anchor = game.Frame();
  ASSERT_TRUE(anchor);
  EXPECT_EQ(anchor->stick_turn_speed, 150.0f);
  game.SetSetting("stick", 0);
  anchor = game.Frame();
  ASSERT_TRUE(anchor);
  EXPECT_EQ(anchor->stick_turn_speed, 0.0f);
  EXPECT_TRUE(anchor->stick_hold);
}

// No anchor unless the model is Link's: his actor's, pointing back at it, with 42 joints.
TEST(WindWakerFirstPersonPatch, OnlyLinksModel)
{
  WindWaker game;
  ASSERT_TRUE(game.Load());
  game.memory.Write32(WW_MODEL + 0x14, 0x80AB0000);
  EXPECT_FALSE(game.Frame());
  game.memory.Write32(WW_MODEL + 0x14, WW_ACTOR);
  game.memory.Write16(WW_MODEL_DATA + 0x28, 35);
  EXPECT_FALSE(game.Frame());
  game.memory.Write16(WW_MODEL_DATA + 0x28, 42);
  EXPECT_TRUE(game.Frame());
}

// ---- Wii Sports (Data/Sys/VRPatches/RSPE01/first-person.lua) ----

namespace
{
// [[804DFB90]] is the sport's scene; its g3d root (vtable 80361260) a little way in.
constexpr u32 WS_SCENE_HOLDER = 0x80600000;
constexpr u32 WS_SCENE = 0x80610000;
constexpr u32 WS_ROOT = WS_SCENE + 0xD4;
constexpr u32 WS_GROUP = 0x80620000;
constexpr u32 WS_ARRAY = 0x80630000;
constexpr u32 WS_BODY_MDL = 0x80640000;
constexpr u32 WS_NET_MDL = 0x80650000;
constexpr u32 WS_CROWD_MDL = 0x80660000;

struct WiiSports
{
  WiiSports()
  {
    memory.Write32(0x804DFB90, WS_SCENE_HOLDER);
    memory.Write32(WS_SCENE_HOLDER, WS_SCENE);
    memory.Write32(WS_ROOT, 0x80361260);
    memory.SetMtx(WS_ROOT + 0x6C, VIEW);
    memory.Write32(WS_ROOT + 0xB8, WS_GROUP);
    memory.Write32(WS_GROUP, 0x80361238);
    memory.Write32(WS_GROUP + 4, WS_ARRAY);
    WriteMdl0(WS_BODY_MDL, "ava_bodyA1");
    WriteMdl0(WS_NET_MDL, "tns_net_a");
    WriteMdl0(WS_CROWD_MDL, "ava_bodyA0");
    env.memory = &memory;
    env.input = &input;
    env.game_id = "RSPE01";
    env.field = 100;
    env.units_per_meter = 10;
  }

  void WriteMdl0(u32 mdl, std::string_view name)
  {
    memory.Write32(mdl, 0x4D444C30);
    memory.Write32(mdl + 0x3C, 0x100);
    for (size_t i = 0; i < name.size(); ++i)
      memory.Write8(mdl + 0x100 + static_cast<u32>(i), static_cast<u8>(name[i]));
  }

  // A model in the scene's group: its head joint (+Y where it looks, +X up) at `distance` from the
  // game camera, straight ahead of it, facing `facing_deg`; `mirror` flips it (a reflection).
  void AddModel(u32 model, u32 mdl, float distance, float facing_deg, float scale = 1,
                bool mirror = false)
  {
    memory.Write32(WS_ARRAY + count * 4, model);
    memory.Write32(WS_GROUP + 0x10, ++count);
    memory.Write32(model, 0x80361310);
    memory.Write32(model + 0xB8, mdl);
    memory.Write32(model + 0xBC, model + 0x160);
    const Mtx34 camera = *VR::CameraAnchorMath::Invert(VIEW);
    const std::array<float, 3> ahead = {-camera[2] * distance, -camera[6] * distance,
                                        -camera[10] * distance};
    const std::array<float, 3> head = {camera[3] + ahead[0], camera[7] + ahead[1],
                                       camera[11] + ahead[2]};
    memory.SetMtx(model + 0x0C, Make(RotY(facing_deg), {head[0], head[1] - 8.7f, head[2]}));
    Mat33 r = VR::CameraAnchorMath::Multiply33(RotY(facing_deg), {0, 1, 0, 0, 0, 1, 1, 0, 0});
    for (float& v : r)
      v *= scale;
    if (mirror)
    {
      for (int c = 0; c < 3; ++c)
        r[3 + c] = -r[3 + c];
    }
    memory.SetMtx(model + 0x190, Make(r, head));
    heads[model] = head;
  }

  ::testing::AssertionResult Load()
  {
    std::string source;
    File::ReadFileToString(File::GetSysDirectory() + VRPATCHES_DIR "/RSPE01/first-person.lua",
                           source);
    if (!script.Load(source, env) || !script.Call(Hook::OnLoad, env))
      return ::testing::AssertionFailure() << script.Error();
    return ::testing::AssertionSuccess();
  }

  std::optional<VR::CameraAnchorMath::Anchor> Frame()
  {
    ++env.field;
    EXPECT_TRUE(script.Call(Hook::OnFrame, env)) << script.Error();
    return script.TakeCameraAnchor();
  }

  Memory memory;
  VRInputFrame input;
  ScriptEnvironment env;
  PatchScript script{"first-person"};
  u32 count = 0;
  std::map<u32, std::array<float, 3>> heads;
};
}  // namespace

// In the head of the Mii nearest the game camera (yours: every sport keeps the camera behind you),
// level and turned with its body; the reflection, the other models and the farther Miis are not
// used.
TEST(WiiSportsFirstPersonPatch, InTheHeadOfTheNearestMii)
{
  WiiSports game;
  game.AddModel(0x80700000, WS_BODY_MDL, 120, 0);
  game.AddModel(0x80710000, WS_NET_MDL, 10, 0);
  game.AddModel(0x80720000, WS_BODY_MDL, 15, 0, 1, true);
  game.AddModel(0x80730000, WS_BODY_MDL, 30, 40);
  ASSERT_TRUE(game.Load());
  EXPECT_EQ(game.script.GetManifest().games, std::vector<std::string>{"RSPE01"});
  const auto anchor = game.Frame();
  ASSERT_TRUE(anchor);
  ExpectNear(anchor->position, VR::CameraAnchorMath::TransformPoint(VIEW, game.heads[0x80730000]));
  ExpectNear(VR::CameraAnchorMath::Multiply33(Transpose(VR::CameraAnchorMath::Basis(VIEW)),
                                              anchor->rotation),
             RotY(220));
  // Eyes 1.6 m above the feet of a full-size Mii, and its head hidden.
  EXPECT_NEAR(anchor->units_per_meter, 8.7f / 1.6f, 1e-4f);
  EXPECT_EQ(anchor->hide_radius, 5.0f);
  EXPECT_EQ(anchor->hide_below, 1.0f);
}

// Tennis's serve camera is nearer a spectator on the side line (ava_bodyA0) than your Mii: the
// players' bodies (A1, B1, Boxing's C0) come first, the others only when no player is in front.
TEST(WiiSportsFirstPersonPatch, PlayersBeforeSpectators)
{
  WiiSports game;
  game.AddModel(0x80700000, WS_CROWD_MDL, 20, 0);
  game.AddModel(0x80710000, WS_BODY_MDL, 30, 40);
  ASSERT_TRUE(game.Load());
  auto anchor = game.Frame();
  ASSERT_TRUE(anchor);
  ExpectNear(anchor->position, VR::CameraAnchorMath::TransformPoint(VIEW, game.heads[0x80710000]));

  // Your Mii behind the camera (moved, listed twice): the spectator.
  game.AddModel(0x80710000, WS_BODY_MDL, -30, 40);
  anchor = game.Frame();
  ASSERT_TRUE(anchor);
  ExpectNear(anchor->position, VR::CameraAnchorMath::TransformPoint(VIEW, game.heads[0x80700000]));
}

// Bowling draws its Miis at 0.7: the world's scale and the hidden region follow.
TEST(WiiSportsFirstPersonPatch, ScaledMii)
{
  WiiSports game;
  game.AddModel(0x80700000, WS_BODY_MDL, 30, 0, 0.7f);
  ASSERT_TRUE(game.Load());
  game.Frame();
  const auto anchor = game.Frame();
  ASSERT_TRUE(anchor);
  EXPECT_NEAR(anchor->units_per_meter, 8.7f * 0.7f / 1.6f, 1e-4f);
  EXPECT_NEAR(anchor->hide_radius, 3.5f, 1e-5f);
  EXPECT_NEAR(anchor->hide_below, 0.7f, 1e-5f);
}

// No scene, or a scene without Miis: no anchor.
TEST(WiiSportsFirstPersonPatch, NoMii)
{
  WiiSports game;
  ASSERT_TRUE(game.Load());
  EXPECT_FALSE(game.Frame());
  game.AddModel(0x80710000, WS_NET_MDL, 10, 0);
  game.env.field += 400;
  EXPECT_FALSE(game.Frame());
  game.memory.Write32(0x804DFB90, 0);
  EXPECT_FALSE(game.Frame());
}

// ---- Shadow the Hedgehog: Reloaded (Data/Sys/VRPatches/GUP/first-person.lua) ----

namespace
{
constexpr u32 SH_HOLDER = 0x807D71A0;
constexpr u32 SH_HOLDER_TARGET = 0x807D2DD8;
constexpr u32 SH_OTHER_HOLDER = 0x805EF324;
constexpr u32 SH_OTHER_TARGET = 0x81013098;
constexpr u32 SH_PLAYER = 0x80F44128;
constexpr u32 SH_MOTION = 0x80F40AB0;
constexpr u32 SH_SKELETON = 0x812DE240;
constexpr u32 SH_BONES = SH_SKELETON + 0x160;
constexpr u32 SH_CAMERAS = 0x8056EE14;
constexpr u32 SH_CAMERA_LIST = 0x807D1768;
constexpr u32 SH_IDLE_CAMERA = 0x807D7858;
constexpr u32 SH_CAMERA = 0x807D76A8;
constexpr u32 SH_CONTROLS_HELD = 0x8057D768;
constexpr u32 SH_PAUSE_MENU = 0x8057D724;
constexpr u32 SH_HOOK = 0x80015774;
constexpr u32 SH_HOOK_ORIGINAL = 0x48000C1D;  // bl glxCopyMatrix
// The other hooked calls: {address, original word, cave entry}.
constexpr std::array<std::array<u32, 3>, 6> SH_OTHER_HOOKS = {{{0x802A5590, 0x4BD70E01, 0},
                                                               {0x802A5804, 0x4BD70B8D, 0},
                                                               {0x800B60CC, 0x4BFA3125, 1},
                                                               {0x800B0EEC, 0x4835B25D, 2},
                                                               {0x8023AA48, 0x4BE6FD19, 3},
                                                               {0x80270848, 0x4819B901, 4}}};
constexpr u32 SH_SCRATCH = 0x800029F0;
constexpr u32 SH_SCRATCH_SIZE = 0x610;
constexpr u32 SH_ROOT_POINTER = SH_SCRATCH + 0x18;
constexpr u32 SH_MOVE_COUNT = SH_SCRATCH + 0x1C;
constexpr u32 SH_TABLE = SH_SCRATCH + 0x78;
// The frame pairs: the sequence number, the index of the last entry, the camera's view matrix
// address, then 3 entries of 0x70 bytes.
constexpr u32 SH_FRAMES = SH_TABLE + 2 * 0x34;
constexpr u32 SH_FRAME_INDEX = SH_FRAMES + 4;
constexpr u32 SH_VIEW_POINTER = SH_FRAMES + 8;
constexpr u32 SH_FRAME_RING = SH_FRAMES + 0x10;
constexpr u32 SH_FRAME_PAIR_SIZE = 0x70;
constexpr u32 SH_CAVE = SH_FRAME_RING + 3 * SH_FRAME_PAIR_SIZE;
constexpr u32 SH_STATUS = SH_PLAYER + 0xAC;
// The right glove: a 7-bone skeleton, one of its bones in the motion controller's records.
constexpr u32 SH_RIGHT_GLOVE = 0x812F24E0;
constexpr u32 SH_RIGHT_GLOVE_BONES = SH_RIGHT_GLOVE + 0x160;
constexpr u32 SH_LEFT_HAND = SH_BONES + 25 * 0x70;

// Shadow's feet, facing 40 degrees from -Z (he faces his bones' -Z), and his head joint at his
// neck, 5.8 units above.
const std::array<float, 3> SH_ROOT = {21.6f, -4730.0f, -2651.9f};
const std::array<float, 3> SH_HEAD = {21.8f, -4724.2f, -2652.1f};

struct Shadow
{
  Shadow()
  {
    memory.Write32(0x80270840, 0x387F003C);
    memory.Write32(0x8027084C, 0x386100D0);
    memory.Write32(0x80015768, 0x80860004);
    memory.Write32(SH_HOOK, SH_HOOK_ORIGINAL);
    memory.Write32(0x80015778, 0x4800001C);
    memory.Write32(0x802A558C, 0x38650010);
    memory.Write32(0x802A5800, 0x38650010);
    memory.Write32(0x800B60C8, 0x80840000);
    memory.Write32(0x800B60D0, 0x80810008);
    memory.Write32(0x800B0EE8, 0x809E0000);
    memory.Write32(0x800B0EF4, 0x386100C0);
    memory.Write32(0x8023AA30, 0x38800005);
    memory.Write32(0x8023AA44, 0x80630230);
    memory.Write32(0x8023AA4C, 0x7C7F1B78);
    for (const auto& hook : SH_OTHER_HOOKS)
      memory.Write32(hook[0], hook[1]);
    memory.Write32(SH_STATUS, 0x40000000);  // on the ground
    // The motion controller's records: his head joint, a hand and the right glove's bone 3.
    memory.Write32(SH_MOTION + 0xD0 + 2 * 0x38, SH_BONES + 12 * 0x70);
    memory.Write32(SH_MOTION + 0xD0 + 3 * 0x38, SH_BONES + 29 * 0x70);
    memory.Write32(SH_MOTION + 0xD0 + 4 * 0x38, SH_RIGHT_GLOVE_BONES + 3 * 0x70);
    memory.Write32(SH_RIGHT_GLOVE, 7);
    memory.Write32(SH_RIGHT_GLOVE + 4, SH_RIGHT_GLOVE_BONES);
    memory.Write32(SH_HOLDER, SH_HOLDER_TARGET);
    memory.Write32(SH_HOLDER_TARGET, SH_PLAYER);
    memory.Write32(SH_OTHER_HOLDER, SH_OTHER_TARGET);
    memory.Write32(SH_OTHER_TARGET + 0x60, SH_PLAYER);
    memory.Write32(SH_PLAYER + 0x3C, 0x53686164);  // "Shadow"
    memory.Write32(SH_PLAYER + 0x40, 0x6F770000);
    memory.Write32(SH_PLAYER + 0x230, SH_MOTION);
    memory.Write32(SH_MOTION + 0x3E8, SH_SKELETON);
    memory.Write32(SH_SKELETON, 30);
    memory.Write32(SH_SKELETON + 4, SH_BONES);
    memory.SetMtx(SH_BONES, Make(RotY(40), SH_ROOT));
    // The head nods 20 degrees: the view stays level.
    memory.SetMtx(SH_BONES + 12 * 0x70,
                  Make(VR::CameraAnchorMath::Multiply33(RotY(40), RotX(-20)), SH_HEAD));
    // Two cameras, the first idle.
    memory.Write32(SH_CAMERAS + 8, 2);
    memory.Write32(SH_CAMERAS + 0xC, SH_CAMERA_LIST);
    memory.Write32(SH_CAMERA_LIST, SH_IDLE_CAMERA);
    memory.Write32(SH_CAMERA_LIST + 8, SH_CAMERA);
    memory.Write8(SH_CAMERA, 1);
    memory.SetMtx(SH_IDLE_CAMERA + 0x3C, Make(RotY(90), {0, 0, 0}));
    memory.SetMtx(SH_CAMERA + 0x3C, VIEW);
    env.memory = &memory;
    env.input = &input;
    env.game_id = "GUPR8P";
    env.field = 100;
    env.units_per_meter = 30;
    env.scratch_base = SH_SCRATCH;
    env.scratch_size = SH_SCRATCH_SIZE;
    env.camera_anchor_active = true;
  }

  // A range of bones the cave hides (0 his, 1 his right glove): the first one's and the end's
  // addresses, 0 when it is off.
  std::pair<u32, u32> Hidden(u32 range) const
  {
    return {memory.Read32(SH_SCRATCH + range * 8).value_or(1),
            memory.Read32(SH_SCRATCH + range * 8 + 4).value_or(1)};
  }
  std::pair<u32, u32> HiddenHead() const { return Hidden(0); }
  std::pair<u32, u32> HiddenItem() const { return Hidden(1); }

  // A matrix of the cave's table (12 floats after the key).
  Mtx34 TableMatrix(u32 entry) const
  {
    Mtx34 m{};
    for (u32 i = 0; i < 12; ++i)
    {
      m[i] = std::bit_cast<float>(memory.Read32(SH_TABLE + entry * 0x34 + 4 + i * 4).value_or(0));
    }
    return m;
  }

  ::testing::AssertionResult Load()
  {
    std::string source;
    File::ReadFileToString(File::GetSysDirectory() + VRPATCHES_DIR "/GUP/first-person.lua", source);
    if (!script.Load(source, env) || !script.Call(Hook::OnLoad, env))
      return ::testing::AssertionFailure() << script.Error();
    return ::testing::AssertionSuccess();
  }

  std::optional<VR::CameraAnchorMath::Anchor> Frame()
  {
    EXPECT_TRUE(script.Call(Hook::OnFrame, env)) << script.Error();
    ++env.field;
    return script.TakeCameraAnchor(&pairs);
  }

  // The cave recorded a frame pair in ring entry `index`: the camera's view and his root.
  void RecordFramePair(u32 index, u32 seq, const Mtx34& view, const Mtx34& root)
  {
    const u32 entry = SH_FRAME_RING + index * SH_FRAME_PAIR_SIZE;
    memory.Write32(SH_FRAME_INDEX, index);
    memory.Write32(entry, seq);
    memory.Write32(entry + 4, 0x0062EDC0);
    memory.SetMtx(entry + 8, view);
    memory.SetMtx(entry + 0x38, root);
    memory.Write32(entry + 0x68, seq);
  }

  void SetSetting(const std::string& name, double value)
  {
    ASSERT_TRUE(script.SetSettingValue(*script.GetManifest().FindSetting(name), value));
    ASSERT_TRUE(script.CallSettingChanged(name, value, env)) << script.Error();
  }

  bool Warned(std::string_view text)
  {
    bool warned = false;
    for (const LogLine& line : script.TakeLog())
      warned |= line.level == 1 && line.text.find(text) != std::string::npos;
    return warned;
  }

  // `up` units above `from` and `forward` units ahead of Shadow, in the camera's view.
  static std::array<float, 3> EyesFrom(const std::array<float, 3>& from, float up, float forward,
                                       const Mtx34& view)
  {
    const Mat33 facing = RotY(40);
    const std::array<float, 3> offset = {facing[1] * up - facing[2] * forward,
                                         facing[4] * up - facing[5] * forward,
                                         facing[7] * up - facing[8] * forward};
    return VR::CameraAnchorMath::TransformPoint(
        view, {from[0] + offset[0], from[1] + offset[1], from[2] + offset[2]});
  }
  // The same in VIEW.
  static std::array<float, 3> Eyes(const std::array<float, 3>& from, float up, float forward)
  {
    const Mat33 facing = RotY(40);
    // His forward is the rig's -Z: (0, up, -forward) turned with him.
    const std::array<float, 3> offset = {facing[1] * up - facing[2] * forward,
                                         facing[4] * up - facing[5] * forward,
                                         facing[7] * up - facing[8] * forward};
    return VR::CameraAnchorMath::TransformPoint(
        VIEW, {from[0] + offset[0], from[1] + offset[1], from[2] + offset[2]});
  }

  Memory memory;
  VRInputFrame input;
  ScriptEnvironment env;
  PatchScript script{"first-person"};
  // The frame pairs the last Frame()'s anchor came with.
  std::optional<VR::CameraAnchorMath::FramePairs> pairs;
};

void ExpectNearPosition(const std::array<float, 3>& actual, const std::array<float, 3>& expected)
{
  for (size_t i = 0; i < 3; ++i)
  {
    SCOPED_TRACE(i);
    EXPECT_NEAR(actual[i], expected[i], 0.01f);
  }
}
}  // namespace

// The cave records each frame's camera and his root at the game's camera update, in the ring the
// patch declares to the engine: the field composes from the newest pair (his head joint carried by
// its root), and the weapon's hand is relative to its root, not to the matrices as the field finds
// them (the field may fall between his step and the camera's update). Without a pair, or with one
// being written or stale, the field's matrices.
TEST(ShadowFirstPersonPatch, ComposesFromTheFramePair)
{
  Shadow game;
  ASSERT_TRUE(game.Load());
  std::optional<VR::CameraAnchorMath::Anchor> anchor = game.Frame();
  ASSERT_TRUE(anchor);
  ExpectNearPosition(anchor->position, Shadow::Eyes(SH_ROOT, 6.7f, 2.2f));
  ASSERT_TRUE(game.pairs);
  EXPECT_EQ(game.pairs->ring_address, SH_FRAME_RING);
  EXPECT_EQ(game.pairs->entries, 3u);
  EXPECT_EQ(game.memory.Read32(SH_VIEW_POINTER).value_or(0), SH_CAMERA + 0x3C);
  EXPECT_EQ(game.memory.Read32(SH_ROOT_POINTER).value_or(0), SH_BONES);

  // A pair: his root a unit further along X, the camera turned a little.
  const std::array<float, 3> moved = {SH_ROOT[0] + 1, SH_ROOT[1], SH_ROOT[2]};
  const Mtx34 view = Make(VR::CameraAnchorMath::Multiply33(RotX(20), RotY(-25)), {10, -300, -900});
  game.RecordFramePair(1, 7, view, Make(RotY(40), moved));
  anchor = game.Frame();
  ASSERT_TRUE(anchor);
  ExpectNearPosition(anchor->position, Shadow::EyesFrom(moved, 6.7f, 2.2f, view));
  ASSERT_TRUE(game.pairs);
  ExpectNear(game.pairs->view, view);
  ExpectNear(game.pairs->root, Make(RotY(40), moved));
  // The weapon's hand (the controller a meter ahead of the rig): relative to the pair's root, so
  // the same matrix as from the field's own matrices, whose root and camera are elsewhere.
  PoseInput& pose = game.input.hands[1].rig;
  pose.valid = true;
  pose.position = {0, 0, -1};
  anchor = game.Frame();
  ASSERT_TRUE(anchor);
  EXPECT_EQ(game.memory.Read32(SH_MOVE_COUNT).value_or(0), 2u);
  const Mtx34 hand = game.TableMatrix(0);
  EXPECT_NEAR(hand[11], -12.2f, 2.0f);

  // Following his head: the joint carried by the pair's root.
  game.SetSetting("follow", 1);
  anchor = game.Frame();
  ASSERT_TRUE(anchor);
  ExpectNearPosition(anchor->position,
                     Shadow::EyesFrom({SH_HEAD[0] + 1, SH_HEAD[1], SH_HEAD[2]}, 0.9f, 1.6f, view));
  game.SetSetting("follow", 0);

  // Being written: the sequence numbers differ.
  game.memory.Write32(SH_FRAME_RING + 1 * SH_FRAME_PAIR_SIZE + 0x68, 6);
  anchor = game.Frame();
  ASSERT_TRUE(anchor);
  ExpectNearPosition(anchor->position, Shadow::Eyes(SH_ROOT, 6.7f, 2.2f));
  ExpectNear(game.TableMatrix(0), hand);
  // Stale: far from him.
  game.RecordFramePair(2, 8, view, Make(RotY(40), {SH_ROOT[0] + 50, SH_ROOT[1], SH_ROOT[2]}));
  anchor = game.Frame();
  ASSERT_TRUE(anchor);
  ExpectNearPosition(anchor->position, Shadow::Eyes(SH_ROOT, 6.7f, 2.2f));
}

// At his eyes above his feet, level and turned with him, true to scale, from the active camera.
TEST(ShadowFirstPersonPatch, LevelAtTheEyesAboveHisFeet)
{
  Shadow game;
  ASSERT_TRUE(game.Load());
  EXPECT_EQ(game.script.GetManifest().games, (std::vector<std::string>{"GUPE8P", "GUPR8P"}));
  const auto anchor = game.Frame();
  ASSERT_TRUE(anchor);
  ExpectNearPosition(anchor->position, Shadow::Eyes(SH_ROOT, 6.7f, 2.2f));
  ExpectNear(VR::CameraAnchorMath::Multiply33(Transpose(VR::CameraAnchorMath::Basis(VIEW)),
                                              anchor->rotation),
             RotY(40));
  EXPECT_EQ(anchor->units_per_meter, 10.0f);
  EXPECT_TRUE(anchor->stick_turn);
}

// Following his head: from the head joint, still level.
TEST(ShadowFirstPersonPatch, FollowsHisHead)
{
  Shadow game;
  ASSERT_TRUE(game.Load());
  game.SetSetting("follow", 1);
  const auto anchor = game.Frame();
  ASSERT_TRUE(anchor);
  ExpectNearPosition(anchor->position, Shadow::Eyes(SH_HEAD, 0.9f, 1.6f));
  ExpectNear(VR::CameraAnchorMath::Multiply33(Transpose(VR::CameraAnchorMath::Basis(VIEW)),
                                              anchor->rotation),
             RotY(40));
}

// The cave that collapses his bones is hooked into the five calls that hand them to RenderWare
// and the weapon's call for his hand's record; it hides bones 12 to 21 only while the view is in
// his head, and the game's calls come back when the patch stops.
TEST(ShadowFirstPersonPatch, HidesHisHeadWhileTheViewIsInIt)
{
  Shadow game;
  ASSERT_TRUE(game.Load());
  EXPECT_EQ(game.memory.Read32(SH_HOOK).value_or(0),
            0x48000001u | ((SH_CAVE - SH_HOOK) & 0x03FFFFFCu));
  for (const auto& hook : SH_OTHER_HOOKS)
  {
    const u32 entry = SH_CAVE + hook[2] * 16;
    EXPECT_EQ(game.memory.Read32(hook[0]).value_or(0),
              0x48000001u | ((entry - hook[0]) & 0x03FFFFFCu));
  }
  EXPECT_NE(game.memory.Read32(SH_CAVE).value_or(0), 0u);
  const std::pair<u32, u32> head = {SH_BONES + 12 * 0x70, SH_BONES + 22 * 0x70};
  const std::pair<u32, u32> off = {0, 0};
  EXPECT_TRUE(game.Frame());
  EXPECT_EQ(game.HiddenHead(), head);

  // Camera Anchor off, the setting off, or an event in the game's camera: the head shows.
  game.env.camera_anchor_active = false;
  game.Frame();
  EXPECT_EQ(game.HiddenHead(), off);
  game.env.camera_anchor_active = true;
  game.SetSetting("hide_head", 0);
  game.Frame();
  EXPECT_EQ(game.HiddenHead(), off);
  game.SetSetting("hide_head", 1);
  game.memory.Write8(SH_CONTROLS_HELD, 1);
  EXPECT_FALSE(game.Frame());
  EXPECT_EQ(game.HiddenHead(), off);
  game.memory.Write8(SH_CONTROLS_HELD, 0);
  game.Frame();
  EXPECT_EQ(game.HiddenHead(), head);

  // A savestate made without the patch: the hook comes back.
  game.memory.Write32(SH_HOOK, SH_HOOK_ORIGINAL);
  ASSERT_TRUE(game.script.Call(Hook::OnStateLoaded, game.env)) << game.script.Error();
  EXPECT_NE(game.memory.Read32(SH_HOOK).value_or(0), SH_HOOK_ORIGINAL);

  ASSERT_TRUE(game.script.Call(Hook::OnUnload, game.env)) << game.script.Error();
  EXPECT_EQ(game.memory.Read32(SH_HOOK).value_or(0), SH_HOOK_ORIGINAL);
  for (const auto& hook : SH_OTHER_HOOKS)
    EXPECT_EQ(game.memory.Read32(hook[0]).value_or(0), hook[1]);
  EXPECT_EQ(game.HiddenHead(), off);
}

// In the air his whole body is hidden, with his right glove (found from the motion controller's
// records); on the ground again, only his head. "Always" hides his body on the ground too, "Never"
// not in the air either.
TEST(ShadowFirstPersonPatch, HidesHisBodyInTheAir)
{
  Shadow game;
  ASSERT_TRUE(game.Load());
  const std::pair<u32, u32> head = {SH_BONES + 12 * 0x70, SH_BONES + 22 * 0x70};
  const std::pair<u32, u32> body = {SH_BONES, SH_BONES + 30 * 0x70};
  const std::pair<u32, u32> right_glove = {SH_RIGHT_GLOVE_BONES, SH_RIGHT_GLOVE_BONES + 7 * 0x70};
  const std::pair<u32, u32> off = {0, 0};
  game.Frame();
  EXPECT_EQ(game.HiddenHead(), head);
  EXPECT_EQ(game.HiddenItem(), off);

  game.memory.Write32(SH_STATUS, 0x00200000);  // jumping
  game.Frame();
  EXPECT_EQ(game.HiddenHead(), body);
  EXPECT_EQ(game.HiddenItem(), right_glove);

  // No glove found: his body only.
  game.memory.Write32(SH_MOTION + 0xD0 + 4 * 0x38, 0);
  game.Frame();
  EXPECT_EQ(game.HiddenHead(), body);
  EXPECT_EQ(game.HiddenItem(), off);

  game.memory.Write32(SH_STATUS, 0x40000000);
  game.Frame();
  EXPECT_EQ(game.HiddenHead(), head);
  game.SetSetting("hide_body", 2);
  game.Frame();
  EXPECT_EQ(game.HiddenHead(), body);
  game.SetSetting("hide_body", 1);
  game.memory.Write32(SH_STATUS, 0x00200000);
  game.Frame();
  EXPECT_EQ(game.HiddenHead(), head);
}

// With a controller, his left hand (a piece on bone 25) is drawn at the controller, and the weapon
// it holds asks for his hand's record (keyed by his motion controller) and gets the controller's
// pose: the cave's table holds both relative to his root. His left forearm is hidden with his head;
// in the air the hand and weapon stay shown. Without the controller, or with the setting off, the
// weapon stays in his hand.
TEST(ShadowFirstPersonPatch, GunInYourHand)
{
  Shadow game;
  ASSERT_TRUE(game.Load());
  // The controller relative to the camera rig: placed with the anchor the patch composes.
  PoseInput& pose = game.input.hands[1].rig;
  pose.valid = true;
  pose.position = {0.2f, -0.3f, -0.5f};
  const std::pair<u32, u32> head_and_arm = {SH_BONES + 12 * 0x70, SH_BONES + 26 * 0x70};
  const std::pair<u32, u32> head = {SH_BONES + 12 * 0x70, SH_BONES + 22 * 0x70};
  const std::pair<u32, u32> off = {0, 0};
  const auto anchor = game.Frame();
  ASSERT_TRUE(anchor);
  ASSERT_EQ(game.memory.Read32(SH_MOVE_COUNT).value_or(0), 2u);
  EXPECT_EQ(game.memory.Read32(SH_ROOT_POINTER).value_or(0), SH_BONES);
  EXPECT_EQ(game.memory.Read32(SH_TABLE).value_or(0), SH_LEFT_HAND + 1);
  EXPECT_EQ(game.memory.Read32(SH_TABLE + 0x34).value_or(0), SH_MOTION);
  EXPECT_EQ(game.HiddenHead(), head_and_arm);

  // Drawn at the root times the table's matrix: the hand at the controller (the anchor times the
  // rig pose at 10 units per meter, out of the game camera's view), turned by the grip; the
  // weapon's record the same.
  const Mtx34 root = Make(RotY(40), SH_ROOT);
  const Mtx34 to_world = *VR::CameraAnchorMath::Invert(VIEW);
  const Mtx34 rig =
      VR::CameraAnchorMath::Multiply(to_world, Make(anchor->rotation, anchor->position));
  const auto controller = VR::CameraAnchorMath::TransformPoint(rig, {2.0f, -3.0f, -5.0f});
  for (u32 entry = 0; entry < 2; ++entry)
  {
    SCOPED_TRACE(entry);
    const Mtx34 hand = VR::CameraAnchorMath::Multiply(root, game.TableMatrix(entry));
    ExpectNearPosition(VR::CameraAnchorMath::Translation(hand), controller);
    ExpectNear(VR::CameraAnchorMath::Basis(hand),
               VR::CameraAnchorMath::Multiply33(VR::CameraAnchorMath::Basis(rig),
                                                {0.9934f, -0.0673f, -0.0984f, -0.0844f, -0.9817f,
                                                 -0.1775f, -0.0848f, 0.1850f, -0.9798f}));
  }

  // In the air: his body and the right glove are hidden; the hand and weapon stay moved.
  game.memory.Write32(SH_STATUS, 0x00200000);
  game.Frame();
  EXPECT_EQ(game.HiddenHead(), (std::pair<u32, u32>{SH_BONES, SH_BONES + 30 * 0x70}));
  EXPECT_EQ(game.HiddenItem(),
            (std::pair<u32, u32>{SH_RIGHT_GLOVE_BONES, SH_RIGHT_GLOVE_BONES + 7 * 0x70}));
  EXPECT_EQ(game.memory.Read32(SH_MOVE_COUNT).value_or(0), 2u);
  game.memory.Write32(SH_STATUS, 0x40000000);

  pose.valid = false;
  game.Frame();
  EXPECT_EQ(game.memory.Read32(SH_MOVE_COUNT).value_or(1), 0u);
  EXPECT_EQ(game.HiddenHead(), head);
  pose.valid = true;
  game.SetSetting("gun", 0);
  game.Frame();
  EXPECT_EQ(game.memory.Read32(SH_MOVE_COUNT).value_or(1), 0u);
  EXPECT_EQ(game.HiddenHead(), head);
  game.SetSetting("gun", 1);
  game.Frame();
  EXPECT_EQ(game.memory.Read32(SH_MOVE_COUNT).value_or(0), 2u);

  // Camera Anchor off: nothing moved or hidden.
  game.env.camera_anchor_active = false;
  game.Frame();
  EXPECT_EQ(game.memory.Read32(SH_MOVE_COUNT).value_or(1), 0u);
  EXPECT_EQ(game.HiddenHead(), off);
}

// VR controls, the default: a Fixed view that his turns do not move, where the headset looks for
// the stick, whose left and right turn the view at the turn speed.
TEST(ShadowFirstPersonPatch, VRControls)
{
  Shadow game;
  ASSERT_TRUE(game.Load());
  auto anchor = game.Frame();
  ASSERT_TRUE(anchor);
  const Mat33 engaged = VR::CameraAnchorMath::Multiply33(
      Transpose(VR::CameraAnchorMath::Basis(VIEW)), anchor->rotation);
  ExpectNear(engaged, RotY(40));
  EXPECT_EQ(anchor->stick_turn_speed, 180.0f);
  EXPECT_TRUE(anchor->stick_head);
  EXPECT_FALSE(anchor->stick_hold);
  game.memory.SetMtx(SH_BONES, Make(RotY(130), SH_ROOT));
  anchor = game.Frame();
  ASSERT_TRUE(anchor);
  ExpectNear(VR::CameraAnchorMath::Multiply33(Transpose(VR::CameraAnchorMath::Basis(VIEW)),
                                              anchor->rotation),
             engaged);
}

// While the game holds the controls: the pause menu keeps the view without turning the stick;
// events go back to the game's camera unless the setting keeps first person.
TEST(ShadowFirstPersonPatch, PauseMenuAndEvents)
{
  Shadow game;
  ASSERT_TRUE(game.Load());
  game.memory.Write8(SH_CONTROLS_HELD, 1);
  game.memory.Write8(SH_PAUSE_MENU, 1);
  auto anchor = game.Frame();
  ASSERT_TRUE(anchor);
  EXPECT_FALSE(anchor->stick_turn);

  game.memory.Write8(SH_PAUSE_MENU, 0);
  EXPECT_FALSE(game.Frame());
  game.SetSetting("events", 1);
  anchor = game.Frame();
  ASSERT_TRUE(anchor);
  EXPECT_FALSE(anchor->stick_turn);

  game.memory.Write8(SH_CONTROLS_HELD, 0);
  anchor = game.Frame();
  ASSERT_TRUE(anchor);
  EXPECT_TRUE(anchor->stick_turn);
}

// Only Shadow's 30-bone skeleton, through the second path when the first is gone, and only with
// an active camera.
TEST(ShadowFirstPersonPatch, OnlyShadowsSkeleton)
{
  Shadow game;
  ASSERT_TRUE(game.Load());
  game.memory.Write32(SH_SKELETON, 29);
  EXPECT_FALSE(game.Frame());
  game.memory.Write32(SH_SKELETON, 30);
  game.memory.Write32(SH_PLAYER + 0x40, 0x6F770001);
  EXPECT_FALSE(game.Frame());
  game.memory.Write32(SH_PLAYER + 0x40, 0x6F770000);

  game.memory.Write32(SH_HOLDER, 0);
  EXPECT_TRUE(game.Frame());
  game.memory.Write32(SH_OTHER_TARGET + 0x60, 0);
  EXPECT_FALSE(game.Frame());
  game.memory.Write32(SH_HOLDER, SH_HOLDER_TARGET);

  game.memory.Write8(SH_CAMERA, 0);
  EXPECT_FALSE(game.Frame());
  game.memory.Write8(SH_CAMERA, 1);
  game.memory.Write32(SH_CAMERAS + 8, 0);
  EXPECT_FALSE(game.Frame());
  EXPECT_FALSE(game.Warned(""));
}

TEST(ShadowFirstPersonPatch, RefusesOtherCode)
{
  Shadow game;
  game.memory.Write32(0x80270840, 0x60000000);
  ASSERT_TRUE(game.Load());
  EXPECT_FALSE(game.Frame());
  EXPECT_TRUE(game.Warned("not installed"));
  EXPECT_EQ(game.memory.Read32(SH_HOOK).value_or(0), SH_HOOK_ORIGINAL);
}

// ---- Shadow the Hedgehog: wide culling (Data/Sys/VRPatches/GUP/wide-culling.lua) ----

namespace
{
constexpr u32 SC_HOOK = 0x804852B4;
constexpr u32 SC_HOOK_ORIGINAL = 0x4BFFF015;  // bl 804842C8, the frustum builder
constexpr u32 SC_SCRATCH = 0x80002A50;
constexpr u32 SC_SCRATCH_SIZE = 0x1D0;
constexpr u32 SC_ARMED = SC_SCRATCH;
constexpr u32 SC_CAMERA_AT = SC_SCRATCH + 0x10;
constexpr u32 SC_PLANES = SC_SCRATCH + 0x20;
constexpr u32 SC_CORNERS = SC_SCRATCH + 0x98;

// Shadow's level with the wide-culling patch: the camera manager and view of the first-person
// fixture, and the code around the hook.
struct ShadowCulling
{
  ShadowCulling()
  {
    constexpr std::array<std::array<u32, 2>, 8> code = {{{0x804852A4, 0x2C000001},
                                                         {0x804852AC, 0x4BFFF801},
                                                         {0x804852B0, 0x7FE3FB78},
                                                         {0x804852B8, 0x48000010},
                                                         {0x804852D4, 0x4BFFE1C9},
                                                         {0x804842C8, 0x9421FF70},
                                                         {0x8048431C, 0x80A30004},
                                                         {0x80484578, 0x907E0094}}};
    for (const auto& word : code)
      game.memory.Write32(word[0], word[1]);
    game.memory.Write32(SC_HOOK, SC_HOOK_ORIGINAL);
    game.env.scratch_base = SC_SCRATCH;
    game.env.scratch_size = SC_SCRATCH_SIZE;
  }

  ::testing::AssertionResult Load()
  {
    std::string source;
    File::ReadFileToString(File::GetSysDirectory() + VRPATCHES_DIR "/GUP/wide-culling.lua", source);
    if (!script.Load(source, game.env) || !script.Call(Hook::OnLoad, game.env))
      return ::testing::AssertionFailure() << script.Error();
    return ::testing::AssertionSuccess();
  }

  void Frame()
  {
    EXPECT_TRUE(script.Call(Hook::OnFrame, game.env)) << script.Error();
    ++game.env.field;
  }

  void SetSetting(const std::string& name, double value)
  {
    ASSERT_TRUE(script.SetSettingValue(*script.GetManifest().FindSetting(name), value));
  }

  float F32(u32 address) const
  {
    return std::bit_cast<float>(game.memory.Read32(address).value_or(0));
  }

  std::array<float, 3> Point(u32 address) const
  {
    return {F32(address), F32(address + 4), F32(address + 8)};
  }

  // A plane of the patch's frustum: its normal and distance.
  std::array<float, 3> Normal(u32 index) const { return Point(SC_PLANES + index * 20); }
  float Distance(u32 index) const { return F32(SC_PLANES + index * 20 + 12); }

  Shadow game;
  PatchScript script{"wide-culling"};
};

std::array<float, 3> Along(const std::array<float, 3>& from, const std::array<float, 3>& axis,
                           float k)
{
  return {from[0] + axis[0] * k, from[1] + axis[1] * k, from[2] + axis[2] * k};
}

float Dot3(const std::array<float, 3>& a, const std::array<float, 3>& b)
{
  return a[0] * b[0] + a[1] * b[1] + a[2] * b[2];
}
}  // namespace

// The builder's call goes to the patch's routine in the scratch memory, and comes back when the
// patch stops.
TEST(ShadowWideCullingPatch, HooksTheFrustumAndRestores)
{
  ShadowCulling cull;
  ASSERT_TRUE(cull.Load());
  EXPECT_EQ(cull.script.GetManifest().games, (std::vector<std::string>{"GUPE8P", "GUPR8P"}));
  const u32 word = cull.game.memory.Read32(SC_HOOK).value_or(0);
  EXPECT_EQ(word & 0xFC000003, 0x48000001u);
  const u32 routine = SC_HOOK + ((word & 0x03FFFFFC) | 0xFC000000);
  EXPECT_GE(routine, SC_SCRATCH);
  EXPECT_LT(routine, SC_SCRATCH + SC_SCRATCH_SIZE);
  ASSERT_TRUE(cull.script.Call(Hook::OnUnload, cull.game.env)) << cull.script.Error();
  EXPECT_EQ(cull.game.memory.Read32(SC_HOOK).value_or(0), SC_HOOK_ORIGINAL);
  EXPECT_EQ(cull.game.memory.Read32(SC_ARMED).value_or(1), 0u);
}

// The frustum is at the headset's eyes (the "view" pose at the anchor's scale, turned to the world
// by the game camera's view), its apex 30 units behind them: the far plane looks where the eyes
// look, the sides open 65 degrees. Not following the head, the game camera's.
TEST(ShadowWideCullingPatch, FrustumAtTheEyes)
{
  ShadowCulling cull;
  ASSERT_TRUE(cull.Load());
  const Mtx34 to_world = *VR::CameraAnchorMath::Invert(VIEW);
  const auto column = [&](u32 c) {
    return std::array<float, 3>{to_world[c], to_world[4 + c], to_world[8 + c]};
  };
  // The head turned 90 degrees to the right, 0.2 m right and 0.5 m ahead of the camera, at 10
  // units per meter.
  const float s = std::sqrt(0.5f);
  cull.game.input.head_view = {true, {0.2f, 0.0f, -0.5f}, {0.0f, -s, 0.0f, s}};
  cull.game.input.view_units_per_meter = 10.0f;
  cull.Frame();
  EXPECT_EQ(cull.game.memory.Read32(SC_ARMED).value_or(0), 1u);
  ExpectNear(cull.Point(SC_CAMERA_AT), column(3));
  // Turned right: the eyes look along the camera's right (+X), their right is its back (+Z).
  const std::array<float, 3> forward = column(0);
  const std::array<float, 3> back = Along({0, 0, 0}, forward, -1);
  const std::array<float, 3> right = column(2);
  const std::array<float, 3> apex =
      Along(VR::CameraAnchorMath::TransformPoint(to_world, {2.0f, 0.0f, -5.0f}), back, 30);
  ExpectNear(cull.Normal(0), forward);
  EXPECT_NEAR(cull.Distance(0), Dot3(forward, apex) + 30000, 0.5f);
  ExpectNear(cull.Normal(1), back);
  EXPECT_NEAR(cull.Distance(1), Dot3(back, apex), 0.05f);
  const float c = std::cos(65 * DEG), sn = std::sin(65 * DEG);
  const std::array<float, 3> right_normal = {
      c * right[0] + sn * back[0], c * right[1] + sn * back[1], c * right[2] + sn * back[2]};
  ExpectNear(cull.Normal(2), right_normal);
  EXPECT_NEAR(cull.Distance(2), Dot3(right_normal, apex), 0.05f);
  // closestX/Y/Z: 1 where the normal's component is not negative (those far from 0 checked).
  const u32 closest = cull.game.memory.Read32(SC_PLANES + 2 * 20 + 16).value_or(0);
  for (u32 i = 0; i < 3; ++i)
  {
    if (std::abs(right_normal[i]) > 1e-3f)
      EXPECT_EQ((closest >> (24 - 8 * i)) & 0xFF, right_normal[i] >= 0 ? 1u : 0u) << i;
  }
  // The corners: four at the apex, four on the far plane.
  ExpectNear(cull.Point(SC_CORNERS), apex);
  EXPECT_NEAR(Dot3(forward, cull.Point(SC_CORNERS + 4 * 12)), cull.Distance(0), 0.5f);

  // Not following the head: the game camera.
  cull.SetSetting("follow_head", 0);
  cull.Frame();
  ExpectNear(cull.Normal(1), column(2));
  EXPECT_NEAR(cull.Distance(1), Dot3(column(2), Along(column(3), column(2), 30)), 0.05f);
  // No culling: nothing is ever outside a plane.
  cull.SetSetting("mode", 1);
  cull.Frame();
  for (u32 i = 0; i < 6; ++i)
    EXPECT_GT(cull.Distance(i), 1e29f) << i;

  // A stage loading (no active camera), or no camera in the list: the game's own frustum.
  cull.game.memory.Write8(SH_CAMERA, 0);
  cull.Frame();
  EXPECT_EQ(cull.game.memory.Read32(SC_ARMED).value_or(1), 0u);
  cull.game.memory.Write8(SH_CAMERA, 1);
  cull.Frame();
  EXPECT_EQ(cull.game.memory.Read32(SC_ARMED).value_or(0), 1u);
  cull.game.memory.Write32(SH_CAMERAS + 8, 0);
  cull.Frame();
  EXPECT_EQ(cull.game.memory.Read32(SC_ARMED).value_or(1), 0u);
}

TEST(ShadowWideCullingPatch, RefusesOtherCode)
{
  ShadowCulling cull;
  cull.game.memory.Write32(0x804842C8, 0x60000000);
  ASSERT_TRUE(cull.Load());
  cull.Frame();
  EXPECT_EQ(cull.game.memory.Read32(SC_HOOK).value_or(0), SC_HOOK_ORIGINAL);
  bool warned = false;
  for (const LogLine& line : cull.script.TakeLog())
    warned |= line.level == 1 && line.text.find("not installed") != std::string::npos;
  EXPECT_TRUE(warned);
}

// ---- Sonic Adventure DX: first-person view (Data/Sys/VRPatches/GXS/first-person.lua) ----

namespace
{
constexpr u32 DXF_SCRATCH = 0x80002800;
constexpr u32 DXF_SCRATCH_SIZE = 0x460;
constexpr u32 DXF_CAVE = DXF_SCRATCH + 0xA0;
constexpr u32 DXF_ROOT_CODE = DXF_SCRATCH + 0x200;
constexpr u32 DXF_MOVE_CODE = DXF_SCRATCH + 0x260;
constexpr u32 DXF_RING = DXF_SCRATCH + 0x300;
constexpr u32 DXF_PAIR_SIZE = 0x70;
constexpr u32 DXF_RING_N = DXF_RING + 3 * DXF_PAIR_SIZE;
constexpr u32 DXF_CAMERA_HOOK = 0x802EEB70;
constexpr u32 DXF_CAMERA_HOOK_ORIGINAL = 0xE3E10058;  // psq_l f31, 0x58(r1), 0, 0
constexpr u32 DXF_MOVE_HOOK = 0x803A6BE0;
constexpr u32 DXF_MOVE_HOOK_ORIGINAL = 0x7F43D378;  // mr r3, r26
constexpr u32 DXF_PLAYERS = 0x807A82A0;
constexpr u32 DXF_PLAYER = 0x807E3240;
constexpr u32 DXF_ENTITY = 0x807E3420;
constexpr u32 DXF_GAME_MODE = 0x80845938;

u32 Branch(u32 from, u32 to)
{
  return 0x48000000 | ((to - from) & 0x03FFFFFC);
}

// Sonic's feet in Speed Highway, facing 40 degrees (his +X turned by minus his Y rotation).
const std::array<float, 3> DXF_ROOT = {2005.7f, -1469.8f, 429.4f};

struct SonicAdventure
{
  SonicAdventure()
  {
    // The camera's update, njRotateZ / X / Y, njUnitMatrix, njTranslate and the players' move.
    constexpr std::array<std::array<u32, 2>, 10> code = {{{0x802EE5D0, 0x9421FFA0},
                                                          {0x802EE6A8, 0xD004000C},
                                                          {0x802EEB94, 0x4E800020},
                                                          {0x8004B008, 0x3880007A},
                                                          {0x8004B40C, 0x38800078},
                                                          {0x8004AF88, 0x38800079},
                                                          {0x8004AAC8, 0xC02D81D4},
                                                          {0x8004B388, 0xC00D81DC},
                                                          {0x803A6BBC, 0xD01E0020},
                                                          {0x803A6BFC, 0x4E800020}}};
    for (const auto& word : code)
      memory.Write32(word[0], word[1]);
    memory.Write32(DXF_CAMERA_HOOK, DXF_CAMERA_HOOK_ORIGINAL);
    memory.Write32(DXF_MOVE_HOOK, DXF_MOVE_HOOK_ORIGINAL);
    memory.Write32(DXF_PLAYERS, DXF_PLAYER);
    memory.Write32(DXF_PLAYER + 0x20, DXF_ENTITY);
    memory.Write32(DXF_GAME_MODE, 4);  // an action stage
    // Another layout's data where the ring goes.
    memory.Write32(DXF_RING_N, 77);
    memory.Write32(DXF_RING + 77 % 3 * DXF_PAIR_SIZE, 77);
    env.memory = &memory;
    env.input = &input;
    env.game_id = "GXSE8P";
    env.field = 100;
    env.units_per_meter = 25;
    env.scratch_base = DXF_SCRATCH;
    env.scratch_size = DXF_SCRATCH_SIZE;
    env.camera_anchor_active = true;
  }

  ::testing::AssertionResult Load()
  {
    std::string source;
    File::ReadFileToString(File::GetSysDirectory() + VRPATCHES_DIR "/GXS/first-person.lua", source);
    if (!script.Load(source, env) || !script.Call(Hook::OnLoad, env))
      return ::testing::AssertionFailure() << script.Error();
    return ::testing::AssertionSuccess();
  }

  std::optional<VR::CameraAnchorMath::Anchor> Frame()
  {
    EXPECT_TRUE(script.Call(Hook::OnFrame, env)) << script.Error();
    ++env.field;
    return script.TakeCameraAnchor(&pairs);
  }

  // The caves recorded the pair of sequence number `seq` (its second number cleared while being
  // written): the camera's view and his root, `along` units along his facing from DXF_ROOT.
  void RecordFramePair(u32 seq, const Mtx34& view, float along, bool complete = true)
  {
    const u32 entry = DXF_RING + seq % 3 * DXF_PAIR_SIZE;
    memory.Write32(DXF_RING_N, seq);
    memory.Write32(entry, seq);
    memory.Write32(entry + 4, 0x0029D320);
    memory.SetMtx(entry + 8, view);
    memory.SetMtx(entry + 0x38, Root(along));
    memory.Write32(entry + 0x68, complete ? seq : 0);
  }

  static Mtx34 Root(float along)
  {
    const Mat33 facing = RotY(40);
    return Make(facing,
                {DXF_ROOT[0] + facing[0] * along, DXF_ROOT[1], DXF_ROOT[2] + facing[6] * along});
  }

  // His eyes in the view: 7.2 units above his feet, 3 ahead (his +X).
  static std::array<float, 3> Eyes(float along, const Mtx34& view)
  {
    const Mtx34 root = Root(along);
    return VR::CameraAnchorMath::TransformPoint(
        view, {root[3] + 3 * root[0], root[7] + 7.2f, root[11] + 3 * root[8]});
  }

  Memory memory;
  VRInputFrame input;
  ScriptEnvironment env;
  PatchScript script{"first-person"};
  std::optional<VR::CameraAnchorMath::FramePairs> pairs;
};
}  // namespace

// The camera's update and the players' move are hooked (the game moves the players after the
// camera and draws after both: the move's cave records the root again in the newest pair), the
// ring is cleared when first hooked and declared to the engine, and both hooks are restored.
TEST(SonicAdventureFirstPersonPatch, HooksTheCameraAndTheMove)
{
  SonicAdventure game;
  ASSERT_TRUE(game.Load());
  EXPECT_FALSE(game.Frame());
  EXPECT_EQ(game.memory.Read32(DXF_CAMERA_HOOK).value_or(0), Branch(DXF_CAMERA_HOOK, DXF_CAVE));
  EXPECT_EQ(game.memory.Read32(DXF_MOVE_HOOK).value_or(0), Branch(DXF_MOVE_HOOK, DXF_MOVE_CODE));
  EXPECT_EQ(game.memory.Read32(DXF_RING_N).value_or(1), 0u);
  EXPECT_EQ(game.memory.Read32(DXF_ROOT_CODE).value_or(0), 0x9421FFF0u);  // stwu r1, -16(r1)

  // The periodic check keeps the ring.
  game.RecordFramePair(1, VIEW, 0);
  for (int i = 0; i < 40; ++i)
    EXPECT_TRUE(game.Frame());
  EXPECT_EQ(game.memory.Read32(DXF_RING_N).value_or(0), 1u);
  ASSERT_TRUE(game.pairs);
  EXPECT_EQ(game.pairs->ring_address, DXF_RING);
  EXPECT_EQ(game.pairs->entries, 3u);

  EXPECT_TRUE(game.script.Call(Hook::OnUnload, game.env)) << game.script.Error();
  EXPECT_EQ(game.memory.Read32(DXF_CAMERA_HOOK).value_or(0), DXF_CAMERA_HOOK_ORIGINAL);
  EXPECT_EQ(game.memory.Read32(DXF_MOVE_HOOK).value_or(0), DXF_MOVE_HOOK_ORIGINAL);
}

// Another executable at the move's exit: nothing is hooked.
TEST(SonicAdventureFirstPersonPatch, RefusesOtherCode)
{
  SonicAdventure game;
  game.memory.Write32(0x803A6BFC, 0x60000000);
  ASSERT_TRUE(game.Load());
  game.RecordFramePair(1, VIEW, 0);
  EXPECT_FALSE(game.Frame());
  EXPECT_EQ(game.memory.Read32(DXF_CAMERA_HOOK).value_or(0), DXF_CAMERA_HOOK_ORIGINAL);
  EXPECT_EQ(game.memory.Read32(DXF_MOVE_HOOK).value_or(0), DXF_MOVE_HOOK_ORIGINAL);
}

// The field composes from the newest complete pair, at his eyes above his root, whatever his
// speed (he is drawn at his root running too); one being written is skipped. His body is hidden
// while he runs, by his motion between the last pairs, whether or not a field saw a new frame.
TEST(SonicAdventureFirstPersonPatch, ComposesFromTheNewestCompletePair)
{
  SonicAdventure game;
  ASSERT_TRUE(game.Load());
  game.Frame();
  const Mtx34 turned =
      Make(VR::CameraAnchorMath::Multiply33(RotX(20), RotY(-25)), {10, -300, -900});
  game.RecordFramePair(1, VIEW, 0);
  game.RecordFramePair(2, turned, 10);
  auto anchor = game.Frame();
  ASSERT_TRUE(anchor);
  ExpectNearPosition(anchor->position, SonicAdventure::Eyes(10, turned));
  ASSERT_TRUE(game.pairs);
  ExpectNear(game.pairs->view, turned);
  ExpectNear(game.pairs->root, SonicAdventure::Root(10));
  EXPECT_NEAR(anchor->hide_radius, 8.0f, 1e-3f);

  // The next pair being written: still the last one.
  game.RecordFramePair(3, VIEW, 11, false);
  anchor = game.Frame();
  ASSERT_TRUE(anchor);
  ExpectNearPosition(anchor->position, SonicAdventure::Eyes(10, turned));

  // A field without a new frame keeps the body hidden; slowing down shows it.
  game.RecordFramePair(3, VIEW, 11);
  anchor = game.Frame();
  ASSERT_TRUE(anchor);
  ExpectNearPosition(anchor->position, SonicAdventure::Eyes(11, VIEW));
  EXPECT_NEAR(anchor->hide_radius, 8.0f, 1e-3f);
  anchor = game.Frame();
  ASSERT_TRUE(anchor);
  EXPECT_NEAR(anchor->hide_radius, 8.0f, 1e-3f);
  game.RecordFramePair(4, VIEW, 12);
  anchor = game.Frame();
  ASSERT_TRUE(anchor);
  EXPECT_NEAR(anchor->hide_radius, 3.5f, 1e-3f);

  // The menus keep the game's camera.
  game.memory.Write32(DXF_GAME_MODE, 12);
  EXPECT_FALSE(game.Frame());
}

// ---- Sonic Adventure DX: wide culling (Data/Sys/VRPatches/GXS/wide-culling.lua) ----

namespace
{
constexpr u32 DX_TRANSFORM = 0x8004B530;
constexpr u32 DX_TRANSFORM_ORIGINAL = 0x3CA0800C;  // lis r5, 0x800C
constexpr u32 DX_SCRATCH = 0x80002E70;
constexpr u32 DX_SCRATCH_SIZE = 0x180;
constexpr u32 DX_MODE = DX_SCRATCH;
constexpr u32 DX_MATRIX = DX_SCRATCH + 0x10;
constexpr u32 DX_EYE = DX_SCRATCH + 0x34;
constexpr u32 DX_SCREEN = 0x800A756C;
constexpr u32 DX_DEPTH = 0x80661580;
constexpr float DX_SX = 457.0593f, DX_SY = -319.9415f, DX_OX = 320.0f, DX_OY = 240.0f;
// Address, the game's word, the former no-culling codes' word.
constexpr std::array<std::array<u32, 3>, 8> DX_FORMER = {{{0x804DB170, 0x9421FFD0, 0x38600001},
                                                          {0x804DB174, 0x7C0802A6, 0x4E800020},
                                                          {0x804DB2C0, 0x9421FFD0, 0x38600001},
                                                          {0x804DB2C4, 0x7C0802A6, 0x4E800020},
                                                          {0x804D883C, 0x4182013C, 0x4800013C},
                                                          {0x804CE80C, 0x41820140, 0x48000140},
                                                          {0x804DB594, 0xD0241580, 0x60000000},
                                                          {0x804DB598, 0xD0031584, 0x60000000}}};
// The draw-distance list: the game's words and the patch's.
constexpr std::array<std::array<u32, 3>, 2> DX_LIST = {
    {{0x8034B654, 0xEFE30032, 0xFFE01890}, {0x8034B660, 0xD0210010, 0xD0410010}}};

// Sonic Adventure DX's code around the culling tests, as a savestate made with the former
// no-culling codes left it, and the PSVR2's eyes.
struct SonicAdventureCulling
{
  SonicAdventureCulling()
  {
    constexpr std::array<std::array<u32, 2>, 12> code = {{{0x8004B534, 0xE0C30000},
                                                          {0x8004B58C, 0x4E800020},
                                                          {0x804DB1AC, 0x4BB70385},
                                                          {0x804DB1B4, 0x3C608066},
                                                          {0x804DB1B8, 0xC0031584},
                                                          {0x804D8874, 0x4BB72CBD},
                                                          {0x804D8880, 0xC0031584},
                                                          {0x804DB57C, 0x38A37554},
                                                          {0x8034B634, 0xC0670000},
                                                          {0x8034B664, 0x4BCFFE39},
                                                          {0x804DB1F4, 0x3883CC0C},
                                                          {0x8052CC0C, 0xBF800000}}};
    for (const auto& word : code)
      memory.Write32(word[0], word[1]);
    memory.Write32(DX_TRANSFORM, DX_TRANSFORM_ORIGINAL);
    for (const auto& word : DX_FORMER)
      memory.Write32(word[0], word[2]);
    for (const auto& word : DX_LIST)
      memory.Write32(word[0], word[1]);
    WriteF32s(0x800A7554, {3000.0f, 1.0f});
    WriteF32s(DX_DEPTH,
              {std::numeric_limits<float>::infinity(), -std::numeric_limits<float>::infinity()});
    WriteF32s(DX_SCREEN, {0, 0, 639, 479, DX_SX, DX_SY, DX_OX, DX_OY});
    constexpr float RAD = 0.01745329252f;
    input.eyes[0] = {true, {-61.5f * RAD, 43.4f * RAD, 53.0f * RAD, -53.0f * RAD}, {0, 0, 0, 1}};
    input.eyes[1] = {true, {-43.4f * RAD, 61.5f * RAD, 53.0f * RAD, -53.0f * RAD}, {0, 0, 0, 1}};
    input.head_view = {true, {0.0f, 0.0f, 0.0f}, {0.0f, 0.0f, 0.0f, 1.0f}};
    input.view_units_per_meter = 25.0f;
    env.memory = &memory;
    env.input = &input;
    env.game_id = "GXSE8P";
    env.field = 1;
    env.units_per_meter = 25;
    env.scratch_base = DX_SCRATCH;
    env.scratch_size = DX_SCRATCH_SIZE;
  }

  void WriteF32s(u32 address, std::initializer_list<float> values)
  {
    for (const float value : values)
    {
      memory.Write32(address, std::bit_cast<u32>(value));
      address += 4;
    }
  }

  float F32(u32 address) const { return std::bit_cast<float>(memory.Read32(address).value_or(0)); }

  ::testing::AssertionResult Load()
  {
    std::string source;
    File::ReadFileToString(File::GetSysDirectory() + VRPATCHES_DIR "/GXS/wide-culling.lua", source);
    if (!script.Load(source, env) || !script.Call(Hook::OnLoad, env))
      return ::testing::AssertionFailure() << script.Error();
    return ::testing::AssertionSuccess();
  }

  void Frame()
  {
    EXPECT_TRUE(script.Call(Hook::OnFrame, env)) << script.Error();
    ++env.field;
  }

  void SetSetting(const std::string& name, double value)
  {
    ASSERT_TRUE(script.SetSettingValue(*script.GetManifest().FindSetting(name), value));
  }

  u32 Mode() const { return memory.Read32(DX_MODE).value_or(99); }

  // The screen bounds the tests compare with: left, top, right, bottom.
  std::array<float, 4> Screen() const
  {
    return {F32(DX_SCREEN), F32(DX_SCREEN + 4), F32(DX_SCREEN + 8), F32(DX_SCREEN + 12)};
  }

  // The bounds that keep the directions with these tangents (left, right, down, up).
  static std::array<float, 4> ScreenFor(float left, float right, float down, float up)
  {
    // x = centre + factor * scale * x / z with factor -1: a tangent t = x / -z is centre + scale t.
    const float x1 = DX_OX + DX_SX * left, x2 = DX_OX + DX_SX * right;
    const float y1 = DX_OY + DX_SY * down, y2 = DX_OY + DX_SY * up;
    return {std::min(x1, x2), std::min(y1, y2), std::max(x1, x2), std::max(y1, y2)};
  }

  bool Warned(const std::string& text)
  {
    bool warned = false;
    for (const LogLine& line : script.TakeLog())
      warned |= line.level == 1 && line.text.find(text) != std::string::npos;
    return warned;
  }

  Memory memory;
  VRInputFrame input;
  ScriptEnvironment env;
  PatchScript script{"wide-culling"};
};

float TanDeg(float degrees)
{
  return std::tan(degrees * DEG);
}

void ExpectBounds(const std::array<float, 4>& actual, const std::array<float, 4>& expected)
{
  for (size_t i = 0; i < 4; ++i)
  {
    SCOPED_TRACE(i);
    EXPECT_NEAR(actual[i], expected[i], 0.05f);
  }
}
}  // namespace

// The transform jumps to the patch's routine, the draw-distance list is centred at the camera,
// and the former codes' words are the game's again; stopping restores the game's code.
TEST(SonicAdventureWideCullingPatch, HooksTheTransformAndRestores)
{
  SonicAdventureCulling cull;
  ASSERT_TRUE(cull.Load());
  EXPECT_EQ(cull.script.GetManifest().games, (std::vector<std::string>{"GXSE8P"}));
  const u32 word = cull.memory.Read32(DX_TRANSFORM).value_or(0);
  EXPECT_EQ(word & 0xFC000003, 0x48000000u);
  const u32 routine = DX_TRANSFORM + ((word & 0x03FFFFFC) | 0xFC000000);
  EXPECT_GE(routine, DX_SCRATCH);
  EXPECT_LT(routine, DX_SCRATCH + DX_SCRATCH_SIZE);
  for (const auto& w : DX_FORMER)
    EXPECT_EQ(cull.memory.Read32(w[0]).value_or(0), w[1]) << std::hex << w[0];
  for (const auto& w : DX_LIST)
    EXPECT_EQ(cull.memory.Read32(w[0]).value_or(0), w[2]) << std::hex << w[0];
  EXPECT_EQ(cull.F32(DX_DEPTH), -1.0f);
  EXPECT_EQ(cull.F32(DX_DEPTH + 4), -3000.0f);

  cull.Frame();
  EXPECT_EQ(cull.Mode(), 1u);
  ASSERT_TRUE(cull.script.Call(Hook::OnUnload, cull.env)) << cull.script.Error();
  EXPECT_EQ(cull.memory.Read32(DX_TRANSFORM).value_or(0), DX_TRANSFORM_ORIGINAL);
  for (const auto& w : DX_LIST)
    EXPECT_EQ(cull.memory.Read32(w[0]).value_or(0), w[1]) << std::hex << w[0];
  ExpectBounds(cull.Screen(), {0, 0, 639, 479});
  EXPECT_EQ(cull.Mode(), 0u);
}

// The test's frame is the head's (between the eyes), its apex half a meter behind the eyes, and the
// screen edges keep what both eyes show plus the extra angle; canted eyes widen the outer sides.
TEST(SonicAdventureWideCullingPatch, CullsForBothEyes)
{
  SonicAdventureCulling cull;
  ASSERT_TRUE(cull.Load());
  // The head turned 90 degrees to the right, 0.2 m right and 0.4 m behind the camera.
  const float s = std::sqrt(0.5f);
  cull.input.head_view = {true, {0.2f, 0.0f, 0.4f}, {0.0f, -s, 0.0f, s}};
  cull.Frame();
  EXPECT_EQ(cull.Mode(), 1u);
  // The rows: the head's right (+Z of the camera), up and back (-X: it looks along +X).
  const Mat33 rows = {0, 0, 1, 0, 1, 0, -1, 0, 0};
  for (u32 i = 0; i < 9; ++i)
    EXPECT_NEAR(cull.F32(DX_MATRIX + i * 4), rows[i], 1e-5f) << i;
  ExpectNear(std::array<float, 3>{cull.F32(DX_EYE), cull.F32(DX_EYE + 4), cull.F32(DX_EYE + 8)},
             {0.2f * 25 - 0.5f * 25, 0.0f, 0.4f * 25});
  // 61.5 degrees out and 53 up and down on each eye, plus 10.
  ExpectBounds(cull.Screen(), SonicAdventureCulling::ScreenFor(-TanDeg(71.5f), TanDeg(71.5f),
                                                               -TanDeg(63), TanDeg(63)));

  // The right eye turned 20 degrees right of the left (each 10 degrees outward): the frame is
  // between them (10 degrees right of the view pose, the left eye's), the sides open 10 more.
  const float s10 = std::sin(10 * DEG), c10 = std::cos(10 * DEG);
  cull.input.head_view = {true, {0.0f, 0.0f, 0.0f}, {0.0f, 0.0f, 0.0f, 1.0f}};
  cull.input.eyes[1].orientation = {0.0f, -s10, 0.0f, c10};
  cull.Frame();
  EXPECT_NEAR(cull.F32(DX_MATRIX), c10, 1e-4f);
  EXPECT_NEAR(cull.F32(DX_MATRIX + 8), s10, 1e-4f);
  const std::array<float, 4> screen = cull.Screen();
  EXPECT_NEAR(screen[0], DX_OX - DX_SX * TanDeg(81.5f), 0.5f);
  EXPECT_NEAR(screen[2], DX_OX + DX_SX * TanDeg(81.5f), 0.5f);

  // Not following the head: the game camera, the widest side on every side.
  cull.input.eyes[1].orientation = {0.0f, 0.0f, 0.0f, 1.0f};
  cull.SetSetting("follow_head", 0);
  cull.Frame();
  for (u32 i = 0; i < 9; ++i)
    EXPECT_NEAR(cull.F32(DX_MATRIX + i * 4), (i % 4 == 0) ? 1.0f : 0.0f, 1e-6f) << i;
  EXPECT_NEAR(cull.F32(DX_EYE + 8), 12.5f, 1e-4f);
  ExpectBounds(cull.Screen(), SonicAdventureCulling::ScreenFor(-TanDeg(71.5f), TanDeg(71.5f),
                                                               -TanDeg(71.5f), TanDeg(71.5f)));
}

TEST(SonicAdventureWideCullingPatch, Fallbacks)
{
  SonicAdventureCulling cull;
  ASSERT_TRUE(cull.Load());
  // No culling: every test keeps its draw.
  cull.SetSetting("mode", 1);
  cull.Frame();
  EXPECT_EQ(cull.Mode(), 2u);
  ExpectBounds(cull.Screen(), {0, 0, 639, 479});
  cull.SetSetting("mode", 0);

  // Before the headset reports its views: 65 degrees on each side.
  cull.input.eyes = {};
  cull.Frame();
  EXPECT_EQ(cull.Mode(), 1u);
  ExpectBounds(cull.Screen(),
               SonicAdventureCulling::ScreenFor(-TanDeg(65), TanDeg(65), -TanDeg(65), TanDeg(65)));

  // A headset that shows more than the test can keep on a side: no culling.
  cull.input.eyes[0] = {true, {-88 * DEG, 40 * DEG, 50 * DEG, -50 * DEG}, {0, 0, 0, 1}};
  cull.input.eyes[1] = {true, {-40 * DEG, 88 * DEG, 50 * DEG, -50 * DEG}, {0, 0, 0, 1}};
  cull.Frame();
  EXPECT_EQ(cull.Mode(), 2u);

  // No head pose: the game's own culling.
  cull.input.eyes[0].fov = {-60 * DEG, 40 * DEG, 50 * DEG, -50 * DEG};
  cull.input.eyes[1].fov = {-40 * DEG, 60 * DEG, 50 * DEG, -50 * DEG};
  cull.input.head_view.valid = false;
  cull.Frame();
  EXPECT_EQ(cull.Mode(), 0u);
  ExpectBounds(cull.Screen(), {0, 0, 639, 479});
}

TEST(SonicAdventureWideCullingPatch, RefusesOtherCode)
{
  SonicAdventureCulling cull;
  cull.memory.Write32(0x804DB1B8, 0x60000000);
  ASSERT_TRUE(cull.Load());
  cull.Frame();
  EXPECT_EQ(cull.memory.Read32(DX_TRANSFORM).value_or(0), DX_TRANSFORM_ORIGINAL);
  EXPECT_TRUE(cull.Warned("not installed"));
}

// A former no-culling code still on writes its words again: the patch puts the game's back and
// says to turn the code off.
TEST(SonicAdventureWideCullingPatch, WarnsAboutAFormerCodeStillOn)
{
  SonicAdventureCulling cull;
  ASSERT_TRUE(cull.Load());
  cull.script.TakeLog();
  for (int check = 0; check < 2; ++check)
  {
    cull.memory.Write32(DX_FORMER[0][0], DX_FORMER[0][2]);
    cull.env.field = 60 * (check + 1);
    cull.Frame();
    EXPECT_EQ(cull.memory.Read32(DX_FORMER[0][0]).value_or(0), DX_FORMER[0][1]);
  }
  EXPECT_TRUE(cull.Warned("turn them off"));
}

// ---- Sonic Heroes: wide culling (Data/Sys/VRPatches/G9S/wide-culling.lua) ----

namespace
{
constexpr u32 HC_HOOK = 0x8019CA04;
constexpr u32 HC_HOOK_ORIGINAL = 0x4BFFEFF9;  // bl 8019B9FC, the frustum builder
constexpr u32 HC_SCRATCH = 0x80002D30;
constexpr u32 HC_SCRATCH_SIZE = 0x2C0;
constexpr u32 HC_ARMED = HC_SCRATCH;
constexpr u32 HC_PLANES = HC_SCRATCH + 0x10;
constexpr u32 HC_CORNERS = HC_SCRATCH + 0x70;
constexpr u32 HC_GAME_CAMERA = 0x803ECD24;
constexpr u32 HC_CAMERA = 0x80E311C0;

using Vec3 = std::array<float, 3>;

// A frustum in the world: the planes (normal, distance) and corners the routine writes into the
// camera.
struct WorldFrustum
{
  std::array<std::array<float, 4>, 6> planes;
  std::array<Vec3, 8> corners;
};

// RenderWare's frame of a camera whose GX view is `view`: its rows right, up, at and position
// (right points to the screen's left, the camera looks along at).
struct CameraFrame
{
  Vec3 right, up, at, position;
};

CameraFrame FrameOf(const Mtx34& view)
{
  const Mtx34 w = *VR::CameraAnchorMath::Invert(view);
  return {{-w[0], -w[4], -w[8]}, {w[1], w[5], w[9]}, {-w[2], -w[6], -w[10]}, {w[3], w[7], w[11]}};
}

// Sonic Heroes' code around the hook, its game camera (far plane 10000) and the PSVR2's eyes.
struct HeroesCulling
{
  HeroesCulling()
  {
    constexpr std::array<std::array<u32, 2>, 8> code = {{{0x8019C9F4, 0x2C000001},
                                                         {0x8019C9FC, 0x4BFFF7E5},
                                                         {0x8019CA00, 0x7FE3FB78},
                                                         {0x8019CA08, 0x48000010},
                                                         {0x8019CA24, 0x4BFFD475},
                                                         {0x8019B9FC, 0x9421FF70},
                                                         {0x8019BA50, 0x80A30004},
                                                         {0x8019BCAC, 0x907E0094}}};
    for (const auto& word : code)
      memory.Write32(word[0], word[1]);
    memory.Write32(HC_HOOK, HC_HOOK_ORIGINAL);
    memory.Write32(HC_GAME_CAMERA, HC_CAMERA);
    memory.Write32(HC_CAMERA + 0x84, std::bit_cast<u32>(10000.0f));
    constexpr float RAD = 0.01745329252f;
    input.eyes[0] = {true, {-61.5f * RAD, 43.4f * RAD, 53.0f * RAD, -53.0f * RAD}, {0, 0, 0, 1}};
    input.eyes[1] = {true, {-43.4f * RAD, 61.5f * RAD, 53.0f * RAD, -53.0f * RAD}, {0, 0, 0, 1}};
    input.head_view = {true, {0.0f, 0.0f, 0.0f}, {0.0f, 0.0f, 0.0f, 1.0f}};
    input.view_units_per_meter = 10.0f;
    env.memory = &memory;
    env.input = &input;
    env.game_id = "G9SE8P";
    env.field = 1;
    env.units_per_meter = 50;
    env.scratch_base = HC_SCRATCH;
    env.scratch_size = HC_SCRATCH_SIZE;
  }

  ::testing::AssertionResult Load()
  {
    std::string source;
    File::ReadFileToString(File::GetSysDirectory() + VRPATCHES_DIR "/G9S/wide-culling.lua", source);
    if (!script.Load(source, env) || !script.Call(Hook::OnLoad, env))
      return ::testing::AssertionFailure() << script.Error();
    return ::testing::AssertionSuccess();
  }

  void Frame()
  {
    EXPECT_TRUE(script.Call(Hook::OnFrame, env)) << script.Error();
    ++env.field;
  }

  void SetSetting(const std::string& name, double value)
  {
    ASSERT_TRUE(script.SetSettingValue(*script.GetManifest().FindSetting(name), value));
  }

  float F32(u32 address) const { return std::bit_cast<float>(memory.Read32(address).value_or(0)); }

  u32 Armed() const { return memory.Read32(HC_ARMED).value_or(99); }

  // What the routine writes into the camera when the game builds its frustum from `frame`: the
  // patch's planes and corners turned by the frame.
  WorldFrustum Turned(const CameraFrame& frame) const
  {
    const auto turn = [&](u32 address, bool point) {
      const float x = F32(address), y = F32(address + 4), z = F32(address + 8);
      Vec3 v;
      for (u32 i = 0; i < 3; ++i)
      {
        v[i] = x * frame.right[i] + y * frame.up[i] + z * frame.at[i] +
               (point ? frame.position[i] : 0.0f);
      }
      return v;
    };
    WorldFrustum world;
    for (u32 i = 0; i < 6; ++i)
    {
      const Vec3 n = turn(HC_PLANES + i * 16, false);
      const float distance = F32(HC_PLANES + i * 16 + 12) + n[0] * frame.position[0] +
                             n[1] * frame.position[1] + n[2] * frame.position[2];
      world.planes[i] = {n[0], n[1], n[2], distance};
    }
    for (u32 i = 0; i < 8; ++i)
      world.corners[i] = turn(HC_CORNERS + i * 12, true);
    return world;
  }

  bool Warned(const std::string& text)
  {
    bool warned = false;
    for (const LogLine& line : script.TakeLog())
      warned |= line.level == 1 && line.text.find(text) != std::string::npos;
    return warned;
  }

  Memory memory;
  VRInputFrame input;
  ScriptEnvironment env;
  PatchScript script{"wide-culling"};
};

Vec3 Normal(const std::array<float, 4>& plane)
{
  return {plane[0], plane[1], plane[2]};
}

Vec3 Mix(float a, const Vec3& u, float b, const Vec3& v)
{
  return {a * u[0] + b * v[0], a * u[1] + b * v[1], a * u[2] + b * v[2]};
}

Vec3 Column(const Mtx34& m, u32 c)
{
  return {m[c], m[4 + c], m[8 + c]};
}
}  // namespace

// The builder's call goes to the patch's routine in the scratch memory, and comes back when the
// patch stops.
TEST(HeroesWideCullingPatch, HooksTheFrustumAndRestores)
{
  HeroesCulling cull;
  ASSERT_TRUE(cull.Load());
  EXPECT_EQ(cull.script.GetManifest().games, (std::vector<std::string>{"G9SE8P"}));
  const u32 word = cull.memory.Read32(HC_HOOK).value_or(0);
  EXPECT_EQ(word & 0xFC000003, 0x48000001u);
  const u32 routine = HC_HOOK + ((word & 0x03FFFFFC) | 0xFC000000);
  EXPECT_GE(routine, HC_SCRATCH);
  EXPECT_LT(routine, HC_SCRATCH + HC_SCRATCH_SIZE);
  cull.Frame();
  EXPECT_EQ(cull.Armed(), 1u);
  ASSERT_TRUE(cull.script.Call(Hook::OnUnload, cull.env)) << cull.script.Error();
  EXPECT_EQ(cull.memory.Read32(HC_HOOK).value_or(0), HC_HOOK_ORIGINAL);
  EXPECT_EQ(cull.Armed(), 0u);
}

// Turned by whatever frame the game builds the frustum from, the patch's frustum is at the
// headset's eyes relative to that view: the far plane looks where the eyes look, the sides open to
// what both eyes show plus 10 degrees, the apex half a meter behind the eyes.
TEST(HeroesWideCullingPatch, FrustumAtTheEyesOfWhicheverView)
{
  HeroesCulling cull;
  ASSERT_TRUE(cull.Load());
  // The head turned 90 degrees to the right, 0.2 m right and 0.5 m ahead of the camera, at 10
  // units per meter.
  const float s = std::sqrt(0.5f);
  cull.input.head_view = {true, {0.2f, 0.0f, -0.5f}, {0.0f, -s, 0.0f, s}};
  cull.Frame();
  EXPECT_EQ(cull.Armed(), 1u);
  // The same frustum turned by two views: the level camera's and another (a cutscene's).
  const Mtx34 cutscene = Make(RotY(150), {4000, -20, 7000});
  for (const Mtx34& view : {VIEW, cutscene})
  {
    const Mtx34 to_world = *VR::CameraAnchorMath::Invert(view);
    const WorldFrustum world = cull.Turned(FrameOf(view));
    // Turned right: the eyes look along the view's right (+X), their right is its back (+Z).
    const Vec3 forward = Column(to_world, 0);
    const Vec3 back = Mix(-1, forward, 0, forward);
    const Vec3 right = Column(to_world, 2);
    const Vec3 up = Column(to_world, 1);
    const Vec3 apex =
        Along(VR::CameraAnchorMath::TransformPoint(to_world, {2.0f, 0.0f, -5.0f}), back, 5);
    ExpectNear(Normal(world.planes[0]), forward);
    EXPECT_NEAR(world.planes[0][3], Dot3(forward, apex) + 10000, 0.5f);
    ExpectNear(Normal(world.planes[1]), back);
    EXPECT_NEAR(world.planes[1][3], Dot3(back, apex), 0.05f);
    // 61.5 degrees out on each eye and 53 up and down, plus 10.
    const Vec3 right_normal = Mix(std::cos(71.5f * DEG), right, std::sin(71.5f * DEG), back);
    ExpectNear(Normal(world.planes[2]), right_normal);
    EXPECT_NEAR(world.planes[2][3], Dot3(right_normal, apex), 0.05f);
    ExpectNear(Normal(world.planes[3]), Mix(std::cos(63 * DEG), up, std::sin(63 * DEG), back));
    ExpectNear(Normal(world.planes[4]),
               Mix(-std::cos(71.5f * DEG), right, std::sin(71.5f * DEG), back));
    ExpectNear(Normal(world.planes[5]), Mix(-std::cos(63 * DEG), up, std::sin(63 * DEG), back));
    // The corners: four at the apex, four where the far plane meets the sides.
    ExpectNear(world.corners[0], apex);
    for (u32 i = 4; i < 8; ++i)
    {
      SCOPED_TRACE(i);
      EXPECT_NEAR(Dot3(forward, world.corners[i]), world.planes[0][3], 0.5f);
      const u32 side = Dot3(right, world.corners[i]) > Dot3(right, apex) ? 2 : 4;
      EXPECT_NEAR(Dot3(Normal(world.planes[side]), world.corners[i]), world.planes[side][3], 1.0f);
    }
  }

  // Not following the head: around the game camera, its widest side on every side.
  cull.SetSetting("follow_head", 0);
  cull.Frame();
  const Mtx34 to_world = *VR::CameraAnchorMath::Invert(VIEW);
  const Vec3 camera_back = Column(to_world, 2);
  const WorldFrustum world = cull.Turned(FrameOf(VIEW));
  ExpectNear(Normal(world.planes[1]), camera_back);
  EXPECT_NEAR(world.planes[1][3], Dot3(camera_back, Along(Column(to_world, 3), camera_back, 5)),
              0.05f);
  ExpectNear(Normal(world.planes[3]),
             Mix(std::cos(71.5f * DEG), Column(to_world, 1), std::sin(71.5f * DEG), camera_back));

  // The game's far plane, from its camera: the far plane is that far ahead of the near one.
  cull.memory.Write32(HC_CAMERA + 0x84, std::bit_cast<u32>(30000.0f));
  cull.Frame();
  const WorldFrustum farther = cull.Turned(FrameOf(VIEW));
  EXPECT_NEAR(farther.planes[0][3] + farther.planes[1][3], 30000.0f, 0.5f);
}

TEST(HeroesWideCullingPatch, Fallbacks)
{
  HeroesCulling cull;
  ASSERT_TRUE(cull.Load());
  const CameraFrame frame = FrameOf(VIEW);
  const auto keeps_everything = [&] {
    const WorldFrustum world = cull.Turned(frame);
    for (u32 i = 0; i < 6; ++i)
      EXPECT_GT(world.planes[i][3], 1e29f) << i;
    // The corners' bounding box holds the whole level.
    for (u32 axis = 0; axis < 3; ++axis)
    {
      float low = 1e30f, high = -1e30f;
      for (const Vec3& corner : world.corners)
      {
        low = std::min(low, corner[axis]);
        high = std::max(high, corner[axis]);
      }
      EXPECT_LT(low, -9e6f) << axis;
      EXPECT_GT(high, 9e6f) << axis;
    }
  };
  // No culling: nothing is ever outside a plane.
  cull.SetSetting("mode", 1);
  cull.Frame();
  EXPECT_EQ(cull.Armed(), 1u);
  keeps_everything();
  cull.SetSetting("mode", 0);

  // Before the headset reports its views: 65 degrees on each side.
  cull.input.eyes = {};
  cull.Frame();
  EXPECT_EQ(cull.Armed(), 1u);
  const Mtx34 to_world = *VR::CameraAnchorMath::Invert(VIEW);
  ExpectNear(Normal(cull.Turned(frame).planes[2]),
             Mix(std::cos(65 * DEG), Column(to_world, 0), std::sin(65 * DEG), Column(to_world, 2)));

  // A headset that shows more than the frustum can keep on a side: no culling.
  cull.input.eyes[0] = {true, {-88 * DEG, 40 * DEG, 50 * DEG, -50 * DEG}, {0, 0, 0, 1}};
  cull.input.eyes[1] = {true, {-40 * DEG, 88 * DEG, 50 * DEG, -50 * DEG}, {0, 0, 0, 1}};
  cull.Frame();
  EXPECT_EQ(cull.Armed(), 1u);
  keeps_everything();

  // No head pose: the game's own frustum.
  cull.input.eyes[0].fov = {-60 * DEG, 40 * DEG, 50 * DEG, -50 * DEG};
  cull.input.eyes[1].fov = {-40 * DEG, 60 * DEG, 50 * DEG, -50 * DEG};
  cull.input.head_view.valid = false;
  cull.Frame();
  EXPECT_EQ(cull.Armed(), 0u);
}

TEST(HeroesWideCullingPatch, RefusesOtherCode)
{
  HeroesCulling cull;
  cull.memory.Write32(0x8019BA50, 0x60000000);
  ASSERT_TRUE(cull.Load());
  cull.Frame();
  EXPECT_EQ(cull.memory.Read32(HC_HOOK).value_or(0), HC_HOOK_ORIGINAL);
  EXPECT_TRUE(cull.Warned("not installed"));
}

// ---- Sonic Adventure 2: Battle: wide culling (Data/Sys/VRPatches/GSN/wide-culling.lua) ----

namespace
{
// Where the allocator puts a 0x200-byte block (below 0x80002FF8, as in the game).
constexpr u32 S2_SCRATCH = 0x80002DF0;
constexpr u32 S2_SCRATCH_SIZE = 0x200;
constexpr u32 S2_MODE = S2_SCRATCH;
constexpr u32 S2_MATRIX = S2_SCRATCH + 0x04;
constexpr u32 S2_EYE = S2_SCRATCH + 0x28;
constexpr u32 S2_MAP = S2_SCRATCH + 0x34;
constexpr u32 S2_TURN = S2_SCRATCH + 0x50;
constexpr u32 S2_DIRECTION = S2_SCRATCH + 0x54;
constexpr u32 S2_ANGLE = S2_SCRATCH + 0x60;
constexpr u32 S2_ROUTINE = S2_SCRATCH + 0x70;
// The four tests' hooks and the game's words there, then the object test's two.
constexpr std::array<std::array<u32, 2>, 6> S2_HOOKS = {{{0x80032998, 0xC0010024},
                                                         {0x80032868, 0xC0010020},
                                                         {0x80121954, 0xC0010018},
                                                         {0x80121A70, 0xC0010018},
                                                         {0x8002B9D4, 0x38610028},
                                                         {0x8002B9E4, 0x2C03238E}}};
// Far, near, right, left, bottom and top edges, the projection scales.
constexpr float S2_FAR = 100000.0f, S2_NEAR = 1.0f, S2_RIGHT = 319.0f, S2_LEFT = -320.0f,
                S2_BOTTOM = 239.0f, S2_TOP = -240.0f, S2_KX = 457.0593f, S2_KY = -457.0593f;
// The active camera: its index (r13-0x77F0), the camera array and the camera itself.
constexpr u32 S2_CAMERA_INDEX = 0x803ADAD0, S2_CAMERAS = 0x80175378, S2_CAMERA = 0x801FF5B8;
// The object test's angle (65536 a turn): the game's 50 degrees, and "every object".
constexpr u32 S2_GAME_ANGLE = 9102, S2_EVERY_ANGLE = 0x10000;

// Sonic Adventure 2: Battle's code around the culling tests, and the PSVR2's eyes.
struct SonicAdventure2Culling
{
  SonicAdventure2Culling()
  {
    constexpr std::array<std::array<u32, 2>, 25> code = {
        {{0x80032984, 0x480E2589}, {0x8003299C, 0x3C608035}, {0x800329A0, 0x388378C0},
         {0x80032990, 0xC0010024}, {0x80032994, 0xD01F0000}, {0x80032854, 0x480E2751},
         {0x8003286C, 0x3C608035}, {0x80032870, 0x388378C0}, {0x80032860, 0xC0010020},
         {0x80032864, 0xD01F0000}, {0x80030938, 0x48002025}, {0x8012194C, 0x4BFF35C1},
         {0x80121950, 0xC07F0014}, {0x80121960, 0x3C608035}, {0x80121964, 0x388378C0},
         {0x80121A68, 0x4BFF34A5}, {0x80121A6C, 0xC07F0020}, {0x80121A7C, 0x3C608035},
         {0x80121A80, 0x388378C0}, {0x8002B95C, 0x3C808017}, {0x8002B974, 0x3BE45378},
         {0x8002B980, 0x800D8810}, {0x8002B9D0, 0x480EA355}, {0x8002B9E0, 0x4BFFFDE5},
         {0x8002B9E8, 0x4080000C}}};
    for (const auto& word : code)
      memory.Write32(word[0], word[1]);
    for (const auto& hook : S2_HOOKS)
      memory.Write32(hook[0], hook[1]);
    WriteF32s(0x803578C0, {S2_FAR, S2_NEAR, S2_RIGHT, S2_LEFT, S2_BOTTOM, S2_TOP});
    WriteF32s(0x803578E8, {S2_KX, S2_KY});
    // The camera looks down the world's -Z (the vector to the point it looks at).
    memory.Write32(S2_CAMERA_INDEX, 0);
    memory.Write32(S2_CAMERAS, S2_CAMERA);
    WriteF32s(S2_CAMERA + 0x18, {0.0f, 0.0f, -58.7f});
    input.eyes[0] = {true, {-61.5f * DEG, 43.4f * DEG, 53.0f * DEG, -53.0f * DEG}, {0, 0, 0, 1}};
    input.eyes[1] = {true, {-43.4f * DEG, 61.5f * DEG, 53.0f * DEG, -53.0f * DEG}, {0, 0, 0, 1}};
    input.head_view = {true, {0.0f, 0.0f, 0.0f}, {0.0f, 0.0f, 0.0f, 1.0f}};
    input.view_units_per_meter = 40.0f;
    env.memory = &memory;
    env.input = &input;
    env.game_id = "GSNE8P";
    env.field = 1;
    env.units_per_meter = 40;
    env.scratch_base = S2_SCRATCH;
    env.scratch_size = S2_SCRATCH_SIZE;
  }

  void WriteF32s(u32 address, std::initializer_list<float> values)
  {
    for (const float value : values)
    {
      memory.Write32(address, std::bit_cast<u32>(value));
      address += 4;
    }
  }

  float F32(u32 address) const { return std::bit_cast<float>(memory.Read32(address).value_or(0)); }

  ::testing::AssertionResult Load()
  {
    std::string source;
    File::ReadFileToString(File::GetSysDirectory() + VRPATCHES_DIR "/GSN/wide-culling.lua", source);
    if (!script.Load(source, env) || !script.Call(Hook::OnLoad, env))
      return ::testing::AssertionFailure() << script.Error();
    return ::testing::AssertionSuccess();
  }

  void Frame()
  {
    EXPECT_TRUE(script.Call(Hook::OnFrame, env)) << script.Error();
    ++env.field;
  }

  void SetSetting(const std::string& name, double value)
  {
    ASSERT_TRUE(script.SetSettingValue(*script.GetManifest().FindSetting(name), value));
  }

  u32 Mode() const { return memory.Read32(S2_MODE).value_or(99); }

  // Whether the game's test culls a sphere (view space, game units) after the patch's routine:
  // a copy of the routine's arithmetic, then the test's compares (8003295C).
  bool Culls(std::array<float, 3> p, float r) const
  {
    const u32 mode = Mode();
    if (mode == 2)
    {
      p = {0.0f, 0.0f, -2.0f};
    }
    else if (mode == 1)
    {
      const float d[3] = {p[0] - F32(S2_EYE), p[1] - F32(S2_EYE + 4), p[2] - F32(S2_EYE + 8)};
      float q[3];
      for (u32 row = 0; row < 3; ++row)
      {
        q[row] = F32(S2_MATRIX + row * 12) * d[0] + F32(S2_MATRIX + row * 12 + 4) * d[1] +
                 F32(S2_MATRIX + row * 12 + 8) * d[2];
      }
      p = {F32(S2_MAP) * q[0] + F32(S2_MAP + 4) * -q[2],
           F32(S2_MAP + 8) * q[1] + F32(S2_MAP + 12) * -q[2], q[2]};
    }
    const float ahead = -p[2] + r;
    if (ahead <= S2_NEAR || -p[2] - r > S2_FAR)
      return true;
    if (S2_KX * (p[0] - r) > S2_RIGHT * ahead || S2_KX * (p[0] + r) < S2_LEFT * ahead)
      return true;
    return S2_KY * (p[1] + r) > S2_BOTTOM * ahead || S2_KY * (p[1] - r) < S2_TOP * ahead;
  }

  // Whether the game's object test (8002B958) keeps an object in this direction from the camera
  // (world, any length), leaving out its rule for near objects: the angle between it and the
  // camera's direction (the head's, with TURN set), 65536 a turn, under ANGLE.
  bool KeepsObject(std::array<float, 3> d) const
  {
    std::array<float, 3> axis = {F32(S2_CAMERA + 0x18), F32(S2_CAMERA + 0x1C),
                                 F32(S2_CAMERA + 0x20)};
    if (memory.Read32(S2_TURN).value_or(0) != 0)
      axis = {F32(S2_DIRECTION), F32(S2_DIRECTION + 4), F32(S2_DIRECTION + 8)};
    const auto length = [](const std::array<float, 3>& v) {
      return std::sqrt(v[0] * v[0] + v[1] * v[1] + v[2] * v[2]);
    };
    const float cosine =
        (d[0] * axis[0] + d[1] * axis[1] + d[2] * axis[2]) / (length(d) * length(axis));
    const float angle = std::acos(std::clamp(cosine, -1.0f, 1.0f)) / DEG / 360.0f * 65536.0f;
    return angle < static_cast<float>(static_cast<s32>(memory.Read32(S2_ANGLE).value_or(0)));
  }

  // The routine's float registers: f1-f3 must keep their values (the model tests hold the radius
  // in f3 when their hook runs). Every lfs/lfsu/stfs and single-precision or fneg instruction:
  // the address of the first one that names f1-f3, else 0.
  u32 RoutineTouchesF1ToF3() const
  {
    for (u32 address = S2_ROUTINE; address < S2_SCRATCH + S2_SCRATCH_SIZE; address += 4)
    {
      const u32 word = memory.Read32(address).value_or(0);
      const u32 opcode = word >> 26;
      const u32 d = (word >> 21) & 31, a = (word >> 16) & 31, b = (word >> 11) & 31,
                c = (word >> 6) & 31;
      const auto low = [](u32 f) { return f >= 1 && f <= 3; };
      if ((opcode == 48 || opcode == 49 || opcode == 52) && low(d))
        return address;
      // Opcode 59 and 63's A-form instructions (extended opcode 18-31 in bits 26-30) name frA,
      // frB and frC; 63's X-form ones (fneg, fmr...) only frD and frB.
      const bool a_form = opcode == 59 || (opcode == 63 && ((word >> 1) & 31) >= 18);
      if ((opcode == 59 || opcode == 63) && (low(d) || low(b) || (a_form && (low(a) || low(c)))))
      {
        return address;
      }
    }
    return 0;
  }

  bool Warned(const std::string& text)
  {
    bool warned = false;
    for (const LogLine& line : script.TakeLog())
      warned |= line.level == 1 && line.text.find(text) != std::string::npos;
    return warned;
  }

  Memory memory;
  VRInputFrame input;
  ScriptEnvironment env;
  PatchScript script{"wide-culling"};
};

// A bl from a hook into the scratch block.
u32 BranchTarget(u32 from, u32 word)
{
  return from + ((word & 0x03FFFFFC) | ((word & 0x02000000) ? 0xFC000000 : 0));
}
}  // namespace

// The four tests and the object test branch to the routine; stopping restores the game's code.
TEST(SonicAdventure2WideCullingPatch, HooksTheTestsAndRestores)
{
  SonicAdventure2Culling cull;
  ASSERT_TRUE(cull.Load());
  EXPECT_EQ(cull.script.GetManifest().games, (std::vector<std::string>{"GSNE8P"}));
  // Before the first field: the game's own angle for objects.
  EXPECT_EQ(cull.memory.Read32(S2_ANGLE).value_or(0), S2_GAME_ANGLE);
  EXPECT_EQ(cull.memory.Read32(S2_TURN).value_or(99), 0u);
  for (const auto& hook : S2_HOOKS)
  {
    const u32 word = cull.memory.Read32(hook[0]).value_or(0);
    EXPECT_EQ(word & 0xFC000003, 0x48000001u) << std::hex << hook[0];
    const u32 target = BranchTarget(hook[0], word);
    EXPECT_GE(target, S2_SCRATCH);
    EXPECT_LT(target, S2_SCRATCH + S2_SCRATCH_SIZE);
  }
  EXPECT_EQ(cull.RoutineTouchesF1ToF3(), 0u) << std::hex << cull.RoutineTouchesF1ToF3();
  cull.Frame();
  EXPECT_EQ(cull.Mode(), 1u);
  ASSERT_TRUE(cull.script.Call(Hook::OnUnload, cull.env)) << cull.script.Error();
  for (const auto& hook : S2_HOOKS)
    EXPECT_EQ(cull.memory.Read32(hook[0]).value_or(0), hook[1]) << std::hex << hook[0];
  EXPECT_EQ(cull.Mode(), 0u);
  EXPECT_EQ(cull.memory.Read32(S2_ANGLE).value_or(0), S2_GAME_ANGLE);
  EXPECT_EQ(cull.memory.Read32(S2_TURN).value_or(99), 0u);
}

// Enemies and objects: kept within the cone that holds what both eyes show plus the extra angle,
// around the head's direction in the world.
TEST(SonicAdventure2WideCullingPatch, KeepsObjectsAroundTheHead)
{
  SonicAdventure2Culling cull;
  ASSERT_TRUE(cull.Load());
  // The game's own test: 50 degrees around the camera.
  EXPECT_TRUE(cull.KeepsObject({TanDeg(49), 0, -1}));
  EXPECT_FALSE(cull.KeepsObject({TanDeg(51), 0, -1}));

  // Looking ahead: the corner of the eyes' 61.5 degrees out and 53 up and down, plus 10 each:
  // atan(sqrt(tan(71.5)^2 + tan(63)^2)) = 74.4 degrees.
  cull.Frame();
  EXPECT_EQ(cull.memory.Read32(S2_TURN).value_or(0), 1u);
  ExpectNear(std::array<float, 3>{cull.F32(S2_DIRECTION), cull.F32(S2_DIRECTION + 4),
                                  cull.F32(S2_DIRECTION + 8)},
             {0.0f, 0.0f, -1.0f});
  const float cone = std::atan(std::hypot(TanDeg(71.5f), TanDeg(63.0f))) / DEG;
  EXPECT_NEAR(static_cast<float>(cull.memory.Read32(S2_ANGLE).value_or(0)), cone / 360 * 65536,
              2.0f);
  EXPECT_TRUE(cull.KeepsObject({TanDeg(cone - 1), 0, -1}));
  EXPECT_FALSE(cull.KeepsObject({TanDeg(cone + 1), 0, -1}));

  // The head turned 90 degrees to the right: the object on the camera's right is kept, the one
  // ahead of the camera and the one behind it are not.
  const float s = std::sqrt(0.5f);
  cull.input.head_view = {true, {0.0f, 0.0f, 0.0f}, {0.0f, -s, 0.0f, s}};
  cull.Frame();
  ExpectNear(std::array<float, 3>{cull.F32(S2_DIRECTION), cull.F32(S2_DIRECTION + 4),
                                  cull.F32(S2_DIRECTION + 8)},
             {1.0f, 0.0f, 0.0f});
  EXPECT_TRUE(cull.KeepsObject({1, 0, 0}));
  EXPECT_FALSE(cull.KeepsObject({0, 0, -1}));
  EXPECT_FALSE(cull.KeepsObject({0, 0, 1}));

  // The camera looking down the world's +X and pitched down 30 degrees, the head still turned
  // right: the head looks down the world's +Z (the camera's right, level).
  cull.WriteF32s(S2_CAMERA + 0x18, {50.0f * std::cos(30 * DEG), -50.0f * std::sin(30 * DEG), 0});
  cull.Frame();
  ExpectNear(std::array<float, 3>{cull.F32(S2_DIRECTION), cull.F32(S2_DIRECTION + 4),
                                  cull.F32(S2_DIRECTION + 8)},
             {0.0f, 0.0f, 1.0f});
  // The head looking ahead again: the camera's direction.
  cull.input.head_view = {true, {0.0f, 0.0f, 0.0f}, {0.0f, 0.0f, 0.0f, 1.0f}};
  cull.Frame();
  ExpectNear(std::array<float, 3>{cull.F32(S2_DIRECTION), cull.F32(S2_DIRECTION + 4),
                                  cull.F32(S2_DIRECTION + 8)},
             {std::cos(30 * DEG), -std::sin(30 * DEG), 0.0f});

  // Not following the head: around the game camera, the widest side on every side.
  cull.SetSetting("follow_head", 0);
  cull.Frame();
  EXPECT_EQ(cull.memory.Read32(S2_TURN).value_or(99), 0u);
  const float widest = std::atan(std::sqrt(2.0f) * TanDeg(71.5f)) / DEG;
  EXPECT_NEAR(static_cast<float>(cull.memory.Read32(S2_ANGLE).value_or(0)), widest / 360 * 65536,
              2.0f);
}

TEST(SonicAdventure2WideCullingPatch, ObjectFallbacks)
{
  SonicAdventure2Culling cull;
  ASSERT_TRUE(cull.Load());
  // No culling: every object.
  cull.SetSetting("mode", 1);
  cull.Frame();
  EXPECT_EQ(cull.memory.Read32(S2_ANGLE).value_or(0), S2_EVERY_ANGLE);
  EXPECT_EQ(cull.memory.Read32(S2_TURN).value_or(99), 0u);
  EXPECT_TRUE(cull.KeepsObject({0, 0, 1}));
  cull.SetSetting("mode", 0);

  // A camera that cannot be read while following the head: every object.
  cull.memory.Write32(S2_CAMERAS, 0);
  cull.Frame();
  EXPECT_EQ(cull.memory.Read32(S2_ANGLE).value_or(0), S2_EVERY_ANGLE);
  EXPECT_EQ(cull.memory.Read32(S2_TURN).value_or(99), 0u);
  cull.memory.Write32(S2_CAMERAS, S2_CAMERA);

  // A camera looking straight down: every object (no level frame to turn the head in).
  cull.WriteF32s(S2_CAMERA + 0x18, {0, -50, 0});
  cull.Frame();
  EXPECT_EQ(cull.memory.Read32(S2_ANGLE).value_or(0), S2_EVERY_ANGLE);
  cull.WriteF32s(S2_CAMERA + 0x18, {0, 0, -58.7f});

  // No head pose: the game's own test.
  cull.input.head_view.valid = false;
  cull.Frame();
  EXPECT_EQ(cull.memory.Read32(S2_ANGLE).value_or(0), S2_GAME_ANGLE);
  EXPECT_EQ(cull.memory.Read32(S2_TURN).value_or(99), 0u);
}

// The game's test culls for the head: turned right, a chunk on the camera's right is kept and one
// straight ahead of the camera is not; looking ahead, what both eyes show plus the extra angle.
TEST(SonicAdventure2WideCullingPatch, CullsForTheHead)
{
  SonicAdventure2Culling cull;
  ASSERT_TRUE(cull.Load());
  // The game's own culling (before the first field): 35 degrees on each side.
  EXPECT_FALSE(cull.Culls({0, 0, -100}, 1));
  EXPECT_TRUE(cull.Culls({100, 0, -50}, 1));
  EXPECT_TRUE(cull.Culls({100, 0, 0}, 1));

  // Looking ahead: the eyes' 61.5 degrees out plus 10, 53 up and down plus 10, from the apex
  // half a meter (20 units) behind the eyes.
  cull.Frame();
  EXPECT_EQ(cull.Mode(), 1u);
  EXPECT_FALSE(cull.Culls({100, 0, -50}, 1));
  EXPECT_FALSE(cull.Culls({TanDeg(70) * 100, 0, -80}, 0));
  EXPECT_TRUE(cull.Culls({TanDeg(73) * 100, 0, -80}, 0));
  EXPECT_FALSE(cull.Culls({-TanDeg(70) * 100, 0, -80}, 0));
  EXPECT_TRUE(cull.Culls({-TanDeg(73) * 100, 0, -80}, 0));
  EXPECT_FALSE(cull.Culls({0, TanDeg(62) * 100, -80}, 0));
  EXPECT_TRUE(cull.Culls({0, TanDeg(64) * 100, -80}, 0));
  EXPECT_FALSE(cull.Culls({0, -TanDeg(62) * 100, -80}, 0));
  EXPECT_TRUE(cull.Culls({0, -TanDeg(64) * 100, -80}, 0));
  // Behind the camera: culled (the apex is half a meter behind the eyes).
  EXPECT_TRUE(cull.Culls({0, 0, 100}, 1));

  // The head turned 90 degrees to the right.
  const float s = std::sqrt(0.5f);
  cull.input.head_view = {true, {0.0f, 0.0f, 0.0f}, {0.0f, -s, 0.0f, s}};
  cull.Frame();
  EXPECT_FALSE(cull.Culls({100, 0, 0}, 1));
  EXPECT_FALSE(cull.Culls({100, 0, -50}, 1));
  EXPECT_TRUE(cull.Culls({0, 0, -100}, 1));
  EXPECT_TRUE(cull.Culls({-100, 0, 0}, 1));
  // Its apex half a meter behind the eyes: -X of the camera.
  ExpectNear(std::array<float, 3>{cull.F32(S2_EYE), cull.F32(S2_EYE + 4), cull.F32(S2_EYE + 8)},
             {-0.5f * 40, 0.0f, 0.0f});

  // Not following the head: around the game camera, the widest side on every side.
  cull.SetSetting("follow_head", 0);
  cull.Frame();
  EXPECT_FALSE(cull.Culls({0, 0, -100}, 1));
  EXPECT_TRUE(cull.Culls({100, 0, 0}, 1));
  EXPECT_FALSE(cull.Culls({0, TanDeg(70) * 100, -80}, 0));
}

TEST(SonicAdventure2WideCullingPatch, Fallbacks)
{
  SonicAdventure2Culling cull;
  ASSERT_TRUE(cull.Load());
  // No culling: every test keeps its draw.
  cull.SetSetting("mode", 1);
  cull.Frame();
  EXPECT_EQ(cull.Mode(), 2u);
  EXPECT_FALSE(cull.Culls({0, 0, 100}, 1));
  cull.SetSetting("mode", 0);

  // Before the headset reports its views: 65 degrees on each side.
  cull.input.eyes = {};
  cull.Frame();
  EXPECT_EQ(cull.Mode(), 1u);
  EXPECT_FALSE(cull.Culls({TanDeg(64) * 100, 0, -80}, 0));
  EXPECT_TRUE(cull.Culls({TanDeg(66) * 100, 0, -80}, 0));

  // A headset that shows more than the test can keep on a side: no culling.
  cull.input.eyes[0] = {true, {-88 * DEG, 40 * DEG, 50 * DEG, -50 * DEG}, {0, 0, 0, 1}};
  cull.input.eyes[1] = {true, {-40 * DEG, 88 * DEG, 50 * DEG, -50 * DEG}, {0, 0, 0, 1}};
  cull.Frame();
  EXPECT_EQ(cull.Mode(), 2u);

  // No head pose: the game's own culling.
  cull.input.eyes[0].fov = {-60 * DEG, 40 * DEG, 50 * DEG, -50 * DEG};
  cull.input.eyes[1].fov = {-40 * DEG, 60 * DEG, 50 * DEG, -50 * DEG};
  cull.input.head_view.valid = false;
  cull.Frame();
  EXPECT_EQ(cull.Mode(), 0u);
}

TEST(SonicAdventure2WideCullingPatch, RefusesOtherCode)
{
  SonicAdventure2Culling cull;
  cull.memory.Write32(0x80032984, 0x60000000);
  ASSERT_TRUE(cull.Load());
  cull.Frame();
  for (const auto& hook : S2_HOOKS)
    EXPECT_EQ(cull.memory.Read32(hook[0]).value_or(0), hook[1]) << std::hex << hook[0];
  EXPECT_TRUE(cull.Warned("not installed"));
}

// ---- Skies of Arcadia Legends: wide culling (Data/Sys/VRPatches/GEA/wide-culling.lua) ----

namespace
{
// Where the allocator puts a 0x480-byte block (below 0x80002FF8).
constexpr u32 SK_SCRATCH = 0x80002B70;
constexpr u32 SK_SCRATCH_SIZE = 0x480;
constexpr u32 SK_MODE = SK_SCRATCH;
constexpr u32 SK_MATRIX = SK_SCRATCH + 0x04;
constexpr u32 SK_EYE = SK_SCRATCH + 0x28;
constexpr u32 SK_MAP = SK_SCRATCH + 0x34;
constexpr u32 SK_AHEAD = SK_SCRATCH + 0x44;
constexpr u32 SK_NORM = SK_SCRATCH + 0x50;
constexpr u32 SK_FIELD = SK_SCRATCH + 0x58;
constexpr u32 SK_CHANGED = SK_SCRATCH + 0x5C;
constexpr u32 SK_CUR_VALID = SK_SCRATCH + 0x60;
constexpr u32 SK_PREV_VALID = SK_SCRATCH + 0x64;
constexpr u32 SK_CHANGES = SK_SCRATCH + 0x68;
constexpr u32 SK_CURRENT = SK_SCRATCH + 0x70;
constexpr u32 SK_PREVIOUS = SK_SCRATCH + 0xA0;
constexpr u32 SK_ROUTINE = SK_SCRATCH + 0xD0;
// The hook (the test's load of the centre's depth) and the game's word there.
constexpr u32 SK_HOOK = 0x80288C8C, SK_HOOK_WORD = 0xC0010010;
// Far, near, right, left, bottom and top edges, the projection scales.
constexpr float SK_FAR = 60000.0f, SK_NEAR = 1.1f, SK_RIGHT = 319.0f, SK_LEFT = -320.0f,
                SK_BOTTOM = 239.0f, SK_TOP = -240.0f, SK_KX = 609.72705f, SK_KY = -554.2973f;
// The base of the matrix stack (a pointer to the camera's view) and where it points.
constexpr u32 SK_STACK_BASE = 0x80347EB0, SK_VIEW = 0x80D3B540;

// A view (world -> view) for a camera at the origin turned by `yaw` degrees to the left.
Mtx34 YawView(float yaw)
{
  const float c = std::cos(yaw * DEG), s = std::sin(yaw * DEG);
  // The camera's rotation (its axes as columns) is a turn about +Y; the view is its transpose.
  return {c, 0, -s, 0, 0, 1, 0, 0, s, 0, c, 0};
}

// Skies of Arcadia Legends' code around the culling test, its camera, and the PSVR2's eyes.
struct SkiesCulling
{
  SkiesCulling()
  {
    constexpr std::array<std::array<u32, 2>, 10> code = {{{0x80288C68, 0x9421FFE0},
                                                          {0x80288C74, 0x38A10008},
                                                          {0x80288C80, 0x389F0008},
                                                          {0x80288C84, 0x38600000},
                                                          {0x80288C88, 0x48008EFD},
                                                          {0x80288C90, 0x800D9784},
                                                          {0x80288C94, 0xFC000050},
                                                          {0x80288CF0, 0x38635850},
                                                          {0x80288D48, 0xC4645878},
                                                          {0x8029CED8, 0x80AD9794}}};
    for (const auto& word : code)
      memory.Write32(word[0], word[1]);
    memory.Write32(SK_HOOK, SK_HOOK_WORD);
    WriteF32s(0x80345850, {SK_FAR, SK_NEAR, SK_RIGHT, SK_LEFT, SK_BOTTOM, SK_TOP});
    WriteF32s(0x80345878, {SK_KX, SK_KY});
    memory.Write32(SK_STACK_BASE, SK_VIEW);
    memory.SetMtx(SK_VIEW, YawView(0));
    input.eyes[0] = {true, {-61.5f * DEG, 43.4f * DEG, 53.0f * DEG, -53.0f * DEG}, {0, 0, 0, 1}};
    input.eyes[1] = {true, {-43.4f * DEG, 61.5f * DEG, 53.0f * DEG, -53.0f * DEG}, {0, 0, 0, 1}};
    input.head_view = {true, {0.0f, 0.0f, 0.0f}, {0.0f, 0.0f, 0.0f, 1.0f}};
    input.view_units_per_meter = 10.0f;
    env.memory = &memory;
    env.input = &input;
    env.game_id = "GEAE8P";
    env.field = 1;
    env.units_per_meter = 10;
    env.scratch_base = SK_SCRATCH;
    env.scratch_size = SK_SCRATCH_SIZE;
  }

  void WriteF32s(u32 address, std::initializer_list<float> values)
  {
    for (const float value : values)
    {
      memory.Write32(address, std::bit_cast<u32>(value));
      address += 4;
    }
  }

  float F32(u32 address) const { return std::bit_cast<float>(memory.Read32(address).value_or(0)); }
  u32 U32(u32 address) const { return memory.Read32(address).value_or(0xDEADBEEF); }

  ::testing::AssertionResult Load()
  {
    std::string source;
    File::ReadFileToString(File::GetSysDirectory() + VRPATCHES_DIR "/GEA/wide-culling.lua", source);
    if (!script.Load(source, env) || !script.Call(Hook::OnLoad, env))
      return ::testing::AssertionFailure() << script.Error();
    return ::testing::AssertionSuccess();
  }

  void Frame()
  {
    EXPECT_TRUE(script.Call(Hook::OnFrame, env)) << script.Error();
    ++env.field;
  }

  void SetSetting(const std::string& name, double value)
  {
    ASSERT_TRUE(script.SetSettingValue(*script.GetManifest().FindSetting(name), value));
  }

  u32 Mode() const { return U32(SK_MODE); }

  // A point (view space) in the culling view and onto the game's edges: the routine's arithmetic.
  std::array<float, 3> ToEdges(const std::array<float, 3>& p) const
  {
    const float d[3] = {p[0] - F32(SK_EYE), p[1] - F32(SK_EYE + 4), p[2] - F32(SK_EYE + 8)};
    float q[3];
    for (u32 row = 0; row < 3; ++row)
    {
      q[row] = F32(SK_MATRIX + row * 12) * d[0] + F32(SK_MATRIX + row * 12 + 4) * d[1] +
               F32(SK_MATRIX + row * 12 + 8) * d[2];
    }
    return {F32(SK_MAP) * q[0] + F32(SK_MAP + 4) * -q[2],
            F32(SK_MAP + 8) * q[1] + F32(SK_MAP + 12) * -q[2], q[2]};
  }

  // How far out the game's edges see a sphere at a mapped point, before dividing by its depth
  // plus its radius (the routine's choice between the two cameras).
  float Offset(const std::array<float, 3>& p, float r) const
  {
    return std::max((std::abs(p[0]) - r) * F32(SK_NORM), (std::abs(p[1]) - r) * F32(SK_NORM + 4));
  }

  // The routine noting the camera: the base of the matrix stack against CURRENT.
  void Note()
  {
    const u32 view = U32(SK_STACK_BASE);
    bool same = true;
    for (u32 i = 0; i < 12; ++i)
      same &= U32(view + i * 4) == U32(SK_CURRENT + i * 4);
    if (same)
      return;
    for (u32 i = 0; i < 12; ++i)
    {
      memory.Write32(SK_PREVIOUS + i * 4, U32(SK_CURRENT + i * 4));
      memory.Write32(SK_CURRENT + i * 4, U32(view + i * 4));
    }
    memory.Write32(SK_PREV_VALID, U32(SK_CUR_VALID));
    memory.Write32(SK_CUR_VALID, 1);
    memory.Write32(SK_CHANGED, U32(SK_FIELD));
    memory.Write32(SK_CHANGES, U32(SK_CHANGES) + 1);
  }

  // Whether the game's test (80288C68) culls a sphere (view space of the camera at the base of
  // the matrix stack, game units) after the patch's routine: a copy of the routine's arithmetic,
  // then the test's compares.
  bool Culls(std::array<float, 3> p, float r)
  {
    const u32 mode = Mode();
    if (mode == 2)
    {
      p = {F32(SK_AHEAD), F32(SK_AHEAD + 4), F32(SK_AHEAD + 8)};
    }
    else if (mode == 1 || mode == 3)
    {
      std::array<float, 3> chosen = ToEdges(p);
      if (mode == 3)
      {
        Note();
        if (U32(SK_PREV_VALID) != 0)
        {
          // The point in the world, then in the previous camera's view.
          const u32 view = U32(SK_STACK_BASE);
          const auto at = [this](u32 matrix, u32 row, u32 column) {
            return F32(matrix + row * 16 + column * 4);
          };
          float v[3], w[3], q[3];
          for (u32 i = 0; i < 3; ++i)
            v[i] = p[i] - at(view, i, 3);
          for (u32 j = 0; j < 3; ++j)
            w[j] = at(view, 0, j) * v[0] + at(view, 1, j) * v[1] + at(view, 2, j) * v[2];
          for (u32 i = 0; i < 3; ++i)
          {
            q[i] = at(SK_PREVIOUS, i, 0) * w[0] + at(SK_PREVIOUS, i, 1) * w[1] +
                   at(SK_PREVIOUS, i, 2) * w[2] + at(SK_PREVIOUS, i, 3);
          }
          const std::array<float, 3> b = ToEdges({q[0], q[1], q[2]});
          const float depth_a = -chosen[2] + r, depth_b = -b[2] + r;
          if (depth_b > 0 && (depth_a <= 0 || Offset(b, r) * depth_a < Offset(chosen, r) * depth_b))
          {
            chosen = b;
          }
        }
      }
      p = chosen;
    }
    const float depth = -p[2];
    const float ahead = depth + r;
    if (ahead <= SK_NEAR || depth - r > SK_FAR)
      return true;
    if (SK_KX * (p[0] - r) > SK_RIGHT * ahead || SK_KX * (p[0] + r) < SK_LEFT * ahead)
      return true;
    return SK_KY * (p[1] + r) > SK_BOTTOM * ahead || SK_KY * (p[1] - r) < SK_TOP * ahead;
  }

  // The test reads, after the hook, r0, r3, r4, r31 and f0-f5 after setting them, and the caller
  // keeps r14-r31 and f14-f31: the routine may write only r3-r10 and f0-f13. The address of the
  // first instruction that writes another register, else 0.
  u32 RoutineWritesOtherRegisters() const
  {
    for (u32 address = SK_ROUTINE; address < SK_SCRATCH + SK_SCRATCH_SIZE; address += 4)
    {
      const u32 word = U32(address);
      const u32 opcode = word >> 26;
      const u32 d = (word >> 21) & 31, a = (word >> 16) & 31;
      const auto gpr_ok = [](u32 r) { return r >= 3 && r <= 10; };
      // lwz, addi, addis: rD. ori: rA. lwzx (31, xo 23): rD.
      if ((opcode == 32 || opcode == 14 || opcode == 15) && !gpr_ok(d))
        return address;
      if (opcode == 24 && !gpr_ok(a))
        return address;
      if (opcode == 31 && ((word >> 1) & 0x3FF) == 23 && !gpr_ok(d))
        return address;
      // lfs, lfsu and every single-precision or double arithmetic instruction: frD.
      if ((opcode == 48 || opcode == 49 || opcode == 59 || opcode == 63) && d > 13 &&
          !(opcode == 63 && ((word >> 1) & 0x3FF) == 32))
      {
        return address;
      }
    }
    return 0;
  }

  bool Warned(const std::string& text)
  {
    bool warned = false;
    for (const LogLine& line : script.TakeLog())
      warned |= line.level == 1 && line.text.find(text) != std::string::npos;
    return warned;
  }

  Memory memory;
  VRInputFrame input;
  ScriptEnvironment env;
  PatchScript script{"wide-culling"};
};
}  // namespace

// The test branches to the routine, which fits its scratch block and keeps the test's registers;
// stopping restores the game's code.
TEST(SkiesOfArcadiaWideCullingPatch, HooksTheTestAndRestores)
{
  SkiesCulling cull;
  ASSERT_TRUE(cull.Load());
  EXPECT_EQ(cull.script.GetManifest().games, (std::vector<std::string>{"GEAE8P"}));
  const u32 word = cull.U32(SK_HOOK);
  EXPECT_EQ(word & 0xFC000003, 0x48000001u);
  EXPECT_EQ(BranchTarget(SK_HOOK, word), SK_ROUTINE);
  EXPECT_EQ(cull.RoutineWritesOtherRegisters(), 0u)
      << std::hex << cull.RoutineWritesOtherRegisters();
  // The routine's last words: the replaced load, then the return.
  u32 last = SK_SCRATCH + SK_SCRATCH_SIZE - 4;
  while (last > SK_ROUTINE && cull.U32(last) == 0)
    last -= 4;
  EXPECT_EQ(cull.U32(last), 0x4E800020u);
  EXPECT_EQ(cull.U32(last - 4), SK_HOOK_WORD);
  cull.Frame();
  EXPECT_EQ(cull.Mode(), 1u);
  ASSERT_TRUE(cull.script.Call(Hook::OnUnload, cull.env)) << cull.script.Error();
  EXPECT_EQ(cull.U32(SK_HOOK), SK_HOOK_WORD);
  EXPECT_EQ(cull.Mode(), 0u);
}

// The game's test culls for the head: turned right, a model on the camera's right is kept and one
// straight ahead of the camera is not; looking ahead, what both eyes show plus the extra angle.
TEST(SkiesOfArcadiaWideCullingPatch, CullsForTheHead)
{
  SkiesCulling cull;
  ASSERT_TRUE(cull.Load());
  // The game's own culling (before the first field): 27.7 degrees on each side.
  EXPECT_FALSE(cull.Culls({0, 0, -100}, 1));
  EXPECT_TRUE(cull.Culls({100, 0, -50}, 1));

  // Looking ahead: the eyes' 61.5 degrees out plus 10, 53 up and down plus 10, from the apex
  // half a meter (5 units) behind the eyes.
  cull.Frame();
  EXPECT_EQ(cull.Mode(), 1u);
  EXPECT_FALSE(cull.Culls({100, 0, -50}, 1));
  EXPECT_FALSE(cull.Culls({TanDeg(70) * 100, 0, -95}, 0));
  EXPECT_TRUE(cull.Culls({TanDeg(73) * 100, 0, -95}, 0));
  EXPECT_FALSE(cull.Culls({-TanDeg(70) * 100, 0, -95}, 0));
  EXPECT_TRUE(cull.Culls({-TanDeg(73) * 100, 0, -95}, 0));
  EXPECT_FALSE(cull.Culls({0, TanDeg(62) * 100, -95}, 0));
  EXPECT_TRUE(cull.Culls({0, TanDeg(64) * 100, -95}, 0));
  EXPECT_FALSE(cull.Culls({0, -TanDeg(62) * 100, -95}, 0));
  EXPECT_TRUE(cull.Culls({0, -TanDeg(64) * 100, -95}, 0));
  EXPECT_TRUE(cull.Culls({0, 0, 100}, 1));

  // The head turned 90 degrees to the right.
  const float s = std::sqrt(0.5f);
  cull.input.head_view = {true, {0.0f, 0.0f, 0.0f}, {0.0f, -s, 0.0f, s}};
  cull.Frame();
  EXPECT_FALSE(cull.Culls({100, 0, 0}, 1));
  EXPECT_FALSE(cull.Culls({100, 0, -50}, 1));
  EXPECT_TRUE(cull.Culls({0, 0, -100}, 1));
  EXPECT_TRUE(cull.Culls({-100, 0, 0}, 1));
  ExpectNear(std::array<float, 3>{cull.F32(SK_EYE), cull.F32(SK_EYE + 4), cull.F32(SK_EYE + 8)},
             {-0.5f * 10, 0.0f, 0.0f});

  // Not following the head: around the game camera, the widest side on every side.
  cull.SetSetting("follow_head", 0);
  cull.Frame();
  EXPECT_FALSE(cull.Culls({0, 0, -100}, 1));
  EXPECT_TRUE(cull.Culls({100, 0, 0}, 1));
  EXPECT_FALSE(cull.Culls({0, TanDeg(70) * 100, -95}, 0));
}

// With frame interpolation, the test also keeps what the previous frame's camera saw: a camera
// that turns 50 degrees between two frames (a battle camera's swoop) keeps the models ahead of
// its former direction, until it holds still.
TEST(SkiesOfArcadiaWideCullingPatch, KeepsThePreviousCamera)
{
  // A world point 100 units away, `right` degrees right of a camera turned `yaw` to the left, and
  // a world point in a view.
  const auto ahead_of = [](float yaw, float right) {
    const float a = (yaw - right) * DEG;
    return std::array<float, 3>{-std::sin(a) * 100, 0.0f, -std::cos(a) * 100};
  };
  const auto seen_by = [](const Mtx34& v, const std::array<float, 3>& w) {
    return std::array<float, 3>{v[0] * w[0] + v[1] * w[1] + v[2] * w[2] + v[3],
                                v[4] * w[0] + v[5] * w[1] + v[6] * w[2] + v[7],
                                v[8] * w[0] + v[9] * w[1] + v[10] * w[2] + v[11]};
  };
  SkiesCulling cull;
  cull.input.head_view.valid = false;
  ASSERT_TRUE(cull.Load());
  // On a monitor without interpolation: the game's own culling.
  cull.Frame();
  EXPECT_EQ(cull.Mode(), 0u);

  cull.env.frame_interpolation = true;
  cull.Frame();
  EXPECT_EQ(cull.Mode(), 3u);
  // The game camera's view plus 10 degrees: 37.7 on each side.
  EXPECT_FALSE(cull.Culls({TanDeg(37) * 100, 0, -100}, 0));
  EXPECT_TRUE(cull.Culls({TanDeg(39) * 100, 0, -100}, 0));
  EXPECT_EQ(cull.U32(SK_CUR_VALID), 1u);
  EXPECT_EQ(cull.U32(SK_PREV_VALID), 0u);

  // The camera turns 50 degrees to the left: what was straight ahead is now 50 degrees on its
  // right. Kept, as the previous camera saw it; what neither camera sees is culled.
  const Mtx34 turned = YawView(50);
  cull.memory.SetMtx(SK_VIEW, turned);
  cull.Frame();
  EXPECT_FALSE(cull.Culls(seen_by(turned, ahead_of(0, 0)), 1));
  EXPECT_EQ(cull.U32(SK_PREV_VALID), 1u);
  EXPECT_EQ(cull.U32(SK_CHANGES), 2u);
  EXPECT_FALSE(cull.Culls(seen_by(turned, ahead_of(50, 0)), 1));
  // 45 degrees right of the former camera (95 from the new one): culled.
  EXPECT_TRUE(cull.Culls(seen_by(turned, ahead_of(0, 45)), 1));
  // Noted once: the camera has not changed again.
  EXPECT_EQ(cull.U32(SK_CHANGES), 2u);

  // The camera holds still: after a few fields, the previous camera is left out.
  for (int i = 0; i < 8; ++i)
    cull.Frame();
  EXPECT_EQ(cull.U32(SK_PREV_VALID), 0u);
  EXPECT_TRUE(cull.Culls(seen_by(turned, ahead_of(0, 0)), 1));

  // It turns again: the previous camera is the still one.
  const Mtx34 again = YawView(100);
  cull.memory.SetMtx(SK_VIEW, again);
  cull.Frame();
  EXPECT_FALSE(cull.Culls(seen_by(again, ahead_of(50, 0)), 1));
  EXPECT_EQ(cull.U32(SK_PREV_VALID), 1u);
  for (u32 i = 0; i < 12; ++i)
    EXPECT_EQ(cull.F32(SK_PREVIOUS + i * 4), turned[i]) << i;
  EXPECT_TRUE(cull.Culls(seen_by(again, ahead_of(0, 0)), 1));

  // In the headset: the head's view from both cameras.
  cull.input.head_view.valid = true;
  cull.Frame();
  EXPECT_EQ(cull.Mode(), 3u);
}

TEST(SkiesOfArcadiaWideCullingPatch, Fallbacks)
{
  SkiesCulling cull;
  ASSERT_TRUE(cull.Load());
  // No culling: every test keeps its model.
  cull.SetSetting("mode", 1);
  cull.Frame();
  EXPECT_EQ(cull.Mode(), 2u);
  EXPECT_FALSE(cull.Culls({0, 0, 100}, 1));
  cull.SetSetting("mode", 0);

  // Before the headset reports its views: 65 degrees on each side.
  cull.input.eyes = {};
  cull.Frame();
  EXPECT_EQ(cull.Mode(), 1u);
  EXPECT_FALSE(cull.Culls({TanDeg(64) * 100, 0, -95}, 0));
  EXPECT_TRUE(cull.Culls({TanDeg(66) * 100, 0, -95}, 0));

  // A headset that shows more than the test can keep on a side: no culling.
  cull.input.eyes[0] = {true, {-88 * DEG, 40 * DEG, 50 * DEG, -50 * DEG}, {0, 0, 0, 1}};
  cull.input.eyes[1] = {true, {-40 * DEG, 88 * DEG, 50 * DEG, -50 * DEG}, {0, 0, 0, 1}};
  cull.Frame();
  EXPECT_EQ(cull.Mode(), 2u);

  // No head pose: the game's own culling.
  cull.input.eyes[0].fov = {-60 * DEG, 40 * DEG, 50 * DEG, -50 * DEG};
  cull.input.eyes[1].fov = {-40 * DEG, 60 * DEG, 50 * DEG, -50 * DEG};
  cull.input.head_view.valid = false;
  cull.Frame();
  EXPECT_EQ(cull.Mode(), 0u);
}

TEST(SkiesOfArcadiaWideCullingPatch, RefusesOtherCode)
{
  SkiesCulling cull;
  cull.memory.Write32(0x80288C88, 0x60000000);
  ASSERT_TRUE(cull.Load());
  cull.Frame();
  EXPECT_EQ(cull.U32(SK_HOOK), SK_HOOK_WORD);
  EXPECT_TRUE(cull.Warned("not installed"));
}

// ---- SpongeBob's Boating Bash: wide culling (Data/Sys/VRPatches/SBV/wide-culling.lua) ----

namespace
{
// Where the allocator puts a 0x200-byte block (below 0x80002FF0).
constexpr u32 SB_SCRATCH = 0x80002DF0;
constexpr u32 SB_SCRATCH_SIZE = 0x200;
constexpr u32 SB_MODE = SB_SCRATCH;
constexpr u32 SB_PLANES = SB_SCRATCH + 0x10;
// The box and sphere tests, the same with a mask of planes, the planes' copy, and the game's words
// there.
constexpr u32 SB_BOX = 0x801F4EE0, SB_BOX_WORD = 0x38000003;
constexpr u32 SB_SPHERE = 0x801F4CA0, SB_SPHERE_WORD = 0xC0640000;
constexpr u32 SB_MASKED_BOX = 0x801F5020, SB_MASKED_SPHERE = 0x801F4DF0,
              SB_MASKED_WORD = 0x2C050000;
constexpr u32 SB_COPY_PLANES = 0x801F45D0, SB_COPY_PLANES_WORD = 0x38000002;
// The camera's planes (reached through [80563804] + 0x8E0) and a model's copy ([80563768]).
constexpr u32 SB_CAMERA = 0x80D00000, SB_COPY = 0x80D10000;
// The camera: where it is, its far distance, its half angles.
constexpr std::array<float, 3> SB_EYE = {1000.0f, 50.0f, -200.0f};
constexpr float SB_FAR = 60000.0f, SB_HALF_X = 25.0f, SB_HALF_Y = 21.0f;

// SpongeBob's Boating Bash's code around its frustum tests, its camera (world-aligned: right +X,
// up +Y, looking down -Z) and the PSVR2's eyes.
struct SpongeBobCulling
{
  SpongeBobCulling()
  {
    constexpr std::array<std::array<u32, 2>, 18> code = {{{0x801F4EE4, 0x38C00001},
                                                          {0x801F4EF4, 0xC0830000},
                                                          {0x801F4F54, 0xFC040040},
                                                          {0x801F5008, 0x4200FEEC},
                                                          {0x801F4CA4, 0x38000002},
                                                          {0x801F4CC4, 0x7C641B78},
                                                          {0x801F5024, 0x38E00001},
                                                          {0x801F5050, 0xC0830000},
                                                          {0x801F4DF4, 0x9421FFE0},
                                                          {0x801F4E44, 0xC0230000},
                                                          {0x801F45D4, 0x7C852378},
                                                          {0x801F4654, 0xC0440060},
                                                          {0x801F4660, 0xC0A40070},
                                                          {0x801F4BEC, 0x38A30070},
                                                          {0x801F4BF4, 0x38A30060},
                                                          {0x801BA7C0, 0x4803A721},
                                                          {0x80234AA4, 0x4BFC043D},
                                                          {0x8022AE38, 0x4BFCA0A8}}};
    for (const auto& word : code)
      memory.Write32(word[0], word[1]);
    memory.Write32(SB_BOX, SB_BOX_WORD);
    memory.Write32(SB_SPHERE, SB_SPHERE_WORD);
    memory.Write32(SB_MASKED_BOX, SB_MASKED_WORD);
    memory.Write32(SB_MASKED_SPHERE, SB_MASKED_WORD);
    memory.Write32(SB_COPY_PLANES, SB_COPY_PLANES_WORD);
    memory.Write32(0x80563804, SB_CAMERA - 0x8E0);
    memory.Write32(0x80563768, SB_COPY);
    WriteCamera(SB_CAMERA);
    WriteCamera(SB_COPY);
    input.eyes[0] = {true, {-61.5f * DEG, 43.4f * DEG, 53.0f * DEG, -53.0f * DEG}, {0, 0, 0, 1}};
    input.eyes[1] = {true, {-43.4f * DEG, 61.5f * DEG, 53.0f * DEG, -53.0f * DEG}, {0, 0, 0, 1}};
    input.head_view = {true, {0.0f, 0.0f, 0.0f}, {0.0f, 0.0f, 0.0f, 1.0f}};
    input.view_units_per_meter = 10.0f;
    env.memory = &memory;
    env.input = &input;
    env.game_id = "SBVE78";
    env.field = 1;
    env.units_per_meter = 10;
    env.scratch_base = SB_SCRATCH;
    env.scratch_size = SB_SCRATCH_SIZE;
  }

  // The game's planes for the camera at `eye`: near (through the eye), far, right, left, top,
  // bottom (outside when n . c - w > extent), then the eye.
  void WriteCamera(u32 address, std::array<float, 3> eye = SB_EYE)
  {
    const float cx = std::cos(SB_HALF_X * DEG), sx = std::sin(SB_HALF_X * DEG);
    const float cy = std::cos(SB_HALF_Y * DEG), sy = std::sin(SB_HALF_Y * DEG);
    const std::array<std::array<float, 3>, 6> normals = {
        {{0, 0, 1}, {0, 0, -1}, {cx, 0, sx}, {-cx, 0, sx}, {0, cy, sy}, {0, -cy, sy}}};
    for (u32 k = 0; k < 6; ++k)
    {
      const auto& n = normals[k];
      float w = n[0] * eye[0] + n[1] * eye[1] + n[2] * eye[2];
      if (k == 1)
        w += SB_FAR;
      WriteF32s(address + k * 16, {n[0], n[1], n[2], w});
    }
    WriteF32s(address + 0x60, {eye[0], eye[1], eye[2]});
  }

  void WriteF32s(u32 address, std::initializer_list<float> values)
  {
    for (const float value : values)
    {
      memory.Write32(address, std::bit_cast<u32>(value));
      address += 4;
    }
  }

  float F32(u32 address) const { return std::bit_cast<float>(memory.Read32(address).value_or(0)); }
  u32 U32(u32 address) const { return memory.Read32(address).value_or(0xDEADBEEF); }

  ::testing::AssertionResult Load()
  {
    std::string source;
    File::ReadFileToString(File::GetSysDirectory() + VRPATCHES_DIR "/SBV/wide-culling.lua", source);
    if (!script.Load(source, env) || !script.Call(Hook::OnLoad, env))
      return ::testing::AssertionFailure() << script.Error();
    return ::testing::AssertionSuccess();
  }

  void Frame()
  {
    EXPECT_TRUE(script.Call(Hook::OnFrame, env)) << script.Error();
    ++env.field;
  }

  void SetSetting(const std::string& name, double value)
  {
    ASSERT_TRUE(script.SetSettingValue(*script.GetManifest().FindSetting(name), value));
  }

  u32 Mode() const { return U32(SB_MODE); }

  // The planes a test reads, or the copy copies, when given these (the caves' choice).
  u32 PlanesFor(u32 planes) const
  {
    return Mode() != 0 && planes == U32(SB_SCRATCH + 4) ? SB_PLANES : planes;
  }

  // Whether the game's box test culls a cube of half size r at p (in the game camera's view space,
  // which is the world's axes from the eye: the camera is world-aligned), given these planes.
  bool Culls(const std::array<float, 3>& p, float r, u32 planes = SB_CAMERA) const
  {
    const u32 used = PlanesFor(planes);
    const float c[3] = {SB_EYE[0] + p[0], SB_EYE[1] + p[1], SB_EYE[2] + p[2]};
    for (u32 k = 0; k < 6; ++k)
    {
      const u32 a = used + k * 16;
      const float n[3] = {F32(a), F32(a + 4), F32(a + 8)};
      const float d = n[0] * c[0] + n[1] * c[1] + n[2] * c[2] - F32(a + 12);
      if (d > (std::abs(n[0]) + std::abs(n[1]) + std::abs(n[2])) * r)
        return true;
    }
    return false;
  }

  bool Warned(const std::string& text)
  {
    bool warned = false;
    for (const LogLine& line : script.TakeLog())
      warned |= line.level == 1 && line.text.find(text) != std::string::npos;
    return warned;
  }

  Memory memory;
  VRInputFrame input;
  ScriptEnvironment env;
  PatchScript script{"wide-culling"};
};

// A cave writes only r12 (lis, ori), r11 (lwz) and the planes' register (addi: the swap) before
// the replaced instruction; then it branches back after the hook.
void ExpectCave(const SpongeBobCulling& cull, u32 hook, u32 replaced, u32 reg = 3)
{
  const u32 word = cull.U32(hook);
  ASSERT_EQ(word & 0xFC000003, 0x48000000u);
  const u32 cave = BranchTarget(hook, word);
  EXPECT_GE(cave, SB_SCRATCH);
  u32 at = cave;
  while (cull.U32(at) != replaced && at < SB_SCRATCH + SB_SCRATCH_SIZE)
  {
    const u32 w = cull.U32(at);
    const u32 opcode = w >> 26, d = (w >> 21) & 31, a = (w >> 16) & 31;
    if (opcode == 15)
      EXPECT_EQ(d, 12u) << std::hex << at;
    else if (opcode == 24)
      EXPECT_EQ(a, 12u) << std::hex << at;
    else if (opcode == 32)
      EXPECT_EQ(d, 11u) << std::hex << at;
    else if (opcode == 14)
      EXPECT_EQ(d, reg) << std::hex << at;
    else
      EXPECT_TRUE(opcode == 11 || opcode == 31 || opcode == 16) << std::hex << at << " " << w;
    at += 4;
  }
  ASSERT_LT(at + 4, SB_SCRATCH + SB_SCRATCH_SIZE);
  EXPECT_EQ(BranchTarget(at + 4, cull.U32(at + 4)), hook + 4);
}
}  // namespace

// Both tests branch to caves in the scratch block that keep their registers; stopping restores
// the game's code.
TEST(SpongeBobWideCullingPatch, HooksTheTestsAndRestores)
{
  SpongeBobCulling cull;
  ASSERT_TRUE(cull.Load());
  EXPECT_EQ(cull.script.GetManifest().games, (std::vector<std::string>{"SBVE78"}));
  ExpectCave(cull, SB_BOX, SB_BOX_WORD);
  ExpectCave(cull, SB_SPHERE, SB_SPHERE_WORD);
  ExpectCave(cull, SB_MASKED_BOX, SB_MASKED_WORD);
  ExpectCave(cull, SB_MASKED_SPHERE, SB_MASKED_WORD);
  ExpectCave(cull, SB_COPY_PLANES, SB_COPY_PLANES_WORD, 4);
  cull.Frame();
  EXPECT_EQ(cull.Mode(), 1u);
  EXPECT_EQ(cull.U32(SB_SCRATCH + 4), SB_CAMERA);
  ASSERT_TRUE(cull.script.Call(Hook::OnUnload, cull.env)) << cull.script.Error();
  EXPECT_EQ(cull.U32(SB_BOX), SB_BOX_WORD);
  EXPECT_EQ(cull.U32(SB_SPHERE), SB_SPHERE_WORD);
  EXPECT_EQ(cull.U32(SB_MASKED_BOX), SB_MASKED_WORD);
  EXPECT_EQ(cull.U32(SB_MASKED_SPHERE), SB_MASKED_WORD);
  EXPECT_EQ(cull.U32(SB_COPY_PLANES), SB_COPY_PLANES_WORD);
  EXPECT_EQ(cull.Mode(), 0u);
}

// The tests cull for the head: looking ahead, what both eyes show plus the extra angle (the game
// camera shows 25 degrees on each side); turned right, an object on the camera's right is kept
// and one straight ahead of the camera is not. Other planes than the camera's stay the game's: a
// model's copy in its own space is not swapped (its source is, see CopiesItsPlanes).
TEST(SpongeBobWideCullingPatch, CullsForTheHead)
{
  SpongeBobCulling cull;
  ASSERT_TRUE(cull.Load());
  // The game's own culling (before the first field).
  EXPECT_FALSE(cull.Culls({0, 0, -100}, 1));
  EXPECT_TRUE(cull.Culls({100, 0, -50}, 1));

  // Looking ahead: the eyes' 61.5 degrees out plus 10, 53 up and down plus 10, from the apex
  // half a meter (5 units) behind the eyes.
  cull.Frame();
  EXPECT_EQ(cull.Mode(), 1u);
  EXPECT_FALSE(cull.Culls({100, 0, -50}, 1));
  EXPECT_FALSE(cull.Culls({TanDeg(70) * 100, 0, -95}, 0));
  EXPECT_TRUE(cull.Culls({TanDeg(73) * 100, 0, -95}, 0));
  EXPECT_FALSE(cull.Culls({-TanDeg(70) * 100, 0, -95}, 0));
  EXPECT_TRUE(cull.Culls({-TanDeg(73) * 100, 0, -95}, 0));
  EXPECT_FALSE(cull.Culls({0, TanDeg(62) * 100, -95}, 0));
  EXPECT_TRUE(cull.Culls({0, TanDeg(64) * 100, -95}, 0));
  EXPECT_FALSE(cull.Culls({0, -TanDeg(62) * 100, -95}, 0));
  EXPECT_TRUE(cull.Culls({0, -TanDeg(64) * 100, -95}, 0));
  EXPECT_TRUE(cull.Culls({0, 0, 100}, 1));
  // The game's far distance, from the eye.
  EXPECT_FALSE(cull.Culls({0, 0, -SB_FAR + 100}, 1));
  EXPECT_TRUE(cull.Culls({0, 0, -SB_FAR - 100}, 1));
  // Other planes are not swapped, a model's copy among them.
  EXPECT_TRUE(cull.Culls({100, 0, -50}, 1, SB_COPY));
  cull.WriteCamera(0x80D20000);
  EXPECT_TRUE(cull.Culls({100, 0, -50}, 1, 0x80D20000));

  // The head turned 90 degrees to the right.
  const float s = std::sqrt(0.5f);
  cull.input.head_view = {true, {0.0f, 0.0f, 0.0f}, {0.0f, -s, 0.0f, s}};
  cull.Frame();
  EXPECT_FALSE(cull.Culls({100, 0, 0}, 1));
  EXPECT_FALSE(cull.Culls({100, 0, -50}, 1));
  EXPECT_TRUE(cull.Culls({0, 0, -100}, 1));
  EXPECT_TRUE(cull.Culls({-100, 0, 0}, 1));

  // Not following the head: around the game camera, the widest side on every side.
  cull.SetSetting("follow_head", 0);
  cull.Frame();
  EXPECT_FALSE(cull.Culls({0, 0, -100}, 1));
  EXPECT_TRUE(cull.Culls({100, 0, 0}, 1));
  EXPECT_FALSE(cull.Culls({0, TanDeg(70) * 100, -95}, 0));
}

// The game copies the camera's planes before moving them into a model's space (its parts are
// tested there): the copy takes this patch's planes, with the two points the move needs, the apex
// on the near, right and top planes and the far bottom-left corner on the far, left and bottom
// ones. Testing the parts against world-space planes culled the boats.
TEST(SpongeBobWideCullingPatch, CopiesItsPlanes)
{
  SpongeBobCulling cull;
  ASSERT_TRUE(cull.Load());
  EXPECT_EQ(cull.PlanesFor(SB_CAMERA), SB_CAMERA);
  const float s = std::sqrt(0.5f);
  for (const auto& head : {std::array<float, 4>{0, 0, 0, 1}, std::array<float, 4>{0, -s, 0, s},
                           std::array<float, 4>{0.3f, 0.2f, 0.1f, 0.927f}})
  {
    cull.input.head_view = {true, {0.1f, 0.05f, -0.2f}, head};
    cull.Frame();
    ASSERT_EQ(cull.PlanesFor(SB_CAMERA), SB_PLANES);
    for (u32 k = 0; k < 6; ++k)
    {
      const u32 a = SB_PLANES + k * 16;
      const u32 point = SB_PLANES + (k % 2 == 0 ? 0x60 : 0x70);
      const float d = cull.F32(a) * cull.F32(point) + cull.F32(a + 4) * cull.F32(point + 4) +
                      cull.F32(a + 8) * cull.F32(point + 8) - cull.F32(a + 12);
      EXPECT_NEAR(d, 0.0f, 0.02f * std::max(1.0f, std::abs(cull.F32(a + 12)))) << k;
    }
    // The apex is half a meter (5 units) behind the eyes, which are 0.1, 0.05, -0.2 m (1, 0.5, -2
    // units) from the camera.
    const float dx = cull.F32(SB_PLANES + 0x60) - (SB_EYE[0] + 1.0f);
    const float dy = cull.F32(SB_PLANES + 0x64) - (SB_EYE[1] + 0.5f);
    const float dz = cull.F32(SB_PLANES + 0x68) - (SB_EYE[2] - 2.0f);
    EXPECT_NEAR(std::sqrt(dx * dx + dy * dy + dz * dz), 5.0f, 0.01f);
  }
  // No culling: every plane keeps everything wherever the game moves it (zero normals).
  cull.SetSetting("mode", 1);
  cull.Frame();
  for (u32 k = 0; k < 6; ++k)
  {
    EXPECT_EQ(cull.F32(SB_PLANES + k * 16), 0.0f);
    EXPECT_EQ(cull.F32(SB_PLANES + k * 16 + 4), 0.0f);
    EXPECT_EQ(cull.F32(SB_PLANES + k * 16 + 8), 0.0f);
  }
  EXPECT_EQ(cull.F32(SB_PLANES + 0x70), SB_EYE[0]);
}

// The planes are a game frame old when the game culls: the apex moves back by the camera's last
// step, so what the camera sees from where it moved to stays inside.
TEST(SpongeBobWideCullingPatch, ApexBehindTheCamerasStep)
{
  SpongeBobCulling cull;
  ASSERT_TRUE(cull.Load());
  cull.Frame();
  // 73 degrees out from 5 units behind the eye: culled.
  EXPECT_TRUE(cull.Culls({TanDeg(73) * 100, 0, -95}, 0));
  // The camera moved 200 units forward: the apex is 205 units behind it, so 73 degrees out at 95
  // units ahead of the moved eye is kept, and what is level with the apex is not.
  cull.WriteCamera(SB_CAMERA, {SB_EYE[0], SB_EYE[1], SB_EYE[2] - 200.0f});
  cull.Frame();
  EXPECT_FALSE(cull.Culls({TanDeg(73) * 100, 0, -295}, 0));
  EXPECT_TRUE(cull.Culls({TanDeg(73) * 300, 0, 0}, 0));
}

TEST(SpongeBobWideCullingPatch, Fallbacks)
{
  SpongeBobCulling cull;
  ASSERT_TRUE(cull.Load());
  // No culling: every test keeps its object.
  cull.SetSetting("mode", 1);
  cull.Frame();
  EXPECT_EQ(cull.Mode(), 1u);
  EXPECT_FALSE(cull.Culls({0, 0, 100}, 1));
  EXPECT_FALSE(cull.Culls({0, 0, -SB_FAR * 2}, 1));
  cull.SetSetting("mode", 0);

  // Before the headset reports its views: 65 degrees on each side.
  cull.input.eyes = {};
  cull.Frame();
  EXPECT_FALSE(cull.Culls({TanDeg(64) * 100, 0, -95}, 0));
  EXPECT_TRUE(cull.Culls({TanDeg(66) * 100, 0, -95}, 0));

  // No head pose: the game's own culling; on a monitor with frame interpolation, the game
  // camera's view plus the extra angle.
  cull.input.head_view.valid = false;
  cull.Frame();
  EXPECT_EQ(cull.Mode(), 0u);
  EXPECT_TRUE(cull.Culls({TanDeg(30) * 100, 0, -100}, 0));
  cull.env.frame_interpolation = true;
  cull.Frame();
  EXPECT_EQ(cull.Mode(), 1u);
  EXPECT_FALSE(cull.Culls({TanDeg(30) * 100, 0, -100}, 0));
  EXPECT_TRUE(cull.Culls({TanDeg(40) * 100, 0, -100}, 0));

  // Not a camera's planes: the game's own culling.
  cull.memory.Write32(SB_CAMERA, std::bit_cast<u32>(0.5f));
  cull.Frame();
  EXPECT_EQ(cull.Mode(), 0u);
}

TEST(SpongeBobWideCullingPatch, RefusesOtherCode)
{
  SpongeBobCulling cull;
  cull.memory.Write32(0x801F4EF4, 0x60000000);
  ASSERT_TRUE(cull.Load());
  cull.Frame();
  EXPECT_EQ(cull.U32(SB_BOX), SB_BOX_WORD);
  EXPECT_TRUE(cull.Warned("not installed"));
}
