-- Sonic Adventure DX (NTSC-U): first-person view.
--
-- With Camera Anchor on (VR settings, or its hotkey), the VR camera is at the character's eyes,
-- level and turning with them, so the game's camera, which swings around them, no longer moves the
-- view. The view follows the character's root (the point at their feet that the game moves and
-- turns), raised to their eyes and moved ahead as they run (the game draws a running character
-- leaning ahead of its root): the head bobs when they run, and a view following it would too. The
-- head is hidden by position: the draws centred around the head point (the head, the quills, the
-- eyes and the muzzle, whatever the pose); by default the whole body while running, when the arms
-- swing and the legs wheel in front of the eyes. The stick is turned so that up runs where the
-- character faces (or the game's camera, a setting), except in the pause menu. Only in an action
-- stage, an adventure field or a trial: the menus keep the game's camera.
--
-- A field can fall between the character's update and the camera's, and an anchor composed from
-- both then mixes two frames (the view jumped by a frame of motion, into the head or behind it).
-- So a cave at the end of the camera's update copies the camera and the player of that update,
-- and the anchor is composed from the copy. The camera's distance to a fast character still
-- changes from one frame to the next, and the frame the engine draws may be the one after the
-- copy: at full speed the head point can miss the drawn head by a few units.
--
-- Memory (NTSC-U, found with the agent server):
-- - 807A82A0: the players' objects (PlayerPtrs); a player's EntityData1 at [object + 0x20], with
--   its rotation (three ints, 65536 to a turn) at + 0x14 and its position at + 0x20 (at its feet).
--   It faces its +X turned by minus its Y rotation. Sonic's eyes are 7.4 units above his feet and
--   1.45 ahead standing; running, he is drawn ahead of his root: his eyes 2.9 ahead at a speed of
--   2.85 units a frame, 4.8 at 9.4, 6.4 at 18.5 (and 6 to 6.6 up).
-- - 802EE5D0: the camera's update. r30 is the camera's EntityData1 (its rotation at + 0x14, its
--   position at + 0x20), which it moves to this frame's place; 806B49C0 keeps the camera of the
--   frame before. The game's world -> view matrix is Rz(-z) Rx(-x) Ry(-y) T(-position): Ninja
--   keeps no copy of it between frames (its matrix stack, in the locked cache, is changed in place
--   for each object). The update ends at 802EEB70 (also its early exit), hooked.
-- - 80845938: the game mode (4 action stage, 5 adventure field, 9 trial, 12 menus).
-- - 807AE658: -1 while the pause menu is open, 0 in play.
--
-- SPDX-License-Identifier: GPL-2.0-or-later

patch = {
  title = "First-person view",
  author = "DolphinXR",
  version = "1.0",
  description = "With Camera Anchor on, the VR camera is at the character's eyes: level, turning "
    .. "with them whatever the game's camera does, the head hidden. For Sonic Adventure DX NTSC-U.",
  games = {"GXSE8P"},
  revision = 0,
  -- The game's view matrix and the character's root, written each field for the anchor; the
  -- camera and the character the cave copies at the camera's update; the cave.
  scratch = 0x180,
  -- From the bottom of the scratch area: the game's other patches (wide culling, interpolation
  -- scopes) keep the blocks savestates made before this patch expect (their caves run in them).
  scratch_low = true,
  settings = {
    {name = "rotation", label = "View rotation", type = "choice", options = {"Level", "Fixed"},
     default = 0,
     description = "Level: turns with the character, the game's camera does not move the view. "
       .. "Fixed: the headset does all the turning."},
    {name = "stick", label = "Stick forward", type = "choice",
     options = {"The character's facing", "The game's camera"}, default = 0,
     description = "What up on the stick runs toward."},
    {name = "upm", label = "Units per meter", default = 5, min = 1, max = 25, step = 0.5,
     description = "The world's scale around the character: 5 puts Sonic's eyes about 1.5 m above "
       .. "the floor; the game's profile uses 25 (his own size)."},
    {name = "head_height", label = "Head above the feet", unit = "game units", default = 7,
     min = 2, max = 16, step = 0.1,
     description = "The head point: the view is placed from it and the head hidden around it."},
    {name = "eye_up", label = "Eyes above the head point", unit = "game units", default = 0.2,
     min = -3, max = 3, step = 0.1},
    {name = "eye_forward", label = "Eyes forward", unit = "game units", default = 3, min = -3,
     max = 6, step = 0.1,
     description = "Ahead of the head point: just in front of the face, which the head point may "
       .. "miss by a little at full speed."},
    {name = "yaw", label = "Yaw offset", unit = "deg", default = 0, min = -180, max = 180,
     step = 1},
    {name = "smoothing", label = "Smoothing (-1: the Camera Anchor setting)", default = -1,
     min = -1, max = 0.95, step = 0.05},
    {name = "body", label = "Body", type = "choice",
     options = {"Visible", "Hidden while running", "Hidden"}, default = 1,
     description = "Running, the character's arms swing and its legs wheel in front of its eyes: "
       .. "the whole body is hidden then by default. The head is always hidden."},
    {name = "hide_radius", label = "Hide the head within", unit = "game units", default = 3.5,
     min = 0, max = 8, step = 0.1},
    {name = "hide_below", label = "Down to", unit = "game units", default = 2.2, min = 0, max = 6,
     step = 0.1,
     description = "How far under the head point a hidden draw's centre can be (the muzzle drops "
       .. "to 1.6 under it while running; the chest is 1.8 under it standing)."},
  },
}

