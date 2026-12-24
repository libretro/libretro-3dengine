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

#ifdef HAVE_METAL

/* Metal has no C interface: this sends its objects their messages through
 * the Objective-C runtime. Nothing here needs Metal's headers or links to
 * its framework, the device comes from the frontend. */

#include <stddef.h>
#include <stdlib.h>
#include <string.h>

#include <TargetConditionals.h>
#include <objc/message.h>
#include <objc/runtime.h>

#include <retro_miscellaneous.h>
#include <libretro_metal.h>

#include "math3d.h"
#include "shaders/mesh_air.h"
#include "../program.h"

/* Of libdispatch. Its header has this only where the compiler has blocks.
 * Without a destructor the data is copied. */
extern id dispatch_data_create(const void *buffer, size_t size, void *queue,
      void *destructor);

typedef unsigned long mtl_uint; /* NSUInteger */

/* From Metal's headers */
#define MTL_PIXEL_FORMAT_RGBA8     70
#define MTL_PIXEL_FORMAT_BC1       130
#define MTL_PIXEL_FORMAT_BC2       132
#define MTL_PIXEL_FORMAT_BC3       134
#define MTL_PIXEL_FORMAT_BC4       140
#define MTL_PIXEL_FORMAT_BC5       142
#define MTL_PIXEL_FORMAT_BC7       152
#define MTL_PIXEL_FORMAT_DEPTH32   252
#define MTL_STORAGE_SHARED         0
#define MTL_STORAGE_PRIVATE        2
#define MTL_STORAGE_MEMORYLESS     3
#define MTL_RESOURCE_STORAGE(mode) ((mode) << 4)
#define MTL_USAGE_SHADER_READ      1
#define MTL_USAGE_RENDER_TARGET    4
#define MTL_VERTEX_FLOAT2          29
#define MTL_VERTEX_FLOAT3          30
#define MTL_STEP_PER_VERTEX        1
#define MTL_STEP_PER_INSTANCE      2
#define MTL_BLEND_ONE              1
#define MTL_BLEND_SRC_ALPHA        4
#define MTL_BLEND_INV_SRC_ALPHA    5
#define MTL_COMPARE_LESS           1
#define MTL_FILTER_LINEAR          1
#define MTL_MIP_FILTER_LINEAR      2
#define MTL_ADDRESS_REPEAT         2
#define MTL_CULL_BACK              2
#define MTL_WINDING_CCW            1
#define MTL_PRIMITIVE_TRIANGLE     3
#define MTL_LOAD_CLEAR             2
#define MTL_STORE                  1
#define MTL_GPU_FAMILY_APPLE1      1001

typedef struct { mtl_uint width, height, depth; } mtl_size;
typedef struct { mtl_uint x, y, z; } mtl_origin;
typedef struct { mtl_origin origin; mtl_size size; } mtl_region;
typedef struct { mtl_uint x, y, width, height; } mtl_scissor;
typedef struct { double red, green, blue, alpha; } mtl_color;
typedef struct
{
   double x, y, width, height, znear, zfar;
} mtl_viewport;

/* Where the shaders have them, see tools/gen_air.py */
enum mtl_vertex_buffer
{
   MTL_VERTICES = 0,
   MTL_INSTANCES,
   MTL_TRANSFORM
};

enum mtl_fragment_buffer
{
   MTL_LIGHTING = 0,
   MTL_MATERIAL
};

/* The most sync indices a frontend can have, the bits of its mask */
#define MTL_MAX_SLOTS 32

struct mtl_part
{
   id maps[2];             /* borrowed from mtl.textures */
   unsigned first;
   unsigned count;
   unsigned first_instance;
   unsigned num_instances;
   bool blend;
};

/* A frame's texture, one per sync index */
struct mtl_slot
{
   id color;
   unsigned width;
   unsigned height;
};

static struct
{
   const struct retro_hw_render_interface_metal *iface;
   id dev;
   id queue;
   bool unified;           /* one memory for the CPU and the GPU */
   bool tiled;             /* depth can live in tile memory alone */
   bool compressed;        /* takes the BC formats */
   bool inited;

   id pipelines[RENDER_MODE_COUNT][2]; /* the second blends */
   id depth_state;
   id sampler;
   id sampler_nearest;

   struct mtl_slot slots[MTL_MAX_SLOTS];
   id depth;
   unsigned depth_width;
   unsigned depth_height;

   /* The scene */
   id vertices;
   id vertices_staging;    /* where the memory is not unified */
   mtl_uint vertices_size;
   mtl_uint instances;     /* where in vertices */
   id materials;           /* struct render_material for every part */
   id *textures;           /* the last one is plain white */
   struct mtl_part *parts;
   unsigned num_textures;
   unsigned num_parts;
   bool nearest;           /* obj_scene.nearest */

   /* What every draw sends */
   SEL set_pipeline;
   SEL set_vertex_offset;
   SEL set_fragment_offset;
   SEL set_fragment_texture;
   SEL draw;
} mtl;

