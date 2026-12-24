/*
 *  Libretro 3DEngine
 *  Copyright (C) 2013-2014 - Hans-Kristian Arntzen
 *  Copyright (C) 2013-2014 - Daniel De Matteis
 *
 *  Libretro 3DEngine is free software: you can redistribute it and/or modify it under the terms
 *  of the GNU General Public License as published by the Free Software Found-
 *  ation, either version 3 of the License, or (at your option) any later version.
 *
 *  Libretro 3DEngine is distributed in the hope that it will be useful, but WITHOUT ANY WARRANTY;
 *  without even the implied warranty of MERCHANTABILITY or FITNESS FOR A PARTICULAR
 *  PURPOSE.  See the GNU General Public License for more details.
 *
 *  You should have received a copy of the GNU General Public License along with Libretro 3DEngine.
 *  If not, see <http://www.gnu.org/licenses/>.
 */

#include "renderer.h"

#ifdef HAVE_VULKAN

#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#include <retro_miscellaneous.h>
#include <vulkan/vulkan_symbol_wrapper.h>
#include <libretro_vulkan.h>

#include "math3d.h"
#include "shaders/mesh_spirv.h"
#include "../program.h"

#define VKR_COLOR_FORMAT VK_FORMAT_R8G8B8A8_UNORM
#define VKR_UNDEF32      ((uint32_t)-1)
#define VKR_MAX_SLOTS    16
#define VKR_WAIT_FOREVER ((uint64_t)-1)

struct vkr_buffer
{
   VkBuffer buf;
   VkDeviceMemory mem;
   uint8_t *map;          /* NULL where the CPU cannot reach it */
};

struct vkr_texture
{
   VkImage image;
   VkImageView view;
   struct vkr_buffer staging;
   VkDeviceSize offset;   /* in the memory of all of them */
   unsigned width;
   unsigned height;
   unsigned mips;
};

struct vkr_part
{
   VkDescriptorSet set;
   uint32_t first;
   uint32_t count;
   uint32_t first_instance;
   uint32_t num_instances;
   bool blend;
};

/* One per sync index of the frontend. The image is only touched again
 * after wait_sync_index() returned for that index: the frontend may be
 * reading it until then. */
struct vkr_slot
{
   VkImage color;
   VkDeviceMemory color_mem;
   VkImageView color_view;
   VkFramebuffer fb;
   VkCommandPool pool;
   VkCommandBuffer cmd;
   VkFence fence;
   unsigned width;
   unsigned height;
   struct retro_vulkan_image desc; /* must outlive video_cb() */
};

static struct
{
   const struct retro_hw_render_interface_vulkan *iface;
   VkDevice dev;
   VkQueue queue;
   VkPhysicalDeviceMemoryProperties mem_props;
   bool inited;
   bool mipmaps;

   VkFormat depth_format;
   VkRenderPass render_pass;
   VkDescriptorSetLayout frame_layout;
   VkDescriptorSetLayout part_layout;
   VkPipelineLayout pipe_layout;
   VkPipeline pipelines[RENDER_MODE_COUNT * 2]; /* then blended ones */
   VkSampler sampler;
   VkSampler sampler_nearest;

   /* struct render_lighting of every pass of every slot */
   VkDescriptorPool frame_pool;
   VkDescriptorSet frame_set;
   struct vkr_buffer lighting;
   VkDeviceSize lighting_stride;

   /* Shared: frames follow one another on the queue. */
   VkImage depth;
   VkDeviceMemory depth_mem;
   VkImageView depth_view;
   unsigned depth_width;
   unsigned depth_height;

   struct vkr_slot slots[VKR_MAX_SLOTS];
   unsigned num_slots;
   uint32_t slot_mask;

   /* The scene's upload, until the GPU is through with it */
   VkCommandPool upload_pool;
   VkCommandBuffer upload_cmd;
   VkFence upload_fence;
   bool uploading;

   /* The scene */
   struct vkr_buffer vertices;
   struct vkr_buffer vertices_staging;
   VkDeviceSize vertices_size;
   VkDeviceSize instances;      /* where in vertices */
   struct vkr_buffer materials;
   VkDescriptorPool part_pool;
   struct vkr_texture *textures; /* the last one is plain white */
   VkDeviceMemory textures_mem;
   unsigned num_textures;
   struct vkr_part *parts;
   unsigned num_parts;
   bool nearest;          /* obj_scene.nearest */
} vkr;

static void vkr_log(enum retro_log_level level, const char *msg)
{
   if (log_cb)
      log_cb(level, "[Vulkan] %s\n", msg);
}

/* ---- memory --------------------------------------------------------- */

static uint32_t vkr_memory_type(uint32_t type_bits,
      VkMemoryPropertyFlags props)
{
   uint32_t i;
   for (i = 0; i < vkr.mem_props.memoryTypeCount; i++)
      if (     (type_bits & (1u << i))
            && (vkr.mem_props.memoryTypes[i].propertyFlags & props) == props)
         return i;
   return VKR_UNDEF32;
}

/* Memory that is prefer and require at once if there is any left, or
 * else just require. */
static bool vkr_alloc(const VkMemoryRequirements *req,
      VkMemoryPropertyFlags require, VkMemoryPropertyFlags prefer,
      VkDeviceMemory *mem)
{
   unsigned i;
   VkMemoryAllocateInfo info;

   memset(&info, 0, sizeof(info));
   info.sType          = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
   info.allocationSize = req->size;

   for (i = prefer ? 0 : 1; i < 2; i++)
   {
      info.memoryTypeIndex = vkr_memory_type(req->memoryTypeBits,
            i ? require : (require | prefer));
      if (     info.memoryTypeIndex != VKR_UNDEF32
            && vkAllocateMemory(vkr.dev, &info, NULL, mem) == VK_SUCCESS)
         return true;
   }
   *mem = VK_NULL_HANDLE;
   return false;
}

static void vkr_buffer_free(struct vkr_buffer *buffer)
{
   if (buffer->buf)
      vkDestroyBuffer(vkr.dev, buffer->buf, NULL);
   /* Unmaps it as well */
   if (buffer->mem)
      vkFreeMemory(vkr.dev, buffer->mem, NULL);
   memset(buffer, 0, sizeof(*buffer));
}

static bool vkr_buffer_new(struct vkr_buffer *out, VkDeviceSize size,
      VkBufferUsageFlags usage, VkMemoryPropertyFlags require,
      VkMemoryPropertyFlags prefer)
{
   VkBufferCreateInfo info;
   VkMemoryRequirements req;
   void *map = NULL;

   memset(out, 0, sizeof(*out));
   memset(&info, 0, sizeof(info));
   info.sType       = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO;
   info.size        = size;
   info.usage       = usage;
   info.sharingMode = VK_SHARING_MODE_EXCLUSIVE;

   if (vkCreateBuffer(vkr.dev, &info, NULL, &out->buf) != VK_SUCCESS)
   {
      out->buf = VK_NULL_HANDLE;
      return false;
   }
   vkGetBufferMemoryRequirements(vkr.dev, out->buf, &req);
   if (     !vkr_alloc(&req, require, prefer, &out->mem)
         || vkBindBufferMemory(vkr.dev, out->buf, out->mem, 0) != VK_SUCCESS)
   {
      vkr_buffer_free(out);
      return false;
   }
   if (require & VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT)
   {
      if (vkMapMemory(vkr.dev, out->mem, 0, VK_WHOLE_SIZE, 0, &map)
            != VK_SUCCESS)
      {
         vkr_buffer_free(out);
         return false;
      }
      out->map = (uint8_t*)map;
   }
   return true;
}

#define VKR_HOST_MEMORY (VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT \
      | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT)

static VkImage vkr_image_new(unsigned width, unsigned height, unsigned mips,
      VkFormat format, VkImageUsageFlags usage, VkImageCreateFlags flags)
{
   VkImage image = VK_NULL_HANDLE;
   VkImageCreateInfo info;

   memset(&info, 0, sizeof(info));
   info.sType         = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO;
   info.flags         = flags;
   info.imageType     = VK_IMAGE_TYPE_2D;
   info.format        = format;
   info.extent.width  = width;
   info.extent.height = height;
   info.extent.depth  = 1;
   info.mipLevels     = mips;
   info.arrayLayers   = 1;
   info.samples       = VK_SAMPLE_COUNT_1_BIT;
   info.tiling        = VK_IMAGE_TILING_OPTIMAL;
   info.usage         = usage;
   info.sharingMode   = VK_SHARING_MODE_EXCLUSIVE;
   info.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;

   if (vkCreateImage(vkr.dev, &info, NULL, &image) != VK_SUCCESS)
      return VK_NULL_HANDLE;
   return image;
}

/* Memory of its own for an image */
static bool vkr_image_alloc(VkImage image, VkMemoryPropertyFlags prefer,
      VkDeviceMemory *mem)
{
   VkMemoryRequirements req;
   vkGetImageMemoryRequirements(vkr.dev, image, &req);
   return vkr_alloc(&req, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, prefer, mem)
      && vkBindImageMemory(vkr.dev, image, *mem, 0) == VK_SUCCESS;
}

