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

#ifndef ENGINE_GL_COMMON_H__
#define ENGINE_GL_COMMON_H__

#include <stddef.h>
#include <boolean.h>
#include <glsym/glsym.h>

/* Programs, buffers and textures for the OpenGL renderer. */

/* Loads the entry points and asks what the driver can do. */
void gl_common_init(void);

/* Memory to fill a buffer object with: the object's own, mapped, or
 * where that cannot be had client memory that gl_upload_end() copies.
 * The buffer stays bound to target in between. */
struct gl_upload
{
   GLenum target;
   size_t size;
   void *data;
   bool mapped;
};

void *gl_upload_begin(struct gl_upload *up, GLenum target, GLuint buffer,
      size_t size);
/* False if the contents were lost. */
bool gl_upload_end(struct gl_upload *up);

/* NULL without instancing. */
#if defined(APIENTRY)
#define GL_COMMON_API APIENTRY
#elif defined(GL_APIENTRY)
#define GL_COMMON_API GL_APIENTRY
#else
#define GL_COMMON_API
#endif
typedef void (GL_COMMON_API *gl_draw_instanced_t)(GLenum mode, GLint first,
      GLsizei count, GLsizei num_instances);
typedef void (GL_COMMON_API *gl_divisor_t)(GLuint index, GLuint divisor);
extern gl_draw_instanced_t gl_draw_instanced;
extern gl_divisor_t gl_divisor;

/* Compiles and links, the attribute names getting locations 0, 1, ...
 * The sources are arrays of strings. 0 on failure. */
GLuint gl_program_new(const char *const *vertex, GLsizei num_vertex,
      const char *const *fragment, GLsizei num_fragment,
      const char *const *attribs, unsigned num_attribs);

/* A texture from a file, mipmapped or else unfiltered. 0 on failure. */
GLuint gl_texture_load(const char *path, bool mipmap,
      bool *translucent);
GLuint gl_texture_white(void);

#endif
