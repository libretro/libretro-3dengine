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

#ifdef HAVE_D3D9

#include <stddef.h>
#include <stdlib.h>
#include <string.h>

#include <d3d9.h>
#include <d3dcommon.h>
#include <retro_miscellaneous.h>
#include <libretro_d3d9.h>

#include "d3d_common.h"
#include "math3d.h"
#include "shaders/mesh_hlsl.h"
#include "../program.h"

struct d9_part
{
   struct render_material material;
   IDirect3DTexture9 *maps[2]; /* borrowed from d9.textures */
   UINT first;
   UINT triangles;
   UINT instances;     /* where in the buffer, 0 to draw it once */
   UINT num_instances;
   bool blend;
};

/* A frame's texture, one per sync index */
struct d9_slot
{
   IDirect3DTexture9 *color;
   unsigned width;
   unsigned height;
};

static struct
{
   const struct retro_hw_render_interface_d3d9 *iface;
   IDirect3DDevice9 *dev;
   D3DCAPS9 caps;
   bool inited;
   bool autogen;       /* the driver makes mipmaps */
   bool nearest;       /* obj_scene.nearest */

   IDirect3DVertexShader9 *vert[2];      /* 1: for instances */
   IDirect3DPixelShader9 *frag[RENDER_MODE_COUNT];
   IDirect3DVertexDeclaration9 *decl[2];

   struct d9_slot slots[D3D_MAX_SLOTS];
   IDirect3DSurface9 *depth;
   unsigned depth_width;
   unsigned depth_height;

   /* The scene */
   IDirect3DVertexBuffer9 *vertices;
   IDirect3DIndexBuffer9 *indices; /* 0, 1, 2, ...: only indexed
                                    * vertices can be instanced */
   UINT instances;     /* where in vertices */
   IDirect3DTexture9 **textures; /* the last one is plain white */
   struct d9_part *parts;
   unsigned num_textures;
   unsigned num_parts;
} d9;

static void d9_log(enum retro_log_level level, const char *msg)
{
   if (log_cb)
      log_cb(level, "[D3D9] %s\n", msg);
}

/* ---- textures ------------------------------------------------------- */

/* A texture on its way to video memory: the decoder writes to the locked
 * system memory one. */
struct d9_upload
{
   IDirect3DTexture9 *sys;
   unsigned width;
   unsigned height;
   bool locked;
};

static uint8_t *d9_upload_begin(void *userdata, unsigned width,
      unsigned height, size_t *pitch)
{
   D3DLOCKED_RECT rect;
   struct d9_upload *up = (struct d9_upload*)userdata;

   if (up->locked)
      IDirect3DTexture9_UnlockRect(up->sys, 0);
   up->locked = false;
   D3D_RELEASE(up->sys);

   if (FAILED(IDirect3DDevice9_CreateTexture(d9.dev, width, height, 1, 0,
               D3DFMT_A8R8G8B8, D3DPOOL_SYSTEMMEM, &up->sys, NULL)))
   {
      up->sys = NULL;
      return NULL;
   }
   if (FAILED(IDirect3DTexture9_LockRect(up->sys, 0, &rect, NULL, 0)))
      return NULL;
   up->locked = true;
   up->width  = width;
   up->height = height;
   *pitch     = rect.Pitch;
   return (uint8_t*)rect.pBits;
}

static IDirect3DTexture9 *d9_upload_end(struct d9_upload *up, bool loaded)
{
   IDirect3DTexture9 *tex = NULL;
   bool mipmap            = d9.autogen && !d9.nearest;

   if (up->locked)
      IDirect3DTexture9_UnlockRect(up->sys, 0);
   if (loaded && up->sys)
   {
      if (FAILED(IDirect3DDevice9_CreateTexture(d9.dev, up->width, up->height,
                  mipmap ? 0 : 1,
                  mipmap ? D3DUSAGE_AUTOGENMIPMAP : 0,
                  D3DFMT_A8R8G8B8, D3DPOOL_DEFAULT, &tex, NULL)))
         tex = NULL;
      else if (FAILED(IDirect3DDevice9_UpdateTexture(d9.dev,
                  (IDirect3DBaseTexture9*)up->sys,
                  (IDirect3DBaseTexture9*)tex)))
         D3D_RELEASE(tex);
   }
   D3D_RELEASE(up->sys);
   memset(up, 0, sizeof(*up));
   return tex;
}

