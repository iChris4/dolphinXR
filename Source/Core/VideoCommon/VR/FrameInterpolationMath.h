// Copyright 2026 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <array>
#include <limits>
#include <optional>
#include <span>
#include <utility>
#include <vector>

#include "Common/CommonTypes.h"

// The pure part of VR frame interpolation (VR::FrameInterpolation): blending a draw's transform
// between two game frames, and finding which draw of the previous frame a draw continues.
// Follows the Aurora GX layer's frame interpolation (the Mario Kart Wii recompilation).
namespace VR::FrameInterpolation
{
// A 3x4 row-major affine transform: the rows of a GX position matrix (x' = row0 . (x, y, z, 1)).
using Affine = std::array<float, 12>;
using Row = std::array<float, 4>;
inline constexpr Affine IDENTITY_AFFINE = {1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0};

// How far a draw may move in one game frame before it is a cut (a teleport, a camera cut) drawn
// without blending: the base distance, or a share of its distance from the camera, whichever is
// larger (a camera turn moves distant scenery far in view space).
struct TranslationGate
{
  float base = 1500.0f;
  float relative = 0.25f;
  // MatchFrames' in-place phase: a one-matrix draw that turned an axis by more than about 10
  // degrees is not in place either (SameOrientation).
  bool same_orientation = false;
  bool Allows(const std::array<float, 3>& previous, const std::array<float, 3>& current) const;
};

// Two transforms of a draw prepared once, evaluated at any weight (0 = previous, 1 = current).
// The 3x3 part is split into a rotation and an upper-triangular stretch (M = R * U, or with the
// stretch last, M = U^T * R^T: the steadier of the two): the rotation is slerped (a wheel spinning
// past 90 degrees per frame keeps its speed), the stretch and the translation are lerped (shear
// and non-uniform scale blend too).
struct AffinePair
{
  bool identical = false;
  // The split of M^T (the stretch last).
  bool left = false;
  std::array<float, 4> q0{}, q1{};  // quaternions (x, y, z, w), q1 on q0's side
  std::array<float, 6> u0{}, u1{};  // u00 u01 u02 u11 u12 u22
  // Where the transforms put the pivot (the translations when it is the origin).
  std::array<float, 3> t0{}, t1{};
  bool slerp = false;
  float angle = 0.0f;
  float inv_sin = 0.0f;
  // The point of the draw's model space that moves in a straight line, the rest turning about it:
  // the matrix's origin, or the mesh's centre when the origin lies outside the mesh (MeshPivot).
  std::array<float, 3> pivot{};
};

// False for a pair that must not be blended: non-finite or singular matrices, a mirror flip, or a
// translation past the gate (the pivot's). with_translation false: 3x3 matrices (normal matrices),
// the translation column and the pivot are ignored.
bool PrepareAffinePair(const Affine& previous, const Affine& current, const TranslationGate& gate,
                       bool with_translation, AffinePair* out,
                       const std::array<float, 3>& pivot = {});
Affine EvaluateAffinePair(const AffinePair& pair, const Affine& current, float weight);

// Where a one-matrix draw is, in its model space, from the box of its vertices: the box's centre
// when the matrix's origin lies outside the mesh (further from the centre than 1.5 times the box's
// half diagonal), else the origin, which changes nothing. A blend may turn the draw about it
// instead of the origin (the matcher keeps the one that moved less: a hand turning about the
// elbow keeps its origin). SpongeBob's Boating Bash draws each wheel 52 units from its matrix's
// origin: as the wheel spun 140 degrees a frame the origin swung 100 units, and the blend, turning
// about it, threw the wheel off its axle.
std::array<float, 3> MeshPivot(const std::array<float, 3>& low, const std::array<float, 3>& high);

// m with its translation moved to where it puts a point of its model space (m * translate(point)):
// for the rules that follow a draw's position, the pivot's instead of the origin's.
Affine AtPivot(const Affine& m, const std::array<float, 3>& pivot);

// Matrix palettes (skinning): rows are blended coefficient by coefficient, which keeps the
// vertices two matrices share together. False when a row is not finite or a matrix moves past the
// gate (rows: three per matrix).
bool CanLerpMatrixRows(std::span<const Row> previous, std::span<const Row> current,
                       const TranslationGate& gate);
Row LerpRow(const Row& previous, const Row& current, float weight);

// A palette's matrices, slot by slot, against its partner's in the previous frame. The game may
// load other objects into the same slots from one frame to the next (Wind Waker loads its grass
// clumps by visibility): when the slots' matrices have much closer ones among the partner's other
// slots, they pair by closeness, and `source` (as many as the slots) gets for each slot the
// partner's slot it pairs with. Not when the same slots move together, by one rotation and
// translation of the whole: a skeleton that moved further than its bones are apart (Super Mario
// Sunshine's Mario falling 50 units a frame) keeps its bones in their slots. False: the same slots.
bool FindMovedPaletteSlots(std::span<const Affine> previous, std::span<const Affine> current,
                           std::span<u32> source);

// Whether a texture generation (its TexMtxInfo, XF) projects the vertex's position or normal: a
// regular generation whose input is the position, the normal or a binormal, through an STQ matrix
// (a drop shadow projected onto the ground, an environment map) or an ST one (a planar mapping:
// Need for Speed Carbon's headlights light the road through one that follows the car). Not one
// whose input is a texture coordinate: that matrix animates the texture, and Retro's engine sends
// every scroll, turn and flipbook through STQ matrices (Metroid Prime 3's arm cannon steps an
// eight-cell flipbook).
bool IsSpatialTextureProjection(u32 tex_mtx_info);
// Whether a texture generation's matrix is ST (two rows), not STQ (three).
bool IsPlanarTextureMatrix(u32 tex_mtx_info);

// The projections among texture matrices (three rows each: VertexShaderConstants::texmatrices)
// between a draw's two frames, at the weight, into current: a projected shadow moves with its
// caster (Sonic Adventure 2's drop shadows: a projection from above, its rows in world units).
// projective: bit i set when matrix i projects the position or normal
// (IsSpatialTextureProjection); planar: bit i set when it is ST (IsPlanarTextureMatrix), its two
// rows only, and its translation in textures: a step of half a texture or more keeps the frame's
// (a scrolling texture that wrapped). The others stay the current frame's: a flipbook through a
// texture atlas steps a cell at a time (blended, it would show half of two cells), and a scrolling
// texture wraps. So does a matrix that is not finite. Returns the matrices blended.
u32 BlendTextureMatrices(std::span<const Row> previous, std::span<Row> current, u32 projective,
                         u32 planar, float weight);
// The dual-texture post matrices (VertexShaderConstants::posttransformmatrices, 64 rows) that
// blended texture matrices go through, when they changed too: they blend with them. A game can
// split a projection fixed in the world differently each frame: Skyward Sword's tree shadows are
// the draw's view in the texture matrix, and the inverse view and the shadow texture's projection
// in the post matrix. The texture matrix alone at the previous frame's, through the current post
// matrix, turned the shadows about the view. Both blended give each frame's projection at its
// weight, and between them a deviation of the order of the product of their changes.
// info: each generation's XF postMtxInfo in the two frames (its first row in bits 0-5).
// *blend: the generations whose texture matrices blend. movable: those that may move between the
// frames (blend's candidates). A generation whose post matrix changed but is also read by a
// generation that may not move (a texture animation), or that read another post matrix in the
// previous frame, keeps the frame's: its bit is cleared. Returns the rows to blend (bit r: row r).
u64 PostMatrixRowsToBlend(std::span<const u32> previous_info, std::span<const u32> current_info,
                          std::span<const Row> previous_post, std::span<const Row> current_post,
                          u32 movable, u32* blend);

// The constant-velocity guess of the next frame's transform (matching only, never drawn).
Affine ExtrapolateAffine(const Affine& previous, const Affine& current);
// A looping animation that went back to its start (an escalator's steps): a jump far larger than
// the draw's last step, nearly opposite to it, with the same rotation and scale. Blending it would
// sweep the draw backwards; it is drawn as in the frame. predicted: the previous frame's
// prediction (previous + its last step).
bool IsAnimationWrap(const Affine& previous, const Affine& predicted, const Affine& current);
// Sum of the squared differences of the 12 coefficients; infinity when one is not finite.
double AffineDistanceSquared(const Affine& a, const Affine& b);

// a * b: b, then a.
Affine MultiplyAffine(const Affine& a, const Affine& b);
// nullopt for a singular or non-finite matrix.
std::optional<Affine> InvertAffine(const Affine& m);
// m seen through a flip of X and/or Y (S * m * S, S = diag(+-1, +-1, 1)): the same motion for
// points flipped by S before it. The VR shaders flip a mirrored game's view-space positions
// before the eye rows (the signs of its projection), so a motion of the game's view space goes
// into the rows this way.
Affine MirrorAffine(const Affine& m, bool flip_x, bool flip_y);

// The game camera's motion from one frame to the next: the transform that takes the previous
// frame's view space to the current one's. A draw that does not move in the world has
// current = motion * previous whatever its own matrix, so every such pair gives the same motion;
// moving objects disagree with it.
struct CameraMotion
{
  Affine motion{};
  // The pairs that agree with it.
  u32 inliers = 0;
};

// The camera's motion from these (previous, current) transform pairs: the motion most of them agree
// on (at least 8, and 30%, or dominant among the rest), or the world's (below).
// translation_tolerance: how far a pair may be from it (game units), plus a thousandth of its
// distance.
// What the estimate saw, for a log: the pairs, the best motion's inliers, the most pairs another
// motion explains among the rest (0 when not looked for), and the mean distance of each one's
// inliers.
struct CameraEstimateReport
{
  size_t pairs = 0;
  u32 inliers = 0;
  u32 runner_up = 0;
  float distance = 0.0f;
  float runner_up_distance = 0.0f;
  // A far group was taken: the world over larger near groups (FrameInterpolation's "far").
  bool far_world = false;
};
// distances: each pair's draw's distance from the camera (empty: unknown). The world is the far
// motion: among the six largest motion groups, the farthest with at least 8 pairs and a fifth of
// the largest's, twice as far as the largest, is the camera (characters running with the camera
// outnumber the level: Sonic Heroes' two characters of 20 parts 70 units away, then its level's
// 20 pieces thousands of units away; Chibi-Robo's 86 parts 72 units away, then the room's 20
// pieces of furniture at 180). travel: the camera's motion in the frame before (nullptr: unknown),
// one more group there, of the pairs that agree with it: the world the camera moves through still
// moves alike when another group took some of its far pieces. Else a best motion under 30% of the
// pairs is the camera's when it explains twice as many pairs as the runner-up, or as many and twice
// as far.
std::optional<CameraMotion> EstimateCameraMotion(std::span<const std::pair<Affine, Affine>> pairs,
                                                 float translation_tolerance,
                                                 CameraEstimateReport* report = nullptr,
                                                 std::span<const float> distances = {},
                                                 const Affine* travel = nullptr);

// Whether the camera's motion between two frames is a cut (the game put the camera elsewhere)
// rather than its travel, against its motion in the frame before (nullptr: unknown): a turn that
// changed by more than 20 degrees, or a step that changed by more than twice the step before and a
// tenth of the scene's distance (scene_distance: the median distance from the camera of the
// viewport's paired draws). Not in metres: many games have no units per meter set.
bool IsCameraCut(const Affine& motion, const Affine* last, float scene_distance);
// A viewport's camera travel, to tell a cut from it.
struct CameraTravel
{
  // The last motion that was not a cut, the frame it was last checked in (0: none), and the cuts
  // since. Tentative: the motion of a cut from an unknown travel, which the next frame may
  // continue.
  Affine motion{};
  u64 sequence = 0;
  u32 cuts = 0;
  bool tentative = false;
};
// The camera motion the frame `sequence` continues: the travel's, when it was checked in the frame
// before and no cut came since (nullptr: none).
const Affine* ContinuedTravel(const CameraTravel& travel, u64 sequence);
// Takes the camera's motion in the frame `sequence` into its travel: whether it is a cut. A cut
// against the travel of the frame before, or against a still camera when that is unknown. A cut
// from an unknown travel starts a tentative one: the next frame is a cut when it is one against
// both. The frames after a cut compare with the travel before it, up to two; a third cut is the
// new travel.
bool AdvanceCameraTravel(CameraTravel& travel, const Affine& motion, u64 sequence,
                         float scene_distance);
// Whether the game camera's exact motion between two frames is a jump to another shot, for a camera
// that starts and stops abruptly (vr.set_interpolation_camera's "jumps"): a turn over 60 degrees,
// or a step longer than the scene's distance (scene_distance as IsCameraCut's; 0: unknown, the
// turn alone).
bool IsCameraJump(const Affine& motion, float scene_distance);

// A draw whose vertices the game put near the camera for its current matrix (a distant object's
// glow scaled down towards the camera, scale: the vertices' distance over the matrix origin's):
// its matrix at a replay's weight. Its origin's motion from this frame (camera * matrix * current
// inverse; camera: the camera's motion at that weight, nullptr: none) with the translation scaled
// down, so the vertices keep their direction from the camera relative to the origin.
std::optional<Affine> ProxyTransform(const Affine& matrix, const Affine& current,
                                     const Affine* camera, float scale);

// The rotation and translation that move the points `from` onto `to` (x, y, z a point, as many in
// both) with the least squared error (Horn's quaternion method): a mesh the game transforms itself
// gives its own motion this way. Nothing when the points do not fix a rotation (fewer than three,
// or on one line), or do not move rigidly: an RMS residual above max_rms.
std::optional<Affine> FitRigidMotion(std::span<const float> from, std::span<const float> to,
                                     float max_rms);

// The pieces of a small mesh the game moved by rewriting their vertices (x, y, z a vertex, in the
// mesh's model space): each piece of `now` with the piece of `before` it was, and the motion its
// vertices made since (FitRigidMotion: this frame's positions onto the previous frame's). A
// piece's partner is the nearest one with as many vertices, when it moved less than its own size
// and no other is nearly as close (within 1.5 times; one laid over the nearest does not count: a
// shadow drawn in two layers moves the same with either). accounted: the pieces that moved in one
// piece (in `moved`) or not at all (the same vertices); the others have no partner, or did not
// keep their shape (what is left of them past 3% of their size, root mean square).
struct MeshPieceMotion
{
  u32 piece = 0;
  std::array<float, 3> centre{};
  Affine motion{};
};
struct MeshPieceMotions
{
  std::vector<MeshPieceMotion> moved;
  u32 accounted = 0;
};
MeshPieceMotions FindMeshPieceMotions(std::span<const std::span<const float>> now,
                                      std::span<const std::span<const float>> before);

// A mesh the game transforms itself that turned between the frames (SA2's characters: a spinning
// ball, a tumbling body), from SA2B VR's TurnAsWhole: the rotation that best moves its previous
// vertices onto its current ones, slerped about the centre of its vertices (which moves in a
// straight line); what is left, the change of its shape seen from it, is blended vertex by vertex.
// Blended vertex by vertex alone, a mesh that turned by an angle shrank to cos(angle / 2) of its
// size half-way. Both frames are reproduced exactly.
struct VertexTurn
{
  // The whole rotation (x, y, z, w; w >= 0: the short way round) and the centres it turns about.
  std::array<float, 4> q{};
  std::array<float, 3> from_centre{};
  std::array<float, 3> to_centre{};
  float angle = 0.0f;
  float inv_sin = 0.0f;
};
// The turn of a mesh (3 floats a vertex, as many in both: before in the current view space) when
// it turned more than 8 degrees and that turn explains its motion: what is left at most a quarter
// of its half size (root mean square). Nothing for a mesh that only moved (its vertices' steps
// spread less than sin 4 degrees of its half size) or did not keep its shape.
std::optional<VertexTurn> FitVertexTurn(std::span<const float> before, std::span<const float> now);
// A turn at a weight, prepared once for a mesh's vertices.
struct VertexTurnAt
{
  // The part of the rotation done, and the whole rotation's inverse.
  std::array<std::array<float, 3>, 3> part{};
  std::array<std::array<float, 3>, 3> whole_inverse{};
  std::array<float, 3> centre{};
  float weight = 0.0f;
};
VertexTurnAt EvaluateVertexTurn(const VertexTurn& turn, float weight);
// A vertex (position, then normal) between the frames: where it was about the previous centre and
// where it is now turned back by the whole rotation, blended, then turned by the part done.
std::array<float, 3> TurnPosition(const VertexTurn& turn, const VertexTurnAt& at,
                                  const std::array<float, 3>& before,
                                  const std::array<float, 3>& now);
std::array<float, 3> TurnNormal(const VertexTurnAt& at, const std::array<float, 3>& before,
                                const std::array<float, 3>& now);

// The camera between two frames, applied to a draw's transform in the current frame's view space:
// at weight 0 the inverse of the motion (the previous camera), at 1 identity. The camera turns
// like a rigid body (slerp) and moves on a straight line in the world, so every draw moves with
// one camera: pieces of a building keep their seams, and a draw without a partner moves with the
// scene.
class CameraBlend
{
public:
  bool Prepare(const Affine& motion);
  Affine Evaluate(float weight) const;

private:
  AffinePair m_pair{};
  std::array<float, 3> m_translation{};
};

// A draw as the matching sees it.
struct MatchEntry
{
  // Identity hashes: everything (combined), the same mesh across a texture change (geometry, 0 =
  // unknown), and the material only (stable: CPU-deformed meshes, whose vertices change).
  u64 combined = 0;
  u64 geometry = 0;
  u64 stable = 0;
  // The pipeline state and textures alone, whatever the mesh and its size (0 = unknown): a strip
  // whose length changes every frame (Sonic Heroes' jet flames, 28 or 29 indices).
  u64 family = 0;
  // The pipeline state, vertex count and topology without the textures (0 = unknown): a mesh the
  // game transforms itself whose texture is animated (Sonic Adventure 2's Chaos bodies).
  u64 shape = 0;
  // The mesh alone, whatever the pipeline state and textures (0 = unknown): a character whose
  // material flashes (Kirby Air Ride's riders change every draw's state for a few frames).
  u64 mesh = 0;
  // The pipeline state without the pixel shader, blending and depth state, with the textures, the
  // size and the topology (0 = unknown): a mesh whose material changed while the game moved its
  // vertex arrays, so that its mesh changed too (Need for Speed Carbon's car).
  u64 form = 0;
  // The shape of any one-matrix draw, paired by only where its predecessor was expected (0 =
  // unknown): a sprite whose pose changed (Paper Mario's X-Nauts: another texture and another
  // quad width, so another mesh, at the same matrix).
  u64 place_shape = 0;
  // A matrix palette draw: the transform rows (64 rows of the XF matrix memory) and the first rows
  // of the matrices its vertices use (bit i: rows i, i + 1, i + 2).
  bool indexed = false;
  u64 rows_mask = 0;
  const Row* rows = nullptr;
  // A one-matrix draw: its transform, and the previous frame's prediction of it.
  Affine transform{};
  Affine predicted{};
  bool has_prediction = false;
  // Drawn by a game object that drew in both frames (InterpolationScopes): the identities above
  // hold its object, and it is paired by shape (whatever its textures) within the whole gate.
  bool named = false;
};

// For each current entry, the previous entry it continues, or -1. Seven passes: the same draw
// (combined), the same mesh (geometry), the same material (stable), then for one-matrix draws the
// same family whatever the mesh's size, and the same shape whatever the textures (close partners
// only, or a named draw within its object), then the same mesh whatever its state and textures,
// and last the same form whatever its pixel shader, by their transforms; those four pair draws of
// one scale only (a drawer's front and its knob share a material). The passes run first for draws
// where their predecessor was expected (in place, within float noise), keeping the pairs of another
// identity than the full one, and one-matrix draws pair there by their shape too, last (a still
// sprite whose pose changed is its own successor), then within a sixth of the gate (close partners,
// whatever their identity), then within the gate for the draws that had no close candidate. Within
// a group of look-alike draws: two to four, as many in both frames, are assigned as a whole (the
// closest in total with the most even steps); else the closest transforms pair first (a large group
// through a grid), or the submission order when there are as many in both frames and it pairs them
// closer in total.
std::vector<s32> MatchFrames(std::span<const MatchEntry> previous,
                             std::span<const MatchEntry> current, const TranslationGate& gate);

// Whether a draw's matrix is a view a patch read (the same rotation within 1e-4; the translation
// within a ten-thousandth of its length plus 0.01: the game inverts its camera in single precision,
// a patch in double).
bool SameView(const Affine& a, const Affine& b);

// A draw's matrix in the previous frame and in its own, with its viewport, its index in its frame
// and its partner's in the previous one.
struct ViewPair
{
  Affine before;
  Affine now;
  u64 viewport;
  u32 draw;
  u32 partner;
};

// A camera motion found from the views a patch read: the motion, the frame's view, the viewports
// and draws (ViewPair::draw) of the pairs that moved by it, and how many.
struct ViewsMotion
{
  Affine motion{};
  Affine view{};
  std::vector<u64> viewports;
  std::vector<u32> draws;
  u32 support = 0;
};

// A mesh the game transforms itself, for the game's camera: its vertices in view space, read in
// place (count positions of 3 floats, stride bytes apart). Look-alikes (the same pipeline, textures
// and vertex count) share a key: such a mesh's identity changes every frame with its vertices, so
// it has no partner by identity.
struct ViewMesh
{
  const u8* positions = nullptr;
  u32 count = 0;
  u32 stride = 0;
  u64 key = 0;
  u64 viewport = 0;
  u32 draw = 0;
};

// Whether the mesh `now` is `before` moved by the motion, each vertex within a view's tolerance at
// its place (SameView's: 1e-4 of its distance from the camera, and 0.01). At most 16 vertices are
// checked, spread over the mesh.
bool MeshMovedBy(const Affine& motion, const ViewMesh& before, const ViewMesh& now);

// The motion between two consecutive views a patch read (oldest first) that the most pairs moved
// by exactly, with the later view: the camera's, when one pair at least moved by it. Games that
// draw each level piece as the view times the piece's own fixed transform (Sonic Adventure DX's
// land table) have no draw with the view alone, but those pieces move by exactly the camera's
// motion. Meshes the game transforms itself count too, each one now that a look-alike before moved
// onto (Sonic Adventure 2's Pyramid Cave is drawn with them). A camera that stood still keeps one
// view (repeats are not kept): no motion at the newest view, when more than half of the pairs and
// meshes stayed exactly put.
std::optional<ViewsMotion> MotionBetweenViews(std::span<const Affine> views,
                                              std::span<const ViewPair> pairs,
                                              std::span<const ViewMesh> meshes_before = {},
                                              std::span<const ViewMesh> meshes_now = {});

// The motion most of these pairs share exactly (each pair's matrix now times its inverse before),
// when at least two and half of them do: the camera's, when the pairs are draws that stayed put
// in the world. Its view is left for the caller.
std::optional<ViewsMotion> SharedMotion(std::span<const ViewPair* const> pairs);

// The same for meshes the game transforms itself: the motion that moves the most of the meshes
// `settled` (the previous frame's that stayed put in the world) exactly onto a look-alike now, when
// at least two and half of those with a look-alike move by it. Candidates are their rigid fits
// onto the look-alike nearest to where `predicted` (the previous step's motion) puts them: the
// camera's motion plus one piece's spacing moves most of a row of identical pieces (a tunnel's
// segments) onto look-alikes too. draws: the meshes now that moved by it. Its view is left for the
// caller.
std::optional<ViewsMotion> SharedMeshMotion(std::span<const ViewMesh> settled,
                                            std::span<const ViewMesh> now, const Affine& predicted);

// A mesh blended vertex by vertex between the frames: its vertices now and where they were (3
// floats a vertex, in the current frame's view space), and its box.
struct BlendedMesh
{
  std::span<const float> now;
  std::span<const float> before;
  std::array<float, 3> low{};
  std::array<float, 3> high{};
  // Half the box's diagonal.
  float radius = 0.0f;
};

// The box of 3-float positions, and half its diagonal.
void MeshBox(std::span<const float> positions, std::array<float, 3>* low,
             std::array<float, 3>* high, float* radius);

// A vertex blend's vertices that jumped instead of moving: further than half the mesh is wide and
// far further than its vertices' median step (a particle whose slot went to a new particle, a
// shape the game builds anew every frame). false when a fifth of the vertices or more jumped: not
// the same mesh moving, no blend. Otherwise the jumped vertices' previous positions become their
// current ones less the median step of the others, and true. now, before: 3 floats a vertex.
bool SettleJumpedVertices(std::span<const float> now, std::span<float> before);

// Whether a mesh's vertices that moved by their index are the partner's vertices listed in another
// order, in place: up to 64 of them sampled, half or more lie within tolerance of some vertex of
// before (the others: pieces that came or went). Sonic Adventure 2 lists Crazy Gadget's lit floor
// bars anew each frame as the lights cycle (meshes of thousands of vertices): blended by index, the
// bars slid across the room. Such a mesh is still: drawn where the camera puts it. False when no
// vertex moved. now, before: 3 floats a vertex, as many in both (before in now's space).
bool ReorderedInPlace(std::span<const float> now, std::span<const float> before, float tolerance);

// Whether a mesh under two matrices covers the same points while its vertices moved: each vertex
// under one lies within a thousandth of the mesh's size of a vertex under the other, and some
// vertex moved a tenth of the mesh's radius or more. A matrix that turned the mesh by one of its
// symmetries: Wario World turns a glowing square and its flames a quarter turn every other frame,
// the same picture each time. positions: the mesh's model-space vertices, 3 floats each.
bool TurnedOntoItself(std::span<const float> positions, const Affine& previous,
                      const Affine& current);

// Whether a mesh the game transformed itself is made of sprites facing the camera: its vertices
// in groups of four at one view depth. A particle's quad is built around its centre in view
// space, so its corners' depths are equal to the bit; an eye or a mouth on a face, four vertices
// too, is tilted. positions: the first vertex's 3 floats; stride: bytes from one vertex to the
// next.
bool IsSpriteMesh(const u8* positions, size_t count, size_t stride);

// Whether a draw's matrix jumped off the course its pair predicted (predicted: where the previous
// matrix's own step takes it; the previous matrix when it stood still), all in this frame's view
// space: further from it than half a meter, 2% of its distance from the camera and 4 times that
// step. A draw that stood still in the world does not jump half a meter: the pair is another piece
// that looks the same (Sonic Adventure 2's Radical Highway barriers). One that slid steadily does
// not jump 60 times its step: the game sent it back to its start, or gave its slot to another one
// (Mad Space's scan lines).
bool JumpedOffCourse(const Affine& previous, const Affine& predicted, const Affine& current,
                     float units_per_meter);

// Whether a draw swung off the course its pair predicted about the point it stays at: the
// predicted step does not turn it (within 2 degrees: it stood still, or slid), the draw points an
// axis more than 45 degrees off it, and its mesh's centre (centre, from the point the matrices are
// at) jumped off course (JumpedOffCourse), ten times as far as that point at least. The pair is
// another piece that looks the same, turned about the same point: Sonic Adventure 2's Meteor Herd
// draws its arena's wall as one mesh four times, a quarter turn apart about the arena's centre, and
// a quarter paired with its neighbour swung across the arena. Its origin, about which it turned,
// did not move. A draw that spins keeps turning by its predicted step, a quick swing of a limb or a
// sword moves its centre less than half a meter, and a character that turns around turns its arms'
// joints around too.
bool SwungOffCourse(const Affine& previous, const Affine& predicted, const Affine& current,
                    const std::array<float, 3>& centre, float units_per_meter);

// Whether a draw is back where a draw that looks the same was two frames ago (earlier), while its
// pair in the previous frame (previous) is another one, at least 4 times further away: the game
// draws it every other frame (Sonic Adventure 2's Security Hall lasers, half of them a frame). All
// in this frame's view space. A step under a hundredth of a meter is none.
bool BackWhereItWas(const Affine& previous, const Affine& earlier, const Affine& current,
                    float units_per_meter);

// Whether a draw continues the steady course its pair predicted (predicted: where the previous
// matrix's own step takes it): it moved at least a hundredth of a meter, and is within a quarter of
// that step of the prediction. Such a draw is its pair's next step even when a look-alike was where
// it is two frames ago: Mario Kart: Double Dash!!'s rear tyres are where the front ones were
// whenever the kart moves half its wheelbase a frame. A draw shown every other frame is far off its
// pair's course (twice the step back).
bool ContinuesCourse(const Affine& previous, const Affine& predicted, const Affine& current,
                     float units_per_meter);

// Where a mesh no pair blends was in the previous frame, when it moves as the blended meshes it
// touches (a mouth whose shapes change its vertex count, on a face blended vertex by vertex): in
// one piece, by the median of the steps of its vertices' nearest blended vertices. nullopt when its
// vertices are on average further from those vertices than the meshes they would follow are wide,
// or than twice its own size (a wall inside a background drawn around the camera), when it is more
// than 3 times as large as the meshes it would follow, or than max_radius (0: no limit; SA2B VR:
// followers are a character's parts), or when the search would compare more than max_tests pairs
// of vertices (a large particle mesh). A mesh drawn around the camera (its box holds the view
// space's origin: a sky, a starfield) leads nothing. tests_done: the pairs it compared.
std::optional<std::vector<float>> FollowNearestBlended(std::span<const float> now,
                                                       std::span<const BlendedMesh> meshes,
                                                       u64 max_tests, u64* tests_done = nullptr,
                                                       float max_radius = 0.0f);

// Whether a mesh the game transforms itself changed its shape between the frames (SA2B VR's
// ShapeChanged): the distances between 32 pairs of its vertices changed by more than a tenth of its
// size (the median change). A shield the game builds anew in another shape each frame was torn
// apart vertex by vertex; such a mesh follows what it surrounds instead. Meshes of fewer than 8
// vertices never do. now, before: 3 floats a vertex, as many in both.
bool ShapeChanged(std::span<const float> now, std::span<const float> before);

// How far a mesh's own steps are from moving in one piece by `step`: the median over up to 16 of
// its vertices of |(now - before) - step|.
float MedianStepOff(std::span<const float> now, std::span<const float> before,
                    const std::array<float, 3>& step);

// A draw a sprite may have moved with (SpriteFollowStep): its box (an object's draws with one
// matrix together), and its matrix in the previous frame and in this one, all in this frame's view
// space.
struct SpriteLeader
{
  std::array<float, 3> low{};
  std::array<float, 3> high{};
  Affine before{};
  Affine now{};
};

// The step (now - before, view space) of the draw a sprite moved with, or nullopt. F-Zero GX builds
// its engine glows every frame as quads in view space behind the ship; drawn where the camera puts
// them, in the world, they were half a frame ahead of the ship, over its cockpit at top speed. Also
// used for the other meshes built in view space that nothing placed (the engines' flame quads).
// centre, radius: the sprite's box centre and half its diagonal. before: the centres of the
// previous frame's meshes that look the same. A leader is no smaller than the sprite, and its box
// widened by the larger of the sprite's size and its own holds the centre (F-Zero GX's sparkles
// are 2.5 units behind a ship 4.3 units long). The sprite
// moved with it when a look-alike was where the leader's motion takes the centre back, within the
// sprite's radius, and closer than any look-alike is to the centre itself: a sprite still in the
// world (the puffs a trail leaves behind) stays. The leader with the closest look-alike wins.
std::optional<std::array<float, 3>> SpriteFollowStep(const std::array<float, 3>& centre,
                                                     float radius,
                                                     std::span<const std::array<float, 3>> before,
                                                     std::span<const SpriteLeader> leaders);

// One piece of a mesh drawn in pieces (draws Dolphin merged: F-Zero GX's smoke puffs, one to a
// draw): its vertices among the mesh's, their centre (mean) and its radius (MeshBox).
struct MeshPieceSpan
{
  size_t first = 0;
  size_t count = 0;
  std::array<float, 3> centre{};
  float radius = 0.0f;
};

// The pieces of 3-float positions, by their vertex counts in order. Empty when the counts do not
// add up to the positions or a piece has no vertex.
std::vector<MeshPieceSpan> SplitMeshPieces(std::span<const float> positions,
                                           std::span<const u32> counts);

// Objects the game switched to another level of detail between the frames: F-Zero GX draws a ship
// as ten draws near the camera and as six further away, with other meshes, textures and states, so
// no new draw has a partner. `now`: the matrices of this frame's objects (draws on one matrix) none
// of whose draws paired; `before`: those of the previous frame's objects none of whose draws has a
// successor, where they were expected in this frame. All in this frame's view space. For each new
// object, the previous one it continues, or -1: the nearest within the close reach (a sixth of the
// gate), the next one more than twice as far, its axes within 45 degrees and its scale within half
// again of the new one's, and no other new object taking it.
std::vector<s32> PairSwitchedObjects(std::span<const Affine> now, std::span<const Affine> before,
                                     const TranslationGate& gate);

// Which moment of the game each replayed image shows. Adapted from Wiicompiled VR's aurora
// (aurora-main/lib/stereo_interpolation.hpp, commit ba583c7, MIT licence, Copyright (c) 2022 Luke
// Street and contributors), as SA2B VR and SADX VR use it.
//
// Scene time is the game's own: each sealed frame's blend window is [boundary, boundary +
// interval], one window after the other. The image the display shows at display time d shows the
// scene a playback delay earlier, so the scene advances exactly as the display does, however late
// the video thread starts that image (its own wake time carried every step's scheduling jitter;
// before this clock, each blend also started at its seal, so seal jitter changed the speed).
//
// Only the display time's steps are used, never its absolute value. A step that is not a whole
// number of display periods, or that disagrees with the render step by more than three quarters of
// one (the runtime moved its prediction horizon), is replaced by the render step.
//
// Only the newest pair of frames is kept, so an image can only show the window that is newest when
// it is drawn: a sample before it shows the window's start (the previous frame, early) and one past
// it its end (the newest frame, held). Playback starts as if each blend began at its seal; once a
// window (about a second) has passed without a correction, it is moved, by at most 2% of a display
// period per image, halfway towards whichever end had more room. Room is measured per seal cycle
// (its closest sample to each end), and the sixth-closest cycle counts, so a few hitches do not
// move it. When seals have moved for good (a clamp deeper than SNAP_NS in three of the last six
// seal cycles, all on the same side), playback is set to the clamped end at once: the image shows
// that end either way. A cut, or playback more than a whole frame behind, starts again; scene time
// never moves backwards on screen, and a stalled game holds its newest frame, never extrapolated.
//
// Times are nanoseconds.
class PlaybackClock
{
public:
  // Counters for the log, taken (and cleared) once per interval.
  struct Diagnostics
  {
    // From a sample to the start and to the end of the blend window it fell in, lowest seen;
    // negative when it was clamped to that end.
    s64 min_from_start = std::numeric_limits<s64>::max();
    s64 min_to_end = std::numeric_limits<s64>::max();
    // Samples moved to recentre playback, and set to the clamped end after seals moved for good.
    u32 shifted = 0;
    u32 snapped = 0;
    // Display steps that were not whole display periods, and that disagreed with the render step.
    u32 display_irregular = 0;
    u32 horizon_jumps = 0;
  };

