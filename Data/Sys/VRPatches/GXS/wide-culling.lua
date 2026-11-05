-- Sonic Adventure DX (NTSC-U): the game culls for the headset's view, not the game camera's.
--
-- The game tests each level chunk and object against its camera before drawing it: the sphere's
-- centre is moved into view space by the current matrix (8004B530), then compared with a near and
-- a far depth bound and, projected to the 640x480 screen, with the four screen edges. In VR the
-- eyes see wider than the game camera and look around it: chunks and objects beside you and behind
-- you were missing. The patch hooks the transform: for the culling tests only, the centre goes on
-- into the headset's view (its pose relative to the game camera, centred between the eyes), and the
-- screen edges are opened to what both eyes show (vr.eye_view: canted displays like the PSVR2's
-- turn each eye outward) plus "Extra angle". The game's own test then culls for what the headset
-- shows, in any direction. The camera itself is unchanged.
--
-- Memory (NTSC-U, the code module _Main.plf, found with the agent server):
-- - 8004B530 (in the DOL): transforms the point at r3 by the current matrix into r4 (a leaf
--   function). 56 culling tests in _Main call it, then load the centre's z and the far bound:
--   `lfs f2, X(r1)` `lis r3, 0x8066` `lfs f0, 0x1584(r3)` after the call. The hook recognises
--   them by these two last words at the return address; the other callers are left alone.
-- - 80661580 / 84: the near and far depth bounds (-1, -3000), from 800A7558 / 54 by 804DB564.
--   800A756C-78: the screen bounds (0, 0, 639, 479); 800A757C-88: the projection scales and centre
--   (457, -320, 320, 240), 8052CC0C a factor (-1): the screen x is centre + factor * scale * x / z.
-- - 8034B5F0: the land table's draw-distance list, every chunk within 0.5 * far of a point
--   0.5 * far ahead of the camera. The patch centres it at the camera with a radius of far (the
--   chunks around you in every direction; their own tests then cull them).
-- - The former "VR Disable Culling (agent)" and "VR Disable Object Culling (agent)" codes made the
--   tests always pass. Savestates made with them keep their code in memory: the patch puts the
--   game's code back.
--
-- SPDX-License-Identifier: GPL-2.0-or-later