/* NULL for what the device does not take as it is. */
static IDirect3DTexture9 *d9_compressed_new(
      const struct texture_compressed *tc)
{
   unsigned i;
   D3DFORMAT format;
   IDirect3DTexture9 *sys = NULL;
   IDirect3DTexture9 *tex = NULL;
   unsigned block         = 16;

   switch (tc->format)
   {
      case TEXTURE_GPU_FORMAT_BC1:
         format = D3DFMT_DXT1;
         block  = 8;
         break;
      case TEXTURE_GPU_FORMAT_BC2:
         format = D3DFMT_DXT3;
         break;
      case TEXTURE_GPU_FORMAT_BC3:
         format = D3DFMT_DXT5;
         break;
      default:
         return NULL;
   }
   if ((tc->mips[0].width & 3) || (tc->mips[0].height & 3))
      return NULL;

   if (     FAILED(IDirect3DDevice9_CreateTexture(d9.dev, tc->mips[0].width,
                  tc->mips[0].height, tc->num_mips, 0, format,
                  D3DPOOL_SYSTEMMEM, &sys, NULL))
         || FAILED(IDirect3DDevice9_CreateTexture(d9.dev, tc->mips[0].width,
                  tc->mips[0].height, tc->num_mips, 0, format,
                  D3DPOOL_DEFAULT, &tex, NULL)))
      goto error;

   for (i = 0; i < tc->num_mips; i++)
   {
      unsigned y;
      D3DLOCKED_RECT rect;
      const struct texture_mip *mip = &tc->mips[i];
      size_t row                    = (size_t)((mip->width + 3) / 4) * block;

      if (FAILED(IDirect3DTexture9_LockRect(sys, i, &rect, NULL, 0)))
         goto error;
      for (y = 0; y < (mip->height + 3) / 4; y++)
         memcpy((uint8_t*)rect.pBits + (size_t)y * rect.Pitch,
               (const uint8_t*)mip->data + y * row, row);
      IDirect3DTexture9_UnlockRect(sys, i);
   }
   if (FAILED(IDirect3DDevice9_UpdateTexture(d9.dev,
               (IDirect3DBaseTexture9*)sys, (IDirect3DBaseTexture9*)tex)))
      goto error;
   D3D_RELEASE(sys);
   return tex;

error:
   D3D_RELEASE(sys);
   D3D_RELEASE(tex);
   return NULL;
}

static IDirect3DTexture9 *d9_texture_load(const char *path,
      bool *translucent)
{
   struct texture_image img;
   struct texture_sink sink;
   struct d9_upload up;
   enum texture_result result;

   memset(&up, 0, sizeof(up));
   memset(&sink, 0, sizeof(sink));
   sink.begin           = d9_upload_begin;
   sink.userdata        = &up;
   sink.mipmap          = d9.autogen && !d9.nearest;
   sink.want_compressed = true;

   result       = texture_load(path, &sink, &img);
   *translucent = sink.translucent;
   if (result == TEXTURE_COMPRESSED)
   {
      IDirect3DTexture9 *tex = d9_compressed_new(img.compressed);
      if (tex)
      {
         image_texture_free(&img);
         return tex;
      }
      if (texture_decompress(&img, &sink))
         result = TEXTURE_PIXELS;
   }
   return d9_upload_end(&up, result == TEXTURE_PIXELS);
}

static IDirect3DTexture9 *d9_texture_white(void)
{
   size_t pitch;
   struct d9_upload up;
   uint8_t *white;
   memset(&up, 0, sizeof(up));
   if ((white = d9_upload_begin(&up, 1, 1, &pitch)))
      memset(white, 0xff, 4);
   return d9_upload_end(&up, white != NULL);
}

/* ---- the scene, with the device held -------------------------------- */

static void d9_free_geometry(void)
{
   D3D_RELEASE(d9.vertices);
   D3D_RELEASE(d9.indices);
   free(d9.parts);
   d9.parts     = NULL;
   d9.num_parts = 0;
}

static void d9_free_textures(void)
{
   unsigned i;
   for (i = 0; i < d9.num_textures; i++)
      D3D_RELEASE(d9.textures[i]);
   free(d9.textures);
   d9.textures     = NULL;
   d9.num_textures = 0;
}

