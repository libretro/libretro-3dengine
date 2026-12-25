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

#ifdef HAVE_DEKO3D

#include <stddef.h>
#include <stdlib.h>
#include <string.h>

#include <libretro_deko3d.h>
#include <memalign.h>
#include <retro_miscellaneous.h>

#include "math3d.h"
/* Each console's GPU has code of its own. */
#ifdef __SWITCH2__
#include "shaders/mesh_drako_dksh.h"
#else
#include "shaders/mesh_dksh.h"
#endif
#include "../program.h"

/* The library is the frontend's, which may not have it. This is every
 * function of it called here: one added has to be added here too. */
#define DK_REN_LIBRARY(F) \
   F(dkCmdBufAddMemory) F(dkCmdBufBarrier) F(dkCmdBufBindBlendStates) \
   F(dkCmdBufBindColorState) F(dkCmdBufBindColorWriteState) \
   F(dkCmdBufBindDepthStencilState) F(dkCmdBufBindImageDescriptorSet) \
   F(dkCmdBufBindRasterizerState) F(dkCmdBufBindRenderTargets) \
   F(dkCmdBufBindSamplerDescriptorSet) F(dkCmdBufBindShaders) \
   F(dkCmdBufBindTextures) F(dkCmdBufBindUniformBuffers) \
   F(dkCmdBufBindVtxAttribState) F(dkCmdBufBindVtxBufferState) \
   F(dkCmdBufBindVtxBuffers) F(dkCmdBufBlitImage) F(dkCmdBufClear) \
   F(dkCmdBufClearColor) F(dkCmdBufClearDepthStencil) \
   F(dkCmdBufCopyBufferToImage) F(dkCmdBufCreate) F(dkCmdBufDestroy) \
   F(dkCmdBufDiscardDepthStencil) F(dkCmdBufDraw) F(dkCmdBufFinishList) \
   F(dkCmdBufPushConstants) F(dkCmdBufSetScissors) F(dkCmdBufSetViewports) \
   F(dkCmdBufSignalFence) F(dkFenceWait) F(dkImageDescriptorInitialize) \
   F(dkImageInitialize) F(dkImageLayoutGetAlignment) F(dkImageLayoutGetSize) \
   F(dkImageLayoutInitialize) F(dkMemBlockCreate) F(dkMemBlockDestroy) \
   F(dkMemBlockGetCpuAddr) F(dkMemBlockGetGpuAddr) F(dkQueueCreate) \
   F(dkQueueDestroy) F(dkQueueFlush) F(dkQueueSubmitCommands) \
   F(dkQueueWaitIdle) F(dkSamplerDescriptorInitialize) F(dkShaderInitialize)

#pragma weak dkCmdBufAddMemory
#pragma weak dkCmdBufBarrier
#pragma weak dkCmdBufBindBlendStates
#pragma weak dkCmdBufBindColorState
#pragma weak dkCmdBufBindColorWriteState
#pragma weak dkCmdBufBindDepthStencilState
#pragma weak dkCmdBufBindImageDescriptorSet
#pragma weak dkCmdBufBindRasterizerState
#pragma weak dkCmdBufBindRenderTargets
#pragma weak dkCmdBufBindSamplerDescriptorSet
#pragma weak dkCmdBufBindShaders
#pragma weak dkCmdBufBindTextures
#pragma weak dkCmdBufBindUniformBuffers
#pragma weak dkCmdBufBindVtxAttribState
#pragma weak dkCmdBufBindVtxBufferState
#pragma weak dkCmdBufBindVtxBuffers
#pragma weak dkCmdBufBlitImage
#pragma weak dkCmdBufClear
#pragma weak dkCmdBufClearColor
#pragma weak dkCmdBufClearDepthStencil
#pragma weak dkCmdBufCopyBufferToImage
#pragma weak dkCmdBufCreate
#pragma weak dkCmdBufDestroy
#pragma weak dkCmdBufDiscardDepthStencil
#pragma weak dkCmdBufDraw
#pragma weak dkCmdBufFinishList
#pragma weak dkCmdBufPushConstants
#pragma weak dkCmdBufSetScissors
#pragma weak dkCmdBufSetViewports
#pragma weak dkCmdBufSignalFence
#pragma weak dkFenceWait
#pragma weak dkImageDescriptorInitialize
#pragma weak dkImageInitialize
#pragma weak dkImageLayoutGetAlignment
#pragma weak dkImageLayoutGetSize
#pragma weak dkImageLayoutInitialize
#pragma weak dkMemBlockCreate
#pragma weak dkMemBlockDestroy
#pragma weak dkMemBlockGetCpuAddr
#pragma weak dkMemBlockGetGpuAddr
#pragma weak dkQueueCreate
#pragma weak dkQueueDestroy
#pragma weak dkQueueFlush
#pragma weak dkQueueSubmitCommands
#pragma weak dkQueueWaitIdle
#pragma weak dkSamplerDescriptorInitialize
#pragma weak dkShaderInitialize

/* The most sync indices a frontend can have, the bits of its mask */
#define DK_REN_MAX_SLOTS 32

/* What the GPU can sample, in pixels along an edge */
#define DK_REN_MAX_TEXTURE 16384

#define DK_REN_ALIGN(value, to) \
   (((uint64_t)(value) + (to) - 1) & ~((uint64_t)(to) - 1))

/* The CPU writes it once and in order, the GPU reads it in place: they
 * share their memory. */
#define DK_REN_SHARED_MEMORY \
   (DkMemBlockFlags_CpuUncached | DkMemBlockFlags_GpuCached)
#define DK_REN_IMAGE_MEMORY \
   (DkMemBlockFlags_GpuCached | DkMemBlockFlags_Image)

/* Bytes of command memory, which deko3d does not grow by itself: more
 * than a frame's state and passes take, a part's bindings and draw, an
 * upload's barriers, and a texture level's copy or blit. */
#define DK_REN_FRAME_COMMANDS  8192
#define DK_REN_PART_COMMANDS   128
#define DK_REN_UPLOAD_COMMANDS 4096
#define DK_REN_LEVEL_COMMANDS  192

