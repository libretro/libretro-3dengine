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

#include <stddef.h>
#include <stdlib.h>
#include <string.h>

#include <compat/strl.h>
#include <retro_miscellaneous.h>
#include <glsym/glsym.h>

#include "../program.h"
#include "../engine/gl_common.h"
#include "../engine/math3d.h"
#include "../engine/obj.h"

#define CUBE_VERTS 36

static const char *const cube_vertex_shader[] = {
   "uniform mat4 uVP;\n",
   "attribute vec3 aVertex;\n",
   "attribute vec3 aNormal;\n",
   "attribute vec2 aTexCoord;\n",
   "varying vec3 normal;\n",
   "varying vec3 model_pos;\n",
   "varying vec2 tex_coord;\n",
   "void main() {\n",
   "  model_pos = aVertex;\n",
   "  gl_Position = uVP * vec4(aVertex, 1.0);\n",
   "  normal = aNormal;\n",
   "  tex_coord = vec2(1.0 - aTexCoord.x, aTexCoord.y);\n",
   "}"
};

#ifdef ANDROID
#define CUBE_SAMPLER_EXTENSION \
   "#extension GL_OES_EGL_image_external : require\n"
#define CUBE_SAMPLER "samplerExternalOES"
#else
#define CUBE_SAMPLER_EXTENSION "\n"
#define CUBE_SAMPLER "sampler2D"
#endif

static const char *const cube_fragment_shader[] = {
   CUBE_SAMPLER_EXTENSION,
   "#ifdef GL_ES\n",
   "precision mediump float;\n",
   "#endif\n",
   "varying vec3 normal;\n",
   "varying vec3 model_pos;\n",
   "varying vec2 tex_coord;\n",
   "uniform vec3 light_pos;\n",
   "uniform vec4 ambient_light;\n",
   "uniform " CUBE_SAMPLER " uTexture;\n",
   "void main() {\n",
   "  vec3 diff = light_pos - model_pos;\n",
   "  float dist_mod = 100.0 * inversesqrt(dot(diff, diff));\n",
   "  gl_FragColor = texture2D(uTexture, tex_coord) * (ambient_light + dist_mod * smoothstep(0.0, 1.0, dot(normalize(diff), normal)));\n",
   "}"
};

static const char *const background_vertex_shader[] = {
   "attribute vec2 VertexCoord;\n",
   "attribute vec2 TexCoord;\n",
   "varying vec2 tex_coord;\n",
   "void main() {\n",
   "   gl_Position = vec4(VertexCoord, 1.0, 1.0);\n",
   "   tex_coord = TexCoord;\n",
   "}"
};

static const char *const background_fragment_shader[] = {
   CUBE_SAMPLER_EXTENSION,
   "#ifdef GL_ES\n",
   "precision mediump float;\n",
   "#endif\n",
   "uniform " CUBE_SAMPLER " uTexture;\n",
   "varying vec2 tex_coord;\n",
   "void main() {\n",
   "   gl_FragColor = texture2D(uTexture, tex_coord);\n",
   "}"
};

static const GLfloat background_data[] = {
   /* vertex, tex */
   -1, -1, 0, 0,
    1, -1, 1, 0,
   -1,  1, 0, 1,
    1,  1, 1, 1
};

static const struct obj_vertex cube_vertices[] = {
   { { -1, -1, -1 }, { 0, 0, -1 }, { 0, 1 } }, /* Front */
   { {  1, -1, -1 }, { 0, 0, -1 }, { 1, 1 } },
   { { -1,  1, -1 }, { 0, 0, -1 }, { 0, 0 } },
   { {  1,  1, -1 }, { 0, 0, -1 }, { 1, 0 } },

   { {  1, -1,  1 }, { 0, 0,  1 }, { 0, 1 } }, /* Back */
   { { -1, -1,  1 }, { 0, 0,  1 }, { 1, 1 } },
   { {  1,  1,  1 }, { 0, 0,  1 }, { 0, 0 } },
   { { -1,  1,  1 }, { 0, 0,  1 }, { 1, 0 } },

   { { -1, -1,  1 }, { -1, 0, 0 }, { 0, 1 } }, /* Left */
   { { -1, -1, -1 }, { -1, 0, 0 }, { 1, 1 } },
   { { -1,  1,  1 }, { -1, 0, 0 }, { 0, 0 } },
   { { -1,  1, -1 }, { -1, 0, 0 }, { 1, 0 } },

   { { 1, -1, -1 }, { 1, 0, 0 }, { 0, 1 } }, /* Right */
   { { 1, -1,  1 }, { 1, 0, 0 }, { 1, 1 } },
   { { 1,  1, -1 }, { 1, 0, 0 }, { 0, 0 } },
   { { 1,  1,  1 }, { 1, 0, 0 }, { 1, 0 } },

   { { -1,  1, -1 }, { 0, 1, 0 }, { 0, 1 } }, /* Top */
   { {  1,  1, -1 }, { 0, 1, 0 }, { 1, 1 } },
   { { -1,  1,  1 }, { 0, 1, 0 }, { 0, 0 } },
   { {  1,  1,  1 }, { 0, 1, 0 }, { 1, 0 } },

   { { -1, -1,  1 }, { 0, -1, 0 }, { 0, 1 } }, /* Bottom */
   { {  1, -1,  1 }, { 0, -1, 0 }, { 1, 1 } },
   { { -1, -1, -1 }, { 0, -1, 0 }, { 0, 0 } },
   { {  1, -1, -1 }, { 0, -1, 0 }, { 1, 0 } }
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

   /* The context's */
   GLuint prog;
   GLuint background_prog;
   GLuint vbo;
   GLuint background_vbo;
   GLuint texture;
   GLint uniform_vp;
   GLint uniform_light;
   GLint uniform_ambient;
   GLsizei num_vertices;
   bool ready;
   bool update;         /* the cubes changed */
} cubes;