static void mtl_log(enum retro_log_level level, const char *msg)
{
   if (log_cb)
      log_cb(level, "[Metal] %s\n", msg);
}

/* ---- messages, by what they take and return -------------------------- */

/* objc_msgSend() goes on to the method with the arguments as they are: it
 * has to be called as what the method is, never as what it is declared. */
static void (*mtl_message)(void) = (void (*)(void))objc_msgSend;

static id mtl_send(id object, const char *name)
{
   return ((id (*)(id, SEL))mtl_message)(object, sel_registerName(name));
}

static id mtl_send_uint(id object, const char *name, mtl_uint value)
{
   return ((id (*)(id, SEL, mtl_uint))mtl_message)(object,
         sel_registerName(name), value);
}

static id mtl_send_id(id object, const char *name, id value)
{
   return ((id (*)(id, SEL, id))mtl_message)(object,
         sel_registerName(name), value);
}

static void mtl_set(id object, const char *name, mtl_uint value)
{
   ((void (*)(id, SEL, mtl_uint))mtl_message)(object,
         sel_registerName(name), value);
}

static void mtl_set_bool(id object, const char *name, bool value)
{
   ((void (*)(id, SEL, BOOL))mtl_message)(object, sel_registerName(name),
         value ? 1 : 0);
}

static void mtl_set_id(id object, const char *name, id value)
{
   ((void (*)(id, SEL, id))mtl_message)(object, sel_registerName(name),
         value);
}

static void mtl_set_id_at(id object, const char *name, id value,
      mtl_uint index)
{
   ((void (*)(id, SEL, id, mtl_uint))mtl_message)(object,
         sel_registerName(name), value, index);
}

static void mtl_set_buffer(id object, const char *name, id buffer,
      mtl_uint offset, mtl_uint index)
{
   ((void (*)(id, SEL, id, mtl_uint, mtl_uint))mtl_message)(object,
         sel_registerName(name), buffer, offset, index);
}

static void mtl_set_bytes(id object, const char *name, const void *bytes,
      mtl_uint size, mtl_uint index)
{
   ((void (*)(id, SEL, const void*, mtl_uint, mtl_uint))mtl_message)(object,
         sel_registerName(name), bytes, size, index);
}

/* A yes or no that an older system does not know the question of */
static bool mtl_ask(id object, const char *name, bool otherwise)
{
   SEL sel = sel_registerName(name);
   if (!((BOOL (*)(id, SEL, SEL))mtl_message)(object,
            sel_registerName("respondsToSelector:"), sel))
      return otherwise;
   return ((BOOL (*)(id, SEL))mtl_message)(object, sel) != 0;
}

/* The caller's to release */
static id mtl_new(const char *name)
{
   return mtl_send((id)objc_getClass(name), "new");
}

static void mtl_release(id *object)
{
   if (*object)
      mtl_send(*object, "release");
   *object = NULL;
}

/* What the calls hand out without a reference goes with this. Every
 * entry that can meet such an object has one. */
static id mtl_pool_new(void)
{
   return mtl_new("NSAutoreleasePool");
}

static void mtl_pool_drain(id pool)
{
   mtl_send(pool, "drain");
}

/* ---- buffers and textures -------------------------------------------- */

static id mtl_buffer_new(mtl_uint size, mtl_uint storage)
{
   return ((id (*)(id, SEL, mtl_uint, mtl_uint))mtl_message)(mtl.dev,
         sel_registerName("newBufferWithLength:options:"), size,
         MTL_RESOURCE_STORAGE(storage));
}

static void *mtl_buffer_map(id buffer)
{
   return (void*)mtl_send(buffer, "contents");
}

static id mtl_texture_new(mtl_uint format, unsigned width, unsigned height,
      unsigned mips, mtl_uint storage, mtl_uint usage)
{
   id texture;
   id desc = mtl_new("MTLTextureDescriptor");
   mtl_set(desc, "setPixelFormat:", format);
   mtl_set(desc, "setWidth:", width);
   mtl_set(desc, "setHeight:", height);
   mtl_set(desc, "setMipmapLevelCount:", mips);
   mtl_set(desc, "setStorageMode:", storage);
   mtl_set(desc, "setUsage:", usage);
   texture = mtl_send_id(mtl.dev, "newTextureWithDescriptor:", desc);
   mtl_release(&desc);
   return texture;
}

/* A texture on its way to video memory: the decoder writes to the buffer
 * it is copied from. */
struct mtl_upload
{
   id commands;            /* a blit encoder */
   id staging;
   unsigned width;
   unsigned height;
};

static uint8_t *mtl_upload_begin(void *userdata, unsigned width,
      unsigned height, size_t *pitch)
{
   struct mtl_upload *up = (struct mtl_upload*)userdata;

   mtl_release(&up->staging);
   if (!(up->staging = mtl_buffer_new((mtl_uint)width * height * 4,
               MTL_STORAGE_SHARED)))
      return NULL;
   up->width  = width;
   up->height = height;
   *pitch     = (size_t)width * 4;
   return (uint8_t*)mtl_buffer_map(up->staging);
}

