// Copyright 2026 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#ifdef ENABLE_VR

// VulkanLoader.h must come first -- it defines the platform Vulkan types and VK_NO_PROTOTYPES.
#include "VideoBackends/Vulkan/VulkanLoader.h"

#include <unordered_map>
#include <vector>

#include "VideoCommon/VR/OpenXRUtilityPage.h"

namespace Vulkan
{
class VulkanContext;
}

namespace VR
{
// The pictures of an OpenXRUtilitySession's page: Vulkan images the ImGui renderer samples. Used on
// the session's thread, which waits for each frame's commands before it starts the next frame.
class OpenXRUtilityTextures final : public OpenXRUtilityPictures
{
public:
  // How many descriptor sets of ImGui's pool a picture takes.
  static constexpr u32 DESCRIPTORS_PER_PICTURE = 1;

  // Once the ImGui renderer is initialized. `max_pictures` have to fit into its descriptor pool.
  bool Initialize(Vulkan::VulkanContext* context, u32 max_pictures);
  // Before the ImGui renderer shuts down, and once the GPU is idle.
  void Shutdown();

  // Uploads are recorded into the frame's command buffer, before its render pass.
  void BeginFrame(VkCommandBuffer command_buffer) { m_command_buffer = command_buffer; }
  // Once the GPU finished the frame's commands.
  void EndFrame();

  ImTextureID Create(std::span<const u8> pixels, u32 width, u32 height) override;
  void Destroy(ImTextureID picture) override;

private:
  struct Texture
  {
    VkImage image = VK_NULL_HANDLE;
    VmaAllocation allocation = VK_NULL_HANDLE;
    VkImageView view = VK_NULL_HANDLE;
    VkDescriptorSet descriptor_set = VK_NULL_HANDLE;
  };
  struct Upload
  {
    VkBuffer buffer = VK_NULL_HANDLE;
    VmaAllocation allocation = VK_NULL_HANDLE;
  };

  void Release(const Texture& texture);

  Vulkan::VulkanContext* m_context = nullptr;
  u32 m_max_pictures = 0;
  VkSampler m_sampler = VK_NULL_HANDLE;
  VkCommandBuffer m_command_buffer = VK_NULL_HANDLE;
  std::unordered_map<ImTextureID, Texture> m_textures;
  // Used by the frame being recorded: released once the GPU finished it.
  std::vector<Texture> m_released;
  std::vector<Upload> m_uploads;
};
}  // namespace VR

#endif  // ENABLE_VR
