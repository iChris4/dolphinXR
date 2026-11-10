-- Sonic Adventure 2: Battle (NTSC-U): frame interpolation takes the game's camera from the game.
--
-- Frame interpolation draws every game frame again at the headset's (or the monitor's) rate,
-- with the camera and the moving objects blended between the game's last two frames. Without
-- help it estimates the camera's motion from the level's pieces that did not move. That works in
-- most stages, but not where few pieces are drawn: Pyramid Cave's tunnels are one or two big
-- pieces, and Sonic's own pieces outnumber them, so the estimate found no camera in up to a sixth
-- of the frames there, and in those in-between images the floor jumped up at the camera. This
-- patch reads the camera's view every field: the matcher keeps the motion between two views that
-- the level's pieces moved by exactly (their matrices, or the vertices of the meshes the game
-- transforms itself), so it is only used where it is the camera's, and the estimate stays where
-- no view read agrees. Where both find a camera they agree (Radical Highway, Prison Lane, Green
-- Forest, Wild Canyon: every frame).
--
-- Memory (NTSC-U, found with the agent server):
-- - [803AE0C0] (r13-0x7200): Ninja's matrix stack base, [803AE0C4] (r13-0x71FC): the current
--   matrix (80114F0C, the transform of the culling tests, reads it). The stack is in the locked
--   cache (0xE0000000).
-- - 80112C58 sets the camera: it copies the camera (position, direction, roll) to 802D7140, builds
--   the view in the base (8011242C: a look-at, then the roll) and makes the base current. Called
--   twice a frame with the same camera. The level and the objects push a copy of it, so a field
--   reads the view of the frame drawn or being drawn.
--
-- SPDX-License-Identifier: GPL-2.0-or-later

patch = {
  title = "Interpolation camera",
  author = "DolphinXR",
  version = "1.0",
  description = "Frame interpolation moves the world with the game's own camera, checked against "
    .. "the level, instead of estimating it from the draws: in Pyramid Cave's tunnels the floor "
    .. "no longer jumps at the camera. Only used while Frame Interpolation is on (in VR or on a "
    .. "monitor).",
  games = {"GSNE8P"},
  -- It only reads the camera: it also runs while a movie (TAS input) plays.
  read_only = true,
}

local STACK_BASE = 0x803AE0C0
-- The culling transform's load of the current matrix (lwz r3, -0x71FC(r13)), and the end of the
-- view's build: the base made current (lwz r0, -0x7200(r13); stw r0, -0x71FC(r13)).
local SIGNATURE = {{0x80114F20, 0x806D8E04}, {0x801124CC, 0x800D8E00}, {0x801124D0, 0x900D8E04}}
local LOCKED_CACHE = 0xE0000000
local LOCKED_CACHE_SIZE = 0x4000

local view = {0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0}
local warned = false

local function is_this_game()
  for _, word in ipairs(SIGNATURE) do
    if mem.u32(word[1]) ~= word[2] then
      return false
    end
  end
  return true
end

-- Whether the rows are a rotation that is not the identity (2D screens leave the base so).
local function is_camera(m)
  for r = 0, 2 do
    local x, y, z = m[r * 4 + 1], m[r * 4 + 2], m[r * 4 + 3]
    if not (math.abs(x * x + y * y + z * z - 1) < 1e-3) then
      return false
    end
  end
  return not (m[1] == 1 and m[6] == 1 and m[11] == 1 and m[4] == 0 and m[8] == 0 and m[12] == 0)
end

function on_frame()
  if not is_this_game() then
    if not warned then
      warn("unexpected code at 80114F20 or 801124CC: is this Sonic Adventure 2: Battle NTSC-U?")
      warned = true
    end
    return
  end
  local base = mem.u32(STACK_BASE)
  if not base or base < LOCKED_CACHE or base >= LOCKED_CACHE + LOCKED_CACHE_SIZE or
     base % 4 ~= 0 then
    return
  end
  local m1, m2, m3, m4, m5, m6, m7, m8, m9, m10, m11, m12 = mem.f32s(base, 12)
  if not m12 then
    return
  end
  view[1], view[2], view[3], view[4] = m1, m2, m3, m4
  view[5], view[6], view[7], view[8] = m5, m6, m7, m8
  view[9], view[10], view[11], view[12] = m9, m10, m11, m12
  if is_camera(view) then
    vr.set_interpolation_camera(view)
  end
end
