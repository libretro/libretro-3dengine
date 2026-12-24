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

#include <stdlib.h>
#include <string.h>

#include <retro_miscellaneous.h>

#include "gl_common.h"
#include "math3d.h"
#include "../program.h"

/* A line a string: C89 promises no more than 509 characters in one. */
static const char *const gl_mesh_vertex[] = {
   "uniform mat4 uModel;\n",
   "uniform mat4 uMVP;\n",
   "attribute vec4 aVertex;\n",
   "attribute vec3 aNormal;\n",
   "attribute vec2 aTex;\n",
   "varying vec4 vNormal;\n",
   "varying vec2 vTex;\n",
   "varying vec4 vPos;\n",
   "void main() {\n",
   "  gl_Position = uMVP * aVertex;\n",
   "  vTex = aTex;\n",
   "  vPos = uModel * aVertex;\n",
   "  vNormal = uModel * vec4(aNormal, 0.0);\n",
   "}"
};

/* The MODE of enum render_mode, as in shaders/mesh.frag */
static const char *const gl_mesh_mode[RENDER_MODE_COUNT] = {
   "#define MODE 0\n",
   "#define MODE 1\n",
   "#define MODE 2\n"
};

static const char *const gl_mesh_fragment[] = {
   "#ifdef GL_ES\n",
   "precision mediump float;\n",
   "#endif\n",
   "varying vec2 vTex;\n",
   "varying vec4 vNormal;\n",
   "varying vec4 vPos;\n",
   "uniform sampler2D sDiffuse;\n",
   "uniform sampler2D sAmbient;\n",
   "uniform vec3 uLightPos;\n",
   "uniform vec3 uLightAmbient;\n",
   "uniform vec3 uEyePos;\n",
   "uniform vec3 uMTLAmbient;\n",
   "uniform vec3 uMTLDiffuse;\n",
   "uniform vec3 uMTLSpecular;\n",
   "uniform vec2 uMTLParams;\n",
   "void main() {\n",
   "  vec4 colorDiffuseFull = texture2D(sDiffuse, vTex);\n",
   "  vec4 colorAmbientFull = texture2D(sAmbient, vTex);\n",
   "#if MODE == 1\n",
   "  if (colorDiffuseFull.a < 0.5)\n",
   "     discard;\n",
   "#endif\n",
   "#if MODE == 2\n",
   "  vec3 lightDir = normalize(vPos.xyz - uLightPos);\n",
   "  vec3 modelToFace = normalize(uEyePos - vPos.xyz);\n",
   "#else\n",
   "  vec3 lightDir = uLightPos;\n",
   "  vec3 modelToFace = normalize(-vPos.xyz);\n",
   "#endif\n",
   "  vec3 colorDiffuse = mix(uMTLDiffuse, colorDiffuseFull.rgb, vec3(colorDiffuseFull.a));\n",
   "  vec3 colorAmbient = mix(uMTLAmbient, colorAmbientFull.rgb, vec3(colorAmbientFull.a));\n",
   "  vec3 normal = normalize(vNormal.xyz);\n",
   "  float directivity = dot(lightDir, -normal);\n",
   "  vec3 diffuse = colorDiffuse * clamp(directivity, 0.0, 1.0);\n",
   "  vec3 ambient = colorAmbient * uLightAmbient;\n",
   "  float specularity = pow(clamp(dot(modelToFace, reflect(lightDir, normal)), 0.0, 1.0), uMTLParams.x);\n",
   "  vec3 specular = uMTLSpecular * specularity;\n",
   "#if MODE == 1\n",
   "  float alpha = uMTLParams.y;\n",
   "#else\n",
   "  float alpha = uMTLParams.y * colorDiffuseFull.a;\n",
   "#endif\n",
   "  gl_FragColor = vec4(diffuse + ambient + specular, alpha);\n",
   "}"
};

