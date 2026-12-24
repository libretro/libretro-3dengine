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

#include "gl_common.h"

#include <stdlib.h>
#include <string.h>

#include "texture.h"
#include "../program.h"

#ifndef GL_TEXTURE_MAX_ANISOTROPY_EXT
#define GL_TEXTURE_MAX_ANISOTROPY_EXT 0x84FE
#endif
#ifndef GL_MAX_TEXTURE_MAX_ANISOTROPY_EXT
#define GL_MAX_TEXTURE_MAX_ANISOTROPY_EXT 0x84FF
#endif
#ifndef GL_COMPRESSED_RGBA_S3TC_DXT1_EXT
#define GL_COMPRESSED_RGBA_S3TC_DXT1_EXT 0x83F1
#endif
#ifndef GL_COMPRESSED_RGBA_S3TC_DXT3_EXT
#define GL_COMPRESSED_RGBA_S3TC_DXT3_EXT 0x83F2
#endif
#ifndef GL_COMPRESSED_RGBA_S3TC_DXT5_EXT
#define GL_COMPRESSED_RGBA_S3TC_DXT5_EXT 0x83F3
#endif
#ifndef GL_COMPRESSED_RED_RGTC1
#define GL_COMPRESSED_RED_RGTC1 0x8DBB
#endif
#ifndef GL_COMPRESSED_RG_RGTC2
#define GL_COMPRESSED_RG_RGTC2 0x8DBD
#endif
#ifndef GL_COMPRESSED_RGBA_BPTC_UNORM_ARB
#define GL_COMPRESSED_RGBA_BPTC_UNORM_ARB 0x8E8C
#endif

static struct
{
   GLint max_anisotropy;
   bool map;
   bool pbo;
} gl_caps;

gl_draw_instanced_t gl_draw_instanced;
gl_divisor_t gl_divisor;

/* By name: glsym has the core functions for OpenGL but not for OpenGL ES. */
static void gl_common_init_instancing(void)
{
   const char *draw       = NULL;
   const char *divisor    = NULL;
   const char *version    = (const char*)glGetString(GL_VERSION);
   const char *extensions = NULL;

   gl_draw_instanced = NULL;
   gl_divisor        = NULL;
   if (!version)
      return;
#ifdef HAVE_OPENGLES
   if (!strncmp(version, "OpenGL ES ", 10) && version[10] >= '3')
#else
   if (     version[0] >= '4'
         || (version[0] == '3' && version[1] == '.' && version[2] >= '3'))
#endif
   {
      draw    = "glDrawArraysInstanced";
      divisor = "glVertexAttribDivisor";
   }
   else if ((extensions = (const char*)glGetString(GL_EXTENSIONS)))
   {
      if (     strstr(extensions, "GL_ARB_draw_instanced")
            && strstr(extensions, "GL_ARB_instanced_arrays"))
      {
         draw    = "glDrawArraysInstancedARB";
         divisor = "glVertexAttribDivisorARB";
      }
      else if (strstr(extensions, "GL_EXT_instanced_arrays"))
      {
         draw    = "glDrawArraysInstancedEXT";
         divisor = "glVertexAttribDivisorEXT";
      }
   }
   if (!draw)
      return;
   gl_draw_instanced = (gl_draw_instanced_t)hw_render.get_proc_address(draw);
   gl_divisor        = (gl_divisor_t)hw_render.get_proc_address(divisor);
   if (!gl_draw_instanced || !gl_divisor)
      gl_draw_instanced = NULL;
}

void gl_common_init(void)
{
   rglgen_resolve_symbols(hw_render.get_proc_address);
   gl_common_init_instancing();
   memset(&gl_caps, 0, sizeof(gl_caps));
#ifndef HAVE_OPENGLES
   {
      const char *version = (const char*)glGetString(GL_VERSION);
      if (version)
      {
         gl_caps.map = version[0] >= '2' && version[0] <= '9';
         /* Core from 2.1 on */
         gl_caps.pbo = version[0] >= '3' && version[0] <= '9';
         if (version[0] == '2' && version[1] == '.' && version[2] >= '1')
            gl_caps.pbo = true;
      }
      glGetIntegerv(GL_MAX_TEXTURE_MAX_ANISOTROPY_EXT,
            &gl_caps.max_anisotropy);
      if (log_cb)
         log_cb(RETRO_LOG_INFO, "Max anisotropy: %d.\n",
               gl_caps.max_anisotropy);
   }
#endif
}

/* ---- buffers -------------------------------------------------------- */

void *gl_upload_begin(struct gl_upload *up, GLenum target, GLuint buffer,
      size_t size)
{
   up->target = target;
   up->size   = size;
   up->data   = NULL;
   up->mapped = false;

   glBindBuffer(target, buffer);
#ifndef HAVE_OPENGLES
   if (gl_caps.map)
   {
      glBufferData(target, size, NULL, GL_STATIC_DRAW);
      up->data   = glMapBuffer(target, GL_WRITE_ONLY);
      up->mapped = up->data != NULL;
   }
#endif
   if (!up->data)
      up->data = malloc(size);
   return up->data;
}