/* The bindings of mesh.vert and mesh.frag */
enum
{
   DK_REN_UNIFORM_TRANSFORM = 0,
   DK_REN_UNIFORM_LIGHTING  = 0,
   DK_REN_UNIFORM_MATERIAL  = 2,
   DK_REN_TEXTURE_DIFFUSE   = 0 /* and the ambient map after it */
};

enum
{
   DK_REN_SAMPLER_MIPMAP = 0,
   DK_REN_SAMPLER_NEAREST,
   DK_REN_SAMPLER_COUNT
};

/* What is pushed into the command list for each pass, in one buffer: the
 * GPU keeps a copy for the draws that came before. */
#define DK_REN_TRANSFORM_SIZE \
   DK_REN_ALIGN(sizeof(struct render_transform), DK_UNIFORM_BUF_ALIGNMENT)
#define DK_REN_LIGHTING_SIZE \
   DK_REN_ALIGN(sizeof(struct render_lighting), DK_UNIFORM_BUF_ALIGNMENT)
#define DK_REN_MATERIAL_STRIDE \
   DK_REN_ALIGN(sizeof(struct render_material), DK_UNIFORM_BUF_ALIGNMENT)

/* The pages are allocated here, since deko3d ends the program when it
 * runs out of them itself. */
struct dk_ren_memory
{
   DkMemBlock mem_block;
   void *mem_pages;
};

struct dk_ren_texture
{
   DkImageLayout tex_layout;
   DkImage tex_image;
   struct dk_ren_memory tex_upload;
   uint32_t tex_levels[IMAGE_MAX_MIPS]; /* where each is in tex_upload */
   uint32_t tex_pitch;                  /* there, 0 for tightly packed */
   unsigned tex_width;
   unsigned tex_height;
   unsigned tex_mips;
   bool tex_compressed;                 /* comes with all its levels */
   bool tex_loaded;                     /* there is a tex_image */
};

struct dk_ren_part
{
   DkResHandle part_maps[2];
   DkGpuAddr part_material;
   uint32_t part_first;
   uint32_t part_count;
   uint32_t part_first_instance;
   uint32_t part_num_instances;
   bool part_blend;
};

/* A frame's image and what draws it, one per sync index */
struct dk_ren_slot
{
   DkFence slot_done;     /* of its last submit */
   DkImage slot_image;
   struct dk_ren_memory slot_image_mem;
   struct dk_ren_memory slot_cmd_mem;
   DkCmdBuf slot_cmd;
   uint32_t slot_cmd_size;
   unsigned slot_width;
   unsigned slot_height;
};

static struct
{
   const struct retro_hw_render_interface_deko3d *iface;
   DkDevice dev;
   DkQueue queue;
   bool inited;

   DkShader mesh_vert;
   DkShader mesh_frag[RENDER_MODE_COUNT];
   struct dk_ren_memory code_mem;

   struct dk_ren_memory sampler_mem;
   struct dk_ren_memory uniform_mem; /* the transform, then the lighting */

   struct dk_ren_slot slots[DK_REN_MAX_SLOTS];
   DkImage depth_image;
   struct dk_ren_memory depth_mem;
   unsigned depth_width;
   unsigned depth_height;

   /* The scene's upload, until the GPU is through with it */
   DkFence upload_done;
   DkCmdBuf upload_cmd;
   struct dk_ren_memory upload_cmd_mem;
   bool uploading;

   /* The scene */
   struct dk_ren_memory vertices_mem;
   struct dk_ren_memory textures_mem;
   struct dk_ren_memory parts_mem; /* descriptors, then materials */
   struct dk_ren_texture *textures; /* the last one is plain white */
   struct dk_ren_part *parts;
   uint32_t vertices_size;
   uint32_t instances;    /* where in vertices_mem */
   unsigned num_textures;
   unsigned num_parts;
   unsigned max_draws;    /* obj_scene.max_draws */
   bool nearest;          /* obj_scene.nearest */
} dk_ren;

static void dk_ren_log(enum retro_log_level level, const char *msg)
{
   if (log_cb)
      log_cb(level, "[deko3d] %s\n", msg);
}

/* ---- memory and images ---------------------------------------------- */

static bool dk_ren_memory_new(struct dk_ren_memory *mem, uint64_t size,
      uint32_t flags)
{
   DkMemBlockMaker maker;

   memset(mem, 0, sizeof(*mem));
   size = DK_REN_ALIGN(size, DK_MEMBLOCK_ALIGNMENT);
   if (!size || size > 0xffffffffu)
      return false;
   if (!(mem->mem_pages = memalign_alloc(DK_MEMBLOCK_ALIGNMENT,
               (size_t)size)))
      return false;

   dkMemBlockMakerDefaults(&maker, dk_ren.dev, (uint32_t)size);
   maker.flags   = flags;
   maker.storage = mem->mem_pages;
   if ((mem->mem_block = dkMemBlockCreate(&maker)))
      return true;
   memalign_free(mem->mem_pages);
   mem->mem_pages = NULL;
   return false;
}

static void dk_ren_memory_free(struct dk_ren_memory *mem)
{
   if (mem->mem_block)
      dkMemBlockDestroy(mem->mem_block);
   memalign_free(mem->mem_pages);
   mem->mem_block = NULL;
   mem->mem_pages = NULL;
}

static uint8_t *dk_ren_memory_map(const struct dk_ren_memory *mem)
{
   return (uint8_t*)dkMemBlockGetCpuAddr(mem->mem_block);
}

static void dk_ren_layout(DkImageLayout *layout, unsigned width,
      unsigned height, unsigned mips, DkImageFormat format, uint32_t flags)
{
   DkImageLayoutMaker maker;
   dkImageLayoutMakerDefaults(&maker, dk_ren.dev);
   maker.flags         = flags;
   maker.format        = format;
   maker.dimensions[0] = width;
   maker.dimensions[1] = height;
   maker.mipLevels     = mips;
   dkImageLayoutInitialize(layout, &maker);
}

/* A render target in memory of its own */
static bool dk_ren_target_new(DkImage *image, struct dk_ren_memory *mem,
      unsigned width, unsigned height, DkImageFormat format, uint32_t flags)
{
   DkImageLayout layout;
   dk_ren_layout(&layout, width, height, 1, format, flags
         | DkImageFlags_UsageRender | DkImageFlags_HwCompression);
   if (!dk_ren_memory_new(mem, dkImageLayoutGetSize(&layout),
            DK_REN_IMAGE_MEMORY))
      return false;
   dkImageInitialize(image, &layout, mem->mem_block, 0);
   return true;
}