patch = {
  title = "Wide culling",
  author = "DolphinXR",
  version = "1.0",
  description = "Level chunks and objects are culled for what the headset shows, around where "
    .. "you look, instead of the game camera's view: no more missing scenery and objects at the "
    .. "edges and behind you, without drawing the whole level. Replaces the \"VR Disable "
    .. "Culling\" codes. For Sonic Adventure DX NTSC-U.",
  games = {"GXSE8P"},
  scratch = 0x180,
  settings = {
    {name = "mode", label = "Culling", type = "choice", options = {"Wide view", "No culling"},
     default = 0,
     description = "Wide view: the game culls what is outside a wide view around where you "
       .. "look. No culling: it draws everything around you (more work for the emulated console "
       .. "and the GPU)."},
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

local TRANSFORM = 0x8004B530
local TRANSFORM_ORIGINAL = 0x3CA0800C  -- lis r5, 0x800C
local TRANSFORM_NEXT = 0x8004B534
local TEST_WORD_1 = 0x3C608066         -- lis r3, 0x8066 (after the call's lfs of the centre's z)
local TEST_WORD_2 = 0xC0031584         -- lfs f0, 0x1584(r3): the far bound
local SIGNATURE = {{0x8004B534, 0xE0C30000}, {0x8004B58C, 0x4E800020},
                   {0x804DB1AC, 0x4BB70385}, {0x804DB1B4, 0x3C608066}, {0x804DB1B8, 0xC0031584},
                   {0x804D8874, 0x4BB72CBD}, {0x804D8880, 0xC0031584},
                   {0x804DB57C, 0x38A37554}, {0x8034B634, 0xC0670000}, {0x8034B664, 0x4BCFFE39},
                   {0x804DB1F4, 0x3883CC0C}, {0x8052CC0C, 0xBF800000}}
-- The draw-distance list: original and patched words (fmuls f31, f3, f0 -> fmr f31, f3: radius
-- far; stfs f1, 0x10(r1) -> stfs f2: the centre's z is 0, at the camera).
local LIST = {{0x8034B654, 0xEFE30032, 0xFFE01890}, {0x8034B660, 0xD0210010, 0xD0410010}}
-- The former codes' words and the game's (IsVisible and its sibling returned 1, the two land
-- table tests were skipped, the depth bounds' setter did not store).
local FORMER_CODES = {{0x804DB170, 0x38600001, 0x9421FFD0}, {0x804DB174, 0x4E800020, 0x7C0802A6},
                      {0x804DB2C0, 0x38600001, 0x9421FFD0}, {0x804DB2C4, 0x4E800020, 0x7C0802A6},
                      {0x804D883C, 0x4800013C, 0x4182013C}, {0x804CE80C, 0x48000140, 0x41820140},
                      {0x804DB594, 0x60000000, 0xD0241580}, {0x804DB598, 0x60000000, 0xD0031584}}
local DEPTH_BOUNDS = 0x80661580   -- near, far (negative)
local CLIP = 0x800A7554           -- far, near (positive)
local SCREEN_BOUNDS = 0x800A756C  -- left, top, right, bottom
local SCREEN_ORIGINAL = {0, 0, 639, 479}
local PROJECTION = 0x800A757C     -- x scale, y scale, x centre, y centre
local PROJECTION_FACTOR = 0x8052CC0C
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
local RETURN = S + 0x04    -- the test's return address
local DST = S + 0x08       -- where the transform wrote the centre
local MATRIX = S + 0x10    -- 9 f32: view space to the headset's (rows)
local EYE = S + 0x34       -- 3 f32: the test's apex in view space (game units)
local AHEAD = S + 0x40     -- 3 f32: 0, 0, -2: a centre every test keeps
local ROUTINE = S + 0x50

local function load_word(register, word)
  local hi = (word >> 16) & 0xFFFF
  if hi >= 0x8000 then hi = hi - 0x10000 end
  return string.format("lis %s, %d\nori %s, %s, 0x%X\n", register, hi, register, register,
                       word & 0xFFFF)
end

-- Jumped to from the transform's first instruction (LR is its caller's return address). A
-- culling test's call runs the transform, then moves the centre into the headset's view (or
-- straight ahead for "No culling"); any other call goes on into the transform. Uses only
-- registers the transform may change (r0, r4-r12 volatile, f1-f9; r4 keeps its value).
local function routine_words()
  local o = function(address) return string.format("0x%X", address - S) end
  local text = "mflr r12\nlwz r11, 4(r12)\n" .. load_word("r5", TEST_WORD_1) ..
    "cmpw r11, r5\nbne plain\nlwz r11, 8(r12)\n" .. load_word("r5", TEST_WORD_2) ..
    "cmpw r11, r5\nbne plain\n" .. load_word("r5", S) ..
    "lwz r11, " .. o(MODE) .. "(r5)\ncmpwi r11, 0\nbeq plain\n" ..
    "stw r12, " .. o(RETURN) .. "(r5)\nstw r4, " .. o(DST) .. "(r5)\nbl plain\n" ..
    load_word("r5", S) ..
    "lwz r4, " .. o(DST) .. "(r5)\nlwz r11, " .. o(MODE) .. "(r5)\ncmpwi r11, 2\n" ..
    "beq everything\n" ..
    "lfs f1, 0(r4)\nlfs f2, 4(r4)\nlfs f3, 8(r4)\n" ..
    "lfs f4, " .. o(EYE) .. "(r5)\nlfs f5, " .. o(EYE + 4) .. "(r5)\nlfs f6, " .. o(EYE + 8) ..
    "(r5)\nfsubs f1, f1, f4\nfsubs f2, f2, f5\nfsubs f3, f3, f6\n"
  for row = 0, 2 do
    local m = MATRIX + row * 12
    local f = 7 + row
    text = text .. string.format(
      "lfs f4, %s(r5)\nlfs f5, %s(r5)\nlfs f6, %s(r5)\nfmuls f%d, f4, f1\n" ..
      "fmadds f%d, f5, f2, f%d\nfmadds f%d, f6, f3, f%d\n",
      o(m), o(m + 4), o(m + 8), f, f, f, f, f)
  end
  text = text .. "stfs f7, 0(r4)\nstfs f8, 4(r4)\nstfs f9, 8(r4)\nb done\neverything:\n"
  for i = 0, 2 do
    text = text .. string.format("lwz r0, %s(r5)\nstw r0, %d(r4)\n", o(AHEAD + i * 4), i * 4)
  end
  -- plain: the transform's first instruction (lis r5, 0x800C), then on into it.
  text = text .. "done:\nlwz r12, " .. o(RETURN) .. "(r5)\nmtlr r12\nblr\n" ..
    "plain:\nlis r5, -32756\n" .. string.format("b `0x%X`\n", TRANSFORM_NEXT)
  local words, err = asm.assemble(text, ROUTINE)
  if not words then error("assembling the routine: " .. err) end
  assert(ROUTINE + #words * 4 <= S + mem.scratch_size, "the routine does not fit")
  return words
end

local routine = nil
local warned = false
local installed = false
local rewrites_seen = 0
local warned_codes = false

local function matches(address, a, b)
  local word = mem.u32(address)
  return word == a or word == b
end

-- A b from the transform into the scratch region (this patch's routine, maybe at another address
-- in an earlier run).
local function our_branch(word)
  if not word or word & 0xFC000003 ~= 0x48000000 then return false end
  local offset = word & 0x03FFFFFC
  if offset >= 0x02000000 then offset = offset - 0x04000000 end
  local target = (TRANSFORM + offset) & 0xFFFFFFFF
  return target >= 0x80001800 and target < 0x80003000
end

local function is_this_game()
  for _, word in ipairs(SIGNATURE) do
    if mem.u32(word[1]) ~= word[2] then
      return false
    end
  end
  for _, word in ipairs(LIST) do
    if not matches(word[1], word[2], word[3]) then return false end
  end
  for _, word in ipairs(FORMER_CODES) do
    if not matches(word[1], word[2], word[3]) then return false end
  end
  local hook = mem.u32(TRANSFORM)
  return hook == TRANSFORM_ORIGINAL or our_branch(hook)
end

-- The game's code where the former codes left theirs (a savestate made with them, or a code
-- still on). Returns how many words it put back.
local function restore_former_codes()
  local count = 0
  for _, word in ipairs(FORMER_CODES) do
    if mem.u32(word[1]) == word[2] then
      mem.write_code(word[1], word[3])
      count = count + 1
    end
  end
  -- The object code also wrote infinite depth bounds: the setter's values.
  local near = mem.f32(DEPTH_BOUNDS)
  if near and (near ~= near or math.abs(near) == math.huge) then
    mem.write_f32s(DEPTH_BOUNDS, -mem.f32(CLIP + 4), -mem.f32(CLIP))
  end
  return count
end

local function write_screen(left, top, right, bottom)
  mem.write_f32s(SCREEN_BOUNDS, left, top, right, bottom)
end

-- Returns how many of the former codes' words it put back.
local function install()
  if not is_this_game() then
    return 0
  end
  routine = routine or routine_words()
  if not installed then
    mem.write_u32(MODE, 0)
  end
  mem.write_f32s(AHEAD, 0, 0, -2)
  mem.ensure_code(ROUTINE, routine)
  for _, word in ipairs(LIST) do
    mem.ensure_code(word[1], word[3])
  end
  local count = restore_former_codes()
  if count > 0 then
    log("put back the game's culling code where the former no-culling codes left theirs (" ..
        count .. " words)")
  end
  if mem.ensure_code(TRANSFORM, asm.branch(TRANSFORM, ROUTINE, false)) then
    log("hooked the culling tests' transform, routine at", mem.hex(ROUTINE))
  end
  installed = true
  return count
end

local function uninstall()
  mem.write_u32(MODE, 0)
  if our_branch(mem.u32(TRANSFORM)) then
    mem.write_code(TRANSFORM, TRANSFORM_ORIGINAL)
  end
  for _, word in ipairs(LIST) do
    if mem.u32(word[1]) == word[3] then
      mem.write_code(word[1], word[2])
    end
  end
  if installed then
    write_screen(table.unpack(SCREEN_ORIGINAL))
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

function on_frame()
  if not installed or game.field() % 60 == 0 then
    if not is_this_game() then
      if not warned then
        warn("not installed: unexpected code at " .. mem.hex(TRANSFORM) ..
             " or in its tests: is this Sonic Adventure DX NTSC-U?")
        warned = true
      end
      return
    end
    local was_installed = installed
    -- Words put back while running (not after a savestate load): a former code is still on.
    if install() > 0 and was_installed then
      rewrites_seen = rewrites_seen + 1
      if rewrites_seen >= 2 and not warned_codes then
        warn("the former \"VR Disable Culling\" codes keep writing theirs: turn them off "
             .. "(Cheats), this patch replaces them")
        warned_codes = true
      end
    end
  end
  if settings.mode == 1 then
    set_mode(2)
    write_screen(table.unpack(SCREEN_ORIGINAL))
    return
  end
  local sx, sy, ox, oy = mem.f32s(PROJECTION, 4)
  local k = mem.f32(PROJECTION_FACTOR)
  local matrix, ex, ey, ez, tangents = headset_view()
  if matrix == false then
    set_mode(2, ": the headset shows more than " .. MAX_VIEW_HALF .. " degrees on a side")
    write_screen(table.unpack(SCREEN_ORIGINAL))
    return
  end
  if not matrix or not (finite(sx) and finite(sy) and finite(ox) and finite(oy) and finite(k)) or
     sx == 0 or sy == 0 or k == 0 then
    set_mode(0)
    write_screen(table.unpack(SCREEN_ORIGINAL))
    return
  end
  mem.write_f32s(MATRIX, table.unpack(matrix))
  mem.write_f32s(EYE, ex, ey, ez)
  -- A direction x / -z = t is at screen x = centre - factor * scale * t.
  local x1, x2 = ox - k * sx * tangents[1], ox - k * sx * tangents[2]
  local y1, y2 = oy - k * sy * tangents[3], oy - k * sy * tangents[4]
  write_screen(math.min(x1, x2), math.min(y1, y2), math.max(x1, x2), math.max(y1, y2))
  set_mode(1)
end