static void mtl_upload_copy(id commands, id buffer, mtl_uint offset,
      mtl_uint pitch, id texture, unsigned level,
      unsigned width, unsigned height)
{
   mtl_size size;
   mtl_origin origin;
   size.width  = width;
   size.height = height;
   size.depth  = 1;
   memset(&origin, 0, sizeof(origin));
   ((void (*)(id, SEL, id, mtl_uint, mtl_uint, mtl_uint, mtl_size, id,
         mtl_uint, mtl_uint, mtl_origin))mtl_message)(commands,
         sel_registerName("copyFromBuffer:sourceOffset:sourceBytesPerRow:"
            "sourceBytesPerImage:sourceSize:toTexture:destinationSlice:"
            "destinationLevel:destinationOrigin:"),
         buffer, offset, pitch, 0, size, texture, 0, level, origin);
}

static id mtl_upload_end(struct mtl_upload *up, bool loaded)
{
   id texture = NULL;

   if (loaded && up->staging)
   {
      unsigned mips = 1;
      unsigned size = MAX(up->width, up->height);
      if (!mtl.nearest)
         for (; size > 1; size >>= 1)
            mips++;
      if ((texture = mtl_texture_new(MTL_PIXEL_FORMAT_RGBA8, up->width,
                  up->height, mips, MTL_STORAGE_PRIVATE,
                  MTL_USAGE_SHADER_READ)))
      {
         mtl_upload_copy(up->commands, up->staging, 0,
               (mtl_uint)up->width * 4, texture, 0, up->width, up->height);
         if (mips > 1)
            mtl_set_id(up->commands, "generateMipmapsForTexture:", texture);
      }
   }
   mtl_release(&up->staging);
   return texture;
}

/* From the file's own bytes. NULL for what the device does not take. */
static id mtl_compressed_new(id commands, const struct texture_compressed *tc)
{
   unsigned i;
   mtl_uint format;
   uint8_t *out;
   id staging, texture;
   mtl_uint size  = 0;
   unsigned block = 16;

   switch (tc->format)
   {
      case TEXTURE_GPU_FORMAT_BC1:
         format = MTL_PIXEL_FORMAT_BC1;
         block  = 8;
         break;
      case TEXTURE_GPU_FORMAT_BC2:
         format = MTL_PIXEL_FORMAT_BC2;
         break;
      case TEXTURE_GPU_FORMAT_BC3:
         format = MTL_PIXEL_FORMAT_BC3;
         break;
      case TEXTURE_GPU_FORMAT_BC4:
         format = MTL_PIXEL_FORMAT_BC4;
         block  = 8;
         break;
      case TEXTURE_GPU_FORMAT_BC5:
         format = MTL_PIXEL_FORMAT_BC5;
         break;
      case TEXTURE_GPU_FORMAT_BC7:
         format = MTL_PIXEL_FORMAT_BC7;
         break;
      default:
         return NULL;
   }
   if (     !mtl.compressed
         || (tc->mips[0].width & 3) || (tc->mips[0].height & 3)
         || tc->num_mips > IMAGE_MAX_MIPS)
      return NULL;

   for (i = 0; i < tc->num_mips; i++)
      size += (mtl_uint)((tc->mips[i].width + 3) / 4)
         * ((tc->mips[i].height + 3) / 4) * block;
   if (!(staging = mtl_buffer_new(size, MTL_STORAGE_SHARED)))
      return NULL;
   if ((texture = mtl_texture_new(format, tc->mips[0].width,
               tc->mips[0].height, tc->num_mips, MTL_STORAGE_PRIVATE,
               MTL_USAGE_SHADER_READ)))
   {
      mtl_uint at = 0;
      out         = (uint8_t*)mtl_buffer_map(staging);
      for (i = 0; i < tc->num_mips; i++)
      {
         mtl_uint pitch = (mtl_uint)((tc->mips[i].width + 3) / 4) * block;
         mtl_uint bytes = pitch * ((tc->mips[i].height + 3) / 4);
         memcpy(out + at, tc->mips[i].data, bytes);
         mtl_upload_copy(commands, staging, at, pitch, texture, i,
               tc->mips[i].width, tc->mips[i].height);
         at += bytes;
      }
   }
   mtl_release(&staging);
   return texture;
}

static id mtl_texture_load(id commands, const char *path, bool *translucent)
{
   struct texture_image img;
   struct texture_sink sink;
   struct mtl_upload up;
   enum texture_result result;

   memset(&up, 0, sizeof(up));
   up.commands          = commands;
   memset(&sink, 0, sizeof(sink));
   sink.begin           = mtl_upload_begin;
   sink.userdata        = &up;
   sink.rgba            = true;
   sink.mipmap          = !mtl.nearest;
   sink.want_compressed = true;

   result       = texture_load(path, &sink, &img);
   *translucent = sink.translucent;
   if (result == TEXTURE_COMPRESSED)
   {
      id texture = mtl_compressed_new(commands, img.compressed);
      if (texture)
      {
         image_texture_free(&img);
         return texture;
      }
      if (texture_decompress(&img, &sink))
         result = TEXTURE_PIXELS;
   }
   return mtl_upload_end(&up, result == TEXTURE_PIXELS);
}