static bool vkr_view_new(VkImageViewCreateInfo *info, VkImage image,
      VkFormat format, VkImageAspectFlags aspect, unsigned mips,
      VkImageView *view)
{
   memset(info, 0, sizeof(*info));
   info->sType                       = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO;
   info->image                       = image;
   info->viewType                    = VK_IMAGE_VIEW_TYPE_2D;
   info->format                      = format;
   info->components.r                = VK_COMPONENT_SWIZZLE_R;
   info->components.g                = VK_COMPONENT_SWIZZLE_G;
   info->components.b                = VK_COMPONENT_SWIZZLE_B;
   info->components.a                = VK_COMPONENT_SWIZZLE_A;
   info->subresourceRange.aspectMask = aspect;
   info->subresourceRange.levelCount = mips;
   info->subresourceRange.layerCount = 1;
   if (vkCreateImageView(vkr.dev, info, NULL, view) != VK_SUCCESS)
   {
      *view = VK_NULL_HANDLE;
      return false;
   }
   return true;
}

/* ---- waiting -------------------------------------------------------- */

/* For our own submissions only, and only where something they use is
 * about to go: a new scene, a new size, the end. */
static void vkr_wait_frames(void)
{
   unsigned i;
   for (i = 0; i < vkr.num_slots; i++)
      if (vkr.slots[i].fence)
         vkWaitForFences(vkr.dev, 1, &vkr.slots[i].fence, VK_TRUE,
               VKR_WAIT_FOREVER);
}

/* Lets go of what the upload was made from. Without wait, only if the GPU
 * is through with it. */
static void vkr_finish_upload(bool wait)
{
   unsigned i;

   if (vkr.uploading)
   {
      if (wait)
         vkWaitForFences(vkr.dev, 1, &vkr.upload_fence, VK_TRUE,
               VKR_WAIT_FOREVER);
      else if (vkGetFenceStatus(vkr.dev, vkr.upload_fence) != VK_SUCCESS)
         return;
      vkr.uploading = false;
   }
   vkr_buffer_free(&vkr.vertices_staging);
   for (i = 0; i < vkr.num_textures; i++)
      vkr_buffer_free(&vkr.textures[i].staging);
}

/* The frontend shares the queue: every submit is locked. */
static bool vkr_submit(VkCommandBuffer cmd, VkFence fence)
{
   VkSubmitInfo info;
   VkResult res;

   memset(&info, 0, sizeof(info));
   info.sType              = VK_STRUCTURE_TYPE_SUBMIT_INFO;
   info.commandBufferCount = 1;
   info.pCommandBuffers    = &cmd;

   vkResetFences(vkr.dev, 1, &fence);
   vkr.iface->lock_queue(vkr.iface->handle);
   res = vkQueueSubmit(vkr.queue, 1, &info, fence);
   /* Nothing will signal the fence then, and it is waited for. */
   if (res != VK_SUCCESS)
      vkQueueSubmit(vkr.queue, 0, NULL, fence);
   vkr.iface->unlock_queue(vkr.iface->handle);
   return res == VK_SUCCESS;
}

static void vkr_begin_commands(VkCommandPool pool, VkCommandBuffer cmd)
{
   VkCommandBufferBeginInfo info;
   vkResetCommandPool(vkr.dev, pool, 0);
   memset(&info, 0, sizeof(info));
   info.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
   info.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
   vkBeginCommandBuffer(cmd, &info);
}

static bool vkr_commands_new(VkCommandPool *pool, VkCommandBuffer *cmd,
      VkFence *fence)
{
   VkCommandPoolCreateInfo pool_info;
   VkCommandBufferAllocateInfo cmd_info;
   VkFenceCreateInfo fence_info;

   memset(&pool_info, 0, sizeof(pool_info));
   pool_info.sType            = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO;
   pool_info.flags            = VK_COMMAND_POOL_CREATE_TRANSIENT_BIT;
   /* Despite its name this is the queue's family. */
   pool_info.queueFamilyIndex = vkr.iface->queue_index;
   if (vkCreateCommandPool(vkr.dev, &pool_info, NULL, pool) != VK_SUCCESS)
      return false;

   memset(&cmd_info, 0, sizeof(cmd_info));
   cmd_info.sType              = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO;
   cmd_info.commandPool        = *pool;
   cmd_info.level              = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
   cmd_info.commandBufferCount = 1;
   if (vkAllocateCommandBuffers(vkr.dev, &cmd_info, cmd) != VK_SUCCESS)
      return false;

   memset(&fence_info, 0, sizeof(fence_info));
   fence_info.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO;
   fence_info.flags = VK_FENCE_CREATE_SIGNALED_BIT;
   return vkCreateFence(vkr.dev, &fence_info, NULL, fence) == VK_SUCCESS;
}

/* ---- render targets ------------------------------------------------- */

static void vkr_slot_free_target(struct vkr_slot *slot)
{
   if (slot->fb)
      vkDestroyFramebuffer(vkr.dev, slot->fb, NULL);
   if (slot->color_view)
      vkDestroyImageView(vkr.dev, slot->color_view, NULL);
   if (slot->color)
      vkDestroyImage(vkr.dev, slot->color, NULL);
   if (slot->color_mem)
      vkFreeMemory(vkr.dev, slot->color_mem, NULL);
   slot->fb         = VK_NULL_HANDLE;
   slot->color_view = VK_NULL_HANDLE;
   slot->color      = VK_NULL_HANDLE;
   slot->color_mem  = VK_NULL_HANDLE;
   slot->width      = 0;
   slot->height     = 0;
}

static void vkr_free_depth(void)
{
   if (vkr.depth_view)
      vkDestroyImageView(vkr.dev, vkr.depth_view, NULL);
   if (vkr.depth)
      vkDestroyImage(vkr.dev, vkr.depth, NULL);
   if (vkr.depth_mem)
      vkFreeMemory(vkr.dev, vkr.depth_mem, NULL);
   vkr.depth_view   = VK_NULL_HANDLE;
   vkr.depth        = VK_NULL_HANDLE;
   vkr.depth_mem    = VK_NULL_HANDLE;
   vkr.depth_width  = 0;
   vkr.depth_height = 0;
}

static bool vkr_ensure_depth(unsigned width, unsigned height)
{
   unsigned i;
   VkImageViewCreateInfo view;
   VkImageAspectFlags aspect = VK_IMAGE_ASPECT_DEPTH_BIT;

   if (vkr.depth_width == width && vkr.depth_height == height)
      return true;

   vkr_wait_frames();
   /* They have the depth buffer in them. The color images stay, the
    * frontend may be reading those. */
   for (i = 0; i < vkr.num_slots; i++)
   {
      if (vkr.slots[i].fb)
         vkDestroyFramebuffer(vkr.dev, vkr.slots[i].fb, NULL);
      vkr.slots[i].fb = VK_NULL_HANDLE;
   }
   vkr_free_depth();

   if (vkr.depth_format == VK_FORMAT_D24_UNORM_S8_UINT)
      aspect |= VK_IMAGE_ASPECT_STENCIL_BIT;

   /* Never stored: a tiled GPU need not back it with memory at all. */
   vkr.depth = vkr_image_new(width, height, 1, vkr.depth_format,
         VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT
         | VK_IMAGE_USAGE_TRANSIENT_ATTACHMENT_BIT, 0);
   if (     !vkr.depth
         || !vkr_image_alloc(vkr.depth,
               VK_MEMORY_PROPERTY_LAZILY_ALLOCATED_BIT, &vkr.depth_mem)
         || !vkr_view_new(&view, vkr.depth, vkr.depth_format, aspect, 1,
               &vkr.depth_view))
   {
      vkr_free_depth();
      return false;
   }
   vkr.depth_width  = width;
   vkr.depth_height = height;
   return true;
}

/* The slot is ours again by now. */
static bool vkr_slot_ensure_target(struct vkr_slot *slot,
      unsigned width, unsigned height)
{
   VkFramebufferCreateInfo info;
   VkImageView attachments[2];

   if (!vkr_ensure_depth(width, height))
      return false;

   if (slot->width != width || slot->height != height)
   {
      vkr_slot_free_target(slot);

      /* MUTABLE_FORMAT: the frontend may view it as sRGB. */
      slot->color = vkr_image_new(width, height, 1, VKR_COLOR_FORMAT,
            VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT
            | VK_IMAGE_USAGE_TRANSFER_SRC_BIT,
            VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT);
      if (     !slot->color
            || !vkr_image_alloc(slot->color, 0, &slot->color_mem)
            || !vkr_view_new(&slot->desc.create_info, slot->color,
                  VKR_COLOR_FORMAT, VK_IMAGE_ASPECT_COLOR_BIT, 1,
                  &slot->color_view))
      {
         vkr_slot_free_target(slot);
         return false;
      }
      slot->desc.image_view   = slot->color_view;
      slot->desc.image_layout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
      slot->width             = width;
      slot->height            = height;
   }

   if (slot->fb)
      return true;

   attachments[0] = slot->color_view;
   attachments[1] = vkr.depth_view;
   memset(&info, 0, sizeof(info));
   info.sType           = VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO;
   info.renderPass      = vkr.render_pass;
   info.attachmentCount = 2;
   info.pAttachments    = attachments;
   info.width           = width;
   info.height          = height;
   info.layers          = 1;
   if (vkCreateFramebuffer(vkr.dev, &info, NULL, &slot->fb) != VK_SUCCESS)
   {
      slot->fb = VK_NULL_HANDLE;
      return false;
   }
   return true;
}

