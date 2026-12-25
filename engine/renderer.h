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

#ifndef ENGINE_RENDERER_H__
#define ENGINE_RENDERER_H__

#include <libretro.h>
#include <gfx/math/matrix_types.h>
#include <gfx/math/vector_3.h>

#include "obj.h"
#include "texture.h"

/* The renderers: one per graphics API, all drawing the same picture. */

/* The MODE of the mesh shaders. Every renderer builds all of them up
 * front, so that switching compiles nothing. */
enum render_mode
{
   RENDER_MODE_MODEL = 0,
   RENDER_MODE_MODEL_DISCARD,
   RENDER_MODE_SCENE,
   RENDER_MODE_IMAGE,
   RENDER_MODE_COUNT
};

/* A part of the scene, or some of its vertices */
struct render_draw
{
   unsigned part;
   unsigned first;        /* from the part's own first */
   unsigned count;        /* 0 for all of them */
};

struct render_pass
{
   math_matrix_4x4 proj;  /* OpenGL clip space, Y up */
   math_matrix_4x4 view;
   vec3_t eye_pos;
   unsigned x;            /* viewport origin in pixels */
   unsigned width;
   unsigned height;
   const struct render_draw *draws; /* borrowed, in the order to draw
                           * them. NULL for every part */
   unsigned num_draws;
};

#define RENDER_MAX_PASSES 2

struct render_frame
{
   math_matrix_4x4 model;
   vec3_t light;          /* direction (model) or position (scene) */
   vec3_t ambient;
   enum render_mode mode;
   bool camera;           /* OpenGL only: camera_texture stands in for
                           * the scene's textures */
   unsigned width;
   unsigned height;
   unsigned num_passes;   /* two for side by side stereo */
   struct render_pass passes[RENDER_MAX_PASSES];
};

struct renderer
{
   const char *ident;

   /* Right after SET_HW_RENDER was accepted. NULL if there is nothing to
    * negotiate. */
   bool (*negotiate)(retro_environment_t environ_cb);

   /* From context_reset, and from context_destroy while the device is
    * still there. destroy may be called without a successful init. */
   bool (*init)(retro_environment_t environ_cb);
   void (*destroy)(void);

   /* A new scene, replacing the last one: scene_begin lends memory for
    * the vertices, ideally the GPU's own, with room for num_instances
    * offsets (vec3_t) right after max_vertices. The first of those has to
    * be zero, for the parts drawn once. It may fail for more than one: a
    * GPU need not have instancing. scene_end takes the parsed
    * scene, loads its textures and submits it all. scene_end is called
    * whenever scene_begin succeeded, with NULL to abandon the scene. */
   struct obj_vertex *(*scene_begin)(unsigned max_vertices,
         unsigned num_instances);
   bool (*scene_end)(const struct obj_scene *scene);

   /* Draws and calls video_cb. False if there was nothing to show, and
    * then it was not called. */
   bool (*render)(const struct render_frame *frame,
         retro_video_refresh_t video_cb);
};

extern const struct renderer renderer_gl;
#ifdef HAVE_VULKAN
extern const struct renderer renderer_vk;
#endif
#ifdef HAVE_D3D9
extern const struct renderer renderer_d3d9;
#endif
#ifdef HAVE_D3D11
extern const struct renderer renderer_d3d11;
#endif
#ifdef HAVE_D3D12
extern const struct renderer renderer_d3d12;
#endif
#ifdef HAVE_DEKO3D
extern const struct renderer renderer_deko3d;
/* Whether the frontend has the deko3d library */
bool renderer_deko3d_library(void);
#endif
#ifdef HAVE_METAL
extern const struct renderer renderer_metal;
#endif

/* ---- what the shaders are given -------------------------------------
 * Laid out alike for std140 and HLSL cbuffers. */

/* The vertex shader's, one per pass */
struct render_transform
{
   math_matrix_4x4 model;
   math_matrix_4x4 mvp;
};

/* The fragment shader's, one per pass */
struct render_lighting
{
   float light[4];
   float ambient[4];
   float eye[4];
};

/* The fragment shader's, one per part and never changing */
struct render_material
{
   float ambient[4];      /* the last is 1 for this color alone, with no */
   float diffuse[4];      /* texture over it */
   float specular[4];
   float params[4];       /* x: specular power, y: alpha */
};

/* What scene_begin lends, in bytes */
#define RENDER_SCENE_SIZE(max_vertices, num_instances) \
   ((size_t)(max_vertices) * sizeof(struct obj_vertex) \
    + (size_t)(num_instances) * sizeof(vec3_t))

/* clip takes OpenGL clip space to the API's own, NULL for none. */
void render_fill_transform(struct render_transform *out,
      const struct render_frame *frame, const struct render_pass *pass,
      const math_matrix_4x4 *clip);
void render_fill_lighting(struct render_lighting *out,
      const struct render_frame *frame, const struct render_pass *pass);
void render_fill_material(struct render_material *out,
      const struct obj_scene *scene, const struct obj_part *part,
      const bool *loaded);

/* Whether what is behind a part can be seen through it. Such parts are
 * blended, except in RENDER_MODE_IMAGE. To the scene's textures loading
 * them has to add obj_texture.translucent before. */
bool render_part_blends(const struct obj_scene *scene,
      const struct obj_part *part);

/* A pass's draw number index of a scene with num_parts parts. False past
 * the last one. */
bool render_get_draw(const struct render_pass *pass, unsigned index,
      unsigned num_parts, struct render_draw *draw);

/* What a pass can see, for boxes in the space of the vertices */
struct render_frustum
{
   float planes[6][4];
};

void render_fill_frustum(struct render_frustum *out,
      const struct render_frame *frame, const struct render_pass *pass);

/* How far in front of the eye. Not in any unit: to compare. */
float render_point_depth(const struct render_frustum *frustum,
      const vec3_t point);

/* Whether a box is out of sight. It can miss one that is, never the other
 * way around. */
bool render_box_hidden(const struct render_frustum *frustum,
      const vec3_t center, const vec3_t half);

/* The textures a part samples: its diffuse map, and its ambient map or
 * failing that the diffuse one. An index into the scene's textures,
 * those that loaded marked in loaded, or num_textures for plain white. */
void render_pick_textures(const struct obj_scene *scene,
      const struct obj_part *part, const bool *loaded,
      unsigned *diffuse, unsigned *ambient);

#endif