static id mtl_texture_white(id commands)
{
   size_t pitch;
   struct mtl_upload up;
   uint8_t *white;
   memset(&up, 0, sizeof(up));
   up.commands = commands;
   if ((white = mtl_upload_begin(&up, 1, 1, &pitch)))
      memset(white, 0xff, 4);
   return mtl_upload_end(&up, white != NULL);
}

/* ---- the scene -------------------------------------------------------
 * Command buffers keep what they use, so all of this can be released with
 * frames still being drawn from it. */

static void mtl_free_geometry(void)
{
   mtl_release(&mtl.vertices);
   mtl_release(&mtl.vertices_staging);
   mtl_release(&mtl.materials);
   free(mtl.parts);
   mtl.parts     = NULL;
   mtl.num_parts = 0;
}

static void mtl_free_textures(void)
{
   unsigned i;
   for (i = 0; i < mtl.num_textures; i++)
      mtl_release(&mtl.textures[i]);
   free(mtl.textures);
   mtl.textures     = NULL;
   mtl.num_textures = 0;
}

static void mtl_free_scene(void)
{
   mtl_free_geometry();
   mtl_free_textures();
}

static struct obj_vertex *mtl_scene_begin(unsigned max_vertices,
      unsigned num_instances)
{
   struct obj_vertex *out = NULL;

   if (!mtl.inited)
      return NULL;
   mtl_free_geometry();

   mtl.instances     = (mtl_uint)RENDER_SCENE_SIZE(max_vertices, 0);
   mtl.vertices_size = (mtl_uint)RENDER_SCENE_SIZE(max_vertices,
         num_instances);
   mtl.vertices      = mtl_buffer_new(mtl.vertices_size,
         mtl.unified ? MTL_STORAGE_SHARED : MTL_STORAGE_PRIVATE);
   if (mtl.unified)
      out = mtl.vertices
         ? (struct obj_vertex*)mtl_buffer_map(mtl.vertices) : NULL;
   else if (mtl.vertices && (mtl.vertices_staging = mtl_buffer_new(
                  mtl.vertices_size, MTL_STORAGE_SHARED)))
      out = (struct obj_vertex*)mtl_buffer_map(mtl.vertices_staging);

   if (!out)
      mtl_free_scene();
   return out;
}

static bool mtl_load_textures(id commands, const struct obj_scene *scene)
{
   unsigned i;

   for (i = 0; i < scene->num_textures; i++)
   {
      char path[PATH_MAX_LENGTH];
      if (     scene->textures[i].used
            && obj_texture_path(&scene->textures[i], path, sizeof(path))
            && !(mtl.textures[i] = mtl_texture_load(commands, path,
                  &scene->textures[i].translucent))
            && log_cb)
         log_cb(RETRO_LOG_ERROR, "[Metal] Failed to load texture: %s\n", path);
   }
   return (mtl.textures[scene->num_textures] = mtl_texture_white(commands))
      != NULL;
}

static bool mtl_load_scene(const struct obj_scene *scene, bool *loaded)
{
   unsigned i, j;
   struct render_material *materials;

   if (!(mtl.materials = mtl_buffer_new(
               (mtl_uint)MAX(scene->num_parts, 1) * sizeof(*materials),
               MTL_STORAGE_SHARED)))
      return false;
   materials = (struct render_material*)mtl_buffer_map(mtl.materials);

   for (i = 0; i < scene->num_textures; i++)
      loaded[i] = mtl.textures[i] != NULL;

   for (i = 0; i < scene->num_parts; i++)
   {
      unsigned maps[2];
      const struct obj_part *part = &scene->parts[i];
      struct mtl_part *out        = &mtl.parts[i];

      render_fill_material(&materials[i], scene, part, loaded);
      render_pick_textures(scene, part, loaded, &maps[0], &maps[1]);
      for (j = 0; j < 2; j++)
         out->maps[j] = mtl.textures[maps[j]];
      out->first          = part->first;
      out->count          = part->count;
      out->first_instance = part->first_instance;
      out->num_instances  = part->num_instances;
      out->blend          = render_part_blends(scene, part);
   }
   return true;
}

