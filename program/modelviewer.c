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
#include "../vr_support.h"
#include "../engine/math3d.h"
#include "../engine/obj.h"
#include "../engine/renderer.h"
#include "../helpers/collision_detection.h"

/* Each part of the scene by this many triangles, in the order of the file.
 * Those not in view are not drawn. */
#define CHUNK_TRIANGLES 64
#define CHUNK_VERTICES  (CHUNK_TRIANGLES * 3)
/* Out of view between two that are: drawing this much is less work than
 * another draw */
#define CHUNK_MAX_GAP   CHUNK_VERTICES

struct viewer_chunk
{
   vec3_t chunk_min;        /* once loaded, the center */
   vec3_t chunk_max;        /* and how far it reaches from there */
   unsigned chunk_part;
   unsigned chunk_first;    /* vertex, from the part's own first */
   unsigned chunk_count;
   bool chunk_translucent;
};

struct viewer_sorted
{
   float sorted_depth;
   unsigned sorted_chunk;
};

/* Made when a scene is loaded, in one piece */
static struct
{
   struct viewer_chunk *scene_chunks;
   struct viewer_sorted *scene_sorted; /* the translucent ones in view */
   struct render_draw *scene_draws;    /* scene_max_chunks for each pass */
   unsigned scene_num_chunks;
   unsigned scene_max_chunks;
} viewer_scene;

/* An .obj is looked at from outside, an .mtl walked around in: the scene
 * of the .obj next to it. */
static struct
{
   char path[PATH_MAX_LENGTH];
   bool walk;
   bool discard_hack;
   vec3_t light;
   vec3_t ambient;
   struct retro_vr_frame_state vr_frame;

   /* Model viewer */
   float rotate_x;
   float rotate_y;
   float scale;

   /* Scene walker. The walker is an ellipsoid of player_size. */
   vec3_t player_pos;
   vec3_t gravity;
   float view_deg_x;
   float view_deg_y;
   bool can_jump;
   bool old_jump;

   math_matrix_4x4 model;
   math_matrix_4x4 view;
} viewer;

static const vec3_t player_size = { 0.4f, 0.8f, 0.4f };

static float viewer_clamp(float val, float lo, float hi)
{
   if (val < lo)
      return lo;
   return val > hi ? hi : val;
}

/* ---- scene walker --------------------------------------------------- */

static void scenewalker_move(vec3_t walk, bool jump)
{
   unsigned i;
   vec3_t pos;
   float old_gravity;

   /* Collisions happen in a space where the player is a unit sphere. */
   for (i = 0; i < 3; i++)
   {
      pos[i]  = viewer.player_pos[i] / player_size[i];
      walk[i] = walk[i] / player_size[i];
   }

   coll_detection(pos, walk);
   vec3_add(pos, walk);
   coll_wall_hug_detection(pos);

   viewer.gravity[1] += -0.01f;
   if (viewer.can_jump && jump)
   {
      viewer.gravity[1] += 0.3f;
      viewer.can_jump    = false;
   }
   viewer.gravity[1] -= viewer.gravity[1] * 0.01f;

   old_gravity = viewer.gravity[1];
   coll_detection(pos, viewer.gravity);
   if (old_gravity != viewer.gravity[1])
   {
      m3d_set(viewer.gravity, 0.0f, 0.0f, 0.0f);
      viewer.can_jump = true;
   }

   vec3_add(pos, viewer.gravity);
   coll_wall_hug_detection(pos);

   for (i = 0; i < 3; i++)
      viewer.player_pos[i] = pos[i] * player_size[i];
}

