-- Skies of Arcadia Legends (NTSC-U): the game culls for the headset's view, not the game camera's.
--
-- The game tests each model against its camera before drawing it (Sega's Ninja library, as in
-- Sonic Adventure 2): the model's bounding sphere is moved into view space by the current matrix,
-- then compared with a near and a far depth and, projected to the 640x480 screen, with the four
-- screen edges. In VR the eyes see wider than the game camera and look around it: the arena's
-- walls and floor beside you and behind you were missing, mostly in battles, where the camera
-- swings around the characters. The patch hooks the test right after the centre is in view space:
-- for the comparisons only, the centre goes on into the headset's view (its pose relative to the
-- game camera, centred between the eyes), and is remapped so that the game's own screen edges
-- keep what both eyes show (vr.eye_view: canted displays like the PSVR2's turn each eye outward)
-- plus "Extra angle". The test then culls for what the headset shows, in any direction.
--
-- Frame interpolation draws images between the game's last two frames, from cameras between
-- theirs: a battle camera that swoops 25 to 50 degrees in one frame looked, in those images, at
-- places culled from the newer frame (black holes for one frame). While it runs, the routine also
-- keeps what the previous frame's camera saw: it notes the camera's view each time it changes (the
-- base of the matrix stack, which the game rebuilds once a frame), and hands the test the centre
-- as seen from the current or the previous camera, whichever puts the sphere further inside the
-- view. On a monitor without a headset, the game camera's own view plus "Extra angle" is used the
-- same way. (Some battle shots also leave out walls near the camera on purpose: those holes stay,
-- as they do without any culling.)
--
-- Memory (NTSC-U, the DOL, found with the agent server):
-- - 80288C68: the model test (model r3: centre + 8, radius + 0x14; 1 = culled). The centre goes
--   through 80291B84 (r3 = 0: the current matrix) to sp+8, then its depth is loaded for the
--   compares at 80288C8C (hooked). About 200 calls a frame in a battle, from the model drawers
--   (most of them called through pointers).
-- - 80345850: far, near (60000, 1.1), the screen's right, left, bottom and top edges from its
--   centre (319, -320, 239, -240); 80345878: the projection scales (609.73, -554.30). A flag at
--   r13 - 0x687C takes the depths from 80345828 instead (300, 2).
-- - 80347EB0: the base of the matrix stack (80347EB4: the current matrix). Each frame the game
--   builds the camera's view there (PSMTXIdentity, PSMTXCopy, then a look-at multiplied onto it:
--   8028B880 -> 8029CEC0), before drawing.
--
-- SPDX-License-Identifier: GPL-2.0-or-later

