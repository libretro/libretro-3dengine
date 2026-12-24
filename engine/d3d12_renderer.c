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

#ifdef HAVE_D3D12

#define COBJMACROS

#include <stddef.h>
#include <stdlib.h>
#include <string.h>

#include <d3d12.h>
#include <retro_miscellaneous.h>
#include <libretro_d3d12.h>

#include "d3d_common.h"
#include "math3d.h"
#include "shaders/mesh_dxil.h"
#include "../program.h"

/* Frames in flight where the frontend has no sync index (version 1). It
 * copies the frame before video_cb() returns. */
#define D12_V1_SLOTS 3

#define D12_COLOR_FORMAT DXGI_FORMAT_R8G8B8A8_UNORM
#define D12_DEPTH_FORMAT DXGI_FORMAT_D32_FLOAT

#define D12_CONSTANTS_STRIDE \
   ((sizeof(struct render_lighting) \
     + D3D12_CONSTANT_BUFFER_DATA_PLACEMENT_ALIGNMENT - 1) \
    & ~((size_t)D3D12_CONSTANT_BUFFER_DATA_PLACEMENT_ALIGNMENT - 1))
#define D12_MATERIAL_STRIDE \
   ((sizeof(struct render_material) \
     + D3D12_CONSTANT_BUFFER_DATA_PLACEMENT_ALIGNMENT - 1) \
    & ~((size_t)D3D12_CONSTANT_BUFFER_DATA_PLACEMENT_ALIGNMENT - 1))

static const FLOAT d12_grey[4] = { 0.2f, 0.2f, 0.2f, 1.0f };

/* The root parameters of tools/gen_shaders.sh */
enum
{
   D12_ROOT_TRANSFORM = 0,
   D12_ROOT_LIGHTING,
   D12_ROOT_MATERIAL,
   D12_ROOT_DIFFUSE,
   D12_ROOT_AMBIENT
};

enum
{
   D12_ROOT_MIPMAP_PARAMS = 0,
   D12_ROOT_MIPMAP_VIEWS
};

/* The interfaces' own, so that nothing has to be linked for them */
#define D12_GUID(name, a, b, c, d0, d1, d2, d3, d4, d5, d6, d7) \
   static const GUID name = { a, b, c, { d0, d1, d2, d3, d4, d5, d6, d7 } }

D12_GUID(d12_iid_resource, 0x696442be, 0xa72e, 0x4059,
      0xbc, 0x79, 0x5b, 0x5c, 0x98, 0x04, 0x0f, 0xad);
D12_GUID(d12_iid_fence, 0x0a753dcf, 0xc4d8, 0x4b91,
      0xad, 0xf6, 0xbe, 0x5a, 0x60, 0xd9, 0x5a, 0x76);
D12_GUID(d12_iid_heap, 0x6b3b2502, 0x6e51, 0x45b3,
      0x90, 0xee, 0x98, 0x84, 0x26, 0x5e, 0x8d, 0xf3);
D12_GUID(d12_iid_descriptor_heap, 0x8efb471d, 0x616c, 0x4f49,
      0x90, 0xf7, 0x12, 0x7b, 0xb7, 0x63, 0xfa, 0x51);
D12_GUID(d12_iid_command_allocator, 0x6102dee4, 0xaf59, 0x4b09,
      0xb9, 0x99, 0xb4, 0x4d, 0x73, 0xf0, 0x9b, 0x24);
D12_GUID(d12_iid_command_list, 0x5b160d0f, 0xac1b, 0x4185,
      0x8b, 0xa8, 0xb3, 0xae, 0x42, 0xa5, 0xa4, 0x55);
D12_GUID(d12_iid_root_signature, 0xc54a6b66, 0x72df, 0x4ee8,
      0x8b, 0xe5, 0xa9, 0x46, 0xa1, 0x42, 0x92, 0x14);
D12_GUID(d12_iid_pipeline_state, 0x765a30f3, 0xf624, 0x4c6f,
      0xa8, 0x28, 0xac, 0xe9, 0x48, 0x62, 0x24, 0x45);

struct d12_texture
{
   ID3D12Resource *res;
   ID3D12Resource *upload;
   UINT64 offset;         /* in the heap of all of them */
   D3D12_RESOURCE_DESC desc;
   struct texture_image img; /* BCn, until it is in upload */
   bool compressed;
};

struct d12_part
{
   D3D12_GPU_VIRTUAL_ADDRESS material;
   D3D12_GPU_DESCRIPTOR_HANDLE maps[2];
   UINT first;
   UINT count;
   UINT first_instance;
   UINT num_instances;
   bool blend;
};

/* A frame's texture and what draws it, one per sync index */
struct d12_slot
{
   ID3D12Resource *color;
   ID3D12CommandAllocator *allocator;
   UINT64 fence_value;    /* of its last submit */
   unsigned width;
   unsigned height;
};

static struct
{
   const struct retro_hw_render_interface_d3d12 *iface;
   ID3D12Device *dev;
   ID3D12CommandQueue *queue;
   bool fenced;           /* version 2: no copy, a sync index */
   bool inited;

   ID3D12GraphicsCommandList *cmd;
   ID3D12Fence *fence;
   UINT64 fence_value;    /* the last one signalled */

   ID3D12RootSignature *mesh_rootsig;
   ID3D12RootSignature *mesh_nearest_rootsig;
   ID3D12RootSignature *mipmap_rootsig;
   ID3D12PipelineState *mesh_pipelines[RENDER_MODE_COUNT][2]; /* 1: blended */
   ID3D12PipelineState *mipmap_pipeline;

   /* struct render_lighting of every pass of every slot */
   ID3D12Resource *lighting;
   uint8_t *lighting_map;

   ID3D12DescriptorHeap *rtv_heap;
   ID3D12DescriptorHeap *dsv_heap;
   UINT rtv_stride;
   UINT view_stride;

   struct d12_slot slots[D3D_MAX_SLOTS];
   unsigned v1_index;
   ID3D12Resource *depth;
   unsigned depth_width;
   unsigned depth_height;

   /* The scene's upload, until the GPU is through with it */
   ID3D12CommandAllocator *upload_allocator;
   UINT64 upload_value;
   bool uploading;

   /* The scene */
   ID3D12Resource *vertices;
   ID3D12Resource *vertices_upload;
   ID3D12Resource *materials;
   ID3D12Resource *materials_upload;
   ID3D12DescriptorHeap *view_heap;
   ID3D12Heap *textures_heap;
   struct d12_texture *textures; /* the last one is plain white */
   struct d12_part *parts;
   UINT vertices_size;
   UINT instances;        /* where in vertices */
   unsigned num_textures;
   unsigned num_parts;
   bool nearest;          /* obj_scene.nearest */
} d12;