/* ---- submitting and waiting ----------------------------------------- */

/* The flush is what hands it to the GPU, and what makes the CPU's writes
 * up to here visible there. */
static void dk_ren_submit(DkCmdBuf cmd, DkFence *done)
{
   dkCmdBufSignalFence(cmd, done, true);
   dkQueueSubmitCommands(dk_ren.queue, dkCmdBufFinishList(cmd));
   dkQueueFlush(dk_ren.queue);
}

/* Lets go of what the upload was made from. Without wait, only if the GPU
 * is through with it. */
static void dk_ren_finish_upload(bool wait)
{
   unsigned i;

   if (dk_ren.uploading)
   {
      if (     dkFenceWait(&dk_ren.upload_done, wait ? -1 : 0)
                  != DkResult_Success
            && !wait)
         return;
      dk_ren.uploading = false;
   }
   if (dk_ren.upload_cmd)
      dkCmdBufClear(dk_ren.upload_cmd);
   dk_ren_memory_free(&dk_ren.upload_cmd_mem);
   for (i = 0; i < dk_ren.num_textures; i++)
      dk_ren_memory_free(&dk_ren.textures[i].tex_upload);
}

/* ---- textures ------------------------------------------------------- */

/* struct texture_sink: the decoder writes to memory the GPU copies from. */
static uint8_t *dk_ren_texture_begin(void *userdata, unsigned width,
      unsigned height, size_t *pitch)
{
   struct dk_ren_texture *tex = (struct dk_ren_texture*)userdata;

   dk_ren_memory_free(&tex->tex_upload);
   if (     !width  || width  > DK_REN_MAX_TEXTURE
         || !height || height > DK_REN_MAX_TEXTURE)
      return NULL;
   tex->tex_width     = width;
   tex->tex_height    = height;
   tex->tex_mips      = dk_ren.nearest ? 1 : texture_mip_count(width, height);
   tex->tex_pitch     = (uint32_t)DK_REN_ALIGN(width * 4,
         DK_IMAGE_LINEAR_STRIDE_ALIGNMENT);
   tex->tex_levels[0] = 0;
   dk_ren_layout(&tex->tex_layout, width, height, tex->tex_mips,
         DkImageFormat_RGBA8_Unorm, DkImageFlags_Usage2DEngine);
   if (!dk_ren_memory_new(&tex->tex_upload, (uint64_t)tex->tex_pitch * height,
            DK_REN_SHARED_MEMORY))
      return NULL;
   *pitch = tex->tex_pitch;
   return dk_ren_memory_map(&tex->tex_upload);
}

/* From the file's own bytes to where the GPU copies from. False for what
 * the GPU does not take. */
static bool dk_ren_texture_compressed(struct dk_ren_texture *tex,
      const struct texture_compressed *tc)
{
   unsigned i;
   uint8_t *map;
   DkImageFormat format;
   uint64_t size = 0;

   switch (tc->format)
   {
      case TEXTURE_GPU_FORMAT_BC1:
         format = DkImageFormat_RGBA_BC1;
         break;
      case TEXTURE_GPU_FORMAT_BC2:
         format = DkImageFormat_RGBA_BC2;
         break;
      case TEXTURE_GPU_FORMAT_BC3:
         format = DkImageFormat_RGBA_BC3;
         break;
      case TEXTURE_GPU_FORMAT_BC4:
         format = DkImageFormat_R_BC4_Unorm;
         break;
      case TEXTURE_GPU_FORMAT_BC5:
         format = DkImageFormat_RG_BC5_Unorm;
         break;
      case TEXTURE_GPU_FORMAT_BC7:
         format = DkImageFormat_RGBA_BC7_Unorm;
         break;
      default:
         return false;
   }

   tex->tex_width  = tc->mips[0].width;
   tex->tex_height = tc->mips[0].height;
   tex->tex_mips   = tc->num_mips;
   tex->tex_pitch  = 0;
   if (     tex->tex_width  > DK_REN_MAX_TEXTURE
         || tex->tex_height > DK_REN_MAX_TEXTURE
         || tex->tex_mips   > texture_mip_count(tex->tex_width,
               tex->tex_height))
      return false;

   for (i = 0; i < tex->tex_mips; i++)
   {
      tex->tex_levels[i] = (uint32_t)size;
      size              += DK_REN_ALIGN(tc->mips[i].size,
            DK_IMAGE_LINEAR_STRIDE_ALIGNMENT);
   }
   if (!dk_ren_memory_new(&tex->tex_upload, size, DK_REN_SHARED_MEMORY))
      return false;
   map = dk_ren_memory_map(&tex->tex_upload);
   for (i = 0; i < tex->tex_mips; i++)
      memcpy(map + tex->tex_levels[i], tc->mips[i].data, tc->mips[i].size);

   dk_ren_layout(&tex->tex_layout, tex->tex_width, tex->tex_height,
         tex->tex_mips, format, 0);
   tex->tex_compressed = true;
   return true;
}

static bool dk_ren_texture_load(struct dk_ren_texture *tex, const char *path,
      bool *translucent)
{
   struct texture_sink sink;
   struct texture_image img;
   enum texture_result result;

   memset(&sink, 0, sizeof(sink));
   sink.begin           = dk_ren_texture_begin;
   sink.userdata        = tex;
   sink.rgba            = true;
   sink.mipmap          = !dk_ren.nearest;
   sink.want_compressed = true;

   result = texture_load(path, &sink, &img);
   if (result == TEXTURE_COMPRESSED)
   {
      if (dk_ren_texture_compressed(tex, img.compressed))
         image_texture_free(&img);
      else if (!texture_decompress(&img, &sink))
         result = TEXTURE_FAILED;
   }
   *translucent = sink.translucent;
   if (result == TEXTURE_FAILED)
      dk_ren_memory_free(&tex->tex_upload);
   return tex->tex_upload.mem_block != NULL;
}

