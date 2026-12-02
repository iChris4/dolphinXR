-- Super Monkey Ball (NTSC-U): first-person view from AiAi's head.
--
-- With Camera Anchor on (VR settings, or its hotkey), the VR camera sits in AiAi's head: his head
-- joint, read from his skeleton and placed with his root, composed with the game camera's view
-- matrix. The view is level and turns with AiAi, so the game camera's swings and the stage tilt no
-- longer move it. His head is hidden while the view is inside it, by position: his face changes
-- its parts with his expressions, so the draws centred around his head joint are hidden (the head,
-- ears, tuft and face are above 0.035 under it; his body starts 0.06 under it). The ball can be
-- hidden too. The stick is turned so that up rolls where AiAi faces (or the game's camera).
--
-- Memory (NTSC-U rev 0, found with the agent server):
-- - 802B3A70: player 1's ape (AiAi). + 0x00: his skeleton (two alternate; this one is drawn),
--   + 0x30: his position (the ball's centre), + 0x3C: an offset (0, -0.12, 0), + 0x60: his
--   orientation, a quaternion (x, y, z, w): a yaw, he faces his -X.
-- - Skeleton + 0x85E8: the joints' matrices in his space, 0x238 bytes apart; joint 4 (+ 0x8EC8)
--   is the head: its origin at his neck.
-- - 801EEF00: the camera (eye, target...); + 0x144 (801EF044): its world -> view matrix.
-- - 801EEC70: 0 in a game (play, goal, replay, the next floor), 3 in the menus and their messages
--   (AiAi's ape keeps its last values there).
-- - 801EECDC: 1 at "Ready", 2 while the player controls AiAi, then 3, 4 and 0 at the goal (0
--   through the celebration, the replay and the next floor's introduction).
-- - 802F1EE0: 8 while the pause menu is open, 0 in play.
--
-- SPDX-License-Identifier: GPL-2.0-or-later

patch = {
  title = "First-person view",
  author = "DolphinXR",
  version = "1.1",
  description = "With Camera Anchor on, the VR camera is in AiAi's head: level, turning with AiAi "
    .. "whatever the game's camera does. For Super Monkey Ball NTSC-U.",
  games = {"GMBE8P"},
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
       .. "goal (he jumps and spins) and back at the next \"Ready\". AiAi's head: always."},
    {name = "stick", label = "Stick forward", type = "choice",
     options = {"AiAi's facing", "The game's camera"}, default = 0,
     description = "What up on the stick rolls toward."},
    {name = "upm", label = "Units per meter", default = 0.35, min = 0.1, max = 3.2, step = 0.01,
     description = "The world's scale around AiAi: 0.35 puts his eyes about 1.2 m above the "
       .. "floor; the game's profile uses 3.15."},
    {name = "eye_up", label = "Eyes above the neck", unit = "game units", default = 0.08,
     min = -0.2, max = 0.3, step = 0.01},
    {name = "eye_forward", label = "Eyes forward", unit = "game units", default = 0.04,
     min = -0.2, max = 0.3, step = 0.01},
    {name = "yaw", label = "Yaw offset", unit = "deg", default = 0, min = -180, max = 180,
     step = 1},
    {name = "smoothing", label = "Smoothing (-1: the Camera Anchor setting)", default = -1,
     min = -1, max = 0.95, step = 0.05},
    {name = "hide_radius", label = "Hide the head within", unit = "game units", default = 0.4,
     min = 0, max = 1, step = 0.01},
    {name = "hide_below", label = "Down to", unit = "game units", default = 0.045, min = 0,
     max = 0.2, step = 0.005,
     description = "How far under the head joint a hidden draw's centre can be (his body's are "
       .. "0.06 under it and lower)."},
  },
}

local APE = 0x802B3A70
local JOINTS = 0x85E8
local JOINT_SIZE = 0x238
local HEAD = 4
local CAMERA = 0x801EF044
local GAME_MODE = 0x801EEC70
local PLAY_STATE = 0x801EECDC
local PAUSE = 0x802F1EE0
local BALL_FLAG = "GMB.hide_ball"
-- The ball's vertex shader families (its shell and its gloss; its pixel shaders change with each
-- floor's lighting): centred around AiAi's head, kept out of the head's hide. The profile's "Ball
-- (first person)" entries skip them under BALL_FLAG instead. The ring between the shell's halves
-- shares its family with AiAi's eyes on some floors: the head's hide takes it.
local BALL_SHADERS = {"decd2752d1819f21", "9edcade3e8a01e51"}

local function apply_options()
  local upm = settings.upm
  vr.set_camera_anchor_options{
    rotation = settings.rotation == 1 and "fixed" or "level", yaw = settings.yaw,
    up = settings.eye_up / upm, forward = settings.eye_forward / upm, upm = upm,
    smoothing = settings.smoothing >= 0 and settings.smoothing or nil,
    hide_radius = settings.hide_radius, hide_below = settings.hide_below,
    hide_keep = BALL_SHADERS,
    stick = settings.stick == 1 and "camera" or "facing",
    up_axis = "y", forward_axis = "-x",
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
local function root()
  local px, py, pz = mem.f32s(APE + 0x30, 3)
  local ox, oy, oz = mem.f32s(APE + 0x3C, 3)
  local x, y, z, w = mem.f32s(APE + 0x60, 4)
  if not (px and ox and w) then return nil end
  local n = x * x + y * y + z * z + w * w
  if n < 0.9 or n > 1.1 then return nil end
  return {
    1 - 2 * (y * y + z * z), 2 * (x * y - z * w), 2 * (x * z + y * w), px + ox,
    2 * (x * y + z * w), 1 - 2 * (x * x + z * z), 2 * (y * z - x * w), py + oy,
    2 * (x * z - y * w), 2 * (y * z + x * w), 1 - 2 * (x * x + y * y), pz + oz,
  }
end

function on_frame()
  -- Only in a game (the menus keep AiAi's last values), and unless the user prefers the game's
  -- camera there, not at the goal and in replays.
  local state = mem.u32(PLAY_STATE)
  local skeleton = mem.u32(GAME_MODE) == 0 and
                   (settings.events == 1 or state == 1 or state == 2) and mem.u32(APE)
  local r = skeleton and root()
  if not (r and mem.valid(skeleton + JOINTS, HEAD * JOINT_SIZE + 0x30)) then
    vr.set_flag(BALL_FLAG, false)
    return
  end
  -- The pause menu reads the stick to pick.
  vr.set_camera_anchor_stick(((mem.u32(PAUSE) or 0) & 8) == 0)
  local head = mul(r, {mem.f32s(skeleton + JOINTS + HEAD * JOINT_SIZE, 12)})
  mem.write_f32s(mem.scratch, table.unpack(r))
  local anchored = vr.set_camera_anchor_matrices(head, CAMERA, "view", mem.scratch)
  vr.set_flag(BALL_FLAG, anchored and settings.hide_ball and vr.camera_anchor_active())
end