static void d12_log(enum retro_log_level level, const char *msg)
{
   if (log_cb)
      log_cb(level, "[D3D12] %s\n", msg);
}

/* ---- methods that return structs ------------------------------------
 * They do it through a hidden pointer after This, which not every C
 * compiler or version of d3d12.h agrees on. */

typedef void (STDMETHODCALLTYPE *d12_cpu_start_t)(ID3D12DescriptorHeap*,
      D3D12_CPU_DESCRIPTOR_HANDLE*);
typedef void (STDMETHODCALLTYPE *d12_gpu_start_t)(ID3D12DescriptorHeap*,
      D3D12_GPU_DESCRIPTOR_HANDLE*);
typedef void (STDMETHODCALLTYPE *d12_allocation_info_t)(ID3D12Device*,
      D3D12_RESOURCE_ALLOCATION_INFO*, UINT, UINT,
      const D3D12_RESOURCE_DESC*);

static D3D12_CPU_DESCRIPTOR_HANDLE d12_cpu_handle(ID3D12DescriptorHeap *heap,
      size_t offset)
{
   D3D12_CPU_DESCRIPTOR_HANDLE handle;
   ((d12_cpu_start_t)heap->lpVtbl->GetCPUDescriptorHandleForHeapStart)(
      heap, &handle);
   handle.ptr += offset;
   return handle;
}

static D3D12_GPU_DESCRIPTOR_HANDLE d12_gpu_handle(ID3D12DescriptorHeap *heap,
      size_t offset)
{
   D3D12_GPU_DESCRIPTOR_HANDLE handle;
   ((d12_gpu_start_t)heap->lpVtbl->GetGPUDescriptorHandleForHeapStart)(
      heap, &handle);
   handle.ptr += offset;
   return handle;
}

static D3D12_RESOURCE_ALLOCATION_INFO d12_allocation_info(
      const D3D12_RESOURCE_DESC *desc)
{
   D3D12_RESOURCE_ALLOCATION_INFO info;
   ((d12_allocation_info_t)d12.dev->lpVtbl->GetResourceAllocationInfo)(
      d12.dev, &info, 0, 1, desc);
   return info;
}

/* ---- resources ------------------------------------------------------ */

static void d12_texture_desc(D3D12_RESOURCE_DESC *desc, unsigned width,
      unsigned height, unsigned mips, DXGI_FORMAT format,
      D3D12_RESOURCE_FLAGS flags)
{
   memset(desc, 0, sizeof(*desc));
   desc->Dimension        = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
   desc->Width            = width;
   desc->Height           = height;
   desc->DepthOrArraySize = 1;
   desc->MipLevels        = (UINT16)mips;
   desc->Format           = format;
   desc->SampleDesc.Count = 1;
   desc->Flags            = flags;
}

static ID3D12Resource *d12_resource_new(D3D12_HEAP_TYPE type,
      const D3D12_RESOURCE_DESC *desc, D3D12_RESOURCE_STATES state,
      const D3D12_CLEAR_VALUE *clear)
{
   D3D12_HEAP_PROPERTIES heap;
   ID3D12Resource *res = NULL;

   memset(&heap, 0, sizeof(heap));
   heap.Type = type;
   if (FAILED(ID3D12Device_CreateCommittedResource(d12.dev, &heap,
               D3D12_HEAP_FLAG_NONE, desc, state, clear,
               &d12_iid_resource, (void**)&res)))
      return NULL;
   return res;
}

/* In an upload heap, mapped at *map for as long as it lives, or else in
 * video memory */
static ID3D12Resource *d12_buffer_new(UINT64 size, void **map)
{
   D3D12_RESOURCE_DESC desc;
   D3D12_RANGE none;
   ID3D12Resource *res;

   memset(&desc, 0, sizeof(desc));
   desc.Dimension        = D3D12_RESOURCE_DIMENSION_BUFFER;
   desc.Width            = size;
   desc.Height           = 1;
   desc.DepthOrArraySize = 1;
   desc.MipLevels        = 1;
   desc.SampleDesc.Count = 1;
   desc.Layout           = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;

   res = d12_resource_new(
         map ? D3D12_HEAP_TYPE_UPLOAD : D3D12_HEAP_TYPE_DEFAULT, &desc,
         map ? D3D12_RESOURCE_STATE_GENERIC_READ : D3D12_RESOURCE_STATE_COMMON,
         NULL);
   none.Begin = 0;
   none.End   = 0;
   if (res && map && FAILED(ID3D12Resource_Map(res, 0, &none, map)))
      D3D_RELEASE(res);
   return res;
}

static ID3D12DescriptorHeap *d12_heap_new(D3D12_DESCRIPTOR_HEAP_TYPE type,
      UINT count, bool visible)
{
   D3D12_DESCRIPTOR_HEAP_DESC desc;
   ID3D12DescriptorHeap *heap = NULL;

   memset(&desc, 0, sizeof(desc));
   desc.Type           = type;
   desc.NumDescriptors = count;
   if (visible)
      desc.Flags       = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
   if (FAILED(ID3D12Device_CreateDescriptorHeap(d12.dev, &desc,
               &d12_iid_descriptor_heap, (void**)&heap)))
      return NULL;
   return heap;
}

static void d12_transition(D3D12_RESOURCE_BARRIER *barrier,
      ID3D12Resource *res, UINT subresource, D3D12_RESOURCE_STATES before,
      D3D12_RESOURCE_STATES after)
{
   memset(barrier, 0, sizeof(*barrier));
   barrier->Type                   = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
   barrier->Transition.pResource   = res;
   barrier->Transition.Subresource = subresource;
   barrier->Transition.StateBefore = before;
   barrier->Transition.StateAfter  = after;
}

/* ---- submitting and waiting ----------------------------------------- */

static bool d12_begin(ID3D12CommandAllocator *allocator)
{
   return SUCCEEDED(ID3D12CommandAllocator_Reset(allocator))
      && SUCCEEDED(ID3D12GraphicsCommandList_Reset(d12.cmd, allocator, NULL));
}

/* The fence value that says it is done, 0 on failure */
static UINT64 d12_submit(void)
{
   ID3D12CommandList *list = (ID3D12CommandList*)d12.cmd;
   if (FAILED(ID3D12GraphicsCommandList_Close(d12.cmd)))
      return 0;
   ID3D12CommandQueue_ExecuteCommandLists(d12.queue, 1, &list);
   if (FAILED(ID3D12CommandQueue_Signal(d12.queue, d12.fence,
               d12.fence_value + 1)))
      return 0;
   return ++d12.fence_value;
}

static void d12_wait(UINT64 value)
{
   /* Without an event it returns once the value is reached. */
   if (value && ID3D12Fence_GetCompletedValue(d12.fence) < value)
      ID3D12Fence_SetEventOnCompletion(d12.fence, value, NULL);
}