static void scenewalker_input(void)
{
   static const vec3_t forward = { 0.0f, 0.0f, -1.0f };
   static const vec3_t up      = { 0.0f, 1.0f, 0.0f };
   unsigned i;
   vec3_t look, front, right, walk, center;
   math_matrix_4x4 rotate_x, rotate_y, rotate;
   int analog_x   = input_analog(RETRO_DEVICE_INDEX_ANALOG_LEFT,
         RETRO_DEVICE_ID_ANALOG_X);
   int analog_y   = input_analog(RETRO_DEVICE_INDEX_ANALOG_LEFT,
         RETRO_DEVICE_ID_ANALOG_Y);
   int analog_rx  = input_analog(RETRO_DEVICE_INDEX_ANALOG_RIGHT,
         RETRO_DEVICE_ID_ANALOG_X);
   int analog_ry  = input_analog(RETRO_DEVICE_INDEX_ANALOG_RIGHT,
         RETRO_DEVICE_ID_ANALOG_Y);
   int speed      = input_joypad(RETRO_DEVICE_ID_JOYPAD_Y) ? 32767 : 16384;
   bool mouselook = input_joypad(RETRO_DEVICE_ID_JOYPAD_X);
   bool new_jump  = input_joypad(RETRO_DEVICE_ID_JOYPAD_B);
   bool jump      = new_jump && !viewer.old_jump;
   int direction  = location_direction();

   viewer.old_jump = new_jump;

   if (input_joypad(RETRO_DEVICE_ID_JOYPAD_LEFT))
      analog_rx = -speed;
   if (input_joypad(RETRO_DEVICE_ID_JOYPAD_RIGHT))
      analog_rx = speed;
   if (direction)
      analog_y  = -direction * speed;
   if (input_joypad(RETRO_DEVICE_ID_JOYPAD_UP))
   {
      if (mouselook)
         analog_ry = -speed;
      else
         analog_y  = -speed;
   }
   if (input_joypad(RETRO_DEVICE_ID_JOYPAD_DOWN))
   {
      if (mouselook)
         analog_ry = speed;
      else
         analog_y  = speed;
   }
   if (input_joypad(RETRO_DEVICE_ID_JOYPAD_L))
      analog_x = -speed;
   if (input_joypad(RETRO_DEVICE_ID_JOYPAD_R))
      analog_x = speed;

   if (vr_active)
      analog_ry = 0; /* head controls pitch */

   viewer.view_deg_y += analog_rx * -0.00008f;
   viewer.view_deg_x += analog_ry * -0.00005f;
   viewer.view_deg_x  = viewer_clamp(viewer.view_deg_x, -80.0f, 80.0f);

   m3d_rotation_x(&rotate_x, viewer.view_deg_x);
   m3d_rotation_y(&rotate_y, viewer.view_deg_y);
   m3d_mul(&rotate, &rotate_y, &rotate_x);
   m3d_rotate(look, &rotate, forward);

   if (vr_active)
   {
      /* walk where the head points, on the ground plane */
      vec3_t head;
      vr_head_forward_xz(head, &viewer.vr_frame);
      m3d_rotate(front, &rotate_y, head);
      vec3_cross(right, front, up);
   }
   else
   {
      m3d_rotate(front, &rotate_y, forward);
      m3d_rotation_y(&rotate, viewer.view_deg_y - 90.0f);
      m3d_rotate(right, &rotate, forward);
   }

   for (i = 0; i < 3; i++)
      walk[i] = front[i] * (analog_y * -0.000002f)
              + right[i] * (analog_x * 0.000002f);
   scenewalker_move(walk, jump);

   vec3_copy(center, viewer.player_pos);
   vec3_add(center, look);
   matrix_4x4_lookat(viewer.view, viewer.player_pos, center, up);
}

/* ---- model viewer --------------------------------------------------- */

