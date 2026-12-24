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

#ifndef ENGINE_OBJ_H__
#define ENGINE_OBJ_H__

#include <stddef.h>
#include <boolean.h>
#include <gfx/math/vector_3.h>

struct obj_vertex
{
   vec3_t vert;
   vec3_t normal;
   float tex[2];
};

/* A texture as the file names it. The name lies in the file's own
 * bytes, borrowed until obj_scene_close(). */
struct obj_texture
{
   const char *dir;     /* the path of the file that names it */
   const char *name;
   size_t name_len;
   const char *suffix;  /* what the file leaves out of the name */
   bool used;           /* by a part */
   bool translucent;    /* set by who loads it, if not all of it is opaque */
};

struct obj_material
{
   vec3_t ambient;
   vec3_t diffuse;
   vec3_t specular;
   float specular_power;
   bool has_ambient;    /* the file has these two colors */
   bool has_diffuse;
   float alpha_mod;
   int diffuse_map;     /* into obj_scene.textures, -1 for none */
   int ambient_map;
};

/* One draw call's worth of vertices that share a material, drawn once
 * for each instance: at that one's offset. */
struct obj_part
{
   struct obj_material material;
   unsigned first;
   unsigned count;
   unsigned first_instance;
   unsigned num_instances;
};

struct obj_file;

struct obj_scene
{
   struct obj_part *parts;
   struct obj_texture *textures;
   unsigned num_parts;
   unsigned num_textures;
   unsigned max_parts;     /* no more than this many */
   unsigned num_vertices;  /* written by obj_scene_build() */
   unsigned max_vertices;  /* room obj_scene_build() needs */
   unsigned max_draws;     /* the most a render pass will have, 0 if that is
                            * one for each part */
   bool nearest;           /* textures sampled as they are: the nearest
                            * texel, no mipmaps */
   bool keep_textures;     /* they are the last scene's: a renderer that
                            * still has those need not load them */

   /* private */
   struct obj_file *files; /* the .obj, then every .mtl it names */
   unsigned num_files;
   unsigned num_positions;
   unsigned num_normals;
   unsigned num_texcoords;
   unsigned max_textures;
   void *arena;
};

typedef void (*obj_triangle_t)(void *userdata,
      const vec3_t a, const vec3_t b, const vec3_t c);

/* Reads the file and counts what is in it. */
bool obj_scene_open(struct obj_scene *scene, const char *path);

/* Parses the file. The vertices go to dst in order and dst is never read
 * back, so it can be a mapping of the GPU's own buffer. triangle, which
 * may be NULL, is told each triangle's corners. */
bool obj_scene_build(struct obj_scene *scene, struct obj_vertex *dst,
      obj_triangle_t triangle, void *userdata);

void obj_scene_close(struct obj_scene *scene);

/* The full path of a texture. False if it does not fit. */
bool obj_texture_path(const struct obj_texture *tex, char *s, size_t len);

#endif
