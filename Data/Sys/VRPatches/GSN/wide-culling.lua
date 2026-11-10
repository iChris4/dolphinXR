-- Sonic Adventure 2: Battle (NTSC-U): the game culls for the headset's view, not the game camera's.
--
-- The game tests each level chunk, enemy and object model against its camera before drawing it:
-- the sphere's centre is moved into view space by the current matrix (the land table's test also
-- hands its depth back to the caller, which skips chunks past its draw distance with it), then the
-- sphere is compared with a near and a far depth and, projected to the 640x480 screen, with the
-- four screen edges. In VR the eyes see wider than the game camera and look around it: chunks,
-- enemies and objects beside you and behind you were missing. The patch hooks the four copies of
-- the test right after the centre is in view space: for the comparisons only, the centre goes on
-- into the headset's view (its pose relative to the game camera, centred between the eyes), and is
-- remapped so that the game's own screen edges keep what both eyes show (vr.eye_view: canted
-- displays like the PSVR2's turn each eye outward) plus "Extra angle". The game's tests then cull
-- for what the headset shows, in any direction. The camera, the depth handed back and the screen
-- edges in memory are unchanged.
--
-- Memory (NTSC-U, the DOL, found with the agent server):
-- - 8003295C: IsOutOfView(centre r3, radius f1, depth out r4): the centre through 80114F0C (the
--   current matrix) to sp+0x1C, the depth stored to *r4, then the compares; 1 = culled. 400 calls
--   a field in Radical Highway, nearly all from the land table loop (80030854), which also skips a
--   chunk whose depth is past the table's draw distance.
-- - 80032830: the same test with the current matrix's own position (80114FA4) to sp+0x18.
-- - 8012192C / 80121A48: the same test for a model's bounding sphere (enemies, objects), centre to
--   sp+0x10 with no depth handed back: a Ninja chunk model (centre +8, radius +0x14) and a
--   GameCube model (centre +0x14, radius +0x20). 74 and 219 calls a field in White Jungle. The
--   radius is in f3 when the hook runs.
-- - 803578C0: far, near (1e5, 1), the screen's right, left, bottom and top edges from its centre
--   (319, -320, 239, -240); 803578E8 / EC: the projection scales (457.06, -457.06). Read by other
--   Ninja code too: not written.
--
-- Enemies and many objects are first culled as a whole, before any of their models is tested:
-- - 8002B958: IsObjectInView(position r3, radius f1), 1 = culled: the angle (8002B7C4, 65536 a
--   turn) between the active camera's direction and the direction from the camera to the object;
--   under 9102 (50 degrees) it is kept, else only when it is near (squared distance plus squared
--   radius under a constant). Called by the display routines of enemies (the GUN robots of White
--   Jungle) and objects, in the DOL and in the stage modules. The patch hooks the compare with 9102
--   (the angle the test keeps comes from the patch: 50 degrees, the eyes' view plus "Extra angle",
--   or everything) and, following the head, the camera direction the angle is taken from (the
--   head's forward direction in the world instead).
-- - 80175378: the cameras (one per screen), indexed by the word at r13-0x77F0 (803ADAD0): position
--   at +0, the vector to the point it looks at at +0x18.
--
-- SPDX-License-Identifier: GPL-2.0-or-later

patch = {
  title = "Wide culling",
  author = "DolphinXR",
  version = "1.1",
  description = "Level chunks, enemies and objects are culled for what the headset shows, around "
    .. "where you look, instead of the game camera's view: no more missing scenery, enemies or "
    .. "objects at the edges and behind you, without drawing the whole level. For Sonic "
    .. "Adventure 2: Battle NTSC-U.",
  games = {"GSNE8P"},
  scratch = 0x200,
  settings = {
    {name = "mode", label = "Culling", type = "choice", options = {"Wide view", "No culling"},
     default = 0,
     description = "Wide view: the game culls what is outside a wide view around where you "
       .. "look. No culling: it draws everything within its draw distance, every enemy and "
       .. "object of the level included (much more work for the emulated console and the GPU: "
       .. "in Metal Harbor about 25 times the draws)."},
    {name = "margin", label = "Extra angle", unit = "deg", default = 10, min = 0, max = 40,
     step = 5,
     description = "Kept beyond what the headset shows on each side, for the head turning "
       .. "between the game's frames."},
    {name = "follow_head", label = "Follow the head", type = "bool", default = true,
     description = "The wide view is at your eyes and turns with your head. Off: it stays on "
       .. "the game camera."},
  },
}

-- ---- The game ----

-- The four tests: where the hook goes (the load of the centre's depth for the compares), the word
-- there, and where the transformed centre is (from r1).
local HOOKS = {
  {address = 0x80032998, original = 0xC0010024, centre = 0x1C},
  {address = 0x80032868, original = 0xC0010020, centre = 0x18},
  {address = 0x80121954, original = 0xC0010018, centre = 0x10},
  {address = 0x80121A70, original = 0xC0010018, centre = 0x10},
}
local SIGNATURE = {{0x80032984, 0x480E2589}, {0x8003299C, 0x3C608035}, {0x800329A0, 0x388378C0},
                   {0x80032990, 0xC0010024}, {0x80032994, 0xD01F0000},
                   {0x80032854, 0x480E2751}, {0x8003286C, 0x3C608035}, {0x80032870, 0x388378C0},
                   {0x80032860, 0xC0010020}, {0x80032864, 0xD01F0000},
                   {0x80030938, 0x48002025},
                   {0x8012194C, 0x4BFF35C1}, {0x80121950, 0xC07F0014}, {0x80121960, 0x3C608035},
                   {0x80121964, 0x388378C0},
                   {0x80121A68, 0x4BFF34A5}, {0x80121A6C, 0xC07F0020}, {0x80121A7C, 0x3C608035},
                   {0x80121A80, 0x388378C0},
                   {0x8002B95C, 0x3C808017}, {0x8002B974, 0x3BE45378}, {0x8002B980, 0x800D8810},
                   {0x8002B9D0, 0x480EA355}, {0x8002B9E0, 0x4BFFFDE5}, {0x8002B9E8, 0x4080000C}}
-- The object test's hooks: the camera direction's address handed to the angle (sp+0x1C, after
-- the object's direction is normalized) and the compare of the angle with 9102.
local OBJECT_HOOKS = {
  turn = {address = 0x8002B9D4, original = 0x38610028},  -- addi r3, r1, 0x28
  angle = {address = 0x8002B9E4, original = 0x2C03238E}, -- cmpwi r3, 9102
}
local GAME_ANGLE = 9102     -- 50 degrees (65536 a turn)
local EVERY_ANGLE = 0x10000 -- the angle is at most half a turn: every object is kept
local CAMERA_INDEX = 0x803ADAD0
local CAMERAS = 0x80175378
local BOUNDS = 0x803578C8  -- right, left, bottom, top (screen units from its centre)
local SCALES = 0x803578E8  -- x, y projection scales
-- Without the headset's views (it has not reported them yet): the angle on each side.
local FALLBACK_HALF = 65
-- The widest the test opens a side (degrees); a headset that shows more is not culled.
local MAX_HALF = 85
local MAX_VIEW_HALF = 87
-- The test's apex is this far behind the eyes (meters): the game projects a sphere with its
-- centre's depth, which is too small for a near object far off the axis, and the eyes move
-- between the field this patch reads them and the frames the game culls with.
local APEX_BEHIND = 0.5

-- ---- Scratch memory (mem.scratch) ----

local S = mem.scratch
local MODE = S + 0x00      -- 0 the game's test, 1 in the headset's view, 2 everything passes
local MATRIX = S + 0x04    -- 9 f32: view space to the headset's (rows)
local EYE = S + 0x28       -- 3 f32: the test's apex in view space (game units)
local MAP = S + 0x34       -- 4 f32: x'' = cx x + dx (-z), y'' = cy y + dy (-z)
local AHEAD = S + 0x44     -- 3 f32: 0, 0, -2: a centre every test keeps
local TURN = S + 0x50      -- 1: the object test takes its angle from DIRECTION
local DIRECTION = S + 0x54 -- 3 f32: the head's forward direction in the world (unit)
local ANGLE = S + 0x60     -- s32: the object test keeps what is under this angle (65536 a turn)
local ROUTINE = S + 0x70

local function load_word(register, word)
  local hi = (word >> 16) & 0xFFFF
  if hi >= 0x8000 then hi = hi - 0x10000 end
  return string.format("lis %s, %d\nori %s, %s, 0x%X\n", register, hi, register, register,
                       word & 0xFFFF)
end

-- One entry per test (bl from the hook; LR is back into the test, which saved its own). r5 is
-- the transformed centre. Moves it into the headset's view and onto the game's screen edges (or
-- straight ahead for "No culling"), then does the replaced load of its depth (f0). Uses only
-- registers every test sets again after the hook: r3-r5, f0 and f4-f12 (the model tests hold the
-- radius in f3, and none of the four uses f10-f12).
local function routine_words()
  local o = function(address) return string.format("0x%X", address - S) end
  local text = ""
  for i, hook in ipairs(HOOKS) do
    text = text .. string.format("entry%d:\naddi r5, r1, 0x%X\nb common\n", i, hook.centre)
  end
  text = text .. "common:\n" .. load_word("r4", S) ..
    "lwz r3, " .. o(MODE) .. "(r4)\ncmpwi r3, 0\nbeq done\ncmpwi r3, 2\nbeq everything\n" ..
    "lfs f10, 0(r5)\nlfs f11, 4(r5)\nlfs f12, 8(r5)\n" ..
    "lfs f4, " .. o(EYE) .. "(r4)\nlfs f5, " .. o(EYE + 4) .. "(r4)\nlfs f6, " .. o(EYE + 8) ..
    "(r4)\nfsubs f10, f10, f4\nfsubs f11, f11, f5\nfsubs f12, f12, f6\n"
  for row = 0, 2 do
    local m = MATRIX + row * 12
    local f = 7 + row
    text = text .. string.format(
      "lfs f4, %s(r4)\nlfs f5, %s(r4)\nlfs f6, %s(r4)\nfmuls f%d, f4, f10\n" ..
      "fmadds f%d, f5, f11, f%d\nfmadds f%d, f6, f12, f%d\n",
      o(m), o(m + 4), o(m + 8), f, f, f, f, f)
  end
  text = text .. "fneg f6, f9\n" ..
    "lfs f4, " .. o(MAP) .. "(r4)\nlfs f5, " .. o(MAP + 4) .. "(r4)\n" ..
    "fmuls f7, f7, f4\nfmadds f7, f5, f6, f7\n" ..
    "lfs f4, " .. o(MAP + 8) .. "(r4)\nlfs f5, " .. o(MAP + 12) .. "(r4)\n" ..
    "fmuls f8, f8, f4\nfmadds f8, f5, f6, f8\n" ..
    "stfs f7, 0(r5)\nstfs f8, 4(r5)\nstfs f9, 8(r5)\nb done\neverything:\n"
  for i = 0, 2 do
    text = text .. string.format("lwz r3, %s(r4)\nstw r3, %d(r5)\n", o(AHEAD + i * 4), i * 4)
  end
  text = text .. "done:\nlfs f0, 8(r5)\nblr\n"
  local words, err = asm.assemble(text, ROUTINE)
  if not words then error("assembling the routine: " .. err) end
  -- The object test's two entries follow (bl from its hooks, r3 and r4 free, cr0 set by the
  -- angle's compare for the test's branch). "turn": with TURN set, the camera direction at
  -- sp+0x1C becomes the head's, then the replaced addi. "angle": the angle in r3 compared with
  -- ANGLE in place of 9102.
  local turn = ROUTINE + #words * 4
  local object_text = "turn:\n" .. load_word("r4", S) ..
    "lwz r3, " .. o(TURN) .. "(r4)\ncmpwi r3, 0\nbeq turned\n"
  for i = 0, 2 do
    object_text = object_text ..
      string.format("lwz r3, %s(r4)\nstw r3, 0x%X(r1)\n", o(DIRECTION + i * 4), 0x1C + i * 4)
  end
  object_text = object_text .. "turned:\naddi r3, r1, 0x28\nblr\nangle:\n" .. load_word("r4", S) ..
    "lwz r4, " .. o(ANGLE) .. "(r4)\ncmpw r3, r4\nblr\n"
  local object_words, object_err = asm.assemble(object_text, turn)
  if not object_words then error("assembling the object routine: " .. object_err) end
  for _, word in ipairs(object_words) do
    words[#words + 1] = word
  end
  assert(ROUTINE + #words * 4 <= S + mem.scratch_size, "the routine does not fit")
  -- "angle" is the object routine's last 5 words.
  return words, turn, ROUTINE + (#words - 5) * 4
end

-- The tests' entries are the routine's first words: two instructions each.
local function entry(i)
  return ROUTINE + (i - 1) * 8
end

local routine = nil
local turn_entry = nil
local angle_entry = nil
local warned = false
local installed = false

-- A bl from a hook into the scratch region (this patch's routine, maybe at another address in an
-- earlier run).
local function our_branch(word, from)
  if not word or word & 0xFC000003 ~= 0x48000001 then return false end
  local offset = word & 0x03FFFFFC
  if offset >= 0x02000000 then offset = offset - 0x04000000 end
  local target = (from + offset) & 0xFFFFFFFF
  return target >= 0x80001800 and target < 0x80003000
end

local function is_this_game()
  for _, word in ipairs(SIGNATURE) do
    if mem.u32(word[1]) ~= word[2] then
      return false
    end
  end
  for _, hook in ipairs({HOOKS[1], HOOKS[2], HOOKS[3], HOOKS[4], OBJECT_HOOKS.turn,
                         OBJECT_HOOKS.angle}) do
    local word = mem.u32(hook.address)
    if word ~= hook.original and not our_branch(word, hook.address) then
      return false
    end
  end
  return true
end

local function install()
  if not is_this_game() then
    return
  end
  if not routine then
    routine, turn_entry, angle_entry = routine_words()
  end
  if not installed then
    mem.write_u32(MODE, 0)
    mem.write_u32(TURN, 0)
    mem.write_u32(ANGLE, GAME_ANGLE)
  end
  mem.write_f32s(AHEAD, 0, 0, -2)
  mem.ensure_code(ROUTINE, routine)
  local hooked = false
  for i, hook in ipairs(HOOKS) do
    if mem.ensure_code(hook.address, asm.branch(hook.address, entry(i), true)) then
      hooked = true
    end
  end
  for _, hook in ipairs({{OBJECT_HOOKS.turn, turn_entry}, {OBJECT_HOOKS.angle, angle_entry}}) do
    if mem.ensure_code(hook[1].address, asm.branch(hook[1].address, hook[2], true)) then
      hooked = true
    end
  end
  if hooked then
    log("hooked the four culling tests and the object test, routine at", mem.hex(ROUTINE))
  end
  installed = true
end

local function uninstall()
  mem.write_u32(MODE, 0)
  mem.write_u32(TURN, 0)
  mem.write_u32(ANGLE, GAME_ANGLE)
  for _, hook in ipairs({HOOKS[1], HOOKS[2], HOOKS[3], HOOKS[4], OBJECT_HOOKS.turn,
                         OBJECT_HOOKS.angle}) do
    if our_branch(mem.u32(hook.address), hook.address) then
      mem.write_code(hook.address, hook.original)
    end
  end
  installed = false
end

function on_load()
  install()
end

function on_state_loaded()
  installed = false
  install()
end

function on_unload()
  uninstall()
end

-- ---- The headset's view ----

local function qmul(ax, ay, az, aw, bx, by, bz, bw)
  return aw * bx + ax * bw + ay * bz - az * by, aw * by - ax * bz + ay * bw + az * bx,
         aw * bz + ax * by - ay * bx + az * bw, aw * bw - ax * bx - ay * by - az * bz
end

-- The rotation's matrix transposed (its rows are the rotated frame's right, up and back axes).
local function transposed(qx, qy, qz, qw)
  return {
    1 - 2 * (qy * qy + qz * qz), 2 * (qx * qy + qz * qw), 2 * (qx * qz - qy * qw),
    2 * (qx * qy - qz * qw), 1 - 2 * (qx * qx + qz * qz), 2 * (qy * qz + qx * qw),
    2 * (qx * qz + qy * qw), 2 * (qy * qz - qx * qw), 1 - 2 * (qx * qx + qy * qy),
  }
end

local IDENTITY = {1, 0, 0, 0, 1, 0, 0, 0, 1}

-- Both eyes' views in one frame halfway between them: that frame's rotation relative to the view
-- pose, and the tangents of what the eyes show from it (left, right, down, up; left and down
-- negative). nil when the headset has not reported its views; false when it shows more than the
-- test can keep on a side.
local function eyes_extent()
  local v0, l0, r0, u0, d0, ax, ay, az, aw = vr.eye_view(0)
  local v1, l1, r1, u1, d1, bx, by, bz, bw = vr.eye_view(1)
  if not v0 or not v1 then
    return nil
  end
  if ax * bx + ay * by + az * bz + aw * bw < 0 then
    bx, by, bz, bw = -bx, -by, -bz, -bw
  end
  local cx, cy, cz, cw = ax + bx, ay + by, az + bz, aw + bw
  local n = math.sqrt(cx * cx + cy * cy + cz * cz + cw * cw)
  cx, cy, cz, cw = cx / n, cy / n, cz / n, cw / n
  local extent = {math.huge, -math.huge, math.huge, -math.huge}
  local min_forward = math.cos(math.rad(MAX_VIEW_HALF))
  for _, eye in ipairs({{l0, r0, u0, d0, ax, ay, az, aw}, {l1, r1, u1, d1, bx, by, bz, bw}}) do
    -- The eye relative to the centre frame: conjugate(centre) * eye.
    local m = transposed(qmul(-cx, -cy, -cz, cw, eye[5], eye[6], eye[7], eye[8]))
    for _, corner in ipairs({{eye[1], eye[3]}, {eye[2], eye[3]}, {eye[1], eye[4]},
                             {eye[2], eye[4]}}) do
      local x, y = math.tan(math.rad(corner[1])), math.tan(math.rad(corner[2]))
      -- The rotation applied to (x, y, -1): the transposed matrix's columns.
      local dx = m[1] * x + m[4] * y - m[7]
      local dy = m[2] * x + m[5] * y - m[8]
      local dz = m[3] * x + m[6] * y - m[9]
      local length = math.sqrt(dx * dx + dy * dy + dz * dz)
      if -dz < min_forward * length then
        return false
      end
      extent[1] = math.min(extent[1], dx / -dz)
      extent[2] = math.max(extent[2], dx / -dz)
      extent[3] = math.min(extent[3], dy / -dz)
      extent[4] = math.max(extent[4], dy / -dz)
    end
  end
  return extent, cx, cy, cz, cw
end

-- The tangent of a side's angle widened by the margin (sign: -1 left / down, 1 right / up).
local function widened(tangent, sign)
  local angle = math.deg(math.atan(sign * tangent)) + settings.margin
  return sign * math.tan(math.rad(math.min(angle, MAX_HALF)))
end

local FALLBACK = math.tan(math.rad(FALLBACK_HALF))

-- The test's frame in view space (rows of the transposed rotation), its apex (game units) and the
-- tangents it keeps (left, right, down, up). nil without a pose; false: no culling.
local function headset_view()
  local upm = vr.view_units_per_meter()
  if not upm or not (upm > 0) then
    upm = vr.units_per_meter()
  end
  local back = APEX_BEHIND * upm
  local extent, cx, cy, cz, cw = eyes_extent()
  if extent == false then
    return false
  end
  local tangents
  if extent then
    tangents = {widened(extent[1], -1), widened(extent[2], 1), widened(extent[3], -1),
                widened(extent[4], 1)}
  else
    tangents = {-FALLBACK, FALLBACK, -FALLBACK, FALLBACK}
  end
  if not settings.follow_head then
    -- Around the game camera: the widest side on every side.
    local t = math.max(-tangents[1], tangents[2], -tangents[3], tangents[4])
    return IDENTITY, 0, 0, back, {-t, t, -t, t}
  end
  local valid, px, py, pz, qx, qy, qz, qw = vr.raw_pose("head", "view")
  if not valid then
    return nil
  end
  if extent then
    qx, qy, qz, qw = qmul(qx, qy, qz, qw, cx, cy, cz, cw)
  end
  local m = transposed(qx, qy, qz, qw)
  -- The third row is the frame's back axis.
  return m, px * upm + m[7] * back, py * upm + m[8] * back, pz * upm + m[9] * back, tangents
end

local function finite(v)
  return v == v and math.abs(v) < 1e20
end

-- The map that puts the tangents low..high (a direction x / -z) on the game's edges lo..hi.
local function edge_map(low, high, lo, hi)
  local c = (hi - lo) / (high - low)
  return c, hi - c * high
end

local MODE_NAMES = {[0] = "the game's own culling", "culling for the headset's view",
                    "no culling"}
local mode_logged = nil

local function set_mode(mode, why)
  mem.write_u32(MODE, mode)
  if mode ~= mode_logged then
    log(MODE_NAMES[mode] .. (why or ""))
    mode_logged = mode
  end
end

-- ---- The object test ----

-- The active camera's direction in the world (unit): the vector to the point it looks at. nil
-- when it cannot be read.
local function camera_forward()
  local index = mem.u32(CAMERA_INDEX)
  if not index or index > 3 then
    return nil
  end
  local camera = mem.u32(CAMERAS + index * 4)
  if not camera or camera < 0x80000000 or camera >= 0x81800000 then
    return nil
  end
  local x, y, z = mem.f32s(camera + 0x18, 3)
  if not (x and finite(x) and finite(y) and finite(z)) then
    return nil
  end
  local length = math.sqrt(x * x + y * y + z * z)
  if not (length > 1e-6) then
    return nil
  end
  return x / length, y / length, z / length
end

-- A direction in view space (x right, y up, z back) in the world, for a camera looking along f
-- without rolling (SA2's cameras keep the horizon level). nil when it looks straight up or down.
local function view_to_world(fx, fy, fz, x, y, z)
  local h = math.sqrt(fx * fx + fz * fz)
  if h < 1e-3 then
    return nil
  end
  -- right = f x (0, 1, 0), up = right x f, back = -f.
  local rx, rz = -fz / h, fx / h
  local ux, uy, uz = -rz * fy, rz * fx - rx * fz, rx * fy
  return {x * rx + y * ux - z * fx, y * uy - z * fy, x * rz + y * uz - z * fz}
end

-- The angle (65536 a turn) of the cone around the view's centre that holds the corners of what
-- the tangents keep (left, right, down, up).
local function cone_angle(tangents)
  local tx = math.max(-tangents[1], tangents[2])
  local ty = math.max(-tangents[3], tangents[4])
  return math.floor(math.deg(math.atan(math.sqrt(tx * tx + ty * ty))) / 360 * 65536 + 0.5)
end

-- The object test keeps what is within `angle` of the head's direction (direction, a world
-- vector) or, without one, of the game camera's.
local function set_objects(angle, direction)
  if direction then
    mem.write_f32s(DIRECTION, direction[1], direction[2], direction[3])
    mem.write_u32(TURN, 1)
  else
    mem.write_u32(TURN, 0)
  end
  mem.write_u32(ANGLE, angle)
end

function on_frame()
  if not installed or game.field() % 60 == 0 then
    if not is_this_game() then
      if not warned then
        warn("not installed: unexpected code at " .. mem.hex(HOOKS[1].address) ..
             " or around it: is this Sonic Adventure 2: Battle NTSC-U?")
        warned = true
      end
      installed = false
      return
    end
    install()
  end
  if settings.mode == 1 then
    set_mode(2)
    set_objects(EVERY_ANGLE)
    return
  end
  local matrix, ex, ey, ez, tangents = headset_view()
  if matrix == false then
    set_mode(2, ": the headset shows more than " .. MAX_VIEW_HALF .. " degrees on a side")
    set_objects(EVERY_ANGLE)
    return
  end
  if not matrix then
    set_mode(0)
    set_objects(GAME_ANGLE)
    return
  end
  -- Objects: within the cone that holds what the headset shows (plus the extra angle), around
  -- the head's direction, or the game camera's when not following the head. A camera that cannot
  -- be read keeps every object.
  local angle = cone_angle(tangents)
  if settings.follow_head then
    local fx, fy, fz = camera_forward()
    local direction = fx and view_to_world(fx, fy, fz, -matrix[7], -matrix[8], -matrix[9])
    if direction then
      set_objects(angle, direction)
    else
      set_objects(EVERY_ANGLE)
    end
  else
    set_objects(angle)
  end
  local right, left, bottom, top = mem.f32s(BOUNDS, 4)
  local kx, ky = mem.f32s(SCALES, 2)
  if not (finite(right) and finite(left) and finite(bottom) and finite(top) and finite(kx) and
          finite(ky)) or kx == 0 or ky == 0 then
    set_mode(0)
    return
  end
  -- The directions the game's edges keep: x / -z in left / kx .. right / kx, y / -z between
  -- bottom / ky and top / ky (ky is negative: the screen's y goes down).
  local x_lo, x_hi = left / kx, right / kx
  local y_lo, y_hi = math.min(bottom / ky, top / ky), math.max(bottom / ky, top / ky)
  if not (x_hi > x_lo and y_hi > y_lo) then
    set_mode(0)
    return
  end
  local cx, dx = edge_map(tangents[1], tangents[2], x_lo, x_hi)
  local cy, dy = edge_map(tangents[3], tangents[4], y_lo, y_hi)
  mem.write_f32s(MATRIX, table.unpack(matrix))
  mem.write_f32s(EYE, ex, ey, ez)
  mem.write_f32s(MAP, cx, dx, cy, dy)
  set_mode(1)
end