static void vkr_free_slots(void)
{
   unsigned i;
   vkr_wait_frames();
   for (i = 0; i < vkr.num_slots; i++)
   {
      struct vkr_slot *slot = &vkr.slots[i];
      vkr_slot_free_target(slot);
      if (slot->fence)
         vkDestroyFence(vkr.dev, slot->fence, NULL);
      if (slot->pool)
         vkDestroyCommandPool(vkr.dev, slot->pool, NULL);
   }
   memset(vkr.slots, 0, sizeof(vkr.slots));
   vkr.num_slots = 0;
   vkr.slot_mask = 0;
}

static bool vkr_ensure_slots(uint32_t mask)
{
   unsigned i;
   unsigned count = 0;

   if (vkr.num_slots && vkr.slot_mask == mask)
      return true;

   /* The device is idle when the mask changes. */
   vkr_free_slots();
   while (count < 32 && (mask >> count))
      count++;
   if (!count || count > VKR_MAX_SLOTS)
   {
      vkr_log(RETRO_LOG_ERROR, "Unsupported sync index mask.");
      return false;
   }
   vkr.num_slots = count;
   for (i = 0; i < count; i++)
   {
      struct vkr_slot *slot = &vkr.slots[i];
      if (!vkr_commands_new(&slot->pool, &slot->cmd, &slot->fence))
      {
         vkr_free_slots();
         return false;
      }
   }
   vkr.slot_mask = mask;
   return true;
}

/* ---- what never changes --------------------------------------------- */

static VkShaderModule vkr_shader_new(const uint32_t *code, size_t size)
{
   VkShaderModule module = VK_NULL_HANDLE;
   VkShaderModuleCreateInfo info;
   memset(&info, 0, sizeof(info));
   info.sType    = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO;
   info.codeSize = size;
   info.pCode    = code;
   if (vkCreateShaderModule(vkr.dev, &info, NULL, &module) != VK_SUCCESS)
      return VK_NULL_HANDLE;
   return module;
}

static bool vkr_init_pipelines(void)
{
   unsigned i;
   VkShaderModule vert, frag;
   VkPipelineShaderStageCreateInfo stages[RENDER_MODE_COUNT][2];
   VkSpecializationMapEntry spec_entry;
   VkSpecializationInfo spec[RENDER_MODE_COUNT];
   int32_t modes[RENDER_MODE_COUNT];
   VkVertexInputBindingDescription bindings[2];
   VkVertexInputAttributeDescription attribs[4];
   VkPipelineVertexInputStateCreateInfo input;
   VkPipelineInputAssemblyStateCreateInfo assembly;
   VkPipelineViewportStateCreateInfo viewport;
   VkPipelineRasterizationStateCreateInfo raster;
   VkPipelineMultisampleStateCreateInfo multisample;
   VkPipelineDepthStencilStateCreateInfo depth;
   VkPipelineColorBlendAttachmentState blend_attachments[2];
   VkPipelineColorBlendStateCreateInfo blend[2];
   VkDynamicState dynamics[2];
   VkPipelineDynamicStateCreateInfo dynamic;
   VkGraphicsPipelineCreateInfo info[RENDER_MODE_COUNT * 2];
   VkResult res = VK_ERROR_INITIALIZATION_FAILED;

   vert = vkr_shader_new(mesh_vert_spirv, sizeof(mesh_vert_spirv));
   frag = vkr_shader_new(mesh_frag_spirv, sizeof(mesh_frag_spirv));

   memset(bindings, 0, sizeof(bindings));
   bindings[0].stride    = sizeof(struct obj_vertex);
   bindings[0].inputRate = VK_VERTEX_INPUT_RATE_VERTEX;
   bindings[1].binding   = 1;
   bindings[1].stride    = sizeof(vec3_t);
   bindings[1].inputRate = VK_VERTEX_INPUT_RATE_INSTANCE;

   memset(attribs, 0, sizeof(attribs));
   attribs[0].location = 0;
   attribs[0].format   = VK_FORMAT_R32G32B32_SFLOAT;
   attribs[0].offset   = offsetof(struct obj_vertex, vert);
   attribs[1].location = 1;
   attribs[1].format   = VK_FORMAT_R32G32B32_SFLOAT;
   attribs[1].offset   = offsetof(struct obj_vertex, normal);
   attribs[2].location = 2;
   attribs[2].format   = VK_FORMAT_R32G32_SFLOAT;
   attribs[2].offset   = offsetof(struct obj_vertex, tex);
   attribs[3].location = 3;
   attribs[3].binding  = 1;
   attribs[3].format   = VK_FORMAT_R32G32B32_SFLOAT;

   memset(&input, 0, sizeof(input));
   input.sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO;
   input.vertexBindingDescriptionCount   = 2;
   input.pVertexBindingDescriptions      = bindings;
   input.vertexAttributeDescriptionCount = 4;
   input.pVertexAttributeDescriptions    = attribs;

   memset(&assembly, 0, sizeof(assembly));
   assembly.sType    =
      VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO;
   assembly.topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;

   memset(&viewport, 0, sizeof(viewport));
   viewport.sType         = VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO;
   viewport.viewportCount = 1;
   viewport.scissorCount  = 1;

   memset(&raster, 0, sizeof(raster));
   raster.sType       =
      VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO;
   raster.polygonMode = VK_POLYGON_MODE_FILL;
   raster.cullMode    = VK_CULL_MODE_BACK_BIT;
   raster.frontFace   = VK_FRONT_FACE_COUNTER_CLOCKWISE;
   raster.lineWidth   = 1.0f;

   memset(&multisample, 0, sizeof(multisample));
   multisample.sType                =
      VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO;
   multisample.rasterizationSamples = VK_SAMPLE_COUNT_1_BIT;

   memset(&depth, 0, sizeof(depth));
   depth.sType            =
      VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO;
   depth.depthTestEnable  = VK_TRUE;
   depth.depthWriteEnable = VK_TRUE;
   depth.depthCompareOp   = VK_COMPARE_OP_LESS;

   memset(blend_attachments, 0, sizeof(blend_attachments));
   memset(blend, 0, sizeof(blend));
   for (i = 0; i < 2; i++)
   {
      blend_attachments[i].colorWriteMask =
           VK_COLOR_COMPONENT_R_BIT | VK_COLOR_COMPONENT_G_BIT
         | VK_COLOR_COMPONENT_B_BIT | VK_COLOR_COMPONENT_A_BIT;
      blend[i].sType           =
         VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO;
      blend[i].attachmentCount = 1;
      blend[i].pAttachments    = &blend_attachments[i];
   }
   blend_attachments[1].blendEnable         = VK_TRUE;
   blend_attachments[1].srcColorBlendFactor = VK_BLEND_FACTOR_SRC_ALPHA;
   blend_attachments[1].dstColorBlendFactor =
      VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA;
   blend_attachments[1].colorBlendOp        = VK_BLEND_OP_ADD;
   blend_attachments[1].srcAlphaBlendFactor = VK_BLEND_FACTOR_ONE;
   blend_attachments[1].dstAlphaBlendFactor =
      VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA;
   blend_attachments[1].alphaBlendOp        = VK_BLEND_OP_ADD;

   dynamics[0] = VK_DYNAMIC_STATE_VIEWPORT;
   dynamics[1] = VK_DYNAMIC_STATE_SCISSOR;
   memset(&dynamic, 0, sizeof(dynamic));
   dynamic.sType             = VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO;
   dynamic.dynamicStateCount = 2;
   dynamic.pDynamicStates    = dynamics;

   spec_entry.constantID = 0;
   spec_entry.offset     = 0;
   spec_entry.size       = sizeof(modes[0]);

   memset(stages, 0, sizeof(stages));
   memset(info, 0, sizeof(info));
   for (i = 0; i < RENDER_MODE_COUNT; i++)
   {
      modes[i]              = (int32_t)i;
      spec[i].mapEntryCount = 1;
      spec[i].pMapEntries   = &spec_entry;
      spec[i].dataSize      = sizeof(modes[i]);
      spec[i].pData         = &modes[i];

      stages[i][0].sType  = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
      stages[i][0].stage  = VK_SHADER_STAGE_VERTEX_BIT;
      stages[i][0].module = vert;
      stages[i][0].pName  = "main";
      stages[i][1].sType  = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
      stages[i][1].stage  = VK_SHADER_STAGE_FRAGMENT_BIT;
      stages[i][1].module = frag;
      stages[i][1].pName  = "main";
      stages[i][1].pSpecializationInfo = &spec[i];

      info[i].sType               = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO;
      info[i].stageCount          = 2;
      info[i].pStages             = stages[i];
      info[i].pVertexInputState   = &input;
      info[i].pInputAssemblyState = &assembly;
      info[i].pViewportState      = &viewport;
      info[i].pRasterizationState = &raster;
      info[i].pMultisampleState   = &multisample;
      info[i].pDepthStencilState  = &depth;
      info[i].pColorBlendState    = &blend[0];
      info[i].pDynamicState       = &dynamic;
      info[i].layout              = vkr.pipe_layout;
      info[i].renderPass          = vkr.render_pass;

      info[RENDER_MODE_COUNT + i]                  = info[i];
      info[RENDER_MODE_COUNT + i].pColorBlendState = &blend[1];
   }

   if (vert && frag)
      res = vkCreateGraphicsPipelines(vkr.dev, VK_NULL_HANDLE,
            RENDER_MODE_COUNT * 2, info, NULL, vkr.pipelines);
   if (vert)
      vkDestroyShaderModule(vkr.dev, vert, NULL);
   if (frag)
      vkDestroyShaderModule(vkr.dev, frag, NULL);
   return res == VK_SUCCESS;
}