static void d9_free_scene(void)
{
   d9_free_geometry();
   d9_free_textures();
}

/* Holds the device until d9_scene_end(). */
static struct obj_vertex *d9_scene_begin(unsigned max_vertices,
      unsigned num_instances)
{
   void *map = NULL;
   UINT size = (UINT)RENDER_SCENE_SIZE(max_vertices, num_instances);

   if (!d9.inited)
      return NULL;
   d9.iface->lock_context(d9.iface->handle);
   d9_free_geometry();
   d9.instances = (UINT)RENDER_SCENE_SIZE(max_vertices, 0);

   if (FAILED(IDirect3DDevice9_CreateVertexBuffer(d9.dev, size,
               D3DUSAGE_WRITEONLY, 0, D3DPOOL_DEFAULT, &d9.vertices, NULL)))
      d9.vertices = NULL;
   else if (FAILED(IDirect3DVertexBuffer9_Lock(d9.vertices, 0, size, &map, 0)))
      map = NULL;

   if (!map)
   {
      d9_free_scene();
      d9.iface->unlock_context(d9.iface->handle);
   }
   return (struct obj_vertex*)map;
}

/* For parts of up to count vertices */
static bool d9_create_indices(unsigned count)
{
   unsigned i;
   void *map = NULL;

   if (     count > 0xffff
         || FAILED(IDirect3DDevice9_CreateIndexBuffer(d9.dev,
               count * sizeof(uint16_t), D3DUSAGE_WRITEONLY, D3DFMT_INDEX16,
               D3DPOOL_DEFAULT, &d9.indices, NULL)))
      return false;
   if (FAILED(IDirect3DIndexBuffer9_Lock(d9.indices, 0, 0, &map, 0)))
      return false;
   for (i = 0; i < count; i++)
      ((uint16_t*)map)[i] = (uint16_t)i;
   IDirect3DIndexBuffer9_Unlock(d9.indices);
   return true;
}

static bool d9_load_textures(const struct obj_scene *scene)
{
   unsigned i;

   for (i = 0; i < scene->num_textures; i++)
   {
      char path[PATH_MAX_LENGTH];
      if (     scene->textures[i].used
            && obj_texture_path(&scene->textures[i], path, sizeof(path))
            && !(d9.textures[i] = d9_texture_load(path,
                  &scene->textures[i].translucent))
            && log_cb)
         log_cb(RETRO_LOG_ERROR, "[D3D9] Failed to load texture: %s\n", path);
   }
   return (d9.textures[scene->num_textures] = d9_texture_white()) != NULL;
}

static bool d9_load_scene(const struct obj_scene *scene, bool *loaded)
{
   unsigned i, j;
   unsigned num_indices = 0;

   for (i = 0; i < scene->num_textures; i++)
      loaded[i] = d9.textures[i] != NULL;

   for (i = 0; i < scene->num_parts; i++)
   {
      unsigned maps[2];
      const struct obj_part *part = &scene->parts[i];
      struct d9_part *out         = &d9.parts[i];

      render_fill_material(&out->material, scene, part, loaded);
      render_pick_textures(scene, part, loaded, &maps[0], &maps[1]);
      for (j = 0; j < 2; j++)
         out->maps[j] = d9.textures[maps[j]];
      out->first     = part->first;
      out->triangles = part->count / 3;
      out->blend     = render_part_blends(scene, part);
      if (!part->first_instance && part->num_instances == 1)
         continue;
      out->instances     = d9.instances
         + part->first_instance * sizeof(vec3_t);
      out->num_instances = part->num_instances;
      if (num_indices < part->count)
         num_indices     = part->count;
   }
   return !num_indices || d9_create_indices(num_indices);
}