/* The images, all in one block */
static bool dk_ren_create_textures(const bool *loaded)
{
   unsigned i;
   uint64_t size = 0;

   for (i = 0; i < dk_ren.num_textures; i++)
   {
      const DkImageLayout *layout = &dk_ren.textures[i].tex_layout;
      if (loaded[i])
         size = DK_REN_ALIGN(size, dkImageLayoutGetAlignment(layout))
            + dkImageLayoutGetSize(layout);
   }
   if (!dk_ren_memory_new(&dk_ren.textures_mem, size, DK_REN_IMAGE_MEMORY))
      return false;

   size = 0;
   for (i = 0; i < dk_ren.num_textures; i++)
   {
      struct dk_ren_texture *tex = &dk_ren.textures[i];
      if (!loaded[i])
         continue;
      size  = DK_REN_ALIGN(size, dkImageLayoutGetAlignment(&tex->tex_layout));
      dkImageInitialize(&tex->tex_image, &tex->tex_layout,
            dk_ren.textures_mem.mem_block, (uint32_t)size);
      size += dkImageLayoutGetSize(&tex->tex_layout);
      tex->tex_loaded = true;
   }
   return true;
}

/* One level of a texture, and all of what is on it */
static void dk_ren_level(DkImageView *view, DkImageRect *rect,
      const struct dk_ren_texture *tex, unsigned level)
{
   unsigned width       = tex->tex_width  >> level;
   unsigned height      = tex->tex_height >> level;
   dkImageViewDefaults(view, &tex->tex_image);
   view->mipLevelOffset = (uint8_t)level;
   view->mipLevelCount  = 1;
   memset(rect, 0, sizeof(*rect));
   rect->width          = width  ? width  : 1;
   rect->height         = height ? height : 1;
   rect->depth          = 1;
}

static void dk_ren_record_copy(const struct dk_ren_texture *tex)
{
   unsigned i;
   unsigned levels = tex->tex_compressed ? tex->tex_mips : 1;

   for (i = 0; i < levels; i++)
   {
      DkCopyBuf src;
      DkImageView dst;
      DkImageRect rect;
      dk_ren_level(&dst, &rect, tex, i);
      src.addr        = dkMemBlockGetGpuAddr(tex->tex_upload.mem_block)
         + tex->tex_levels[i];
      src.rowLength   = tex->tex_pitch;
      src.imageHeight = 0;
      dkCmdBufCopyBufferToImage(dk_ren.upload_cmd, &src, &dst, &rect, 0);
   }
}

/* A level from the one before it: a sample in between the four texels
 * under the destination's averages them. */
static void dk_ren_record_mipmap(const struct dk_ren_texture *tex,
      unsigned level)
{
   DkImageView src, dst;
   DkImageRect src_rect, dst_rect;
   dk_ren_level(&src, &src_rect, tex, level - 1);
   dk_ren_level(&dst, &dst_rect, tex, level);
   dkCmdBufBlitImage(dk_ren.upload_cmd, &src, &src_rect, &dst, &dst_rect,
         DkBlitFlag_FilterLinear, 0);
}

/* The copy, 2D and 3D engines go on without each other: the next command
 * is to find written what those before it wrote. */
static void dk_ren_record_barrier(void)
{
   dkCmdBufBarrier(dk_ren.upload_cmd, DkBarrier_Full,
         DkInvalidateFlags_Image);
}

/* ---- the scene ------------------------------------------------------ */

/* First, for the GPU to be done with the textures too */
static void dk_ren_free_geometry(void)
{
   /* Everything submitted uses it. */
   if (dk_ren.vertices_mem.mem_block)
      dkQueueWaitIdle(dk_ren.queue);
   dk_ren_finish_upload(true);

   dk_ren_memory_free(&dk_ren.parts_mem);
   dk_ren_memory_free(&dk_ren.vertices_mem);
   free(dk_ren.parts);
   dk_ren.parts     = NULL;
   dk_ren.num_parts = 0;
}

static void dk_ren_free_textures(void)
{
   dk_ren_memory_free(&dk_ren.textures_mem);
   free(dk_ren.textures);
   dk_ren.textures     = NULL;
   dk_ren.num_textures = 0;
}

static void dk_ren_free_scene(void)
{
   dk_ren_free_geometry();
   dk_ren_free_textures();
}

static struct obj_vertex *dk_ren_scene_begin(unsigned max_vertices,
      unsigned num_instances)
{
   uint64_t size = RENDER_SCENE_SIZE(max_vertices, num_instances);

   if (!dk_ren.inited)
      return NULL;
   dk_ren_free_geometry();
   if (!dk_ren_memory_new(&dk_ren.vertices_mem, size, DK_REN_SHARED_MEMORY))
      return NULL;
   dk_ren.vertices_size = (uint32_t)size;
   dk_ren.instances     = (uint32_t)RENDER_SCENE_SIZE(max_vertices, 0);
   return (struct obj_vertex*)dk_ren_memory_map(&dk_ren.vertices_mem);
}

static bool dk_ren_create_parts(const struct obj_scene *scene,
      const bool *loaded)
{
   unsigned i, j;
   uint8_t *map;
   DkGpuAddr address;
   uint32_t sampler   = dk_ren.nearest
      ? DK_REN_SAMPLER_NEAREST : DK_REN_SAMPLER_MIPMAP;
   uint64_t materials = DK_REN_ALIGN((uint64_t)dk_ren.num_textures
         * sizeof(DkImageDescriptor), DK_UNIFORM_BUF_ALIGNMENT);

   if (!dk_ren_memory_new(&dk_ren.parts_mem,
            materials + scene->num_parts * DK_REN_MATERIAL_STRIDE,
            DK_REN_SHARED_MEMORY))
      return false;
   map     = dk_ren_memory_map(&dk_ren.parts_mem);
   address = dkMemBlockGetGpuAddr(dk_ren.parts_mem.mem_block);

   for (i = 0; i < dk_ren.num_textures; i++)
   {
      DkImageView view;
      DkImageDescriptor descriptor;
      if (!loaded[i])
         continue;
      dkImageViewDefaults(&view, &dk_ren.textures[i].tex_image);
      dkImageDescriptorInitialize(&descriptor, &view, false, false);
      memcpy(map + i * sizeof(descriptor), &descriptor, sizeof(descriptor));
   }

   for (i = 0; i < scene->num_parts; i++)
   {
      unsigned maps[2];
      struct render_material material;
      const struct obj_part *part = &scene->parts[i];
      struct dk_ren_part *out     = &dk_ren.parts[i];
      uint64_t offset             = materials + i * DK_REN_MATERIAL_STRIDE;

      render_fill_material(&material, scene, part, loaded);
      memcpy(map + offset, &material, sizeof(material));
      render_pick_textures(scene, part, loaded, &maps[0], &maps[1]);
      for (j = 0; j < 2; j++)
         out->part_maps[j]     = dkMakeTextureHandle(maps[j], sampler);
      out->part_material       = address + offset;
      out->part_first          = part->first;
      out->part_count          = part->count;
      out->part_first_instance = part->first_instance;
      out->part_num_instances  = part->num_instances;
      out->part_blend          = render_part_blends(scene, part);
   }
   return true;
}

