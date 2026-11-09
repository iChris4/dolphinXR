-- Sonic Adventure DX (NTSC-U): frame interpolation takes the game's camera from the game.
--
-- Frame interpolation draws every game frame again at the headset's (or the monitor's) rate,
-- with the camera and the moving objects blended between the game's last two frames. Without
-- help it estimates the camera's motion from the draws that did not move; Sonic, the objects and
-- the effects that follow the camera can outnumber the level's pieces, and the estimate then
-- takes another motion than the camera's in a few frames a second. This patch reads the camera's
-- view every field: the matcher keeps the motion between two views that the level's pieces moved
-- by exactly (the game draws each piece as the view times the piece's own transform, so no draw
-- has the view alone, unlike Sonic Heroes).
--
-- Memory (NTSC-U, found with the agent server):
-- - [800C45B4]: Ninja's current matrix (8004B530, the transform of the culling tests, reads it at
--   8004B53C); [800C45B0]: the matrix stack's base. The stack is in the locked cache (0xE0000000).
--   The game sets the base to the camera's view (world -> view, a GameCube Mtx) and transforms it
--   in place for each object, so a field between two frames reads the view, and a field while the
--   game draws (a busy scene: Mystic Ruins) reads some object's matrix. The matcher keeps only a
--   motion between two views read that the level's pieces moved by exactly, so those are harmless.
--   Videos and 2D screens leave the base the identity: no camera then.
-- - Not used: 800A7B00, another copy of the view, holds other matrices at more fields; the copies
--   on the heap are objects'.
--
-- SPDX-License-Identifier: GPL-2.0-or-later

patch = {
  title = "Interpolation camera",
  author = "DolphinXR",
  version = "1.0",
  description = "Frame interpolation moves the world with the game's own camera instead of "
    .. "estimating it from the draws, so the level stays in one piece while the camera follows "
    .. "Sonic. Only used while Frame Interpolation is on (in VR or on a monitor).",
  games = {"GXSE8P"},
  -- It only reads the camera: it also runs while a movie (TAS input) plays.
  read_only = true,
}

local STACK_BASE = 0x800C45B0
-- The culling transform's load of the current matrix pointer (addi r5, r5, 0x45B4; lwz r5, 0(r5)).
local SIGNATURE = {{0x8004B53C, 0x38A545B4}, {0x8004B540, 0x80A50000}}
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

-- Whether the rows are a rotation that is not the identity.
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
      warn("unexpected code at 8004B53C: is this Sonic Adventure DX NTSC-U?")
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
