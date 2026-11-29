-- Copyright 2026 Dolphin Emulator Project
-- SPDX-License-Identifier: GPL-2.0-or-later
--
-- Sonic Adventure DX (GXSE8P): tells frame interpolation which game object drew each draw
-- (VR::InterpolationScopes), as SADX VR's draw scopes do on the PC.
--
-- The game runs and displays its objects (ObjectMaster: next +0x0, parent +0x8, child +0xC,
-- MainSub +0x10, DisplaySub +0x14, Data1 +0x20) from four loops in _Main.plf, the PC's
-- RunObjectIndex, RunObjectChildren, DisplayObjectChildren and DisplayObjectIndex (objects also
-- draw from their MainSub). Each calls the object's function as
--   ...; mtctr r12; bctrl      (r3 = the object)
-- Each bctrl is hooked: the cave sends a scope marker into the GPU's command stream (an XF load
-- into XF memory nothing uses, see InterpolationScopes.h) with the object, calls the function, and
-- sends the marker that ends the scope. The GPU ignores the markers.
--
-- Characters: a player's own object (PlayerPtrs, 807A82A0, the first two players: Tails follows
-- Sonic as the second) is marked as a player with its position (Data1 +0x20), and an object that
-- descends from one (up to 4 parents) carries that player as its owner: frame interpolation moves
-- a character's parts with it.

patch = {
  title = "Interpolation: game objects",
  author = "DolphinXR",
  version = "0.1",
  description = "Tells frame interpolation which game object drew each draw, so look-alike "
    .. "objects (rings, enemies) are not paired with one another and a character's parts move "
    .. "with it. Only used while Frame Interpolation is on (in VR or on a monitor).",
  games = {"GXSE8P"},
  scratch = 0x200,
}

local KIND_OBJECT = 1
local KIND_PLAYER = 2
local MARKER_ADDRESS = 0x04C0
local MARKER_MAGIC = 0x56525343
local PLAYERS = 0x807A82A0   -- PlayerPtrs (ObjectMaster *[8])

-- The bctrl of each call, the instruction two before it (mtctr r12 is the one before), and the
-- scope's part: 0 MainSub, 1 DisplaySub.
local HOOKS = {
  {0x803DAAC8, 0x81830010, 0},  -- RunObjectChildren
  {0x803DAB54, 0x81830010, 0},  -- an object's children run by its MainSub
  {0x803DB6F0, 0x901D0004, 0},  -- every list (list 8 as 7)
  {0x803DB754, 0x901D0004, 0},  -- every list
  {0x803DBAD8, 0x901E0004, 0},  -- RunObjectIndex
  {0x803DB828, 0x7EE3BB78, 1},  -- DisplayObjectChildren, unrolled over the levels below
  {0x803DB854, 0x7F03C378, 1},
  {0x803DB880, 0x7F03C378, 1},
  {0x803DB8AC, 0x7F03C378, 1},
  {0x803DB8D8, 0x7F03C378, 1},
  {0x803DB904, 0x7F03C378, 1},
  {0x803DB930, 0x7F03C378, 1},
  {0x803DB95C, 0x7EE3BB78, 1},
  {0x803DBA38, 0x7FE3FB78, 1},  -- DisplayObjectIndex
}
local BCTRL = 0x4E800421
local MTCTR_R12 = 0x7D8903A6

local S = mem.scratch
local CAVE = S

local function is_this_game()
  for _, hook in ipairs(HOOKS) do
    if mem.u32(hook[1] - 8) ~= hook[2] or mem.u32(hook[1] - 4) ~= MTCTR_R12 then
      return false
    end
  end
  return true
end

-- The start of a marker of `words` words: the XF load's command and header, and the magic. r5
-- points 0x8000 past the write-gather pipe (0xCC008000), so that the stores reach it with a 16-bit
-- displacement.
local function marker(words)
  return string.format([[
lis r5, 0xCC01
li r6, 0x10
stb r6, -0x8000(r5)
lis r6, %d
ori r6, r6, 0x%X
stw r6, -0x8000(r5)
lis r6, 0x%X
ori r6, r6, 0x%X
stw r6, -0x8000(r5)
]], words - 1, MARKER_ADDRESS, MARKER_MAGIC >> 16, MARKER_MAGIC & 0xFFFF)
end