/* One submit for all textures, waited for by nobody: the frames come
 * after it on the queue. The vertices and materials are where they
 * belong. */
static bool dk_ren_upload_textures(const bool *loaded)
{
   unsigned i, level;
   uint64_t size;
   unsigned mips   = 1;
   uint64_t levels = 0;

   for (i = 0; i < dk_ren.num_textures; i++)
   {
      const struct dk_ren_texture *tex = &dk_ren.textures[i];
      if (!loaded[i])
         continue;
      levels += tex->tex_mips;
      if (!tex->tex_compressed && mips < tex->tex_mips)
         mips = tex->tex_mips;
   }
   size = DK_REN_UPLOAD_COMMANDS + levels * DK_REN_LEVEL_COMMANDS;
   if (!dk_ren_memory_new(&dk_ren.upload_cmd_mem, size, DK_REN_SHARED_MEMORY))
      return false;
   dkCmdBufAddMemory(dk_ren.upload_cmd, dk_ren.upload_cmd_mem.mem_block, 0,
         (uint32_t)size);

   /* All textures' at once, so that there is one wait for each level */
   for (i = 0; i < dk_ren.num_textures; i++)
      if (loaded[i])
         dk_ren_record_copy(&dk_ren.textures[i]);
   dk_ren_record_barrier();
   for (level = 1; level < mips; level++)
   {
      for (i = 0; i < dk_ren.num_textures; i++)
      {
         const struct dk_ren_texture *tex = &dk_ren.textures[i];
         if (loaded[i] && !tex->tex_compressed && level < tex->tex_mips)
            dk_ren_record_mipmap(tex, level);
      }
      dk_ren_record_barrier();
   }

   dk_ren_submit(dk_ren.upload_cmd, &dk_ren.upload_done);
   dk_ren.uploading = true;
   return true;
}

static bool dk_ren_load_textures(const struct obj_scene *scene,
      bool *loaded)
{
   unsigned i;
   size_t pitch;
   uint8_t *white;

   for (i = 0; i < scene->num_textures; i++)
   {
      char path[PATH_MAX_LENGTH];
      if (     !scene->textures[i].used
            || !obj_texture_path(&scene->textures[i], path, sizeof(path)))
         continue;
      loaded[i] = dk_ren_texture_load(&dk_ren.textures[i], path,
            &scene->textures[i].translucent);
      if (!loaded[i] && log_cb)
         log_cb(RETRO_LOG_ERROR, "[deko3d] Failed to load texture: %s\n",
               path);
   }
   if (!(white = dk_ren_texture_begin(&dk_ren.textures[scene->num_textures],
               1, 1, &pitch)))
      return false;
   memset(white, 0xff, 4);
   loaded[scene->num_textures] = true;

   return   dk_ren_create_textures(loaded)
         && dk_ren_upload_textures(loaded);
}

static bool dk_ren_scene_end(const struct obj_scene *scene)
{
   unsigned i;
   bool *loaded = NULL;
   bool ret     = false;
   bool keep    = scene && scene->keep_textures && dk_ren.textures
      && dk_ren.num_textures == scene->num_textures + 1;

   if (scene)
   {
      if (!keep)
      {
         dk_ren_free_textures();
         dk_ren.textures = (struct dk_ren_texture*)
            calloc(scene->num_textures + 1, sizeof(*dk_ren.textures));
      }
      dk_ren.parts    = (struct dk_ren_part*)
         calloc(scene->num_parts, sizeof(*dk_ren.parts));
      loaded          = (bool*)
         calloc(scene->num_textures + 1, sizeof(*loaded));
   }
   if (loaded && dk_ren.textures && dk_ren.parts)
   {
      dk_ren.num_textures = scene->num_textures + 1;
      dk_ren.nearest      = scene->nearest;
      for (i = 0; keep && i < dk_ren.num_textures; i++)
         loaded[i]        = dk_ren.textures[i].tex_loaded;
      ret                 = (keep || dk_ren_load_textures(scene, loaded))
         && dk_ren_create_parts(scene, loaded);
   }
   free(loaded);

   if (ret)
   {
      dk_ren.num_parts = scene->num_parts;
      dk_ren.max_draws = scene->max_draws
         ? scene->max_draws : scene->num_parts;
   }
   else
      dk_ren_free_scene();
   return ret;
}

/* ---- the renderer --------------------------------------------------- */

/* All of them in one block. A DKSH file begins with 32-bit words, the
 * third and fourth being the sizes of its two halves: what deko3d reads,
 * here and now, and what the GPU runs. */
static bool dk_ren_init_shaders(void)
{
   unsigned i;
   uint8_t *map;
   uint32_t offset = 0;
   uint64_t size   = DK_SHADER_CODE_UNUSABLE_SIZE;
   DkShader *shaders[1 + RENDER_MODE_COUNT];
   const uint32_t *files[1 + RENDER_MODE_COUNT];

   files[0]                             = mesh_vert_dksh;
   files[1 + RENDER_MODE_MODEL]         = mesh_frag0_dksh;
   files[1 + RENDER_MODE_MODEL_DISCARD] = mesh_frag1_dksh;
   files[1 + RENDER_MODE_SCENE]         = mesh_frag2_dksh;
   files[1 + RENDER_MODE_IMAGE]         = mesh_frag3_dksh;
   shaders[0]                           = &dk_ren.mesh_vert;
   for (i = 0; i < RENDER_MODE_COUNT; i++)
      shaders[1 + i]                    = &dk_ren.mesh_frag[i];

   for (i = 0; i < ARRAY_SIZE(files); i++)
      size += DK_REN_ALIGN(files[i][3], DK_SHADER_CODE_ALIGNMENT);
   if (!dk_ren_memory_new(&dk_ren.code_mem, size,
            DK_REN_SHARED_MEMORY | DkMemBlockFlags_Code))
      return false;
   map = dk_ren_memory_map(&dk_ren.code_mem);

   for (i = 0; i < ARRAY_SIZE(files); i++)
   {
      DkShaderMaker maker;
      memcpy(map + offset, (const uint8_t*)files[i] + files[i][2],
            files[i][3]);
      dkShaderMakerDefaults(&maker, dk_ren.code_mem.mem_block, offset);
      maker.control = files[i];
      dkShaderInitialize(shaders[i], &maker);
      offset += (uint32_t)DK_REN_ALIGN(files[i][3], DK_SHADER_CODE_ALIGNMENT);
   }
   return true;
}