static bool vkr_pick_formats(void)
{
   static const VkFormat depth_formats[] = {
      VK_FORMAT_D32_SFLOAT, VK_FORMAT_D24_UNORM_S8_UINT, VK_FORMAT_D16_UNORM
   };
   unsigned i;
   VkFormatProperties props;
   const VkFormatFeatureFlags blit = VK_FORMAT_FEATURE_BLIT_SRC_BIT
      | VK_FORMAT_FEATURE_BLIT_DST_BIT
      | VK_FORMAT_FEATURE_SAMPLED_IMAGE_FILTER_LINEAR_BIT;

   vkGetPhysicalDeviceFormatProperties(vkr.iface->gpu,
         VK_FORMAT_R8G8B8A8_UNORM, &props);
   vkr.mipmaps = (props.optimalTilingFeatures & blit) == blit;

   for (i = 0; i < ARRAY_SIZE(depth_formats); i++)
   {
      vkGetPhysicalDeviceFormatProperties(vkr.iface->gpu, depth_formats[i],
            &props);
      if (props.optimalTilingFeatures
            & VK_FORMAT_FEATURE_DEPTH_STENCIL_ATTACHMENT_BIT)
      {
         vkr.depth_format = depth_formats[i];
         return true;
      }
   }
   return false;
}

static bool vkr_init_render_pass(void)
{
   VkAttachmentDescription att[2];
   VkAttachmentReference color, depth;
   VkSubpassDescription subpass;
   VkSubpassDependency deps[2];
   VkRenderPassCreateInfo info;

   memset(att, 0, sizeof(att));
   att[0].format         = VKR_COLOR_FORMAT;
   att[0].samples        = VK_SAMPLE_COUNT_1_BIT;
   att[0].loadOp         = VK_ATTACHMENT_LOAD_OP_CLEAR;
   att[0].storeOp        = VK_ATTACHMENT_STORE_OP_STORE;
   att[0].stencilLoadOp  = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
   att[0].stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
   att[0].initialLayout  = VK_IMAGE_LAYOUT_UNDEFINED;
   att[0].finalLayout    = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
   att[1]                = att[0];
   att[1].format         = vkr.depth_format;
   att[1].storeOp        = VK_ATTACHMENT_STORE_OP_DONT_CARE;
   att[1].finalLayout    = VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL;

   color.attachment = 0;
   color.layout     = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
   depth.attachment = 1;
   depth.layout     = VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL;

   memset(&subpass, 0, sizeof(subpass));
   subpass.pipelineBindPoint       = VK_PIPELINE_BIND_POINT_GRAPHICS;
   subpass.colorAttachmentCount    = 1;
   subpass.pColorAttachments       = &color;
   subpass.pDepthStencilAttachment = &depth;

   memset(deps, 0, sizeof(deps));
   /* In: after the frontend's reads of the last frame in this image, and
    * after the last frame's use of the depth buffer. */
   deps[0].srcSubpass    = VK_SUBPASS_EXTERNAL;
   deps[0].dstSubpass    = 0;
   deps[0].srcStageMask  = VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT
      | VK_PIPELINE_STAGE_TRANSFER_BIT
      | VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT
      | VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT;
   deps[0].dstStageMask  = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT
      | VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT
      | VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT;
   deps[0].srcAccessMask = VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT;
   deps[0].dstAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT
      | VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_READ_BIT
      | VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT;
   /* Out: the barrier the frontend relies on, given no semaphores. */
   deps[1].srcSubpass    = 0;
   deps[1].dstSubpass    = VK_SUBPASS_EXTERNAL;
   deps[1].srcStageMask  = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
   deps[1].dstStageMask  = VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT
      | VK_PIPELINE_STAGE_TRANSFER_BIT;
   deps[1].srcAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
   deps[1].dstAccessMask = VK_ACCESS_SHADER_READ_BIT
      | VK_ACCESS_TRANSFER_READ_BIT;

   memset(&info, 0, sizeof(info));
   info.sType           = VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO;
   info.attachmentCount = 2;
   info.pAttachments    = att;
   info.subpassCount    = 1;
   info.pSubpasses      = &subpass;
   info.dependencyCount = 2;
   info.pDependencies   = deps;
   return vkCreateRenderPass(vkr.dev, &info, NULL, &vkr.render_pass)
      == VK_SUCCESS;
}

static bool vkr_init_layouts(void)
{
   unsigned i;
   VkDescriptorSetLayoutBinding bindings[3];
   VkDescriptorSetLayoutCreateInfo set_info;
   VkDescriptorSetLayout sets[2];
   VkPushConstantRange push;
   VkPipelineLayoutCreateInfo info;

   memset(bindings, 0, sizeof(bindings));
   for (i = 0; i < 3; i++)
   {
      bindings[i].binding         = i;
      bindings[i].descriptorCount = 1;
      bindings[i].stageFlags      = VK_SHADER_STAGE_FRAGMENT_BIT;
   }
   memset(&set_info, 0, sizeof(set_info));
   set_info.sType        = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO;
   set_info.pBindings    = bindings;

   /* Set 0: the pass's lighting */
   bindings[0].descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC;
   set_info.bindingCount      = 1;
   if (vkCreateDescriptorSetLayout(vkr.dev, &set_info, NULL,
            &vkr.frame_layout) != VK_SUCCESS)
      return false;

   /* Set 1: the part's diffuse map, ambient map and material */
   bindings[0].descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
   bindings[1].descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
   bindings[2].descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER;
   set_info.bindingCount      = 3;
   if (vkCreateDescriptorSetLayout(vkr.dev, &set_info, NULL,
            &vkr.part_layout) != VK_SUCCESS)
      return false;

   sets[0]         = vkr.frame_layout;
   sets[1]         = vkr.part_layout;
   push.stageFlags = VK_SHADER_STAGE_VERTEX_BIT;
   push.offset     = 0;
   push.size       = sizeof(struct render_transform); /* 128, always there */
   memset(&info, 0, sizeof(info));
   info.sType                  = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO;
   info.setLayoutCount         = 2;
   info.pSetLayouts            = sets;
   info.pushConstantRangeCount = 1;
   info.pPushConstantRanges    = &push;
   return vkCreatePipelineLayout(vkr.dev, &info, NULL, &vkr.pipe_layout)
      == VK_SUCCESS;
}

static bool vkr_init_lighting(void)
{
   VkDescriptorPoolSize size;
   VkDescriptorPoolCreateInfo pool;
   VkDescriptorSetAllocateInfo alloc;
   VkDescriptorBufferInfo buffer;
   VkWriteDescriptorSet write;
   VkPhysicalDeviceProperties props;
   VkDeviceSize align;

   vkGetPhysicalDeviceProperties(vkr.iface->gpu, &props);
   align = props.limits.minUniformBufferOffsetAlignment;
   if (!align)
      align = 1;
   vkr.lighting_stride =
      (sizeof(struct render_lighting) + align - 1) / align * align;

   if (!vkr_buffer_new(&vkr.lighting,
            vkr.lighting_stride * VKR_MAX_SLOTS * RENDER_MAX_PASSES,
            VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT, VKR_HOST_MEMORY,
            VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT))
      return false;

   size.type            = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC;
   size.descriptorCount = 1;
   memset(&pool, 0, sizeof(pool));
   pool.sType         = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO;
   pool.maxSets       = 1;
   pool.poolSizeCount = 1;
   pool.pPoolSizes    = &size;
   if (vkCreateDescriptorPool(vkr.dev, &pool, NULL, &vkr.frame_pool)
         != VK_SUCCESS)
      return false;

   memset(&alloc, 0, sizeof(alloc));
   alloc.sType              = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO;
   alloc.descriptorPool     = vkr.frame_pool;
   alloc.descriptorSetCount = 1;
   alloc.pSetLayouts        = &vkr.frame_layout;
   if (vkAllocateDescriptorSets(vkr.dev, &alloc, &vkr.frame_set)
         != VK_SUCCESS)
      return false;

   buffer.buffer = vkr.lighting.buf;
   buffer.offset = 0;
   buffer.range  = sizeof(struct render_lighting);
   memset(&write, 0, sizeof(write));
   write.sType           = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
   write.dstSet          = vkr.frame_set;
   write.descriptorCount = 1;
   write.descriptorType  = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC;
   write.pBufferInfo     = &buffer;
   vkUpdateDescriptorSets(vkr.dev, 1, &write, 0, NULL);
   return true;
}