enum gl_mesh_uniform
{
   GL_MESH_MODEL = 0,
   GL_MESH_MVP,
   GL_MESH_LIGHT_POS,
   GL_MESH_LIGHT_AMBIENT,
   GL_MESH_EYE_POS,
   GL_MESH_MTL_AMBIENT,
   GL_MESH_MTL_DIFFUSE,
   GL_MESH_MTL_SPECULAR,
   GL_MESH_MTL_PARAMS,
   GL_MESH_NUM_UNIFORMS
};

struct gl_mesh_program
{
   GLuint prog;
   GLint uniforms[GL_MESH_NUM_UNIFORMS];
};

struct gl_mesh_part
{
   struct render_material material;
   GLuint diffuse;
   GLuint ambient;
   GLint first;
   GLsizei count;
};

static struct
{
   struct gl_mesh_program programs[RENDER_MODE_COUNT];
   struct gl_mesh_part *parts;
   GLuint *textures;     /* the scene's, 0 for one that did not load */
   struct gl_upload upload;
   GLuint vbo;
   GLuint white;
   unsigned num_parts;
   unsigned num_textures;
   bool inited;
} gl_mesh;

static bool gl_mesh_init_programs(void)
{
   static const char *const attribs[] = { "aVertex", "aNormal", "aTex" };
   static const char *const names[GL_MESH_NUM_UNIFORMS] = {
      "uModel", "uMVP", "uLightPos", "uLightAmbient", "uEyePos",
      "uMTLAmbient", "uMTLDiffuse", "uMTLSpecular", "uMTLParams"
   };
   unsigned i, j;
   const char *fragment[1 + ARRAY_SIZE(gl_mesh_fragment)];

   memcpy(&fragment[1], gl_mesh_fragment, sizeof(gl_mesh_fragment));

   for (i = 0; i < RENDER_MODE_COUNT; i++)
   {
      struct gl_mesh_program *p = &gl_mesh.programs[i];
      fragment[0] = gl_mesh_mode[i];
      if (!(p->prog = gl_program_new(
                  gl_mesh_vertex, ARRAY_SIZE(gl_mesh_vertex),
                  fragment, ARRAY_SIZE(fragment), attribs, 3)))
         return false;
      for (j = 0; j < GL_MESH_NUM_UNIFORMS; j++)
         p->uniforms[j] = glGetUniformLocation(p->prog, names[j]);
      /* Kept by the program */
      glUseProgram(p->prog);
      glUniform1i(glGetUniformLocation(p->prog, "sDiffuse"), 0);
      glUniform1i(glGetUniformLocation(p->prog, "sAmbient"), 1);
   }
   glUseProgram(0);
   return true;
}

static void gl_mesh_free_scene(void)
{
   unsigned i;
   for (i = 0; i < gl_mesh.num_textures; i++)
      if (gl_mesh.textures[i])
         glDeleteTextures(1, &gl_mesh.textures[i]);
   free(gl_mesh.textures);
   free(gl_mesh.parts);
   gl_mesh.textures     = NULL;
   gl_mesh.parts        = NULL;
   gl_mesh.num_textures = 0;
   gl_mesh.num_parts    = 0;
}

static void gl_mesh_destroy(void)
{
   unsigned i;
   if (!gl_mesh.inited)
      return;
   gl_mesh_free_scene();
   for (i = 0; i < RENDER_MODE_COUNT; i++)
      if (gl_mesh.programs[i].prog)
         glDeleteProgram(gl_mesh.programs[i].prog);
   if (gl_mesh.white)
      glDeleteTextures(1, &gl_mesh.white);
   if (gl_mesh.vbo)
      glDeleteBuffers(1, &gl_mesh.vbo);
   memset(&gl_mesh, 0, sizeof(gl_mesh));
}

static bool gl_mesh_init(retro_environment_t environ_cb)
{
   (void)environ_cb;
   gl_common_init();
   /* Without a context_destroy before it, the last context took its
    * objects with it. */
   free(gl_mesh.textures);
   free(gl_mesh.parts);
   memset(&gl_mesh, 0, sizeof(gl_mesh));
   gl_mesh.inited = true;

   if (!gl_mesh_init_programs())
   {
      gl_mesh_destroy();
      return false;
   }
   glGenBuffers(1, &gl_mesh.vbo);
   gl_mesh.white = gl_texture_white();
   return true;
}