static bool mtl_scene_end(const struct obj_scene *scene)
{
   id pool, buffer, commands;
   bool *loaded = NULL;
   bool ret     = false;
   bool keep    = scene && scene->keep_textures && mtl.textures
      && mtl.num_textures == scene->num_textures + 1;

   if (!scene)
   {
      mtl_free_scene();
      return false;
   }

   pool = mtl_pool_new();
   if (!keep)
   {
      mtl_free_textures();
      mtl.textures = (id*)calloc(scene->num_textures + 1,
            sizeof(*mtl.textures));
   }
   mtl.parts  = (struct mtl_part*)calloc(scene->num_parts,
         sizeof(*mtl.parts));
   loaded     = (bool*)calloc(scene->num_textures + 1, sizeof(*loaded));
   buffer     = mtl_send(mtl.queue, "commandBuffer");
   commands   = buffer ? mtl_send(buffer, "blitCommandEncoder") : NULL;

   if (commands)
   {
      if (mtl.vertices_staging)
         ((void (*)(id, SEL, id, mtl_uint, id, mtl_uint,
               mtl_uint))mtl_message)(commands,
               sel_registerName("copyFromBuffer:sourceOffset:toBuffer:"
                  "destinationOffset:size:"),
               mtl.vertices_staging, 0, mtl.vertices, 0, mtl.vertices_size);
      if (loaded && mtl.textures && mtl.parts)
      {
         mtl.num_textures = scene->num_textures + 1;
         mtl.nearest      = scene->nearest;
         mtl.num_parts    = scene->num_parts;
         ret              = (keep || mtl_load_textures(commands, scene))
            && mtl_load_scene(scene, loaded);
      }
      mtl_send(commands, "endEncoding");
      mtl_send(buffer, "commit");
   }
   free(loaded);
   mtl_release(&mtl.vertices_staging);

   if (!ret)
      mtl_free_scene();
   mtl_pool_drain(pool);
   return ret;
}

/* ---- the renderer --------------------------------------------------- */

static id mtl_function(id library, const char *name)
{
   id string = ((id (*)(id, SEL, const char*))mtl_message)(
         (id)objc_getClass("NSString"),
         sel_registerName("stringWithUTF8String:"), name);
   return mtl_send_id(library, "newFunctionWithName:", string);
}

static void mtl_log_error(const char *what, id error)
{
   id text = error ? mtl_send(error, "localizedDescription") : NULL;
   if (log_cb)
      log_cb(RETRO_LOG_ERROR, "[Metal] %s: %s\n", what,
            text ? (const char*)mtl_send(text, "UTF8String") : "no reason");
}

static void mtl_vertex_attribute(id desc, unsigned location, mtl_uint format,
      mtl_uint offset, mtl_uint buffer)
{
   id attribute = mtl_send_uint(mtl_send(desc, "attributes"),
         "objectAtIndexedSubscript:", location);
   mtl_set(attribute, "setFormat:", format);
   mtl_set(attribute, "setOffset:", offset);
   mtl_set(attribute, "setBufferIndex:", buffer);
}

static void mtl_vertex_layout(id desc, unsigned buffer, mtl_uint stride,
      mtl_uint step)
{
   id layout = mtl_send_uint(mtl_send(desc, "layouts"),
         "objectAtIndexedSubscript:", buffer);
   mtl_set(layout, "setStride:", stride);
   mtl_set(layout, "setStepFunction:", step);
}

static id mtl_pipeline_new(id vertex, id fragment, id layout, bool blend)
{
   id color, pipeline;
   id error = NULL;
   id desc  = mtl_new("MTLRenderPipelineDescriptor");

   mtl_set_id(desc, "setVertexFunction:", vertex);
   mtl_set_id(desc, "setFragmentFunction:", fragment);
   mtl_set_id(desc, "setVertexDescriptor:", layout);
   mtl_set(desc, "setDepthAttachmentPixelFormat:", MTL_PIXEL_FORMAT_DEPTH32);
   color = mtl_send_uint(mtl_send(desc, "colorAttachments"),
         "objectAtIndexedSubscript:", 0);
   mtl_set(color, "setPixelFormat:", MTL_PIXEL_FORMAT_RGBA8);
   if (blend)
   {
      mtl_set_bool(color, "setBlendingEnabled:", true);
      mtl_set(color, "setSourceRGBBlendFactor:", MTL_BLEND_SRC_ALPHA);
      mtl_set(color, "setDestinationRGBBlendFactor:",
            MTL_BLEND_INV_SRC_ALPHA);
      mtl_set(color, "setSourceAlphaBlendFactor:", MTL_BLEND_ONE);
      mtl_set(color, "setDestinationAlphaBlendFactor:",
            MTL_BLEND_INV_SRC_ALPHA);
   }
   pipeline = ((id (*)(id, SEL, id, id*))mtl_message)(mtl.dev,
         sel_registerName("newRenderPipelineStateWithDescriptor:error:"),
         desc, &error);
   if (!pipeline)
      mtl_log_error("Failed to create a pipeline", error);
   mtl_release(&desc);
   return pipeline;
}