/* The device vkr_create_device() made, and how anisotropic its samplers
 * may be. VK_NULL_HANDLE if the frontend made one by itself: then nothing
 * is known to be enabled. */
static struct
{
   VkDevice dev;
   float max_anisotropy;
} vkr_made;

static bool vkr_init_samplers(void)
{
   VkSamplerCreateInfo info;
   memset(&info, 0, sizeof(info));
   info.sType        = VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO;
   info.magFilter    = VK_FILTER_LINEAR;
   info.minFilter    = VK_FILTER_LINEAR;
   info.mipmapMode   = VK_SAMPLER_MIPMAP_MODE_LINEAR;
   info.addressModeU = VK_SAMPLER_ADDRESS_MODE_REPEAT;
   info.addressModeV = VK_SAMPLER_ADDRESS_MODE_REPEAT;
   info.addressModeW = VK_SAMPLER_ADDRESS_MODE_REPEAT;
   info.maxLod       = VK_LOD_CLAMP_NONE;
   if (vkr_made.dev == vkr.dev && vkr_made.max_anisotropy > 1.0f)
   {
      info.anisotropyEnable = VK_TRUE;
      info.maxAnisotropy    = vkr_made.max_anisotropy < 16.0f
         ? vkr_made.max_anisotropy : 16.0f;
   }
   if (vkCreateSampler(vkr.dev, &info, NULL, &vkr.sampler) != VK_SUCCESS)
      return false;
   info.anisotropyEnable = VK_FALSE;
   info.magFilter    = VK_FILTER_NEAREST;
   info.minFilter    = VK_FILTER_NEAREST;
   info.mipmapMode   = VK_SAMPLER_MIPMAP_MODE_NEAREST;
   return vkCreateSampler(vkr.dev, &info, NULL, &vkr.sampler_nearest)
      == VK_SUCCESS;
}

/* ---- the scene ------------------------------------------------------ */

/* First, for the GPU to be done with the textures too */
static void vkr_free_geometry(void)
{
   vkr_wait_frames();
   vkr_finish_upload(true);

   if (vkr.part_pool)
      vkDestroyDescriptorPool(vkr.dev, vkr.part_pool, NULL);
   vkr_buffer_free(&vkr.vertices);
   vkr_buffer_free(&vkr.materials);
   free(vkr.parts);
   vkr.part_pool = VK_NULL_HANDLE;
   vkr.parts     = NULL;
   vkr.num_parts = 0;
}

static void vkr_free_textures(void)
{
   unsigned i;
   for (i = 0; i < vkr.num_textures; i++)
   {
      if (vkr.textures[i].view)
         vkDestroyImageView(vkr.dev, vkr.textures[i].view, NULL);
      if (vkr.textures[i].image)
         vkDestroyImage(vkr.dev, vkr.textures[i].image, NULL);
   }
   if (vkr.textures_mem)
      vkFreeMemory(vkr.dev, vkr.textures_mem, NULL);
   free(vkr.textures);
   vkr.textures_mem = VK_NULL_HANDLE;
   vkr.textures     = NULL;
   vkr.num_textures = 0;
}

static void vkr_free_scene(void)
{
   vkr_free_geometry();
   vkr_free_textures();
}

static struct obj_vertex *vkr_scene_begin(unsigned max_vertices,
      unsigned num_instances)
{
   VkDeviceSize size = RENDER_SCENE_SIZE(max_vertices, num_instances);

   if (!vkr.inited)
      return NULL;
   vkr_free_geometry();
   vkr.vertices_size = size;
   vkr.instances     = RENDER_SCENE_SIZE(max_vertices, 0);

   /* Where the CPU can write to video memory the parser does so. */
   if (vkr_memory_type(~0u, VKR_HOST_MEMORY
            | VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT) != VKR_UNDEF32
         && vkr_buffer_new(&vkr.vertices, size,
               VK_BUFFER_USAGE_VERTEX_BUFFER_BIT,
               VKR_HOST_MEMORY | VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, 0))
      return (struct obj_vertex*)vkr.vertices.map;

   if (     !vkr_buffer_new(&vkr.vertices, size,
               VK_BUFFER_USAGE_VERTEX_BUFFER_BIT
               | VK_BUFFER_USAGE_TRANSFER_DST_BIT,
               VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, 0)
         || !vkr_buffer_new(&vkr.vertices_staging, size,
               VK_BUFFER_USAGE_TRANSFER_SRC_BIT, VKR_HOST_MEMORY, 0))
   {
      vkr_free_scene();
      return NULL;
   }
   return (struct obj_vertex*)vkr.vertices_staging.map;
}

/* struct texture_sink: the decoder writes to the staging buffer. */
static uint8_t *vkr_texture_begin(void *userdata, unsigned width,
      unsigned height, size_t *pitch)
{
   struct vkr_texture *tex = (struct vkr_texture*)userdata;

   vkr_buffer_free(&tex->staging);
   if (!vkr_buffer_new(&tex->staging, (VkDeviceSize)width * height * 4,
            VK_BUFFER_USAGE_TRANSFER_SRC_BIT, VKR_HOST_MEMORY, 0))
      return NULL;
   tex->width  = width;
   tex->height = height;
   tex->mips   = vkr.mipmaps && !vkr.nearest
      ? texture_mip_count(width, height) : 1;
   *pitch      = (size_t)width * 4;
   return tex->staging.map;
}

static void vkr_load_textures(const struct obj_scene *scene, bool *loaded)
{
   unsigned i;
   size_t pitch;
   uint8_t *white;
   struct texture_sink sink;

   memset(&sink, 0, sizeof(sink));
   sink.begin  = vkr_texture_begin;
   sink.rgba   = true;
   sink.mipmap = !vkr.nearest;

   for (i = 0; i < scene->num_textures; i++)
   {
      char path[PATH_MAX_LENGTH];
      struct texture_image img;

      if (     !scene->textures[i].used
            || !obj_texture_path(&scene->textures[i], path, sizeof(path)))
         continue;
      sink.userdata = &vkr.textures[i];
      if (texture_load(path, &sink, &img) == TEXTURE_PIXELS)
      {
         loaded[i]                      = true;
         scene->textures[i].translucent = sink.translucent;
      }
      else
      {
         vkr_buffer_free(&vkr.textures[i].staging);
         if (log_cb)
            log_cb(RETRO_LOG_ERROR, "[Vulkan] Failed to load texture: %s\n",
                  path);
      }
   }

   white = vkr_texture_begin(&vkr.textures[scene->num_textures], 1, 1, &pitch);
   if (white)
   {
      memset(white, 0xff, 4);
      loaded[scene->num_textures] = true;
   }
}

/* The images, all in one allocation */
static bool vkr_create_textures(const bool *loaded)
{
   unsigned i;
   VkMemoryRequirements total;

   memset(&total, 0, sizeof(total));
   total.memoryTypeBits = ~0u;

   for (i = 0; i < vkr.num_textures; i++)
   {
      VkMemoryRequirements req;
      struct vkr_texture *tex = &vkr.textures[i];
      if (!loaded[i])
         continue;
      tex->image = vkr_image_new(tex->width, tex->height, tex->mips,
            VK_FORMAT_R8G8B8A8_UNORM, VK_IMAGE_USAGE_TRANSFER_SRC_BIT
            | VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT, 0);
      if (!tex->image)
         return false;
      vkGetImageMemoryRequirements(vkr.dev, tex->image, &req);
      tex->offset           = (total.size + req.alignment - 1)
         / req.alignment * req.alignment;
      total.size            = tex->offset + req.size;
      total.memoryTypeBits &= req.memoryTypeBits;
   }

   if (!vkr_alloc(&total, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, 0,
            &vkr.textures_mem))
      return false;

   for (i = 0; i < vkr.num_textures; i++)
   {
      VkImageViewCreateInfo view;
      struct vkr_texture *tex = &vkr.textures[i];
      if (!loaded[i])
         continue;
      if (     vkBindImageMemory(vkr.dev, tex->image, vkr.textures_mem,
                  tex->offset) != VK_SUCCESS
            || !vkr_view_new(&view, tex->image, VK_FORMAT_R8G8B8A8_UNORM,
                  VK_IMAGE_ASPECT_COLOR_BIT, tex->mips, &tex->view))
         return false;
   }
   return true;
}