bool gl_upload_end(struct gl_upload *up)
{
   bool ret = up->data != NULL;
   if (up->mapped)
   {
#ifndef HAVE_OPENGLES
      ret = glUnmapBuffer(up->target) == GL_TRUE;
#endif
   }
   else if (up->data)
   {
      glBufferData(up->target, up->size, up->data, GL_STATIC_DRAW);
      free(up->data);
   }
   up->data   = NULL;
   up->mapped = false;
   return ret;
}

/* ---- programs ------------------------------------------------------- */

static GLuint gl_shader_new(GLenum type, const char *const *source,
      GLsizei count)
{
   GLint status  = 0;
   GLuint shader = glCreateShader(type);

   /* The parameter lost and gained a const across versions of gl.h. */
   glShaderSource(shader, count, (const GLchar**)source, NULL);
   glCompileShader(shader);
   glGetShaderiv(shader, GL_COMPILE_STATUS, &status);
   if (!status)
   {
      char info[1024];
      info[0] = '\0';
      glGetShaderInfoLog(shader, sizeof(info), NULL, info);
      if (log_cb)
         log_cb(RETRO_LOG_ERROR, "Shader error: %s\n", info);
      glDeleteShader(shader);
      return 0;
   }
   return shader;
}

GLuint gl_program_new(const char *const *vertex, GLsizei num_vertex,
      const char *const *fragment, GLsizei num_fragment,
      const char *const *attribs, unsigned num_attribs)
{
   unsigned i;
   GLint status = 0;
   GLuint prog  = glCreateProgram();
   GLuint vert  = gl_shader_new(GL_VERTEX_SHADER, vertex, num_vertex);
   GLuint frag  = gl_shader_new(GL_FRAGMENT_SHADER, fragment, num_fragment);

   if (vert && frag)
   {
      glAttachShader(prog, vert);
      glAttachShader(prog, frag);
      for (i = 0; i < num_attribs; i++)
         glBindAttribLocation(prog, i, attribs[i]);
      glLinkProgram(prog);
      glGetProgramiv(prog, GL_LINK_STATUS, &status);
      if (!status)
      {
         char info[1024];
         info[0] = '\0';
         glGetProgramInfoLog(prog, sizeof(info), NULL, info);
         if (log_cb)
            log_cb(RETRO_LOG_ERROR, "Link error: %s\n", info);
      }
   }

   /* Attached ones go when the program does. */
   if (vert)
      glDeleteShader(vert);
   if (frag)
      glDeleteShader(frag);
   if (!status)
   {
      glDeleteProgram(prog);
      return 0;
   }
   return prog;
}

/* ---- textures ------------------------------------------------------- */

struct gl_texture_upload
{
   struct gl_upload upload;
   GLuint pbo;
   unsigned width;
   unsigned height;
};

static uint8_t *gl_texture_begin(void *userdata, unsigned width,
      unsigned height, size_t *pitch)
{
   struct gl_texture_upload *tex = (struct gl_texture_upload*)userdata;
   size_t size                   = (size_t)width * height * 4;

   if (tex->upload.mapped)
      gl_upload_end(&tex->upload);
   free(tex->upload.data);

   tex->width  = width;
   tex->height = height;
   *pitch      = (size_t)width * 4;

#ifndef HAVE_OPENGLES
   /* Decode into the driver's memory: glTexImage2D then has nothing to
    * copy on the CPU. */
   if (gl_caps.pbo)
   {
      if (!tex->pbo)
         glGenBuffers(1, &tex->pbo);
      gl_upload_begin(&tex->upload, GL_PIXEL_UNPACK_BUFFER, tex->pbo, size);
      if (tex->upload.mapped)
         return (uint8_t*)tex->upload.data;
      free(tex->upload.data);
      glBindBuffer(GL_PIXEL_UNPACK_BUFFER, 0);
   }
#endif
   tex->upload.mapped = false;
   tex->upload.data   = malloc(size);
   return (uint8_t*)tex->upload.data;
}

/* The pixels, from wherever they went, to the bound texture. */
static bool gl_texture_end(struct gl_texture_upload *tex, bool loaded)
{
   const void *pixels = tex->upload.data;

#ifndef HAVE_OPENGLES
   if (tex->upload.mapped)
   {
      if (!gl_upload_end(&tex->upload))
         loaded = false;
      pixels = NULL;
   }
#endif
   if (loaded)
      glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, tex->width, tex->height, 0,
            GL_RGBA, GL_UNSIGNED_BYTE, pixels);
   free(tex->upload.data);
   tex->upload.data = NULL;
