// Copyright 2016 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <cstddef>
#include <deque>
#include <memory>
#include <optional>
#include <utility>

#include "Common/CommonTypes.h"
#include "VideoBackends/Vulkan/Constants.h"

namespace Vulkan
{
class StreamBuffer
{
public:
  StreamBuffer(VkBufferUsageFlags usage, u32 size);
  ~StreamBuffer();

  VkBuffer GetBuffer() const { return m_buffer; }
  u8* GetHostPointer() const { return m_host_pointer; }
  u8* GetCurrentHostPointer() const { return m_host_pointer + m_current_offset; }
  u32 GetCurrentSize() const { return m_size; }
  u32 GetCurrentOffset() const { return m_current_offset; }
  bool ReserveMemory(u32 num_bytes, u32 alignment);
  void CommitMemory(u32 final_num_bytes);

  static std::unique_ptr<StreamBuffer> Create(VkBufferUsageFlags usage, u32 size);

  // Retention (VR frame interpolation), as in the D3D12 backend: keeps the data of whole game
  // frames alive after the GPU used them, so they can be drawn again. The allocator treats the
  // bytes from the start of the oldest retained frame to the current offset as still in use. A
  // frame's start is the offset of its first reservation after MarkRetentionFrameStart().
  // SealRetentionFrame() makes the frame being recorded the oldest retained one. A frame that stops
  // being retained (the previous one at a seal, or all at ClearRetention) may still be read by a
  // replay the GPU has not finished: its data stays in use until the command buffer being recorded
  // at that point completes. When an allocation cannot be satisfied without overwriting retained
  // data, the callback is called, retention is dropped and the allocation proceeds as without it.
  using RetentionLostCallback = void (*)();
  void SetRetentionLostCallback(RetentionLostCallback callback)
  {
    m_retention_lost_callback = callback;
  }
  void MarkRetentionFrameStart();
  void SealRetentionFrame();
  void ClearRetention();
  bool IsRetaining() const { return m_retained_start.has_value(); }
  // Bytes from the start of the oldest retained frame to the current offset.
  u32 GetRetainedBytes() const;

private:
  bool AllocateBuffer();
  void UpdateCurrentFencePosition();
  void UpdateGPUPosition();

  // Waits for as many fences as needed to allocate num_bytes bytes from the buffer.
  bool WaitForClearSpace(u32 num_bytes);

  // How far back from the current offset a position lies, in ring order.
  u32 DistanceBehindCurrent(u32 position) const;
  // The GPU position as the allocator sees it, once the GPU has completed the given fence: the
  // real one, or the start of retained data or of data being released, when that lies further
  // behind the current offset.
  u32 EffectiveGPUPosition(u32 gpu_position, u64 completed_fence) const;
  // Data stops being retained: it stays in use until the current command buffer completes.
  void ReleaseRetainedStart();
  void PollReleasing();
  // The current offset is about to move to new_offset (an allocation wraps to the start of the
  // buffer): markers that sat at the old offset with no data behind them move along.
  void OnOffsetJump(u32 old_offset, u32 new_offset);
  // Records the frame start once the first reservation after MarkRetentionFrameStart succeeded.
  void OnReserved();
  bool TryReserveWithoutWait(u32 required_bytes, u32 alignment, u32 num_bytes);
  // Whether an allocation fits once the GPU has consumed everything but the retained data.
  bool FitsBesideRetainedData(u32 required_bytes) const;

  VkBufferUsageFlags m_usage;
  u32 m_size;
  u32 m_current_offset = 0;
  u32 m_current_gpu_position = 0;
  u32 m_last_allocation_size = 0;

  VkBuffer m_buffer = VK_NULL_HANDLE;
  VmaAllocation m_alloc = VK_NULL_HANDLE;
  u8* m_host_pointer = nullptr;

  // List of fences and the corresponding positions in the buffer
  std::deque<std::pair<u64, u32>> m_tracked_fences;

  std::optional<u32> m_retained_start;
  std::optional<u32> m_frame_start;
  bool m_frame_start_pending = false;
  std::optional<u32> m_releasing_start;
  u64 m_releasing_fence = 0;
  RetentionLostCallback m_retention_lost_callback = nullptr;
};

}  // namespace Vulkan
