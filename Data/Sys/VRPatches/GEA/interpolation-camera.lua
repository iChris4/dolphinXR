-- Skies of Arcadia Legends (NTSC-U): frame interpolation takes the camera from the game.
--
-- Frame interpolation draws every game frame again at the headset's (or the monitor's) rate,
-- with the camera and the moving objects blended between the game's last two frames. This game
-- transforms every mesh itself (each draw's matrix is the identity), so without help the camera's
-- motion is estimated from the meshes' vertices; Vyse running among the room's few wall pieces, or
-- a battle's characters and effects, leave no motion shared by enough of them in a few frames a
-- second (up to all of them in a battle), and those frames were blended without a camera. This
-- patch reads the camera's view every field: the matcher keeps the motion between two views read
-- that the room's meshes moved by exactly.
--
-- Its battle camera holds still, then swoops in (a 49 degree turn, then half of it each frame) or
-- starts a sweep from still: "jumps" tells the matcher that only a jump to another shot is a cut,
-- not a change of the camera's travel, which took three frames of each move for cuts.
--
-- Memory (NTSC-U, found with the agent server):
-- - The game's matrix stack (80347EA0: 16-byte header, the matrices 0x40 apart): [80347EB0] is its
--   base, [80347EB4] the current matrix (r13 - 0x686C). Each frame the game builds the camera's
--   view (world -> view, a GameCube Mtx) in the base, PSMTXIdentity, PSMTXCopy then PSMTXConcat
--   (8029CEC0, which multiplies onto the current matrix), and pushes the objects' matrices above it.
--   A field between two frames reads the view; one while the game rebuilds it reads another
--   matrix, which the matcher leaves out.
-- - Not used: 80346470, a scratch matrix that often holds the view's rotation.
--
-- SPDX-License-Identifier: GPL-2.0-or-later

patch = {
  title = "Interpolation camera",
  author = "DolphinXR",
  version = "1.0",
  description = "Frame interpolation moves the world with the game's own camera instead of "
    .. "estimating it from the meshes, so the room and the battles stay in one piece while the "
    .. "camera moves. Only used while Frame Interpolation is on (in VR or on a monitor).",
  games = {"GEAE8P"},
  -- It only reads the camera: it also runs while a movie (TAS input) plays.
  read_only = true,
}

local STACK_BASE = 0x80347EB0
-- 8029CED8: lwz r5, -0x686C(r13) (the current matrix); 8029CEF0: bl PSMTXConcat.
local SIGNATURE = {{0x8029CED8, 0x80AD9794}, {0x8029CEF0, 0x4BF9BC71}}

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
      warn("unexpected code at 8029CED8: is this Skies of Arcadia Legends NTSC-U?")
      warned = true
    end
    return
  end
  local base = mem.u32(STACK_BASE)
  if not base or base < 0x80000000 or base >= 0x81800000 or base % 4 ~= 0 then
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
    vr.set_interpolation_camera(view, "view", "jumps")
  end
end