/* Lets go of what the upload was made from. Without wait, only if the GPU
 * is through with it. */
static void d12_finish_upload(bool wait)
{
   unsigned i;

   if (d12.uploading)
   {
      if (wait)
         d12_wait(d12.upload_value);
      else if (ID3D12Fence_GetCompletedValue(d12.fence) < d12.upload_value)
         return;
      d12.uploading = false;
   }
   D3D_RELEASE(d12.vertices_upload);
   D3D_RELEASE(d12.materials_upload);
   for (i = 0; i < d12.num_textures; i++)
      D3D_RELEASE(d12.textures[i].upload);
}

/* ---- textures ------------------------------------------------------- */

/* struct texture_sink: the decoder writes to the upload heap. */
static uint8_t *d12_texture_begin(void *userdata, unsigned width,
      unsigned height, size_t *pitch)
{
   D3D12_PLACED_SUBRESOURCE_FOOTPRINT layout;
   UINT64 size             = 0;
   void *map               = NULL;
   struct d12_texture *tex = (struct d12_texture*)userdata;
   unsigned mips           = d12.nearest
      ? 1 : texture_mip_count(width, height);

   D3D_RELEASE(tex->upload);
   d12_texture_desc(&tex->desc, width, height, mips,
         DXGI_FORMAT_R8G8B8A8_UNORM, mips > 1
         ? D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS
         : D3D12_RESOURCE_FLAG_NONE);
   ID3D12Device_GetCopyableFootprints(d12.dev, &tex->desc, 0, 1, 0, &layout,
         NULL, NULL, &size);
   if (!(tex->upload = d12_buffer_new(size, &map)))
      return NULL;
   *pitch = layout.Footprint.RowPitch;
   return (uint8_t*)map;
}

/* From the file's own bytes to the upload heap, whose rows are aligned.
 * False for what the device does not take. */
static bool d12_texture_compressed(struct d12_texture *tex)
{
   unsigned i;
   DXGI_FORMAT format;
   D3D12_PLACED_SUBRESOURCE_FOOTPRINT layouts[IMAGE_MAX_MIPS];
   UINT rows[IMAGE_MAX_MIPS];
   UINT64 row_sizes[IMAGE_MAX_MIPS];
   UINT64 size                         = 0;
   void *map                           = NULL;
   const struct texture_compressed *tc = tex->img.compressed;

   switch (tc->format)
   {
      case TEXTURE_GPU_FORMAT_BC1:
         format = DXGI_FORMAT_BC1_UNORM;
         break;
      case TEXTURE_GPU_FORMAT_BC2:
         format = DXGI_FORMAT_BC2_UNORM;
         break;
      case TEXTURE_GPU_FORMAT_BC3:
         format = DXGI_FORMAT_BC3_UNORM;
         break;
      case TEXTURE_GPU_FORMAT_BC4:
         format = DXGI_FORMAT_BC4_UNORM;
         break;
      case TEXTURE_GPU_FORMAT_BC5:
         format = DXGI_FORMAT_BC5_UNORM;
         break;
      case TEXTURE_GPU_FORMAT_BC7:
         format = DXGI_FORMAT_BC7_UNORM;
         break;
      default:
         return false;
   }
   if (     (tc->mips[0].width & 3) || (tc->mips[0].height & 3)
         || tc->num_mips > IMAGE_MAX_MIPS)
      return false;

   d12_texture_desc(&tex->desc, tc->mips[0].width, tc->mips[0].height,
         tc->num_mips, format, D3D12_RESOURCE_FLAG_NONE);
   ID3D12Device_GetCopyableFootprints(d12.dev, &tex->desc, 0, tc->num_mips,
         0, layouts, rows, row_sizes, &size);
   if (!(tex->upload = d12_buffer_new(size, &map)))
      return false;

   for (i = 0; i < tc->num_mips; i++)
   {
      UINT y;
      size_t row         = (size_t)row_sizes[i];
      uint8_t *dst       = (uint8_t*)map + layouts[i].Offset;
      const uint8_t *src = (const uint8_t*)tc->mips[i].data;
      for (y = 0; y < rows[i]; y++)
         memcpy(dst + (size_t)y * layouts[i].Footprint.RowPitch,
               src + y * row, row);
   }
   tex->compressed = true;
   return true;
}

static bool d12_texture_load(struct d12_texture *tex, const char *path,
      bool *translucent)
{
   struct texture_sink sink;
   enum texture_result result;

   memset(&sink, 0, sizeof(sink));
   sink.begin           = d12_texture_begin;
   sink.userdata        = tex;
   sink.rgba            = true;
   sink.mipmap          = !d12.nearest;
   sink.want_compressed = true;

   result = texture_load(path, &sink, &tex->img);
   if (result == TEXTURE_COMPRESSED)
   {
      if (d12_texture_compressed(tex))
         image_texture_free(&tex->img);
      else if (!texture_decompress(&tex->img, &sink))
         result = TEXTURE_FAILED;
   }
   *translucent = sink.translucent;
   if (result == TEXTURE_FAILED)
      D3D_RELEASE(tex->upload);
   return tex->upload != NULL;
}

/* The textures, all in one heap */
static bool d12_create_textures(void)
{
   unsigned i;
   D3D12_HEAP_DESC desc;

   memset(&desc, 0, sizeof(desc));
   for (i = 0; i < d12.num_textures; i++)
   {
      D3D12_RESOURCE_ALLOCATION_INFO info;
      struct d12_texture *tex = &d12.textures[i];
      if (!tex->upload)
         continue;
      info             = d12_allocation_info(&tex->desc);
      tex->offset      = (desc.SizeInBytes + info.Alignment - 1)
         / info.Alignment * info.Alignment;
      desc.SizeInBytes = tex->offset + info.SizeInBytes;
   }
   desc.Properties.Type = D3D12_HEAP_TYPE_DEFAULT;
   desc.Flags           = D3D12_HEAP_FLAG_ALLOW_ONLY_NON_RT_DS_TEXTURES;
   if (FAILED(ID3D12Device_CreateHeap(d12.dev, &desc, &d12_iid_heap,
               (void**)&d12.textures_heap)))
      return false;

   for (i = 0; i < d12.num_textures; i++)
   {
      struct d12_texture *tex = &d12.textures[i];
      if (tex->upload && FAILED(ID3D12Device_CreatePlacedResource(d12.dev,
                  d12.textures_heap, tex->offset, &tex->desc,
                  D3D12_RESOURCE_STATE_COPY_DEST, NULL, &d12_iid_resource,
                  (void**)&tex->res)))
         return false;
   }
   return true;
}

/* View i of the scene's heap: first one for each texture, then two for
 * each level of a mip chain to be made */
static size_t d12_view(unsigned i)
{
   return (size_t)i * d12.view_stride;
}