local PLAYERS = 0x807A82A0
local GAME_MODE = 0x80845938
local PLAY_MODES = {[4] = true, [5] = true, [9] = true}
local PAUSED = 0x807AE658
local S = mem.scratch
local VIEW = S
local ROOT = S + 0x30
-- The cave's copy, at the end of the camera's update: a sequence number, the camera's rotation and
-- position, the player's, the sequence number again (0 without a player).
local SEQ = S + 0x60
local CAMERA_COPY = S + 0x64
local PLAYER_COPY = S + 0x7C
local SEQ_END = S + 0x94
local CAVE = S + 0xA0
-- The camera's update (802EE5D0, r30 = the camera's EntityData1, which it moves to this frame's
-- place) ends at 802EEB70 (also its early exit): hooked there.
local HOOK = 0x802EEB70
local HOOK_ORIGINAL = 0xE3E10058  -- psq_l f31, 0x58(r1), 0, 0
local SIGNATURE = {{0x802EE5D0, 0x9421FFA0}, {0x802EE6A8, 0xD004000C}, {0x802EEB94, 0x4E800020}}
-- The character's position at the last field, for its motion.
local last = nil
-- Faster than this (game units per field) the character runs: its arms swing and its legs
-- wheel in front of its eyes.
local RUNNING = 4
local body_hidden = false
-- How far ahead of its root the character is drawn, at most, and the speed (game units a frame)
-- that gives 63 % of it.
local LEAN_MAX, LEAN_SPEED = 5, 6
local lean = 0

-- While the body is hidden, the hidden region is centred in the body instead of the head (the
-- anchor point moves there, the eyes stay where they are): Sonic's body is within 6.5 units of a
-- point 4 units above his feet, arms and legs swinging, and the anchor point may miss it by a few
-- units at full speed; things farther than that still show.
local BODY_CENTER, BODY_RADIUS = 4, 8

-- The anchor point's height above the feet.
local function anchor_height()
  return body_hidden and BODY_CENTER or settings.head_height
end

local function apply_options()
  local upm = settings.upm
  local radius = body_hidden and BODY_RADIUS or settings.hide_radius
  local below = body_hidden and BODY_RADIUS or settings.hide_below
  local eye_up = settings.head_height + settings.eye_up - anchor_height()
  vr.set_camera_anchor_options{
    rotation = settings.rotation == 1 and "fixed" or "level", yaw = settings.yaw,
    up = eye_up / upm, forward = settings.eye_forward / upm, upm = upm,
    smoothing = settings.smoothing >= 0 and settings.smoothing or nil,
    hide_radius = radius, hide_below = below,
    stick = settings.stick == 1 and "camera" or "facing",
    up_axis = "y", forward_axis = "x",
  }
