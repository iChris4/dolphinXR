// Copyright 2026 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include "VideoCommon/VR/OpenXRUtilityTextures.h"

#ifdef ENABLE_VR

#include <cstring>

#include <imgui_impl_vulkan.h>

#include "Common/Logging/Log.h"
#include "VideoBackends/Vulkan/VulkanContext.h"

namespace VR
{
bool OpenXRUtilityTextures::Initialize(Vulkan::VulkanContext* context, u32 max_pictures)
{
  m_context = context;
  m_max_pictures = max_pictures;
  if (max_pictures == 0)
    return true;

  VkSamplerCreateInfo info{VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO};
  info.magFilter = VK_FILTER_LINEAR;
  info.minFilter = VK_FILTER_LINEAR;
  info.mipmapMode = VK_SAMPLER_MIPMAP_MODE_NEAREST;
  info.addressModeU = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
  info.addressModeV = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
  info.addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
  info.maxAnisotropy = 1.0f;
  const VkResult result = vkCreateSampler(context->GetDevice(), &info, nullptr, &m_sampler);
  if (result != VK_SUCCESS)
  {
    ERROR_LOG_FMT(OPENXR, "OpenXR utility session: vkCreateSampler failed ({})",
                  static_cast<int>(result));
    return false;
  }
  return true;
}

void OpenXRUtilityTextures::Shutdown()
{
  if (!m_context)
    return;
  EndFrame();
  for (const auto& [id, texture] : m_textures)
    Release(texture);
  m_textures.clear();
  if (m_sampler)
    vkDestroySampler(m_context->GetDevice(), m_sampler, nullptr);
  m_sampler = VK_NULL_HANDLE;
  m_context = nullptr;
}

void OpenXRUtilityTextures::EndFrame()
{
  m_command_buffer = VK_NULL_HANDLE;
  for (const Upload& upload : m_uploads)
    vmaDestroyBuffer(m_context->GetMemoryAllocator(), upload.buffer, upload.allocation);
  m_uploads.clear();
  for (const Texture& texture : m_released)
    Release(texture);
  m_released.clear();
}

ImTextureID OpenXRUtilityTextures::Create(std::span<const u8> pixels, u32 width, u32 height)
{
  const VkDeviceSize size = VkDeviceSize{width} * height * 4;
  if (!m_command_buffer || size == 0 || pixels.size() < size ||
      m_textures.size() + m_released.size() >= m_max_pictures)
  {
    return ImTextureID_Invalid;
  }
  const VkDevice device = m_context->GetDevice();
  const VmaAllocator allocator = m_context->GetMemoryAllocator();

  VkBufferCreateInfo buffer_info{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
  buffer_info.size = size;
  buffer_info.usage = VK_BUFFER_USAGE_TRANSFER_SRC_BIT;
  VmaAllocationCreateInfo buffer_allocation_info{};
  buffer_allocation_info.usage = VMA_MEMORY_USAGE_AUTO;
  buffer_allocation_info.flags =
      VMA_ALLOCATION_CREATE_HOST_ACCESS_SEQUENTIAL_WRITE_BIT | VMA_ALLOCATION_CREATE_MAPPED_BIT;
  Upload upload;
  VmaAllocationInfo mapped{};
  if (vmaCreateBuffer(allocator, &buffer_info, &buffer_allocation_info, &upload.buffer,
                      &upload.allocation, &mapped) != VK_SUCCESS)
  {
    return ImTextureID_Invalid;
  }
  m_uploads.push_back(upload);
  std::memcpy(mapped.pMappedData, pixels.data(), static_cast<size_t>(size));
  vmaFlushAllocation(allocator, upload.allocation, 0, VK_WHOLE_SIZE);

  Texture texture;
  VkImageCreateInfo image_info{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
  image_info.imageType = VK_IMAGE_TYPE_2D;
  image_info.format = VK_FORMAT_R8G8B8A8_UNORM;
  image_info.extent = {width, height, 1};
  image_info.mipLevels = 1;
  image_info.arrayLayers = 1;
  image_info.samples = VK_SAMPLE_COUNT_1_BIT;
  image_info.tiling = VK_IMAGE_TILING_OPTIMAL;
  image_info.usage = VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT;
  VmaAllocationCreateInfo image_allocation_info{};
  image_allocation_info.usage = VMA_MEMORY_USAGE_AUTO;
  if (vmaCreateImage(allocator, &image_info, &image_allocation_info, &texture.image,
                     &texture.allocation, nullptr) != VK_SUCCESS)
  {
    return ImTextureID_Invalid;
  }

  VkImageViewCreateInfo view_info{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
  view_info.image = texture.image;
  view_info.viewType = VK_IMAGE_VIEW_TYPE_2D;
  view_info.format = image_info.format;
  view_info.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
  if (vkCreateImageView(device, &view_info, nullptr, &texture.view) == VK_SUCCESS)
  {
    texture.descriptor_set = ImGui_ImplVulkan_AddTexture(m_sampler, texture.view,
                                                         VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
  }
  if (!texture.descriptor_set)
  {
    Release(texture);
    return ImTextureID_Invalid;
  }

  VkImageMemoryBarrier barrier{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
  barrier.dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
  barrier.oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
  barrier.newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
  barrier.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
  barrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
  barrier.image = texture.image;
  barrier.subresourceRange = view_info.subresourceRange;
  vkCmdPipelineBarrier(m_command_buffer, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,
                       VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, nullptr, 0, nullptr, 1, &barrier);

  VkBufferImageCopy copy{};
  copy.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
  copy.imageExtent = image_info.extent;
  vkCmdCopyBufferToImage(m_command_buffer, upload.buffer, texture.image,
                         VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &copy);

  barrier.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
  barrier.dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
  barrier.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
  barrier.newLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
  vkCmdPipelineBarrier(m_command_buffer, VK_PIPELINE_STAGE_TRANSFER_BIT,
                       VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, 0, 0, nullptr, 0, nullptr, 1,
                       &barrier);

  const ImTextureID id = (ImTextureID)texture.descriptor_set;
  m_textures.emplace(id, texture);
  return id;
}

void OpenXRUtilityTextures::Destroy(ImTextureID picture)
{
  const auto it = m_textures.find(picture);
  if (it == m_textures.end())
    return;
  m_released.push_back(it->second);
  m_textures.erase(it);
}

void OpenXRUtilityTextures::Release(const Texture& texture)
{
  if (texture.descriptor_set)
    ImGui_ImplVulkan_RemoveTexture(texture.descriptor_set);
  if (texture.view)
    vkDestroyImageView(m_context->GetDevice(), texture.view, nullptr);
  if (texture.image)
    vmaDestroyImage(m_context->GetMemoryAllocator(), texture.image, texture.allocation);
}
}  // namespace VR

#endif  // ENABLE_VR