patch = {
  title = "Wide culling",
  author = "DolphinXR",
  version = "1.0",
  description = "The arena, the rooms and the characters are culled for what the headset shows, "
    .. "around where you look, instead of the game camera's view: no more missing walls and "
    .. "floor at the edges and behind you, nor black holes in frame interpolation's images while "
    .. "a battle camera swoops. For Skies of Arcadia Legends NTSC-U.",
  games = {"GEAE8P"},
  scratch = 0x480,
  settings = {
    {name = "mode", label = "Culling", type = "choice", options = {"Wide view", "No culling"},
     default = 0,
     description = "Wide view: the game culls what is outside a wide view around where you "
       .. "look. No culling: it draws every model within its draw distance (more work for the "
       .. "emulated console and the GPU: about a third more draws and twice the triangles in a "
       .. "battle)."},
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

-- The hook: the load of the centre's depth for the compares (lfs f0, 0x10(r1)).
local HOOK = {address = 0x80288C8C, original = 0xC0010010}
local SIGNATURE = {
  {0x80288C68, 0x9421FFE0}, -- stwu r1, -0x20(r1)
  {0x80288C74, 0x38A10008}, -- addi r5, r1, 8: the centre in view space goes to sp+8
  {0x80288C80, 0x389F0008}, -- addi r4, r31, 8: the model's centre
  {0x80288C84, 0x38600000}, -- li r3, 0: the current matrix
  {0x80288C88, 0x48008EFD}, -- bl 80291B84
  {0x80288C90, 0x800D9784}, -- lwz r0, -0x687C(r13)
  {0x80288C94, 0xFC000050}, -- fneg f0, f0
  {0x80288CF0, 0x38635850}, -- addi r3, r3, 0x5850: the edges
  {0x80288D48, 0xC4645878}, -- lfsu f3, 0x5878(r4): the scales
  {0x8029CED8, 0x80AD9794}, -- lwz r5, -0x686C(r13): the view built on the current matrix
}
local STACK_BASE = 0x80347EB0
local BOUNDS = 0x80345858 -- right, left, bottom, top (screen units from its centre)
local SCALES = 0x80345878 -- x, y projection scales
-- Without the headset's views (it has not reported them yet): the angle on each side.
local FALLBACK_HALF = 65
-- The widest the test opens a side (degrees); a headset that shows more is not culled.
local MAX_HALF = 85
local MAX_VIEW_HALF = 87
-- The test's apex is this far behind the eyes (meters): the game projects a sphere with its
-- centre's depth, which is too small for a near object far off the axis, and the eyes move
-- between the field this patch reads them and the frames the game culls with.
local APEX_BEHIND = 0.5
-- The previous camera is left out once the camera has not changed for this many fields: it
-- stopped (a battle camera holds still between its moves).
local STALE_FIELDS = 6

-- ---- Scratch memory (mem.scratch) ----

local S = mem.scratch
-- 0 the game's test, 1 in the view below, 2 everything passes, 3 in the view below from the
-- current or the previous camera.
local MODE = S + 0x00
local MATRIX = S + 0x04     -- 9 f32: view space to the culling view's (rows)
local EYE = S + 0x28        -- 3 f32: the test's apex in view space (game units)
local MAP = S + 0x34        -- 4 f32: x'' = cx x + dx (-z), y'' = cy y + dy (-z)
local AHEAD = S + 0x44      -- 3 f32: 0, 0, -10: a centre every test keeps
local NORM = S + 0x50       -- 2 f32: 1 / the game's half extents (x'' / -z, y'' / -z)
local FIELD = S + 0x58      -- u32: this field (written by Lua)
local CHANGED = S + 0x5C    -- u32: the field the routine last saw the camera change
local CUR_VALID = S + 0x60  -- u32: CURRENT holds a camera
local PREV_VALID = S + 0x64 -- u32: PREVIOUS holds the camera before it
local CHANGES = S + 0x68    -- u32: the camera changes the routine saw (diagnostics)
local CURRENT = S + 0x70    -- 12 f32: the camera's view (the base of the matrix stack)
local PREVIOUS = S + 0xA0   -- 12 f32: the view before it
local ROUTINE = S + 0xD0

local function load_word(register, word)
  local hi = (word >> 16) & 0xFFFF
  if hi >= 0x8000 then hi = hi - 0x10000 end
  return string.format("lis %s, %d\nori %s, %s, 0x%X\n", register, hi, register, register,
                       word & 0xFFFF)
end

-- The routine, a bl from the hook (LR is back into the test, which saved its own). The centre in
-- view space is at sp+8. Moves it into the culling view and onto the game's screen edges (or
-- straight ahead for "No culling"), then does the replaced load of its depth (f0). After the hook
-- the test reads only r0, r3, r4, r31 (the model), f0 and registers it sets first: the routine
-- uses r3-r10 and f0-f13, and reads the model's radius at r31 + 0x14.
local function routine_words()
  local o = function(address) return string.format("0x%X", address - S) end
  local t = {}
  local function add(text) t[#t + 1] = text end
  -- (x, y, z) - apex in f4-f6, then the culling view's rows into d[1..3].
  local function to_view(x, y, z, d)
    add(string.format("lfs f0, %s(r4)\nfsubs f4, %s, f0\nlfs f0, %s(r4)\nfsubs f5, %s, f0\n" ..
                      "lfs f0, %s(r4)\nfsubs f6, %s, f0\n", o(EYE), x, o(EYE + 4), y,
                      o(EYE + 8), z))
    for row = 0, 2 do
      local m = MATRIX + row * 12
      add(string.format("lfs f0, %s(r4)\nfmuls %s, f0, f4\nlfs f0, %s(r4)\n" ..
                        "fmadds %s, f0, f5, %s\nlfs f0, %s(r4)\nfmadds %s, f0, f6, %s\n",
                        o(m), d[row + 1], o(m + 4), d[row + 1], d[row + 1], o(m + 8),
                        d[row + 1], d[row + 1]))
    end
  end
  add(load_word("r4", S))
  add("lwz r3, " .. o(MODE) .. "(r4)\ncmpwi r3, 0\nbeq done\ncmpwi r3, 2\nbeq everything\n")
  add("lfs f10, 8(r1)\nlfs f11, 12(r1)\nlfs f12, 16(r1)\n")
  -- The centre from the current camera: f1-f3.
  to_view("f10", "f11", "f12", {"f1", "f2", "f3"})
  add("cmpwi r3, 3\nbne one\n")
  -- Note the camera: the base of the matrix stack against CURRENT, word by word; when it
  -- differs, CURRENT becomes PREVIOUS and the base CURRENT.
  add(load_word("r5", STACK_BASE) .. "lwz r5, 0(r5)\naddi r6, r4, " .. o(CURRENT) ..
      "\nli r7, 0\ncompare:\nlwzx r8, r5, r7\nlwzx r9, r6, r7\ncmpw r8, r9\nbne changed\n" ..
      "addi r7, r7, 4\ncmpwi r7, 48\nblt compare\nb noted\nchanged:\naddi r10, r4, " ..
      o(PREVIOUS) .. "\nli r7, 0\ncopy:\nlwzx r8, r6, r7\nstwx r8, r10, r7\nlwzx r8, r5, r7\n" ..
      "stwx r8, r6, r7\naddi r7, r7, 4\ncmpwi r7, 48\nblt copy\n" ..
      "lwz r8, " .. o(CUR_VALID) .. "(r4)\nstw r8, " .. o(PREV_VALID) .. "(r4)\nli r8, 1\n" ..
      "stw r8, " .. o(CUR_VALID) .. "(r4)\nlwz r8, " .. o(FIELD) .. "(r4)\nstw r8, " ..
      o(CHANGED) .. "(r4)\nlwz r8, " .. o(CHANGES) .. "(r4)\naddi r8, r8, 1\nstw r8, " ..
      o(CHANGES) .. "(r4)\nnoted:\nlwz r8, " .. o(PREV_VALID) .. "(r4)\ncmpwi r8, 0\n" ..
      "beq one\n")
  -- The centre in the world (the current view's rotation transposed times the centre less its
  -- translation: f7-f9), then in the previous view (f4-f6).
  add("lfs f0, 0xC(r5)\nfsubs f4, f10, f0\nlfs f0, 0x1C(r5)\nfsubs f5, f11, f0\n" ..
      "lfs f0, 0x2C(r5)\nfsubs f6, f12, f0\n")
  for column = 0, 2 do
    local d = "f" .. (7 + column)
    add(string.format("lfs f0, 0x%X(r5)\nfmuls %s, f0, f4\nlfs f0, 0x%X(r5)\n" ..
                      "fmadds %s, f0, f5, %s\nlfs f0, 0x%X(r5)\nfmadds %s, f0, f6, %s\n",
                      column * 4, d, 0x10 + column * 4, d, d, 0x20 + column * 4, d, d))
  end
  for row = 0, 2 do
    local d = "f" .. (4 + row)
    local m = PREVIOUS + row * 16
    add(string.format("lfs f0, %s(r4)\nlfs f13, %s(r4)\nfmadds %s, f13, f7, f0\n" ..
                      "lfs f13, %s(r4)\nfmadds %s, f13, f8, %s\nlfs f13, %s(r4)\n" ..
                      "fmadds %s, f13, f9, %s\n", o(m + 12), o(m), d, o(m + 4), d, d, o(m + 8),
                      d, d))
  end
  -- The centre from the previous camera: f7-f9.
  to_view("f4", "f5", "f6", {"f7", "f8", "f9"})
  -- Both onto the game's edges, then the one whose sphere is further inside them, measured as
  -- the test does (the model's radius r at r31 + 0x14): max((|x''| - r) / half x extent,
  -- (|y''| - r) / half y extent) / (depth + r), the depth being -z; one with depth + r <= 0
  -- loses.
  add("lfs f0, " .. o(MAP) .. "(r4)\nlfs f13, " .. o(MAP + 4) .. "(r4)\nlfs f11, " ..
      o(MAP + 8) .. "(r4)\nlfs f12, " .. o(MAP + 12) .. "(r4)\n" ..
      "fneg f10, f3\nfmuls f1, f1, f0\nfmadds f1, f13, f10, f1\nfmuls f2, f2, f11\n" ..
      "fmadds f2, f12, f10, f2\nfneg f4, f9\nfmuls f7, f7, f0\nfmadds f7, f13, f4, f7\n" ..
      "fmuls f8, f8, f11\nfmadds f8, f12, f4, f8\n" ..
      "lfs f13, 0x14(r31)\nfadds f10, f10, f13\nfadds f4, f4, f13\n" ..
      "lfs f0, " .. o(NORM) .. "(r4)\nlfs f11, " .. o(NORM + 4) .. "(r4)\n" ..
      "fabs f5, f1\nfsubs f5, f5, f13\nfmuls f5, f5, f0\nfabs f6, f2\nfsubs f6, f6, f13\n" ..
      "fmuls f6, f6, f11\nfsubs f12, f5, f6\nfsel f5, f12, f5, f6\n" ..
      "fabs f6, f7\nfsubs f6, f6, f13\nfmuls f6, f6, f0\nfabs f12, f8\nfsubs f12, f12, f13\n" ..
      "fmuls f12, f12, f11\nfsubs f0, f6, f12\nfsel f6, f0, f6, f12\n" ..
      "lfs f0, " .. o(AHEAD) .. "(r4)\nfcmpo cr0, f4, f0\nble store\nfcmpo cr0, f10, f0\n" ..
      "ble previous\nfmuls f11, f6, f10\nfmuls f12, f5, f4\nfcmpo cr0, f11, f12\nbge store\n" ..
      "previous:\nfmr f1, f7\nfmr f2, f8\nfmr f3, f9\nb store\n")
  -- One camera: onto the game's edges.
  add("one:\nlfs f0, " .. o(MAP) .. "(r4)\nlfs f13, " .. o(MAP + 4) .. "(r4)\nfneg f10, f3\n" ..
      "fmuls f1, f1, f0\nfmadds f1, f13, f10, f1\nlfs f0, " .. o(MAP + 8) .. "(r4)\n" ..
      "lfs f13, " .. o(MAP + 12) .. "(r4)\nfmuls f2, f2, f0\nfmadds f2, f13, f10, f2\n" ..
      "store:\nstfs f1, 8(r1)\nstfs f2, 12(r1)\nstfs f3, 16(r1)\nb done\neverything:\n")
  for i = 0, 2 do
    add(string.format("lwz r3, %s(r4)\nstw r3, %d(r1)\n", o(AHEAD + i * 4), 8 + i * 4))
  end
  add("done:\nlfs f0, 16(r1)\nblr\n")
  local words, err = asm.assemble(table.concat(t), ROUTINE)
  if not words then error("assembling the routine: " .. err) end
  assert(ROUTINE + #words * 4 <= S + mem.scratch_size, "the routine does not fit")
  return words
end

local routine = nil
local warned = false
local installed = false

-- A bl from the hook into the scratch region (this patch's routine, maybe at another address in
-- an earlier run).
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
  local word = mem.u32(HOOK.address)
  return word == HOOK.original or our_branch(word, HOOK.address)
end

-- Forgets the cameras noted (a new mode, a savestate): the first change only fills CURRENT.
local function forget_cameras()
  mem.write_u32(CUR_VALID, 0)
  mem.write_u32(PREV_VALID, 0)
  for i = 0, 11 do
    mem.write_u32(CURRENT + i * 4, 0)
  end
end

local function install()
  if not is_this_game() then
    return
  end
  if not routine then
    routine = routine_words()
  end
  if not installed then
    mem.write_u32(MODE, 0)
    forget_cameras()
  end
  mem.write_f32s(AHEAD, 0, 0, -10)
  mem.ensure_code(ROUTINE, routine)
  if mem.ensure_code(HOOK.address, asm.branch(HOOK.address, ROUTINE, true)) then
    log("hooked the culling test, routine at", mem.hex(ROUTINE))
  end
  installed = true
end

local function uninstall()
  mem.write_u32(MODE, 0)
  if our_branch(mem.u32(HOOK.address), HOOK.address) then
    mem.write_code(HOOK.address, HOOK.original)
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
  local valid, px, py, pz, qx, qy, qz, qw = vr.raw_pose("head", "view")
  if not valid then
    return nil
  end
  if not settings.follow_head then
    -- Around the game camera: the widest side on every side.
    local t = math.max(-tangents[1], tangents[2], -tangents[3], tangents[4])
    return IDENTITY, 0, 0, back, {-t, t, -t, t}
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
                    "no culling", "culling for the view from the last two cameras"}
local mode_written = nil
local mode_logged = nil

local function set_mode(mode, why)
  -- Entering the two cameras' mode: the cameras noted before are stale.
  if mode == 3 and mode_written ~= 3 then
    forget_cameras()
  end
  mem.write_u32(MODE, mode)
  mode_written = mode
  if mode ~= mode_logged then
    log(MODE_NAMES[mode] .. (why or ""))
    mode_logged = mode
  end
end

function on_frame()
  if not installed or game.field() % 60 == 0 then
    if not is_this_game() then
      if not warned then
        warn("not installed: unexpected code at " .. mem.hex(HOOK.address) ..
             " or around it: is this Skies of Arcadia Legends NTSC-U?")
        warned = true
      end
      installed = false
      mode_written = nil
      return
    end
    if not installed then
      mode_written = nil
    end
    install()
  end
  local field = game.field() & 0xFFFFFFFF
  mem.write_u32(FIELD, field)
  if settings.mode == 1 then
    set_mode(2)
    return
  end
  local interpolating = vr.frame_interpolation()
  local matrix, ex, ey, ez, tangents = headset_view()
  if matrix == false then
    set_mode(2, ": the headset shows more than " .. MAX_VIEW_HALF .. " degrees on a side")
    return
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
  if not (x_hi > 0 and x_lo < 0 and y_hi > 0 and y_lo < 0) then
    set_mode(0)
    return
  end
  if not matrix then
    -- No headset: the game's own culling, unless frame interpolation draws in-between images
    -- (on a monitor): then the game camera's view plus the extra angle, from both cameras.
    if not interpolating then
      set_mode(0)
      return
    end
    matrix, ex, ey, ez = IDENTITY, 0, 0, 0
    tangents = {widened(x_lo, -1), widened(x_hi, 1), widened(y_lo, -1), widened(y_hi, 1)}
  end
  local cx, dx = edge_map(tangents[1], tangents[2], x_lo, x_hi)
  local cy, dy = edge_map(tangents[3], tangents[4], y_lo, y_hi)
  mem.write_f32s(MATRIX, table.unpack(matrix))
  mem.write_f32s(EYE, ex, ey, ez)
  mem.write_f32s(MAP, cx, dx, cy, dy)
  mem.write_f32s(NORM, 1 / math.max(x_hi, -x_lo), 1 / math.max(y_hi, -y_lo))
  if not interpolating then
    set_mode(1)
    return
  end
  set_mode(3)
  -- A camera that has not changed for a while stopped: the camera before it is not the previous
  -- frame's.
  local changed = mem.u32(CHANGED) or field
  if (field - changed) & 0xFFFFFFFF > STALE_FIELDS then
    mem.write_u32(PREV_VALID, 0)
  end
end