static bool d9_scene_end(const struct obj_scene *scene)
{
   bool *loaded = NULL;
   bool ret     = false;
   bool keep    = scene && scene->keep_textures && d9.textures
      && d9.num_textures == scene->num_textures + 1;

   IDirect3DVertexBuffer9_Unlock(d9.vertices);

   if (scene)
   {
      if (!keep)
      {
         d9_free_textures();
         d9.textures = (IDirect3DTexture9**)
            calloc(scene->num_textures + 1, sizeof(*d9.textures));
      }
      d9.parts    = (struct d9_part*)
         calloc(scene->num_parts, sizeof(*d9.parts));
      loaded      = (bool*)calloc(scene->num_textures + 1, sizeof(*loaded));
   }
   if (loaded && d9.textures && d9.parts)
   {
      d9.num_textures = scene->num_textures + 1;
      d9.nearest      = scene->nearest;
      ret             = (keep || d9_load_textures(scene))
         && d9_load_scene(scene, loaded);
   }
   free(loaded);

   if (ret)
      d9.num_parts = scene->num_parts;
   else
      d9_free_scene();
   d9.iface->unlock_context(d9.iface->handle);
   return ret;
}

/* ---- the renderer --------------------------------------------------- */

static ID3DBlob *d9_compile(const char *source, size_t len,
      const char *entry, const char *target, const char *mode)
{
   D3D_SHADER_MACRO defines[2];
   void *code   = NULL;
   void *errors = NULL;
   HRESULT hr;

   defines[0].Name       = "MODE";
   defines[0].Definition = mode;
   defines[1].Name       = NULL;
   defines[1].Definition = NULL;

   hr = d9.iface->D3DCompile(source, len, "mesh", defines, NULL,
         entry, target, 0, 0, &code, &errors);
   if (errors)
   {
      ID3DBlob *blob = (ID3DBlob*)errors;
      if (FAILED(hr))
         d9_log(RETRO_LOG_ERROR,
               (const char*)blob->lpVtbl->GetBufferPointer(blob));
      blob->lpVtbl->Release(blob);
   }
   return FAILED(hr) ? NULL : (ID3DBlob*)code;
}

static bool d9_init_shaders(void)
{
   static const char *const modes[RENDER_MODE_COUNT] = { "0", "1", "2", "3" };
   static const D3DVERTEXELEMENT9 elements[] = {
      { 0, offsetof(struct obj_vertex, vert), D3DDECLTYPE_FLOAT3,
         D3DDECLMETHOD_DEFAULT, D3DDECLUSAGE_POSITION, 0 },
      { 0, offsetof(struct obj_vertex, normal), D3DDECLTYPE_FLOAT3,
         D3DDECLMETHOD_DEFAULT, D3DDECLUSAGE_NORMAL, 0 },
      { 0, offsetof(struct obj_vertex, tex), D3DDECLTYPE_FLOAT2,
         D3DDECLMETHOD_DEFAULT, D3DDECLUSAGE_TEXCOORD, 0 },
      { 1, 0, D3DDECLTYPE_FLOAT3,
         D3DDECLMETHOD_DEFAULT, D3DDECLUSAGE_TEXCOORD, 1 },
      D3DDECL_END()
   };
   static const D3DVERTEXELEMENT9 end = D3DDECL_END();
   unsigned i;
   D3DVERTEXELEMENT9 once[ARRAY_SIZE(elements) - 1];
   char source[4096];
   ID3DBlob *code;
   size_t len = 0;

   if (!d9.iface->D3DCompile)
   {
      d9_log(RETRO_LOG_ERROR, "The frontend has no shader compiler.");
      return false;
   }

   for (i = 0; i < ARRAY_SIZE(mesh_hlsl); i++)
   {
      size_t line = strlen(mesh_hlsl[i]);
      if (len + line > sizeof(source))
         return false;
      memcpy(source + len, mesh_hlsl[i], line);
      len += line;
   }

   for (i = 0; i < 2; i++)
   {
      if (!(code = d9_compile(source, len, "vs_main", "vs_3_0", modes[i])))
         return false;
      if (FAILED(IDirect3DDevice9_CreateVertexShader(d9.dev,
                  (const DWORD*)code->lpVtbl->GetBufferPointer(code),
                  &d9.vert[i])))
         d9.vert[i] = NULL;
      D3D_RELEASE(code);
      if (!d9.vert[i])
         return false;
   }

   for (i = 0; i < RENDER_MODE_COUNT; i++)
   {
      if (!(code = d9_compile(source, len, "ps_main", "ps_3_0", modes[i])))
         return false;
      if (FAILED(IDirect3DDevice9_CreatePixelShader(d9.dev,
                  (const DWORD*)code->lpVtbl->GetBufferPointer(code),
                  &d9.frag[i])))
         d9.frag[i] = NULL;
      D3D_RELEASE(code);
      if (!d9.frag[i])
         return false;
   }

   /* All but the instance's offset */
   memcpy(once, elements, sizeof(once));
   once[ARRAY_SIZE(once) - 1] = end;
   return SUCCEEDED(IDirect3DDevice9_CreateVertexDeclaration(d9.dev, once,
               &d9.decl[0]))
      && SUCCEEDED(IDirect3DDevice9_CreateVertexDeclaration(d9.dev, elements,
               &d9.decl[1]));
}