static void vkr_texture_barrier(VkCommandBuffer cmd, VkImage image,
      unsigned mip, unsigned mips, VkImageLayout from, VkImageLayout to,
      VkAccessFlags src_access, VkAccessFlags dst_access,
      VkPipelineStageFlags src_stage, VkPipelineStageFlags dst_stage)
{
   VkImageMemoryBarrier barrier;
   memset(&barrier, 0, sizeof(barrier));
   barrier.sType                         = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
   barrier.srcAccessMask                 = src_access;
   barrier.dstAccessMask                 = dst_access;
   barrier.oldLayout                     = from;
   barrier.newLayout                     = to;
   barrier.srcQueueFamilyIndex           = VK_QUEUE_FAMILY_IGNORED;
   barrier.dstQueueFamilyIndex           = VK_QUEUE_FAMILY_IGNORED;
   barrier.image                         = image;
   barrier.subresourceRange.aspectMask   = VK_IMAGE_ASPECT_COLOR_BIT;
   barrier.subresourceRange.baseMipLevel = mip;
   barrier.subresourceRange.levelCount   = mips;
   barrier.subresourceRange.layerCount   = 1;
   vkCmdPipelineBarrier(cmd, src_stage, dst_stage, 0, 0, NULL, 0, NULL,
         1, &barrier);
}

static void vkr_record_texture(VkCommandBuffer cmd,
      const struct vkr_texture *tex)
{
   unsigned i;
   VkBufferImageCopy copy;
   int32_t width  = (int32_t)tex->width;
   int32_t height = (int32_t)tex->height;

   vkr_texture_barrier(cmd, tex->image, 0, tex->mips,
         VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
         0, VK_ACCESS_TRANSFER_WRITE_BIT,
         VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT);

   memset(&copy, 0, sizeof(copy));
   copy.imageSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
   copy.imageSubresource.layerCount = 1;
   copy.imageExtent.width           = tex->width;
   copy.imageExtent.height          = tex->height;
   copy.imageExtent.depth           = 1;
   vkCmdCopyBufferToImage(cmd, tex->staging.buf, tex->image,
         VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &copy);

   for (i = 1; i < tex->mips; i++)
   {
      VkImageBlit blit;

      vkr_texture_barrier(cmd, tex->image, i - 1, 1,
            VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
            VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
            VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_TRANSFER_READ_BIT,
            VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT);

      memset(&blit, 0, sizeof(blit));
      blit.srcSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
      blit.srcSubresource.mipLevel   = i - 1;
      blit.srcSubresource.layerCount = 1;
      blit.srcOffsets[1].x           = width;
      blit.srcOffsets[1].y           = height;
      blit.srcOffsets[1].z           = 1;
      width                          = width  > 1 ? width  / 2 : 1;
      height                         = height > 1 ? height / 2 : 1;
      blit.dstSubresource            = blit.srcSubresource;
      blit.dstSubresource.mipLevel   = i;
      blit.dstOffsets[1].x           = width;
      blit.dstOffsets[1].y           = height;
      blit.dstOffsets[1].z           = 1;
      vkCmdBlitImage(cmd, tex->image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
            tex->image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &blit,
            VK_FILTER_LINEAR);
   }

   /* All but the last level were read from. */
   if (tex->mips > 1)
      vkr_texture_barrier(cmd, tex->image, 0, tex->mips - 1,
            VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
            VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
            VK_ACCESS_TRANSFER_READ_BIT, VK_ACCESS_SHADER_READ_BIT,
            VK_PIPELINE_STAGE_TRANSFER_BIT,
            VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT);
   vkr_texture_barrier(cmd, tex->image, tex->mips - 1, 1,
         VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
         VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
         VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT,
         VK_PIPELINE_STAGE_TRANSFER_BIT,
         VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT);
}

/* One submit for everything, waited for by nobody: the frames come after
 * it on the queue. */
static bool vkr_upload_scene(void)
{
   unsigned i;

   vkr_begin_commands(vkr.upload_pool, vkr.upload_cmd);

   if (vkr.vertices_staging.buf)
   {
      VkBufferCopy copy;
      VkBufferMemoryBarrier barrier;

      copy.srcOffset = 0;
      copy.dstOffset = 0;
      copy.size      = vkr.vertices_size;
      vkCmdCopyBuffer(vkr.upload_cmd, vkr.vertices_staging.buf,
            vkr.vertices.buf, 1, &copy);

      memset(&barrier, 0, sizeof(barrier));
      barrier.sType               = VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER;
      barrier.srcAccessMask       = VK_ACCESS_TRANSFER_WRITE_BIT;
      barrier.dstAccessMask       = VK_ACCESS_VERTEX_ATTRIBUTE_READ_BIT;
      barrier.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
      barrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
      barrier.buffer              = vkr.vertices.buf;
      barrier.size                = VK_WHOLE_SIZE;
      vkCmdPipelineBarrier(vkr.upload_cmd, VK_PIPELINE_STAGE_TRANSFER_BIT,
            VK_PIPELINE_STAGE_VERTEX_INPUT_BIT, 0, 0, NULL, 1, &barrier,
            0, NULL);
   }

   for (i = 0; i < vkr.num_textures; i++)
      if (vkr.textures[i].staging.buf)
         vkr_record_texture(vkr.upload_cmd, &vkr.textures[i]);

   vkEndCommandBuffer(vkr.upload_cmd);
   vkr.uploading = vkr_submit(vkr.upload_cmd, vkr.upload_fence);
   return vkr.uploading;
}

static bool vkr_create_parts(const struct obj_scene *scene,
      const bool *loaded)
{
   unsigned i;
   VkDescriptorPoolSize sizes[2];
   VkDescriptorPoolCreateInfo pool;
   VkPhysicalDeviceProperties props;
   VkDeviceSize align, stride;

   vkGetPhysicalDeviceProperties(vkr.iface->gpu, &props);
   align  = props.limits.minUniformBufferOffsetAlignment;
   if (!align)
      align = 1;
   stride = (sizeof(struct render_material) + align - 1) / align * align;

   if (!vkr_buffer_new(&vkr.materials, stride * scene->num_parts,
            VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT, VKR_HOST_MEMORY,
            VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT))
      return false;

   sizes[0].type            = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
   sizes[0].descriptorCount = scene->num_parts * 2;
   sizes[1].type            = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER;
   sizes[1].descriptorCount = scene->num_parts;
   memset(&pool, 0, sizeof(pool));
   pool.sType         = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO;
   pool.maxSets       = scene->num_parts;
   pool.poolSizeCount = 2;
   pool.pPoolSizes    = sizes;
   if (vkCreateDescriptorPool(vkr.dev, &pool, NULL, &vkr.part_pool)
         != VK_SUCCESS)
      return false;

   for (i = 0; i < scene->num_parts; i++)
   {
      unsigned j;
      unsigned maps[2];
      struct render_material material;
      VkDescriptorSetAllocateInfo alloc;
      VkDescriptorImageInfo images[2];
      VkDescriptorBufferInfo buffer;
      VkWriteDescriptorSet writes[3];
      struct vkr_part *out = &vkr.parts[i];

      out->first = scene->parts[i].first;
      out->count = scene->parts[i].count;
      out->first_instance = scene->parts[i].first_instance;
      out->num_instances  = scene->parts[i].num_instances;
      out->blend          = render_part_blends(scene, &scene->parts[i]);

      memset(&alloc, 0, sizeof(alloc));
      alloc.sType              = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO;
      alloc.descriptorPool     = vkr.part_pool;
      alloc.descriptorSetCount = 1;
      alloc.pSetLayouts        = &vkr.part_layout;
      if (vkAllocateDescriptorSets(vkr.dev, &alloc, &out->set) != VK_SUCCESS)
         return false;

      render_fill_material(&material, scene, &scene->parts[i], loaded);
      memcpy(vkr.materials.map + i * stride, &material, sizeof(material));
      render_pick_textures(scene, &scene->parts[i], loaded,
            &maps[0], &maps[1]);

      buffer.buffer = vkr.materials.buf;
      buffer.offset = i * stride;
      buffer.range  = sizeof(material);

      memset(writes, 0, sizeof(writes));
      for (j = 0; j < 3; j++)
      {
         writes[j].sType           = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
         writes[j].dstSet          = out->set;
         writes[j].dstBinding      = j;
         writes[j].descriptorCount = 1;
         if (j == 2)
         {
            writes[j].descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER;
            writes[j].pBufferInfo    = &buffer;
            continue;
         }
         images[j].sampler        = vkr.nearest ? vkr.sampler_nearest
            : vkr.sampler;
         images[j].imageView      = vkr.textures[maps[j]].view;
         images[j].imageLayout    = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
         writes[j].descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
         writes[j].pImageInfo     = &images[j];
      }
      vkUpdateDescriptorSets(vkr.dev, 3, writes, 0, NULL);
   }
   return true;
}