static bool d12_create_views(void)
{
   unsigned i;
   unsigned count = d12.num_textures;

   for (i = 0; i < d12.num_textures; i++)
      if (d12.textures[i].upload && !d12.textures[i].compressed)
         count += (d12.textures[i].desc.MipLevels - 1) * 2;
   if (!(d12.view_heap = d12_heap_new(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV,
               count, true)))
      return false;
   for (i = 0; i < d12.num_textures; i++)
      if (d12.textures[i].res)
         ID3D12Device_CreateShaderResourceView(d12.dev, d12.textures[i].res,
               NULL, d12_cpu_handle(d12.view_heap, d12_view(i)));
   return true;
}

static void d12_record_copy(const struct d12_texture *tex)
{
   unsigned i;
   D3D12_PLACED_SUBRESOURCE_FOOTPRINT layouts[IMAGE_MAX_MIPS];
   unsigned mips = tex->compressed ? tex->desc.MipLevels : 1;

   ID3D12Device_GetCopyableFootprints(d12.dev, &tex->desc, 0, mips, 0,
         layouts, NULL, NULL, NULL);
   for (i = 0; i < mips; i++)
   {
      D3D12_TEXTURE_COPY_LOCATION dst, src;
      memset(&dst, 0, sizeof(dst));
      memset(&src, 0, sizeof(src));
      dst.pResource        = tex->res;
      dst.Type             = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
      dst.SubresourceIndex = i;
      src.pResource        = tex->upload;
      src.Type             = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
      src.PlacedFootprint  = layouts[i];
      ID3D12GraphicsCommandList_CopyTextureRegion(d12.cmd, &dst, 0, 0, 0,
            &src, NULL);
   }
}

