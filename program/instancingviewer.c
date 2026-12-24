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

#include <math.h>
#include <stdlib.h>
#include <string.h>

#include <compat/strl.h>
#include <retro_miscellaneous.h>

#include "../program.h"
#include "../engine/math3d.h"
#include "../engine/obj.h"
#include "../engine/renderer.h"

/* An image, on a grid of cubes and behind them. The scene is made here
 * and drawn by the renderers of the model viewer. */

#define CUBE_VERTS     36
#define BACKDROP_VERTS 6

/* The cubes are drawn in blocks, so that those out of sight need not be:
 * no more than this many along an edge of the grid, or else of this many
 * cubes along theirs */
#define GRID_MAX_BLOCKS   8
#define BLOCK_MIN_CUBES   8
#define MAX_BLOCKS        (GRID_MAX_BLOCKS * GRID_MAX_BLOCKS * GRID_MAX_BLOCKS)

/* Then come the blocks, x first and z last */
enum
{
   PART_BACKDROP = 0,
   PART_BLOCKS
};

/* The texture is seen the right way around from outside. */
static const struct obj_vertex cube_vertices[] = {
   { { -1, -1, -1 }, { 0, 0, -1 }, { 1, 1 } }, /* Front */
   { {  1, -1, -1 }, { 0, 0, -1 }, { 0, 1 } },
   { { -1,  1, -1 }, { 0, 0, -1 }, { 1, 0 } },
   { {  1,  1, -1 }, { 0, 0, -1 }, { 0, 0 } },

   { {  1, -1,  1 }, { 0, 0,  1 }, { 1, 1 } }, /* Back */
   { { -1, -1,  1 }, { 0, 0,  1 }, { 0, 1 } },
   { {  1,  1,  1 }, { 0, 0,  1 }, { 1, 0 } },
   { { -1,  1,  1 }, { 0, 0,  1 }, { 0, 0 } },

   { { -1, -1,  1 }, { -1, 0, 0 }, { 1, 1 } }, /* Left */
   { { -1, -1, -1 }, { -1, 0, 0 }, { 0, 1 } },
   { { -1,  1,  1 }, { -1, 0, 0 }, { 1, 0 } },
   { { -1,  1, -1 }, { -1, 0, 0 }, { 0, 0 } },

   { { 1, -1, -1 }, { 1, 0, 0 }, { 1, 1 } }, /* Right */
   { { 1, -1,  1 }, { 1, 0, 0 }, { 0, 1 } },
   { { 1,  1, -1 }, { 1, 0, 0 }, { 1, 0 } },
   { { 1,  1,  1 }, { 1, 0, 0 }, { 0, 0 } },

   { { -1,  1, -1 }, { 0, 1, 0 }, { 1, 1 } }, /* Top */
   { {  1,  1, -1 }, { 0, 1, 0 }, { 0, 1 } },
   { { -1,  1,  1 }, { 0, 1, 0 }, { 1, 0 } },
   { {  1,  1,  1 }, { 0, 1, 0 }, { 0, 0 } },

   { { -1, -1,  1 }, { 0, -1, 0 }, { 1, 1 } }, /* Bottom */
   { {  1, -1,  1 }, { 0, -1, 0 }, { 0, 1 } },
   { { -1, -1, -1 }, { 0, -1, 0 }, { 1, 0 } },
   { {  1, -1, -1 }, { 0, -1, 0 }, { 0, 0 } }
};

/* The three faces of a cube seen from its left or right (bit 0), from
 * below or above (bit 1) and from before or behind it (bit 2) */
#define CORNER_VERTS 18
#define NUM_CORNERS  8

/* What a block has instances of: a cube's faces for each corner it can be
 * seen from, opposite ones next to each other as two make a whole cube */
#define CUBE_CORNER(n)  (((n) & 1) ? 7 - (n) / 2 : (n) / 2)
#define CORNER_SLOT(c)  ((c) > 3 ? (7 - (c)) * 2 + 1 : (c) * 2)

/* In clip space, just before the far plane: a 16-bit depth buffer has to
 * tell it from what it is cleared to. */
#define BACKDROP_DEPTH 0.9999f

static const struct obj_vertex backdrop_vertices[BACKDROP_VERTS] = {
   { { -1, -1, BACKDROP_DEPTH }, { 0, 0, 1 }, { 0, 0 } },
   { {  1, -1, BACKDROP_DEPTH }, { 0, 0, 1 }, { 1, 0 } },
   { { -1,  1, BACKDROP_DEPTH }, { 0, 0, 1 }, { 0, 1 } },
   { {  1,  1, BACKDROP_DEPTH }, { 0, 0, 1 }, { 1, 1 } },
   { { -1,  1, BACKDROP_DEPTH }, { 0, 0, 1 }, { 0, 1 } },
   { {  1, -1, BACKDROP_DEPTH }, { 0, 0, 1 }, { 1, 0 } }
};