static bool vkr_scene_end(const struct obj_scene *scene)
{
   bool *loaded = NULL;
   unsigned i;
   bool ret     = false;
   bool keep    = scene && scene->keep_textures && vkr.textures
      && vkr.num_textures == scene->num_textures + 1;

   if (scene)
   {
      if (!keep)
      {
         vkr_free_textures();
         vkr.textures = (struct vkr_texture*)
            calloc(scene->num_textures + 1, sizeof(*vkr.textures));
      }
      vkr.parts    = (struct vkr_part*)
         calloc(scene->num_parts, sizeof(*vkr.parts));
      loaded       = (bool*)calloc(scene->num_textures + 1, sizeof(*loaded));
   }

   if (loaded && vkr.textures && vkr.parts)
   {
      vkr.num_textures = scene->num_textures + 1;
      vkr.nearest      = scene->nearest;
      if (keep)
         for (i = 0; i < vkr.num_textures; i++)
            loaded[i]  = vkr.textures[i].view != VK_NULL_HANDLE;
      else
         vkr_load_textures(scene, loaded);
      ret =    loaded[scene->num_textures]
            && (keep || vkr_create_textures(loaded))
            && vkr_create_parts(scene, loaded)
            && vkr_upload_scene();
   }
   free(loaded);

   if (ret)
      vkr.num_parts = scene->num_parts;
   else
      vkr_free_scene();
   return ret;
}

/* ---- the renderer --------------------------------------------------- */

static const VkApplicationInfo *vkr_application_info(void)
{
   static VkApplicationInfo info;
   memset(&info, 0, sizeof(info));
   info.sType              = VK_STRUCTURE_TYPE_APPLICATION_INFO;
   info.pApplicationName   = "Libretro 3DEngine";
   info.applicationVersion = 1;
   info.pEngineName        = "Libretro 3DEngine";
   info.engineVersion      = 1;
   /* 1.1 as recommended in libretro_vulkan.h (old Android loaders). We
    * only use 1.0 functionality. */
   info.apiVersion         = VK_API_VERSION_1_1;
   return &info;
}

static void vkr_destroy_device(void)
{
   vkr_made.dev = VK_NULL_HANDLE;
}

/* A queue family that draws, computes and presents, or VKR_UNDEF32 */
static uint32_t vkr_pick_family(VkInstance instance, VkPhysicalDevice gpu,
      VkSurfaceKHR surface, PFN_vkGetInstanceProcAddr get_proc)
{
   uint32_t i;
   VkQueueFamilyProperties props[32];
   uint32_t count           = ARRAY_SIZE(props);
   const VkQueueFlags flags = VK_QUEUE_GRAPHICS_BIT | VK_QUEUE_COMPUTE_BIT;
   PFN_vkGetPhysicalDeviceQueueFamilyProperties get_families =
      (PFN_vkGetPhysicalDeviceQueueFamilyProperties)get_proc(instance,
            "vkGetPhysicalDeviceQueueFamilyProperties");
   PFN_vkGetPhysicalDeviceSurfaceSupportKHR get_support =
      (PFN_vkGetPhysicalDeviceSurfaceSupportKHR)get_proc(instance,
            "vkGetPhysicalDeviceSurfaceSupportKHR");

   if (!get_families || (surface && !get_support))
      return VKR_UNDEF32;
   get_families(gpu, &count, props);

   for (i = 0; i < count; i++)
   {
      VkBool32 presents = VK_TRUE;
      if ((props[i].queueFlags & flags) != flags)
         continue;
      if (     surface
            && get_support(gpu, i, surface, &presents) != VK_SUCCESS)
         continue;
      if (presents)
         return i;
   }
   return VKR_UNDEF32;
}

/* The device the frontend would make, with anisotropic filtering. Its
 * wrapper adds what it needs itself, an OpenXR runtime's part included. */
static bool vkr_create_device(struct retro_vulkan_context *context,
      VkInstance instance, VkPhysicalDevice gpu, VkSurfaceKHR surface,
      PFN_vkGetInstanceProcAddr get_proc,
      retro_vulkan_create_device_wrapper_t create_device, void *opaque)
{
   static const float priority = 1.0f;
   VkPhysicalDeviceFeatures has, wants;
   VkPhysicalDeviceProperties props;
   VkDeviceQueueCreateInfo queue;
   VkDeviceCreateInfo info;
   PFN_vkGetPhysicalDeviceFeatures get_features;
   PFN_vkGetPhysicalDeviceProperties get_props;
   PFN_vkGetDeviceProcAddr get_device_proc;
   PFN_vkGetDeviceQueue get_queue;
   uint32_t family;

   vkr_made.dev = VK_NULL_HANDLE;
   /* It has none in mind: it can pick one better than we can. */
   if (!gpu)
      return false;

   get_features    = (PFN_vkGetPhysicalDeviceFeatures)
      get_proc(instance, "vkGetPhysicalDeviceFeatures");
   get_props       = (PFN_vkGetPhysicalDeviceProperties)
      get_proc(instance, "vkGetPhysicalDeviceProperties");
   get_device_proc = (PFN_vkGetDeviceProcAddr)
      get_proc(instance, "vkGetDeviceProcAddr");
   family          = vkr_pick_family(instance, gpu, surface, get_proc);
   if (     !get_features || !get_props || !get_device_proc
         || family == VKR_UNDEF32)
      return false;

   get_features(gpu, &has);
   get_props(gpu, &props);
   memset(&wants, 0, sizeof(wants));
   wants.samplerAnisotropy = has.samplerAnisotropy;

   memset(&queue, 0, sizeof(queue));
   queue.sType                = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO;
   queue.queueFamilyIndex     = family;
   queue.queueCount           = 1;
   queue.pQueuePriorities     = &priority;
   memset(&info, 0, sizeof(info));
   info.sType                 = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO;
   info.queueCreateInfoCount  = 1;
   info.pQueueCreateInfos     = &queue;
   info.pEnabledFeatures      = &wants;

   if (!(context->device = create_device(gpu, opaque, &info)))
      return false;
   if (!(get_queue = (PFN_vkGetDeviceQueue)
            get_device_proc(context->device, "vkGetDeviceQueue")))
   {
      PFN_vkDestroyDevice destroy = (PFN_vkDestroyDevice)
         get_device_proc(context->device, "vkDestroyDevice");
      if (destroy)
         destroy(context->device, NULL);
      return false;
   }
   get_queue(context->device, family, 0, &context->queue);

   context->gpu                             = gpu;
   context->queue_family_index              = family;
   context->presentation_queue              = context->queue;
   context->presentation_queue_family_index = family;

   vkr_made.dev            = context->device;
   vkr_made.max_anisotropy = has.samplerAnisotropy
      ? props.limits.maxSamplerAnisotropy : 1.0f;
   return true;
}

/* The instance is left to the frontend on purpose, an OpenXR one has to
 * create it through the runtime. */
static bool vkr_negotiate(retro_environment_t environ_cb)
{
   static struct retro_hw_render_context_negotiation_interface_vulkan nego;
   struct retro_hw_render_context_negotiation_interface probe;
   unsigned version = 1; /* all that frontends without the query know */

   memset(&probe, 0, sizeof(probe));
   probe.interface_type = RETRO_HW_RENDER_CONTEXT_NEGOTIATION_INTERFACE_VULKAN;
   if (environ_cb(
            RETRO_ENVIRONMENT_GET_HW_RENDER_CONTEXT_NEGOTIATION_INTERFACE_SUPPORT,
            &probe))
   {
      if (probe.interface_version == 0)
         return false;
      version = probe.interface_version < 2 ? probe.interface_version : 2;
   }

   memset(&nego, 0, sizeof(nego));
   nego.interface_type       =
      RETRO_HW_RENDER_CONTEXT_NEGOTIATION_INTERFACE_VULKAN;
   nego.interface_version    = version;
   nego.get_application_info = vkr_application_info;
   vkr_made.dev              = VK_NULL_HANDLE;
   /* Version 1 has no wrapper to make a device with. */
   if (version >= 2)
   {
      nego.create_device2    = vkr_create_device;
      nego.destroy_device    = vkr_destroy_device;
   }
   return environ_cb(
         RETRO_ENVIRONMENT_SET_HW_RENDER_CONTEXT_NEGOTIATION_INTERFACE, &nego);
}