static struct obj_vertex *gl_mesh_scene_begin(unsigned max_vertices)
{
   if (!gl_mesh.inited)
      return NULL;
   gl_mesh_free_scene();
   return (struct obj_vertex*)gl_upload_begin(&gl_mesh.upload,
         GL_ARRAY_BUFFER, gl_mesh.vbo,
         (size_t)max_vertices * sizeof(struct obj_vertex));
}

static bool gl_mesh_scene_end(const struct obj_scene *scene)
{
   unsigned i;
   bool *loaded = NULL;
   bool ret     = gl_upload_end(&gl_mesh.upload) && scene;

   glBindBuffer(GL_ARRAY_BUFFER, 0);
   if (!ret)
      return false;

   gl_mesh.textures = (GLuint*)
      calloc(scene->num_textures + 1, sizeof(*gl_mesh.textures));
   gl_mesh.parts    = (struct gl_mesh_part*)
      calloc(scene->num_parts + 1, sizeof(*gl_mesh.parts));
   loaded           = (bool*)calloc(scene->num_textures + 1, sizeof(*loaded));
   if (!gl_mesh.textures || !gl_mesh.parts || !loaded)
   {
      free(loaded);
      gl_mesh_free_scene();
      return false;
   }

   gl_mesh.num_textures = scene->num_textures;
   gl_mesh.num_parts    = scene->num_parts;

   for (i = 0; i < scene->num_textures; i++)
   {
      char path[PATH_MAX_LENGTH];
      if (     scene->textures[i].used
            && obj_texture_path(&scene->textures[i], path, sizeof(path)))
         gl_mesh.textures[i] = gl_texture_load(path, true);
      loaded[i] = gl_mesh.textures[i] != 0;
   }

   for (i = 0; i < scene->num_parts; i++)
   {
      unsigned diffuse, ambient;
      const struct obj_part *part = &scene->parts[i];
      struct gl_mesh_part *out    = &gl_mesh.parts[i];

      render_fill_material(&out->material, &part->material);
      render_pick_textures(scene, part, loaded, &diffuse, &ambient);
      out->diffuse = diffuse < scene->num_textures
         ? gl_mesh.textures[diffuse] : gl_mesh.white;
      out->ambient = ambient < scene->num_textures
         ? gl_mesh.textures[ambient] : gl_mesh.white;
      out->first   = part->first;
      out->count   = part->count;
   }

   free(loaded);
   return true;
}

static void gl_mesh_draw(const struct gl_mesh_program *p)
{
   unsigned i;
   GLuint diffuse = 0;
   GLuint ambient = 0;

   for (i = 0; i < gl_mesh.num_parts; i++)
   {
      const struct gl_mesh_part *part = &gl_mesh.parts[i];

      if (part->ambient != ambient)
      {
         ambient = part->ambient;
         glActiveTexture(GL_TEXTURE1);
         glBindTexture(GL_TEXTURE_2D, ambient);
         glActiveTexture(GL_TEXTURE0);
      }
      if (part->diffuse != diffuse)
      {
         diffuse = part->diffuse;
         glBindTexture(GL_TEXTURE_2D, diffuse);
      }
      glUniform3fv(p->uniforms[GL_MESH_MTL_AMBIENT], 1,
            part->material.ambient);
      glUniform3fv(p->uniforms[GL_MESH_MTL_DIFFUSE], 1,
            part->material.diffuse);
      glUniform3fv(p->uniforms[GL_MESH_MTL_SPECULAR], 1,
            part->material.specular);
      glUniform2fv(p->uniforms[GL_MESH_MTL_PARAMS], 1,
            part->material.params);
      glDrawArrays(GL_TRIANGLES, part->first, part->count);
   }
}

