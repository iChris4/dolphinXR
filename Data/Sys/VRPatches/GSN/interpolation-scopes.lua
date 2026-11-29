-- Copyright 2026 Dolphin Emulator Project
-- SPDX-License-Identifier: GPL-2.0-or-later
--
-- Sonic Adventure 2: Battle (GSNE8P): tells frame interpolation which game object drew each draw
-- (VR::InterpolationScopes), as SA2B VR's draw scopes do on the PC.
--
-- The game draws its objects from one task runner (around 80071300-80071A00): for each kind of
-- displayer (disp, delayed, sorted, late, last, shadow) a loop over a task level and one over a
-- task's children, each calling the task's displayer as
--   lwz r12, off(r29|r30); ...; mtlr r12; addi r3, r29|r30, 0; blrl
-- Each blrl is hooked: the cave sends a scope marker into the GPU's command stream (an XF load
-- into XF memory nothing uses, see InterpolationScopes.h) with the task, calls the displayer, and
-- sends the marker that ends the scope. The GPU ignores the markers; the decoder gives each draw
-- the scope it is in.
--
-- Characters: a player's own task (playertp, 801E7788, two players) is marked as a player with its
-- position (its taskwk's, task +0x34, pos at +0x14), and a task that descends from one (up to 4
-- parents, task +0x8) carries that player as its owner: frame interpolation moves a character's
-- parts with it.
--
-- Effects drawn around a point of their own (anchors, SA2B VR's shield anchors): each piece of a
-- shield (a band, whose rings turn) or of invincibility (a star) is a task of its own. The cave
-- knows them by the displayer it calls: the anchor's start marker carries the piece's age (the
-- scope's part), its end marker the point the piece was drawn at, read after the displayer (the
-- stars copy the character's point into their work as they draw). Frame interpolation keeps them
-- out of the pairing and moves each by its point's step.
-- Sonic and the other walkers (GetBarrierP 800374E0, GetThunderBarrierP 800375FC,
-- GetInvincibleBodyForAMomentP 800373B8 create a task at level 2 whose children are the pieces):
--   800BD5C0  a band of the shield: drawn at its parent's point (taskwk +0x14), age taskwk +0x2
--   800BDD88  a band of the magnetic shield: the same
--   800BD120  a star of invincibility: point taskwk +0x14 (copied as it draws), age taskwk +0x2
-- Tails' and Eggman's mechs (their pieces are children of the player, spawned every frame and kept
-- where they were spawned for a few frames):
--   800B8E58  a band of the shield (exec 800B8D64): point taskwk +0x14, age taskwk +0x6
--   800B8968  a band of the magnetic shield (exec 800B88E8): point anywk +0x10, age anywk +0x2
--   800B9BB4  a star of invincibility (exec 800B9AF4): point anywk +0x10, age anywk +0x2

patch = {
  title = "Interpolation: game objects",
  author = "DolphinXR",
  version = "0.4",
  description = "Tells frame interpolation which game object drew each draw, so look-alike "
    .. "objects (rings, enemies, lasers) are not paired with one another, a character's parts "
    .. "move with it and shields stay steady. Only used while Frame Interpolation is on (in VR or "
    .. "on a monitor).",
  games = {"GSNE8P"},
  scratch = 0x400,
}

local KIND_OBJECT = 1
local KIND_PLAYER = 2
local KIND_ANCHOR = 3
-- Effects drawn around a point of their own: the displayer; where its point is ("twp": the task's
-- taskwk, "awp": its anywk, "parent": its parent's taskwk) and at which offset; where its age is
-- and at which offset (16 bits).
local ANCHORS = {
  {0x800BD5C0, "parent", 0x14, "twp", 0x2},  -- a band of the shield
  {0x800BDD88, "parent", 0x14, "twp", 0x2},  -- a band of the magnetic shield
  {0x800BD120, "twp", 0x14, "twp", 0x2},     -- a star of invincibility
  {0x800B8E58, "twp", 0x14, "twp", 0x6},     -- a band of a mech's shield
  {0x800B8968, "awp", 0x10, "awp", 0x2},     -- a band of a mech's magnetic shield
  {0x800B9BB4, "awp", 0x10, "awp", 0x2},     -- a star of a mech's invincibility
}
local WORK = {twp = 0x34, awp = 0x40}
local PLAYERTP = 0x801E7788
local MARKER_ADDRESS = 0x04C0
local MARKER_MAGIC = 0x56525343

-- The blrl of each displayer loop, the instruction before it (addi r3, rN, 0), and the displayer
-- kind (the scope's part).
local HOOKS = {
  {0x80071310, 0x387D0000, 5}, {0x800713B8, 0x387E0000, 5},  -- shadow
  {0x80071450, 0x387D0000, 4}, {0x800714F8, 0x387E0000, 4},  -- last
  {0x80071590, 0x387D0000, 3}, {0x80071638, 0x387E0000, 3},  -- late
  {0x800716D0, 0x387D0000, 2}, {0x80071778, 0x387E0000, 2},  -- sorted
  {0x80071810, 0x387D0000, 1}, {0x800718B8, 0x387E0000, 1},  -- delayed
  {0x80071950, 0x387D0000, 0}, {0x800719F8, 0x387E0000, 0},  -- disp
}
local BLRL = 0x4E800021
local MTLR_R12 = 0x7D8803A6

local S = mem.scratch
local CAVE = S

local function is_this_game()
  for _, hook in ipairs(HOOKS) do
    if mem.u32(hook[1] - 8) ~= MTLR_R12 or mem.u32(hook[1] - 4) ~= hook[2] then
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
-- (the player the task is or descends from), the scope's marker (an anchor's with its age, a
-- player's with its position, or an object's), the displayer, the end's marker (an anchor's with
-- its point).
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
  text = text .. string.format([[
common:
stwu r1, -0x20(r1)
mflr r0
stw r0, 0x24(r1)
stw r3, 0x8(r1)
stw r12, 0xC(r1)
li r0, 0
stw r0, 0x10(r1)
lis r5, 0x%X
lwz r6, 0x%X(r5)
lwz r7, 0x%X(r5)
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
]], PLAYERTP >> 16, PLAYERTP & 0xFFFF, (PLAYERTP + 4) & 0xFFFF)
  -- The anchors: the function about to be called (r12) against each displayer.
  for i, a in ipairs(ANCHORS) do
    text = text .. string.format([[
lis r6, 0x%X
ori r6, r6, 0x%X
cmplw r12, r6
beq anchor%d
]], a[1] >> 16, a[1] & 0xFFFF, i)
  end
  -- A player: its position (taskwk +0x14), the owner itself.
  text = text .. string.format([[
cmplw r9, r3
bne object
lwz r11, 0x34(r3)
cmpwi r11, 0
beq object
addi r11, r11, 0x14
rlwinm r4, r4, 0, 16, 31
oris r4, r4, 0x%X
b point
]], 0x8000 | (KIND_PLAYER << 8))
  for i, a in ipairs(ANCHORS) do
    text = text .. string.format("anchor%d:\n", i)
    if a[2] == "parent" then
      text = text .. "lwz r11, 0x8(r3)\ncmpwi r11, 0\nbeq object\nlwz r11, 0x34(r11)\n"
    else
      text = text .. string.format("lwz r11, 0x%X(r3)\n", WORK[a[2]])
    end
    -- The point's address kept for the end marker; the start marker: an anchor with its age.
    text = text .. string.format([[
cmpwi r11, 0
beq object
lwz r10, 0x%X(r3)
cmpwi r10, 0
beq object
lhz r4, 0x%X(r10)
addi r11, r11, 0x%X
stw r11, 0x10(r1)
oris r4, r4, 0x%X
b object
]], WORK[a[4]], a[5], a[3], KIND_ANCHOR << 8)
  end
  -- A scope with a point (r4 its kind word, r11 the point, r9 the owner).
  text = text .. "point:\n" .. marker(7) .. [[
stw r4, -0x8000(r5)
stw r3, -0x8000(r5)
stw r9, -0x8000(r5)
lwz r6, 0(r11)
stw r6, -0x8000(r5)
lwz r6, 4(r11)
stw r6, -0x8000(r5)
lwz r6, 8(r11)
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
lwz r11, 0x10(r1)
cmpwi r11, 0
beq plain_end
]] .. marker(7) .. [[
lis r6, 0x8000
stw r6, -0x8000(r5)
li r6, 0
stw r6, -0x8000(r5)
stw r6, -0x8000(r5)
lwz r6, 0(r11)
stw r6, -0x8000(r5)
lwz r6, 4(r11)
stw r6, -0x8000(r5)
lwz r6, 8(r11)
stw r6, -0x8000(r5)
b done
plain_end:
]] .. marker(2) .. [[
li r6, 0
stw r6, -0x8000(r5)
done:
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
    if word ~= BLRL and not ours(hook[1], word) then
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
    log("hooks installed on the task runner's displayer calls, cave at", mem.hex(CAVE))
  end
end

local function uninstall()
  for _, hook in ipairs(HOOKS) do
    if ours(hook[1], mem.u32(hook[1])) then
      mem.write_code(hook[1], BLRL)
    end
  end
end

function on_load()
  if is_this_game() then
    install()
  else
    warn("unexpected code at the task runner's displayer calls (80071310...): is this Sonic "
         .. "Adventure 2: Battle NTSC-U?")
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
