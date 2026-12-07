// Copyright 2016 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <array>
#include <memory>
#include <vector>

#include "Common/CommonTypes.h"
#include "VideoBackends/Vulkan/VulkanLoader.h"
#include "VideoCommon/VertexManagerBase.h"

namespace Vulkan
{
class StreamBuffer;

class VertexManager : public VertexManagerBase
{
public:
  VertexManager();
  ~VertexManager() override;

  bool Initialize() override;

  void UploadUtilityUniforms(const void* uniforms, u32 uniforms_size) override;
  bool UploadTexelBuffer(const void* data, u32 data_size, TexelBufferFormat format,
                         u32* out_offset) override;
  bool UploadTexelBuffer(const void* data, u32 data_size, TexelBufferFormat format, u32* out_offset,
                         const void* palette_data, u32 palette_size,
                         TexelBufferFormat palette_format, u32* out_palette_offset) override;

  // VR frame interpolation (as in the D3D12 backend). A constant block's "address" is its offset in
  // the uniform stream buffer with its size in the upper 32 bits (never 0: blocks are not empty).
  bool SupportsFrameRetention() const override;
  void PrepareFrameRetention() override;
  void MarkRetainedFrameStart() override;
  void SealRetainedFrame() override;
  void ClearRetainedFrames() override;
  std::array<u32, 3> GetRetainedBytes() const override;
  std::array<u64, 4> GetGXConstantAddresses() const override { return m_gx_constant_addresses; }
  void BindRetainedGXStreams(u32 vertex_stride) override;
  void BindRetainedConstants(u32 slot, u64 address) override;
  u64 UploadRetainedConstants(u32 slot, const void* data, u32 size) override;
  void RestoreGXConstantBindings() override;
  u64 GetLastSubmittedGPUWork() const override;
  bool IsGPUWorkDone(u64 work) override;
  // CommandBufferManager::SubmitCommandBuffer waits for the previous frame (NUM_FRAMES_IN_FLIGHT).
  bool PresentWaitsForPreviousFrame() const override { return true; }

protected:
  void ResetBuffer(u32 vertex_stride) override;
  void CommitBuffer(u32 num_vertices, u32 vertex_stride, u32 num_indices, u32* out_base_vertex,
                    u32* out_base_index) override;
  void UploadUniforms() override;

  void DestroyTexelBufferViews();

  void UpdateVertexShaderConstants();
  void UpdateGeometryShaderConstants();
  void UpdatePixelShaderConstants();

  // Allocates storage in the uniform buffer of the specified size. If this storage cannot be
  // allocated immediately, the current command buffer will be submitted and all stage's
  // constants will be re-uploaded. false will be returned in this case, otherwise true.
  bool ReserveConstantStorage();
  void UploadAllConstants();

  // Binds a GX uniform block and remembers it for GetGXConstantAddresses.
  void SetGXUniformBuffer(u32 binding, u32 offset, u32 size);
  std::array<u64, 4> m_gx_constant_addresses{};

  std::unique_ptr<StreamBuffer> m_vertex_stream_buffer;
  std::unique_ptr<StreamBuffer> m_index_stream_buffer;
  std::unique_ptr<StreamBuffer> m_uniform_stream_buffer;
  std::unique_ptr<StreamBuffer> m_texel_stream_buffer;
  std::array<VkBufferView, NUM_TEXEL_BUFFER_FORMATS> m_texel_buffer_views = {};
  u32 m_uniform_buffer_reserve_size = 0;
  bool m_uniform_buffer_grow_failed = false;
  bool m_vertex_buffer_grow_failed = false;
};
}  // namespace Vulkan
