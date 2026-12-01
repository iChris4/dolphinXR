-- SpongeBob's Boating Bash (NTSC-U): the game culls for the headset's view, not the game camera's.
--
-- The game tests each object's bounding box or sphere against the six planes of its camera's view,
-- in world space: outside one plane, the object is not drawn. In VR the eyes see wider than the
-- game camera and look around it: boats, buildings and the track beside you and behind you were
-- missing. The patch hooks the tests: when they are given the camera's planes, they get this
-- patch's planes instead, built at each field from the game's own: a view around where the
-- headset looks, as wide as both eyes show (vr.eye_view: canted displays like the PSVR2's turn each
-- eye outward) plus "Extra angle", from a little behind the eyes, out to the game's far plane.
--
-- A model's parts (a boat's hull, its wheels) are tested in the model's own space: the game copies
-- the camera's planes and moves them into the model's space, then tests the parts against that
-- copy. The patch hooks the copy, so that it copies this patch's planes: testing the parts against
-- world-space planes would cull the boats.
--
-- The planes are read and written at each field, while the game culls once a frame (30 frames a
-- second): the view this patch builds is from the camera of the game's last frame. The view's apex
-- is moved back by the camera's last step as well as by half a meter, so that whatever the camera
-- sees from where it moved to is still inside, in any direction the head looks.
--
-- Memory (NTSC-U, found with the agent server):
-- - The planes: 6 x (nx, ny, nz, w), outside when n . c - w > the box's extent: near, far, right,
--   left, top, bottom. Then two points: the eye at +0x60 (on the near, right and top planes) and
--   the far plane's bottom-left corner at +0x70 (on the far, left and bottom planes). The main
--   camera's are at [80563804] + 0x8E0.
-- - 801F4EE0: box test (r3 planes, r4 centre, f1-f3 half extents) -> 0 outside. Called by 801BA700
--   (objects' bounding volumes), 802347E0 (per camera) and 8022AE30 (a model's parts).
-- - 801F4CA0: sphere test (r3 planes, r4 centre and radius).
-- - 801F5020 and 801F4DF0: the box and sphere tests with a mask of the planes left to test (r5
--   in, r6 out): the level's geometry, tested down a tree.
-- - 801F45D0: copies planes (r3 to, r4 from) with their two points; 801F4A20 then moves the copy
--   into a model's space ([80563768] points to it, the parts' tests read it).
--
-- SPDX-License-Identifier: GPL-2.0-or-later

