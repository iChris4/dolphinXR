-- Sonic Adventure DX (NTSC-U): the game state the VR profile's overrides follow.
--
-- Raises an override flag every field, from the game's mode, for the entries of the Sys profile
-- (GameSettingsVR/GXSE8P.ini) to condition on:
--   GXS.menu   a 2D screen: the logos, the videos and the menus (title, main menu, character and
--              stage select, options). The profile shows the whole frame on the virtual screen
--              then, the character select's 3D models with the rest.
-- The game draws its 2D in perspective, with the sprites of a menu spread between 10 and 53000
-- units from the camera to sort them, so no draw state tells a menu from a level by itself.
--
-- Memory (NTSC-U, found with the agent server):
-- - 80845938: the game mode, as SADX PC's GameMode: 1 the logos, 8 a video, 12 the menus,
--   4 an action stage, 5 an adventure field, 9 a trial.
--
-- SPDX-License-Identifier: GPL-2.0-or-later

patch = {
  title = "Game state for the VR profile",
  author = "DolphinXR",
  version = "1.0",
  description = "Reads the game's mode so that the profile's VR overrides show the logos, the "
    .. "videos and the menus on the virtual screen.",
  games = {"GXSE8P"},
  revision = 0,
  -- It only reads the game: it also runs while a movie (TAS input) plays.
  read_only = true,
}

local GAME_MODE = 0x80845938
local SCREEN_MODES = {[1] = true, [8] = true, [12] = true}

function on_frame()
  vr.set_flag("GXS.menu", SCREEN_MODES[mem.u32(GAME_MODE) or 0] == true)
end

function on_unload()
  vr.set_flag("GXS.menu", false)
end
