-- Mario Kart Wii (every version): first-person view from the driver's seat.
--
-- With Camera Anchor on (VR settings, or its hotkey), the VR camera sits at your driver's eyes,
-- behind the steering wheel or the handlebar, at a life-size scale: the cockpit view of
-- Wiicompiled VR (Mario Kart Wii's static recompilation), whose design this patch follows. The
-- seat follows the kart's simulation, never the game's chase camera, and never the animated
-- vehicle: the chassis bounces and spins when it is hit, the seat does not. It is placed with the
-- camera the frame is drawn with (the game's camera state is a frame late at the interrupt: the
-- view ran ahead of the kart by a frame of motion, sideways in drifts).
-- - Your driver's body sits still in the seat, in the pose it drives straight with (as Wiicompiled's
--   seated torso): its animations lean it 25 to 40 cm into drifts and turns and back on a boost,
--   which took the body out from under the view. "Your driver in turns" can let it lean. Its hands
--   still turn the wheel or the handlebar: they go where the game's animation puts them in the
--   kart, at the end of arms solved from the shoulders that sit still. The kart's wheel, which the
--   game draws still, turns with them.
-- - The race's intro (the course preview) keeps the game's camera; first person starts with the
--   countdown.
-- - Clicking the right thumbstick switches between first person and the game's camera, for the
--   race in progress only; the next race starts on the default camera.
-- - As a Bullet Bill the game's camera returns, unless "Bullet Bill" says to ride inside.
-- - Your driver's head is hidden while the view is in it (or the whole driver, or nothing).
-- - Split-screen races, spectating and the menus keep the game's camera.
--
-- Memory (PAL RMCP01 addresses, from Wiicompiled VR and the Mario Kart Wii decompilation; the
-- other versions' from Wiicompiled's and mkw-sp's region tables; the objects' layouts are the
-- same). PAL and NTSC-U were checked live, NTSC-J and NTSC-K were not:
-- - RaceConfig [809BD728]: + 0x24 the race's players (u8), + 0x26 its local players (u8),
--   + 0xB84 the racer shown on the first screen (u8), + 0x38 + i * 0xF0 racer i's type (u32,
--   0 = a local player).
-- - RaceManager [809BD730] + 0x28: the race's stage (0 the course preview, 1 the countdown).
-- - KartObjectManager [809C18F8] + 0x20: the karts; [kart] is its accessor:
--   + 0x00 KartSettings (+ 0 is a bike, + 0x1C the driver's seat: height and depth),
--   + 0x04 KartState (+ 0x08 bit 22 a trick; + 0x0C bit 27 a Bullet Bill; + 0x88 the steering),
--   + 0x08 the body (+ 0x1C its animated matrix, + 0x90 the physics: + 0x9C its pose, + 4 the
--   dynamics, + 0x68 the position; + 0xA8 and + 0xD8 the hands' grips on the wheel, in the body's
--   frame; + 0x238 a bike's handlebar, its matrix at + 0x1C; + 0x7C its models, + 0x0C the MDL0),
--   + 0x14 the driver (+ 0x6C its models, + 0x78 its placement in the kart, + 0x100 a Mii's head),
--   + 0x28 the movement (+ 0x5C the driving direction, without spins and tricks; + 0x164 the
--   player's scale: a lightning strike, a mega mushroom),
--   + 0x2C the damage (+ 0x1C its type, all ones while undamaged).
-- - The driver's models: + 0x0C the MDL0, + 0x14 and + 0x18 two g3d ScnMdl (each behind a
--   pointer), drawn in turn, one frame each (+ 0x10 the current one). A ScnMdl: + 0xE8 its MDL0,
--   + 0xEC its bones' world matrices, + 0xF4 their view matrices. The head bone is "face_1"; the
--   eyes are the vertices of the position array named "..._eye..." (not a Mii's), in its space.
-- - A Mii's head (driver + 0x100) has the same layout, its models' view matrix at + 0x110.
-- - The frame drawn after a video interrupt shows the simulation that interrupt reads: the
--   kart's position as the driver's view matrices are computed is the one read there, and so is
--   the camera they are computed with.
-- - g3d's view matrix function 80066AA0: r3 the view matrices to compute (a model's buffers in
--   turn: ScnMdl + 0x100 their number, + 0x101 the current one, + 0x102 the matrices), r5 the
--   world matrices they come from, r7 their number, r8 the camera (a copy on the stack). The game
--   poses the driver's model from its animation just before, and reads and writes its world
--   matrices at other times: a pose to hold goes in the patch's own memory. The drivers have 15
--   to 20 matrices (one per bone, Rosalina's 19 with a blend of leg bones), Peach and Daisy the
--   most: their head has two hair bones (d_hair, p_hair). Every driver's arms are the same three
--   bones a side, with none under the wrist: arm_l1, arm_l2, wrist_l1 (and _r).
-- - 802BBAB4: g3d's camera state: + 2 the bank (u16), the race camera's world -> view matrix at
--   + bank + 0x34, written as the frame is drawn: at the interrupt it is the frame before's, by
--   a frame of the chase camera's motion behind. The view cave copies the camera of the
--   driver's view matrices instead; this one stands in while the driver is not drawn.
-- - The hiding caves change view matrices only, after the game computed them for the GPU, so
--   nothing the game itself reads changes: 80066D70 in the g3d function that computes a model's
--   view matrices (80066AA0), and 800C0AA4 in the one that sets a Mii head's (800C0A70). The view
--   cave at the start of 80066AA0 (80066AA4) only reads the game's memory, and changes the
--   function's arguments for the driver's model while it sits still.
--
-- SPDX-License-Identifier: GPL-2.0-or-later

patch = {
  title = "First-person cockpit",
  author = "DolphinXR",
  version = "1.4",
  description = "With Camera Anchor on, the VR camera is at your driver's eyes, behind the wheel, "
    .. "at life size; it follows the kart, not the game's camera. The right thumbstick click "
    .. "switches to the game's camera for the race. For every version of Mario Kart Wii.",
  -- Every version, and the mods, which have IDs of their own (RMCEA2...).
  games = {"RMC"},
  -- The heading frame, the caves and their data, the draw's camera, the seated pose (POSE_MAX
  -- matrices).
  scratch = 0x7D0,
  -- Camera anchors of earlier profiles ("Element Draw 61": Mario Kart Midnight's).
  conflicts = {texture = {"Mario Face"}, elements = {"Element Draw 61"}},
  settings = {
    {name = "default_camera", label = "Default camera", type = "choice",
     options = {"First person", "Game camera"}, default = 0,
     description = "The camera each race starts on, once its intro is over."},
    {name = "click", label = "Right thumbstick click switches the camera", type = "bool",
     default = true,
     description = "For the race in progress only. Leave it off if the click is bound to a game "
       .. "button (the Quest Touch GameCube profile binds it to Z)."},
    {name = "rotation", label = "View rotation", type = "choice",
     options = {"Level", "Climb", "Full"}, default = 1,
     description = "Level: the horizon stays level, the view turns with the kart. Climb: slopes "
       .. "and wheelies tip the view too, banking never rolls it. Full: the kart's whole "
       .. "orientation, banking included."},
    {name = "lean", label = "Your driver in turns", type = "choice",
     options = {"Sits still", "Leans, the view with it", "Leans, the view stays"}, default = 0,
     description = "Sits still: your driver's body keeps the pose it drives straight with, so it "
       .. "stays under the view. Leans, the view with it: the view follows "
       .. "its sideways lean in turns and drifts (20 to 40 cm). Leans, the view stays: the body "
       .. "leans away from the view."},
    {name = "hands", label = "Its hands turn the wheel", type = "bool", default = true,
     description = "The hands steer as the game animates them, and the kart's wheel turns with "
       .. "them (it never turns in the game). Off: the wheel stays still, and so do the hands of "
       .. "a driver that sits still."},
    {name = "hide", label = "Hide", type = "choice",
     options = {"The driver's head", "The whole driver", "Nothing"}, default = 0,
     description = "Your own driver only, while the view is in the seat."},
    {name = "bullet", label = "Bullet Bill", type = "choice",
     options = {"Game camera", "Ride inside"}, default = 0},
    {name = "upm", label = "World scale", unit = "units/m", default = 100, min = 50, max = 250,
     step = 5,
     description = "Game units per meter at the driver's seat; tall characters and a mega "
       .. "mushroom enlarge it."},
    {name = "up", label = "Up", unit = "m", default = 0, min = -0.3, max = 0.3, step = 0.01},
    {name = "forward", label = "Forward", unit = "m", default = 0, min = -0.3, max = 0.3,
     step = 0.01},
  },
}

-- The addresses of each version (the objects' layouts are the same). A mod keeps those of the
-- version it was made from, whatever its ID.
local REGIONS = {
  {name = "PAL", race_config = 0x809BD728, race_manager = 0x809BD730, karts = 0x809C18F8,
   camera = 0x802BBAB4, body_hook = 0x80066D70, face_hook = 0x800C0AA4, view_hook = 0x80066AA4},
  {name = "NTSC-U", race_config = 0x809B8F68, race_manager = 0x809B8F70, karts = 0x809BD110,
   camera = 0x802B7734, body_hook = 0x80066CD0, face_hook = 0x800C0A04, view_hook = 0x80066A04},
  {name = "NTSC-J", race_config = 0x809BC788, race_manager = 0x809BC790, karts = 0x809C0958,
   camera = 0x802BB434, body_hook = 0x80066C90, face_hook = 0x800C09C4, view_hook = 0x800669C4},
  {name = "NTSC-K", race_config = 0x809ABD68, race_manager = 0x809ABD70, karts = 0x809AFF38,
   camera = 0x802A9AB4, body_hook = 0x80066DD0, face_hook = 0x800C0B04, view_hook = 0x80066B04},
}

local MDL0 = 0x4D444C30
local BULLET_BILL = 1 << 27
local TRICK = 1 << 22
local ROTATIONS = {"Level", "Climb", "Full"}

local S = mem.scratch
local HEADING = S + 0x00          -- the heading frame (12 floats)
local ARMED = S + 0x30            -- not 0: the caves hide
local TARGET = S + 0x34           -- where the hidden matrices go: the head's, as a byte offset
local SLOTS = S + 0x38            -- the body's 2 models: view matrices start, end, ids 0-31, 32-63
local SLOT_SIZE = 0x10
local SLOT_COUNT = 2
local FACES = S + 0x58            -- a Mii's 2 face models: the address of their view matrix
local BODY_CAVE = S + 0x60
local FACE_CAVE = S + 0x150
-- The driver's draw: + 0 the seated pose's matrices (0: the game's pose), + 4 and + 0xC its two
-- models' view matrix buffers (start, end), + 0x14 the kart body's matrix, + 0x18 the player's
-- scale (3 floats), + 0x24 not 0 once the driver's view matrices were computed since the last
-- field (the cave writes their address).
local HOLD = S + 0x1B0
local DRAWN = HOLD + 0x24
local CAMERA = S + 0x1E0          -- the camera the driver's view matrices were computed with
local HOLD_CAMERA = CAMERA + 0x30 -- the camera times the kart's body and scale, at the draw
local VIEW_CAVE = S + 0x240
local POSE = S + 0x380            -- the seated pose: the driver's matrices in the kart body's frame
local POSE_MAX = 23               -- drivers have 15 to 20 (Peach and Daisy 20, Rosalina 19)

local region = nil

-- ---- Small matrix helpers (GameCube Mtx, rows first, 1-based) ----

local function transform(m, x, y, z)
  return m[1] * x + m[2] * y + m[3] * z + m[4], m[5] * x + m[6] * y + m[7] * z + m[8],
         m[9] * x + m[10] * y + m[11] * z + m[12]
end

-- A world point in the frame m (any invertible 3x3, scale included), or nil.
local function to_local(m, x, y, z)
  local ax, ay, az = m[1], m[5], m[9]
  local bx, by, bz = m[2], m[6], m[10]
  local cx, cy, cz = m[3], m[7], m[11]
  -- b x c, c x a, a x b
  local bcx, bcy, bcz = by * cz - bz * cy, bz * cx - bx * cz, bx * cy - by * cx
  local cax, cay, caz = cy * az - cz * ay, cz * ax - cx * az, cx * ay - cy * ax
  local abx, aby, abz = ay * bz - az * by, az * bx - ax * bz, ax * by - ay * bx
  local det = ax * bcx + ay * bcy + az * bcz
  if not (math.abs(det) > 1e-6) then
    return nil
  end
  local dx, dy, dz = x - m[4], y - m[8], z - m[12]
  return (bcx * dx + bcy * dy + bcz * dz) / det, (cax * dx + cay * dy + caz * dz) / det,
         (abx * dx + aby * dy + abz * dz) / det
end

-- a * b (3x4 affine matrices, rows first).
local function compose(a, b)
  local r = {}
  for i = 0, 2 do
    local a1, a2, a3, a4 = a[i * 4 + 1], a[i * 4 + 2], a[i * 4 + 3], a[i * 4 + 4]
    r[i * 4 + 1] = a1 * b[1] + a2 * b[5] + a3 * b[9]
    r[i * 4 + 2] = a1 * b[2] + a2 * b[6] + a3 * b[10]
    r[i * 4 + 3] = a1 * b[3] + a2 * b[7] + a3 * b[11]
    r[i * 4 + 4] = a1 * b[4] + a2 * b[8] + a3 * b[12] + a4
  end
  return r
end

-- The inverse of a 3x4 affine matrix, or nil.
local function invert(m)
  local a, b, c = m[1], m[2], m[3]
  local d, e, f = m[5], m[6], m[7]
  local g, h, i = m[9], m[10], m[11]
  local A, B, C = e * i - f * h, f * g - d * i, d * h - e * g
  local det = a * A + b * B + c * C
  if not (math.abs(det) > 1e-6) then
    return nil
  end
  local r = {A / det, (c * h - b * i) / det, (b * f - c * e) / det, 0,
             B / det, (a * i - c * g) / det, (c * d - a * f) / det, 0,
             C / det, (b * g - a * h) / det, (a * e - b * d) / det, 0}
  for row = 0, 2 do
    r[row * 4 + 4] = -(r[row * 4 + 1] * m[4] + r[row * 4 + 2] * m[8] + r[row * 4 + 3] * m[12])
  end
  return r
end

local function finite(...)
  for i = 1, select("#", ...) do
    local v = select(i, ...)
    if not v or v ~= v or v == math.huge or v == -math.huge then
      return false
    end
  end
  return true
end

-- The n numbers of t are all finite.
local function finite_t(t, n)
  for i = 1, n do
    local v = t[i]
    if not v or v ~= v or v == math.huge or v == -math.huge then
      return false
    end
  end
  return true
end

local function str(address, limit)
  local t = {}
  for i = 0, limit - 1 do
    local c = mem.u8(address + i)
    if not c or c == 0 then
      break
    end
    t[#t + 1] = string.char(c)
  end
  return table.concat(t)
end

-- ---- The hiding caves ----

local function scratch_base()
  local hi = (S >> 16) & 0xFFFF
  if hi >= 0x8000 then hi = hi - 0x10000 end
  return string.format("lis r12, %d\nori r12, r12, 0x%X\n", hi, S & 0xFFFF) ..
         string.format("lwz r0, 0x%X(r12)\ncmpwi r0, 0\nbeq done\n", ARMED - S)
end

-- Collapses a 3x4 matrix at r to its translation: its vertices fall on one point.
local function zero_rotation(r, zero)
  local t = {}
  for _, o in ipairs({0, 4, 8, 16, 20, 24, 32, 36, 40}) do
    t[#t + 1] = string.format("stw %s, %d(%s)\n", zero, o, r)
  end
  return table.concat(t)
end

-- 80066D70: a g3d model's view matrices are done (r15 the array, r19 their number), its normal
-- matrices too, and are about to be flushed for the GPU. For a model of SLOTS (r15 in
-- [start, end)), the matrices whose bit is set lose their rotation and all take the translation
-- of the matrix at TARGET (the head's): their vertices fall on one point. Each on its own
-- translation, a triangle whose corners hang from three hidden bones stayed, between their
-- origins (Peach's and Daisy's head and two hair bones: a triangle in the view).
local function body_cave(hook)
  return scratch_base() ..
    string.format("li r11, 0x%X\n", SLOTS - S) ..
    "slot:\nlwzx r3, r12, r11\naddi r10, r11, 4\nlwzx r4, r12, r10\n" ..
    "cmplw r15, r3\nblt next\ncmplw r15, r4\nbge next\n" ..
    "addi r10, r11, 8\nlwzx r5, r12, r10\naddi r10, r11, 12\nlwzx r6, r12, r10\n" ..
    string.format("lwz r10, 0x%X(r12)\nadd r10, r15, r10\n", TARGET - S) ..
    "lwz r3, 12(r10)\nlwz r4, 28(r10)\nlwz r10, 44(r10)\n" ..
    "mr r7, r15\nli r8, 0\nli r9, 0\n" ..
    "id:\ncmplw r8, r19\nbge next\ncmplwi r8, 64\nbge next\ncmplwi r8, 32\nbge high\n" ..
    "srw r0, r5, r8\nb test\nhigh:\naddi r0, r8, -32\nsrw r0, r6, r0\n" ..
    "test:\nandi. r0, r0, 1\nbeq skip\n" .. zero_rotation("r7", "r9") ..
    "stw r3, 12(r7)\nstw r4, 28(r7)\nstw r10, 44(r7)\n" ..
    "skip:\naddi r7, r7, 48\naddi r8, r8, 1\nb id\n" ..
    string.format("next:\naddi r11, r11, 0x%X\ncmplwi r11, 0x%X\nblt slot\n", SLOT_SIZE,
                  SLOTS - S + SLOT_COUNT * SLOT_SIZE) ..
    string.format("done:\nmr r3, r15\nb `0x%X`\n", hook + 4)
end

-- 800C0AA4: a Mii head model's view matrix was just set (r31 points to it, its normal matrix
-- follows): the face models of FACES lose its rotation.
local function face_cave(hook)
  return scratch_base() ..
    string.format("lwz r0, 0x%X(r12)\ncmplw r31, r0\nbeq zero\n", FACES - S) ..
    string.format("lwz r0, 0x%X(r12)\ncmplw r31, r0\nbne done\n", FACES - S + 4) ..
    "zero:\nli r0, 0\n" .. zero_rotation("r31", "r0") ..
    string.format("done:\nlwz r0, 0x14(r1)\nb `0x%X`\n", hook + 4)
end

-- 80066AA4, at the start of the same function. For the driver's model (r3 in one of HOLD's two
-- ranges): the camera (r8) is copied to CAMERA, the anchor's (the matrix the game's camera state
-- holds at the video interrupt is the frame before's). Holding a pose, the world matrices become
-- the seated pose (r5) and the camera becomes camera * body * scale (r8, computed here from the
-- kart body's matrix as the game is drawing it): view matrices and normal matrices then place the
-- seated driver in the kart of this frame.
local function view_cave(hook)
  local hi = (S >> 16) & 0xFFFF
  if hi >= 0x8000 then hi = hi - 0x10000 end
  local h = HOLD - S
  local t = {string.format("lis r12, %d\nori r12, r12, 0x%X\n", hi, S & 0xFFFF),
    string.format("lwz r0, 0x%X(r12)\ncmplw r3, r0\nblt second\n", h + 4),
    string.format("lwz r0, 0x%X(r12)\ncmplw r3, r0\nblt driver\n", h + 8),
    string.format("second:\nlwz r0, 0x%X(r12)\ncmplw r3, r0\nblt done\n", h + 12),
    string.format("lwz r0, 0x%X(r12)\ncmplw r3, r0\nbge done\n", h + 16),
    string.format("driver:\nstw r3, 0x%X(r12)\naddi r11, r12, 0x%X\n", DRAWN - S, CAMERA - S),
    string.format("lwz r0, 0x%X(r12)\ncmpwi r0, 0\nbne hold\n", h),
    "li r12, 44\ncopy:\nlwzx r0, r8, r12\nstwx r0, r11, r12\naddic. r12, r12, -4\nbge copy\n" ..
    "b done\n",
    string.format("hold:\nlwz r5, 0x%X(r12)\nli r0, 3\nmtctr r0\n", h + 20),
    "row:\nlfs f9, 0(r8)\nlfs f10, 4(r8)\nlfs f11, 8(r8)\nlfs f12, 12(r8)\n" ..
    "stfs f9, 0(r11)\nstfs f10, 4(r11)\nstfs f11, 8(r11)\nstfs f12, 12(r11)\n"}
  for column = 0, 3 do
    local c = column * 4
    t[#t + 1] = string.format("lfs f0, %d(r5)\nfmuls f13, f9, f0\nlfs f0, %d(r5)\n" ..
                              "fmadds f13, f10, f0, f13\nlfs f0, %d(r5)\nfmadds f13, f11, f0, f13\n",
                              c, 16 + c, 32 + c)
    if column < 3 then
      t[#t + 1] = string.format("lfs f0, 0x%X(r12)\nfmuls f13, f13, f0\n", h + 24 + c)
    else
      t[#t + 1] = "fadds f13, f13, f12\n"
    end
    t[#t + 1] = string.format("stfs f13, %d(r11)\n", HOLD_CAMERA - CAMERA + c)
  end
  t[#t + 1] = "addi r8, r8, 16\naddi r11, r11, 16\nbdnz row\n"
  t[#t + 1] = string.format("lwz r5, 0x%X(r12)\naddi r8, r12, 0x%X\n", h, HOLD_CAMERA - S)
  t[#t + 1] = string.format("done:\nmflr r0\nb `0x%X`\n", hook + 4)
  return table.concat(t)
end

-- Each hook: its address, the word it replaces, the code around it (relative to it, the same in
-- both regions), its cave.
local hooks = {}

-- Where the branch at the hook goes, or nil.
local function branch_target(hook, word)
  if not word or word & 0xFC000003 ~= 0x48000000 then
    return nil
  end
  local offset = word & 0x03FFFFFC
  if offset >= 0x02000000 then offset = offset - 0x04000000 end
  return (hook.at + offset) & 0xFFFFFFFF
end

-- A branch to a patch's cave (below 0x80003100, where the game never branches): this patch's,
-- or an earlier version's that a savestate kept, whose caves were elsewhere.
local function cave_branch(hook, word)
  local target = branch_target(hook, word)
  return target ~= nil and target >= 0x80001800 and target < 0x80003100
end

-- Whether the game's code is around a hook. A check's third number masks the word: a call's
-- distance is not the same in every version.
local function signature_fits(hook)
  for _, check in ipairs(hook.signature) do
    local word = mem.u32(hook.at + check[1])
    if not word or word & (check[3] or 0xFFFFFFFF) ~= check[2] then
      return false
    end
  end
  return true
end

local function install()
  for _, hook in ipairs(hooks) do
    local word = mem.u32(hook.at)
    local ok = signature_fits(hook) and (word == hook.original or cave_branch(hook, word))
    if not ok then
      if hook.installed then warn("the game's code changed at", mem.hex(hook.at), ": its cave is off") end
      hook.installed = false
    else
      if not hook.words then
        local words, err = asm.assemble(hook.text(hook.at), hook.cave)
        if not words then error("assembling the cave: " .. err) end
        assert(hook.cave + #words * 4 <= hook.cave_end, "a cave does not fit in its space")
        hook.words = words
      end
      local changed = mem.ensure_code(hook.cave, hook.words)
      changed = mem.ensure_code(hook.at, asm.branch(hook.at, hook.cave)) or changed
      if changed then log("cave installed at", mem.hex(hook.at)) end
      hook.installed = true
    end
  end
end

local function uninstall()
  for _, hook in ipairs(hooks) do
    if branch_target(hook, mem.u32(hook.at)) == hook.cave then
      mem.write_code(hook.at, hook.original)
    end
    hook.installed = false
  end
end

local function installed()
  return hooks[1] ~= nil and hooks[1].installed
end

-- What the caves were last told to hide (written again when it changes, or every second).
local armed = nil

local function disarm()
  armed = nil
  if S ~= 0 then
    mem.write_u32(ARMED, 0)
    for i = 0, SLOT_COUNT - 1 do
      mem.write_u32(SLOTS + i * SLOT_SIZE, 0)
      mem.write_u32(SLOTS + i * SLOT_SIZE + 4, 0)
    end
    mem.write_u32(FACES, 0)
    mem.write_u32(FACES + 4, 0)
    mem.write_u32(TARGET, 0)
    mem.write_u32(HOLD, 0)
  end
end

-- ---- The driver's model: its head, its eyes, the matrices to hide ----

-- What the patch knows of the driver model it last read (keyed by its MDL0).
local model = nil

-- The bone tree and the eye array of a driver's MDL0.
local function read_model(mdl)
  if not mdl or not mem.valid(mdl, 0x50) or mem.u32(mdl) ~= MDL0 then
    return nil
  end
  local version = mem.u32(mdl + 8)
  if version < 8 or version > 11 then
    return nil
  end
  local m = {mdl = mdl, head = nil, head_id = nil, count = 0}
  -- The bones: each one's matrix and parent; the head is "face_1" (or "head").
  local dic = mdl + mem.u32(mdl + 0x14)
  local n = mem.u32(dic + 4) or 0
  if n == 0 or n > 128 or not mem.valid(dic, 8 + (n + 1) * 16) then
    return nil
  end
  local nodes, by_name = {}, {}
  for i = 1, n do
    local e = dic + 8 + i * 16
    local name = str(dic + mem.s32(e + 8), 32)
    local node = dic + mem.s32(e + 12)
    if mem.valid(node, 0xA0) then
      local parent = mem.s32(node + 0x5C)
      nodes[#nodes + 1] = {node = node, id = mem.u32(node + 0x10),
                           parent = parent ~= 0 and node + parent or nil}
      by_name[name] = mem.u32(node + 0x10)
      if not m.head and (name == "face_1" or name == "head" or name == "head1" or name == "face") then
        m.head = node
        m.head_id = mem.u32(node + 0x10)
      end
    end
  end
  -- The matrices: the length of the matrix-to-node table (its offset at + 0x24 of the model's
  -- info, which follows the section offsets and the name).
  local info = mdl + (version >= 10 and 0x4C or 0x40)
  local table_offset = mem.s32(info + 0x24)
  m.count = table_offset and mem.u32(info + table_offset) or 0
  if m.count == 0 or m.count > 64 then
    m.count = #nodes
  end
  -- The head and every bone under it (hair, a cap, a tongue) are hidden with "the head".
  m.head_ids = {}
  if m.head then
    for _, b in ipairs(nodes) do
      local p, depth = b.node, 0
      while p and depth < 32 do
        if p == m.head then
          m.head_ids[#m.head_ids + 1] = b.id
          break
        end
        local parent = mem.s32(p + 0x5C)
        p = parent and parent ~= 0 and p + parent or nil
        depth = depth + 1
      end
    end
  end
  -- The arms: the matrices of the shoulder, the elbow and the wrist, left then right.
  m.arms = {}
  for i, names in ipairs({{"arm_l1", "arm_l2", "wrist_l1"}, {"arm_r1", "arm_r2", "wrist_r1"}}) do
    local ids = {}
    for k, name in ipairs(names) do
      ids[k] = by_name[name]
    end
    if m.arms and ids[1] and ids[2] and ids[3] and math.max(table.unpack(ids)) < m.count then
      m.arms[i] = ids
    else
      m.arms = nil
    end
  end
  -- The eyes: the centre of the "_eye" position array's bounds, in the head bone's space.
  local vd = mdl + mem.u32(mdl + 0x18)
  local vn = mem.u32(vd + 4) or 0
  if vn > 0 and vn <= 64 then
    for i = 1, vn do
      local e = vd + 8 + i * 16
      if str(vd + mem.s32(e + 8), 96):find("_eye", 1, true) then
        local p = vd + mem.s32(e + 12)
        if mem.valid(p, 0x38) and mem.u32(p + 0x14) == 1 then
          local x0, y0, z0, x1, y1, z1 = mem.f32s(p + 0x20, 6)
          if finite(x0, y0, z0, x1, y1, z1) and x0 <= x1 and y0 <= y1 and z0 <= z1 and
              math.max(math.abs(x0), math.abs(x1), math.abs(y0), math.abs(y1)) < 500 then
            m.eye = {(x0 + x1) / 2, (y0 + y1) / 2, (z0 + z1) / 2}
            break
          end
        end
      end
    end
  end
  return m
end

local function mask_of(ids)
  local lo, hi = 0, 0
  for _, id in ipairs(ids) do
    if id < 32 then
      lo = lo | (1 << id)
    elseif id < 64 then
      hi = hi | (1 << (id - 32))
    end
  end
  return lo, hi
end

-- ---- The seat ----

-- The seated eye, in the kart body's frame and units: the mean of the head's positions while
-- the kart drives straight, undamaged, at normal size and without a trick (the idle and driving
-- animations bob the head by a few units), kept for the race once it has 30 of them. Until then
-- the mean so far stands in, and before any the bind pose. A savestate, or the switch from the
-- game's camera, may come right after a turn, or on banked ground, where the driver leans against
-- the kart's roll: the eye sat 5 units aside for the race. So the CALM fields after a turn, a
-- trick, a hit or a bank (5 degrees) do not count; after BANK_WAIT fields without a measure (a race
-- that starts on a bank), a bank does.
local EYE_SAMPLES = 30
local CALM = 20
local BANK_WAIT = 300
local calm, waited = CALM, 0

-- Counts the fields the kart has driven straight and level.
local function watch_kart(accessor)
  local state, damage = mem.ptr(accessor + 0x04), mem.ptr(accessor + 0x2C)
  local steering = state and mem.f32(state + 0x88)
  local roll = mem.f32((mem.ptr(accessor + 0x08) or 0) + 0x1C + 0x10)
  waited = waited + 1
  if steering and roll and damage and math.abs(steering) < 0.15 and
      mem.u32(state + 0x08) & TRICK == 0 and mem.u32(damage + 0x1C) == 0xFFFFFFFF and
      (math.abs(roll) < 0.087 or waited > BANK_WAIT) then
    calm = calm + 1
  else
    calm = 0
  end
end
local eye = {driver = nil, value = nil, sum = {0, 0, 0}, count = 0, seat = nil}

local function reset_eye()
  eye = {driver = nil, value = nil, sum = {0, 0, 0}, count = 0, seat = nil}
end

local function observe_eye(sample, safe)
  if eye.value or not safe or not sample or sample[2] < 5 or math.abs(sample[1]) > 500 or
      math.abs(sample[2]) > 500 or math.abs(sample[3]) > 500 then
    return
  end
  for i = 1, 3 do
    eye.sum[i] = eye.sum[i] + sample[i]
  end
  eye.count = eye.count + 1
  if eye.count >= EYE_SAMPLES then
    eye.value = {eye.sum[1] / eye.count, eye.sum[2] / eye.count, eye.sum[3] / eye.count}
  end
end

local function eye_estimate()
  if eye.value then
    return eye.value
  end
  if eye.count > 0 then
    return {eye.sum[1] / eye.count, eye.sum[2] / eye.count, eye.sum[3] / eye.count}
  end
  return nil
end

-- The heading kept through a damage spin (Level): the driving direction's yaw, eased back after
-- the kart was hit.
local stable = {valid = false, yaw = 0, recovering = false}

local function stable_yaw(dx, dz, damaged)
  local yaw = math.atan(dx, dz)
  if not stable.valid then
    stable = {valid = true, yaw = yaw, recovering = false}
  end
  if damaged then
    stable.recovering = true
  elseif stable.recovering then
    local delta = math.fmod(yaw - stable.yaw + 3 * math.pi, 2 * math.pi) - math.pi
    stable.yaw = stable.yaw + delta * (1 - math.exp(-8 / 60))
    if math.abs(delta) < 0.002 then stable.recovering = false end
  else
    stable.yaw = yaw
  end
  return stable.yaw
end

-- ---- Your driver in turns ----

-- "Leans, the view with it": the view's sideways lean with the driver (kart units, before the
-- player's scale), moved at most LEAN_STEP a field so an animation's jump eases in.
local LEAN_STEP = 2
local LEAN_MAX = 40
local lean = 0

-- "Sits still": the driver's whole skeleton in the kart body's frame, taken at the field its eye
-- was measured (driving straight), every world matrix of its model, in POSE. The cave at the
-- start of g3d's view matrix function computes the driver's view and normal matrices from it,
-- with the camera times the kart body's matrix of the frame being drawn: every matrix moves by
-- the same transform, so the skin stays whole without skinning it again, and the driver stays
-- in the kart however it moves.
local function latch_pose(B, scn)
  local palette = scn and mem.ptr(scn + 0xEC)
  local inverse = invert(B)
  local n = model and model.count or 0
  if not palette or not inverse or n == 0 or mem.u32(scn + 0xE8) ~= model.mdl or
      not mem.valid(palette, n * 48) then
    return
  end
  if n > POSE_MAX then
    log("the driver's model has", n, "matrices: it leans as the game animates it")
    return
  end
  local mats = {}
  for m = 0, n - 1 do
    local W = {mem.f32s(palette + m * 48, 12)}
    if not finite_t(W, 12) then
      return
    end
    mats[m + 1] = compose(inverse, W)
  end
  mem.write_u32(HOLD, 0)
  for m = 1, n do
    mem.write_f32s(POSE + (m - 1) * 48, table.unpack(mats[m]))
  end
  eye.pose = {mdl = model.mdl, n = n, mats = mats}
end

-- The hands on the wheel, while the driver sits still. The game's animation keeps the hands on the
-- wheel (or on the handlebar, which turns) while it leans the body: in the kart's frame they turn
-- about it by some 45 degrees at full lock, 60 in a drift. Each wrist goes where the animation has
-- it, and the arm between it and the seated shoulder is solved again: the elbow bends to the side
-- it bends in the animation, and each part keeps the animation's twist. A hand the seated arm does
-- not reach stretches it by ARM_STRETCH at most (crossing over in a drift, short arms), then stops
-- there. In a trick or when hit, the animation throws the arms about: the hands ease back to the
-- wheel.
local ARM_STRETCH = 1.15
local HANDS_EASE = 1 / 10                -- of the way, per field
-- drawn: the arms in POSE are at that weight (not what an earlier hold left).
local hands = {weight = 0, drawn = false}

local function rest_hands()
  hands.weight, hands.drawn = 0, false
end

-- The rotation of m (its position dropped) turned by the shortest way from the unit vector a to
-- the unit vector b, stretched by k along b, at the position p.
local function turned(m, ax, ay, az, bx, by, bz, k, px, py, pz)
  local vx, vy, vz = ay * bz - az * by, az * bx - ax * bz, ax * by - ay * bx
  local c = ax * bx + ay * by + az * bz
  local f = 1 / math.max(1 + c, 1e-3)
  local r = {}
  for column = 1, 3 do
    local x, y, z = m[column], m[column + 4], m[column + 8]
    -- x + v x x + v x (v x x) / (1 + c)
    local wx, wy, wz = vy * z - vz * y, vz * x - vx * z, vx * y - vy * x
    x, y, z = x + wx + (vy * wz - vz * wy) * f, y + wy + (vz * wx - vx * wz) * f,
              z + wz + (vx * wy - vy * wx) * f
    local s = (x * bx + y * by + z * bz) * (k - 1)
    r[column], r[column + 4], r[column + 8] = x + s * bx, y + s * by, z + s * bz
  end
  r[4], r[8], r[12] = px, py, pz
  return r
end

-- One arm. S: its seated matrices (shoulder, elbow, wrist), N: the animation's, all in the kart
-- body's frame; w: how much of the animation the hand takes. Returns the three matrices to draw, or
-- nil.
local function solve_arm(S, N, w)
  local s1, s2, s3, n1, n2, n3 = S[1], S[2], S[3], N[1], N[2], N[3]
  local px, py, pz = s1[4], s1[8], s1[12]
  -- The wrist: the animation's, or on the way between the seat's and it.
  local hand = n3
  if w < 1 then
    hand = {}
    for i = 1, 12 do
      hand[i] = s3[i] + (n3[i] - s3[i]) * w
    end
    for column = 1, 3 do
      local have = math.sqrt(hand[column] ^ 2 + hand[column + 4] ^ 2 + hand[column + 8] ^ 2)
      local want = math.sqrt(s3[column] ^ 2 + s3[column + 4] ^ 2 + s3[column + 8] ^ 2)
      if have < 1e-3 then
        return nil
      end
      for row = 0, 8, 4 do
        hand[column + row] = hand[column + row] * want / have
      end
    end
  end
  -- The animation's upper arm and forearm.
  local ux, uy, uz = n2[4] - n1[4], n2[8] - n1[8], n2[12] - n1[12]
  local lx, ly, lz = n3[4] - n2[4], n3[8] - n2[8], n3[12] - n2[12]
  local a, b = math.sqrt(ux * ux + uy * uy + uz * uz), math.sqrt(lx * lx + ly * ly + lz * lz)
  local dx, dy, dz = hand[4] - px, hand[8] - py, hand[12] - pz
  local d = math.sqrt(dx * dx + dy * dy + dz * dz)
  if a < 0.5 or b < 0.5 or d < 0.5 then
    return nil
  end
  dx, dy, dz = dx / d, dy / d, dz / d
  -- Its reach: stretched a little, then short of the wheel; never folded flat.
  local k = 1
  local reach = (a + b) * 0.998
  if d > reach then
    k = math.min(d / reach, ARM_STRETCH)
    d = math.min(d, reach * k)
  end
  d = math.max(d, math.abs(a - b) * 1.02 + 0.5)
  local ka, kb = a * k, b * k
  -- The side the elbow bends to: the animation's, and a little of the seat's (for an arm the
  -- animation holds straight), across the new line from the shoulder to the wrist.
  local ex, ey, ez = 0, 0, 0
  for i, m in ipairs({N, S}) do
    local m1, m2, m3 = m[1], m[2], m[3]
    local cx, cy, cz = m3[4] - m1[4], m3[8] - m1[8], m3[12] - m1[12]
    local vx, vy, vz = m2[4] - m1[4], m2[8] - m1[8], m2[12] - m1[12]
    local t = (vx * cx + vy * cy + vz * cz) / math.max(cx * cx + cy * cy + cz * cz, 1e-3)
    local share = i == 1 and 1 or 0.25
    ex, ey, ez = ex + (vx - cx * t) * share, ey + (vy - cy * t) * share, ez + (vz - cz * t) * share
  end
  local t = ex * dx + ey * dy + ez * dz
  ex, ey, ez = ex - dx * t, ey - dy * t, ez - dz * t
  local e = math.sqrt(ex * ex + ey * ey + ez * ez)
  if e < 1e-3 then
    return nil
  end
  local along = (ka * ka - kb * kb + d * d) / (2 * d)
  local out = math.sqrt(math.max(ka * ka - along * along, 0)) / e
  local qx, qy, qz = dx * along + ex * out, dy * along + ey * out, dz * along + ez * out
  local wx, wy, wz = dx * d, dy * d, dz * d
  local fx, fy, fz = (wx - qx) / kb, (wy - qy) / kb, (wz - qz) / kb
  local upper = turned(n1, ux / a, uy / a, uz / a, qx / ka, qy / ka, qz / ka, k, px, py, pz)
  local lower = turned(n2, lx / b, ly / b, lz / b, fx, fy, fz, k, px + qx, py + qy, pz + qz)
  return upper, lower, {hand[1], hand[2], hand[3], px + wx, hand[5], hand[6], hand[7], py + wy,
                        hand[9], hand[10], hand[11], pz + wz}
end

-- The player's scale: a lightning strike, a mega mushroom.
local function player_scale(accessor)
  local sx, sy, sz = mem.f32s((mem.ptr(accessor + 0x28) or 0) + 0x164, 3)
  if not finite(sx, sy, sz) or sx < 0.1 or sx > 4 or sy < 0.1 or sy > 4 or sz < 0.1 or sz > 4 then
    return 1, 1, 1
  end
  return sx, sy, sz
end

-- The driver's arms, left then right: their seated matrices S and the animation's N this field, in
-- the kart body's frame at the driver's normal size. Nil when they cannot be read.
local function read_arms(accessor, director)
  local pose = eye.pose
  local arms = pose and model and model.mdl == pose.mdl and model.arms
  local body = mem.ptr(accessor + 0x08)
  local palette = arms and mem.ptr(director + 0x10, 0, 0xEC)
  local B = {mem.f32s((body or 0) + 0x1C, 12)}
  local inverse = palette and finite_t(B, 12) and invert(B)
  if not inverse or not mem.valid(palette, pose.n * 48) then
    return nil
  end
  local scale = {player_scale(accessor)}
  for row = 0, 2 do
    for column = 1, 4 do
      inverse[row * 4 + column] = inverse[row * 4 + column] / scale[row + 1]
    end
  end
  local r = {}
  for side, ids in ipairs(arms) do
    local S, N = {}, {}
    for i, id in ipairs(ids) do
      local W = {mem.f32s(palette + id * 48, 12)}
      if not finite_t(W, 12) then
        return nil
      end
      S[i], N[i] = pose.mats[id + 1], compose(inverse, W)
    end
    r[side] = {ids = ids, S = S, N = N}
  end
  return r
end

-- Puts this field's arms in the seated pose the view cave draws. busy: the animation is not
-- driving.
local function steer_hands(arms, busy)
  local target = settings.hands and not busy and 1 or 0
  local weight = hands.weight + math.max(-HANDS_EASE, math.min(HANDS_EASE, target - hands.weight))
  if not arms or weight <= 0 and hands.weight <= 0 and hands.drawn then
    return
  end
  hands.weight, hands.drawn = weight, true
  for _, arm in ipairs(arms) do
    local drawn = arm.S
    if weight > 0 then
      local upper, lower, hand = solve_arm(arm.S, arm.N, weight)
      if upper and finite_t(upper, 12) and finite_t(lower, 12) and finite_t(hand, 12) then
        drawn = {upper, lower, hand}
      end
    end
    for i, id in ipairs(arm.ids) do
      mem.write_f32s(POSE + id * 48, table.unpack(drawn[i]))
    end
  end
end

-- ---- The kart's steering wheel ----
--
-- It is part of the kart body's mesh, and the game never turns it (a bike's handlebar is a model of
-- its own, which it does turn). Every kart has the same wheel: a rim with seven corners, 21
-- positions in a row in the body's position array, and 15 for its spokes, beside them but for a few
-- (the medium Standard Kart of the team battles keeps some at the end). It is found by that shape,
-- and turned in place about its axis with the hands that hold it. A kart whose wheel is another one
-- (a mod's) keeps it still.
--
-- The positions are the game's own memory, read by the GPU only. They are written only while they
-- hold what was written last, and put back when the view leaves the seat. The mesh itself tells how
-- far it is turned, for a savestate or a restarted race that has it turned: at rest the rim's 1st
-- and 9th positions are level.
local RIM = 21
local RIM_CORNERS = {0, 3, 4, 6, 8, 10, 12}            -- its outer corners
-- Positions mirrored about its middle, and their distance over the one from the 1st to the 9th.
local RIM_CHORDS = {{3, 10, 0.80}, {4, 6, 0.445}, {1, 9, 0.80}, {2, 11, 0.645}, {5, 7, 0.355}}
local SPOKES = 15
local WHEEL_STEP = math.rad(6)                         -- per field, at most
local wheel = nil

local function dot(ax, ay, az, bx, by, bz)
  return ax * bx + ay * by + az * bz
end

-- The wheel whose rim starts at the position i of P (x, y, z in turn), or nil: its centre, its axes
-- (h from its 1st position to its 9th, u up its plane, n its axis) and its radius.
local function rim_at(P, i)
  local function at(j)
    local o = (i + j) * 3
    return P[o + 1], P[o + 2], P[o + 3]
  end
  local function chord(l, r)
    local ax, ay, az = at(l)
    local bx, by, bz = at(r)
    return bx - ax, by - ay, bz - az
  end
  local hx, hy, hz = chord(0, 8)
  local width = math.sqrt(dot(hx, hy, hz, hx, hy, hz))
  if width < 10 or width > 100 then
    return nil
  end
  hx, hy, hz = hx / width, hy / width, hz / width
  for _, c in ipairs(RIM_CHORDS) do
    local x, y, z = chord(c[1], c[2])
    local along = dot(x, y, z, hx, hy, hz)
    if math.abs(along / width - c[3]) > 0.06 or
        dot(x, y, z, x, y, z) - along * along > (0.05 * width) ^ 2 then
      return nil
    end
  end
  local cx, cy, cz = 0, 0, 0
  for _, j in ipairs(RIM_CORNERS) do
    local x, y, z = at(j)
    cx, cy, cz = cx + x / 7, cy + y / 7, cz + z / 7
  end
  -- Up: from the bottom corner to the middle of the top ones.
  local ax, ay, az = chord(12, 4)
  local bx, by, bz = chord(12, 6)
  local ux, uy, uz = (ax + bx) / 2, (ay + by) / 2, (az + bz) / 2
  local t = dot(ux, uy, uz, hx, hy, hz)
  ux, uy, uz = ux - hx * t, uy - hy * t, uz - hz * t
  local height = math.sqrt(dot(ux, uy, uz, ux, uy, uz))
  if height < 0.8 * width or height > 1.35 * width then
    return nil
  end
  ux, uy, uz = ux / height, uy / height, uz / height
  local w = {cx, cy, cz, h = {hx, hy, hz}, u = {ux, uy, uz}, radius = math.max(width, height) / 2,
             n = {hy * uz - hz * uy, hz * ux - hx * uz, hx * uy - hy * ux}}
  return w
end

-- The position i of P in the wheel w's axes, and whether it is in the disc the wheel turns in.
local function in_wheel(w, P, i)
  local x, y, z = P[i * 3 + 1] - w[1], P[i * 3 + 2] - w[2], P[i * 3 + 3] - w[3]
  local a, b = dot(x, y, z, table.unpack(w.h)), dot(x, y, z, table.unpack(w.u))
  local c = dot(x, y, z, table.unpack(w.n))
  local r = math.sqrt(a * a + b * b)
  return a, b, c, math.abs(c) < 0.45 * w.radius and r < 1.12 * w.radius, r
end

-- The wheel among the count positions of P, or nil: with the runs of positions to turn.
local function wheel_in(P, count)
  for i = 0, count - RIM do
    local w = rim_at(P, i)
    local whole = w ~= nil
    for j = i, i + RIM - 1 do
      whole = whole and select(4, in_wheel(w, P, j))
    end
    if whole then
      -- The spokes: the longer run in the disc before or after the rim, then the tips stored
      -- elsewhere (not the end of the steering column, near the centre).
      local before, after = 0, 0
      while before < SPOKES and i - before > 0 and select(4, in_wheel(w, P, i - before - 1)) do
        before = before + 1
      end
      while after < SPOKES and i + RIM + after < count and
          select(4, in_wheel(w, P, i + RIM + after)) do
        after = after + 1
      end
      if before > after then after = 0 else before = 0 end
      local ids = {}
      for j = 0, count - 1 do
        local near = j >= i - before and j < i + RIM + after
        if not near and before + after < SPOKES then
          local _, _, _, inside, r = in_wheel(w, P, j)
          near = inside and r > 0.6 * w.radius
        end
        if near then
          ids[#ids + 1] = j
        end
      end
      return w, ids
    end
  end
  return nil
end

-- The wheel of the kart body mdl, ready to turn, or one without points when it has none.
local function find_wheel(mdl)
  local none = {mdl = mdl}
  local dic = mem.u32(mdl) == MDL0 and mdl + mem.u32(mdl + 0x18)
  local arrays = dic and mem.u32(dic + 4) or 0
  if arrays > 64 then
    return none
  end
  for i = 1, arrays do
    -- The array: + 8 its data, + 0x14 three components, + 0x18 floats, + 0x1D their stride,
    -- + 0x1E their number.
    local array = dic + (mem.s32(dic + 8 + i * 16 + 12) or 0)
    local data, count = array + (mem.s32(array + 8) or 0), mem.u16(array + 0x1E) or 0
    if mem.u32(array + 0x14) == 1 and mem.u32(array + 0x18) == 4 and mem.u8(array + 0x1D) == 12 and
        count >= RIM and count < 4096 and mem.valid(data, count * 12) then
      local P = {}
      for o = 0, count * 3 - 1, 60 do
        table.move({mem.f32s(data + o * 4, math.min(60, count * 3 - o))}, 1, 60, o + 1, P)
      end
      local w, ids = nil, nil
      if finite_t(P, count * 3) then
        w, ids = wheel_in(P, count)
      end
      if w then
        w.mdl, w.angle, w.data = mdl, 0, data
        -- Each point: its place along h and u, the rest of it, which does not turn, and its
        -- own coordinates (a mesh found at rest goes back to them exactly).
        w.points, w.runs = {}, {}
        for _, j in ipairs(ids) do
          local a, b, c = in_wheel(w, P, j)
          w.points[#w.points + 1] = {a, b, w[1] + c * w.n[1], w[2] + c * w.n[2],
                                     w[3] + c * w.n[3], table.unpack(P, j * 3 + 1, j * 3 + 3)}
          local run = w.runs[#w.runs]
          if run and run.first + run.count == j and run.count < 20 then
            run.count = run.count + 1
          else
            w.runs[#w.runs + 1] = {first = j, count = 1}
          end
        end
        -- Level at rest, across the kart: its x, or z in a body stored on its side (the Booster
        -- Seat's).
        local nx, ny, nz = table.unpack(w.n)
        local ex, ez = 1, 0
        if math.abs(nx) > 0.05 then ex, ez = 0, 1 end
        if math.abs(ex * nx + ez * nz) < 0.05 then
          -- u at rest: n x e.
          local ux, uy, uz = ny * ez, nz * ex - nx * ez, -ny * ex
          local angle = math.atan(dot(ux, uy, uz, table.unpack(w.h)), ex * w.h[1] + ez * w.h[3])
          if math.abs(angle) > math.rad(2) then
            w.angle, w.h, w.u, w.found_turned = angle, {ex, 0, ez}, {ux, uy, uz}, true
          end
        end
        w.last = {P[ids[1] * 3 + 1], P[ids[1] * 3 + 2], P[ids[1] * 3 + 3]}
        w.first = data + ids[1] * 12
        log(string.format("the kart's wheel: %d positions from %d of %d, turned %.0f degrees", #ids,
                          ids[1], count, math.deg(w.angle)))
        return w
      end
    end
  end
  log("no steering wheel in the vehicle's body")
  return none
end

-- Turns the kart's wheel towards the angle (radians, the left side up), at once when now is set.
local function turn_wheel(accessor, angle, now)
  local mdl = mem.ptr(accessor + 0x08, 0x7C, 0x0C)
  if not mdl then
    wheel = nil
    return
  end
  if not wheel or wheel.mdl ~= mdl then
    wheel = find_wheel(mdl)
  end
  local w = wheel
  if not w.points then
    return
  end
  local step = now and math.pi or WHEEL_STEP
  angle = w.angle + math.max(-step, math.min(step, angle - w.angle))
  if math.abs(angle - w.angle) < 1e-3 and (angle ~= 0 or w.angle == 0) then
    return
  end
  -- Another mesh is there now (a race loaded): it is searched again.
  local x, y, z = mem.f32s(w.first, 3)
  if x ~= w.last[1] or y ~= w.last[2] or z ~= w.last[3] then
    wheel = nil
    return
  end
  w.angle = angle
  local c, s = math.cos(angle), math.sin(angle)
  local hx, hy, hz = table.unpack(w.h)
  local ux, uy, uz = table.unpack(w.u)
  local k = 0
  for _, run in ipairs(w.runs) do
    local t = {}
    for i = 1, run.count do
      local p = w.points[k + i]
      if angle == 0 and not w.found_turned then
        t[i * 3 - 2], t[i * 3 - 1], t[i * 3] = p[6], p[7], p[8]
      else
        local a, b = p[1] * c - p[2] * s, p[1] * s + p[2] * c
        t[i * 3 - 2] = p[3] + a * hx + b * ux
        t[i * 3 - 1] = p[4] + a * hy + b * uy
        t[i * 3] = p[5] + a * hz + b * uz
      end
    end
    k = k + run.count
    mem.write_f32s(w.data + run.first * 12, table.unpack(t))
  end
  w.last = {mem.f32s(w.first, 3)}
end

-- How far the hands turned the wheel (radians, the left hand up), or nil when neither holds it: an
-- item is thrown with the right hand alone. The wheel's plane leans 16 degrees towards the driver.
local function hands_angle(arms)
  local seat_l, seat_r = arms[1].S[3], arms[2].S[3]
  local half = math.abs(seat_l[4] - seat_r[4]) / 2
  local r = {}
  for i, arm in ipairs(arms) do
    local wrist = arm.N[3]
    local x = wrist[4] - (seat_l[4] + seat_r[4]) / 2
    local y, z = wrist[8] - (seat_l[8] + seat_r[8]) / 2, wrist[12] - (seat_l[12] + seat_r[12]) / 2
    local up, off = 0.96 * y + 0.28 * z, 0.96 * z - 0.28 * y
    local radius = math.sqrt(x * x + up * up)
    if math.abs(off) < 0.6 * half and radius > 0.5 * half and radius < 1.4 * half then
      r[i] = {x, up}
    end
  end
  local left, right = r[1] or r[2] and {0, 0}, r[2] or r[1] and {0, 0}
  return left and math.atan(left[2] - right[2], left[1] - right[1])
end

-- The driver's two models' view matrices, for the view cave: each model computes them in one of
-- its buffers in turn (+ 0x100 their number, + 0x101 the current one, + 0x102 its matrices).
local function arm_views(director)
  local any = false
  for i = 0, 1 do
    local scn = mem.ptr(director + 0x14 + i * 4, 0)
    local views = scn and mem.ptr(scn + 0xF4)
    local buffers, count = scn and mem.u8(scn + 0x100), scn and mem.u16(scn + 0x102)
    local size = views and buffers and count and buffers * ((count * 48 + 31) & ~31) or 0
    if size == 0 or size > 0x4000 then
      views = nil
    end
    mem.write_u32(HOLD + 4 + i * 8, views or 0)
    mem.write_u32(HOLD + 8 + i * 8, views and views + size or 0)
    any = any or views ~= nil
  end
  return any
end

-- Arms the cave's seated pose for this field's driver, its hands on the wheel. False when the pose
-- cannot be held.
local function hold_pose(accessor, director, arms, busy)
  local pose = eye.pose
  local body = mem.ptr(accessor + 0x08)
  if not (pose and body) then
    return false
  end
  for i = 0, 1 do
    local scn = mem.ptr(director + 0x14 + i * 4, 0)
    if scn and (mem.u32(scn + 0xE8) ~= pose.mdl or mem.u16(scn + 0x102) ~= pose.n) then
      return false
    end
  end
  steer_hands(arms, busy)
  mem.write_u32(HOLD + 0x14, body + 0x1C)
  mem.write_f32s(HOLD + 0x18, player_scale(accessor))
  mem.write_u32(HOLD, POSE)
  return true
end

-- The driver's own pose again, no lean, and the view cave idle.
local drawn_once = false
local function release_pose()
  lean = 0
  rest_hands()
  drawn_once = false
  for o = 0, 0x10, 4 do
    mem.write_u32(HOLD + o, 0)
  end
  mem.write_u32(DRAWN, 0)
end

-- The camera the frame's draws were made with: the one the driver's view matrices were computed
-- with since the last field. The game's camera state holds it only after the frame is drawn (at
-- the interrupt, the frame before's: the seat would run ahead of the kart by a frame of motion).
-- While the driver is not drawn (a Bullet Bill), the game's camera state.
local last_position = nil
local function draw_camera(px, py, pz)
  local drawn = mem.u32(DRAWN) ~= 0
  mem.write_u32(DRAWN, 0)
  local still = last_position ~= nil and last_position[1] == px and last_position[2] == py and
                last_position[3] == pz
  last_position = {px, py, pz}
  if drawn then
    drawn_once = true
  end
  if drawn or (still and drawn_once) then
    return CAMERA
  end
  return region.camera + (mem.u16(region.camera + 2) or 0) + 0x34
end

-- ---- The race ----

-- This race's camera: nil (the default) or the choice the click made; the stage it saw last.
local race = {choice = nil, intro = true, stage = 0, clicking = false, blocked = false}

local function first_person_now()
  if race.choice ~= nil then
    return race.choice
  end
  return settings.default_camera == 0
end

-- The local racer's kart accessor, when the race has one screen and a local racer on it.
local function local_kart()
  local config = mem.ptr(region.race_config)
  if not config or not mem.valid(config, 0xB88) then
    return nil
  end
  local players = mem.u8(config + 0x24)
  if not players or players == 0 or players > 12 or mem.u8(config + 0x26) ~= 1 then
    return nil
  end
  local index = mem.u8(config + 0xB84)
  if not index or index >= players or mem.u32(config + 0x38 + index * 0xF0) ~= 0 then
    return nil
  end
  local accessor = mem.ptr(region.karts, 0x20, index * 4, 0)
  if not accessor or not mem.valid(accessor, 0x64) then
    return nil
  end
  return accessor
end

local applied_upm
local function apply_options(upm)
  applied_upm = upm
  vr.set_camera_anchor_options{
    rotation = "full", up_axis = "y", forward_axis = "z", bone_up_axis = "y",
    up = settings.up, forward = settings.forward, upm = upm,
    smoothing = 0, heading_smoothing = 0,
  }
end

local CALL, CALL_MASK = 0x48000001, 0xFC000003

-- The hooks in a version's code. The caves follow each other in the scratch memory.
local function hooks_of(r)
  return {
    {at = r.body_hook, original = 0x7DE37B78, cave = BODY_CAVE, cave_end = FACE_CAVE,
     text = body_cave,
     -- The end of the normal matrix loop; "mr r4, r14; bl DCFlushRangeNoSync; cmpwi r16, 0".
     signature = {{-4, 0x4180FF78}, {4, 0x7DC47378}, {8, CALL, CALL_MASK}, {12, 0x2C100000}}},
    {at = r.face_hook, original = 0x80010014, cave = FACE_CAVE,
     cave_end = HOLD, text = face_cave,
     -- "addi r4, r31, 0x30; bl PSMTXInvXpose"; "lwz r31, 0xC(r1); lwz r30, 8(r1)".
     signature = {{-8, 0x389F0030}, {-4, CALL, CALL_MASK}, {4, 0x83E1000C}, {8, 0x83C10008}}},
    {at = r.view_hook, original = 0x7C0802A6, cave = VIEW_CAVE,
     cave_end = POSE, text = view_cave,
     -- "stwu r1, -0xA0(r1)"; "stw r0, 0xA4(r1); stfd f31, 0x90(r1)".
     signature = {{-4, 0x9421FF60}, {4, 0x900100A4}, {8, 0xDBE10090}}},
  }
end

-- Finds the version of the game by its code, not its ID: the one with at least two of the three
-- hooks (a mod may have changed the code at one of them). False until it is in memory.
local missing_logged = false
local function find_region()
  for _, r in ipairs(REGIONS) do
    local found, fits = hooks_of(r), 0
    for _, hook in ipairs(found) do
      if signature_fits(hook) then fits = fits + 1 end
    end
    if fits >= 2 then
      region, hooks = r, found
      log("Mario Kart Wii", r.name, "(" .. game.id() .. ")")
      return true
    end
  end
  if not missing_logged and game.field() > 600 then
    missing_logged = true
    warn("the code of", game.id(), "is not a known version of Mario Kart Wii")
  end
  return false
end

function on_load()
  disarm()
  apply_options(settings.upm)
  if find_region() then
    install()
  end
end

function on_state_loaded()
  if not region then return end
  disarm()
  for _, hook in ipairs(hooks) do
    hook.installed = false
  end
  install()
  reset_eye()
  release_pose()
  stable.valid = false
  model, wheel, calm, waited = nil, nil, 0, 0
  race = {choice = nil, intro = true, stage = 0, clicking = false, blocked = false}
end

function on_unload()
  if not region then return end
  disarm()
  uninstall()
  local accessor = wheel and local_kart()
  if accessor then
    turn_wheel(accessor, 0, true)
  end
end

function on_setting_changed()
  apply_options(applied_upm or settings.upm)
end

-- The right thumbstick click (on release, the left one not held, the VR menu closed).
local function poll_click(can_switch)
  local held = vr.button("right", "thumbstick")
  if held then
    if not race.clicking then
      race.clicking, race.blocked = true, false
    end
    if vr.button("left", "thumbstick") or vr.menu_open() then
      race.blocked = true
    end
    return
  end
  if not race.clicking then
    return
  end
  race.clicking = false
  if race.blocked or not settings.click then
    return
  end
  if not can_switch then
    log("right thumbstick click ignored: no race in progress")
    return
  end
  race.choice = not first_person_now()
  vr.haptic("right", 0.3, 0.04)
  log("this race's camera:", race.choice and "first person" or "the game's camera")
end

-- The eye in the seat for this race: the eye (measured, or its estimate so far) kept behind and
-- not too high above the controls, and the world scale it gives. Nil while it cannot be known.
local function seat_eye(driver, body, settings_ptr, scn, safe)
  if eye.seat then
    return eye.seat
  end
  local B = {mem.f32s(body + 0x1C, 12)}
  if not finite_t(B, 12) then
    return nil
  end
  if model and model.head_id and scn then
    local palette = mem.ptr(scn + 0xEC)
    local H = palette and {mem.f32s(palette + model.head_id * 48, 12)}
    local measured
    if H and finite_t(H, 12) then
      local ex, ey, ez
      if model.eye then
        ex, ey, ez = to_local(B, transform(H, model.eye[1], model.eye[2], model.eye[3]))
      else
        -- No eyes in the model (a Mii's head is another model): above and ahead of the bone.
        ex, ey, ez = to_local(B, H[4], H[8], H[12])
        if ex then ey, ez = ey + 8, ez + 8 end
      end
      if ex then measured = {ex, ey, ez} end
    end
    local measuring = not eye.value
    observe_eye(measured, safe)
    if measuring and eye.value then
      latch_pose(B, scn)
    end
  end
  local e = eye_estimate()
  if not e and model and model.head then
    -- The bind pose: the head's model matrix in the driver's placement.
    local bind = {mem.f32s(model.head + 0x70, 12)}
    local place = {mem.f32s(driver + 0x78, 12)}
    if finite_t(bind, 12) and finite_t(place, 12) then
      if model.eye then
        e = {transform(place, transform(bind, model.eye[1], model.eye[2], model.eye[3]))}
      else
        e = {transform(place, bind[4], bind[8] + 8, bind[12] + 8)}
      end
    end
  end
  if not e then
    -- The vehicle's seat for this character.
    local seat = mem.ptr(settings_ptr + 0x1C)
    local h, d = seat and mem.f32(seat), seat and mem.f32(seat + 4)
    e = {0, 110 + (finite(h) and math.abs(h) < 400 and h or 0),
         finite(d) and math.abs(d) < 400 and d or 0}
  end

  -- The world scale: tall characters sit higher, so the world grows with their eyes.
  local upm = settings.upm * math.min(math.max(e[2] / 100, 1), 2.5)
  local x, y, z = e[1], e[2], e[3]
  -- The eye stays at least 45 cm behind the controls and at most 40 cm above them.
  local left, right = {mem.f32s(body + 0xA8, 12)}, {mem.f32s(body + 0xD8, 12)}
  if finite_t(left, 12) and finite_t(right, 12) then
    local cx, cy, cz = (left[4] + right[4]) / 2, (left[8] + right[8]) / 2, (left[12] + right[12]) / 2
    local radius = math.abs(left[4] - right[4]) / 2
    if mem.u32(settings_ptr) ~= 0 then
      -- A bike: the grips are on the handlebar.
      local handle = {mem.f32s(body + 0x238 + 0x1C, 12)}
      if finite_t(handle, 12) then
        cx, cy, cz = to_local(B, transform(handle, cx, cy, cz))
      else
        cx = nil
      end
    end
    if cx and finite(cx, cy, cz) then
      local clearance = math.min(math.max(0.40 + radius / upm * 0.3, 0.45), 0.65) * upm
      z = math.min(z, cz - clearance)
      local limit = cy + 0.40 * upm
      if limit >= 5 then y = math.min(y, limit) end
    end
  end
  if eye.value then
    eye.seat = {x, y, z, upm}
    log(string.format("seated eye at (%.1f, %.1f, %.1f) units, measured at (%.1f, %.1f, %.1f)",
                      x, y, z, e[1], e[2], e[3]))
  end
  return {x, y, z, upm}
end

-- Publishes this field's anchor; returns the driver's model director, the driver and whether its
-- animation is not driving (a trick, a hit) when the view is in the seat.
local function update(accessor)
  local body = mem.ptr(accessor + 0x08)
  local driver = mem.ptr(accessor + 0x14)
  local movement = mem.ptr(accessor + 0x28)
  local state = mem.ptr(accessor + 0x04)
  local settings_ptr = mem.ptr(accessor + 0x00)
  if not (body and driver and movement and state and settings_ptr) then
    return nil
  end
  local physics = mem.ptr(body + 0x90)
  local dynamics = physics and mem.ptr(physics + 0x04)
  if not dynamics then
    return nil
  end
  local P = {mem.f32s(physics + 0x9C, 12)}
  local px, py, pz = mem.f32s(dynamics + 0x68, 3)
  if not (finite_t(P, 12) and finite(px, py, pz)) then
    return nil
  end
  local sx, sy, sz = player_scale(accessor)
  local damage = mem.ptr(accessor + 0x2C)
  local damaged = damage ~= nil and mem.u32(damage + 0x1C) ~= 0xFFFFFFFF

  -- The driver's models (+ 0x10 the current one) and eyes.
  local director = mem.ptr(driver + 0x6C)
  local mdl = director and mem.ptr(director + 0x0C)
  if not model or model.mdl ~= mdl then
    model = read_model(mdl)
    reset_eye()
  end
  if eye.driver ~= driver then
    reset_eye()
    eye.driver = driver
  end
  local current = director and mem.ptr(director + 0x10, 0)
  local trick = (mem.u32(state + 0x08) or 0) & TRICK ~= 0
  local in_bullet = (mem.u32(state + 0x0C) or 0) & BULLET_BILL ~= 0
  local seat = eye.seat
  if not seat then
    local safe = calm >= CALM and
                 math.abs(sx - 1) < 0.001 and math.abs(sy - 1) < 0.001 and math.abs(sz - 1) < 0.001
    seat = seat_eye(driver, body, settings_ptr, current, safe)
    if not seat then
      return nil
    end
  end

  -- "Leans, the view with it": the driver's eye across the seat, in the kart's frame.
  local target = 0
  local palette = current and mem.ptr(current + 0xEC)
  local key = model and (model.head_id or 0) * 48
  if settings.lean == 1 and eye.value and palette and key and not damaged and not trick and
      not in_bullet and mem.valid(palette + key, 48) then
    local H = {mem.f32s(palette + key, 12)}
    local ex, ey, ez = H[4], H[8], H[12]
    if model.eye then
      ex, ey, ez = transform(H, model.eye[1], model.eye[2], model.eye[3])
    end
    local across = finite_t(H, 12) and
        to_local({P[1], P[2], P[3], px, P[5], P[6], P[7], py, P[9], P[10], P[11], pz}, ex, ey, ez)
    if across then
      target = math.max(-LEAN_MAX, math.min(LEAN_MAX, across - eye.value[1]))
    end
  end
  lean = lean + math.max(-LEAN_STEP, math.min(LEAN_STEP, target - lean))
  local x, y, z, upm = (seat[1] + lean) * sx, seat[2] * sy, seat[3] * sz, seat[4] * sy

  -- The seat: the simulation's position; its orientation per the rotation setting.
  local R
  if settings.rotation == 0 then
    local dx, _, dz = mem.f32s(movement + 0x5C, 3)
    local n = finite(dx, dz) and math.sqrt(dx * dx + dz * dz) or 0
    if n < 0.1 then
      dx, dz, n = P[3], P[11], math.sqrt(P[3] ^ 2 + P[11] ^ 2)
    end
    local yaw = stable_yaw(dx / n, dz / n, damaged)
    local c, s = math.cos(yaw), math.sin(yaw)
    R = {c, 0, s, 0, 1, 0, -s, 0, c}
  else
    stable.valid = false
    R = {P[1], P[2], P[3], P[5], P[6], P[7], P[9], P[10], P[11]}
  end
  local wx = px + R[1] * x + R[2] * y + R[3] * z
  local wy = py + R[4] * x + R[5] * y + R[6] * z
  local wz = pz + R[7] * x + R[8] * y + R[9] * z
  local head = {R[1], R[2], R[3], wx, R[4], R[5], R[6], wy, R[7], R[8], R[9], wz}

  -- The heading: the seat's forward axis (z) with the world's up as its y, which the engine
  -- makes perpendicular to z: Climb pitches with the kart and never rolls; Level has no pitch.
  if settings.rotation == 2 then
    mem.write_f32s(HEADING, table.unpack(P, 1, 12))
  else
    local fx, fy, fz = R[3], R[6], R[9]
    mem.write_f32s(HEADING, fz, 0, fx, wx, 0, 1, fy, wy, -fx, 0, fz, wz)
  end

  if math.abs(upm - (applied_upm or 0)) > 0.01 then
    apply_options(upm)
  end
  -- The kart must be in front of the race camera, or the camera is not the race's.
  local camera = draw_camera(px, py, pz)
  local v9, v10, v11, v12 = mem.f32s(camera + 32, 4)
  local vz = finite(v9, v10, v11, v12) and v9 * px + v10 * py + v11 * pz + v12
  if not vz or vz >= 0 or vz < -5000 then
    return nil
  end
  if not vr.set_camera_anchor_matrices(head, camera, "view", HEADING) or not model then
    return nil
  end
  return director, driver, trick or damaged
end

local was_first_person = false

function on_frame()
  if not region and (game.field() % 60 ~= 0 or not find_region()) then
    return
  end
  if game.field() % 60 == 0 or not installed() then
    install()
  end
  if not vr.camera_anchor_active() then
    -- Nothing to do until the Camera Anchor can hold the camera; the races start over on the
    -- default camera.
    if armed then disarm() end
    release_pose()
    if was_first_person then
      was_first_person = false
      log("the game's camera (Camera Anchor off)")
    end
    race.choice, race.clicking = nil, false
    local accessor = wheel and local_kart()
    if accessor then
      turn_wheel(accessor, 0, true)
    end
    wheel = nil
    return
  end
  local accessor = local_kart()
  local manager = mem.ptr(region.race_manager)
  local stage = manager and mem.u32(manager + 0x28)
  if not accessor or not stage then
    -- No race: the next one starts on the default camera.
    race.choice, race.intro, race.stage = nil, true, 0
    wheel, calm, waited = nil, CALM, 0
    release_pose()
    poll_click(false)
    if armed then disarm() end
    was_first_person = false
    return
  end
  -- A new race, or the same one restarted.
  if stage == 0 or stage < race.stage then
    race.choice = nil
  end
  race.intro, race.stage = stage == 0, stage
  poll_click(not race.intro)
  local state = mem.ptr(accessor + 0x04)
  watch_kart(accessor)
  local in_bullet = state ~= nil and (mem.u32(state + 0x0C) or 0) & BULLET_BILL ~= 0
  local director, driver, busy
  if not race.intro and first_person_now() and (not in_bullet or settings.bullet == 1) then
    director, driver, busy = update(accessor)
  else
    release_pose()
  end
  if (director ~= nil) ~= was_first_person then
    was_first_person = director ~= nil
    log(was_first_person and "first person" or "the game's camera",
        was_first_person and string.format("(%s, upm %.0f)", ROTATIONS[settings.rotation + 1],
                                           applied_upm or 0) or "")
  end
  -- The view cave copies the camera of the driver's draw for the next field, and your driver
  -- sits still while the view is in its seat (hidden whole, it needs not; a Mii's face follows
  -- the game's pose, so a Mii sits still only with its face hidden).
  -- The driver's arms, unless they are at rest in the seated pose already.
  local arms = director and (settings.hands or hands.weight > 0 or not hands.drawn) and
               read_arms(accessor, director)
  if not director then
    turn_wheel(accessor, 0, true)
  elseif not arms or not settings.hands or busy or in_bullet then
    turn_wheel(accessor, 0)
  else
    local angle = hands_angle(arms)
    if angle then
      turn_wheel(accessor, angle)
    end
  end
  if director and hooks[3].installed and arm_views(director) then
    local holding = settings.lean == 0 and not in_bullet and
                    (settings.hide == 0 or settings.hide == 2 and not mem.ptr(driver + 0x100)) and
                    hold_pose(accessor, director, arms, busy)
    if not holding then
      mem.write_u32(HOLD, 0)
    end
  else
    release_pose()
  end
  -- Hide the driver (both its models, and a Mii's face) while the anchor holds the camera.
  local hide = director and installed() and model
  local ids = hide and (settings.hide == 0 and model.head_ids or settings.hide == 1 and "all")
  if not ids then
    if armed then disarm() end
    return
  end
  if armed and armed.director == director and armed.ids == ids and
      game.field() - armed.field < 60 then
    return
  end
  armed = {director = director, ids = ids, field = game.field()}
  local lo, hi = 0xFFFFFFFF, 0xFFFFFFFF
  if ids ~= "all" then
    lo, hi = mask_of(ids)
  end
  -- The hidden matrices all fall on the head's origin (the whole driver too).
  local head = model.head_id
  mem.write_u32(TARGET, head and head < model.count and head * 48 or 0)
  -- Each model's view matrices: two sets (+ 0xF4), the model's matrices each.
  for i = 0, SLOT_COUNT - 1 do
    local scn = mem.ptr(director + 0x14 + i * 4, 0)
    local start = scn and mem.u32(scn + 0xE8) == model.mdl and mem.ptr(scn + 0xF4)
    local slot = SLOTS + i * SLOT_SIZE
    if start then
      mem.write_u32(slot, start)
      mem.write_u32(slot + 4, start + 2 * model.count * 48)
      mem.write_u32(slot + 8, lo)
      mem.write_u32(slot + 12, hi)
    else
      mem.write_u32(slot, 0)
      mem.write_u32(slot + 4, 0)
    end
  end
  -- A Mii's head is a model of its own (+ 0x100), two in turn as well: their view matrix (+ 0x110).
  local face = mem.ptr(driver + 0x100)
  for i = 0, 1 do
    local head = face and mem.ptr(face + 0x14 + i * 4, 0)
    mem.write_u32(FACES + i * 4, head and head + 0x110 or 0)
  end
  mem.write_u32(ARMED, 1)
end
