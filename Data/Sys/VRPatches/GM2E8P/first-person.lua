-- Super Monkey Ball 2 (NTSC-U): first-person view from AiAi's head.
--
-- With Camera Anchor on (VR settings, or its hotkey), the VR camera sits in AiAi's head: his head
-- joint, read from his skeleton and placed with his root, composed with the game camera's view
-- matrix. The view is level and turns with AiAi, so the game camera's swings and the stage tilt no
-- longer move it. His head is hidden while the view is inside it, by position: the draws centred
-- around his head joint are hidden (the head, its face, ears and tufts are above the joint, his
-- shirt starts 0.05 under it), whatever his expression. The ball can be hidden too. The stick is
-- turned so that up rolls where AiAi faces (or the game's camera). Super Monkey Ball (GMBE8P) has
-- the same patch; the game's engine is the same, its memory is not.
--
-- Memory (NTSC-U rev 0, found with the agent server; most of the game runs in the module
-- mkb2.main_loop.plf, loaded once at boot):
-- - 805BC9A0: player 1's ball; + 0x104: its ape (AiAi), on the heap.
-- - Ape + 0x00: his skeleton; + 0x258: his position (the ball's centre); + 0x264: an offset
--   (0, -0.12, 0); + 0x288: his orientation, a quaternion (x, y, z, w): a yaw, he faces his -Z.
-- - Skeleton + 0x1234: the head joint's matrix in his space (at his neck; the matrix before it,
--   + 0x10C0, has its place but not its turn).
-- - 8054E058: the cameras; + 0x14C (8054E1A4): player 1's world -> view matrix.
-- - 8054DC30: 2 in a game (1 in the main menus); 8054DC34: its step: 0x31 the stage's
--   introduction and "Ready", 0x32 and 0x33 play, 0x34 to 0x37 the goal and the replay, 0x58 and
--   0x59 the stage select.
-- - 805BC474: 8 while the pause menu is open, 0 in play.
--
-- SPDX-License-Identifier: GPL-2.0-or-later

patch = {
  title = "First-person view",
  author = "DolphinXR",
  version = "1.0",
  description = "With Camera Anchor on, the VR camera is in AiAi's head: level, turning with AiAi "
    .. "whatever the game's camera does. For Super Monkey Ball 2 NTSC-U.",
  games = {"GM2E8P"},
  revision = 0,
  -- AiAi's root, written each field for the anchor's heading (the game keeps a quaternion).
  scratch = 0x30,
  settings = {
    {name = "hide_ball", label = "Hide the ball", type = "bool", default = false,
     description = "Hide AiAi's ball while the view is in his head."},
    {name = "rotation", label = "View rotation", type = "choice", options = {"Level", "Fixed"},
     default = 0,
     description = "Level: turns with AiAi, the game's camera does not move the view. Fixed: the "
       .. "headset does all the turning."},
    {name = "events", label = "Goal and replays", type = "choice",
     options = {"The game's camera", "AiAi's head"}, default = 0,
     description = "The game's camera: the view glides out of AiAi's head when he reaches the "
       .. "goal and back when the next stage starts. AiAi's head: also at the goal and in the "
       .. "replay."},
    {name = "stick", label = "Stick forward", type = "choice",
     options = {"AiAi's facing", "The game's camera"}, default = 0,
     description = "What up on the stick rolls toward."},
    {name = "upm", label = "Units per meter", default = 0.35, min = 0.1, max = 3.2, step = 0.01,
     description = "The world's scale around AiAi: 0.35 puts his eyes about 1.2 m above the "
       .. "floor; the game's profile uses 3.15."},
    {name = "eye_up", label = "Eyes above the neck", unit = "game units", default = 0.1,
     min = -0.2, max = 0.3, step = 0.01},
    {name = "eye_forward", label = "Eyes forward", unit = "game units", default = 0.05,
     min = -0.2, max = 0.3, step = 0.01},
    {name = "yaw", label = "Yaw offset", unit = "deg", default = 0, min = -180, max = 180,
     step = 1},
    {name = "smoothing", label = "Smoothing (-1: the Camera Anchor setting)", default = -1,
     min = -1, max = 0.95, step = 0.05},
    {name = "hide_radius", label = "Hide the head within", unit = "game units", default = 0.4,
     min = 0, max = 1, step = 0.01},
    {name = "hide_below", label = "Down to", unit = "game units", default = 0.02, min = 0,
     max = 0.2, step = 0.005,
     description = "How far under the head joint a hidden draw's centre can be (his shirt's are "
       .. "0.05 under it and lower)."},
  },
}

local BALL = 0x805BC9A0
local APE_IN_BALL = 0x104
local POSITION, OFFSET, ROTATION = 0x258, 0x264, 0x288
local HEAD = 0x1234
local CAMERA = 0x8054E1A4
local MODE, STEP = 0x8054DC30, 0x8054DC34
local PAUSE = 0x805BC474
local BALL_FLAG = "GM2.hide_ball"
-- The ball's vertex shader families (its clear shell, its coloured halves and the ring between
-- them): centred around AiAi's head, kept out of the head's hide. The profile's "Ball (first
-- person)" entries skip them under BALL_FLAG instead.
local BALL_SHADERS = {"decd2752d1819f21", "9fc7ced51dbeed23", "d9bde28650721402"}

