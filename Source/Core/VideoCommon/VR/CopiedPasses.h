// Copyright 2026 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

// Passes a game renders only to copy them to a texture it maps onto its scene: a shadow map
// (Wario World draws its shadow casters orthographically into a 512x384 band of the EFB and
// copies the band's depth; Luigi's Mansion draws its casters from the light over the whole frame
// and copies the depth), or a mirror's reflection (Luigi's Mansion's foyer mirror, rendered in a
// 140x200 pane and copied). Drawn with the head's pose in VR, such a pass bakes the head into the
// texture: the shadows and the reflection move with the head. With DetectRenderTargets, the draws
// of such a pass are drawn natively (VertexManagerBase), as the game drew them.
//
// - A pass is the draws between two copies of the EFB (to a texture or to the XFB).
// - A copy to a texture is mapped when a perspective draw samples it whose key (projection and
//   viewport) is not among the keys of the pass that made it. Only depth copies and copies of a
//   pane smaller than the displayed frame count: a copy of the whole frame is a post effect, a
//   frozen frame or a refraction, and the camera's own draws are in it.
// - A key all of whose passes in a frame end with a mapped copy is a copied pass's key: its draws
//   are drawn natively in the frames after. The camera of the scene also draws in the pass that
//   the XFB copy (or a copy of the whole frame) ends, so its key never qualifies.
// - A copy is sampled in the frame that makes it, or in the next one (Luigi's Mansion samples its
//   pane's copy one frame later): a mapped copy address stays mapped while the game uses it.
//
// Video thread only (FIFO order), like VRFrameRegion.

#pragma once

#include <string>

#include "Common/CommonTypes.h"

namespace VR::CopiedPasses
{
// The key of the draw being flushed: its projection (type and raw values) and its viewport.
u64 GetCurrentDrawKey();

// Records the draw being flushed, with its key (DetectRenderTargets).
void OnDraw(u64 key);
// The draw being flushed samples the EFB copy at this address (after OnDraw).
void OnSampleCopy(u64 key, bool perspective, u32 address);
// An EFB copy to a texture at this address; `depth`: a copy of the depth. The source rectangle is
// in EFB pixels, right and bottom exclusive.
void OnTextureCopy(u32 address, bool depth, int left, int top, int right, int bottom);
// An EFB copy to the XFB: the displayed frame's rectangle.
void OnXFBCopy(int left, int top, int right, int bottom);
// After each presented frame: the keys of the frame's copied passes become the active ones.
void OnFrameEnd();

// Whether this key is a copied pass's (active from the frames before).
bool IsCopiedPassKey(u64 key);
// The active keys, described (projection and viewport), for the log and the agent.
std::string DescribeActive();

// A new game.
void Reset();
}  // namespace VR::CopiedPasses