-- One entry per hook (r4 = the marker's kind word; b common), then the common code: the owner
-- (the player the object is or descends from), the scope's marker (a player's with its position,
-- or an object's with its owner), the function, the end's marker.
local function cave_words()
  local text = ""
  for i, hook in ipairs(HOOKS) do
    text = text .. string.format([[
entry%d:
lis r4, 0x%X
ori r4, r4, %d
b common
]], i, KIND_OBJECT << 8, hook[3])
  end
  -- PLAYERS's low half is past 0x7FFF: the high half is rounded up and the displacements are
  -- negative.
  local high = (PLAYERS + 0x8000) >> 16
  local low = PLAYERS - (high << 16)
  text = text .. string.format([[
common:
stwu r1, -0x20(r1)
mflr r0
stw r0, 0x24(r1)
stw r3, 0x8(r1)
stw r12, 0xC(r1)
lis r5, 0x%X
lwz r6, %d(r5)
lwz r7, %d(r5)
mr r9, r3
li r10, 5
find:
cmpwi r9, 0
beq none
cmplw r9, r6
beq found
cmplw r9, r7
beq found
lwz r9, 0x8(r9)
addi r10, r10, -1
cmpwi r10, 0
bne find
none:
li r9, 0
found:
cmplw r9, r3
bne object
lwz r11, 0x20(r3)
cmpwi r11, 0
beq object
rlwinm r4, r4, 0, 16, 31
oris r4, r4, 0x%X
]], high, low, low + 4, 0x8000 | (KIND_PLAYER << 8))
    .. marker(7) .. [[
stw r4, -0x8000(r5)
stw r3, -0x8000(r5)
stw r3, -0x8000(r5)
lwz r6, 0x20(r11)
stw r6, -0x8000(r5)
lwz r6, 0x24(r11)
stw r6, -0x8000(r5)
lwz r6, 0x28(r11)
stw r6, -0x8000(r5)
b call
object:
]] .. marker(4) .. [[
stw r4, -0x8000(r5)
stw r3, -0x8000(r5)
stw r9, -0x8000(r5)
call:
lwz r3, 0x8(r1)
lwz r12, 0xC(r1)
mtctr r12
bctrl
]] .. marker(2) .. [[
li r6, 0
stw r6, -0x8000(r5)
lwz r0, 0x24(r1)
mtlr r0
addi r1, r1, 0x20
blr
]]
  local words, err = asm.assemble(text, CAVE)
  if not words then error("assembling the cave: " .. err) end
  assert(CAVE + #words * 4 <= S + mem.scratch_size, "the cave does not fit in the scratch memory")
  return words
end

-- Each hook's entry is three words: lis, ori, b.
local function entry(i)
  return CAVE + (i - 1) * 12
end

local function ours(hook, word)
  if not word or word & 0xFC000003 ~= 0x48000001 then return false end
  local offset = word & 0x03FFFFFC
  if offset >= 0x02000000 then offset = offset - 0x04000000 end
  local target = (hook + offset) & 0xFFFFFFFF
  return target >= 0x80001800 and target < 0x80003000
end

local cave = nil

local function install()
  for _, hook in ipairs(HOOKS) do
    local word = mem.u32(hook[1])
    if word ~= BCTRL and not ours(hook[1], word) then
      return
    end
  end
  cave = cave or cave_words()
  mem.ensure_code(CAVE, cave)
  local changed = false
  for i, hook in ipairs(HOOKS) do
    changed = mem.ensure_code(hook[1], asm.branch(hook[1], entry(i), true)) or changed
  end
  if changed then
    log("hooks installed on the object loops' calls, cave at", mem.hex(CAVE))
  end
end

local function uninstall()
  for _, hook in ipairs(HOOKS) do
    if ours(hook[1], mem.u32(hook[1])) then
      mem.write_code(hook[1], BCTRL)
    end
  end
end

function on_load()
  if is_this_game() then
    install()
  else
    warn("unexpected code at the object loops' calls (803DAAC8...): is this Sonic Adventure DX "
         .. "NTSC-U with _Main.plf loaded?")
  end
end

function on_state_loaded()
  if is_this_game() then
    install()
  end
end

function on_unload()
  uninstall()
end