static void modelviewer_input(void)
{
   math_matrix_4x4 m;
   int analog_x  = input_analog(RETRO_DEVICE_INDEX_ANALOG_LEFT,
         RETRO_DEVICE_ID_ANALOG_X);
   int analog_y  = input_analog(RETRO_DEVICE_INDEX_ANALOG_LEFT,
         RETRO_DEVICE_ID_ANALOG_Y);
   int analog_ry = input_analog(RETRO_DEVICE_INDEX_ANALOG_RIGHT,
         RETRO_DEVICE_ID_ANALOG_Y);

   if (input_joypad(RETRO_DEVICE_ID_JOYPAD_LEFT))
      analog_x  -= 30000;
   if (input_joypad(RETRO_DEVICE_ID_JOYPAD_RIGHT))
      analog_x  += 30000;
   if (input_joypad(RETRO_DEVICE_ID_JOYPAD_UP))
      analog_y  -= 30000;
   if (input_joypad(RETRO_DEVICE_ID_JOYPAD_DOWN))
      analog_y  += 30000;
   if (input_joypad(RETRO_DEVICE_ID_JOYPAD_B))
      analog_ry -= 30000;
   if (input_joypad(RETRO_DEVICE_ID_JOYPAD_A))
      analog_ry += 30000;

   viewer.scale    *= 1.0f - analog_ry * 0.000001f;
   viewer.scale     = viewer_clamp(viewer.scale, 0.0001f, 100.0f);
   viewer.rotate_x += analog_y * 0.0001f;
   viewer.rotate_y += analog_x * 0.00015f;

   matrix_4x4_translate(viewer.model, 0.0f, 0.0f, -40.0f);
   matrix_4x4_scale(m, viewer.scale, viewer.scale, viewer.scale);
   m3d_mul(&viewer.model, &viewer.model, &m);
   m3d_rotation_x(&m, viewer.rotate_x);
   m3d_mul(&viewer.model, &viewer.model, &m);
   m3d_rotation_y(&m, viewer.rotate_y);
   m3d_mul(&viewer.model, &viewer.model, &m);
}

/* ---- loading -------------------------------------------------------- */

static void viewer_scene_free(void)
{
   free(viewer_scene.scene_chunks);
   memset(&viewer_scene, 0, sizeof(viewer_scene));
}

/* Without memory for it everything is drawn, in the order of the file. */
static void viewer_scene_begin(const struct obj_scene *scene)
{
   size_t chunks = (size_t)scene->max_parts
      + scene->max_vertices / CHUNK_VERTICES;

   viewer_scene_free();
   viewer_scene.scene_chunks = (struct viewer_chunk*)malloc(chunks
         * (  sizeof(struct viewer_chunk) + sizeof(struct viewer_sorted)
            + sizeof(struct render_draw) * RENDER_MAX_PASSES));
   if (!viewer_scene.scene_chunks)
      return;
   viewer_scene.scene_sorted     = (struct viewer_sorted*)
      (viewer_scene.scene_chunks + chunks);
   viewer_scene.scene_draws      = (struct render_draw*)
      (viewer_scene.scene_sorted + chunks);
   viewer_scene.scene_max_chunks = (unsigned)chunks;
}

/* Once the scene is parsed */
static void viewer_scene_end(struct obj_scene *scene)
{
   unsigned i, axis;

   for (i = 0; i < viewer_scene.scene_num_chunks; i++)
   {
      struct viewer_chunk *chunk = &viewer_scene.scene_chunks[i];
      for (axis = 0; axis < 3; axis++)
      {
         float lo               = chunk->chunk_min[axis] * 0.5f;
         float hi               = chunk->chunk_max[axis] * 0.5f;
         chunk->chunk_min[axis] = lo + hi;
         chunk->chunk_max[axis] = hi - lo;
      }
   }
   scene->max_draws = viewer_scene.scene_max_chunks;
}

/* Once the renderer has the textures and knows which are translucent */
static void viewer_scene_loaded(const struct obj_scene *scene)
{
   unsigned i;

   for (i = 0; i < viewer_scene.scene_num_chunks; i++)
   {
      struct viewer_chunk *chunk = &viewer_scene.scene_chunks[i];
      chunk->chunk_translucent   = render_part_blends(scene,
            &scene->parts[chunk->chunk_part]);
   }
}

/* The chunk the next triangle goes to: the last one, unless that is full
 * or of the part before */
static struct viewer_chunk *viewer_scene_chunk(const struct obj_scene *scene)
{
   struct viewer_chunk *chunk = NULL;
   unsigned part              = scene->num_parts - 1;
   unsigned first             = 0;