/* Whether the driver can make the mipmaps of an A8R8G8B8 texture */
static bool d9_can_autogen(void)
{
   D3DDEVICE_CREATION_PARAMETERS params;
   D3DDISPLAYMODE mode;
   IDirect3D9 *d3d = NULL;
   bool ret        = false;

   if (     !(d9.caps.Caps2 & D3DCAPS2_CANAUTOGENMIPMAP)
         || FAILED(IDirect3DDevice9_GetDirect3D(d9.dev, &d3d)))
      return false;
   if (     SUCCEEDED(IDirect3DDevice9_GetCreationParameters(d9.dev, &params))
         && SUCCEEDED(IDirect3D9_GetAdapterDisplayMode(d3d,
               params.AdapterOrdinal, &mode)))
      ret = IDirect3D9_CheckDeviceFormat(d3d, params.AdapterOrdinal,
            params.DeviceType, mode.Format, D3DUSAGE_AUTOGENMIPMAP,
            D3DRTYPE_TEXTURE, D3DFMT_A8R8G8B8) == D3D_OK;
   D3D_RELEASE(d3d);
   return ret;
}

static void d9_unbind(void)
{
   IDirect3DDevice9_SetTexture(d9.dev, 0, NULL);
   IDirect3DDevice9_SetTexture(d9.dev, 1, NULL);
   IDirect3DDevice9_SetStreamSource(d9.dev, 0, NULL, 0, 0);
   IDirect3DDevice9_SetVertexShader(d9.dev, NULL);
   IDirect3DDevice9_SetPixelShader(d9.dev, NULL);
   IDirect3DDevice9_SetDepthStencilSurface(d9.dev, NULL);
}

static void d9_destroy(void)
{
   unsigned i;
   const struct retro_hw_render_interface_d3d9 *iface = d9.iface;

   if (!iface)
      return;
   iface->lock_context(iface->handle);
   d9_unbind();
   d9_free_scene();
   for (i = 0; i < D3D_MAX_SLOTS; i++)
      D3D_RELEASE(d9.slots[i].color);
   for (i = 0; i < RENDER_MODE_COUNT; i++)
      D3D_RELEASE(d9.frag[i]);
   D3D_RELEASE(d9.depth);
   for (i = 0; i < 2; i++)
   {
      D3D_RELEASE(d9.vert[i]);
      D3D_RELEASE(d9.decl[i]);
   }
   iface->unlock_context(iface->handle);
   memset(&d9, 0, sizeof(d9));
}

static bool d9_init(retro_environment_t environ_cb)
{
   bool ret;
   const struct retro_hw_render_interface_d3d9 *iface = NULL;

   d9_destroy();

   if (     !environ_cb(RETRO_ENVIRONMENT_GET_HW_RENDER_INTERFACE,
               (void*)&iface)
         || !iface
         || iface->interface_type != RETRO_HW_RENDER_INTERFACE_D3D9
         || iface->interface_version < RETRO_HW_RENDER_INTERFACE_D3D9_VERSION)
   {
      d9_log(RETRO_LOG_ERROR, "No usable render interface.");
      return false;
   }

   d9.iface = iface;
   d9.dev   = iface->device;

   iface->lock_context(iface->handle);
   ret = SUCCEEDED(IDirect3DDevice9_GetDeviceCaps(d9.dev, &d9.caps));
   if (ret)
   {
      d9.autogen = d9_can_autogen();
      ret        = d9_init_shaders();
   }
   iface->unlock_context(iface->handle);

   if (!ret)
   {
      d9_log(RETRO_LOG_ERROR, "Failed to create renderer objects.");
      d9_destroy();
      return false;
   }
   d9.inited = true;
   return true;
}