/* Every mode's, blending and not, from the compiled library */
static bool mtl_init_pipelines(void)
{
   static const char *const names[RENDER_MODE_COUNT] = {
      "mesh_fragment0", "mesh_fragment1", "mesh_fragment2", "mesh_fragment3"
   };
   unsigned i, j;
   id data, library, vertex, layout;
   id error = NULL;
   bool ret = true;

   data    = dispatch_data_create(mesh_air, sizeof(mesh_air), NULL, NULL);
   library = ((id (*)(id, SEL, id, id*))mtl_message)(mtl.dev,
         sel_registerName("newLibraryWithData:error:"), data, &error);
   mtl_release(&data);
   if (!library)
   {
      mtl_log_error("Failed to load the shaders", error);
      return false;
   }

   layout = mtl_send((id)objc_getClass("MTLVertexDescriptor"),
         "vertexDescriptor");
   mtl_vertex_attribute(layout, 0, MTL_VERTEX_FLOAT3,
         offsetof(struct obj_vertex, vert), MTL_VERTICES);
   mtl_vertex_attribute(layout, 1, MTL_VERTEX_FLOAT3,
         offsetof(struct obj_vertex, normal), MTL_VERTICES);
   mtl_vertex_attribute(layout, 2, MTL_VERTEX_FLOAT2,
         offsetof(struct obj_vertex, tex), MTL_VERTICES);
   mtl_vertex_attribute(layout, 3, MTL_VERTEX_FLOAT3, 0, MTL_INSTANCES);
   mtl_vertex_layout(layout, MTL_VERTICES, sizeof(struct obj_vertex),
         MTL_STEP_PER_VERTEX);
   mtl_vertex_layout(layout, MTL_INSTANCES, sizeof(vec3_t),
         MTL_STEP_PER_INSTANCE);

   vertex = mtl_function(library, "mesh_vertex");
   for (i = 0; ret && i < RENDER_MODE_COUNT; i++)
   {
      id fragment = mtl_function(library, names[i]);
      for (j = 0; ret && j < (i == RENDER_MODE_IMAGE ? 1 : 2); j++)
         ret = (mtl.pipelines[i][j] = mtl_pipeline_new(vertex, fragment,
                  layout, j != 0)) != NULL;
      mtl_release(&fragment);
   }
   mtl_release(&vertex);
   mtl_release(&library);
   return ret;
}

static id mtl_sampler_new(bool nearest)
{
   id sampler;
   id desc = mtl_new("MTLSamplerDescriptor");
   mtl_set(desc, "setSAddressMode:", MTL_ADDRESS_REPEAT);
   mtl_set(desc, "setTAddressMode:", MTL_ADDRESS_REPEAT);
   if (!nearest)
   {
      mtl_set(desc, "setMinFilter:", MTL_FILTER_LINEAR);
      mtl_set(desc, "setMagFilter:", MTL_FILTER_LINEAR);
      mtl_set(desc, "setMipFilter:", MTL_MIP_FILTER_LINEAR);
      mtl_set(desc, "setMaxAnisotropy:", 16);
   }
   sampler = mtl_send_id(mtl.dev, "newSamplerStateWithDescriptor:", desc);
   mtl_release(&desc);
   return sampler;
}

static bool mtl_init_states(void)
{
   id desc = mtl_new("MTLDepthStencilDescriptor");
   mtl_set(desc, "setDepthCompareFunction:", MTL_COMPARE_LESS);
   mtl_set_bool(desc, "setDepthWriteEnabled:", true);
   mtl.depth_state = mtl_send_id(mtl.dev,
         "newDepthStencilStateWithDescriptor:", desc);
   mtl_release(&desc);

   mtl.sampler         = mtl_sampler_new(false);
   mtl.sampler_nearest = mtl_sampler_new(true);

   mtl.set_pipeline         = sel_registerName("setRenderPipelineState:");
   mtl.set_vertex_offset    = sel_registerName(
         "setVertexBufferOffset:atIndex:");
   mtl.set_fragment_offset  = sel_registerName(
         "setFragmentBufferOffset:atIndex:");
   mtl.set_fragment_texture = sel_registerName("setFragmentTexture:atIndex:");
   mtl.draw                 = sel_registerName(
         "drawPrimitives:vertexStart:vertexCount:instanceCount:");
   return mtl.depth_state && mtl.sampler && mtl.sampler_nearest;
}

/* What the device can do */
static void mtl_init_device(void)
{
#if TARGET_OS_IPHONE
   mtl.unified    = true;
   /* Of iOS 10, like textures in tile memory alone */
   mtl.tiled      = objc_getClass("MTLHeapDescriptor") != NULL;
   mtl.compressed = mtl_ask(mtl.dev, "supportsBCTextureCompression", false);
#else
   SEL family     = sel_registerName("supportsFamily:");
   mtl.unified    = mtl_ask(mtl.dev, "hasUnifiedMemory", false);
   mtl.compressed = mtl_ask(mtl.dev, "supportsBCTextureCompression", true);
   mtl.tiled      = ((BOOL (*)(id, SEL, SEL))mtl_message)(mtl.dev,
         sel_registerName("respondsToSelector:"), family)
      && ((BOOL (*)(id, SEL, long))mtl_message)(mtl.dev, family,
            MTL_GPU_FAMILY_APPLE1);
#endif
}

static void mtl_destroy(void)
{
   unsigned i, j;

   if (!mtl.iface)
      return;
   mtl.iface->set_texture(mtl.iface->handle, NULL);
   mtl_free_scene();
   for (i = 0; i < MTL_MAX_SLOTS; i++)
      mtl_release(&mtl.slots[i].color);
   mtl_release(&mtl.depth);
   for (i = 0; i < RENDER_MODE_COUNT; i++)
      for (j = 0; j < 2; j++)
         mtl_release(&mtl.pipelines[i][j]);
   mtl_release(&mtl.depth_state);
   mtl_release(&mtl.sampler);
   mtl_release(&mtl.sampler_nearest);
   memset(&mtl, 0, sizeof(mtl));
}

