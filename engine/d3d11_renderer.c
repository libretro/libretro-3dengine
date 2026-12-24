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

#ifdef HAVE_D3D11

#define COBJMACROS

#include <stddef.h>
#include <stdlib.h>
#include <string.h>

#include <d3d11.h>
#include <retro_miscellaneous.h>
#include <libretro_d3d11.h>

#include "d3d_common.h"
#include "math3d.h"
#include "shaders/mesh_dxbc.h"
#include "../program.h"

struct d11_part
{
   ID3D11Buffer *material;
   ID3D11ShaderResourceView *maps[2]; /* borrowed from d11.textures */
   UINT first;
   UINT count;
   UINT first_instance;
   UINT num_instances;
   bool blend;
};

/* A frame's texture, one per sync index */
struct d11_slot
{
   ID3D11Texture2D *color;
   ID3D11RenderTargetView *rtv;
   ID3D11ShaderResourceView *srv; /* what version 1 hands over */
   unsigned width;
   unsigned height;
};

static struct
{
   const struct retro_hw_render_interface_d3d11 *iface;
   ID3D11Device *dev;
   ID3D11DeviceContext *ctx;
   bool shared;        /* version 2: the context is used in turns */
   bool inited;

   ID3D11VertexShader *vert;
   ID3D11PixelShader *frag[RENDER_MODE_COUNT];
   ID3D11InputLayout *layout;
   ID3D11RasterizerState *raster;
   ID3D11DepthStencilState *depth_state;
   ID3D11BlendState *blend_state;
   ID3D11SamplerState *sampler;
   ID3D11SamplerState *sampler_nearest;
   ID3D11Buffer *transform;
   ID3D11Buffer *lighting;

   struct d11_slot slots[D3D_MAX_SLOTS];
   ID3D11DepthStencilView *depth;
   unsigned depth_width;
   unsigned depth_height;

   /* The scene */
   ID3D11Buffer *vertices;
   ID3D11Buffer *vertices_staging;
   UINT instances;     /* where in vertices */
   ID3D11ShaderResourceView **textures; /* the last one is plain white */
   struct d11_part *parts;
   unsigned num_textures;
   unsigned num_parts;
   bool nearest;       /* obj_scene.nearest */
} d11;

static void d11_log(enum retro_log_level level, const char *msg)
{
   if (log_cb)
      log_cb(level, "[D3D11] %s\n", msg);
}

static void d11_lock(void)
{
   if (d11.shared)
      d11.iface->lock_context(d11.iface->handle);
}

static void d11_unlock(void)
{
   if (d11.shared)
      d11.iface->unlock_context(d11.iface->handle);
}

static ID3D11Buffer *d11_buffer_new(UINT size, D3D11_USAGE usage, UINT bind,
      const void *data)
{
   D3D11_BUFFER_DESC desc;
   D3D11_SUBRESOURCE_DATA init;
   ID3D11Buffer *buffer = NULL;

   memset(&desc, 0, sizeof(desc));
   desc.ByteWidth = size;
   desc.Usage     = usage;
   desc.BindFlags = bind;
   if (usage == D3D11_USAGE_DYNAMIC || usage == D3D11_USAGE_STAGING)
      desc.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
   memset(&init, 0, sizeof(init));
   init.pSysMem = data;
   if (FAILED(ID3D11Device_CreateBuffer(d11.dev, &desc, data ? &init : NULL,
               &buffer)))
      return NULL;
   return buffer;
}

/* ---- textures, with the context held -------------------------------- */

/* A texture on its way to video memory: the decoder writes to the mapped
 * staging one. */
struct d11_upload
{
   ID3D11Texture2D *staging;
   unsigned width;
   unsigned height;
   bool mapped;
};

static void d11_texture_desc(D3D11_TEXTURE2D_DESC *desc,
      unsigned width, unsigned height, unsigned mips, DXGI_FORMAT format)
{
   memset(desc, 0, sizeof(*desc));
   desc->Width            = width;
   desc->Height           = height;
   desc->MipLevels        = mips;
   desc->ArraySize        = 1;
   desc->Format           = format;
   desc->SampleDesc.Count = 1;
}