   if (viewer_scene.scene_num_chunks)
   {
      chunk = &viewer_scene.scene_chunks[viewer_scene.scene_num_chunks - 1];
      if (chunk->chunk_part == part)
      {
         if (chunk->chunk_count < CHUNK_VERTICES)
            return chunk;
         first = chunk->chunk_first + chunk->chunk_count;
      }
   }
   if (viewer_scene.scene_num_chunks >= viewer_scene.scene_max_chunks)
      return NULL;

   chunk = &viewer_scene.scene_chunks[viewer_scene.scene_num_chunks++];
   m3d_set(chunk->chunk_min, 1e38f, 1e38f, 1e38f);
   m3d_set(chunk->chunk_max, -1e38f, -1e38f, -1e38f);
   chunk->chunk_part        = part;
   chunk->chunk_first       = first;
   chunk->chunk_count       = 0;
   chunk->chunk_translucent = false;
   return chunk;
}

static void viewer_chunk_add(struct viewer_chunk *chunk, const vec3_t pos)
{
   unsigned i;
   for (i = 0; i < 3; i++)
   {
      if (pos[i] < chunk->chunk_min[i])
         chunk->chunk_min[i] = pos[i];
      if (pos[i] > chunk->chunk_max[i])
         chunk->chunk_max[i] = pos[i];
   }
}

static void modelviewer_triangle(void *userdata,
      const vec3_t a, const vec3_t b, const vec3_t c)
{
   struct viewer_chunk *chunk =
      viewer_scene_chunk((const struct obj_scene*)userdata);

   if (chunk)
   {
      viewer_chunk_add(chunk, a);
      viewer_chunk_add(chunk, b);
      viewer_chunk_add(chunk, c);
      chunk->chunk_count += 3;
   }
   if (viewer.walk)
      coll_triangles_push(a, b, c, player_size);
}

static bool modelviewer_load_scene(void)
{
   struct obj_scene scene;
   struct obj_vertex *vertices;
   bool ret = false;

   if (log_cb)
      log_cb(RETRO_LOG_INFO, "Loading Mesh (%s) ...\n",
            active_renderer->ident);

   if (!obj_scene_open(&scene, viewer.path))
      return false;

   if (viewer.walk && !coll_triangles_reserve(scene.max_vertices / 3))
      vertices = NULL;
   else
      vertices = scene.max_vertices
         ? active_renderer->scene_begin(scene.max_vertices, 1) : NULL;

   if (vertices)
   {
      static const vec3_t once = { 0.0f, 0.0f, 0.0f };
      memcpy(vertices + scene.max_vertices, once, sizeof(once));
      viewer_scene_begin(&scene);
      ret = obj_scene_build(&scene, vertices, modelviewer_triangle,
            &scene);
      viewer_scene_end(&scene);
      if (ret && viewer.walk)
         coll_triangles_finish();
      ret = active_renderer->scene_end(ret ? &scene : NULL);
      if (ret)
         viewer_scene_loaded(&scene);
   }
   obj_scene_close(&scene);
   return ret;
}

static void modelviewer_context_reset(void)
{
   if (!active_renderer->init(environ_cb))
   {
      if (log_cb)
         log_cb(RETRO_LOG_ERROR, "%s renderer init failed.\n",
               active_renderer->ident);
      return;
   }
   if (!modelviewer_load_scene() && log_cb)
      log_cb(RETRO_LOG_ERROR, "Failed to load %s.\n", viewer.path);
}

static void modelviewer_context_destroy(void)
{
   active_renderer->destroy();
}

static void modelviewer_update_variables(retro_environment_t environ_cb)
{
   struct retro_variable var;

   var.key   = "3dengine-modelviewer-discard-hack";
   var.value = NULL;
   if (environ_cb(RETRO_ENVIRONMENT_GET_VARIABLE, &var) && var.value)
      viewer.discard_hack = !strcmp(var.value, "enabled");

   var.key   = "3dengine-modelviewer-vr-enable";
   var.value = NULL;
   if (environ_cb(RETRO_ENVIRONMENT_GET_VARIABLE, &var) && var.value)
      vr_user_enable = !strcmp(var.value, "enabled");
}