patch = {
  title = "Wide culling",
  author = "DolphinXR",
  version = "1.1",
  description = "The track, the boats and the buildings are culled for what the headset shows, "
    .. "around where you look, instead of the game camera's view: no more objects missing at "
    .. "the edges and behind you. For SpongeBob's Boating Bash NTSC-U.",
  games = {"SBVE78"},
  scratch = 0x200,
  settings = {
    {name = "mode", label = "Culling", type = "choice", options = {"Wide view", "No culling"},
     default = 0,
     description = "Wide view: the game culls what is outside a wide view around where you "
       .. "look. No culling: it draws every object within its draw distance (more work for the "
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

-- The hooks: the instruction each replaces, and the register a cave turns from the camera's planes
-- to this patch's (the tests' planes, the copy's source).
local BOX = {address = 0x801F4EE0, original = 0x38000003, replaced = "li r0, 3", reg = "r3"}
local SPHERE = {address = 0x801F4CA0, original = 0xC0640000, replaced = "lfs f3, 0(r4)",
                reg = "r3"}
local MASKED_BOX = {address = 0x801F5020, original = 0x2C050000, replaced = "cmpwi r5, 0",
                    reg = "r3"}
local MASKED_SPHERE = {address = 0x801F4DF0, original = 0x2C050000, replaced = "cmpwi r5, 0",
                       reg = "r3"}
local COPY = {address = 0x801F45D0, original = 0x38000002, replaced = "li r0, 2", reg = "r4"}
local HOOKS = {BOX, SPHERE, MASKED_BOX, MASKED_SPHERE, COPY}
local SIGNATURE = {
  {0x801F4EE4, 0x38C00001}, -- li r6, 1
  {0x801F4EF4, 0xC0830000}, -- lfs f4, 0(r3): a plane's normal
  {0x801F4F54, 0xFC040040}, -- fcmpo cr0, f4, f0
  {0x801F5008, 0x4200FEEC}, -- bdnz: three pairs of planes
  {0x801F4CA4, 0x38000002}, -- li r0, 2
  {0x801F4CC4, 0x7C641B78}, -- mr r4, r3
  {0x801F5024, 0x38E00001}, -- li r7, 1: the first plane's bit
  {0x801F5050, 0xC0830000}, -- lfs f4, 0(r3)
  {0x801F4DF4, 0x9421FFE0}, -- stwu sp, -0x20(sp)
  {0x801F4E44, 0xC0230000}, -- lfs f1, 0(r3)
  {0x801F45D4, 0x7C852378}, -- mr r5, r4: the copy's source
  {0x801F4654, 0xC0440060}, -- lfs f2, 0x60(r4): the eye
  {0x801F4660, 0xC0A40070}, -- lfs f5, 0x70(r4): the far corner
  {0x801F4BEC, 0x38A30070}, -- addi r5, r3, 0x70: odd planes go through the far corner
  {0x801F4BF4, 0x38A30060}, -- addi r5, r3, 0x60: even planes through the eye
  {0x801BA7C0, 0x4803A721}, -- bl 801F4EE0 (the objects' bounding volumes)
  {0x80234AA4, 0x4BFC043D}, -- bl 801F4EE0 (per camera)
  {0x8022AE38, 0x4BFCA0A8}, -- b 801F4EE0 (a model's parts)
}
-- [MAIN_BASE] + MAIN_OFFSET: the main camera's planes.
local MAIN_BASE, MAIN_OFFSET = 0x80563804, 0x8E0
-- Without the headset's views (it has not reported them yet): the angle on each side.
local FALLBACK_HALF = 65
-- The widest the view opens a side (degrees); a headset that shows more is not culled.
local MAX_HALF = 85
local MAX_VIEW_HALF = 87
-- The view's apex is this far behind the eyes (meters), plus the camera's last step.
local APEX_BEHIND = 0.5
-- A step longer than this (game units) is a cut, not a motion.
local MAX_STEP = 2000

-- ---- Scratch memory (mem.scratch) ----

local S = mem.scratch
local MODE = S + 0x00   -- u32: 0 the game's planes, 1 this patch's
local MAIN = S + 0x04   -- u32: the main camera's planes
local PLANES = S + 0x10 -- 6 x 4 f32, the apex (+0x60) and the far bottom-left corner (+0x70)
local CAVES = S + 0x90

-- A hook's cave: when its register holds the camera's planes, this patch's; then the replaced
-- instruction and back. At the hooks r11 and r12 are free (none reads them before writing them).
local function cave_text(hook)
  local hi = (S >> 16) & 0xFFFF
  if hi >= 0x8000 then hi = hi - 0x10000 end
  return string.format(
    "lis r12, %d\nori r12, r12, 0x%X\nlwz r11, 0x%X(r12)\ncmpwi r11, 0\nbeq keep\n" ..
    "lwz r11, 0x%X(r12)\ncmpw %s, r11\nbne keep\naddi %s, r12, 0x%X\nkeep:\n%s\nb `0x%X`\n",
    hi, S & 0xFFFF, MODE - S, MAIN - S, hook.reg, hook.reg, PLANES - S, hook.replaced,
    hook.address + 4)
end

local caves = nil
local warned = false
local installed = false

local function our_branch(word, from)
  if not word or word & 0xFC000003 ~= 0x48000000 then return false end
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
  if not caves then
    caves = {}
    local at = CAVES
    for _, hook in ipairs(HOOKS) do
      local words, err = asm.assemble(cave_text(hook), at)
      if not words then error("assembling a cave: " .. err) end
      caves[#caves + 1] = {address = at, words = words, hook = hook}
      at = at + #words * 4
    end
    assert(at <= S + mem.scratch_size, "the caves do not fit")
  end
  if not installed then
    mem.write_u32(MODE, 0)
  end
  for _, cave in ipairs(caves) do
    mem.ensure_code(cave.address, cave.words)
    if mem.ensure_code(cave.hook.address, asm.branch(cave.hook.address, cave.address)) then
      log("hooked the test at", mem.hex(cave.hook.address), "cave at", mem.hex(cave.address))
    end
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

-- ---- Vectors ----

local function dot(a, b)
  return a[1] * b[1] + a[2] * b[2] + a[3] * b[3]
end

local function cross(a, b)
  return {a[2] * b[3] - a[3] * b[2], a[3] * b[1] - a[1] * b[3], a[1] * b[2] - a[2] * b[1]}
end

local function normalized(a)
  local n = math.sqrt(dot(a, a))
  if not (n > 1e-6) then return nil end
  return {a[1] / n, a[2] / n, a[3] / n}
end

local function finite(v)
  return v == v and math.abs(v) < 1e20
end

-- ---- The game camera, from its planes ----

-- The camera's axes (right, up, back), position, far distance and the tangents of its view
-- (left, right, down, up), or nil when the address does not hold a camera's planes.
local function game_camera(planes)
  if not planes or not mem.valid(planes, 0x6C) then
    return nil
  end
  local p = {mem.f32s(planes, 27)}
  for i = 1, 27 do
    if not finite(p[i]) then return nil end
  end
  local function plane(k) return {p[k * 4 + 1], p[k * 4 + 2], p[k * 4 + 3]}, p[k * 4 + 4] end
  local near, w_near = plane(0)
  local far, w_far = plane(1)
  local right_n = plane(2)
  local left_n = plane(3)
  local top_n = plane(4)
  local bottom_n = plane(5)
  -- Unit normals, the far plane facing the near one.
  if math.abs(dot(near, near) - 1) > 0.01 or dot(near, far) > -0.99 then
    return nil
  end
  local back = near
  local right = normalized({right_n[1] - left_n[1], right_n[2] - left_n[2],
                            right_n[3] - left_n[3]})
  if not right then return nil end
  right = normalized(cross(cross(back, right), back))
  if not right then return nil end
  local up = cross(back, right)
  local eye = {p[25], p[26], p[27]}
  -- The near plane goes through the eye.
  if math.abs(dot(near, eye) - w_near) > 1 then
    return nil
  end
  local function tangent(n, axis)
    local a = dot(n, axis)
    if not (math.abs(a) > 1e-6) then return nil end
    return dot(n, back) / a
  end
  local tr, tl = tangent(right_n, right), tangent(left_n, right)
  local tu, td = tangent(top_n, up), tangent(bottom_n, up)
  if not (tr and tl and tu and td) or not (tr > 0 and tl < 0 and tu > 0 and td < 0) then
    return nil
  end
  return {right = right, up = up, back = back, eye = eye, far = w_near + w_far,
          tangents = {tl, tr, td, tu}}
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
-- view can keep on a side.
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

-- The view's frame in the game camera's view space (rows: right, up, back), the eyes' position
-- there (game units) and the tangents it keeps (left, right, down, up). nil without a pose;
-- false: no culling.
local function headset_view()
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
  local upm = vr.view_units_per_meter()
  if not upm or not (upm > 0) then
    upm = vr.units_per_meter()
  end
  if not settings.follow_head then
    -- Around the game camera: the widest side on every side.
    local t = math.max(-tangents[1], tangents[2], -tangents[3], tangents[4])
    return IDENTITY, {0, 0, 0}, {-t, t, -t, t}
  end
  if extent then
    qx, qy, qz, qw = qmul(qx, qy, qz, qw, cx, cy, cz, cw)
  end
  return transposed(qx, qy, qz, qw), {px * upm, py * upm, pz * upm}, tangents
end

-- ---- The planes ----

local MODE_NAMES = {[0] = "the game's own culling", "culling for the headset's view",
                    "no culling"}
local mode_logged = nil
local last_eye = nil
local last_step = 0

local function set_mode(mode, why)
  mem.write_u32(MODE, mode == 0 and 0 or 1)
  if mode ~= mode_logged then
    log(MODE_NAMES[mode] .. (why or ""))
    mode_logged = mode
  end
end

-- Planes every object is inside (moved into a model's space, they are still: their normals are
-- zero), and the camera's eye as their two points.
local function write_everything(camera)
  for k = 0, 5 do
    mem.write_f32s(PLANES + k * 16, 0, 0, 0, 1e30)
  end
  mem.write_f32s(PLANES + 0x60, camera.eye[1], camera.eye[2], camera.eye[3], 0)
  mem.write_f32s(PLANES + 0x70, camera.eye[1], camera.eye[2], camera.eye[3], 0)
end

-- The planes of a view (frame rows in the camera's view space, its eyes there, tangents), from
-- the camera.
local function write_view(camera, frame, eyes, tangents)
  local upm = vr.units_per_meter()
  if not upm or not (upm > 0) then upm = 1 end
  -- A view-space vector in the world.
  local function world(v)
    return {v[1] * camera.right[1] + v[2] * camera.up[1] + v[3] * camera.back[1],
            v[1] * camera.right[2] + v[2] * camera.up[2] + v[3] * camera.back[2],
            v[1] * camera.right[3] + v[2] * camera.up[3] + v[3] * camera.back[3]}
  end
  local right = world({frame[1], frame[2], frame[3]})
  local up = world({frame[4], frame[5], frame[6]})
  local back = world({frame[7], frame[8], frame[9]})
  local offset = world(eyes)
  local behind = APEX_BEHIND * upm + last_step
  local apex = {camera.eye[1] + offset[1] + back[1] * behind,
                camera.eye[2] + offset[2] + back[2] * behind,
                camera.eye[3] + offset[3] + back[3] * behind}
  -- A normal in the view's frame (x right, y up, z back) into the world, unit length.
  local function normal(x, y, z)
    return normalized({x * right[1] + y * up[1] + z * back[1],
                       x * right[2] + y * up[2] + z * back[2],
                       x * right[3] + y * up[3] + z * back[3]})
  end
  local planes = {
    normal(0, 0, 1),                  -- behind the apex
    normal(0, 0, -1),                 -- beyond the far distance
    normal(1, 0, tangents[2]),        -- right: x + t z > 0
    normal(-1, 0, -tangents[1]),      -- left
    normal(0, 1, tangents[4]),        -- top
    normal(0, -1, -tangents[3]),      -- bottom
  }
  for k = 1, 6 do
    local n = planes[k]
    if not n then return false end
    local w
    if k == 2 then
      w = dot(n, camera.eye) + camera.far
    else
      w = dot(n, apex)
    end
    mem.write_f32s(PLANES + (k - 1) * 16, n[1], n[2], n[3], w)
  end
  -- The two points the game moves with the planes into a model's space: the apex, and the far
  -- plane's bottom-left corner (on the far, left and bottom planes).
  local far_n = planes[2]
  local dir = {tangents[1] * right[1] + tangents[3] * up[1] - back[1],
               tangents[1] * right[2] + tangents[3] * up[2] - back[2],
               tangents[1] * right[3] + tangents[3] * up[3] - back[3]}
  local s = (dot(far_n, camera.eye) + camera.far - dot(far_n, apex)) / dot(far_n, dir)
  if not (s > 0) or not finite(s) then return false end
  mem.write_f32s(PLANES + 0x60, apex[1], apex[2], apex[3], 0)
  mem.write_f32s(PLANES + 0x70, apex[1] + s * dir[1], apex[2] + s * dir[2], apex[3] + s * dir[3],
                 0)
  return true
end

function on_frame()
  if not installed or game.field() % 60 == 0 then
    if not is_this_game() then
      if not warned then
        warn("not installed: unexpected code at " .. mem.hex(BOX.address) ..
             " or around it: is this SpongeBob's Boating Bash NTSC-U?")
        warned = true
      end
      installed = false
      mode_logged = nil
      return
    end
    install()
  end
  local main = mem.chain(MAIN_BASE, MAIN_OFFSET)
  local camera = game_camera(main)
  if not camera then
    set_mode(0, ": no camera")
    return
  end
  mem.write_u32(MAIN, main)
  -- The camera's last step, for the apex.
  if last_eye then
    local step = math.sqrt((camera.eye[1] - last_eye[1]) ^ 2 + (camera.eye[2] - last_eye[2]) ^ 2 +
                           (camera.eye[3] - last_eye[3]) ^ 2)
    if step > 0 then
      last_step = step < MAX_STEP and step or 0
    end
  end
  last_eye = camera.eye
  if settings.mode == 1 then
    write_everything(camera)
    set_mode(2)
    return
  end
  local frame, eyes, tangents = headset_view()
  if frame == false then
    write_everything(camera)
    set_mode(2, ": the headset shows more than " .. MAX_VIEW_HALF .. " degrees on a side")
    return
  end
  if not frame then
    -- No headset: the game's own culling, unless frame interpolation draws in-between images (on
    -- a monitor): then the game camera's view plus the extra angle.
    if not vr.frame_interpolation() then
      set_mode(0)
      return
    end
    local t = camera.tangents
    frame, eyes = IDENTITY, {0, 0, 0}
    tangents = {widened(t[1], -1), widened(t[2], 1), widened(t[3], -1), widened(t[4], 1)}
  end
  if not write_view(camera, frame, eyes, tangents) then
    set_mode(0, ": no view")
    return
  end
  set_mode(1)
end
