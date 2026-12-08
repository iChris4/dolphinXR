-- Sonic Adventure DX (NTSC-U): first-person view.
--
-- With Camera Anchor on (VR settings, or its hotkey), the VR camera is at the character's eyes,
-- level and turning with them, so the game's camera, which swings around them, no longer moves the
-- view. The view follows the character's root (the point at their feet that the game moves and
-- turns), raised to their eyes: the head bobs when they run, and a view following it would too.
-- The head is hidden by position: the draws centred around the head point (the head, the quills, the
-- eyes and the muzzle, whatever the pose); by default the whole body while running, when the arms
-- swing and the legs wheel in front of the eyes. The stick is turned so that up runs where the
-- character faces (or the game's camera, a setting), except in the pause menu. Only in an action
-- stage, an adventure field or a trial: the menus keep the game's camera.
--
-- A field can fall between the character's update and the camera's, and the frame the engine
-- draws may be one before or after the field's: an anchor composed at the field then puts the view
-- a frame of motion away from the drawn character (at full speed, 20 units behind him: his back
-- and quills in front of the eyes, outside the hidden region). So the patch records each frame's
-- pair in a ring: the game's view, built at the end of the camera's update with the game's own
-- Ninja calls, and the character's root, recorded again after the character's move (the game moves
-- the players after the camera and draws after both), with the command FIFO's write pointer
-- (vr.set_camera_anchor_frames). The anchor is composed from the newest pair, and the engine moves
-- it onto the pair of the frame it draws.
--
-- Memory (NTSC-U, found with the agent server):
-- - 807A82A0: the players' objects (PlayerPtrs); a player's EntityData1 at [object + 0x20], with
--   its rotation (three ints, 65536 to a turn) at + 0x14 and its position at + 0x20 (at its feet).
--   It faces its +X turned by minus its Y rotation. Sonic's eyes are 7.4 units above his feet and
--   1.45 ahead standing, and about as far running (his head 0.6 to 1.2 units ahead of the root
--   after the move at 11 units a frame; version 1.0 moved the view up to 5 units ahead as he ran:
--   it read the root before the move).
-- - 802EE5D0: the camera's update. r30 is the camera's EntityData1 (its rotation at + 0x14, its
--   position at + 0x20), which it moves to this frame's place; 806B49C0 keeps the camera of the
--   frame before. The game's world -> view matrix is Rz(-z) Rx(-x) Ry(-y) T(-position): Ninja
--   keeps no copy of it between frames (its matrix stack, in the locked cache, is changed in place
--   for each object). The update ends at 802EEB70 (also its early exit), hooked.
-- - 8004AFDC, 8004B3E0, 8004AF5C: njRotateZ, njRotateX, njRotateY(matrix, angle): the matrix times
--   the rotation, the angle an int (65536 to a turn), through sinf and cosf. 8004AAC8 and 8004B388:
--   njUnitMatrix(matrix) and njTranslate(matrix, x, y, z) without their null checks (they touch
--   only float registers). The game builds the frame's view with them in the matrix stack's base
--   right after the camera's update.
-- - 803A4D0C: the players' move (r30 = a player's EntityData1): adds the speed to the position; its
--   exit at 803A6BE0 is hooked. It runs after the camera's update, before the frame's draws.
-- - 80845938: the game mode (4 action stage, 5 adventure field, 9 trial, 12 menus).
-- - 807AE658: -1 while the pause menu is open, 0 in play.
--
-- SPDX-License-Identifier: GPL-2.0-or-later