static void modelviewer_load_game(const struct retro_game_info *info)
{
   bool discard_hack = viewer.discard_hack;

   memset(&viewer, 0, sizeof(viewer));
   viewer.discard_hack = discard_hack;
   viewer.scale        = 1.0f;
   m3d_set(viewer.player_pos, 0.0f, 2.0f, 0.0f);
   m3d_set(viewer.ambient, 0.25f, 0.25f, 0.25f);
   matrix_4x4_identity(viewer.model);
   matrix_4x4_identity(viewer.view);
   vr_frame_defaults(&viewer.vr_frame);

   strlcpy(viewer.path, info->path, sizeof(viewer.path));
   viewer.walk = strstr(info->path, ".mtl") != NULL;
   if (viewer.walk)
   {
      /* always assume matching .obj file is there */
      char *ext = strrchr(viewer.path, '.');
      if (ext)
         memcpy(ext, ".obj", 4);
      m3d_set(viewer.light, 1.0f, 1.0f, 1.0f);
   }
   else
      m3d_set(viewer.light, -1.0f, -1.0f, -1.0f);
}

static void modelviewer_unload_game(void)
{
   coll_triangles_free();
   viewer_scene_free();
}

/* ---- running -------------------------------------------------------- */

/* Appends a chunk to the draws, to the last of them if it goes on where
 * that ends. */
static unsigned viewer_add_draw(struct render_draw *draws, unsigned count,
      const struct viewer_chunk *chunk, unsigned max_gap)
{
   if (count)
   {
      struct render_draw *last = &draws[count - 1];
      unsigned end             = last->first + last->count;
      if (     last->part == chunk->chunk_part
            && chunk->chunk_first >= end
            && chunk->chunk_first - end <= max_gap)
      {
         last->count = chunk->chunk_first + chunk->chunk_count - last->first;
         return count;
      }
   }
   draws[count].part  = chunk->chunk_part;
   draws[count].first = chunk->chunk_first;
   draws[count].count = chunk->chunk_count;
   return count + 1;
}

/* The farthest first, and as in the file if equally far */
static void viewer_sort(struct viewer_sorted *sorted, unsigned count)
{
   unsigned gap, i;

   for (gap = 1; gap < count / 3; )
      gap = gap * 3 + 1;
   for (; gap; gap /= 3)
   {
      for (i = gap; i < count; i++)
      {
         struct viewer_sorted item = sorted[i];
         unsigned j                = i;
         while (j >= gap
               && (   sorted[j - gap].sorted_depth < item.sorted_depth
                  || (sorted[j - gap].sorted_depth == item.sorted_depth
                     && sorted[j - gap].sorted_chunk > item.sorted_chunk)))
         {
            sorted[j] = sorted[j - gap];
            j        -= gap;
         }
         sorted[j] = item;
      }
   }
}

/* Lists what of the scene can be in view: in the order of the file, and
 * then what one can see through, the farthest first. */
static void viewer_pick_draws(struct render_frame *frame)
{
   unsigned i, index;

   if (!viewer_scene.scene_num_chunks)
      return;

   for (index = 0; index < frame->num_passes; index++)
   {
      struct render_frustum frustum;
      struct render_pass *pass     = &frame->passes[index];
      struct render_draw *draws    = viewer_scene.scene_draws
         + index * viewer_scene.scene_max_chunks;
      struct viewer_sorted *sorted = viewer_scene.scene_sorted;
      unsigned count               = 0;
      unsigned num_sorted          = 0;

      render_fill_frustum(&frustum, frame, pass);

      for (i = 0; i < viewer_scene.scene_num_chunks; i++)
      {
         const struct viewer_chunk *chunk = &viewer_scene.scene_chunks[i];
         if (render_box_hidden(&frustum, chunk->chunk_min, chunk->chunk_max))
            continue;
         if (chunk->chunk_translucent)
         {
            sorted[num_sorted].sorted_depth   =
               render_point_depth(&frustum, chunk->chunk_min);
            sorted[num_sorted++].sorted_chunk = i;
         }
         else
            count = viewer_add_draw(draws, count, chunk, CHUNK_MAX_GAP);
      }

      viewer_sort(sorted, num_sorted);
      for (i = 0; i < num_sorted; i++)
         count = viewer_add_draw(draws, count,
               &viewer_scene.scene_chunks[sorted[i].sorted_chunk], 0);

      pass->draws     = draws;
      pass->num_draws = count;
   }
}