static struct
{
   char path[PATH_MAX_LENGTH];
   unsigned size;       /* cubes along an edge */
   float stride;

   vec3_t light;
   vec3_t ambient;
   vec3_t player_pos;
   float camera_rot_x;
   float camera_rot_y;

   unsigned blocks;     /* along an edge of the grid, 0 without cubes */
   unsigned block_size; /* cubes along an edge of a block */
   bool corners;        /* each block has the faces by corner */
   struct render_draw draws[MAX_BLOCKS];

   bool ready;          /* there is a renderer */
   bool update;         /* the cubes changed */
   bool textured;       /* the renderer has the image */
} cubes;

static int cubes_clamp(int val, int limit)
{
   if (val > limit)
      return limit;
   return val < -limit ? -limit : val;
}

static struct obj_vertex *cubes_put(struct obj_vertex *dst,
      const struct obj_vertex *src, const vec3_t offset)
{
   struct obj_vertex v = *src;
   vec3_add(v.vert, offset);
   memcpy(dst, &v, sizeof(v));
   return dst + 1;
}

/* Images come bottom row first, the camera's picture top row first. So
 * that both are upright on the cubes the world has Y down with an image
 * and up with the camera, which also turns around the front faces. */
static struct obj_vertex *cubes_put_face(struct obj_vertex *dst,
      unsigned face, const vec3_t offset)
{
   static const uint8_t corners[6] = { 0, 1, 2, 3, 2, 1 };
   unsigned i;

   for (i = 0; i < 6; i++)
   {
      unsigned corner = corners[camera_enable ? 5 - i : i];
      dst = cubes_put(dst, &cube_vertices[face * 4 + corner], offset);
   }
   return dst;
}

/* Where the first or last cube of a block is, along one axis */
static float cubes_edge(unsigned axis, unsigned block, bool last)
{
   unsigned cube = (block + (last ? 1 : 0)) * cubes.block_size
      - (last ? 1 : 0);
   return cubes.stride * ((float)cube - (float)(cubes.size / 2))
      - (axis == 2 ? 100.0f : 0.0f);
}

/* Straight into the buffer the GPU reads: a cube's faces for each corner
 * and where the instances of it are, or else every cube. The instances
 * begin with the one at zero that everything drawn once is. */
static void cubes_build(struct obj_vertex *dst, vec3_t *instances)
{
   static const vec3_t zero = { 0.0f, 0.0f, 0.0f };
   unsigned block, i, face;
   unsigned n      = cubes.block_size;
   unsigned blocks = cubes.blocks * cubes.blocks * cubes.blocks;

   for (i = 0; i < BACKDROP_VERTS; i++)
   {
      struct obj_vertex v = backdrop_vertices[i];
      if (camera_enable)
         v.tex[1] = 1.0f - v.tex[1];
      dst = cubes_put(dst, &v, zero);
   }
   memcpy(instances++, zero, sizeof(zero));

   if (cubes.corners)
      for (i = 0; i < NUM_CORNERS; i++)
      {
         unsigned corner = CUBE_CORNER(i);
         dst = cubes_put_face(dst, (corner & 1) ? 3 : 2, zero);
         dst = cubes_put_face(dst, (corner & 2) ? 4 : 5, zero);
         dst = cubes_put_face(dst, (corner & 4) ? 1 : 0, zero);
      }

   for (block = 0; block < blocks; block++)
   {
      vec3_t first;
      first[0] = cubes_edge(0, block % cubes.blocks, false);
      first[1] = cubes_edge(1, block / cubes.blocks % cubes.blocks, false);
      first[2] = cubes_edge(2, block / cubes.blocks / cubes.blocks, false);

      for (i = 0; i < n * n * n; i++)
      {
         vec3_t offset;
         offset[0] = first[0] + cubes.stride * (float)(i % n);
         offset[1] = first[1] + cubes.stride * (float)(i / n % n);
         offset[2] = first[2] + cubes.stride * (float)(i / n / n);
         if (cubes.corners)
            memcpy(instances++, offset, sizeof(offset));
         else
            for (face = 0; face < 6; face++)
               dst = cubes_put_face(dst, face, offset);
      }
   }
}

