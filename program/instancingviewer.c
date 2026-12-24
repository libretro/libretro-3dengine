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

enum
{
   PART_BACKDROP = 0,
   PART_CUBES,
   PART_COUNT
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
static struct obj_vertex *cubes_put_cube(struct obj_vertex *dst,
      const vec3_t offset)
{
   static const uint8_t corners[6] = { 0, 1, 2, 3, 2, 1 };
   unsigned face, i;

   for (face = 0; face < 6; face++)
      for (i = 0; i < 6; i++)
      {
         unsigned corner = corners[camera_enable ? 5 - i : i];
         dst = cubes_put(dst, &cube_vertices[face * 4 + corner], offset);
      }
   return dst;
}

/* Straight into the buffer the GPU reads: one cube and where the
 * instances of it are, or else every cube. The instances begin with the
 * one at zero that everything drawn once is. */
static void cubes_build(struct obj_vertex *dst, vec3_t *instances,
      unsigned size, bool instanced)
{
   static const vec3_t zero = { 0.0f, 0.0f, 0.0f };
   unsigned x, y, z, i;
   float half = (float)(size / 2);

   for (i = 0; i < BACKDROP_VERTS; i++)
   {
      struct obj_vertex v = backdrop_vertices[i];
      if (camera_enable)
         v.tex[1] = 1.0f - v.tex[1];
      dst = cubes_put(dst, &v, zero);
   }
   memcpy(instances++, zero, sizeof(zero));
   if (instanced)
      cubes_put_cube(dst, zero);

   for (z = 0; z < size; z++)
      for (y = 0; y < size; y++)
         for (x = 0; x < size; x++)
         {
            vec3_t offset;
            offset[0] = cubes.stride * ((float)x - half);
            offset[1] = cubes.stride * ((float)y - half);
            offset[2] = cubes.stride * ((float)z - half) - 100.0f;
            if (instanced)
               memcpy(instances++, offset, sizeof(offset));
            else
               dst = cubes_put_cube(dst, offset);
         }
}

static bool cubes_load_size(unsigned size, bool instanced)
{
   unsigned i;
   struct obj_scene scene;
   struct obj_texture texture;
   struct obj_part parts[PART_COUNT];
   struct obj_vertex *vertices;
   unsigned count         = size * size * size;
   unsigned num_vertices  = CUBE_VERTS * (instanced ? 1 : count);
   unsigned num_instances = 1 + (instanced ? count : 0);

   memset(&texture, 0, sizeof(texture));
   texture.dir      = "";
   texture.name     = cubes.path;
   texture.name_len = strlen(cubes.path);
   texture.suffix   = "";
   texture.used     = true;

   memset(parts, 0, sizeof(parts));
   for (i = 0; i < PART_COUNT; i++)
   {
      parts[i].num_instances        = 1;
      parts[i].material.alpha_mod   = 1.0f;
      parts[i].material.diffuse_map = camera_enable ? -1 : 0;
      parts[i].material.ambient_map = -1;
   }
   /* Not lit */
   m3d_set(parts[PART_BACKDROP].material.ambient, 1.0f, 1.0f, 1.0f);
   parts[PART_BACKDROP].count = BACKDROP_VERTS;
   parts[PART_CUBES].first    = BACKDROP_VERTS;
   parts[PART_CUBES].count    = num_vertices;
   if (instanced)
   {
      parts[PART_CUBES].first_instance = 1;
      parts[PART_CUBES].num_instances  = count;
   }

   memset(&scene, 0, sizeof(scene));
   scene.parts        = parts;
   scene.num_parts    = count ? PART_COUNT : PART_CUBES;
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
   cubes_build(vertices, (vec3_t*)(vertices + scene.max_vertices), size,
         instanced);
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
   frame.num_passes = PART_COUNT;

   /* The backdrop goes last, where no cube is. */
   for (i = 0; i < PART_COUNT; i++)
   {
      struct render_pass *pass = &frame.passes[i];
      vec3_copy(pass->eye_pos, cubes.player_pos);
      pass->x          = 0;
      pass->width      = frame.width;
      pass->height     = frame.height;
      pass->first_part = i ? PART_BACKDROP : PART_CUBES;
      pass->num_parts  = 1;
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