static bool d9_ensure_target(struct d9_slot *slot,
      unsigned width, unsigned height)
{
   if (d9.depth_width != width || d9.depth_height != height)
   {
      IDirect3DDevice9_SetDepthStencilSurface(d9.dev, NULL);
      D3D_RELEASE(d9.depth);
      d9.depth_width = 0;
      if (FAILED(IDirect3DDevice9_CreateDepthStencilSurface(d9.dev,
                  width, height, D3DFMT_D24X8, D3DMULTISAMPLE_NONE, 0, TRUE,
                  &d9.depth, NULL)))
      {
         d9.depth = NULL;
         return false;
      }
      d9.depth_width  = width;
      d9.depth_height = height;
   }

   if (slot->width != width || slot->height != height)
   {
      D3D_RELEASE(slot->color);
      slot->width = 0;
      if (FAILED(IDirect3DDevice9_CreateTexture(d9.dev, width, height, 1,
                  D3DUSAGE_RENDERTARGET, D3DFMT_X8R8G8B8, D3DPOOL_DEFAULT,
                  &slot->color, NULL)))
      {
         slot->color = NULL;
         return false;
      }
      slot->width  = width;
      slot->height = height;
   }
   return true;
}

/* The frontend draws with the same device: everything is set. */
static void d9_set_state(enum render_mode mode)
{
   static const struct
   {
      D3DRENDERSTATETYPE state;
      DWORD value;
   } render_states[] = {
      { D3DRS_ZENABLE,             D3DZB_TRUE },
      { D3DRS_ZWRITEENABLE,        TRUE },
      { D3DRS_ZFUNC,               D3DCMP_LESS },
      { D3DRS_DEPTHBIAS,           0 },
      { D3DRS_SLOPESCALEDEPTHBIAS, 0 },
      { D3DRS_FILLMODE,            D3DFILL_SOLID },
      { D3DRS_CULLMODE,            D3DCULL_CW },
      { D3DRS_CLIPPING,            TRUE },
      { D3DRS_CLIPPLANEENABLE,     0 },
      { D3DRS_ALPHABLENDENABLE,    FALSE },
      { D3DRS_SRCBLEND,            D3DBLEND_SRCALPHA },
      { D3DRS_DESTBLEND,           D3DBLEND_INVSRCALPHA },
      { D3DRS_BLENDOP,             D3DBLENDOP_ADD },
      { D3DRS_SEPARATEALPHABLENDENABLE, TRUE },
      { D3DRS_SRCBLENDALPHA,       D3DBLEND_ONE },
      { D3DRS_DESTBLENDALPHA,      D3DBLEND_INVSRCALPHA },
      { D3DRS_BLENDOPALPHA,        D3DBLENDOP_ADD },
      { D3DRS_ALPHATESTENABLE,     FALSE },
      { D3DRS_STENCILENABLE,       FALSE },
      { D3DRS_SCISSORTESTENABLE,   FALSE },
      { D3DRS_FOGENABLE,           FALSE },
      { D3DRS_SRGBWRITEENABLE,     FALSE },
      { D3DRS_COLORWRITEENABLE,    0xf }
   };
   static const struct
   {
      D3DSAMPLERSTATETYPE state;
      DWORD value;
   } sampler_states[] = {
      { D3DSAMP_ADDRESSU,      D3DTADDRESS_WRAP },
      { D3DSAMP_ADDRESSV,      D3DTADDRESS_WRAP },
      { D3DSAMP_MINFILTER,     D3DTEXF_ANISOTROPIC },
      { D3DSAMP_MAGFILTER,     D3DTEXF_LINEAR },
      { D3DSAMP_MIPFILTER,     D3DTEXF_LINEAR },
      { D3DSAMP_MIPMAPLODBIAS, 0 },
      { D3DSAMP_MAXMIPLEVEL,   0 },
      { D3DSAMP_SRGBTEXTURE,   FALSE }
   };
   unsigned i, j;

   for (i = 0; i < ARRAY_SIZE(render_states); i++)
      IDirect3DDevice9_SetRenderState(d9.dev, render_states[i].state,
            render_states[i].value);
   for (j = 0; j < 2; j++)
   {
      for (i = 0; i < ARRAY_SIZE(sampler_states); i++)
         IDirect3DDevice9_SetSamplerState(d9.dev, j, sampler_states[i].state,
               sampler_states[i].value);
      IDirect3DDevice9_SetSamplerState(d9.dev, j, D3DSAMP_MAXANISOTROPY,
            d9.caps.MaxAnisotropy);
      if (d9.nearest)
      {
         IDirect3DDevice9_SetSamplerState(d9.dev, j, D3DSAMP_MINFILTER,
               D3DTEXF_POINT);
         IDirect3DDevice9_SetSamplerState(d9.dev, j, D3DSAMP_MAGFILTER,
               D3DTEXF_POINT);
         IDirect3DDevice9_SetSamplerState(d9.dev, j, D3DSAMP_MIPFILTER,
               D3DTEXF_NONE);
      }
   }

   IDirect3DDevice9_SetVertexDeclaration(d9.dev, d9.decl[0]);
   IDirect3DDevice9_SetStreamSourceFreq(d9.dev, 0, 1);
   IDirect3DDevice9_SetStreamSource(d9.dev, 0, d9.vertices, 0,
         sizeof(struct obj_vertex));
   IDirect3DDevice9_SetVertexShader(d9.dev, d9.vert[0]);
   IDirect3DDevice9_SetPixelShader(d9.dev, d9.frag[mode]);
}