#ifndef HAVE_OPENGLES
   if (tex->pbo)
   {
      glBindBuffer(GL_PIXEL_UNPACK_BUFFER, 0);
      glDeleteBuffers(1, &tex->pbo);
      tex->pbo = 0;
   }
#endif
   return loaded;
}

#ifndef HAVE_OPENGLES
static GLenum gl_compressed_format(enum texture_gpu_format format)
{
   const char *need = NULL;
   GLenum ret       = 0;
   const char *ext  = (const char*)glGetString(GL_EXTENSIONS);

   switch (format)
   {
      case TEXTURE_GPU_FORMAT_BC1:
         ret  = GL_COMPRESSED_RGBA_S3TC_DXT1_EXT;
         need = "GL_EXT_texture_compression_s3tc";
         break;
      case TEXTURE_GPU_FORMAT_BC2:
         ret  = GL_COMPRESSED_RGBA_S3TC_DXT3_EXT;
         need = "GL_EXT_texture_compression_s3tc";
         break;
      case TEXTURE_GPU_FORMAT_BC3:
         ret  = GL_COMPRESSED_RGBA_S3TC_DXT5_EXT;
         need = "GL_EXT_texture_compression_s3tc";
         break;
      case TEXTURE_GPU_FORMAT_BC4:
         ret  = GL_COMPRESSED_RED_RGTC1;
         need = "GL_ARB_texture_compression_rgtc";
         break;
      case TEXTURE_GPU_FORMAT_BC5:
         ret  = GL_COMPRESSED_RG_RGTC2;
         need = "GL_ARB_texture_compression_rgtc";
         break;
      case TEXTURE_GPU_FORMAT_BC7:
         ret  = GL_COMPRESSED_RGBA_BPTC_UNORM_ARB;
         need = "GL_ARB_texture_compression_bptc";
         break;
      default:
         break;
   }
   return need && ext && strstr(ext, need) ? ret : 0;
}
#endif

GLuint gl_texture_load(const char *path, bool mipmap, bool *translucent)
{
   GLuint name;
   struct gl_texture_upload tex;
   struct texture_sink sink;
   struct texture_image img;
   enum texture_result result;
   bool loaded = false;

   memset(&tex, 0, sizeof(tex));
   memset(&sink, 0, sizeof(sink));
   sink.begin    = gl_texture_begin;
   sink.userdata = &tex;
   sink.rgba     = true;
   sink.mipmap   = mipmap;
#ifndef HAVE_OPENGLES
   sink.want_compressed = true;
#endif

   result = texture_load(path, &sink, &img);

   glGenTextures(1, &name);
   glBindTexture(GL_TEXTURE_2D, name);

#ifndef HAVE_OPENGLES
   if (result == TEXTURE_COMPRESSED)
   {
      unsigned i;
      const struct texture_compressed *tc = img.compressed;
      GLenum format                       = gl_compressed_format(tc->format);

      if (format)
      {
         for (i = 0; i < tc->num_mips; i++)
            glCompressedTexImage2D(GL_TEXTURE_2D, i, format,
                  tc->mips[i].width, tc->mips[i].height, 0,
                  (GLsizei)tc->mips[i].size, tc->mips[i].data);
         glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAX_LEVEL,
               tc->num_mips - 1);
         loaded = true;
         image_texture_free(&img);
      }
      else if (texture_decompress(&img, &sink))
         result = TEXTURE_PIXELS;
   }
#endif
   if (!loaded)
   {
      loaded = gl_texture_end(&tex, result == TEXTURE_PIXELS);
      if (loaded && mipmap)
         glGenerateMipmap(GL_TEXTURE_2D);
   }

   *translucent = sink.translucent;
   if (!loaded)
   {
      if (log_cb)
         log_cb(RETRO_LOG_ERROR, "Failed to load image: %s\n", path);
      glBindTexture(GL_TEXTURE_2D, 0);
      glDeleteTextures(1, &name);
      return 0;
   }

   if (mipmap)
   {
      glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
      glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER,
            GL_LINEAR_MIPMAP_LINEAR);
      if (gl_caps.max_anisotropy > 1)
         glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAX_ANISOTROPY_EXT,
               gl_caps.max_anisotropy);
   }
   else
   {
      glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
      glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
   }
   glBindTexture(GL_TEXTURE_2D, 0);
   return name;
}

GLuint gl_texture_white(void)
{
   static const GLubyte white[4] = { 255, 255, 255, 255 };
   GLuint name;
   glGenTextures(1, &name);
   glBindTexture(GL_TEXTURE_2D, name);
   glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, 1, 1, 0,
         GL_RGBA, GL_UNSIGNED_BYTE, white);
   glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
   glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
   glBindTexture(GL_TEXTURE_2D, 0);
   return name;
}
