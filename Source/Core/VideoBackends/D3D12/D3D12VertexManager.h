// Copyright 2019 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <memory>

#include "VideoBackends/D3D12/D3D12StreamBuffer.h"
#include "VideoBackends/D3D12/DescriptorHeapManager.h"
#include "VideoCommon/VertexManagerBase.h"

namespace DX12
{
class VertexManager final : public VertexManagerBase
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

  bool SupportsFrameRetention() const override { return true; }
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

protected:
  void ResetBuffer(u32 vertex_stride) override;
  void CommitBuffer(u32 num_vertices, u32 vertex_stride, u32 num_indices, u32* out_base_vertex,
                    u32* out_base_index) override;
  void UploadUniforms() override;

  void UpdateVertexShaderConstants();
  void UpdateGeometryShaderConstants();
  void UpdatePixelShaderConstants();
  void UpdateCustomShaderConstants();

  // Allocates storage in the uniform buffer of the specified size. If this storage cannot be
  // allocated immediately, the current command buffer will be submitted and all stage's
  // constants will be re-uploaded. false will be returned in this case, otherwise true.
  bool ReserveConstantStorage();
  void UploadAllConstants();
  // The view the dynamic vertex loader reads the vertex stream buffer through.
  void CreateVertexSRV(const DescriptorHandle& handle);

  // Binds a constant buffer slot and remembers its address for GetGXConstantAddresses.
  void SetGXConstantBuffer(u32 slot, D3D12_GPU_VIRTUAL_ADDRESS address);
  std::array<u64, 4> m_gx_constant_addresses{};
  bool m_uniform_buffer_grow_failed = false;
  bool m_vertex_buffer_grow_failed = false;

  StreamBuffer m_vertex_stream_buffer;
  StreamBuffer m_index_stream_buffer;
  StreamBuffer m_uniform_stream_buffer;
  StreamBuffer m_texel_stream_buffer;
  std::array<DescriptorHandle, NUM_TEXEL_BUFFER_FORMATS> m_texel_buffer_views = {};
  DescriptorHandle m_vertex_srv = {};
};

}  // namespace DX12