static void vkr_destroy(void)
{
   unsigned i;

   if (!vkr.dev)
      return;

   vkr_free_scene();
   vkr_free_slots();
   vkr_free_depth();
   if (vkr.upload_fence)
      vkDestroyFence(vkr.dev, vkr.upload_fence, NULL);
   if (vkr.upload_pool)
      vkDestroyCommandPool(vkr.dev, vkr.upload_pool, NULL);
   if (vkr.frame_pool)
      vkDestroyDescriptorPool(vkr.dev, vkr.frame_pool, NULL);
   vkr_buffer_free(&vkr.lighting);
   for (i = 0; i < RENDER_MODE_COUNT * 2; i++)
      if (vkr.pipelines[i])
         vkDestroyPipeline(vkr.dev, vkr.pipelines[i], NULL);
   if (vkr.sampler)
      vkDestroySampler(vkr.dev, vkr.sampler, NULL);
   if (vkr.sampler_nearest)
      vkDestroySampler(vkr.dev, vkr.sampler_nearest, NULL);
   if (vkr.pipe_layout)
      vkDestroyPipelineLayout(vkr.dev, vkr.pipe_layout, NULL);
   if (vkr.part_layout)
      vkDestroyDescriptorSetLayout(vkr.dev, vkr.part_layout, NULL);
   if (vkr.frame_layout)
      vkDestroyDescriptorSetLayout(vkr.dev, vkr.frame_layout, NULL);
   if (vkr.render_pass)
      vkDestroyRenderPass(vkr.dev, vkr.render_pass, NULL);
   memset(&vkr, 0, sizeof(vkr));
}

static bool vkr_init(retro_environment_t environ_cb)
{
   const struct retro_hw_render_interface_vulkan *iface = NULL;

   /* Without a context_destroy before it, the device is gone and all that
    * was made with it. */
   free(vkr.textures);
   free(vkr.parts);
   memset(&vkr, 0, sizeof(vkr));

   if (     !environ_cb(RETRO_ENVIRONMENT_GET_HW_RENDER_INTERFACE,
               (void*)&iface)
         || !iface
         || iface->interface_type != RETRO_HW_RENDER_INTERFACE_VULKAN
         || iface->interface_version < RETRO_HW_RENDER_INTERFACE_VULKAN_VERSION)
   {
      vkr_log(RETRO_LOG_ERROR, "No usable render interface.");
      return false;
   }

   vulkan_symbol_wrapper_init(iface->get_instance_proc_addr);
   if (     !vulkan_symbol_wrapper_load_core_instance_symbols(iface->instance)
         || !vulkan_symbol_wrapper_load_core_device_symbols(iface->device))
   {
      vkr_log(RETRO_LOG_ERROR, "Failed to load entry points.");
      return false;
   }

   vkr.iface = iface;
   vkr.dev   = iface->device;
   vkr.queue = iface->queue;
   vkGetPhysicalDeviceMemoryProperties(iface->gpu, &vkr.mem_props);

   if (     !vkr_pick_formats()
         || !vkr_init_render_pass()
         || !vkr_init_layouts()
         || !vkr_init_samplers()
         || !vkr_init_lighting()
         || !vkr_init_pipelines()
         || !vkr_commands_new(&vkr.upload_pool, &vkr.upload_cmd,
               &vkr.upload_fence))
   {
      vkr_log(RETRO_LOG_ERROR, "Failed to create renderer objects.");
      vkr_destroy();
      return false;
   }

   vkr.inited = true;
   return true;
}

static void vkr_record_pass(VkCommandBuffer cmd,
      const struct render_frame *frame, unsigned index, uint32_t offset)
{
   unsigned i;
   VkViewport viewport;
   VkRect2D scissor;
   math_matrix_4x4 clip;
   struct render_transform transform;
   struct render_lighting lighting;
   const struct render_pass *pass = &frame->passes[index];
   struct render_draw draw;
   bool blended = false;

   viewport.x             = (float)pass->x;
   viewport.y             = 0.0f;
   viewport.width         = (float)pass->width;
   viewport.height        = (float)pass->height;
   viewport.minDepth      = 0.0f;
   viewport.maxDepth      = 1.0f;
   scissor.offset.x       = (int32_t)pass->x;
   scissor.offset.y       = 0;
   scissor.extent.width   = pass->width;
   scissor.extent.height  = pass->height;
   vkCmdSetViewport(cmd, 0, 1, &viewport);
   vkCmdSetScissor(cmd, 0, 1, &scissor);

   /* Y down, and depth from 0 */
   matrix_4x4_scale(clip, 1.0f, -1.0f, 0.5f);
   MAT_ELEM_4X4(clip, 2, 3) = 0.5f;
   render_fill_transform(&transform, frame, pass, &clip);
   vkCmdPushConstants(cmd, vkr.pipe_layout, VK_SHADER_STAGE_VERTEX_BIT, 0,
         sizeof(transform), &transform);

   render_fill_lighting(&lighting, frame, pass);
   memcpy(vkr.lighting.map + offset, &lighting, sizeof(lighting));
   vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS,
         vkr.pipe_layout, 0, 1, &vkr.frame_set, 1, &offset);

   for (i = 0; render_get_draw(pass, i, vkr.num_parts, &draw); i++)
   {
      const struct vkr_part *part = &vkr.parts[draw.part];
      if (blended != (part->blend && frame->mode != RENDER_MODE_IMAGE))
      {
         blended = !blended;
         vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS,
               vkr.pipelines[frame->mode
                  + (blended ? RENDER_MODE_COUNT : 0)]);
      }
      vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS,
            vkr.pipe_layout, 1, 1, &part->set, 0, NULL);
      vkCmdDraw(cmd, draw.count ? draw.count : part->count,
            part->num_instances, part->first + draw.first,
            part->first_instance);
   }
   /* The next pass begins with it. */
   if (blended)
      vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS,
            vkr.pipelines[frame->mode]);
}

static bool vkr_render(const struct render_frame *frame,
      retro_video_refresh_t video_cb)
{
   unsigned i, index;
   struct vkr_slot *slot;
   VkRenderPassBeginInfo begin;
   VkClearValue clears[2];
   VkBuffer buffers[2];
   VkDeviceSize offsets[2];
   const struct retro_hw_render_interface_vulkan *iface = vkr.iface;

   if (     !vkr.num_parts || !frame->num_passes
         || !frame->width  || !frame->height)
      return false;
   if (!vkr_ensure_slots(iface->get_sync_index_mask(iface->handle)))
      return false;
   index = iface->get_sync_index(iface->handle);
   if (index >= vkr.num_slots)
      return false;

   /* The frontend is done with everything it was given for this index,
    * and so is what we submitted for it. */
   iface->wait_sync_index(iface->handle);
   slot = &vkr.slots[index];
   vkWaitForFences(vkr.dev, 1, &slot->fence, VK_TRUE, VKR_WAIT_FOREVER);

   if (vkr.uploading)
      vkr_finish_upload(false);
   if (!vkr_slot_ensure_target(slot, frame->width, frame->height))
   {
      vkr_log(RETRO_LOG_ERROR, "Failed to create the render target.");
      return false;
   }

   vkr_begin_commands(slot->pool, slot->cmd);

   memset(clears, 0, sizeof(clears));
   clears[0].color.float32[0]   = 0.2f;
   clears[0].color.float32[1]   = 0.2f;
   clears[0].color.float32[2]   = 0.2f;
   clears[0].color.float32[3]   = 1.0f;
   clears[1].depthStencil.depth = 1.0f;

   memset(&begin, 0, sizeof(begin));
   begin.sType                    = VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO;
   begin.renderPass               = vkr.render_pass;
   begin.framebuffer              = slot->fb;
   begin.renderArea.extent.width  = frame->width;
   begin.renderArea.extent.height = frame->height;
   begin.clearValueCount          = 2;
   begin.pClearValues             = clears;
   vkCmdBeginRenderPass(slot->cmd, &begin, VK_SUBPASS_CONTENTS_INLINE);
   vkCmdBindPipeline(slot->cmd, VK_PIPELINE_BIND_POINT_GRAPHICS,
         vkr.pipelines[frame->mode]);
   buffers[0] = vkr.vertices.buf;
   buffers[1] = vkr.vertices.buf;
   offsets[0] = 0;
   offsets[1] = vkr.instances;
   vkCmdBindVertexBuffers(slot->cmd, 0, 2, buffers, offsets);
   for (i = 0; i < frame->num_passes; i++)
      vkr_record_pass(slot->cmd, frame, i, (uint32_t)
            ((index * RENDER_MAX_PASSES + i) * vkr.lighting_stride));
   vkCmdEndRenderPass(slot->cmd);
   vkEndCommandBuffer(slot->cmd);

   if (!vkr_submit(slot->cmd, slot->fence))
   {
      vkr_log(RETRO_LOG_ERROR, "vkQueueSubmit failed.");
      return false;
   }

   iface->set_image(iface->handle, &slot->desc, 0, NULL,
         VK_QUEUE_FAMILY_IGNORED);
   video_cb(RETRO_HW_FRAME_BUFFER_VALID, frame->width, frame->height, 0);
   return true;
}

const struct renderer renderer_vk = {
   "Vulkan",
   vkr_negotiate,
   vkr_init,
   vkr_destroy,
   vkr_scene_begin,
   vkr_scene_end,
   vkr_render
};

#endif /* HAVE_VULKAN */