static uint8_t *d11_upload_begin(void *userdata, unsigned width,
      unsigned height, size_t *pitch)
{
   D3D11_TEXTURE2D_DESC desc;
   D3D11_MAPPED_SUBRESOURCE map;
   struct d11_upload *up = (struct d11_upload*)userdata;

   if (up->mapped)
      ID3D11DeviceContext_Unmap(d11.ctx, (ID3D11Resource*)up->staging, 0);
   up->mapped = false;
   D3D_RELEASE(up->staging);

   d11_texture_desc(&desc, width, height, 1, DXGI_FORMAT_R8G8B8A8_UNORM);
   desc.Usage          = D3D11_USAGE_STAGING;
   desc.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
   if (FAILED(ID3D11Device_CreateTexture2D(d11.dev, &desc, NULL,
               &up->staging)))
   {
      up->staging = NULL;
      return NULL;
   }
   if (FAILED(ID3D11DeviceContext_Map(d11.ctx, (ID3D11Resource*)up->staging,
               0, D3D11_MAP_WRITE, 0, &map)))
      return NULL;
   up->mapped = true;
   up->width  = width;
   up->height = height;
   *pitch     = map.RowPitch;
   return (uint8_t*)map.pData;
}

static ID3D11ShaderResourceView *d11_upload_end(struct d11_upload *up,
      bool loaded)
{
   ID3D11Texture2D *tex          = NULL;
   ID3D11ShaderResourceView *srv = NULL;
   bool mipmap                   = !d11.nearest;

   if (up->mapped)
      ID3D11DeviceContext_Unmap(d11.ctx, (ID3D11Resource*)up->staging, 0);
   if (loaded && up->staging)
   {
      D3D11_TEXTURE2D_DESC desc;
      d11_texture_desc(&desc, up->width, up->height, mipmap ? 0 : 1,
            DXGI_FORMAT_R8G8B8A8_UNORM);
      desc.Usage     = D3D11_USAGE_DEFAULT;
      desc.BindFlags = D3D11_BIND_SHADER_RESOURCE;
      if (mipmap)
      {
         desc.BindFlags |= D3D11_BIND_RENDER_TARGET;
         desc.MiscFlags  = D3D11_RESOURCE_MISC_GENERATE_MIPS;
      }
      if (SUCCEEDED(ID3D11Device_CreateTexture2D(d11.dev, &desc, NULL, &tex)))
      {
         if (SUCCEEDED(ID3D11Device_CreateShaderResourceView(d11.dev,
                     (ID3D11Resource*)tex, NULL, &srv)))
         {
            ID3D11DeviceContext_CopySubresourceRegion(d11.ctx,
                  (ID3D11Resource*)tex, 0, 0, 0, 0,
                  (ID3D11Resource*)up->staging, 0, NULL);
            if (mipmap)
               ID3D11DeviceContext_GenerateMips(d11.ctx, srv);
         }
         else
            srv = NULL;
         D3D_RELEASE(tex);
      }
   }
   D3D_RELEASE(up->staging);
   memset(up, 0, sizeof(*up));
   return srv;
}

/* From the file's own bytes. NULL for what the device does not take. */
static ID3D11ShaderResourceView *d11_compressed_new(
      const struct texture_compressed *tc)
{
   unsigned i;
   DXGI_FORMAT format;
   D3D11_TEXTURE2D_DESC desc;
   D3D11_SUBRESOURCE_DATA init[IMAGE_MAX_MIPS];
   ID3D11Texture2D *tex          = NULL;
   ID3D11ShaderResourceView *srv = NULL;
   unsigned block                = 16;

   switch (tc->format)
   {
      case TEXTURE_GPU_FORMAT_BC1:
         format = DXGI_FORMAT_BC1_UNORM;
         block  = 8;
         break;
      case TEXTURE_GPU_FORMAT_BC2:
         format = DXGI_FORMAT_BC2_UNORM;
         break;
      case TEXTURE_GPU_FORMAT_BC3:
         format = DXGI_FORMAT_BC3_UNORM;
         break;
      case TEXTURE_GPU_FORMAT_BC4:
         format = DXGI_FORMAT_BC4_UNORM;
         block  = 8;
         break;
      case TEXTURE_GPU_FORMAT_BC5:
         format = DXGI_FORMAT_BC5_UNORM;
         break;
      case TEXTURE_GPU_FORMAT_BC7:
         format = DXGI_FORMAT_BC7_UNORM;
         break;
      default:
         return NULL;
   }
   if (     (tc->mips[0].width & 3) || (tc->mips[0].height & 3)
         || tc->num_mips > IMAGE_MAX_MIPS)
      return NULL;

   for (i = 0; i < tc->num_mips; i++)
   {
      init[i].pSysMem          = tc->mips[i].data;
      init[i].SysMemPitch      = (tc->mips[i].width + 3) / 4 * block;
      init[i].SysMemSlicePitch = 0;
   }
   d11_texture_desc(&desc, tc->mips[0].width, tc->mips[0].height,
         tc->num_mips, format);
   desc.Usage     = D3D11_USAGE_IMMUTABLE;
   desc.BindFlags = D3D11_BIND_SHADER_RESOURCE;
   if (FAILED(ID3D11Device_CreateTexture2D(d11.dev, &desc, init, &tex)))
      return NULL;
   if (FAILED(ID3D11Device_CreateShaderResourceView(d11.dev,
               (ID3D11Resource*)tex, NULL, &srv)))
      srv = NULL;
   D3D_RELEASE(tex);
   return srv;
}