/* Each level from the one before it, *view being the next free one */
static void d12_record_mipmaps(const struct d12_texture *tex, unsigned *view)
{
   unsigned i;
   D3D12_RESOURCE_BARRIER barriers[2];
   unsigned width  = (unsigned)tex->desc.Width;
   unsigned height = tex->desc.Height;

   for (i = 1; i < tex->desc.MipLevels; i++)
   {
      float texel[2];
      D3D12_SHADER_RESOURCE_VIEW_DESC srv;
      D3D12_UNORDERED_ACCESS_VIEW_DESC uav;

      memset(&srv, 0, sizeof(srv));
      srv.Format                    = tex->desc.Format;
      srv.ViewDimension             = D3D12_SRV_DIMENSION_TEXTURE2D;
      srv.Shader4ComponentMapping   = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
      srv.Texture2D.MostDetailedMip = i - 1;
      srv.Texture2D.MipLevels       = 1;
      memset(&uav, 0, sizeof(uav));
      uav.Format                    = tex->desc.Format;
      uav.ViewDimension             = D3D12_UAV_DIMENSION_TEXTURE2D;
      uav.Texture2D.MipSlice        = i;
      ID3D12Device_CreateShaderResourceView(d12.dev, tex->res, &srv,
            d12_cpu_handle(d12.view_heap, d12_view(*view)));
      ID3D12Device_CreateUnorderedAccessView(d12.dev, tex->res, NULL, &uav,
            d12_cpu_handle(d12.view_heap, d12_view(*view + 1)));

      d12_transition(&barriers[0], tex->res, i - 1, i == 1
            ? D3D12_RESOURCE_STATE_COPY_DEST
            : D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
            D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
      d12_transition(&barriers[1], tex->res, i,
            D3D12_RESOURCE_STATE_COPY_DEST,
            D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
      ID3D12GraphicsCommandList_ResourceBarrier(d12.cmd, 2, barriers);

      width    = width  > 1 ? width  / 2 : 1;
      height   = height > 1 ? height / 2 : 1;
      texel[0] = 1.0f / width;
      texel[1] = 1.0f / height;
      ID3D12GraphicsCommandList_SetComputeRoot32BitConstants(d12.cmd,
            D12_ROOT_MIPMAP_PARAMS, 2, texel, 0);
      ID3D12GraphicsCommandList_SetComputeRootDescriptorTable(d12.cmd,
            D12_ROOT_MIPMAP_VIEWS,
            d12_gpu_handle(d12.view_heap, d12_view(*view)));
      ID3D12GraphicsCommandList_Dispatch(d12.cmd, (width + 7) / 8,
            (height + 7) / 8, 1);
      *view += 2;

      /* Through with the level read from */
      d12_transition(&barriers[0], tex->res, i - 1,
            D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE,
            D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
      ID3D12GraphicsCommandList_ResourceBarrier(d12.cmd, 1, barriers);
   }
   d12_transition(&barriers[0], tex->res, tex->desc.MipLevels - 1,
         D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
         D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
   ID3D12GraphicsCommandList_ResourceBarrier(d12.cmd, 1, barriers);
}

/* ---- the scene ------------------------------------------------------ */

/* First, for the GPU to be done with the textures too */
static void d12_free_geometry(void)
{
   /* Everything submitted uses it. */
   d12_wait(d12.fence_value);
   d12_finish_upload(true);

   D3D_RELEASE(d12.vertices);
   D3D_RELEASE(d12.materials);
   free(d12.parts);
   d12.parts     = NULL;
   d12.num_parts = 0;
}

static void d12_free_textures(void)
{
   unsigned i;
   for (i = 0; i < d12.num_textures; i++)
      D3D_RELEASE(d12.textures[i].res);
   D3D_RELEASE(d12.textures_heap);
   D3D_RELEASE(d12.view_heap);
   free(d12.textures);
   d12.textures     = NULL;
   d12.num_textures = 0;
}

static void d12_free_scene(void)
{
   d12_free_geometry();
   d12_free_textures();
}

static struct obj_vertex *d12_scene_begin(unsigned max_vertices,
      unsigned num_instances)
{
   void *map = NULL;

   if (!d12.inited)
      return NULL;
   d12_free_geometry();
   d12.vertices_size   = (UINT)RENDER_SCENE_SIZE(max_vertices, num_instances);
   d12.instances       = (UINT)RENDER_SCENE_SIZE(max_vertices, 0);
   d12.vertices        = d12_buffer_new(d12.vertices_size, NULL);
   d12.vertices_upload = d12_buffer_new(d12.vertices_size, &map);
   if (d12.vertices && d12.vertices_upload)
      return (struct obj_vertex*)map;
   d12_free_scene();
   return NULL;
}

static bool d12_create_parts(const struct obj_scene *scene,
      const bool *loaded)
{
   unsigned i, j;
   D3D12_GPU_VIRTUAL_ADDRESS address;
   void *map   = NULL;
   UINT64 size = (UINT64)scene->num_parts * D12_MATERIAL_STRIDE;

   d12.materials        = d12_buffer_new(size, NULL);
   d12.materials_upload = d12_buffer_new(size, &map);
   if (!d12.materials || !d12.materials_upload)
      return false;
   address = ID3D12Resource_GetGPUVirtualAddress(d12.materials);

   for (i = 0; i < scene->num_parts; i++)
   {
      unsigned maps[2];
      struct render_material material;
      const struct obj_part *part = &scene->parts[i];
      struct d12_part *out        = &d12.parts[i];

      render_fill_material(&material, scene, part, loaded);
      memcpy((uint8_t*)map + i * D12_MATERIAL_STRIDE, &material,
            sizeof(material));
      render_pick_textures(scene, part, loaded, &maps[0], &maps[1]);
      for (j = 0; j < 2; j++)
         out->maps[j] = d12_gpu_handle(d12.view_heap, d12_view(maps[j]));
      out->material = address + i * D12_MATERIAL_STRIDE;
      out->first    = part->first;
      out->count    = part->count;
      out->first_instance = part->first_instance;
      out->num_instances  = part->num_instances;
      out->blend          = render_part_blends(scene, part);
   }
   return true;
}

/* One submit for everything, waited for by nobody: the frames come after
 * it on the queue. */
static bool d12_upload_scene(const struct obj_scene *scene)
{
   unsigned i;
   D3D12_RESOURCE_BARRIER barrier;
   unsigned view = d12.num_textures;

   if (!d12_begin(d12.upload_allocator))
      return false;

   /* Buffers become what they are used as by themselves, here and in the
    * frames after. */
   ID3D12GraphicsCommandList_CopyBufferRegion(d12.cmd, d12.vertices, 0,
         d12.vertices_upload, 0, d12.vertices_size);
   ID3D12GraphicsCommandList_CopyBufferRegion(d12.cmd, d12.materials, 0,
         d12.materials_upload, 0,
         (UINT64)scene->num_parts * D12_MATERIAL_STRIDE);

   ID3D12GraphicsCommandList_SetDescriptorHeaps(d12.cmd, 1, &d12.view_heap);
   ID3D12GraphicsCommandList_SetComputeRootSignature(d12.cmd,
         d12.mipmap_rootsig);
   ID3D12GraphicsCommandList_SetPipelineState(d12.cmd, d12.mipmap_pipeline);

   for (i = 0; i < d12.num_textures; i++)
   {
      const struct d12_texture *tex = &d12.textures[i];
      if (!tex->upload)
         continue;
      d12_record_copy(tex);
      if (!tex->compressed && tex->desc.MipLevels > 1)
      {
         d12_record_mipmaps(tex, &view);
         continue;
      }
      d12_transition(&barrier, tex->res,
            D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
            D3D12_RESOURCE_STATE_COPY_DEST,
            D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
      ID3D12GraphicsCommandList_ResourceBarrier(d12.cmd, 1, &barrier);
   }

   d12.upload_value = d12_submit();
   d12.uploading    = d12.upload_value != 0;
   return d12.uploading;
}

static bool d12_load_textures(const struct obj_scene *scene)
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
      if (     !d12_texture_load(&d12.textures[i], path,
                  &scene->textures[i].translucent)
            && log_cb)
         log_cb(RETRO_LOG_ERROR, "[D3D12] Failed to load texture: %s\n", path);
   }
   if (!(white = d12_texture_begin(&d12.textures[scene->num_textures], 1, 1,
               &pitch)))
      return false;
   memset(white, 0xff, 4);

   return d12_create_textures() && d12_create_views();
}

static bool d12_scene_end(const struct obj_scene *scene)
{
   bool *loaded = NULL;
   unsigned i;
   bool ret     = false;
   bool keep    = scene && scene->keep_textures && d12.textures
      && d12.num_textures == scene->num_textures + 1;

   if (scene)
   {
      if (!keep)
      {
         d12_free_textures();
         d12.textures = (struct d12_texture*)
            calloc(scene->num_textures + 1, sizeof(*d12.textures));
      }
      d12.parts    = (struct d12_part*)
         calloc(scene->num_parts, sizeof(*d12.parts));
      loaded       = (bool*)calloc(scene->num_textures + 1, sizeof(*loaded));
   }
   if (loaded && d12.textures && d12.parts)
   {
      d12.num_textures = scene->num_textures + 1;
      d12.nearest      = scene->nearest;
      ret              = keep || d12_load_textures(scene);
      for (i = 0; i < scene->num_textures; i++)
         loaded[i]     = d12.textures[i].res != NULL;
      ret              = ret && d12_create_parts(scene, loaded)
         && d12_upload_scene(scene);
   }
   free(loaded);

   if (ret)
      d12.num_parts = scene->num_parts;
   else
      d12_free_scene();
   return ret;
}

/* ---- the renderer --------------------------------------------------- */

/* Asks for version 2 of the render interface, where the frame is not
 * copied and each side says when it is done with it. */
static bool d12_negotiate(retro_environment_t environ_cb)
{
   static struct retro_hw_render_context_negotiation_interface_d3d12 nego;
   struct retro_hw_render_context_negotiation_interface probe;

   probe.interface_type    =
      RETRO_HW_RENDER_CONTEXT_NEGOTIATION_INTERFACE_D3D12;
   probe.interface_version = 0;
   if (     !environ_cb(
               RETRO_ENVIRONMENT_GET_HW_RENDER_CONTEXT_NEGOTIATION_INTERFACE_SUPPORT,
               &probe)
         || probe.interface_version < 1)
      return false;

   nego.interface_type               =
      RETRO_HW_RENDER_CONTEXT_NEGOTIATION_INTERFACE_D3D12;
   nego.interface_version            =
      RETRO_HW_RENDER_CONTEXT_NEGOTIATION_INTERFACE_D3D12_VERSION;
   nego.max_render_interface_version =
      RETRO_HW_RENDER_INTERFACE_D3D12_VERSION_2;
   return environ_cb(
         RETRO_ENVIRONMENT_SET_HW_RENDER_CONTEXT_NEGOTIATION_INTERFACE, &nego);
}

/* The samplers are part of it. */
static ID3D12RootSignature *d12_rootsig(enum render_mode mode)
{
   return mode == RENDER_MODE_IMAGE
      ? d12.mesh_nearest_rootsig : d12.mesh_rootsig;
}

static bool d12_init_pipelines(void)
{
   /* The names spirv-cross gives them, by location */
   static const D3D12_INPUT_ELEMENT_DESC elements[] = {
      { "TEXCOORD", 0, DXGI_FORMAT_R32G32B32_FLOAT, 0,
         offsetof(struct obj_vertex, vert),
         D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0 },
      { "TEXCOORD", 1, DXGI_FORMAT_R32G32B32_FLOAT, 0,
         offsetof(struct obj_vertex, normal),
         D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0 },
      { "TEXCOORD", 2, DXGI_FORMAT_R32G32_FLOAT, 0,
         offsetof(struct obj_vertex, tex),
         D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0 },
      { "TEXCOORD", 3, DXGI_FORMAT_R32G32B32_FLOAT, 1, 0,
         D3D12_INPUT_CLASSIFICATION_PER_INSTANCE_DATA, 1 }
   };
   unsigned i;
   D3D12_GRAPHICS_PIPELINE_STATE_DESC mesh;
   D3D12_COMPUTE_PIPELINE_STATE_DESC mipmap;
   D3D12_SHADER_BYTECODE frag[RENDER_MODE_COUNT];

   frag[RENDER_MODE_MODEL].pShaderBytecode         = mesh_frag0_dxil;
   frag[RENDER_MODE_MODEL].BytecodeLength          = sizeof(mesh_frag0_dxil);
   frag[RENDER_MODE_MODEL_DISCARD].pShaderBytecode = mesh_frag1_dxil;
   frag[RENDER_MODE_MODEL_DISCARD].BytecodeLength  = sizeof(mesh_frag1_dxil);
   frag[RENDER_MODE_SCENE].pShaderBytecode         = mesh_frag2_dxil;
   frag[RENDER_MODE_SCENE].BytecodeLength          = sizeof(mesh_frag2_dxil);
   frag[RENDER_MODE_IMAGE].pShaderBytecode         = mesh_frag3_dxil;
   frag[RENDER_MODE_IMAGE].BytecodeLength          = sizeof(mesh_frag3_dxil);

   if (     FAILED(ID3D12Device_CreateRootSignature(d12.dev, 0, mesh_rootsig,
                  sizeof(mesh_rootsig), &d12_iid_root_signature,
                  (void**)&d12.mesh_rootsig))
         || FAILED(ID3D12Device_CreateRootSignature(d12.dev, 0,
                  mesh_nearest_rootsig, sizeof(mesh_nearest_rootsig),
                  &d12_iid_root_signature,
                  (void**)&d12.mesh_nearest_rootsig))
         || FAILED(ID3D12Device_CreateRootSignature(d12.dev, 0,
                  mipmap_rootsig, sizeof(mipmap_rootsig),
                  &d12_iid_root_signature, (void**)&d12.mipmap_rootsig)))
      return false;

   memset(&mesh, 0, sizeof(mesh));
   mesh.VS.pShaderBytecode                    = mesh_vert_dxil;
   mesh.VS.BytecodeLength                     = sizeof(mesh_vert_dxil);
   mesh.BlendState.RenderTarget[0].BlendOp        = D3D12_BLEND_OP_ADD;
   mesh.BlendState.RenderTarget[0].SrcBlendAlpha  = D3D12_BLEND_ONE;
   mesh.BlendState.RenderTarget[0].BlendOpAlpha   = D3D12_BLEND_OP_ADD;
   mesh.BlendState.RenderTarget[0].LogicOp        = D3D12_LOGIC_OP_NOOP;
   mesh.BlendState.RenderTarget[0].RenderTargetWriteMask =
      D3D12_COLOR_WRITE_ENABLE_ALL;
   mesh.SampleMask                            = 0xffffffff;
   mesh.RasterizerState.FillMode              = D3D12_FILL_MODE_SOLID;
   mesh.RasterizerState.CullMode              = D3D12_CULL_MODE_BACK;
   mesh.RasterizerState.FrontCounterClockwise = TRUE;
   mesh.RasterizerState.DepthClipEnable       = TRUE;
   mesh.DepthStencilState.DepthEnable         = TRUE;
   mesh.DepthStencilState.DepthWriteMask      = D3D12_DEPTH_WRITE_MASK_ALL;
   mesh.DepthStencilState.DepthFunc           = D3D12_COMPARISON_FUNC_LESS;
   mesh.InputLayout.pInputElementDescs        = elements;
   mesh.InputLayout.NumElements               = ARRAY_SIZE(elements);
   mesh.PrimitiveTopologyType                 =
      D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
   mesh.NumRenderTargets                      = 1;
   mesh.RTVFormats[0]                         = D12_COLOR_FORMAT;
   mesh.DSVFormat                             = D12_DEPTH_FORMAT;
   mesh.SampleDesc.Count                      = 1;
   for (i = 0; i < RENDER_MODE_COUNT * 2; i++)
   {
      D3D12_RENDER_TARGET_BLEND_DESC *blend =
         &mesh.BlendState.RenderTarget[0];
      unsigned mode         = i / 2;
      bool blended          = (i & 1) != 0;

      mesh.PS               = frag[mode];
      mesh.pRootSignature   = d12_rootsig((enum render_mode)mode);
      blend->BlendEnable    = blended;
      blend->SrcBlend       = blended
         ? D3D12_BLEND_SRC_ALPHA : D3D12_BLEND_ONE;
      blend->DestBlend      = blended
         ? D3D12_BLEND_INV_SRC_ALPHA : D3D12_BLEND_ZERO;
      blend->DestBlendAlpha = blended
         ? D3D12_BLEND_INV_SRC_ALPHA : D3D12_BLEND_ZERO;
      if (FAILED(ID3D12Device_CreateGraphicsPipelineState(d12.dev, &mesh,
                  &d12_iid_pipeline_state, (void**)&d12.mesh_pipelines[mode][blended])))
         return false;
   }

   memset(&mipmap, 0, sizeof(mipmap));
   mipmap.pRootSignature     = d12.mipmap_rootsig;
   mipmap.CS.pShaderBytecode = mipmap_comp_dxil;
   mipmap.CS.BytecodeLength  = sizeof(mipmap_comp_dxil);
   return SUCCEEDED(ID3D12Device_CreateComputePipelineState(d12.dev, &mipmap,
            &d12_iid_pipeline_state, (void**)&d12.mipmap_pipeline));
}

static ID3D12CommandAllocator *d12_allocator_new(void)
{
   ID3D12CommandAllocator *allocator = NULL;
   if (FAILED(ID3D12Device_CreateCommandAllocator(d12.dev,
               D3D12_COMMAND_LIST_TYPE_DIRECT, &d12_iid_command_allocator,
               (void**)&allocator)))
      return NULL;
   return allocator;
}

static bool d12_init_objects(void)
{
   void *map = NULL;

   if (     FAILED(ID3D12Device_CreateFence(d12.dev, 0, D3D12_FENCE_FLAG_NONE,
                  &d12_iid_fence, (void**)&d12.fence))
         || !(d12.upload_allocator = d12_allocator_new())
         || FAILED(ID3D12Device_CreateCommandList(d12.dev, 0,
                  D3D12_COMMAND_LIST_TYPE_DIRECT, d12.upload_allocator, NULL,
                  &d12_iid_command_list, (void**)&d12.cmd))
         || FAILED(ID3D12GraphicsCommandList_Close(d12.cmd)))
      return false;

   d12.rtv_stride  = ID3D12Device_GetDescriptorHandleIncrementSize(d12.dev,
         D3D12_DESCRIPTOR_HEAP_TYPE_RTV);
   d12.view_stride = ID3D12Device_GetDescriptorHandleIncrementSize(d12.dev,
         D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
   d12.rtv_heap    = d12_heap_new(D3D12_DESCRIPTOR_HEAP_TYPE_RTV,
         D3D_MAX_SLOTS, false);
   d12.dsv_heap    = d12_heap_new(D3D12_DESCRIPTOR_HEAP_TYPE_DSV, 1, false);
   d12.lighting    = d12_buffer_new(
         D12_CONSTANTS_STRIDE * D3D_MAX_SLOTS * RENDER_MAX_PASSES, &map);
   d12.lighting_map = (uint8_t*)map;
   return d12.rtv_heap && d12.dsv_heap && d12.lighting;
}

static void d12_destroy(void)
{
   unsigned i;

   if (!d12.iface)
      return;
   if (d12.fence)
      d12_free_scene();
   for (i = 0; i < D3D_MAX_SLOTS; i++)
   {
      D3D_RELEASE(d12.slots[i].color);
      D3D_RELEASE(d12.slots[i].allocator);
   }
   for (i = 0; i < RENDER_MODE_COUNT; i++)
   {
      D3D_RELEASE(d12.mesh_pipelines[i][0]);
      D3D_RELEASE(d12.mesh_pipelines[i][1]);
   }
   D3D_RELEASE(d12.mipmap_pipeline);
   D3D_RELEASE(d12.mesh_rootsig);
   D3D_RELEASE(d12.mesh_nearest_rootsig);
   D3D_RELEASE(d12.mipmap_rootsig);
   D3D_RELEASE(d12.depth);
   D3D_RELEASE(d12.lighting);
   D3D_RELEASE(d12.rtv_heap);
   D3D_RELEASE(d12.dsv_heap);
   D3D_RELEASE(d12.cmd);
   D3D_RELEASE(d12.upload_allocator);
   D3D_RELEASE(d12.fence);
   memset(&d12, 0, sizeof(d12));
}

static bool d12_init(retro_environment_t environ_cb)
{
   const struct retro_hw_render_interface_d3d12 *iface = NULL;

   d12_destroy();

   if (     !environ_cb(RETRO_ENVIRONMENT_GET_HW_RENDER_INTERFACE,
               (void*)&iface)
         || !iface
         || iface->interface_type != RETRO_HW_RENDER_INTERFACE_D3D12
         || iface->interface_version < RETRO_HW_RENDER_INTERFACE_D3D12_VERSION)
   {
      d12_log(RETRO_LOG_ERROR, "No usable render interface.");
      return false;
   }

   d12.iface  = iface;
   d12.dev    = iface->device;
   d12.queue  = iface->queue;
   d12.fenced = iface->interface_version
      >= RETRO_HW_RENDER_INTERFACE_D3D12_VERSION_2;

   if (!d12_init_objects() || !d12_init_pipelines())
   {
      d12_log(RETRO_LOG_ERROR, "Failed to create renderer objects.");
      d12_destroy();
      return false;
   }
   d12.inited = true;
   return true;
}

static bool d12_ensure_depth(unsigned width, unsigned height)
{
   D3D12_RESOURCE_DESC desc;
   D3D12_CLEAR_VALUE clear;

   if (d12.depth_width == width && d12.depth_height == height)
      return true;

   /* The frames before this one draw with it. */
   d12_wait(d12.fence_value);
   D3D_RELEASE(d12.depth);
   d12.depth_width = 0;

   d12_texture_desc(&desc, width, height, 1, D12_DEPTH_FORMAT,
         D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL
         | D3D12_RESOURCE_FLAG_DENY_SHADER_RESOURCE);
   memset(&clear, 0, sizeof(clear));
   clear.Format             = D12_DEPTH_FORMAT;
   clear.DepthStencil.Depth = 1.0f;
   if (!(d12.depth = d12_resource_new(D3D12_HEAP_TYPE_DEFAULT, &desc,
               D3D12_RESOURCE_STATE_DEPTH_WRITE, &clear)))
      return false;
   ID3D12Device_CreateDepthStencilView(d12.dev, d12.depth, NULL,
         d12_cpu_handle(d12.dsv_heap, 0));
   d12.depth_width  = width;
   d12.depth_height = height;
   return true;
}

/* The slot is ours again by now. */
static bool d12_ensure_target(struct d12_slot *slot, unsigned index,
      unsigned width, unsigned height)
{
   D3D12_RESOURCE_DESC desc;
   D3D12_CLEAR_VALUE clear;

   if (!d12_ensure_depth(width, height))
      return false;
   if (!slot->allocator && !(slot->allocator = d12_allocator_new()))
      return false;
   if (slot->width == width && slot->height == height)
      return true;

   D3D_RELEASE(slot->color);
   slot->width = 0;

   d12_texture_desc(&desc, width, height, 1, D12_COLOR_FORMAT,
         D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET);
   memset(&clear, 0, sizeof(clear));
   clear.Format = D12_COLOR_FORMAT;
   memcpy(clear.Color, d12_grey, sizeof(d12_grey));
   if (!(slot->color = d12_resource_new(D3D12_HEAP_TYPE_DEFAULT, &desc,
               d12.iface->required_state, &clear)))
      return false;
   ID3D12Device_CreateRenderTargetView(d12.dev, slot->color, NULL,
         d12_cpu_handle(d12.rtv_heap, (size_t)index * d12.rtv_stride));
   slot->width  = width;
   slot->height = height;
   return true;
}

static void d12_draw_pass(const struct render_frame *frame,
      const struct render_pass *pass, size_t offset)
{
   unsigned i;
   struct render_draw draw;
   bool blended = false;
   D3D12_VIEWPORT viewport;
   D3D12_RECT scissor;
   math_matrix_4x4 clip;
   struct render_transform transform;
   struct render_lighting lighting;
   UINT64 bound[2] = { 0, 0 };

   viewport.TopLeftX = (FLOAT)pass->x;
   viewport.TopLeftY = 0.0f;
   viewport.Width    = (FLOAT)pass->width;
   viewport.Height   = (FLOAT)pass->height;
   viewport.MinDepth = 0.0f;
   viewport.MaxDepth = 1.0f;
   scissor.left      = (LONG)pass->x;
   scissor.top       = 0;
   scissor.right     = (LONG)(pass->x + pass->width);
   scissor.bottom    = (LONG)pass->height;
   ID3D12GraphicsCommandList_RSSetViewports(d12.cmd, 1, &viewport);
   ID3D12GraphicsCommandList_RSSetScissorRects(d12.cmd, 1, &scissor);

   /* Depth from 0 */
   matrix_4x4_scale(clip, 1.0f, 1.0f, 0.5f);
   MAT_ELEM_4X4(clip, 2, 3) = 0.5f;
   render_fill_transform(&transform, frame, pass, &clip);
   ID3D12GraphicsCommandList_SetGraphicsRoot32BitConstants(d12.cmd,
         D12_ROOT_TRANSFORM, sizeof(transform) / 4, &transform, 0);

   render_fill_lighting(&lighting, frame, pass);
   memcpy(d12.lighting_map + offset, &lighting, sizeof(lighting));
   ID3D12GraphicsCommandList_SetGraphicsRootConstantBufferView(d12.cmd,
         D12_ROOT_LIGHTING,
         ID3D12Resource_GetGPUVirtualAddress(d12.lighting) + offset);

   for (i = 0; render_get_draw(pass, i, d12.num_parts, &draw); i++)
   {
      const struct d12_part *part = &d12.parts[draw.part];
      if (bound[0] != part->maps[0].ptr)
      {
         bound[0] = part->maps[0].ptr;
         ID3D12GraphicsCommandList_SetGraphicsRootDescriptorTable(d12.cmd,
               D12_ROOT_DIFFUSE, part->maps[0]);
      }
      if (bound[1] != part->maps[1].ptr)
      {
         bound[1] = part->maps[1].ptr;
         ID3D12GraphicsCommandList_SetGraphicsRootDescriptorTable(d12.cmd,
               D12_ROOT_AMBIENT, part->maps[1]);
      }
      if (blended != (part->blend && frame->mode != RENDER_MODE_IMAGE))
      {
         blended = !blended;
         ID3D12GraphicsCommandList_SetPipelineState(d12.cmd,
               d12.mesh_pipelines[frame->mode][blended]);
      }
      ID3D12GraphicsCommandList_SetGraphicsRootConstantBufferView(d12.cmd,
            D12_ROOT_MATERIAL, part->material);
      ID3D12GraphicsCommandList_DrawInstanced(d12.cmd,
            draw.count ? draw.count : part->count, part->num_instances,
            part->first + draw.first, part->first_instance);
   }
   /* The next pass begins with it. */
   if (blended)
      ID3D12GraphicsCommandList_SetPipelineState(d12.cmd,
            d12.mesh_pipelines[frame->mode][0]);
}

static bool d12_draw(struct d12_slot *slot, unsigned index,
      const struct render_frame *frame)
{
   unsigned i;
   D3D12_RESOURCE_BARRIER barrier;
   D3D12_VERTEX_BUFFER_VIEW views[2];
   D3D12_CPU_DESCRIPTOR_HANDLE rtv, dsv;

   if (!d12_begin(slot->allocator))
      return false;

   rtv = d12_cpu_handle(d12.rtv_heap, (size_t)index * d12.rtv_stride);
   dsv = d12_cpu_handle(d12.dsv_heap, 0);

   d12_transition(&barrier, slot->color, 0, d12.iface->required_state,
         D3D12_RESOURCE_STATE_RENDER_TARGET);
   ID3D12GraphicsCommandList_ResourceBarrier(d12.cmd, 1, &barrier);
   ID3D12GraphicsCommandList_OMSetRenderTargets(d12.cmd, 1, &rtv, FALSE,
         &dsv);
   ID3D12GraphicsCommandList_ClearRenderTargetView(d12.cmd, rtv, d12_grey, 0,
         NULL);
   ID3D12GraphicsCommandList_ClearDepthStencilView(d12.cmd, dsv,
         D3D12_CLEAR_FLAG_DEPTH, 1.0f, 0, 0, NULL);

   ID3D12GraphicsCommandList_SetDescriptorHeaps(d12.cmd, 1, &d12.view_heap);
   ID3D12GraphicsCommandList_SetGraphicsRootSignature(d12.cmd,
         d12_rootsig(frame->mode));
   ID3D12GraphicsCommandList_SetPipelineState(d12.cmd,
         d12.mesh_pipelines[frame->mode][0]);
   ID3D12GraphicsCommandList_IASetPrimitiveTopology(d12.cmd,
         D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
   views[0].BufferLocation = ID3D12Resource_GetGPUVirtualAddress(d12.vertices);
   views[0].SizeInBytes    = d12.instances;
   views[0].StrideInBytes  = sizeof(struct obj_vertex);
   views[1].BufferLocation = views[0].BufferLocation + d12.instances;
   views[1].SizeInBytes    = d12.vertices_size - d12.instances;
   views[1].StrideInBytes  = sizeof(vec3_t);
   ID3D12GraphicsCommandList_IASetVertexBuffers(d12.cmd, 0, 2, views);

   for (i = 0; i < frame->num_passes; i++)
      d12_draw_pass(frame, &frame->passes[i],
            (index * RENDER_MAX_PASSES + i) * D12_CONSTANTS_STRIDE);

   d12_transition(&barrier, slot->color, 0,
         D3D12_RESOURCE_STATE_RENDER_TARGET, d12.iface->required_state);
   ID3D12GraphicsCommandList_ResourceBarrier(d12.cmd, 1, &barrier);

   slot->fence_value = d12_submit();
   return slot->fence_value != 0;
}

static bool d12_render(const struct render_frame *frame,
      retro_video_refresh_t video_cb)
{
   unsigned index;
   struct d12_slot *slot;
   const struct retro_hw_render_interface_d3d12 *iface = d12.iface;

   if (!d12.num_parts || !frame->width || !frame->height)
      return false;

   if (d12.fenced)
   {
      index = iface->get_sync_index(iface->handle);
      if (index >= D3D_MAX_SLOTS)
         return false;
      iface->wait_sync_index(iface->handle);
   }
   else
   {
      index        = d12.v1_index;
      d12.v1_index = (index + 1) % D12_V1_SLOTS;
   }

   slot = &d12.slots[index];
   d12_wait(slot->fence_value);
   if (d12.uploading)
      d12_finish_upload(false);

   if (     !d12_ensure_target(slot, index, frame->width, frame->height)
         || !d12_draw(slot, index, frame))
   {
      d12_log(RETRO_LOG_ERROR, "Failed to draw the frame.");
      return false;
   }

   if (d12.fenced)
      iface->set_texture_fenced(iface->handle, slot->color, D12_COLOR_FORMAT,
            d12.fence, slot->fence_value);
   else
      iface->set_texture(iface->handle, slot->color, D12_COLOR_FORMAT);
   video_cb(RETRO_HW_FRAME_BUFFER_VALID, frame->width, frame->height, 0);
   return true;
}

const struct renderer renderer_d3d12 = {
   "Direct3D 12",
   d12_negotiate,
   d12_init,
   d12_destroy,
   d12_scene_begin,
   d12_scene_end,
   d12_render
};

#endif /* HAVE_D3D12 */