static int cubes_clamp(int val, int limit)
{
   if (val > limit)
      return limit;
   return val < -limit ? -limit : val;
}

/* Straight into the buffer the GPU reads */
static void cubes_build(void)
{
   unsigned x, y, z, face, i;
   struct gl_upload up;
   struct obj_vertex *dst;
   float half   = (float)(cubes.size / 2);
   size_t count = (size_t)cubes.size * cubes.size * cubes.size * CUBE_VERTS;

   cubes.update       = false;
   cubes.num_vertices = 0;
   if (!count)
      return;

   if ((dst = (struct obj_vertex*)gl_upload_begin(&up, GL_ARRAY_BUFFER,
               cubes.vbo, count * sizeof(*dst))))
   {
      for (z = 0; z < cubes.size; z++)
         for (y = 0; y < cubes.size; y++)
            for (x = 0; x < cubes.size; x++)
            {
               float off_x = cubes.stride * ((float)x - half);
               float off_y = cubes.stride * ((float)y - half);
               float off_z = cubes.stride * ((float)z - half) - 100.0f;

               for (face = 0; face < 6; face++)
               {
                  static const uint8_t corners[6] = { 0, 1, 2, 3, 2, 1 };
                  for (i = 0; i < 6; i++)
                  {
                     struct obj_vertex v = cube_vertices[face * 4 + corners[i]];
                     v.vert[0] += off_x;
                     v.vert[1] += off_y;
                     v.vert[2] += off_z;
                     memcpy(dst++, &v, sizeof(v));
                  }
               }
            }
   }
   if (gl_upload_end(&up))
      cubes.num_vertices = (GLsizei)count;
   glBindBuffer(GL_ARRAY_BUFFER, 0);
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
   if (cubes.prog)
      glDeleteProgram(cubes.prog);
   if (cubes.background_prog)
      glDeleteProgram(cubes.background_prog);
   if (cubes.vbo)
      glDeleteBuffers(1, &cubes.vbo);
   if (cubes.background_vbo)
      glDeleteBuffers(1, &cubes.background_vbo);
   if (cubes.texture)
      glDeleteTextures(1, &cubes.texture);
   cubes.prog            = 0;
   cubes.background_prog = 0;
   cubes.vbo             = 0;
   cubes.background_vbo  = 0;
   cubes.texture         = 0;
   cubes.ready           = false;
}