static ID3D11ShaderResourceView *d11_texture_load(const char *path,
      bool *translucent)
{
   struct texture_image img;
   struct texture_sink sink;
   struct d11_upload up;
   enum texture_result result;

   memset(&up, 0, sizeof(up));
   memset(&sink, 0, sizeof(sink));
   sink.begin           = d11_upload_begin;
   sink.userdata        = &up;
   sink.rgba            = true;
   sink.mipmap          = !d11.nearest;
   sink.want_compressed = true;

   result       = texture_load(path, &sink, &img);
   *translucent = sink.translucent;
   if (result == TEXTURE_COMPRESSED)
   {
      ID3D11ShaderResourceView *srv = d11_compressed_new(img.compressed);
      if (srv)
      {
         image_texture_free(&img);
         return srv;
      }
      if (texture_decompress(&img, &sink))
         result = TEXTURE_PIXELS;
   }
   return d11_upload_end(&up, result == TEXTURE_PIXELS);
}

static ID3D11ShaderResourceView *d11_texture_white(void)
{
   size_t pitch;
   struct d11_upload up;
   uint8_t *white;
   memset(&up, 0, sizeof(up));
   if ((white = d11_upload_begin(&up, 1, 1, &pitch)))
      memset(white, 0xff, 4);
   return d11_upload_end(&up, white != NULL);
}

/* ---- the scene, with the context held ------------------------------- */

static void d11_free_geometry(void)
{
   unsigned i;
   if (d11.parts)
      for (i = 0; i < d11.num_parts; i++)
         D3D_RELEASE(d11.parts[i].material);
   D3D_RELEASE(d11.vertices);
   D3D_RELEASE(d11.vertices_staging);
   free(d11.parts);
   d11.parts     = NULL;
   d11.num_parts = 0;
}

static void d11_free_textures(void)
{
   unsigned i;
   for (i = 0; i < d11.num_textures; i++)
      D3D_RELEASE(d11.textures[i]);
   free(d11.textures);
   d11.textures     = NULL;
   d11.num_textures = 0;
}

static void d11_free_scene(void)
{
   d11_free_geometry();
   d11_free_textures();
}

/* Holds the context until d11_scene_end(). */
static struct obj_vertex *d11_scene_begin(unsigned max_vertices,
      unsigned num_instances)
{
   D3D11_MAPPED_SUBRESOURCE map;
   UINT size = (UINT)RENDER_SCENE_SIZE(max_vertices, num_instances);

   if (!d11.inited)
      return NULL;
   d11_lock();
   d11_free_geometry();

   d11.instances        = (UINT)RENDER_SCENE_SIZE(max_vertices, 0);
   d11.vertices         = d11_buffer_new(size, D3D11_USAGE_DEFAULT,
         D3D11_BIND_VERTEX_BUFFER, NULL);
   d11.vertices_staging = d11_buffer_new(size, D3D11_USAGE_STAGING, 0, NULL);
   if (     d11.vertices && d11.vertices_staging
         && SUCCEEDED(ID3D11DeviceContext_Map(d11.ctx,
               (ID3D11Resource*)d11.vertices_staging, 0, D3D11_MAP_WRITE, 0,
               &map)))
      return (struct obj_vertex*)map.pData;

   d11_free_scene();
   d11_unlock();
   return NULL;
}