static bool mtl_init(retro_environment_t environ_cb)
{
   id pool;
   const struct retro_hw_render_interface_metal *iface = NULL;

   mtl_destroy();

   if (     !environ_cb(RETRO_ENVIRONMENT_GET_HW_RENDER_INTERFACE,
               (void*)&iface)
         || !iface
         || iface->interface_type != RETRO_HW_RENDER_INTERFACE_METAL
         || iface->interface_version < RETRO_HW_RENDER_INTERFACE_METAL_VERSION)
   {
      mtl_log(RETRO_LOG_ERROR, "No usable render interface.");
      return false;
   }

   mtl.iface  = iface;
   mtl.dev    = (id)iface->device;
   mtl.queue  = (id)iface->command_queue;

   pool       = mtl_pool_new();
   mtl_init_device();
   mtl.inited = mtl_init_pipelines() && mtl_init_states();
   mtl_pool_drain(pool);

   if (!mtl.inited)
   {
      mtl_log(RETRO_LOG_ERROR, "Failed to create renderer objects.");
      mtl_destroy();
      return false;
   }
   return true;
}

static bool mtl_ensure_target(struct mtl_slot *slot,
      unsigned width, unsigned height)
{
   if (mtl.depth_width != width || mtl.depth_height != height)
   {
      mtl_release(&mtl.depth);
      mtl.depth_width  = 0;
      if (!(mtl.depth = mtl_texture_new(MTL_PIXEL_FORMAT_DEPTH32, width,
                  height, 1, mtl.tiled ? MTL_STORAGE_MEMORYLESS
                  : MTL_STORAGE_PRIVATE, MTL_USAGE_RENDER_TARGET)))
         return false;
      mtl.depth_width  = width;
      mtl.depth_height = height;
   }

   if (slot->width == width && slot->height == height)
      return true;

   mtl_release(&slot->color);
   slot->width  = 0;
   if (!(slot->color = mtl_texture_new(MTL_PIXEL_FORMAT_RGBA8, width, height,
               1, MTL_STORAGE_PRIVATE,
               MTL_USAGE_RENDER_TARGET | MTL_USAGE_SHADER_READ)))
      return false;
   slot->width  = width;
   slot->height = height;
   return true;
}

/* Color and depth cleared; the depth is of no use after the pass */
static id mtl_pass_begin(id buffer, id color)
{
   mtl_color grey;
   id attachment;
   id desc    = mtl_send((id)objc_getClass("MTLRenderPassDescriptor"),
         "renderPassDescriptor");

   grey.red   = 0.2;
   grey.green = 0.2;
   grey.blue  = 0.2;
   grey.alpha = 1.0;

   attachment = mtl_send_uint(mtl_send(desc, "colorAttachments"),
         "objectAtIndexedSubscript:", 0);
   mtl_set_id(attachment, "setTexture:", color);
   mtl_set(attachment, "setLoadAction:", MTL_LOAD_CLEAR);
   mtl_set(attachment, "setStoreAction:", MTL_STORE);
   ((void (*)(id, SEL, mtl_color))mtl_message)(attachment,
         sel_registerName("setClearColor:"), grey);

   attachment = mtl_send(desc, "depthAttachment");
   mtl_set_id(attachment, "setTexture:", mtl.depth);
   mtl_set(attachment, "setLoadAction:", MTL_LOAD_CLEAR);
   mtl_set(attachment, "setStoreAction:", 0);
   ((void (*)(id, SEL, double))mtl_message)(attachment,
         sel_registerName("setClearDepth:"), 1.0);

   return mtl_send_id(buffer, "renderCommandEncoderWithDescriptor:", desc);
}

static void mtl_set_viewport(id commands, const struct render_pass *pass)
{
   mtl_viewport viewport;
   mtl_scissor scissor;

   viewport.x      = pass->x;
   viewport.y      = 0.0;
   viewport.width  = pass->width;
   viewport.height = pass->height;
   viewport.znear  = 0.0;
   viewport.zfar   = 1.0;
   ((void (*)(id, SEL, mtl_viewport))mtl_message)(commands,
         sel_registerName("setViewport:"), viewport);

   scissor.x       = pass->x;
   scissor.y       = 0;
   scissor.width   = pass->width;
   scissor.height  = pass->height;
   ((void (*)(id, SEL, mtl_scissor))mtl_message)(commands,
         sel_registerName("setScissorRect:"), scissor);
}

