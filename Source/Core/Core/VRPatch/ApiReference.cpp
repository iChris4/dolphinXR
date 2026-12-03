// Copyright 2026 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include <string>
#include <string_view>

#include "Core/VRPatch/PatchScript.h"

namespace VRPatch
{
namespace
{
constexpr std::string_view FORMAT = R"(DolphinXR VR game patches (Lua 5.4)

A patch is one .lua file: a `patch` table (the manifest) and functions the engine calls on the CPU
thread. Files: Sys/VRPatches/<GameID or prefix>/<id>.lua (shipped) and
User/VRPatches/<GameID or prefix>/<id>.lua (the user's; same id wins over Sys). The folder is the
game ID, its first 3 letters (all regions) or GameIDr<revision>. The id is the file name.
Enabled per game in GameSettingsVR/<GameID>.ini, section [VRPatch]: `<id> = True`, settings as
`<id>/<name> = <value>`. Patches never run with netplay, a movie (TAS) or RetroAchievements
hardcore mode.

patch = {
  title = "Arm cannon follows the right hand",     -- required
  author = "...", description = "...", version = "1.0",
  games = {"GM8E01"},          -- game ID prefixes it is for (optional)
  revision = 0,                -- only this disc revision (optional)
  settings = {                 -- shown in the UIs, read as settings.<name>
    {name = "hand", type = "choice", options = {"Left", "Right"}, default = 1},
    {name = "pitch", label = "Pitch offset", unit = "deg", default = 0, min = -90, max = 90, step = 1},
    {name = "beams", type = "bool", default = true, description = "..."},
  },
  scratch = 0x100,             -- bytes of free memory for the patch: mem.scratch (16-aligned)
  scratch_low = true,          -- take it from the bottom of the area, not the top: for a patch
                               -- added to a game whose patches already have scratch. Patches
                               -- start in id order and take blocks from the top, so a new one
                               -- moves the others down, and a savestate made before (its stack
                               -- in their former caves) jumps into the new patch's data.
  reserve = {{0x80002300, 0x80002400}},  -- fixed addresses it writes (caves): conflict checks, and
                                          -- the low memory it may write besides its scratch
  gecko = {"C2xxxxxx 00000002", "..."},  -- Gecko lines installed while the patch runs
  conflicts = {texture = {"Cannon"}},     -- VR overrides (shader/elements/texture names) turned
                                          -- off while it runs (a visual anchor it replaces)
  hide = {texture = {"d7f168afaf5c673a"}},  -- texture hashes of the draws hidden while the patch's
                                          -- Camera Anchor holds the VR camera (the head the view
                                          -- is in); they reappear when it lets go
  read_only = true,            -- it only reads the game: mem writes fail, its controller holds,
                               -- vr.set_setting, pointer and Camera Anchor are ignored, and it
                               -- keeps running during a movie (TAS); no scratch, reserve or gecko
}

function on_load() end          -- first field with memory after the patch starts (and after a
                                -- live reload): install code caves here
function on_frame() end         -- every VI field (60 or 50 per second), before the Gecko codes
function on_state_loaded() end  -- after any savestate load (RAM was replaced: reinstall caves)
function on_setting_changed(name, value) end
function on_unload() end        -- disabled or game stopped: restore the game's code; mem.* reads
                                -- return nil when the emulated memory is already gone

The top level runs once when the patch loads: define tables and functions there, do not touch
memory. Limits per call: 40 ms, 50 million instructions, 32 MiB. An error is logged; three in a
row stop the patch (its log keeps the message). No io, os, require, load or dofile.
)";

constexpr std::string_view MEMORY = R"(
mem (emulated memory, big-endian, RAM only; reads return nil when the address is not RAM)
  mem.u8/u16/u32/s8/s16/s32/f32/f64(address)        -> number or nil
  mem.write_u8/u16/u32/f32/f64(address, value)       -> true/false (floats must be finite)
  mem.f32s(address, n) -> n numbers; mem.write_f32s(address, ...)
  mem.vec3(address) / mem.write_vec3(address, v)     -- 3 floats
  mem.mat33(address) / mem.write_mat33(address, m)   -- 9 floats, row-major
  mem.mat34(address) / mem.write_mat34(address, m)   -- 12 floats, row-major (GameCube Mtx)
  mem.valid(address [, size])
  mem.ptr(address, o1, ..., on)    -> the pointer at address, then the pointer at p + o1, ...;
                                      nil when one read fails or is not a RAM address
  mem.chain(address, o1, ..., on)  -> [[address] + o1] + ... + on (an address, Cheat Engine style)
  mem.read_words(address, n)       -> {words}
  mem.write_code(address, word | {words})   -- writes code and drops the JIT blocks over it
  mem.ensure_code(address, word | {words})  -> changed: rewrites only differing words (use it every
                                               few fields to keep caves installed); nil on failure
  mem.ensure_patches({{address, word}, ...}) -> changed
  mem.scratch, mem.scratch_size   -- the patch's scratch block (0 when the manifest asks none)
  mem.hex(value) -> "8045A1A8"
  A write below 0x80003100 (the OS globals, exception vectors and Gecko code handler; also through
  0xC0000000) is an error unless it is inside mem.scratch .. mem.scratch + mem.scratch_size or a
  reserve range: check that an assembled cave fits its scratch before writing it.

asm
  asm.assemble(text, base) -> {words} or nil, error   -- Gekko assembly, extended mnemonics,
                              labels. A bare number after b/bl/bc is a displacement; write an
                              absolute target in backquotes: "b `0x80040FF0`"
  asm.branch(from, to [, link]) -> the b / bl word
  asm.disassemble(word [, address]) -> text
)";

constexpr std::string_view VR = R"(
vr (OpenXR reference space: meters, right-handed, +Y up, -Z forward; hand = "left"/"right"/0/1)
  vr.head([kind]) -> pose or nil   -- kind "view": the center of the eyes relative to the game
                                      camera as DolphinXR renders them (the axes of a hand's
                                      "view"), e.g. to cast a ray from the eyes through a point
                                      of the virtual screen or to cull for where they look (with
                                      the tracking mode none, the eyes keep the home
                                      orientation); nil in flat-screen mode
  vr.hand(hand [, kind]) -> pose or nil   -- kind: "aim" (default, predicted to the display time),
                                             "grip", "pointer" (aim sampled now), or "view": the
                                             aim relative to the game camera as DolphinXR renders
                                             it (recenter, camera height, Camera Anchor), meters,
                                             +X right +Y up -Z forward of the camera; nil in
                                             flat-screen mode. Use "view" to place an object in
                                             the hand. "level_view": the same relative to the
                                             camera's level frame, without the pitch the VR view
                                             removes (vr.set_camera_pitch_source).
  vr.hand_in_head_space(hand [, kind]) -> pose relative to the head
  vr.raw_pose(hand | "head" [, kind]) -> valid, px, py, pz, qx, qy, qz, qw   -- the same as plain
                                             numbers (valid false when there is none): no tables.
                                             Also kind "rig" (hands and head): the pose relative
                                             to the camera rig before the Camera Anchor (meters,
                                             rig axes, from the eyes' home position), for
                                             vr.camera_anchor()
  vr.button(hand, name) -> bool   -- primary (A/X), secondary (B/Y), button_3, button_4, menu,
                                     shoulder, trigger, squeeze (grip), thumbstick (click)
  vr.axis(hand, name) -> number   -- trigger, squeeze, squeeze_force, thumbstick_x, thumbstick_y
  vr.connected(hand), vr.active(), vr.focused()
  vr.menu_open()  -- DolphinXR's VR menu is open: buttons read released and poses frozen
  vr.velocity(hand) -> linear, angular (vec3 or nil; m/s and rad/s)
  vr.screen_hit(hand) -> u, v, distance or nil (aim ray on the virtual screen, -1..1)
  vr.units_per_meter()   -- the profile's world scale (game units per meter)
  vr.view_units_per_meter()   -- the scale of the "view" poses: the Camera Anchor's own while it
      holds the camera (a first-person patch's upm), else the profile's. Multiply a view pose's
      meters by it to get game units.
  vr.eye_view(eye) -> valid, left, right, up, down, qx, qy, qz, qw   -- eye 0 / "left" or 1 /
      "right": its field of view as half-angles in degrees from its axis (left and down
      negative) and its orientation relative to the "view" poses' (they use the left eye's):
      canted displays (PSVR2) turn each eye outward, so the eyes together see more than one
      eye's angles around the view pose. For culling what the headset shows.
  vr.refresh_rate()      -- the headset's refresh rate in Hz as the session reported it when it
                            started (e.g. 72, 90, 120), or nil without a VR session or before the
                            runtime reports it (the first frames). To run a game at the headset's
                            rate: patch its frame rate and set ForcedVBIFrequency to the same rate
  vr.frame_interpolation()   -- frame interpolation replays the game's frames (on the headset or
      on a monitor): the in-between images are drawn from cameras between the game's last two,
      so a culling patch keeps what the previous frame's camera saw too
  vr.haptic(hand, amplitude 0-1 [, seconds])
  vr.setting(key) -> string; vr.set_setting(key, value)   -- the [Graphics.VR] keys and
      EFBToTextureEnable, this session (on_unload can put them back)
  vr.set_flag(name [, active]); vr.clear_flags()   -- override flags (condition=<name> in the
      game's Shader, Elements and Texture overrides): raised until lowered with false or the
      patch stops; the overrides see a change from the next video frame. Names: 1 to 64 letters,
      digits, '_', '.', '-'. For the game's state read from memory (a visor, a menu).
  vr.flag(name) -> bool   -- whether a running patch raised the flag, as of the end of the last
      field's hooks (a patch's own change shows from the next field). For patches that share a
      control: e.g. a gesture raises a flag while it uses a thumbstick, and a movement patch
      leaves that thumbstick alone meanwhile.
  vr.set_camera_pitch_source(address | nil)   -- the f32 at address is the sine of the game
      camera's pitch (+ up), e.g. the up component of its forward axis in its matrix. The VR view
      removes that pitch from each frame (read when the frame starts drawing, so it matches the
      frame), while the virtual screen and the Wii pointer turn with the game camera: a patch can
      let the game tilt its camera (as the Wii pointer does at the screen's edges) without the
      world moving. Until nil or the patch stops. vr.camera_pitch_source() -> the address the
      running patches named, or nil. raw_pose(hand, "level_view") is the hand relative to the
      game camera's level frame (its pitch removed): for an object placed from the camera at the
      time the game draws, rebuild the level frame from the camera's right axis.
  vr.keep_pointer_on_screen(keep)   -- true: an aim past the virtual screen's edge holds the Wii
      pointer at that edge, and an aim that misses the screen keeps the last position, instead of
      losing the sensor bar; the remote's tilt in its accelerometer stays within +-40 degrees, as
      when aiming at a TV. For games that turn the camera on their own while the pointer is lost,
      or stop reading it from a remote held far up (Metroid Prime 3: past 45 degrees). Until false
      or the patch stops.

Camera Anchor (first-person view: the VR camera in a character's head, from the game's memory)
  vr.set_camera_anchor_options{rotation=, yaw=, right=, up=, forward=, upm=, up_axis=,
      forward_axis=, bone_up_axis=, smoothing=, heading_smoothing=, hide_radius=, hide_below=,
      hide_keep=, stick=, stick_lead=, stick_turn_speed=}   -- in on_load and
      on_setting_changed; restarts the smoothing. rotation:
        "level" (default): level, turned with the character's heading (forward_axis of the heading
                 bone laid on the ground plane): the game camera's swings do not move the view
        "fixed": level, with the heading the character had when the anchor engaged (the headset
                 does all the turning)
        "full":  the bone's whole orientation (forward_axis forward, bone_up_axis up): cockpits
        "camera": the game camera's orientation (position only); "yaw": the bone's heading in the
                 game camera's view. With these two the camera's turns still move the view.
      yaw: degrees about up, + turns left. right/up/forward: meters (along the rig; along the game
      camera for camera/yaw). upm: the anchor's world scale (nil: the profile's). up_axis: the
      world's up ("y", "z", "-y"...). forward_axis: the bone's axis pointing where the character
      faces ("x", "y", "z", "-x", "-y", "-z"; default "z"). smoothing (position) and
      heading_smoothing: fraction kept per field, 0 to 0.95, nil: the Camera Anchor Smoothing
      setting. The smoothing is in world space and starts over after a gap of 30 fields.
      hide_radius and hide_below (game units, default 0 and no limit): while the anchor holds the
      camera, the draws centred within hide_radius of the head bone and at most hide_below under it
      (along up_axis) are hidden, for games whose head shares its textures with the body or
      changes them with its expression. The head's parts sit above its bone (the bone is at the
      neck), the body below: e.g. hide_radius 40, hide_below 5 for Wind Waker's Link. Measure the
      draws' centres from the head bone with get_draw before choosing.
      hide_keep: up to 4 shader family signatures (16 hex digits, get_draw's Families line: VS, PS
      or GS) whose draws the region never hides: what is centred around the head and must stay
      (Super Monkey Ball: the ball AiAi's head is in). A patch can still hide them on its own
      terms with a flag (vr.set_flag) and a skip entry conditioned on it.
      stick: what up on the first GameCube controller's main stick means while the anchor holds
      the camera (games move their character relative to their own camera, which no longer turns
      the view): "camera" (default: the game's own), "facing" (where the character faces: the
      heading bone's forward, not smoothed; up keeps him straight, a sideways push turns him
      while it is held), "view" (straight ahead in the view: the smoothed rig, so a sideways push
      runs across the view while it turns after him; where the headset looks with "fixed") or
      "head" (where the headset looks; with "level", looking aside while walking keeps turning
      the character). The engine turns the stick by the angle between the game camera's heading
      and that one. While the reference turns with the character ("facing", or a rotation other
      than "fixed"), a push back (more than 120 degrees from up) keeps the reference's heading in
      the world until the stick comes back to the front half or the centre: he turns around once
      instead of round and round; with "level" or "full" the stick then steers as seen from behind
      him.
      stick_turn_speed (degrees per second, 0 to 720, default 0 = off; with "fixed"): the main
      stick's left and right turn the view at up to that speed instead of reaching the game, and
      up and back walk along the stick reference ("head": where the headset looks): back walks
      backward without turning the view, as in VR games. A patch offers it as its own stick
      choice with rotation "fixed" and stick "head" (Shadow, Zelda first-person patches).
      stick_lead (0 to 4, default 0): camera updates the game's control angle runs ahead of the
      camera matrix the patch reads. Games that read the pad, then move the camera, then the
      player with it (Wind Waker, Twilight Princess: 1) would otherwise let each camera turn
      bend the character's path by as much: hold up, swing the game camera, and compare the
      character's heading before and after (Workflow 7).
  vr.set_camera_anchor_matrices(head, camera [, kind [, heading]]) -> bool   -- this field's
      anchor from the head bone's world transform (a GameCube Mtx address, or a table of its 12
      numbers, rows first, when the patch computed it) and the game camera's matrix: kind "view" (default: world -> view, what the game multiplies its models by) or
      "world" (the camera's transform: its translation is its position). heading: another bone's
      transform for the heading (a body root turns more smoothly than a head). False (one warning
      per load) when a matrix is not readable or not a transform. Call it every field while the
      view should be in the head; a field without it publishes no anchor (the engine holds the last
      one 15 frames, then goes back to the game camera, at the Camera Anchor Smoothing).
  vr.set_camera_anchor(r00, r01, r02, tx, r10, r11, r12, ty, r20, r21, r22, tz)   -- an anchor
      the patch composed itself: the rig in game view space (columns = its axes, translation = its
      position, game units). No smoothing; upm from the options.
  vr.set_camera_anchor_stick(enabled)   -- whether the options' stick mode turns the stick, kept
      until the next call (default true). Call it every field with false while the game reads the
      stick for something else than moving its character: a menu, a dialog's choices, a
      cutscene. Find the game's state byte with cheat_search or a logging patch (Workflow 7).
  vr.set_camera_anchor_frames(ring, entries)   -- the ring of frame pairs a code cave of the
      patch records, kept until the next call (entries 0 or nil: none). A field's hooks read the
      game between two of its frames at best: a game whose loop runs free of the video interrupt
      is sometimes caught between its physics step and its camera update, and an anchor composed
      then mixes two frames (the view jumps by a frame of motion; a weapon in the hand jitters).
      Hook the call that writes the game's camera matrix: the cave stores, at ring + (n %
      entries) * 0x70 in the patch's scratch memory, + 0 a sequence number (from 1), + 4 the
      command FIFO's write pointer ([CC003014], read with lis r8, -0x3400; lwz r8, 0x3014(r8)),
      + 8 the camera's world -> view matrix (a GameCube Mtx) as the game is about to write it,
      + 0x38 the heading bone's world transform (the `heading` of set_camera_anchor_matrices, or
      its `head`) as the frame will draw it, + 0x68 the sequence number again (an entry whose two
      differ is being written: skipped). Each field, compose the anchor from the newest entry
      (pass its matrices' addresses); the engine moves it onto the entry recorded before the
      frame it draws (the rig keeps its world rotation and its place relative to the bone), so
      every frame is drawn from its own camera whatever the CPU and GPU threads' lag. The Shadow
      first-person patch (GUP) is the model: 3 entries, with the pair's root for the weapon's
      hand too.
  vr.set_interpolation_camera(matrix [, kind [, cuts]]) -> bool   -- this field's game camera for frame
      interpolation: a GameCube Mtx address, or a table of its 12 numbers (rows first), kind
      "view" (default: world -> view, what the game multiplies its models by) or "world" (the
      camera's transform). Call it every field with the view of the frame drawn last. The
      matcher keeps the last 16 fields' views and finds each frame's among the frame's draws:
      the view some of them use as their matrix exactly (RenderWare draws its level with the view
      alone), or the matrix of the draws whose matrix was the frame before's view. The camera's
      motion between two frames found so replaces the estimate from the draws (no need to know
      which field a frame is: the video thread lags the CPU). Build the view as the game does:
      the rotation must match the draws' to 1e-4. A frame without such draws gets the estimate.
      cuts: which motions are cuts, not blended across: "travel" (default: the camera's travel
      changed from the frame before) or "jumps" (only a turn over 60 degrees or a step longer than
      the scene's distance: a camera that starts and stops abruptly, Skies of Arcadia's battles).
      False (one warning per load) when it is not readable or not a transform. Sonic Heroes'
      patch (G9S/interpolation-camera.lua) is the model.
  vr.camera_anchor_active() -> bool   -- the Camera Anchor setting is on and a VR session runs in
      stereo: only then does an anchor move the view (and hide the manifest's `hide` draws).
  vr.camera_anchor() -> r00, r01, r02, tx, r10, ..., tz or nil   -- the anchor this patch composed
      in this field (after vr.set_camera_anchor*), in game view space (columns = the rig's axes,
      translation = its position, game units). Times a "rig" pose (raw_pose(hand, "rig"), meters
      times the anchor's upm) it is the hand in the game view of the game state this field reads.
      The "view" poses use the anchor of the frame on screen, which is a frame older or newer when
      the game's frame pacing hiccups: an object a first-person patch puts in the hand from them
      jitters by the character's motion per frame. Use the rig pose and this instead.
  Do not combine "level"/"fixed"/"full" with vr.set_camera_pitch_source: they already remove the
  game camera's pitch.

)";

// The VR section is two literals: MSVC limits one to 16 KB.
constexpr std::string_view INPUT =
    R"(pad / wiimote / nunchuk (emulated controllers, port 1-4; held until changed or released, under the
agent's press_input; names as in Dolphin's controller settings, "Group/Control" when ambiguous)
  pad.set_button(port, name [, pressed])  -- pressed=false stops holding (the user's input returns)
  pad.set_value(port, name, value 0-1)    -- forces a value (0 = released even if the user presses)
  pad.set_trigger(port, name, value 0-1)  -- "L-Analog", "R-Analog"
  pad.set_stick(port, name, x, y)         -- "Main Stick", "C-Stick" ("" = the first stick), -1..1
  wiimote.set_pointer(port, x, y)         -- the IR pointer, -1..1 (x right, y up) as the VR
                                             pointer sets it; no x: off the screen.
                                             wiimote.release(port, "IR") gives it back
  pad.release(port, name), pad.clear(port)
  All return true, or false and a message.

game: game.id(), game.revision(), game.field() (VI fields since boot), game.is_wii()
log(...), warn(...), print(...)   -- the patch log (get_vr_patch_log, the UIs) and Dolphin's log
settings.<name>                   -- the current setting values
)";

constexpr std::string_view MATH = R"(
Math (pure Lua, globals). Each vec3, quat, mat33, mat34 or pose is a table: fine in on_load or
for an occasional value, but a few dozen per field keep the garbage collector busy on the Quest.
In on_frame prefer plain numbers: vr.raw_pose, mem.f32s, mem.write_f32s, tables reused in place
(the arm cannon patches of GM8E01 and G2ME01 do; that took them from about 180 to 60 us per field
on a Quest 3).
  vec3(x, y, z): + - * (scalar or per component) / unary -, :dot :cross :length :distance
    :normalized :copy :unpack; vec3.lerp(a, b, t), vec3.zero()
  quat(x, y, z, w): q * q, q * v (rotates), :conjugate :inverse :normalized :angle_to(q)
    :to_yaw_pitch_roll() (degrees); quat.identity(), quat.axis_angle(axis, deg),
    quat.axis_x/axis_y/axis_z(deg), quat.from_euler(x, y, z [, order "xyz"]), quat.slerp(a, b, t)
  mat33(9 numbers | table): m * m, m * v, :row(i) :column(j) (0-based) :get(r, c) :transpose
    :inverse :determinant :to_quat :is_orthonormal(tol) :unpack; mat33.identity(),
    mat33.from_quat(q), mat33.from_rows(a, b, c), mat33.from_columns(a, b, c)
  mat34(12 numbers | table): m * m, m * v (point), :rotate(v) :transform(v) :basis() :translation()
    :with_translation(v) :with_basis(m33) :row :column :inverse :looks_like_transform() :unpack;
    mat34.identity(), mat34.from_basis(m33, t), mat34.from_quat(q, t)
  pose(pos, rot): p * p, p * v, :inverse :matrix (mat34) :forward :up :right
  smoother(keep [, snap]):update(number | vec3 | quat | mat34), :reset()
    -- new = old * keep + value * (1 - keep); a jump over `snap` is not smoothed
  clamp(x, lo, hi), lerp(a, b, t), wrap180(degrees)

Typical patch (an object follows a controller):
  local smooth = smoother(0.24, 2.0)
  function on_load() mem.ensure_patches(CAVE) end
  function on_state_loaded() mem.ensure_patches(CAVE) end
  function on_frame()
    if game.field() % 60 == 0 then mem.ensure_patches(CAVE) end
    local player = mem.ptr(0x8045A1A8 + 0x84C)
    local hand = vr.hand(settings.hand)
    if not player or not hand then mem.write_u32(mem.scratch, 0) return end
    local m = smooth:update(to_game_axes(hand))   -- the game's axes and units
    mem.write_mat34(mem.scratch + 4, m)
    mem.write_u32(mem.scratch, player)            -- arms the cave for this object
  end
  function on_unload() mem.write_code(HOOK_ADDRESS, ORIGINAL_WORD) end
)";

const std::string& Joined()
{
  static const std::string text = std::string(FORMAT) + std::string(MEMORY) + std::string(VR) +
                                  std::string(INPUT) + std::string(MATH);
  return text;
}
}  // namespace

std::string_view GetApiReference()
{
  return Joined();
}
}  // namespace VRPatch