static bool d11_load_textures(const struct obj_scene *scene)
{
   unsigned i;

   for (i = 0; i < scene->num_textures; i++)
   {
      char path[PATH_MAX_LENGTH];
      if (     scene->textures[i].used
            && obj_texture_path(&scene->textures[i], path, sizeof(path))
            && !(d11.textures[i] = d11_texture_load(path,
                  &scene->textures[i].translucent))
            && log_cb)
         log_cb(RETRO_LOG_ERROR, "[D3D11] Failed to load texture: %s\n", path);
   }
   return (d11.textures[scene->num_textures] = d11_texture_white()) != NULL;
}

static bool d11_load_scene(const struct obj_scene *scene, bool *loaded)
{
   unsigned i, j;

   for (i = 0; i < scene->num_textures; i++)
      loaded[i] = d11.textures[i] != NULL;

   for (i = 0; i < scene->num_parts; i++)
   {
      unsigned maps[2];
      struct render_material material;
      const struct obj_part *part = &scene->parts[i];
      struct d11_part *out        = &d11.parts[i];

      render_fill_material(&material, scene, part, loaded);
      if (!(out->material = d11_buffer_new(sizeof(material),
                  D3D11_USAGE_IMMUTABLE, D3D11_BIND_CONSTANT_BUFFER,
                  &material)))
         return false;
      render_pick_textures(scene, part, loaded, &maps[0], &maps[1]);
      for (j = 0; j < 2; j++)
         out->maps[j] = d11.textures[maps[j]];
      out->first = part->first;
      out->count = part->count;
      out->first_instance = part->first_instance;
      out->num_instances  = part->num_instances;
      out->blend          = render_part_blends(scene, part);
   }
   return true;
}

static bool d11_scene_end(const struct obj_scene *scene)
{
   bool *loaded = NULL;
   bool ret     = false;
   bool keep    = scene && scene->keep_textures && d11.textures
      && d11.num_textures == scene->num_textures + 1;

   ID3D11DeviceContext_Unmap(d11.ctx,
         (ID3D11Resource*)d11.vertices_staging, 0);

   if (scene)
   {
      ID3D11DeviceContext_CopyResource(d11.ctx,
            (ID3D11Resource*)d11.vertices,
            (ID3D11Resource*)d11.vertices_staging);
      if (!keep)
      {
         d11_free_textures();
         d11.textures = (ID3D11ShaderResourceView**)
            calloc(scene->num_textures + 1, sizeof(*d11.textures));
      }
      d11.parts    = (struct d11_part*)
         calloc(scene->num_parts, sizeof(*d11.parts));
      loaded       = (bool*)calloc(scene->num_textures + 1, sizeof(*loaded));
   }
   D3D_RELEASE(d11.vertices_staging);

   if (loaded && d11.textures && d11.parts)
   {
      d11.num_textures = scene->num_textures + 1;
      d11.nearest      = scene->nearest;
      d11.num_parts    = scene->num_parts;
      ret              = (keep || d11_load_textures(scene))
         && d11_load_scene(scene, loaded);
   }
   free(loaded);

   if (!ret)
      d11_free_scene();
   d11_unlock();
   return ret;
}

/* ---- the renderer --------------------------------------------------- */

/* Asks for version 2 of the render interface, where the context is shared
 * in turns and the frame is not copied. */
static bool d11_negotiate(retro_environment_t environ_cb)
{
   static struct retro_hw_render_context_negotiation_interface_d3d11 nego;
   struct retro_hw_render_context_negotiation_interface probe;

   probe.interface_type    =
      RETRO_HW_RENDER_CONTEXT_NEGOTIATION_INTERFACE_D3D11;
   probe.interface_version = 0;
   if (     !environ_cb(
               RETRO_ENVIRONMENT_GET_HW_RENDER_CONTEXT_NEGOTIATION_INTERFACE_SUPPORT,
               &probe)
         || probe.interface_version < 1)
      return false;

   nego.interface_type               =
      RETRO_HW_RENDER_CONTEXT_NEGOTIATION_INTERFACE_D3D11;
   nego.interface_version            =
      RETRO_HW_RENDER_CONTEXT_NEGOTIATION_INTERFACE_D3D11_VERSION;
   nego.max_render_interface_version =
      RETRO_HW_RENDER_INTERFACE_D3D11_VERSION_2;
   return environ_cb(
         RETRO_ENVIRONMENT_SET_HW_RENDER_CONTEXT_NEGOTIATION_INTERFACE, &nego);
}

