-- Mario Kart Wii (every version): frame interpolation takes the game's camera from the game.
--
-- Frame interpolation draws every game frame again at the headset's (or the monitor's) rate,
-- with the camera and the moving objects blended between the game's last two frames. Without
-- help it estimates the camera's motion from the draws, and the world is the farthest group of
-- draws that moved alike: the karts far ahead, 30000 units away, which the game moves every few
-- frames (and steadily at times), were taken for the world while the course stood still. The
-- camera then jumped by their motion, and the item boxes, the boat and the other moving objects
-- in front jumped off their course in the pictures between the frames. This patch reads the
-- camera every field: the matcher finds the frames' course (drawn with the camera's view alone)
-- and moves the world with the game's own camera.
--
-- Memory (the same as the first-person patch's): 802BBAB4 (PAL; the other versions' below): g3d's
-- camera state, + 2 the bank (u16), the race camera's world -> view matrix at + bank + 0x34,
-- written as the frame is drawn: at a field it holds the frame drawn last's, which is what the
-- matcher wants.
--
-- SPDX-License-Identifier: GPL-2.0-or-later

patch = {
  title = "Interpolation camera",
  author = "DolphinXR",
  version = "1.1",
  description = "Frame interpolation moves the world with the game's own camera instead of "
    .. "estimating it from the draws, so the karts far ahead do not move the course and the "
    .. "objects in front. Only used while Frame Interpolation is on (in VR or on a monitor).",
  -- Every version, and the mods, which have IDs of their own (RMCEA2...).
  games = {"RMC"},
  -- It only reads the camera: it also runs while a movie (TAS input) plays.
  read_only = true,
}

-- Each version's camera state, and g3d's view matrix function: its first words tell which version
-- runs. A mod keeps the addresses of the version it was made from, whatever its ID.
local REGIONS = {
  {camera = 0x802BBAB4, code = 0x80066AA0},  -- PAL
  {camera = 0x802B7734, code = 0x80066A00},  -- NTSC-U
  {camera = 0x802BB434, code = 0x800669C0},  -- NTSC-J
  {camera = 0x802A9AB4, code = 0x80066B00},  -- NTSC-K
}

local camera = nil

-- "stwu r1, -0xA0(r1)"; (the first-person patch's hook); "stw r0, 0xA4(r1); stfd f31, 0x90(r1)".
local function find_camera()
  for _, r in ipairs(REGIONS) do
    if mem.u32(r.code) == 0x9421FF60 and mem.u32(r.code + 8) == 0x900100A4 and
       mem.u32(r.code + 12) == 0xDBE10090 then
      return r.camera
    end
  end
  return nil
end

function on_load()
  camera = find_camera()
end

function on_frame()
  if not camera then
    -- The game's code may not be in memory yet.
    camera = game.field() % 60 == 0 and find_camera() or nil
    return
  end
  local bank = mem.u16(camera + 2)
  if bank and bank < 0x100 then
    vr.set_interpolation_camera(camera + bank + 0x34)
  end
end
