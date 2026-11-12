/* SPDX-License-Identifier: MIT */
#pragma once
#include <vulkan/vulkan.h>
/* Publish compute storage writes to the host domain before the fence is
 * signaled. HOST_COHERENT does not replace this device-to-host dependency. */
static inline void pearl_compute_host_read_barrier(PFN_vkCmdPipelineBarrier barrier,
                                                  VkCommandBuffer command)
{
    const VkMemoryBarrier memory = {
        .sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER,
        .srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT,
        .dstAccessMask = VK_ACCESS_HOST_READ_BIT,
    };
    barrier(command, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
            VK_PIPELINE_STAGE_HOST_BIT, 0, 1, &memory, 0, NULL, 0, NULL);
}