static void mtl_draw_pass(id commands, const struct render_frame *frame,
      const struct render_pass *pass)
{
   unsigned i, j;
   struct render_draw draw;
   math_matrix_4x4 clip;
   struct render_transform transform;
   struct render_lighting lighting;
   id bound[2]       = { NULL, NULL };
   id pipeline       = NULL;
   unsigned instance = 0;

   mtl_set_viewport(commands, pass);

   /* Depth from 0 */
   matrix_4x4_scale(clip, 1.0f, 1.0f, 0.5f);
   MAT_ELEM_4X4(clip, 2, 3) = 0.5f;
   render_fill_transform(&transform, frame, pass, &clip);
   render_fill_lighting(&lighting, frame, pass);
   mtl_set_bytes(commands, "setVertexBytes:length:atIndex:", &transform,
         sizeof(transform), MTL_TRANSFORM);
   mtl_set_bytes(commands, "setFragmentBytes:length:atIndex:", &lighting,
         sizeof(lighting), MTL_LIGHTING);
   mtl_set_buffer(commands, "setVertexBuffer:offset:atIndex:",
         mtl.vertices, mtl.instances, MTL_INSTANCES);

   for (i = 0; render_get_draw(pass, i, mtl.num_parts, &draw); i++)
   {
      const struct mtl_part *part = &mtl.parts[draw.part];
      id wanted = mtl.pipelines[frame->mode]
         [part->blend && frame->mode != RENDER_MODE_IMAGE];

      if (pipeline != wanted)
      {
         pipeline = wanted;
         ((void (*)(id, SEL, id))mtl_message)(commands, mtl.set_pipeline,
               pipeline);
      }
      for (j = 0; j < 2; j++)
      {
         if (bound[j] == part->maps[j])
            continue;
         bound[j] = part->maps[j];
         ((void (*)(id, SEL, id, mtl_uint))mtl_message)(commands,
               mtl.set_fragment_texture, bound[j], j);
      }
      /* An offset, as the first iPhones with Metal have no base instance */
      if (instance != part->first_instance)
      {
         instance = part->first_instance;
         ((void (*)(id, SEL, mtl_uint, mtl_uint))mtl_message)(commands,
               mtl.set_vertex_offset,
               mtl.instances + (mtl_uint)instance * sizeof(vec3_t),
               MTL_INSTANCES);
      }
      ((void (*)(id, SEL, mtl_uint, mtl_uint))mtl_message)(commands,
            mtl.set_fragment_offset,
            (mtl_uint)draw.part * sizeof(struct render_material),
            MTL_MATERIAL);
      ((void (*)(id, SEL, mtl_uint, mtl_uint, mtl_uint,
            mtl_uint))mtl_message)(commands, mtl.draw,
            MTL_PRIMITIVE_TRIANGLE, part->first + draw.first,
            draw.count ? draw.count : part->count, part->num_instances);
   }
}

static bool mtl_draw(struct mtl_slot *slot, const struct render_frame *frame)
{
   unsigned i;
   id buffer, commands, sampler;

   if (     !mtl_ensure_target(slot, frame->width, frame->height)
         || !(buffer   = mtl_send(mtl.queue, "commandBuffer"))
         || !(commands = mtl_pass_begin(buffer, slot->color)))
      return false;

   mtl_set_id(commands, "setDepthStencilState:", mtl.depth_state);
   mtl_set(commands, "setCullMode:", MTL_CULL_BACK);
   mtl_set(commands, "setFrontFacingWinding:", MTL_WINDING_CCW);
   mtl_set_buffer(commands, "setVertexBuffer:offset:atIndex:",
         mtl.vertices, 0, MTL_VERTICES);
   mtl_set_buffer(commands, "setFragmentBuffer:offset:atIndex:",
         mtl.materials, 0, MTL_MATERIAL);
   sampler = mtl.nearest ? mtl.sampler_nearest : mtl.sampler;
   for (i = 0; i < 2; i++)
      mtl_set_id_at(commands, "setFragmentSamplerState:atIndex:", sampler, i);

   for (i = 0; i < frame->num_passes; i++)
      mtl_draw_pass(commands, frame, &frame->passes[i]);

   mtl_send(commands, "endEncoding");
   /* Before video_cb: the frontend's work on the queue comes after */
   mtl_send(buffer, "commit");
   mtl.iface->set_texture(mtl.iface->handle, slot->color);
   return true;
}

static bool mtl_render(const struct render_frame *frame,
      retro_video_refresh_t video_cb)
{
   id pool;
   bool ret;
   unsigned index;

   if (!mtl.num_parts || !frame->width || !frame->height)
      return false;
   index = mtl.iface->get_sync_index(mtl.iface->handle);
   if (index >= MTL_MAX_SLOTS)
      return false;
   mtl.iface->wait_sync_index(mtl.iface->handle);

   pool = mtl_pool_new();
   ret  = mtl_draw(&mtl.slots[index], frame);
   mtl_pool_drain(pool);

   if (ret)
      video_cb(RETRO_HW_FRAME_BUFFER_VALID, frame->width, frame->height, 0);
   return ret;
}

const struct renderer renderer_metal = {
   "Metal",
   NULL,
   mtl_init,
   mtl_destroy,
   mtl_scene_begin,
   mtl_scene_end,
   mtl_render
};

#endif /* HAVE_METAL */