  static constexpr s64 WINDOW_NS = 1'000'000'000;
  // Smaller imbalances are left alone.
  static constexpr s64 DEADBAND_NS = 250'000;
  static constexpr s64 SNAP_NS = 2'000'000;
  static constexpr u32 SNAP_CYCLES = 6;
  static constexpr u32 SNAP_CLAMPS = 3;
  // When the display period is unknown.
  static constexpr s64 DEFAULT_PERIOD_NS = 11'111'111;

  void Reset() { *this = {}; }
  // A sealed frame: the samples blend into it over [boundary, boundary + interval] of scene time.
  // seal_ns: when it was sealed, on the clock of SampleTime's now_ns. continuous: it follows the
  // previous sealed frame.
  void BeginScene(u64 boundary_ns, u64 interval_ns, u64 seal_ns, bool continuous);
  // The scene time to show in an image displayed at display_ns (0 when unknown) on a display
  // refreshing every period_ns (0 when unknown), drawn at now_ns. Zero before any frame.
  u64 SampleTime(u64 display_ns, u64 period_ns, u64 now_ns);
  Diagnostics TakeDiagnostics();
  u64 GetBoundaryNs() const { return m_newest_boundary; }
  u64 GetIntervalNs() const { return m_interval; }

private:
  static constexpr s64 NONE = std::numeric_limits<s64>::max();