static bool d11_init_shaders(void)
{
   /* The names spirv-cross gives them, by location */
   static const D3D11_INPUT_ELEMENT_DESC elements[] = {
      { "TEXCOORD", 0, DXGI_FORMAT_R32G32B32_FLOAT, 0,
         offsetof(struct obj_vertex, vert), D3D11_INPUT_PER_VERTEX_DATA, 0 },
      { "TEXCOORD", 1, DXGI_FORMAT_R32G32B32_FLOAT, 0,
         offsetof(struct obj_vertex, normal), D3D11_INPUT_PER_VERTEX_DATA, 0 },
      { "TEXCOORD", 2, DXGI_FORMAT_R32G32_FLOAT, 0,
         offsetof(struct obj_vertex, tex), D3D11_INPUT_PER_VERTEX_DATA, 0 },
      { "TEXCOORD", 3, DXGI_FORMAT_R32G32B32_FLOAT, 1,
         0, D3D11_INPUT_PER_INSTANCE_DATA, 1 }
   };
   unsigned i;
   const void *code[RENDER_MODE_COUNT];
   size_t size[RENDER_MODE_COUNT];

   code[RENDER_MODE_MODEL]         = mesh_frag0_dxbc;
   size[RENDER_MODE_MODEL]         = sizeof(mesh_frag0_dxbc);
   code[RENDER_MODE_MODEL_DISCARD] = mesh_frag1_dxbc;
   size[RENDER_MODE_MODEL_DISCARD] = sizeof(mesh_frag1_dxbc);
   code[RENDER_MODE_SCENE]         = mesh_frag2_dxbc;
   size[RENDER_MODE_SCENE]         = sizeof(mesh_frag2_dxbc);
   code[RENDER_MODE_IMAGE]         = mesh_frag3_dxbc;
   size[RENDER_MODE_IMAGE]         = sizeof(mesh_frag3_dxbc);

   for (i = 0; i < RENDER_MODE_COUNT; i++)
      if (FAILED(ID3D11Device_CreatePixelShader(d11.dev, code[i], size[i],
                  NULL, &d11.frag[i])))
         return false;
   return SUCCEEDED(ID3D11Device_CreateVertexShader(d11.dev, mesh_vert_dxbc,
               sizeof(mesh_vert_dxbc), NULL, &d11.vert))
      && SUCCEEDED(ID3D11Device_CreateInputLayout(d11.dev, elements,
               ARRAY_SIZE(elements), mesh_vert_dxbc, sizeof(mesh_vert_dxbc),
               &d11.layout));
}

static bool d11_init_states(void)
{
   D3D11_RASTERIZER_DESC raster;
   D3D11_DEPTH_STENCIL_DESC depth;
   D3D11_BLEND_DESC blend;
   D3D11_SAMPLER_DESC sampler, nearest;

   memset(&raster, 0, sizeof(raster));
   raster.FillMode              = D3D11_FILL_SOLID;
   raster.CullMode              = D3D11_CULL_BACK;
   raster.FrontCounterClockwise = TRUE;
   raster.DepthClipEnable       = TRUE;

   memset(&depth, 0, sizeof(depth));
   depth.DepthEnable    = TRUE;
   depth.DepthWriteMask = D3D11_DEPTH_WRITE_MASK_ALL;
   depth.DepthFunc      = D3D11_COMPARISON_LESS;

   memset(&blend, 0, sizeof(blend));
   blend.RenderTarget[0].BlendEnable    = TRUE;
   blend.RenderTarget[0].SrcBlend       = D3D11_BLEND_SRC_ALPHA;
   blend.RenderTarget[0].DestBlend      = D3D11_BLEND_INV_SRC_ALPHA;
   blend.RenderTarget[0].BlendOp        = D3D11_BLEND_OP_ADD;
   blend.RenderTarget[0].SrcBlendAlpha  = D3D11_BLEND_ONE;
   blend.RenderTarget[0].DestBlendAlpha = D3D11_BLEND_INV_SRC_ALPHA;
   blend.RenderTarget[0].BlendOpAlpha   = D3D11_BLEND_OP_ADD;
   blend.RenderTarget[0].RenderTargetWriteMask =
      D3D11_COLOR_WRITE_ENABLE_ALL;

   memset(&sampler, 0, sizeof(sampler));
   sampler.Filter         = D3D11_FILTER_ANISOTROPIC;
   sampler.AddressU       = D3D11_TEXTURE_ADDRESS_WRAP;
   sampler.AddressV       = D3D11_TEXTURE_ADDRESS_WRAP;
   sampler.AddressW       = D3D11_TEXTURE_ADDRESS_WRAP;
   sampler.MaxAnisotropy  = 16;
   sampler.ComparisonFunc = D3D11_COMPARISON_NEVER;
   sampler.MaxLOD         = D3D11_FLOAT32_MAX;
   nearest                = sampler;
   nearest.Filter         = D3D11_FILTER_MIN_MAG_MIP_POINT;
   nearest.MaxAnisotropy  = 1;

   return SUCCEEDED(ID3D11Device_CreateRasterizerState(d11.dev, &raster,
               &d11.raster))
      && SUCCEEDED(ID3D11Device_CreateDepthStencilState(d11.dev, &depth,
               &d11.depth_state))
      && SUCCEEDED(ID3D11Device_CreateBlendState(d11.dev, &blend,
               &d11.blend_state))
      && SUCCEEDED(ID3D11Device_CreateSamplerState(d11.dev, &sampler,
               &d11.sampler))
      && SUCCEEDED(ID3D11Device_CreateSamplerState(d11.dev, &nearest,
               &d11.sampler_nearest))
      && (d11.transform = d11_buffer_new(sizeof(struct render_transform),
               D3D11_USAGE_DYNAMIC, D3D11_BIND_CONSTANT_BUFFER, NULL))
      && (d11.lighting = d11_buffer_new(sizeof(struct render_lighting),
               D3D11_USAGE_DYNAMIC, D3D11_BIND_CONSTANT_BUFFER, NULL));
}

