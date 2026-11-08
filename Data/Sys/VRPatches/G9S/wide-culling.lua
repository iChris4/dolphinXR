-- Sonic Heroes (NTSC-U): the game culls for the headset's view, not the game camera's.
--
-- The game draws the level and its objects through RenderWare, which culls them against its
-- camera's view frustum: six planes, eight corners and their bounding box, built from the game
-- camera. In VR the eyes see wider than the game camera and look around it: level pieces and
-- objects beside you and behind you are missing. The patch hooks the frustum's construction and
-- gives RenderWare a frustum at the headset's eyes, turned with them and opened to what both eyes
-- show (vr.eye_view) plus "Extra angle". The camera itself is unchanged (it still draws what the
-- game shows).
--
-- The game runs the same RenderWare code as Shadow the Hedgehog (GUP/wide-culling.lua). Here the
-- patch writes the frustum relative to the camera, and the routine turns it with the camera's
-- frame each time the game builds it: the frustum follows the camera exactly, however fast it
-- moves between the fields the patch reads the headset.
--
-- Memory (NTSC-U, found with the agent server):
-- - [803ECD24]: the game camera's RwCamera. + 4 its RwFrame (its world transform, the LTM, at
--   + 0x50: right, up, at, position rows of 16 bytes; the camera looks along at, and right points
--   to the screen's left), + 0x68 the view window, + 0x80 the near and + 0x84 the far plane (1 and
--   10000), + 0x94 the six frustum planes (RwFrustumPlane: an outward unit normal and a distance,
--   a sphere is out when normal . centre - distance > radius, then closestX/Y/Z: 1 when that
--   component of the normal is not negative; far, near, right, top, left, bottom), + 0x10C the
--   frustum's bounding box, + 0x124 its eight corners (near then far).
-- - 8019C9DC updates a perspective camera's frustum: its call at 8019CA04 to 8019B9FC builds the
--   planes and corners from the frame's LTM, then 80199E98 the bounding box from the corners. It
--   runs several times a field for the game camera: for the level (or a cutscene), and for the 2D
--   overlay, which the game draws with the same camera, its frame set to identity. Other cameras
--   (the shadows') have their own RwCamera.
--
-- SPDX-License-Identifier: GPL-2.0-or-later

patch = {
  title = "Wide culling",
  author = "DolphinXR",
  version = "1.0",
  description = "The level and objects are culled for what the headset shows, around where you "
    .. "look, instead of the game camera's view: no more missing scenery and objects at the "
    .. "edges and behind you. For Sonic Heroes NTSC-U.",
  games = {"G9SE8P"},
  scratch = 0x2C0,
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

local HOOK = 0x8019CA04
local HOOK_ORIGINAL = 0x4BFFEFF9  -- bl 8019B9FC
local BUILDER = 0x8019B9FC
local SIGNATURE = {{0x8019C9F4, 0x2C000001}, {0x8019C9FC, 0x4BFFF7E5}, {0x8019CA00, 0x7FE3FB78},
                   {0x8019CA08, 0x48000010}, {0x8019CA24, 0x4BFFD475},
                   {0x8019B9FC, 0x9421FF70}, {0x8019BA50, 0x80A30004}, {0x8019BCAC, 0x907E0094}}
local GAME_CAMERA = 0x803ECD24  -- the RwCamera the game draws the level with
local FAR_IN_CAMERA = 0x84
local PLANES_IN_CAMERA = 0x94
local CORNERS_IN_CAMERA = 0x124
local LTM_IN_FRAME = 0x50
-- The game's far plane when the camera cannot be read.
local FAR_DEFAULT = 10000
-- Without the headset's views (it has not reported them yet): the angle on each side.
local FALLBACK_HALF = 65
-- The widest the frustum opens a side (degrees); a headset that shows more is not culled.
local MAX_HALF = 85
local MAX_VIEW_HALF = 87
-- The frustum's apex is this far behind the eyes (meters): the eyes move between the field this
-- patch reads them and the frames the game culls with.
local APEX_BEHIND = 0.5
local HUGE = 1e30
local EVERYWHERE = 1e7

-- ---- Scratch memory (mem.scratch) ----

local S = mem.scratch
local ARMED = S + 0x00      -- 1 while the routine replaces the frustum
local RETURN = S + 0x04     -- the caller's return address
local CAMERA = S + 0x08     -- the RwCamera of the call
local PLANES = S + 0x10     -- 6 planes of 4 f32 (normal, distance) in the camera's frame
local CORNERS = S + 0x70    -- 8 corners of 3 f32 in the camera's frame
local ROUTINE = S + 0xD0

local function load_address(register, address)
  local hi = (address >> 16) & 0xFFFF
  if hi >= 0x8000 then hi = hi - 0x10000 end
  return string.format("lis %s, %d\nori %s, %s, 0x%X\n", register, hi, register, register,
                       address & 0xFFFF)
end

-- Called instead of the builder (r3 = the camera): calls it, then, while armed, for the game
-- camera (unless its frame is the 2D overlay's identity), turns this patch's planes and corners
-- by the frame's LTM into the camera's. Whatever frame the game views the level from (the level
-- camera, a cutscene's), the headset's eyes are relative to it. The caller only needs r31
-- afterwards.
local function routine_words()
  local o = function(address) return string.format("0x%X", address - S) end
  -- One component of a turned vector: f13 = start + v.x * a + v.y * b + v.z * c, v at r6.
  local function turn(start, a, b, c)
    return (start and ("fmr f13, " .. start .. "\nlfs f0, 0(r6)\nfmadds f13, f0, " .. a ..
                       ", f13\n")
                  or ("lfs f0, 0(r6)\nfmuls f13, f0, " .. a .. "\n")) ..
           "lfs f0, 4(r6)\nfmadds f13, f0, " .. b .. ", f13\n" ..
           "lfs f0, 8(r6)\nfmadds f13, f0, " .. c .. ", f13\n"
  end
  local function closest(offset)
    return string.format("lwz r0, %d(r7)\nsrawi r8, r0, 31\naddi r0, r8, 1\nstb r0, %d(r7)\n",
                         offset, 16 + offset // 4)
  end
  local text = load_address("r5", S) ..
    "mflr r0\nstw r0, " .. o(RETURN) .. "(r5)\nstw r3, " .. o(CAMERA) .. "(r5)\n" ..
    load_address("r12", BUILDER) .. "mtctr r12\nbctrl\n" ..
    load_address("r5", S) ..
    "lwz r0, " .. o(ARMED) .. "(r5)\ncmpwi r0, 0\nbeq done\n" ..
    "lwz r3, " .. o(CAMERA) .. "(r5)\n" ..
    load_address("r6", GAME_CAMERA) .. "lwz r6, 0(r6)\ncmpw r3, r6\nbne done\n" ..
    "lwz r4, 4(r3)\ncmpwi r4, 0\nbeq done\n" ..
    -- The 2D overlay's identity frame: the position is exactly 0.
    string.format("lwz r0, 0x%X(r4)\nlwz r6, 0x%X(r4)\nor r0, r0, r6\nlwz r6, 0x%X(r4)\n" ..
                  "or r0, r0, r6\nrlwinm. r0, r0, 0, 1, 31\nbeq done\n",
                  LTM_IN_FRAME + 0x30, LTM_IN_FRAME + 0x34, LTM_IN_FRAME + 0x38) ..
    string.format("lfs f10, 0x%X(r4)\nlfs f11, 0x%X(r4)\nlfs f12, 0x%X(r4)\n",
                  LTM_IN_FRAME + 0x30, LTM_IN_FRAME + 0x34, LTM_IN_FRAME + 0x38)
  -- The frame's right, up and at axes.
  for row = 0, 2 do
    for c = 0, 2 do
      text = text .. string.format("lfs f%d, 0x%X(r4)\n", 1 + row * 3 + c,
                                   LTM_IN_FRAME + row * 0x10 + c * 4)
    end
  end
  text = text ..
    string.format("addi r6, r5, %s\naddi r7, r3, 0x%X\nli r0, 6\nmtctr r0\nplanes:\n",
                  o(PLANES), PLANES_IN_CAMERA) ..
    turn(nil, "f1", "f4", "f7") .. "stfs f13, 0(r7)\n" ..
    turn(nil, "f2", "f5", "f8") .. "stfs f13, 4(r7)\n" ..
    turn(nil, "f3", "f6", "f9") .. "stfs f13, 8(r7)\n" ..
    -- distance = local distance + normal . position
    "lfs f13, 12(r6)\nlfs f0, 0(r7)\nfmadds f13, f0, f10, f13\nlfs f0, 4(r7)\n" ..
    "fmadds f13, f0, f11, f13\nlfs f0, 8(r7)\nfmadds f13, f0, f12, f13\nstfs f13, 12(r7)\n" ..
    closest(0) .. closest(4) .. closest(8) ..
    "addi r6, r6, 16\naddi r7, r7, 20\nbdnz planes\n" ..
    string.format("addi r6, r5, %s\naddi r7, r3, 0x%X\nli r0, 8\nmtctr r0\ncorners:\n",
                  o(CORNERS), CORNERS_IN_CAMERA) ..
    turn("f10", "f1", "f4", "f7") .. "stfs f13, 0(r7)\n" ..
    turn("f11", "f2", "f5", "f8") .. "stfs f13, 4(r7)\n" ..
    turn("f12", "f3", "f6", "f9") .. "stfs f13, 8(r7)\n" ..
    "addi r6, r6, 12\naddi r7, r7, 12\nbdnz corners\n" ..
    "done:\nlwz r0, " .. o(RETURN) .. "(r5)\nmtlr r0\nblr\n"
  local words, err = asm.assemble(text, ROUTINE)
  if not words then error("assembling the routine: " .. err) end
  assert(ROUTINE + #words * 4 <= S + mem.scratch_size, "the routine does not fit")
  return words
end

local routine = nil
local warned = false

local function is_this_game()
  for _, word in ipairs(SIGNATURE) do
    if mem.u32(word[1]) ~= word[2] then
      return false
    end
  end
  return true
end

-- A bl from the hook into the scratch region (this patch's routine, maybe at another address in
-- an earlier run).
local function our_branch(word)
  if not word or word & 0xFC000003 ~= 0x48000001 then return false end
  local offset = word & 0x03FFFFFC
  if offset >= 0x02000000 then offset = offset - 0x04000000 end
  local target = (HOOK + offset) & 0xFFFFFFFF
  return target >= 0x80001800 and target < 0x80003000
end

local function install()
  local word = mem.u32(HOOK)
  if word ~= HOOK_ORIGINAL and not our_branch(word) then
    return
  end
  routine = routine or routine_words()
  mem.write_u32(ARMED, 0)
  mem.ensure_code(ROUTINE, routine)
  if mem.ensure_code(HOOK, asm.branch(HOOK, ROUTINE, true)) then
    log("hooked the camera's frustum, routine at", mem.hex(ROUTINE))
  end
end

local function uninstall()
  mem.write_u32(ARMED, 0)
  if our_branch(mem.u32(HOOK)) then
    mem.write_code(HOOK, HOOK_ORIGINAL)
  end
end

function on_load()
  if is_this_game() then
    install()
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
-- frustum can keep on a side.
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

-- The frustum's frame in the game camera's view space (rows: its right, up and back axes), its
-- apex (game units) and the tangents it keeps (left, right, down, up). nil without a pose;
-- false: no culling.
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

-- ---- The frustum, in the camera's frame ----

-- The camera's frame (RenderWare's LTM axes) is the view space with x and z turned around: its
-- right points to the screen's left and the camera looks along its at.
local planes = {}
local corners = {}

local function set_plane(index, nx, ny, nz, distance)
  local at = index * 4
  planes[at + 1], planes[at + 2], planes[at + 3], planes[at + 4] = -nx, ny, -nz, distance
end

local function set_corner(index, x, y, z)
  local at = index * 3
  corners[at + 1], corners[at + 2], corners[at + 3] = -x, y, -z
end

-- The planes and corners of the frustum with the frame m (rows right, up, back in view space),
-- apex e and tangents {left, right, down, up}, `far` ahead of the apex.
local function frustum(m, ex, ey, ez, tangents, far)
  local rx, ry, rz, ux, uy, uz, bx, by, bz = table.unpack(m)
  local function plane(index, x, y, z, ahead)
    local length = math.sqrt(x * x + y * y + z * z)
    x, y, z = x / length, y / length, z / length
    local nx, ny, nz = x * rx + y * ux + z * bx, x * ry + y * uy + z * by, x * rz + y * uz + z * bz
    set_plane(index, nx, ny, nz, nx * ex + ny * ey + nz * ez + (ahead or 0))
  end
  local l, r, d, u = tangents[1], tangents[2], tangents[3], tangents[4]
  plane(0, 0, 0, -1, far)  -- far
  plane(1, 0, 0, 1)        -- near, at the apex
  plane(2, 1, 0, r)        -- right
  plane(3, 0, 1, u)        -- top
  plane(4, -1, 0, -l)      -- left
  plane(5, 0, -1, -d)      -- bottom
  for i = 0, 3 do
    set_corner(i, ex, ey, ez)
  end
  for i, side in ipairs({{l, u}, {r, u}, {r, d}, {l, d}}) do
    local x, y = side[1] * far, side[2] * far
    set_corner(3 + i, ex - bx * far + rx * x + ux * y, ey - by * far + ry * x + uy * y,
               ez - bz * far + rz * x + uz * y)
  end
end

-- Planes that keep everything, and the corners of a cube around the whole level.
local AXES = {{0, 0, -1}, {0, 0, 1}, {1, 0, 0}, {0, 1, 0}, {-1, 0, 0}, {0, -1, 0}}

local function everything()
  for i, n in ipairs(AXES) do
    set_plane(i - 1, n[1], n[2], n[3], HUGE)
  end
  for i = 0, 7 do
    set_corner(i, (i & 1 == 0) and -EVERYWHERE or EVERYWHERE,
               (i & 2 == 0) and -EVERYWHERE or EVERYWHERE,
               (i & 4 == 0) and -EVERYWHERE or EVERYWHERE)
  end
end

local function finite(v)
  return v == v and math.abs(v) < 1e20
end

local MODE_NAMES = {[0] = "the game's own culling", "culling for the headset's view",
                    "no culling"}
local mode_logged = nil

local function set_mode(mode, why)
  if mode ~= 0 then
    mem.write_f32s(PLANES, table.unpack(planes))
    mem.write_f32s(CORNERS, table.unpack(corners))
  end
  mem.write_u32(ARMED, mode ~= 0 and 1 or 0)
  if mode ~= mode_logged then
    log(MODE_NAMES[mode] .. (why or ""))
    mode_logged = mode
  end
end

-- The game's far plane.
local function game_far()
  local camera = mem.u32(GAME_CAMERA)
  if camera and mem.valid(camera, CORNERS_IN_CAMERA) then
    local far = mem.f32(camera + FAR_IN_CAMERA)
    if finite(far) and far > 1 then
      return far
    end
  end
  return FAR_DEFAULT
end

function on_frame()
  if not routine or game.field() % 60 == 0 then
    if not is_this_game() then
      if not warned then
        warn("not installed: unexpected code at " .. mem.hex(HOOK) ..
             ": is this Sonic Heroes NTSC-U?")
        warned = true
      end
      return
    end
    install()
  end
  if settings.mode == 1 then
    everything()
    set_mode(2)
    return
  end
  local m, ex, ey, ez, tangents = headset_view()
  if m == false then
    everything()
    set_mode(2, ": the headset shows more than " .. MAX_VIEW_HALF .. " degrees on a side")
    return
  end
  if not m then
    set_mode(0)
    return
  end
  frustum(m, ex, ey, ez, tangents, game_far())
  set_mode(1)
end