static bool gl_mesh_render(const struct render_frame *frame,
      retro_video_refresh_t video_cb)
{
   unsigned i;
   math_matrix_4x4 flip;
   const math_matrix_4x4 *clip     = NULL;
   const struct gl_mesh_program *p = &gl_mesh.programs[frame->mode];

   if (!gl_mesh.inited || !gl_mesh.num_parts)
      return false;

   /* The frontend takes the frame's top row from the bottom one drawn,
    * unless it was told the origin is at the bottom left. */
   if (!hw_render.bottom_left_origin)
   {
      matrix_4x4_scale(flip, 1.0f, -1.0f, 1.0f);
      clip = &flip;
   }

   glBindFramebuffer(GL_FRAMEBUFFER, hw_render.get_current_framebuffer());
   glViewport(0, 0, frame->width, frame->height);
   glClearColor(0.2f, 0.2f, 0.2f, 1.0f);
   glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT);

   glEnable(GL_DEPTH_TEST);
   glFrontFace(clip ? GL_CW : GL_CCW);
   glEnable(GL_CULL_FACE);
   glEnable(GL_BLEND);

   glUseProgram(p->prog);
   glBindBuffer(GL_ARRAY_BUFFER, gl_mesh.vbo);
   for (i = 0; i < 3; i++)
      glEnableVertexAttribArray(i);
   glVertexAttribPointer(0, 3, GL_FLOAT, GL_FALSE,
         sizeof(struct obj_vertex),
         (const GLvoid*)offsetof(struct obj_vertex, vert));
   glVertexAttribPointer(1, 3, GL_FLOAT, GL_FALSE,
         sizeof(struct obj_vertex),
         (const GLvoid*)offsetof(struct obj_vertex, normal));
   glVertexAttribPointer(2, 2, GL_FLOAT, GL_FALSE,
         sizeof(struct obj_vertex),
         (const GLvoid*)offsetof(struct obj_vertex, tex));

   glUniform3fv(p->uniforms[GL_MESH_LIGHT_POS], 1, frame->light);
   glUniform3fv(p->uniforms[GL_MESH_LIGHT_AMBIENT], 1, frame->ambient);
   glUniformMatrix4fv(p->uniforms[GL_MESH_MODEL], 1, GL_FALSE,
         frame->model.data);

   if (frame->num_passes > 1)
      glEnable(GL_SCISSOR_TEST);
   for (i = 0; i < frame->num_passes; i++)
   {
      struct render_transform transform;
      const struct render_pass *pass = &frame->passes[i];

      if (frame->num_passes > 1)
      {
         glViewport(pass->x, 0, pass->width, pass->height);
         glScissor(pass->x, 0, pass->width, pass->height);
      }
      render_fill_transform(&transform, frame, pass, clip);
      glUniformMatrix4fv(p->uniforms[GL_MESH_MVP], 1, GL_FALSE,
            transform.mvp.data);
      glUniform3fv(p->uniforms[GL_MESH_EYE_POS], 1, pass->eye_pos);
      gl_mesh_draw(p);
   }
   if (frame->num_passes > 1)
      glDisable(GL_SCISSOR_TEST);

   for (i = 0; i < 3; i++)
      glDisableVertexAttribArray(i);
   glBindBuffer(GL_ARRAY_BUFFER, 0);
   glUseProgram(0);
   glActiveTexture(GL_TEXTURE1);
   glBindTexture(GL_TEXTURE_2D, 0);
   glActiveTexture(GL_TEXTURE0);
   glBindTexture(GL_TEXTURE_2D, 0);
   glDisable(GL_BLEND);
   glDisable(GL_DEPTH_TEST);
   glDisable(GL_CULL_FACE);

   video_cb(RETRO_HW_FRAME_BUFFER_VALID, frame->width, frame->height, 0);
   return true;
}

const struct renderer renderer_gl = {
   "OpenGL",
   NULL,
   gl_mesh_init,
   gl_mesh_destroy,
   gl_mesh_scene_begin,
   gl_mesh_scene_end,
   gl_mesh_render
};