static void d11_slot_free(struct d11_slot *slot)
{
   D3D_RELEASE(slot->srv);
   D3D_RELEASE(slot->rtv);
   D3D_RELEASE(slot->color);
   slot->width  = 0;
   slot->height = 0;
}

static void d11_destroy(void)
{
   unsigned i;

   if (!d11.iface)
      return;
   d11_lock();
   if (d11.shared)
      d11.iface->set_texture(d11.iface->handle, NULL);
   d11_free_scene();
   for (i = 0; i < D3D_MAX_SLOTS; i++)
      d11_slot_free(&d11.slots[i]);
   for (i = 0; i < RENDER_MODE_COUNT; i++)
      D3D_RELEASE(d11.frag[i]);
   D3D_RELEASE(d11.vert);
   D3D_RELEASE(d11.layout);
   D3D_RELEASE(d11.raster);
   D3D_RELEASE(d11.depth_state);
   D3D_RELEASE(d11.blend_state);
   D3D_RELEASE(d11.sampler);
   D3D_RELEASE(d11.sampler_nearest);
   D3D_RELEASE(d11.transform);
   D3D_RELEASE(d11.lighting);
   D3D_RELEASE(d11.depth);
   d11_unlock();
   memset(&d11, 0, sizeof(d11));
}

static bool d11_init(retro_environment_t environ_cb)
{
   const struct retro_hw_render_interface_d3d11 *iface = NULL;

   d11_destroy();

   if (     !environ_cb(RETRO_ENVIRONMENT_GET_HW_RENDER_INTERFACE,
               (void*)&iface)
         || !iface
         || iface->interface_type != RETRO_HW_RENDER_INTERFACE_D3D11
         || iface->interface_version < RETRO_HW_RENDER_INTERFACE_D3D11_VERSION)
   {
      d11_log(RETRO_LOG_ERROR, "No usable render interface.");
      return false;
   }

   d11.iface  = iface;
   d11.dev    = iface->device;
   d11.ctx    = iface->context;
   d11.shared = iface->interface_version
      >= RETRO_HW_RENDER_INTERFACE_D3D11_VERSION_2;

   if (!d11_init_shaders() || !d11_init_states())
   {
      d11_log(RETRO_LOG_ERROR, "Failed to create renderer objects.");
      d11_destroy();
      return false;
   }
   d11.inited = true;
   return true;
}