  // The sixth-lowest of the seal cycles' room in a window: five hitched cycles do not count.
  struct SixthLowest
  {
    static constexpr u32 RANK = 6;
    std::array<s64, RANK> lowest{};
    u32 count = 0;
    void Add(s64 value);
    bool Full() const { return count >= RANK; }
    s64 Value() const { return lowest[RANK - 1]; }
  };

  // Seal-cycle history: one bit per cycle, the newest lowest.
  static u32 PushCycle(u32 history, bool clamped);
  // This cycle's deep clamp and those of the previous cycles of the history, when the other side
  // had none.
  static bool Persistent(u32 history, bool other_side);
  void Snap(s64& scene, s64 to);
  void StartWindow(s64 render);

  u64 m_newest_boundary = 0;
  u64 m_interval = 0;
  u64 m_seal_time = 0;
  bool m_anchored = false;
  s64 m_scene = 0;
  s64 m_last_render = 0;
  u64 m_last_display = 0;
  s64 m_pending = 0;
  s64 m_window_start = 0;
  SixthLowest m_from_start;
  SixthLowest m_to_end;
  // This seal cycle's closest sample to each end of its window.
  s64 m_cycle_from_start = NONE;
  s64 m_cycle_to_end = NONE;
  bool m_adjusted_in_window = false;
  // Per side, the recent seal cycles with a clamp deeper than SNAP_NS, and this cycle's.
  u32 m_early_cycles = 0;
  u32 m_late_cycles = 0;
  bool m_cycle_early = false;
  bool m_cycle_late = false;
  Diagnostics m_diagnostics{};
};

// The weight of a sample of scene time in the newest frame's blend window: 0 = the previous frame,
// 1 = the newest (also when the sample or the window is unknown).
float InterpolationWeight(u64 sample_ns, u64 boundary_ns, u64 interval_ns);

// On a monitor: the replays a second for [Enhancements] FrameInterpolationRate (setting: < 0 Auto,
// else a cap in Hz) on a display refreshing at display_hz (0: unknown) whose host reports
// host_hz (0: unknown). Auto is the display's rate (60 when nothing is known); a cap at or above
// the display's rate is the display's (120 on a 119.88 Hz monitor: a replay every refresh, none
// left waiting for an extra one).
double PacerRate(int setting, double display_hz, double host_hz);
}  // namespace VR::FrameInterpolation