/* The blocks along an axis, those nearest to the eye first */
static void cubes_sort_axis(unsigned axis, uint8_t *order)
{
   unsigned i;
   unsigned next = 0;       /* on the far side of the eye, */
   unsigned prev;           /* and the one after it on this side */
   float eye     = cubes.player_pos[axis];

   while (next + 1 < cubes.blocks && cubes_edge(axis, next, true) < eye)
      next++;
   prev = next;

   for (i = 0; i < cubes.blocks; i++)
   {
      if (     next < cubes.blocks
            && (!prev || cubes_edge(axis, next, false) - eye
               <= eye - cubes_edge(axis, prev - 1, true)))
         order[i] = (uint8_t)next++;
      else
         order[i] = (uint8_t)--prev;
   }
}

/* The blocks to draw, the ones that can hide others first. How many there
 * are is returned. */
static unsigned cubes_pick_blocks(const struct render_pass *pass)
{
   uint8_t order[3][GRID_MAX_BLOCKS];
   math_matrix_4x4 clip;
   unsigned i, axis, plane;
   unsigned count = 0;
   unsigned total = cubes.blocks * cubes.blocks * cubes.blocks;

   m3d_mul(&clip, &pass->proj, &pass->view);
   for (axis = 0; axis < 3; axis++)
      cubes_sort_axis(axis, order[axis]);

   for (i = 0; i < total; i++)
   {
      unsigned at[3];
      vec3_t center, half;
      unsigned corner          = 0;
      bool outside             = true;
      struct render_draw *draw = &cubes.draws[count];

      at[0] = order[0][i % cubes.blocks];
      at[1] = order[1][i / cubes.blocks % cubes.blocks];
      at[2] = order[2][i / cubes.blocks / cubes.blocks];

      for (axis = 0; axis < 3; axis++)
      {
         float lo     = cubes_edge(axis, at[axis], false);
         float hi     = cubes_edge(axis, at[axis], true);
         center[axis] = (lo + hi) * 0.5f;
         /* A little more than a cube's 1 is for rounding. */
         half[axis]   = (hi - lo) * 0.5f + 1.01f;
         if (cubes.player_pos[axis] > center[axis] + half[axis])
            corner   |= 1 << axis;
         else if (cubes.player_pos[axis] >= center[axis] - half[axis])
            outside   = false;
      }

      /* All of it on the wrong side of one of the frustum's planes */
      for (plane = 0; plane < 6; plane++)
      {
         float side     = (plane & 1) ? -1.0f : 1.0f;
         float distance = MAT_ELEM_4X4(clip, 3, 3)
            + side * MAT_ELEM_4X4(clip, plane / 2, 3);
         for (axis = 0; axis < 3; axis++)
         {
            float normal = MAT_ELEM_4X4(clip, 3, axis)
               + side * MAT_ELEM_4X4(clip, plane / 2, axis);
            distance    += normal * center[axis]
               + (float)fabs(normal) * half[axis];
         }
         if (distance < 0.0f)
            break;
      }
      if (plane < 6)
         continue;

      draw->part  = PART_BLOCKS + at[0]
         + cubes.blocks * (at[1] + cubes.blocks * at[2]);
      draw->first = 0;
      draw->count = 0;
      if (cubes.corners && outside)
      {
         draw->first = CORNER_SLOT(corner) * CORNER_VERTS;
         draw->count = CORNER_VERTS;
      }
      else if (cubes.corners)
         draw->count = CUBE_VERTS;
      count++;
   }
   return count;
}