local function apply_options()
  local upm = settings.upm
  vr.set_camera_anchor_options{
    rotation = settings.rotation == 1 and "fixed" or "level", yaw = settings.yaw,
    up = settings.eye_up / upm, forward = settings.eye_forward / upm, upm = upm,
    smoothing = settings.smoothing >= 0 and settings.smoothing or nil,
    hide_radius = settings.hide_radius, hide_below = settings.hide_below,
    hide_keep = BALL_SHADERS,
    stick = settings.stick == 1 and "camera" or "facing",
    up_axis = "y", forward_axis = "-z",
  }
end

function on_load()
  apply_options()
end

function on_setting_changed()
  apply_options()
end

function on_unload()
  vr.set_flag(BALL_FLAG, false)
end

-- a * b, 3x4 affine matrices as 12 numbers, rows first.
local function mul(a, b)
  local r = {}
  for i = 0, 2 do
    for j = 1, 4 do
      local v = a[i * 4 + 1] * b[j] + a[i * 4 + 2] * b[4 + j] + a[i * 4 + 3] * b[8 + j]
      if j == 4 then v = v + a[i * 4 + 4] end
      r[i * 4 + j] = v
    end
  end
  return r
end

-- AiAi's root in the world, from his position, offset and quaternion, or nil.
local function root(ape)
  local px, py, pz = mem.f32s(ape + POSITION, 3)
  local ox, oy, oz = mem.f32s(ape + OFFSET, 3)
  local x, y, z, w = mem.f32s(ape + ROTATION, 4)
  if not (px and ox and w) then return nil end
  local n = x * x + y * y + z * z + w * w
  if n < 0.9 or n > 1.1 then return nil end
  return {
    1 - 2 * (y * y + z * z), 2 * (x * y - z * w), 2 * (x * z + y * w), px + ox,
    2 * (x * y + z * w), 1 - 2 * (x * x + z * z), 2 * (y * z - x * w), py + oy,
    2 * (x * z - y * w), 2 * (y * z + x * w), 1 - 2 * (x * x + y * y), pz + oz,
  }
end

-- Whether the view goes in AiAi's head at this step of the game.
local function in_play()
  if mem.u32(MODE) ~= 2 then return false end
  local step = mem.u32(STEP) or 0
  if settings.events == 1 then
    return step >= 0x32 and step <= 0x3B
  end
  return step == 0x32 or step == 0x33
end

function on_frame()
  local ape = in_play() and mem.u32(BALL + APE_IN_BALL)
  local skeleton = ape and mem.valid(ape, ROTATION + 0x10) and mem.u32(ape)
  local r = skeleton and root(ape)
  if not (r and mem.valid(skeleton + HEAD, 0x30)) then
    vr.set_flag(BALL_FLAG, false)
    return
  end
  -- The pause menu reads the stick to pick.
  vr.set_camera_anchor_stick(((mem.u32(PAUSE) or 0) & 8) == 0)
  local head = mul(r, {mem.f32s(skeleton + HEAD, 12)})
  mem.write_f32s(mem.scratch, table.unpack(r))
  local anchored = vr.set_camera_anchor_matrices(head, CAMERA, "view", mem.scratch)
  vr.set_flag(BALL_FLAG, anchored and settings.hide_ball and vr.camera_anchor_active())
end
