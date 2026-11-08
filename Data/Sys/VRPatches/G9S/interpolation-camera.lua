-- Sonic Heroes (NTSC-U): frame interpolation takes the game's camera from the game.
--
-- Frame interpolation draws every game frame again at the headset's (or the monitor's) rate,
-- with the camera and the moving objects blended between the game's last two frames. Without
-- help it estimates the camera's motion from the draws that did not move; in Heroes the team's
-- parts move with the camera and can outnumber the level's pieces, and the estimate sometimes
-- takes another motion than the camera's. This patch reads the camera every field: the matcher
-- then finds which draws are the level (those drawn with the camera's view alone) and moves the
-- world with the game's own camera.
--
-- Memory (found with the agent server):
-- - 802B908C: the game camera's position; 802B90D8, 802B90DC and 802B90E0: its pitch, yaw and roll
--   (32-bit integers, 65536 a turn, not always wrapped). RenderWare's camera is built from them
--   every frame: [803ECD24] is the RwCamera, its frame's LTM (+ 4, then + 0x50) holds
--   at = (-sin yaw cos pitch, sin pitch, -cos yaw cos pitch), right = (-cos yaw, 0, sin yaw) and
--   up = at x right turned by the roll about at (right' = cos roll right - sin roll up,
--   up' = cos roll up + sin roll right), and the position. At a field they hold the frame drawn
--   just before. (802B9098, the vector to what the camera looks at, gives the same axes up to the
--   angles' rounding: not exactly enough.)
-- - The camera's begin-update (801AC6A4) inverts the LTM into RenderWare's view matrix (803EDB8C),
--   and 801AD0AC makes the GX position matrix of each draw from it: the level's pieces are drawn
--   with the view alone. The GX view's rows are (-right, right . position), (up, -up . position)
--   and (-at, at . position).
-- - The RwCamera cannot be read at a field: the game draws its 2D overlay with the same camera, its
--   frame set to identity (and RenderWare's view matrix with it).
--
-- SPDX-License-Identifier: GPL-2.0-or-later

patch = {
  title = "Interpolation camera",
  author = "DolphinXR",
  version = "1.0",
  description = "Frame interpolation moves the world with the game's own camera instead of "
    .. "estimating it from the draws, so the level stays in one piece while the camera moves "
    .. "with the team. Only used while Frame Interpolation is on (in VR or on a monitor).",
  games = {"G9SE8P"},
  -- It only reads the camera: it also runs while a movie (TAS input) plays.
  read_only = true,
}

local POSITION = 0x802B908C
local ANGLES = 0x802B90D8  -- pitch, yaw, roll
local TO_RADIANS = 2 * math.pi / 65536

local view = {0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0}

function on_frame()
  local px, py, pz = mem.f32s(POSITION, 3)
  local pitch, yaw, roll = mem.s32(ANGLES), mem.s32(ANGLES + 4), mem.s32(ANGLES + 8)
  if not pz or not roll then
    return
  end
  local sp, cp = math.sin(pitch * TO_RADIANS), math.cos(pitch * TO_RADIANS)
  local sy, cy = math.sin(yaw * TO_RADIANS), math.cos(yaw * TO_RADIANS)
  local sr, cr = math.sin(roll * TO_RADIANS), math.cos(roll * TO_RADIANS)
  local ax, ay, az = -sy * cp, sp, -cy * cp
  -- Without the roll: right = (-cos yaw, 0, sin yaw), up = at x right.
  local rx0, rz0 = -cy, sy
  local ux0, uy0, uz0 = ay * rz0, az * rx0 - ax * rz0, -ay * rx0
  local rx, ry, rz = cr * rx0 - sr * ux0, -sr * uy0, cr * rz0 - sr * uz0
  local ux, uy, uz = cr * ux0 + sr * rx0, cr * uy0, cr * uz0 + sr * rz0
  view[1], view[2], view[3], view[4] = -rx, -ry, -rz, rx * px + ry * py + rz * pz
  view[5], view[6], view[7], view[8] = ux, uy, uz, -(ux * px + uy * py + uz * pz)
  view[9], view[10], view[11], view[12] = -ax, -ay, -az, ax * px + ay * py + az * pz
  vr.set_interpolation_camera(view)
end