end

local function set_body_hidden(hidden)
  if hidden ~= body_hidden then
    body_hidden = hidden
    apply_options()
  end
end

function on_setting_changed()
  apply_options()
end

local function load_address(register, address)
  local hi = (address >> 16) & 0xFFFF
  if hi >= 0x8000 then hi = hi - 0x10000 end
  return string.format("lis %s, %d\nori %s, %s, 0x%X\n", register, hi, register, register,
                       address & 0xFFFF)
end

local cave = nil

-- Jumped to from the camera's update's last instructions: copies the camera's and the player's
-- rotation and position between two sequence numbers, then runs the replaced instruction.
-- Registers the function no longer needs: r5 to r8 (volatile; it returns nothing).
local function cave_words()
  local o = function(address) return string.format("0x%X", address - S) end
  local text = load_address("r5", S) ..
    "lwz r6, " .. o(SEQ) .. "(r5)\naddi r6, r6, 1\nstw r6, " .. o(SEQ) .. "(r5)\n"
  for i = 0, 5 do
    text = text .. string.format("lwz r7, 0x%X(r30)\nstw r7, %s(r5)\n", 0x14 + i * 4,
                                 o(CAMERA_COPY + i * 4))
  end
  text = text .. load_address("r8", PLAYERS) ..
    "lwz r8, 0(r8)\ncmpwi r8, 0\nbeq none\nlwz r8, 0x20(r8)\ncmpwi r8, 0\nbeq none\n"
  for i = 0, 5 do
    text = text .. string.format("lwz r7, 0x%X(r8)\nstw r7, %s(r5)\n", 0x14 + i * 4,
                                 o(PLAYER_COPY + i * 4))
  end
  text = text .. "stw r6, " .. o(SEQ_END) .. "(r5)\nb done\nnone:\nli r7, 0\nstw r7, " ..
    o(SEQ_END) .. "(r5)\ndone:\npsq_l f31, 0x58(r1), 0, 0\n" ..
    string.format("b `0x%X`\n", HOOK + 4)
  local words, err = asm.assemble(text, CAVE)
  if not words then error("assembling the cave: " .. err) end
  assert(CAVE + #words * 4 <= S + mem.scratch_size, "the cave does not fit")
  return words
end

local function is_this_game()
  for _, word in ipairs(SIGNATURE) do
    if mem.u32(word[1]) ~= word[2] then return false end
  end
  local hook = mem.u32(HOOK)
  return hook == HOOK_ORIGINAL or hook == asm.branch(HOOK, CAVE, false)
end

local installed = false

local function install()
  if not is_this_game() then
    installed = false
    return
  end
  cave = cave or cave_words()
  mem.ensure_code(CAVE, cave)
  if mem.ensure_code(HOOK, asm.branch(HOOK, CAVE, false)) then
    log("hooked the camera's update, cave at", mem.hex(CAVE))
  end
  installed = true
end

local function uninstall()
  if mem.u32(HOOK) == asm.branch(HOOK, CAVE, false) then
    mem.write_code(HOOK, HOOK_ORIGINAL)
  end
  installed = false
end

function on_load()
  apply_options()
  install()
end

function on_state_loaded()
  installed = false
  install()
end

function on_unload()
  uninstall()
end

-- 65536 to a turn, in radians.
local function angle(v)
  return (v % 65536) * (2 * math.pi / 65536)
end

local function rot_x(a)
  local c, s = math.cos(a), math.sin(a)
  return {1, 0, 0, 0, c, -s, 0, s, c}
end

local function rot_y(a)
  local c, s = math.cos(a), math.sin(a)
  return {c, 0, s, 0, 1, 0, -s, 0, c}
end

local function rot_z(a)
  local c, s = math.cos(a), math.sin(a)
  return {c, -s, 0, s, c, 0, 0, 0, 1}
end

-- a * b, 3x3 matrices as 9 numbers, rows first.
local function mul3(a, b)
  local r = {}
  for i = 0, 2 do
    for j = 1, 3 do
      r[i * 3 + j] = a[i * 3 + 1] * b[j] + a[i * 3 + 2] * b[3 + j] + a[i * 3 + 3] * b[6 + j]
    end
  end
  return r
end

-- The cave's last copy: the camera's and the player's rotation and position, from one update.
local function copy()
  local seq, seq_end = mem.u32(SEQ), mem.u32(SEQ_END)
  if not seq or seq == 0 or seq ~= seq_end then return nil end
  local w = {}
  for i = 0, 5 do w[i + 1] = mem.s32(CAMERA_COPY + i * 4) end
  local cpx, cpy, cpz = mem.f32s(CAMERA_COPY + 12, 3)
  local rx, ry, rz = mem.s32(PLAYER_COPY), mem.s32(PLAYER_COPY + 4), mem.s32(PLAYER_COPY + 8)
  local px, py, pz = mem.f32s(PLAYER_COPY + 12, 3)
  if not (cpx and px) then return nil end
  return {w[1], w[2], w[3], cpx, cpy, cpz}, {rx, ry, rz, px, py, pz}
end

local fields = 0

function on_frame()
  fields = fields + 1
  if not installed or fields % 30 == 0 then install() end
  local player = PLAY_MODES[mem.u32(GAME_MODE) or 0] and mem.u32(PLAYERS)
  local camera, character = nil, nil
  if player and player ~= 0 and installed then camera, character = copy() end
  if not camera then
    last = nil
    lean = 0
    return
  end
  local cx, cy, cz, cpx, cpy, cpz = table.unpack(camera)
  local _, ry, _, px, py, pz = table.unpack(character)

  -- The motion of the last field, unless it was a jump (a teleport, a level change).
  local mx, mz = 0, 0
  if last then
    mx, mz = px - last[1], pz - last[3]
    if mx * mx + mz * mz > 100 * 100 then mx, mz = 0, 0 end
  end
  last = {px, py, pz}
  local speed = math.sqrt(mx * mx + mz * mz)
  set_body_hidden(settings.body == 2 or (settings.body == 1 and speed > RUNNING))
  -- Running, the character is drawn leaning ahead of its root: Sonic's head 0.9 units ahead at a
  -- speed of 2.85 units a frame, 3.3 at 9.4, 4.8 at 18.5 (his eyes 1.45 ahead standing, 6.4 at
  -- 18.5). The anchor point follows.
  local target = LEAN_MAX * (1 - math.exp(-speed / LEAN_SPEED))
  lean = lean + (target - lean) * 0.5

  -- The game's view: Rz(-z) Rx(-x) Ry(-y), then the camera's position.
  local v = mul3(rot_z(-angle(cz)), mul3(rot_x(-angle(cx)), rot_y(-angle(cy))))
  mem.write_f32s(VIEW,
    v[1], v[2], v[3], -(v[1] * cpx + v[2] * cpy + v[3] * cpz),
    v[4], v[5], v[6], -(v[4] * cpx + v[5] * cpy + v[6] * cpz),
    v[7], v[8], v[9], -(v[7] * cpx + v[8] * cpy + v[9] * cpz))

  -- The character's root: a yaw (it faces its +X turned by minus its Y rotation) at its feet;
  -- the anchor point is above it.
  local yaw = -angle(ry)
  local c, s = math.cos(yaw), math.sin(yaw)
  local h = anchor_height()
  mem.write_f32s(ROOT, c, 0, s, px, 0, 1, 0, py, -s, 0, c, pz)
  -- The anchor point: above the root, ahead of it by the lean (its +X is the facing).
  local ax, az = px + c * lean, pz - s * lean
  local head = {c, 0, s, ax, 0, 1, 0, py + h, -s, 0, c, az}

  vr.set_camera_anchor_stick((mem.u32(PAUSED) or 0) == 0)
  vr.set_camera_anchor_matrices(head, VIEW, "view", ROOT)
end
