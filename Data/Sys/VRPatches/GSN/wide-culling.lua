-- Sonic Adventure 2: Battle (NTSC-U): the game culls for the headset's view, not the game camera's.
--
-- The game tests each level chunk (and other models) against its camera before drawing it: the
-- sphere's centre is moved into view space by the current matrix, its depth is handed back to the
-- caller (the land table also skips chunks past its draw distance with it), then the sphere is
-- compared with a near and a far depth and, projected to the 640x480 screen, with the four screen
-- edges. In VR the eyes see wider than the game camera and look around it: chunks beside you and
-- behind you were missing. The patch hooks both copies of the test right after the depth is handed
-- back: for the comparisons only, the centre goes on into the headset's view (its pose relative to
-- the game camera, centred between the eyes), and is remapped so that the game's own screen edges
-- keep what both eyes show (vr.eye_view: canted displays like the PSVR2's turn each eye outward)
-- plus "Extra angle". The game's test then culls for what the headset shows, in any direction.
-- The camera, the depth handed back and the screen edges in memory are unchanged.
--
-- Memory (NTSC-U, the DOL, found with the agent server):
-- - 8003295C: IsOutOfView(centre r3, radius f1, depth out r4): the centre through 80114F0C (the
--   current matrix) to sp+0x1C, the depth stored to *r4, then the compares; 1 = culled. 400 calls
--   a field in Radical Highway, nearly all from the land table loop (80030854), which also skips a
--   chunk whose depth is past the table's draw distance.
-- - 80032830: the same test with the current matrix's own position (80114FA4) to sp+0x18.
-- - 803578C0: far, near (1e5, 1), the screen's right, left, bottom and top edges from its centre
--   (319, -320, 239, -240); 803578E8 / EC: the projection scales (457.06, -457.06). Read by other
--   Ninja code too: not written.
--
-- SPDX-License-Identifier: GPL-2.0-or-later

patch = {
  title = "Wide culling",
  author = "DolphinXR",
  version = "1.0",
  description = "Level chunks and models are culled for what the headset shows, around where "
    .. "you look, instead of the game camera's view: no more missing scenery at the edges and "
    .. "behind you, without drawing the whole level. For Sonic Adventure 2: Battle NTSC-U.",
  games = {"GSNE8P"},
  scratch = 0x180,
  settings = {
    {name = "mode", label = "Culling", type = "choice", options = {"Wide view", "No culling"},
     default = 0,
     description = "Wide view: the game culls what is outside a wide view around where you "
       .. "look. No culling: it draws everything within its draw distance (more work for the "
       .. "emulated console and the GPU)."},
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

-- The two tests: where the hook goes (the reload of the centre's depth after it is handed back),
-- the word there, and where the transformed centre is (from r1).
local HOOKS = {
  {address = 0x80032998, original = 0xC0010024, centre = 0x1C},
  {address = 0x80032868, original = 0xC0010020, centre = 0x18},
}
local SIGNATURE = {{0x80032984, 0x480E2589}, {0x8003299C, 0x3C608035}, {0x800329A0, 0x388378C0},
                   {0x80032990, 0xC0010024}, {0x80032994, 0xD01F0000},
                   {0x80032854, 0x480E2751}, {0x8003286C, 0x3C608035}, {0x80032870, 0x388378C0},
                   {0x80032860, 0xC0010020}, {0x80032864, 0xD01F0000},
                   {0x80030938, 0x48002025}}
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
local ROUTINE = S + 0x50

local function load_word(register, word)
  local hi = (word >> 16) & 0xFFFF
  if hi >= 0x8000 then hi = hi - 0x10000 end
  return string.format("lis %s, %d\nori %s, %s, 0x%X\n", register, hi, register, register,
                       word & 0xFFFF)
end

-- One entry per test (bl from the hook; LR is back into the test, which saved its own). r5 is
-- the transformed centre. Moves it into the headset's view and onto the game's screen edges (or
-- straight ahead for "No culling"), then does the replaced load of its depth (f0). Uses only
-- registers the test sets again after the hook: r3-r5, f0-f9.
local function routine_words()
  local o = function(address) return string.format("0x%X", address - S) end
  local text = ""
  for i, hook in ipairs(HOOKS) do
    text = text .. string.format("entry%d:\naddi r5, r1, 0x%X\nb common\n", i, hook.centre)
  end
  text = text .. "common:\n" .. load_word("r4", S) ..
    "lwz r3, " .. o(MODE) .. "(r4)\ncmpwi r3, 0\nbeq done\ncmpwi r3, 2\nbeq everything\n" ..
    "lfs f1, 0(r5)\nlfs f2, 4(r5)\nlfs f3, 8(r5)\n" ..
    "lfs f4, " .. o(EYE) .. "(r4)\nlfs f5, " .. o(EYE + 4) .. "(r4)\nlfs f6, " .. o(EYE + 8) ..
    "(r4)\nfsubs f1, f1, f4\nfsubs f2, f2, f5\nfsubs f3, f3, f6\n"
  for row = 0, 2 do
    local m = MATRIX + row * 12
    local f = 7 + row
    text = text .. string.format(
      "lfs f4, %s(r4)\nlfs f5, %s(r4)\nlfs f6, %s(r4)\nfmuls f%d, f4, f1\n" ..
      "fmadds f%d, f5, f2, f%d\nfmadds f%d, f6, f3, f%d\n",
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
  assert(ROUTINE + #words * 4 <= S + mem.scratch_size, "the routine does not fit")
  return words
end

-- The entries are the routine's first words: two instructions each.
local function entry(i)
  return ROUTINE + (i - 1) * 8
end

local routine = nil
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
  for _, hook in ipairs(HOOKS) do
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
  routine = routine or routine_words()
  if not installed then
    mem.write_u32(MODE, 0)
  end
  mem.write_f32s(AHEAD, 0, 0, -2)
  mem.ensure_code(ROUTINE, routine)
  local hooked = false
  for i, hook in ipairs(HOOKS) do
    if mem.ensure_code(hook.address, asm.branch(hook.address, entry(i), true)) then
      hooked = true
    end
  end
  if hooked then
    log("hooked the two culling tests, routine at", mem.hex(ROUTINE))
  end
  installed = true
end

local function uninstall()
  mem.write_u32(MODE, 0)
  for _, hook in ipairs(HOOKS) do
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
    return
  end
  local right, left, bottom, top = mem.f32s(BOUNDS, 4)
  local kx, ky = mem.f32s(SCALES, 2)
  local matrix, ex, ey, ez, tangents = headset_view()
  if matrix == false then
    set_mode(2, ": the headset shows more than " .. MAX_VIEW_HALF .. " degrees on a side")
    return
  end
  if not matrix or not (finite(right) and finite(left) and finite(bottom) and finite(top) and
                        finite(kx) and finite(ky)) or kx == 0 or ky == 0 then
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