static void modelviewer_vr_passes(struct render_frame *frame)
{
   unsigned i;
   math_matrix_4x4 rig, rotate;

   matrix_4x4_translate(rig, viewer.player_pos[0], viewer.player_pos[1],
         viewer.player_pos[2]);
   m3d_rotation_y(&rotate, viewer.view_deg_y);
   m3d_mul(&rig, &rig, &rotate);

   for (i = 0; i < 2; i++)
   {
      math_matrix_4x4 eye;
      struct render_pass *pass = &frame->passes[i];

      vr_eye_pose_matrix(&eye, &viewer.vr_frame.eyes[i]);
      m3d_mul(&eye, &rig, &eye);
      m3d_invert_rigid(&pass->view, &eye);
      vr_projection(&pass->proj, viewer.vr_frame.eyes[i].fov_tan,
            0.1f, 100.0f);
      m3d_set(pass->eye_pos, MAT_ELEM_4X4(eye, 0, 3),
            MAT_ELEM_4X4(eye, 1, 3), MAT_ELEM_4X4(eye, 2, 3));
      pass->x      = i * vr_eye_width;
      pass->width  = vr_eye_width;
      pass->height = vr_eye_height;
      pass->draws  = NULL;
   }
   frame->num_passes = 2;
}

static void modelviewer_run(void)
{
   struct render_frame frame;
   bool dupe = false;
   bool vr   = vr_update(&viewer.vr_frame, viewer.walk, &dupe);

   input_poll_cb();

   if (dupe)
   {
      video_cb(NULL, vr_eye_width * 2, vr_eye_height, 0);
      return;
   }

   if (viewer.walk)
      scenewalker_input();
   else
      modelviewer_input();
   input_adjust_lighting(viewer.light, viewer.ambient);

   frame.model  = viewer.model;
   frame.camera = false;
   frame.width  = vr ? vr_eye_width * 2 : engine_width;
   frame.height = vr ? vr_eye_height    : engine_height;
   vec3_copy(frame.light, viewer.light);
   vec3_copy(frame.ambient, viewer.ambient);
   if (viewer.walk)
      frame.mode = RENDER_MODE_SCENE;
   else
      frame.mode = viewer.discard_hack
         ? RENDER_MODE_MODEL_DISCARD : RENDER_MODE_MODEL;

   if (vr)
      modelviewer_vr_passes(&frame);
   else
   {
      struct render_pass *pass = &frame.passes[0];
      matrix_4x4_projection(pass->proj, M3D_RADIANS(45.0f), 4.0f / 3.0f,
            viewer.walk ? 1.0f : 0.2f, 100.0f);
      pass->view       = viewer.view;
      vec3_copy(pass->eye_pos, viewer.player_pos);
      pass->x          = 0;
      pass->width      = frame.width;
      pass->height     = frame.height;
      pass->draws  = NULL;
      frame.num_passes = 1;
   }

   viewer_pick_draws(&frame);
   if (!active_renderer->render(&frame, video_cb))
      video_cb(NULL, frame.width, frame.height, 0); /* dupe the last frame */
}

const engine_program_t engine_program_modelviewer = {
   modelviewer_load_game,
   modelviewer_unload_game,
   modelviewer_run,
   modelviewer_context_reset,
   modelviewer_context_destroy,
   modelviewer_update_variables
};