static bool d11_ensure_target(struct d11_slot *slot,
      unsigned width, unsigned height)
{
   D3D11_TEXTURE2D_DESC desc;

   if (d11.depth_width != width || d11.depth_height != height)
   {
      ID3D11Texture2D *tex = NULL;

      D3D_RELEASE(d11.depth);
      d11.depth_width = 0;
      d11_texture_desc(&desc, width, height, 1, DXGI_FORMAT_D32_FLOAT);
      desc.Usage     = D3D11_USAGE_DEFAULT;
      desc.BindFlags = D3D11_BIND_DEPTH_STENCIL;
      if (FAILED(ID3D11Device_CreateTexture2D(d11.dev, &desc, NULL, &tex)))
         return false;
      if (FAILED(ID3D11Device_CreateDepthStencilView(d11.dev,
                  (ID3D11Resource*)tex, NULL, &d11.depth)))
         d11.depth = NULL;
      D3D_RELEASE(tex);
      if (!d11.depth)
         return false;
      d11.depth_width  = width;
      d11.depth_height = height;
   }

   if (slot->width == width && slot->height == height)
      return true;

   d11_slot_free(slot);
   d11_texture_desc(&desc, width, height, 1, DXGI_FORMAT_R8G8B8A8_UNORM);
   desc.Usage     = D3D11_USAGE_DEFAULT;
   desc.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
   if (     FAILED(ID3D11Device_CreateTexture2D(d11.dev, &desc, NULL,
                  &slot->color))
         || FAILED(ID3D11Device_CreateRenderTargetView(d11.dev,
                  (ID3D11Resource*)slot->color, NULL, &slot->rtv))
         || (!d11.shared
            && FAILED(ID3D11Device_CreateShaderResourceView(d11.dev,
                  (ID3D11Resource*)slot->color, NULL, &slot->srv))))
   {
      d11_slot_free(slot);
      return false;
   }
   slot->width  = width;
   slot->height = height;
   return true;
}

static bool d11_buffer_write(ID3D11Buffer *buffer, const void *data,
      size_t size)
{
   D3D11_MAPPED_SUBRESOURCE map;
   if (FAILED(ID3D11DeviceContext_Map(d11.ctx, (ID3D11Resource*)buffer, 0,
               D3D11_MAP_WRITE_DISCARD, 0, &map)))
      return false;
   memcpy(map.pData, data, size);
   ID3D11DeviceContext_Unmap(d11.ctx, (ID3D11Resource*)buffer, 0);
   return true;
}