/* Between parts drawn once and parts with instances */
static void d9_enable_instances(bool enable)
{
   if (!enable)
   {
      /* The frontend does not expect any of it. */
      IDirect3DDevice9_SetStreamSourceFreq(d9.dev, 0, 1);
      IDirect3DDevice9_SetStreamSourceFreq(d9.dev, 1, 1);
      IDirect3DDevice9_SetStreamSource(d9.dev, 1, NULL, 0, 0);
   }
   IDirect3DDevice9_SetIndices(d9.dev, enable ? d9.indices : NULL);
   IDirect3DDevice9_SetVertexShader(d9.dev, d9.vert[enable]);
   IDirect3DDevice9_SetVertexDeclaration(d9.dev, d9.decl[enable]);
}

static void d9_draw_instances(const struct d9_part *part, UINT first,
      UINT triangles)
{
   IDirect3DDevice9_SetStreamSource(d9.dev, 1, d9.vertices, part->instances,
         sizeof(vec3_t));
   IDirect3DDevice9_SetStreamSourceFreq(d9.dev, 0,
         D3DSTREAMSOURCE_INDEXEDDATA | part->num_instances);
   IDirect3DDevice9_SetStreamSourceFreq(d9.dev, 1,
         D3DSTREAMSOURCE_INSTANCEDATA | 1u);
   IDirect3DDevice9_DrawIndexedPrimitive(d9.dev, D3DPT_TRIANGLELIST,
         first, 0, triangles * 3, 0, triangles);
}

static void d9_draw_pass(const struct render_frame *frame,
      const struct render_pass *pass)
{
   unsigned i, j;
   struct render_draw draw;
   bool instanced = false;
   bool blended   = false;
   D3DVIEWPORT9 viewport;
   math_matrix_4x4 clip;
   struct render_transform transform;
   struct render_lighting lighting;
   IDirect3DTexture9 *bound[2] = { NULL, NULL };

   viewport.X      = pass->x;
   viewport.Y      = 0;
   viewport.Width  = pass->width;
   viewport.Height = pass->height;
   viewport.MinZ   = 0.0f;
   viewport.MaxZ   = 1.0f;
   IDirect3DDevice9_SetViewport(d9.dev, &viewport);

   /* Depth from 0, and pixel centers where everyone else has them:
    * Direct3D 9's are at whole coordinates. */
   matrix_4x4_scale(clip, 1.0f, 1.0f, 0.5f);
   MAT_ELEM_4X4(clip, 2, 3) = 0.5f;
   MAT_ELEM_4X4(clip, 0, 3) = -1.0f / pass->width;
   MAT_ELEM_4X4(clip, 1, 3) = 1.0f / pass->height;
   render_fill_transform(&transform, frame, pass, &clip);
   render_fill_lighting(&lighting, frame, pass);
   IDirect3DDevice9_SetVertexShaderConstantF(d9.dev, 0,
         transform.model.data, sizeof(transform) / (4 * sizeof(float)));
   IDirect3DDevice9_SetPixelShaderConstantF(d9.dev, 0,
         lighting.light, sizeof(lighting) / (4 * sizeof(float)));

   for (i = 0; render_get_draw(pass, i, d9.num_parts, &draw); i++)
   {
      const struct d9_part *part = &d9.parts[draw.part];
      UINT first     = part->first + draw.first;
      UINT triangles = draw.count ? draw.count / 3 : part->triangles;
      for (j = 0; j < 2; j++)
      {
         if (bound[j] == part->maps[j])
            continue;
         bound[j] = part->maps[j];
         IDirect3DDevice9_SetTexture(d9.dev, j,
               (IDirect3DBaseTexture9*)bound[j]);
      }
      IDirect3DDevice9_SetPixelShaderConstantF(d9.dev, 3,
            part->material.ambient,
            sizeof(part->material) / (4 * sizeof(float)));
      if (blended != (part->blend && frame->mode != RENDER_MODE_IMAGE))
      {
         blended = !blended;
         IDirect3DDevice9_SetRenderState(d9.dev, D3DRS_ALPHABLENDENABLE,
               blended);
      }
      if (instanced != (part->instances != 0))
      {
         instanced = !instanced;
         d9_enable_instances(instanced);
      }
      if (instanced)
         d9_draw_instances(part, first, triangles);
      else if (triangles)
         IDirect3DDevice9_DrawPrimitive(d9.dev, D3DPT_TRIANGLELIST,
               first, triangles);
   }
   if (instanced)
      d9_enable_instances(false);
   if (blended)
      IDirect3DDevice9_SetRenderState(d9.dev, D3DRS_ALPHABLENDENABLE, FALSE);
}