static bool cubes_load_size(unsigned size, bool instanced)
{
   unsigned i;
   struct obj_scene scene;
   struct obj_texture texture;
   static struct obj_part parts[PART_BLOCKS + MAX_BLOCKS];
   struct obj_vertex *vertices;
   unsigned blocks, block_cubes;
   unsigned count         = size * size * size;
   unsigned num_vertices  = instanced
      ? NUM_CORNERS * CORNER_VERTS : CUBE_VERTS * count;
   unsigned num_instances = 1 + (instanced ? count : 0);

   cubes.block_size = size / GRID_MAX_BLOCKS;
   if (cubes.block_size < BLOCK_MIN_CUBES)
      cubes.block_size = size < BLOCK_MIN_CUBES ? size : BLOCK_MIN_CUBES;
   cubes.blocks     = size ? size / cubes.block_size : 0;
   cubes.corners    = instanced;
   blocks           = cubes.blocks * cubes.blocks * cubes.blocks;
   block_cubes      = cubes.block_size * cubes.block_size
      * cubes.block_size;

   memset(&texture, 0, sizeof(texture));
   texture.dir      = "";
   texture.name     = cubes.path;
   texture.name_len = strlen(cubes.path);
   texture.suffix   = "";
   texture.used     = true;

   memset(parts, 0, sizeof(parts));
   for (i = 0; i < PART_BLOCKS + blocks; i++)
   {
      parts[i].num_instances        = 1;
      parts[i].material.alpha_mod   = 1.0f;
      parts[i].material.diffuse_map = camera_enable ? -1 : 0;
      parts[i].material.ambient_map = -1;
   }
   /* Not lit */
   m3d_set(parts[PART_BACKDROP].material.ambient, 1.0f, 1.0f, 1.0f);
   parts[PART_BACKDROP].count = BACKDROP_VERTS;
   for (i = 0; i < blocks; i++)
   {
      struct obj_part *part = &parts[PART_BLOCKS + i];
      part->first           = BACKDROP_VERTS;
      part->count           = num_vertices;
      if (instanced)
      {
         part->first_instance = 1 + i * block_cubes;
         part->num_instances  = block_cubes;
      }
      else
      {
         part->count  = CUBE_VERTS * block_cubes;
         part->first += i * part->count;
      }
   }

   memset(&scene, 0, sizeof(scene));
   scene.parts        = parts;
   scene.num_parts    = PART_BLOCKS + blocks;
   scene.textures     = &texture;
   scene.num_textures = camera_enable ? 0 : 1;
   scene.num_vertices = BACKDROP_VERTS + num_vertices;
   scene.max_vertices = scene.num_vertices;
   scene.nearest      = true;
   /* Only the cubes change after the first time. */
   scene.keep_textures = cubes.textured;

   if (!(vertices = active_renderer->scene_begin(scene.max_vertices,
               num_instances)))
      return false;
   cubes_build(vertices, (vec3_t*)(vertices + scene.max_vertices));
   cubes.textured = active_renderer->scene_end(&scene);
   return cubes.textured;
}

static void cubes_load(void)
{
   cubes.update = false;
   if (     cubes_load_size(cubes.size, cubes.size != 0)
         || cubes_load_size(cubes.size, false))
      return;
   if (log_cb)
      log_cb(RETRO_LOG_ERROR, "No memory for %u cubes along an edge.\n",
            cubes.size);
   cubes_load_size(0, false);
}

static void instancingviewer_input(vec3_t look)
{
   static const vec3_t forward = { 0.0f, 0.0f, -1.0f };
   static const vec3_t sideways = { 1.0f, 0.0f, 0.0f };
   unsigned i;
   vec3_t side;
   math_matrix_4x4 rot_x, rot_y;
   int walk, strafe;
   int x         = input_state_cb(0, RETRO_DEVICE_MOUSE, 0,
         RETRO_DEVICE_ID_MOUSE_X);
   int y         = input_state_cb(0, RETRO_DEVICE_MOUSE, 0,
         RETRO_DEVICE_ID_MOUSE_Y);
   int analog_rx = input_analog(RETRO_DEVICE_INDEX_ANALOG_RIGHT,
         RETRO_DEVICE_ID_ANALOG_X);
   int analog_ry = input_analog(RETRO_DEVICE_INDEX_ANALOG_RIGHT,
         RETRO_DEVICE_ID_ANALOG_Y);

   if (sensor_enable && sensor_cb.get_sensor_input)
   {
      analog_rx = (int)sensor_cb.get_sensor_input(0,
            RETRO_SENSOR_ACCELEROMETER_X);
      analog_ry = (int)sensor_cb.get_sensor_input(0,
            RETRO_SENSOR_ACCELEROMETER_Y);
      if (abs(analog_rx) < 10000)
         analog_rx = 0;
      if (abs(analog_ry) < 10000)
         analog_ry = 0;
   }

   if (analog_rx)
      x = analog_rx;
   if (analog_ry)
      y = analog_ry;

   cubes.camera_rot_x = (float)(cubes.camera_rot_x - 0.20 * cubes_clamp(x, 20));
   cubes.camera_rot_y = (float)(cubes.camera_rot_y - 0.10 * cubes_clamp(y, 20));
   if (cubes.camera_rot_y > 80.0f)
      cubes.camera_rot_y = 80.0f;
   if (cubes.camera_rot_y < -80.0f)
      cubes.camera_rot_y = -80.0f;

   m3d_rotation_y(&rot_x, cubes.camera_rot_x);
   m3d_rotation_x(&rot_y, cubes.camera_rot_y);
   m3d_rotate(side, &rot_x, sideways);
   m3d_mul(&rot_y, &rot_x, &rot_y);
   m3d_rotate(look, &rot_y, forward);

   walk    = location_direction();
   walk   += input_joypad(RETRO_DEVICE_ID_JOYPAD_UP);
   walk   -= input_joypad(RETRO_DEVICE_ID_JOYPAD_DOWN);
   strafe  = input_joypad(RETRO_DEVICE_ID_JOYPAD_RIGHT);
   strafe -= input_joypad(RETRO_DEVICE_ID_JOYPAD_LEFT);
   for (i = 0; i < 3; i++)
      cubes.player_pos[i] += 0.25f * (walk * look[i] + strafe * side[i]);

   input_adjust_lighting(cubes.light, cubes.ambient);
}