patch = {
  title = "First-person view",
  author = "DolphinXR",
  version = "1.1",
  description = "With Camera Anchor on, the VR camera is at the character's eyes: level, turning "
    .. "with them whatever the game's camera does, the head hidden. For Sonic Adventure DX NTSC-U.",
  games = {"GXSE8P"},
  revision = 0,
  -- The cave, then the ring of frame pairs it records at the camera's update.
  scratch = 0x460,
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
-- Version 1.0's cave was here too (a savestate may return into it).
local CAVE = S + 0xA0
-- The ring of frame pairs (CameraAnchorMath::FramePairs): per entry + 0 a sequence number, + 4
-- the FIFO's write pointer, + 8 the game's view (world -> view), + 0x38 the character's root
-- (its feet, turned by its yaw), + 0x68 the sequence number again.
local RING = S + 0x300
local ENTRY = 0x70
local ENTRIES = 3
-- The last sequence number, then the cave's saved r3, r4 and the player's EntityData1.
local RING_N = RING + ENTRIES * ENTRY
local SAVE = RING_N + 4
-- The camera's update (802EE5D0, r30 = the camera's EntityData1, which it moves to this frame's
-- place) ends at 802EEB70 (also its early exit): hooked there.
local HOOK = 0x802EEB70
local HOOK_ORIGINAL = 0xE3E10058  -- psq_l f31, 0x58(r1), 0, 0
-- The players' move (803A4D0C: r30 = the player's EntityData1, its position plus its speed)
-- exits at 803A6BE0: hooked there too.
local MOVE_HOOK = 0x803A6BE0
local MOVE_HOOK_ORIGINAL = 0x7F43D378  -- mr r3, r26
-- The root subroutine and the move's cave, after the camera's cave.
local ROOT_CODE = S + 0x200
local MOVE_CODE = S + 0x260
local NJ_UNIT, NJ_TRANSLATE = 0x8004AAC8, 0x8004B388
local NJ_ROTATE_Z, NJ_ROTATE_X, NJ_ROTATE_Y = 0x8004AFDC, 0x8004B3E0, 0x8004AF5C
local SIGNATURE = {{0x802EE5D0, 0x9421FFA0}, {0x802EE6A8, 0xD004000C}, {0x802EEB94, 0x4E800020},
                   {NJ_ROTATE_Z + 0x2C, 0x3880007A}, {NJ_ROTATE_X + 0x2C, 0x38800078},
                   {NJ_ROTATE_Y + 0x2C, 0x38800079}, {NJ_UNIT, 0xC02D81D4},
                   {NJ_TRANSLATE, 0xC00D81DC}, {0x803A6BBC, 0xD01E0020},
                   {0x803A6BFC, 0x4E800020}}
-- Faster than this (game units a frame) the character runs: its arms swing and its legs
-- wheel in front of its eyes.
local RUNNING = 4
local body_hidden = false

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

local caves = nil

-- r6 = a sequence number -> r31 = its entry (r5 = the scratch).
local function entry_pointer(o)
  return string.format("li r7, %d\ndivwu r9, r6, r7\nmullw r9, r9, r7\nsubf r9, r9, r6\n", ENTRIES) ..
    string.format("mulli r9, r9, 0x%X\naddi r31, r5, %s\nadd r31, r31, r9\n", ENTRY, o(RING))
end