static bool d9_draw(struct d9_slot *slot, const struct render_frame *frame)
{
   unsigned i;
   HRESULT hr;
   IDirect3DSurface9 *surface = NULL;

   if (     !d9_ensure_target(slot, frame->width, frame->height)
         || FAILED(IDirect3DTexture9_GetSurfaceLevel(slot->color, 0,
               &surface)))
      return false;

   /* Not sampled from while it is drawn to */
   IDirect3DDevice9_SetTexture(d9.dev, 0, NULL);
   IDirect3DDevice9_SetTexture(d9.dev, 1, NULL);
   hr = IDirect3DDevice9_SetRenderTarget(d9.dev, 0, surface);
   D3D_RELEASE(surface);
   if (FAILED(hr))
      return false;
   for (i = 1; i < d9.caps.NumSimultaneousRTs; i++)
      IDirect3DDevice9_SetRenderTarget(d9.dev, i, NULL);
   IDirect3DDevice9_SetDepthStencilSurface(d9.dev, d9.depth);

   if (FAILED(IDirect3DDevice9_BeginScene(d9.dev)))
      return false;
   d9_set_state(frame->mode);
   /* The whole of it: setting a target sets the viewport to it. */
   IDirect3DDevice9_Clear(d9.dev, 0, NULL, D3DCLEAR_TARGET | D3DCLEAR_ZBUFFER,
         D3DCOLOR_ARGB(255, 51, 51, 51), 1.0f, 0);
   for (i = 0; i < frame->num_passes; i++)
      d9_draw_pass(frame, &frame->passes[i]);
   IDirect3DDevice9_EndScene(d9.dev);
   return true;
}

static bool d9_render(const struct render_frame *frame,
      retro_video_refresh_t video_cb)
{
   bool ret;
   unsigned index;
   const struct retro_hw_render_interface_d3d9 *iface = d9.iface;

   if (!d9.num_parts || !frame->width || !frame->height)
      return false;

   index = iface->get_sync_index(iface->handle);
   if (index >= D3D_MAX_SLOTS)
      return false;
   iface->wait_sync_index(iface->handle);

   iface->lock_context(iface->handle);
   ret = d9_draw(&d9.slots[index], frame);
   if (ret)
      iface->set_texture(iface->handle, d9.slots[index].color);
   iface->unlock_context(iface->handle);

   if (ret)
      video_cb(RETRO_HW_FRAME_BUFFER_VALID, frame->width, frame->height, 0);
   return ret;
}

const struct renderer renderer_d3d9 = {
   "Direct3D 9",
   NULL,
   d9_init,
   d9_destroy,
   d9_scene_begin,
   d9_scene_end,
   d9_render
};

#endif /* HAVE_D3D9 */