static void instancingviewer_context_reset(void)
{
   static const char *const attribs[] = { "aVertex", "aNormal", "aTexCoord" };
   static const char *const background_attribs[] = {
      "VertexCoord", "TexCoord"
   };

   gl_common_init();

   glGenBuffers(1, &cubes.vbo);
   glGenBuffers(1, &cubes.background_vbo);
   glBindBuffer(GL_ARRAY_BUFFER, cubes.background_vbo);
   glBufferData(GL_ARRAY_BUFFER, sizeof(background_data), background_data,
         GL_STATIC_DRAW);
   glBindBuffer(GL_ARRAY_BUFFER, 0);

   cubes.prog            = gl_program_new(
         cube_vertex_shader, ARRAY_SIZE(cube_vertex_shader),
         cube_fragment_shader, ARRAY_SIZE(cube_fragment_shader),
         attribs, ARRAY_SIZE(attribs));
   cubes.background_prog = gl_program_new(
         background_vertex_shader, ARRAY_SIZE(background_vertex_shader),
         background_fragment_shader, ARRAY_SIZE(background_fragment_shader),
         background_attribs, ARRAY_SIZE(background_attribs));
   cubes.texture         = camera_enable
      ? 0 : gl_texture_load(cubes.path, false);
   cubes.ready           = cubes.prog && cubes.background_prog;
   cubes.update          = true;

   if (cubes.ready)
   {
      /* Kept by the programs */
      glUseProgram(cubes.background_prog);
      glUniform1i(glGetUniformLocation(cubes.background_prog, "uTexture"), 0);
      glUseProgram(cubes.prog);
      glUniform1i(glGetUniformLocation(cubes.prog, "uTexture"), 0);
      glUseProgram(0);
      cubes.uniform_vp      = glGetUniformLocation(cubes.prog, "uVP");
      cubes.uniform_light   = glGetUniformLocation(cubes.prog, "light_pos");
      cubes.uniform_ambient = glGetUniformLocation(cubes.prog,
            "ambient_light");
   }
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

static void instancingviewer_draw_background(void)
{
   glUseProgram(cubes.background_prog);
   glDisable(GL_DEPTH_TEST);

   glBindBuffer(GL_ARRAY_BUFFER, cubes.background_vbo);
   glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, sizeof(GLfloat) * 4,
         (const GLvoid*)0);
   glVertexAttribPointer(1, 2, GL_FLOAT, GL_FALSE, sizeof(GLfloat) * 4,
         (const GLvoid*)(sizeof(GLfloat) * 2));
   glEnableVertexAttribArray(0);
   glEnableVertexAttribArray(1);
   glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
}

static void instancingviewer_draw_cubes(const vec3_t look)
{
   static const vec3_t up = { 0.0f, 1.0f, 0.0f };
   vec3_t center;
   float ambient[4];
   math_matrix_4x4 vp, view, flip;

   vec3_copy(center, cubes.player_pos);
   vec3_add(center, look);
   matrix_4x4_lookat(view, cubes.player_pos, center, up);
   matrix_4x4_projection(vp, M3D_RADIANS(45.0f), 640.0f / 480.0f,
         5.0f, 500.0f);
   matrix_4x4_scale(flip, 1.0f, -1.0f, 1.0f);
   m3d_mul(&vp, &flip, &vp);
   m3d_mul(&vp, &vp, &view);

   vec3_copy(ambient, cubes.ambient);
   ambient[3] = 1.0f;

   glUseProgram(cubes.prog);
   glEnable(GL_DEPTH_TEST);
   glUniform3fv(cubes.uniform_light, 1, cubes.light);
   glUniform4fv(cubes.uniform_ambient, 1, ambient);
   glUniformMatrix4fv(cubes.uniform_vp, 1, GL_FALSE, vp.data);

   glBindBuffer(GL_ARRAY_BUFFER, cubes.vbo);
   glVertexAttribPointer(0, 3, GL_FLOAT, GL_FALSE, sizeof(struct obj_vertex),
         (const GLvoid*)offsetof(struct obj_vertex, vert));
   glVertexAttribPointer(1, 3, GL_FLOAT, GL_FALSE, sizeof(struct obj_vertex),
         (const GLvoid*)offsetof(struct obj_vertex, normal));
   glVertexAttribPointer(2, 2, GL_FLOAT, GL_FALSE, sizeof(struct obj_vertex),
         (const GLvoid*)offsetof(struct obj_vertex, tex));
   glEnableVertexAttribArray(2);
   glDrawArrays(GL_TRIANGLES, 0, cubes.num_vertices);
   glDisableVertexAttribArray(2);
}

static void instancingviewer_run(void)
{
   vec3_t look;
   GLenum target  = camera_enable ? camera_texture_target : GL_TEXTURE_2D;
   GLuint texture = camera_enable ? camera_texture : cubes.texture;

   input_poll_cb();
   instancingviewer_input(look);

   if (!cubes.ready)
   {
      video_cb(NULL, engine_width, engine_height, 0);
      return;
   }
   if (cubes.update)
      cubes_build();

   glBindFramebuffer(GL_FRAMEBUFFER, hw_render.get_current_framebuffer());
   glClearColor(0.1f, 0.1f, 0.1f, 1.0f);
   glViewport(0, 0, engine_width, engine_height);
   glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT);
   glEnable(GL_CULL_FACE);
   glActiveTexture(GL_TEXTURE0);
   glBindTexture(target, texture);

   instancingviewer_draw_background();
   if (cubes.num_vertices)
      instancingviewer_draw_cubes(look);

   glDisableVertexAttribArray(0);
   glDisableVertexAttribArray(1);
   glBindBuffer(GL_ARRAY_BUFFER, 0);
   glUseProgram(0);
   glBindTexture(target, 0);

   video_cb(RETRO_HW_FRAME_BUFFER_VALID, engine_width, engine_height, 0);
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