static bool dk_ren_init_samplers(void)
{
   unsigned i;
   DkSampler samplers[DK_REN_SAMPLER_COUNT];

   if (!dk_ren_memory_new(&dk_ren.sampler_mem,
            DK_REN_SAMPLER_COUNT * sizeof(DkSamplerDescriptor),
            DK_REN_SHARED_MEMORY))
      return false;

   for (i = 0; i < DK_REN_SAMPLER_COUNT; i++)
      dkSamplerDefaults(&samplers[i]); /* the nearest texel, repeating */
   samplers[DK_REN_SAMPLER_MIPMAP].minFilter     = DkFilter_Linear;
   samplers[DK_REN_SAMPLER_MIPMAP].magFilter     = DkFilter_Linear;
   samplers[DK_REN_SAMPLER_MIPMAP].mipFilter     = DkMipFilter_Linear;
   samplers[DK_REN_SAMPLER_MIPMAP].maxAnisotropy = 16.0f;

   for (i = 0; i < DK_REN_SAMPLER_COUNT; i++)
   {
      DkSamplerDescriptor descriptor;
      dkSamplerDescriptorInitialize(&descriptor, &samplers[i]);
      memcpy(dk_ren_memory_map(&dk_ren.sampler_mem) + i * sizeof(descriptor),
            &descriptor, sizeof(descriptor));
   }
   return true;
}

static DkCmdBuf dk_ren_cmd_new(void)
{
   DkCmdBufMaker maker;
   dkCmdBufMakerDefaults(&maker, dk_ren.dev);
   return dkCmdBufCreate(&maker);
}

static bool dk_ren_init_objects(void)
{
   DkQueueMaker maker;
   dkQueueMakerDefaults(&maker, dk_ren.dev);
   maker.flags = DkQueueFlags_Graphics;
   return   (dk_ren.queue = dkQueueCreate(&maker)) != NULL
         && (dk_ren.upload_cmd = dk_ren_cmd_new()) != NULL
         && dk_ren_memory_new(&dk_ren.uniform_mem,
               DK_REN_TRANSFORM_SIZE + DK_REN_LIGHTING_SIZE,
               DK_REN_SHARED_MEMORY);
}

static void dk_ren_destroy(void)
{
   unsigned i;

   if (!dk_ren.iface)
      return;

   /* The frontend first: it may go on showing the last image. */
   dk_ren.iface->set_image(dk_ren.iface->handle, NULL, NULL);
   dk_ren.iface->wait_sync_index(dk_ren.iface->handle);
   if (dk_ren.queue)
      dkQueueWaitIdle(dk_ren.queue);

   dk_ren_free_scene();
   for (i = 0; i < DK_REN_MAX_SLOTS; i++)
   {
      if (dk_ren.slots[i].slot_cmd)
         dkCmdBufDestroy(dk_ren.slots[i].slot_cmd);
      dk_ren_memory_free(&dk_ren.slots[i].slot_cmd_mem);
      dk_ren_memory_free(&dk_ren.slots[i].slot_image_mem);
   }
   if (dk_ren.upload_cmd)
      dkCmdBufDestroy(dk_ren.upload_cmd);
   if (dk_ren.queue)
      dkQueueDestroy(dk_ren.queue);
   dk_ren_memory_free(&dk_ren.depth_mem);
   dk_ren_memory_free(&dk_ren.uniform_mem);
   dk_ren_memory_free(&dk_ren.sampler_mem);
   dk_ren_memory_free(&dk_ren.code_mem);
   memset(&dk_ren, 0, sizeof(dk_ren));
}

static bool dk_ren_init(retro_environment_t environ_cb)
{
   const struct retro_hw_render_interface_deko3d *iface = NULL;

   /* Without a context_destroy before it, the device is gone and all that
    * was made with it. */
   free(dk_ren.textures);
   free(dk_ren.parts);
   memset(&dk_ren, 0, sizeof(dk_ren));

   if (     !environ_cb(RETRO_ENVIRONMENT_GET_HW_RENDER_INTERFACE,
               (void*)&iface)
         || !iface
         || iface->interface_type != RETRO_HW_RENDER_INTERFACE_DEKO3D
         || iface->interface_version < RETRO_HW_RENDER_INTERFACE_DEKO3D_VERSION)
   {
      dk_ren_log(RETRO_LOG_ERROR, "No usable render interface.");
      return false;
   }

   dk_ren.iface = iface;
   dk_ren.dev   = iface->device;

   if (     !dk_ren_init_objects()
         || !dk_ren_init_shaders()
         || !dk_ren_init_samplers())
   {
      dk_ren_log(RETRO_LOG_ERROR, "Failed to create renderer objects.");
      dk_ren_destroy();
      return false;
   }
   dk_ren.inited = true;
   return true;
}

static bool dk_ren_ensure_depth(unsigned width, unsigned height)
{
   if (dk_ren.depth_width == width && dk_ren.depth_height == height)
      return true;

   /* The frames before this one draw with it. */
   dkQueueWaitIdle(dk_ren.queue);
   dk_ren_memory_free(&dk_ren.depth_mem);
   dk_ren.depth_width = 0;

   if (!dk_ren_target_new(&dk_ren.depth_image, &dk_ren.depth_mem, width,
            height, DkImageFormat_ZF32, 0))
      return false;
   dk_ren.depth_width  = width;
   dk_ren.depth_height = height;
   return true;
}

/* The new image is there before the old one goes, which on failure the
 * frontend shows again. */
