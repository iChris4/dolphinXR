// Copyright 2008 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <span>

#include "Common/CommonTypes.h"
#include "VideoCommon/ConstantManager.h"

class PointerWrap;

// The non-API dependent parts.
class PixelShaderManager final
{
public:
  void Init();
  void Dirty();
  void DoState(PointerWrap& p);

  void SetConstants();  // sets pixel shader constants

  // constant management
  // Some of these functions grab the constant values from global state,
  // so make sure to call them after memory is committed
  void SetTevColor(int index, int component, s32 value);
  void SetTevKonstColor(int index, int component, s32 value);
  void SetTevOrder(int index, u32 order);
  void SetTevKSel(int index, u32 ksel);
  void SetTevCombiner(int index, int alpha, u32 combiner);
  void SetAlpha();
  void SetAlphaTestChanged();
  void SetDestAlphaChanged();
  void SetTexDims(int texmapid, u32 width, u32 height);
  void SetSamplerState(int texmapid, u32 tm0, u32 tm1);
  void SetZTextureBias();
  void SetViewportChanged();
  void SetEfbScaleChanged(float scalex, float scaley);
  void SetZSlope(float dfdx, float dfdy, float f0);
  void SetIndMatrixChanged(int matrixidx);
  void SetTevIndirectChanged();
  void SetZTextureTypeChanged();
  void SetZTextureOpChanged();
  void SetIndTexScaleChanged(bool high);
  void SetTexCoordChanged(u8 texmapid);
  void SetFogColorChanged();
  void SetFogParamChanged();
  void SetFogRangeAdjustChanged();
  void SetGenModeChanged();
  void SetZModeControl();
  void SetBlendModeChanged();
  void SetBoundingBoxActive(bool active);
  // VR passthrough coverage for the next draw: 1.0 = opaque coverage,
  // a Passthrough element override's opacity otherwise.
  void SetVRPassthroughAlpha(float alpha);
  float GetVRPassthroughAlpha() const { return constants.vr_passthrough_alpha; }
  // Exact virtual-screen depth export: mirrors the host viewport depth range programmed by
  // BPFunctions::SetScissorAndViewport so the PS can reproduce the fixed-function transform.
  void SetVRScreenDepthRange(float near_depth, float far_depth);
  // Draw-ID pass (VR::AgentCapture): the index of the draw being rendered.
  void SetVRDrawId(u32 id);
  // Sky as Passthrough: each eye's horizon line in framebuffer pixels (.w 1), or none.
  void SetVRSkyHorizon(const std::array<float4, 2>& lines);
  void ClearVRSkyHorizon();
  // Sky as Passthrough: whether the draw is a 2D tint over the whole frame (vr_coverage_tint).
  void SetVRCoverageTint(bool tint);
  // The host viewport BPFunctions::SetScissorAndViewport set last (x, y, width, height in
  // framebuffer pixels): the CPU maps the horizon from clip space to pixels with it.
  void SetVRViewport(float x, float y, float width, float height);
  const std::array<float, 4>& GetVRViewport() const { return m_vr_viewport; }

  PixelShaderConstants constants{};
  std::array<float, 4> m_vr_viewport{};
  bool dirty = false;

  // Constants for custom shaders
  std::span<u8> custom_constants;
  bool custom_constants_dirty = false;

private:
  bool m_fog_range_adjusted_changed = false;
  bool m_viewport_changed = false;
  bool m_indirect_dirty = false;
  bool m_dest_alpha_dirty = false;
};