/* The frontend draws with the same context: everything is set. */
static void d11_set_state(const struct d11_slot *slot, enum render_mode mode)
{
   ID3D11SamplerState *samplers[2];
   ID3D11Buffer *buffers[2];
   UINT strides[2];
   UINT offsets[2];

   samplers[0] = d11.nearest ? d11.sampler_nearest : d11.sampler;
   samplers[1] = samplers[0];

   buffers[0]  = d11.vertices;
   buffers[1]  = d11.vertices;
   strides[0]  = sizeof(struct obj_vertex);
   strides[1]  = sizeof(vec3_t);
   offsets[0]  = 0;
   offsets[1]  = d11.instances;

   ID3D11DeviceContext_IASetInputLayout(d11.ctx, d11.layout);
   ID3D11DeviceContext_IASetPrimitiveTopology(d11.ctx,
         D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
   ID3D11DeviceContext_IASetVertexBuffers(d11.ctx, 0, 2, buffers,
         strides, offsets);
   ID3D11DeviceContext_VSSetShader(d11.ctx, d11.vert, NULL, 0);
   ID3D11DeviceContext_VSSetConstantBuffers(d11.ctx, 0, 1, &d11.transform);
   ID3D11DeviceContext_HSSetShader(d11.ctx, NULL, NULL, 0);
   ID3D11DeviceContext_DSSetShader(d11.ctx, NULL, NULL, 0);
   ID3D11DeviceContext_GSSetShader(d11.ctx, NULL, NULL, 0);
   ID3D11DeviceContext_RSSetState(d11.ctx, d11.raster);
   ID3D11DeviceContext_PSSetShader(d11.ctx, d11.frag[mode], NULL, 0);
   ID3D11DeviceContext_PSSetConstantBuffers(d11.ctx, 0, 1, &d11.lighting);
   ID3D11DeviceContext_PSSetSamplers(d11.ctx, 0, 2, samplers);
   ID3D11DeviceContext_OMSetDepthStencilState(d11.ctx, d11.depth_state, 0);
   ID3D11DeviceContext_OMSetBlendState(d11.ctx, NULL, NULL, 0xffffffff);
   ID3D11DeviceContext_OMSetRenderTargets(d11.ctx, 1, &slot->rtv, d11.depth);
}

static void d11_draw_pass(const struct render_frame *frame,
      const struct render_pass *pass)
{
   unsigned i;
   struct render_draw draw;
   D3D11_VIEWPORT viewport;
   math_matrix_4x4 clip;
   struct render_transform transform;
   struct render_lighting lighting;
   ID3D11ShaderResourceView *bound[2] = { NULL, NULL };
   bool blended = false;

   viewport.TopLeftX = (FLOAT)pass->x;
   viewport.TopLeftY = 0.0f;
   viewport.Width    = (FLOAT)pass->width;
   viewport.Height   = (FLOAT)pass->height;
   viewport.MinDepth = 0.0f;
   viewport.MaxDepth = 1.0f;
   ID3D11DeviceContext_RSSetViewports(d11.ctx, 1, &viewport);

   /* Depth from 0 */
   matrix_4x4_scale(clip, 1.0f, 1.0f, 0.5f);
   MAT_ELEM_4X4(clip, 2, 3) = 0.5f;
   render_fill_transform(&transform, frame, pass, &clip);
   render_fill_lighting(&lighting, frame, pass);
   if (     !d11_buffer_write(d11.transform, &transform, sizeof(transform))
         || !d11_buffer_write(d11.lighting, &lighting, sizeof(lighting)))
      return;

   for (i = 0; render_get_draw(pass, i, d11.num_parts, &draw); i++)
   {
      const struct d11_part *part = &d11.parts[draw.part];
      if (bound[0] != part->maps[0] || bound[1] != part->maps[1])
      {
         bound[0] = part->maps[0];
         bound[1] = part->maps[1];
         ID3D11DeviceContext_PSSetShaderResources(d11.ctx, 0, 2, bound);
      }
      if (blended != (part->blend && frame->mode != RENDER_MODE_IMAGE))
      {
         blended = !blended;
         ID3D11DeviceContext_OMSetBlendState(d11.ctx,
               blended ? d11.blend_state : NULL, NULL, 0xffffffff);
      }
      ID3D11DeviceContext_PSSetConstantBuffers(d11.ctx, 2, 1,
            &part->material);
      ID3D11DeviceContext_DrawInstanced(d11.ctx,
            draw.count ? draw.count : part->count, part->num_instances,
            part->first + draw.first, part->first_instance);
   }
   if (blended)
      ID3D11DeviceContext_OMSetBlendState(d11.ctx, NULL, NULL, 0xffffffff);
}

static bool d11_draw(struct d11_slot *slot, const struct render_frame *frame)
{
   static const FLOAT grey[4] = { 0.2f, 0.2f, 0.2f, 1.0f };
   unsigned i;
   ID3D11ShaderResourceView *none[2] = { NULL, NULL };

   if (!d11_ensure_target(slot, frame->width, frame->height))
      return false;

   /* Not sampled from while it is drawn to */
   ID3D11DeviceContext_PSSetShaderResources(d11.ctx, 0, 2, none);
   d11_set_state(slot, frame->mode);
   ID3D11DeviceContext_ClearRenderTargetView(d11.ctx, slot->rtv, grey);
   ID3D11DeviceContext_ClearDepthStencilView(d11.ctx, d11.depth,
         D3D11_CLEAR_DEPTH, 1.0f, 0);
   for (i = 0; i < frame->num_passes; i++)
      d11_draw_pass(frame, &frame->passes[i]);

   ID3D11DeviceContext_OMSetRenderTargets(d11.ctx, 0, NULL, NULL);
   if (d11.shared)
      d11.iface->set_texture(d11.iface->handle, slot->color);
   else
      ID3D11DeviceContext_PSSetShaderResources(d11.ctx, 0, 1, &slot->srv);
   return true;
}

static bool d11_render(const struct render_frame *frame,
      retro_video_refresh_t video_cb)
{
   bool ret;
   unsigned index = 0;

   if (!d11.num_parts || !frame->width || !frame->height)
      return false;

   if (d11.shared)
   {
      index = d11.iface->get_sync_index(d11.iface->handle);
      if (index >= D3D_MAX_SLOTS)
         return false;
      d11.iface->wait_sync_index(d11.iface->handle);
   }

   d11_lock();
   ret = d11_draw(&d11.slots[index], frame);
   d11_unlock();

   if (ret)
      video_cb(RETRO_HW_FRAME_BUFFER_VALID, frame->width, frame->height, 0);
   return ret;
}

const struct renderer renderer_d3d11 = {
   "Direct3D 11",
   d11_negotiate,
   d11_init,
   d11_destroy,
   d11_scene_begin,
   d11_scene_end,
   d11_render
};

#endif /* HAVE_D3D11 */