static bool dk_ren_ensure_image(struct dk_ren_slot *slot, unsigned width,
      unsigned height)
{
   DkImage image;
   struct dk_ren_memory mem;

   if (slot->slot_width == width && slot->slot_height == height)
      return true;

   if (!dk_ren_target_new(&image, &mem, width, height,
            DkImageFormat_RGBA8_Unorm, DkImageFlags_Usage2DEngine))
      return false;
   if (slot->slot_image_mem.mem_block)
      dk_ren.iface->wait_sync_index(dk_ren.iface->handle);
   dk_ren_memory_free(&slot->slot_image_mem);
   slot->slot_image     = image;
   slot->slot_image_mem = mem;
   slot->slot_width     = width;
   slot->slot_height    = height;
   return true;
}

/* Empty, and with room for the scene */
static bool dk_ren_ensure_commands(struct dk_ren_slot *slot)
{
   uint64_t size = DK_REN_FRAME_COMMANDS + (uint64_t)dk_ren.max_draws
      * RENDER_MAX_PASSES * DK_REN_PART_COMMANDS;

   if (!slot->slot_cmd && !(slot->slot_cmd = dk_ren_cmd_new()))
      return false;
   dkCmdBufClear(slot->slot_cmd);
   if (slot->slot_cmd_size >= size)
      return true;

   dk_ren_memory_free(&slot->slot_cmd_mem);
   slot->slot_cmd_size = 0;
   if (!dk_ren_memory_new(&slot->slot_cmd_mem, size, DK_REN_SHARED_MEMORY))
      return false;
   slot->slot_cmd_size = (uint32_t)size;
   dkCmdBufAddMemory(slot->slot_cmd, slot->slot_cmd_mem.mem_block, 0,
         slot->slot_cmd_size);
   return true;
}

static void dk_ren_bind_state(DkCmdBuf cmd, enum render_mode mode)
{
   /* Buffer, not fixed, offset, size, type, not BGRA: by location */
   static const DkVtxAttribState attribs[] = {
      { 0, 0, offsetof(struct obj_vertex, vert),
         DkVtxAttribSize_3x32, DkVtxAttribType_Float, 0 },
      { 0, 0, offsetof(struct obj_vertex, normal),
         DkVtxAttribSize_3x32, DkVtxAttribType_Float, 0 },
      { 0, 0, offsetof(struct obj_vertex, tex),
         DkVtxAttribSize_2x32, DkVtxAttribType_Float, 0 },
      { 1, 0, 0, DkVtxAttribSize_3x32, DkVtxAttribType_Float, 0 }
   };
   /* Stride, and how many instances an element is for */
   static const DkVtxBufferState buffer_states[] = {
      { sizeof(struct obj_vertex), 0 },
      { sizeof(vec3_t), 1 }
   };
   const DkShader *shaders[2];
   DkRasterizerState rasterizer;
   DkColorState color;
   DkBlendState blend;
   DkColorWriteState color_write;
   DkDepthStencilState depth;
   DkBufExtents buffers[2];
   DkGpuAddr vertices = dkMemBlockGetGpuAddr(dk_ren.vertices_mem.mem_block);
   DkGpuAddr uniforms = dkMemBlockGetGpuAddr(dk_ren.uniform_mem.mem_block);

   shaders[0] = &dk_ren.mesh_vert;
   shaders[1] = &dk_ren.mesh_frag[mode];
   dkCmdBufBindShaders(cmd, DkStageFlag_GraphicsMask, shaders, 2);

   /* What the other renderers ask for: back faces culled, front ones
    * being counterclockwise, the nearer wins, and no blending until a
    * part needs it. */
   dkRasterizerStateDefaults(&rasterizer);
   dkColorStateDefaults(&color);
   dkColorWriteStateDefaults(&color_write);
   dkDepthStencilStateDefaults(&depth);
   dkCmdBufBindRasterizerState(cmd, &rasterizer);
   dkCmdBufBindColorState(cmd, &color);
   dkBlendStateDefaults(&blend);
   dkBlendStateSetFactors(&blend,
         DkBlendFactor_SrcAlpha, DkBlendFactor_InvSrcAlpha,
         DkBlendFactor_One, DkBlendFactor_InvSrcAlpha);
   dkCmdBufBindBlendStates(cmd, 0, &blend, 1);
   dkCmdBufBindColorWriteState(cmd, &color_write);
   dkCmdBufBindDepthStencilState(cmd, &depth);

   buffers[0].addr = vertices;
   buffers[0].size = dk_ren.instances;
   buffers[1].addr = vertices + dk_ren.instances;
   buffers[1].size = dk_ren.vertices_size - dk_ren.instances;
   dkCmdBufBindVtxAttribState(cmd, attribs, ARRAY_SIZE(attribs));
   dkCmdBufBindVtxBufferState(cmd, buffer_states, ARRAY_SIZE(buffer_states));
   dkCmdBufBindVtxBuffers(cmd, 0, buffers, ARRAY_SIZE(buffers));

   dkCmdBufBindImageDescriptorSet(cmd,
         dkMemBlockGetGpuAddr(dk_ren.parts_mem.mem_block),
         dk_ren.num_textures);
   dkCmdBufBindSamplerDescriptorSet(cmd,
         dkMemBlockGetGpuAddr(dk_ren.sampler_mem.mem_block),
         DK_REN_SAMPLER_COUNT);
   dkCmdBufBindUniformBuffer(cmd, DkStage_Vertex, DK_REN_UNIFORM_TRANSFORM,
         uniforms, (uint32_t)DK_REN_TRANSFORM_SIZE);
   dkCmdBufBindUniformBuffer(cmd, DkStage_Fragment, DK_REN_UNIFORM_LIGHTING,
         uniforms + DK_REN_TRANSFORM_SIZE, (uint32_t)DK_REN_LIGHTING_SIZE);
}

static void dk_ren_enable_blend(DkCmdBuf cmd, bool enable)
{
   DkColorState color;
   dkColorStateDefaults(&color);
   dkColorStateSetBlendEnable(&color, 0, enable);
   dkCmdBufBindColorState(cmd, &color);
}