-- The code: {address, words} blocks.
-- - At ROOT_CODE, a subroutine: the root of the entry in r31 (+ 0x38) from the player saved at
--   SAVE + 8: T(its feet) Ry(minus its Y rotation), with Ninja's njUnitMatrix, njTranslate and
--   njRotateY.
-- - At CAVE, jumped to from the camera's update's last instructions: records the frame's pair in
--   the next entry of the ring (the view Rz(-z) Rx(-x) Ry(-y) T(-position) of the camera this
--   update placed, as the game builds it for the frame's draws, and the player's root), then runs
--   the replaced instruction. The function restores r30, r31, f30, f31 and the link register
--   after the cave, so the cave keeps the entry in r31 across its calls; r3 and r4 are saved
--   around them.
-- - At MOVE_CODE, jumped to from the players' move's exit: the game moves the player after the
--   camera's update and draws the frame after both, so when the move was the player's it records
--   the root again in the newest entry (its second sequence number cleared meanwhile, so that no
--   one reads it half written). The function restores r15 to r31, f31 and the link register.
local function cave_blocks()
  local o = function(address) return string.format("0x%X", address - S) end
  local function assemble(text, base, limit)
    local words, err = asm.assemble(text, base)
    if not words then error("assembling the cave at " .. mem.hex(base) .. ": " .. err) end
    assert(base + #words * 4 <= limit, "the cave at " .. mem.hex(base) .. " does not fit")
    return {base, words}
  end

  local root = "stwu r1, -16(r1)\nmflr r0\nstw r0, 20(r1)\n" ..
    string.format("addi r3, r31, 0x38\nbl `0x%X`\n", NJ_UNIT) ..
    load_address("r5", S) .. "lwz r8, " .. o(SAVE + 8) .. "(r5)\n" ..
    "lfs f1, 0x20(r8)\nlfs f2, 0x24(r8)\nlfs f3, 0x28(r8)\n" ..
    string.format("addi r3, r31, 0x38\nbl `0x%X`\n", NJ_TRANSLATE) ..
    string.format("lwz r4, 0x18(r8)\nneg r4, r4\naddi r3, r31, 0x38\nbl `0x%X`\n", NJ_ROTATE_Y) ..
    "lwz r0, 20(r1)\nmtlr r0\naddi r1, r1, 16\nblr\n"

  local function rotate(base, angle, call)
    return string.format("addi r3, r31, 8\nlwz r4, 0x%X(%s)\nneg r4, r4\nbl `0x%X`\n", angle, base,
                         call)
  end
  local camera = load_address("r5", S) ..
    "stw r3, " .. o(SAVE) .. "(r5)\nstw r4, " .. o(SAVE + 4) .. "(r5)\n" ..
    load_address("r8", PLAYERS) ..
    "lwz r8, 0(r8)\ncmpwi r8, 0\nbeq done\nlwz r8, 0x20(r8)\ncmpwi r8, 0\nbeq done\n" ..
    "stw r8, " .. o(SAVE + 8) .. "(r5)\n" ..
    -- The entry: RING + (n % ENTRIES) * ENTRY, n the new sequence number.
    "lwz r6, " .. o(RING_N) .. "(r5)\naddi r6, r6, 1\nstw r6, " .. o(RING_N) .. "(r5)\n" ..
    entry_pointer(o) .. "stw r6, 0(r31)\n" ..
    -- The FIFO's write pointer (PI_FIFO_WPTR): this frame's commands come after it.
    "lis r7, -0x3400\nlwz r7, 0x3014(r7)\nstw r7, 4(r31)\n" ..
    string.format("addi r3, r31, 8\nbl `0x%X`\n", NJ_UNIT) ..
    rotate("r30", 0x1C, NJ_ROTATE_Z) .. rotate("r30", 0x14, NJ_ROTATE_X) ..
    rotate("r30", 0x18, NJ_ROTATE_Y) ..
    "lfs f1, 0x20(r30)\nlfs f2, 0x24(r30)\nlfs f3, 0x28(r30)\nfneg f1, f1\nfneg f2, f2\n" ..
    string.format("fneg f3, f3\naddi r3, r31, 8\nbl `0x%X`\n", NJ_TRANSLATE) ..
    string.format("bl `0x%X`\n", ROOT_CODE) ..
    "lwz r6, 0(r31)\nstw r6, 0x68(r31)\n" ..
    "done:\n" .. load_address("r5", S) ..
    "lwz r3, " .. o(SAVE) .. "(r5)\nlwz r4, " .. o(SAVE + 4) .. "(r5)\n" ..
    "psq_l f31, 0x58(r1), 0, 0\n" .. string.format("b `0x%X`\n", HOOK + 4)

  local move = load_address("r5", S) .. load_address("r8", PLAYERS) ..
    "lwz r8, 0(r8)\ncmpwi r8, 0\nbeq done\nlwz r8, 0x20(r8)\ncmpw r8, r30\nbne done\n" ..
    "stw r8, " .. o(SAVE + 8) .. "(r5)\n" ..
    "lwz r6, " .. o(RING_N) .. "(r5)\ncmpwi r6, 0\nbeq done\n" .. entry_pointer(o) ..
    "lwz r7, 0x68(r31)\ncmpw r7, r6\nbne done\n" ..
    "li r0, 0\nstw r0, 0x68(r31)\n" ..
    string.format("bl `0x%X`\n", ROOT_CODE) ..
    "lwz r6, 0(r31)\nstw r6, 0x68(r31)\n" ..
    "done:\nmr r3, r26\n" .. string.format("b `0x%X`\n", MOVE_HOOK + 4)

  return {assemble(camera, CAVE, ROOT_CODE), assemble(root, ROOT_CODE, MOVE_CODE),
          assemble(move, MOVE_CODE, RING)}
end

local function is_hooked(hook, original, target)
  local word = mem.u32(hook)
  return word == original or word == asm.branch(hook, target, false)
end

local function is_this_game()
  for _, word in ipairs(SIGNATURE) do
    if mem.u32(word[1]) ~= word[2] then return false end
  end
  return is_hooked(HOOK, HOOK_ORIGINAL, CAVE) and is_hooked(MOVE_HOOK, MOVE_HOOK_ORIGINAL, MOVE_CODE)
end

local installed = false

local function install()
  if not is_this_game() then
    installed = false
    return
  end
  caves = caves or cave_blocks()
  for _, block in ipairs(caves) do mem.ensure_code(block[1], block[2]) end
  if mem.u32(HOOK) ~= asm.branch(HOOK, CAVE, false) then
    -- A fresh ring (the scratch may hold another layout's data); the periodic check below must
    -- not clear it, or a field would find no pair.
    for address = RING, SAVE + 8, 4 do mem.write_u32(address, 0) end
    mem.write_code(HOOK, asm.branch(HOOK, CAVE, false))
    log("hooked the camera's update, cave at", mem.hex(CAVE))
  end
  if mem.u32(MOVE_HOOK) ~= asm.branch(MOVE_HOOK, MOVE_CODE, false) then
    mem.write_code(MOVE_HOOK, asm.branch(MOVE_HOOK, MOVE_CODE, false))
  end
  installed = true
end

local function uninstall()
  if mem.u32(HOOK) == asm.branch(HOOK, CAVE, false) then
    mem.write_code(HOOK, HOOK_ORIGINAL)
  end
  if mem.u32(MOVE_HOOK) == asm.branch(MOVE_HOOK, MOVE_CODE, false) then
    mem.write_code(MOVE_HOOK, MOVE_HOOK_ORIGINAL)
  end
  installed = false
end

function on_load()
  apply_options()
  vr.set_camera_anchor_frames(RING, ENTRIES)
  install()
end

function on_state_loaded()
  installed = false
  install()
end

function on_unload()
  uninstall()
end

-- The entry of sequence number k if it is complete, or nil.
local function complete_entry(k)
  if k <= 0 then return nil end
  local entry = RING + (k % ENTRIES) * ENTRY
  if mem.u32(entry) == k and mem.u32(entry + 0x68) == k then return entry end
  return nil
end

-- The newest pair the caves recorded completely, and its sequence number, or nil.
local function newest_pair()
  local n = mem.u32(RING_N)
  if not n or n == 0 then return nil end
  for back = 0, ENTRIES - 1 do
    local entry = complete_entry(n - back)
    if entry then return entry, n - back end
  end
  return nil
end

-- The character's motion over one game frame: the larger of the last two steps between pairs (a
-- field can fall between the camera's update and the move, the newest pair's root then still
-- the last frame's), 0 when they are not recorded or one is a jump (a teleport, a level change).
local function speed_at(k)
  local speed = 0
  local x1, y1, z1 = nil
  for back = 0, 2 do
    local entry = complete_entry(k - back)
    if not entry then break end
    local x, _, _, _, y, _, _, _, z = mem.f32s(entry + 0x44, 9)
    if not z then break end
    if x1 then
      local step = math.sqrt((x - x1) ^ 2 + (z - z1) ^ 2)
      if step < 100 and step > speed then speed = step end
    end
    x1, y1, z1 = x, y, z
  end
  return speed
end

local fields = 0

function on_frame()
  fields = fields + 1
  if not installed or fields % 30 == 0 then install() end
  local player = PLAY_MODES[mem.u32(GAME_MODE) or 0] and mem.u32(PLAYERS)
  local pair, k = nil, nil
  if player and player ~= 0 and installed then pair, k = newest_pair() end
  -- The root: a yaw at the character's feet (it faces its +X turned by minus its Y rotation).
  local c, _, s, px, _, _, _, py, _, _, _, pz = nil
  if pair then c, _, s, px, _, _, _, py, _, _, _, pz = mem.f32s(pair + 0x38, 12) end
  if not pz then return end
  set_body_hidden(settings.body == 2 or (settings.body == 1 and speed_at(k) > RUNNING))

  -- The anchor point: above the root (its +X is the facing).
  local head = {c, 0, s, px, 0, 1, 0, py + anchor_height(), -s, 0, c, pz}

  vr.set_camera_anchor_stick((mem.u32(PAUSED) or 0) == 0)
  vr.set_camera_anchor_matrices(head, pair + 8, "view", pair + 0x38)
end