static void instancingviewer_context_destroy(void)
{
   cubes.ready = false;
   active_renderer->destroy();
}

static void instancingviewer_context_reset(void)
{
   cubes.ready    = active_renderer->init(environ_cb);
   cubes.textured = false;
   if (cubes.ready)
      cubes_load();
   else if (log_cb)
      log_cb(RETRO_LOG_ERROR, "%s renderer init failed.\n",
            active_renderer->ident);
}

static void instancingviewer_update_variables(retro_environment_t environ_cb)
{
   struct retro_variable var;

   var.key   = "3dengine-cube-size";
   var.value = NULL;
   if (environ_cb(RETRO_ENVIRONMENT_GET_VARIABLE, &var) && var.value)
   {
      unsigned size = strtoul(var.value, NULL, 0);
      cubes.update  = cubes.update || size != cubes.size;
      cubes.size    = size;
   }

   var.key   = "3dengine-cube-stride";
   var.value = NULL;
   if (environ_cb(RETRO_ENVIRONMENT_GET_VARIABLE, &var) && var.value)
   {
      float stride = (float)atof(var.value);
      cubes.update = cubes.update || stride != cubes.stride;
      cubes.stride = stride;
   }
}

static void instancingviewer_run(void)
{
   static const vec3_t up = { 0.0f, 1.0f, 0.0f };
   static const struct render_draw backdrop = { PART_BACKDROP, 0, 0 };
   unsigned i;
   vec3_t look, center;
   math_matrix_4x4 flip;
   struct render_frame frame;

   input_poll_cb();
   instancingviewer_input(look);

   if (cubes.ready && cubes.update)
      cubes_load();

   matrix_4x4_identity(frame.model);
   vec3_copy(frame.light, cubes.light);
   vec3_copy(frame.ambient, cubes.ambient);
   frame.mode       = RENDER_MODE_IMAGE;
   frame.camera     = camera_enable;
   frame.width      = engine_width;
   frame.height     = engine_height;
   frame.num_passes = 2;

   /* The backdrop goes last, where no cube is. */
   for (i = 0; i < 2; i++)
   {
      struct render_pass *pass = &frame.passes[i];
      vec3_copy(pass->eye_pos, cubes.player_pos);
      pass->x          = 0;
      pass->width      = frame.width;
      pass->height     = frame.height;
      pass->draws      = i ? &backdrop : cubes.draws;
      pass->num_draws  = 1;
   }

   vec3_copy(center, cubes.player_pos);
   vec3_add(center, look);
   matrix_4x4_lookat(frame.passes[0].view, cubes.player_pos, center, up);
   matrix_4x4_projection(frame.passes[0].proj, M3D_RADIANS(45.0f),
         640.0f / 480.0f, 5.0f, 500.0f);
   if (!camera_enable)
   {
      matrix_4x4_scale(flip, 1.0f, -1.0f, 1.0f);
      m3d_mul(&frame.passes[0].proj, &flip, &frame.passes[0].proj);
   }
   frame.passes[0].num_draws = cubes_pick_blocks(&frame.passes[0]);
   matrix_4x4_identity(frame.passes[1].view);
   matrix_4x4_identity(frame.passes[1].proj);

   if (!cubes.ready || !active_renderer->render(&frame, video_cb))
      video_cb(NULL, frame.width, frame.height, 0); /* dupe the last frame */
}

static void instancingviewer_load_game(const struct retro_game_info *info)
{
   unsigned size = cubes.size;
   float stride  = cubes.stride;

   memset(&cubes, 0, sizeof(cubes));
   cubes.size    = size ? size : 1;
   cubes.stride  = stride > 0.0f ? stride : 4.0f;
   strlcpy(cubes.path, info->path, sizeof(cubes.path));
   m3d_set(cubes.light, 0.0f, 150.0f, 15.0f);
   m3d_set(cubes.ambient, 0.2f, 0.2f, 0.2f);
}

static void instancingviewer_unload_game(void)
{
}

const engine_program_t engine_program_instancingviewer = {
   instancingviewer_load_game,
   instancingviewer_unload_game,
   instancingviewer_run,
   instancingviewer_context_reset,
   instancingviewer_context_destroy,
   instancingviewer_update_variables
};