static void dk_ren_draw_pass(DkCmdBuf cmd, const struct render_frame *frame,
      const struct render_pass *pass)
{
   unsigned i;
   struct render_draw draw;
   bool blended = false;
   DkViewport viewport;
   DkScissor scissor;
   math_matrix_4x4 clip;
   struct render_transform transform;
   struct render_lighting lighting;
   const struct dk_ren_part *bound = NULL;
   DkGpuAddr uniforms = dkMemBlockGetGpuAddr(dk_ren.uniform_mem.mem_block);

   viewport.x      = (float)pass->x;
   viewport.y      = 0.0f;
   viewport.width  = (float)pass->width;
   viewport.height = (float)pass->height;
   viewport.near   = 0.0f;
   viewport.far    = 1.0f;
   scissor.x       = pass->x;
   scissor.y       = 0;
   scissor.width   = pass->width;
   scissor.height  = pass->height;
   dkCmdBufSetViewports(cmd, 0, &viewport, 1);
   dkCmdBufSetScissors(cmd, 0, &scissor, 1);

   /* Depth from 0. Y is up wherever the device has its origin. */
   matrix_4x4_scale(clip, 1.0f, 1.0f, 0.5f);
   MAT_ELEM_4X4(clip, 2, 3) = 0.5f;
   render_fill_transform(&transform, frame, pass, &clip);
   dkCmdBufPushConstants(cmd, uniforms, (uint32_t)DK_REN_TRANSFORM_SIZE, 0,
         sizeof(transform), &transform);

   render_fill_lighting(&lighting, frame, pass);
   dkCmdBufPushConstants(cmd, uniforms + DK_REN_TRANSFORM_SIZE,
         (uint32_t)DK_REN_LIGHTING_SIZE, 0, sizeof(lighting), &lighting);

   for (i = 0; render_get_draw(pass, i, dk_ren.num_parts, &draw); i++)
   {
      const struct dk_ren_part *part = &dk_ren.parts[draw.part];
      if (     !bound
            || bound->part_maps[0] != part->part_maps[0]
            || bound->part_maps[1] != part->part_maps[1])
         dkCmdBufBindTextures(cmd, DkStage_Fragment, DK_REN_TEXTURE_DIFFUSE,
               part->part_maps, 2);
      bound = part;
      if (blended != (part->part_blend && frame->mode != RENDER_MODE_IMAGE))
      {
         blended = !blended;
         dk_ren_enable_blend(cmd, blended);
      }
      dkCmdBufBindUniformBuffer(cmd, DkStage_Fragment,
            DK_REN_UNIFORM_MATERIAL, part->part_material,
            (uint32_t)DK_REN_MATERIAL_STRIDE);
      dkCmdBufDraw(cmd, DkPrimitive_Triangles,
            draw.count ? draw.count : part->part_count,
            part->part_num_instances, part->part_first + draw.first,
            part->part_first_instance);
   }
   if (blended)
      dk_ren_enable_blend(cmd, false);
}

static void dk_ren_draw(struct dk_ren_slot *slot,
      const struct render_frame *frame)
{
   unsigned i;
   DkScissor scissor;
   DkImageView color, depth;
   const DkImageView *colors[1];
   DkCmdBuf cmd = slot->slot_cmd;

   dkImageViewDefaults(&color, &slot->slot_image);
   dkImageViewDefaults(&depth, &dk_ren.depth_image);
   colors[0] = &color;
   dkCmdBufBindRenderTargets(cmd, colors, 1, &depth);

   /* It applies to the clears too, and the last frame's is still set. */
   scissor.x      = 0;
   scissor.y      = 0;
   scissor.width  = frame->width;
   scissor.height = frame->height;
   dkCmdBufSetScissors(cmd, 0, &scissor, 1);
   dkCmdBufClearColorFloat(cmd, 0, DkColorMask_RGBA,
         0.2f, 0.2f, 0.2f, 1.0f);
   dkCmdBufClearDepthStencil(cmd, true, 1.0f, 0, 0);

   dk_ren_bind_state(cmd, frame->mode);
   for (i = 0; i < frame->num_passes; i++)
      dk_ren_draw_pass(cmd, frame, &frame->passes[i]);

   /* Nobody reads the depth: it need not get to memory. */
   dkCmdBufBarrier(cmd, DkBarrier_Fragments, 0);
   dkCmdBufDiscardDepthStencil(cmd);

   dk_ren_submit(cmd, &slot->slot_done);
}

static bool dk_ren_render(const struct render_frame *frame,
      retro_video_refresh_t video_cb)
{
   uint32_t index;
   struct dk_ren_slot *slot;
   struct retro_deko3d_image image;
   const struct retro_hw_render_interface_deko3d *iface = dk_ren.iface;

   if (!dk_ren.num_parts || !frame->width || !frame->height)
      return false;

   /* The frontend waited for the index before retro_run(): it is done with
    * the image, which leaves what we submitted ourselves. */
   index = iface->get_sync_index(iface->handle);
   if (index >= DK_REN_MAX_SLOTS)
      return false;
   slot = &dk_ren.slots[index];
   dkFenceWait(&slot->slot_done, -1);
   if (dk_ren.uploading)
      dk_ren_finish_upload(false);

   if (     !dk_ren_ensure_depth(frame->width, frame->height)
         || !dk_ren_ensure_image(slot, frame->width, frame->height)
         || !dk_ren_ensure_commands(slot))
   {
      dk_ren_log(RETRO_LOG_ERROR, "No memory for the frame.");
      return false;
   }
   dk_ren_draw(slot, frame);

   memset(&image, 0, sizeof(image));
   image.image        = &slot->slot_image;
   image.width        = frame->width;
   image.height       = frame->height;
   image.image_width  = frame->width;
   image.image_height = frame->height;
   iface->set_image(iface->handle, &image, &slot->slot_done);
   video_cb(RETRO_HW_FRAME_BUFFER_VALID, frame->width, frame->height, 0);
   return true;
}

bool renderer_deko3d_library(void)
{
#define DK_REN_THERE(name) && name
   return true DK_REN_LIBRARY(DK_REN_THERE);
#undef DK_REN_THERE
}

const struct renderer renderer_deko3d = {
   "deko3d",
   NULL,
   dk_ren_init,
   dk_ren_destroy,
   dk_ren_scene_begin,
   dk_ren_scene_end,
   dk_ren_render
};

#endif /* HAVE_DEKO3D */
