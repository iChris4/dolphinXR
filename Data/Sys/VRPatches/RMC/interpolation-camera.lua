-- Mario Kart Wii (PAL and NTSC-U): frame interpolation takes the game's camera from the game.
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
-- Memory (the same as the first-person patch's): 802BBAB4 (PAL), 802B7734 (NTSC-U): g3d's camera
-- state, + 2 the bank (u16), the race camera's world -> view matrix at + bank + 0x34, written as
-- the frame is drawn: at a field it holds the frame drawn last's, which is what the matcher
-- wants.
--
-- SPDX-License-Identifier: GPL-2.0-or-later

patch = {
  title = "Interpolation camera",
  author = "DolphinXR",
  version = "1.0",
  description = "Frame interpolation moves the world with the game's own camera instead of "
    .. "estimating it from the draws, so the karts far ahead do not move the course and the "
    .. "objects in front. Only used while Frame Interpolation is on (in VR or on a monitor).",
  games = {"RMCP01", "RMCE01"},
  -- It only reads the camera: it also runs while a movie (TAS input) plays.
  read_only = true,
}

local CAMERAS = {RMCP01 = 0x802BBAB4, RMCE01 = 0x802B7734}

local camera = nil

function on_load()
  camera = CAMERAS[game.id()]
  if not camera then
    warn("no address for", game.id())
  end
end

function on_frame()
  if not camera then
    return
  end
  local bank = mem.u16(camera + 2)
  if bank and bank < 0x100 then
    vr.set_interpolation_camera(camera + bank + 0x34)
  end
end
