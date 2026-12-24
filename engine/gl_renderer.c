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
   "attribute vec3 aVertex;\n",
   "attribute vec3 aNormal;\n",
   "attribute vec2 aTex;\n",
   "attribute vec3 aOffset;\n",
   "varying vec4 vNormal;\n",
   "varying vec2 vTex;\n",
   "varying vec4 vPos;\n",
   "void main() {\n",
   "  vec4 v = vec4(aVertex + aOffset, 1.0);\n",
   "  gl_Position = uMVP * v;\n",
   "  vTex = aTex;\n",
   "  vPos = uModel * v;\n",
   "  vNormal = uModel * vec4(aNormal, 0.0);\n",
   "}"
};

/* The MODE of enum render_mode, as in shaders/mesh.frag */
static const char *const gl_mesh_mode[RENDER_MODE_COUNT] = {
   "#define MODE 0\n",
   "#define MODE 1\n",
   "#define MODE 2\n",
   "#define MODE 3\n"
};

/* What the camera's picture is sampled with where it is not an ordinary
 * texture, which only the image viewer draws with. */
#ifdef ANDROID
#define GL_MESH_EXTERNAL
static const char gl_mesh_external[] =
   "#extension GL_OES_EGL_image_external : require\n"
   "#define sampler2D samplerExternalOES\n"
   "#define MODE 3\n";
#endif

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
   "uniform vec4 uMTLAmbient;\n",
   "uniform vec4 uMTLDiffuse;\n",
   "uniform vec3 uMTLSpecular;\n",
   "uniform vec2 uMTLParams;\n",
   "void main() {\n",
   "  vec4 colorDiffuseFull = texture2D(sDiffuse, vTex);\n",
   "#if MODE == 3\n",
   "  vec3 toLight = uLightPos - vPos.xyz;\n",
   "  float lit = 100.0 * inversesqrt(dot(toLight, toLight)) * smoothstep(0.0, 1.0, dot(normalize(toLight), vNormal.xyz));\n",
   "  gl_FragColor = vec4(colorDiffuseFull.rgb * mix(uLightAmbient + lit, vec3(1.0), uMTLAmbient.rgb), uMTLParams.y);\n",
   "#else\n",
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
   "  vec3 colorDiffuse = mix(uMTLDiffuse.rgb, colorDiffuseFull.rgb, vec3(colorDiffuseFull.a * (1.0 - uMTLDiffuse.a)));\n",
   "  vec3 colorAmbient = mix(uMTLAmbient.rgb, colorAmbientFull.rgb, vec3(colorAmbientFull.a * (1.0 - uMTLAmbient.a)));\n",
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
   "#endif\n",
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
   size_t instances;     /* where in the buffer, 0 to draw it once */
   GLsizei num_instances;
   bool blend;
};

static struct
{
   struct gl_mesh_program programs[RENDER_MODE_COUNT];
#ifdef GL_MESH_EXTERNAL
   struct gl_mesh_program external; /* unusable without the extension */
#endif
   struct gl_mesh_part *parts;
   GLuint *textures;     /* the scene's, 0 for one that did not load */
   struct gl_upload upload;
   GLuint vbo;
   GLuint white;
   size_t instances;     /* where in the buffer */
   unsigned num_parts;
   unsigned num_textures;
   bool inited;
} gl_mesh;

/* prefix comes before the fragment shader. */
static bool gl_mesh_program_new(struct gl_mesh_program *p,
      const char *prefix)
{
   static const char *const attribs[] = {
      "aVertex", "aNormal", "aTex", "aOffset"
   };
   static const char *const names[GL_MESH_NUM_UNIFORMS] = {
      "uModel", "uMVP", "uLightPos", "uLightAmbient", "uEyePos",
      "uMTLAmbient", "uMTLDiffuse", "uMTLSpecular", "uMTLParams"
   };
   unsigned i;
   const char *fragment[1 + ARRAY_SIZE(gl_mesh_fragment)];

   fragment[0] = prefix;
   memcpy(&fragment[1], gl_mesh_fragment, sizeof(gl_mesh_fragment));
   if (!(p->prog = gl_program_new(gl_mesh_vertex, ARRAY_SIZE(gl_mesh_vertex),
               fragment, ARRAY_SIZE(fragment), attribs,
               ARRAY_SIZE(attribs))))
      return false;

   for (i = 0; i < GL_MESH_NUM_UNIFORMS; i++)
      p->uniforms[i] = glGetUniformLocation(p->prog, names[i]);
   /* Kept by the program */
   glUseProgram(p->prog);
   glUniform1i(glGetUniformLocation(p->prog, "sDiffuse"), 0);
   glUniform1i(glGetUniformLocation(p->prog, "sAmbient"), 1);
   glUseProgram(0);
   return true;
}

static bool gl_mesh_init_programs(void)
{
   unsigned i;
   for (i = 0; i < RENDER_MODE_COUNT; i++)
      if (!gl_mesh_program_new(&gl_mesh.programs[i], gl_mesh_mode[i]))
         return false;
#ifdef GL_MESH_EXTERNAL
   if (camera_enable)
      gl_mesh_program_new(&gl_mesh.external, gl_mesh_external);
#endif
   return true;
}

static void gl_mesh_free_geometry(void)
{
   free(gl_mesh.parts);
   gl_mesh.parts     = NULL;
   gl_mesh.num_parts = 0;
}

static void gl_mesh_free_textures(void)
{
   unsigned i;
   for (i = 0; i < gl_mesh.num_textures; i++)
      if (gl_mesh.textures[i])
         glDeleteTextures(1, &gl_mesh.textures[i]);
   free(gl_mesh.textures);
   gl_mesh.textures     = NULL;
   gl_mesh.num_textures = 0;
}

static void gl_mesh_free_scene(void)
{
   gl_mesh_free_geometry();
   gl_mesh_free_textures();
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
#ifdef GL_MESH_EXTERNAL
   if (gl_mesh.external.prog)
      glDeleteProgram(gl_mesh.external.prog);
#endif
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

static struct obj_vertex *gl_mesh_scene_begin(unsigned max_vertices,
      unsigned num_instances)
{
   if (!gl_mesh.inited || (num_instances > 1 && !gl_draw_instanced))
      return NULL;
   gl_mesh_free_geometry();
   gl_mesh.instances = RENDER_SCENE_SIZE(max_vertices, 0);
   return (struct obj_vertex*)gl_upload_begin(&gl_mesh.upload,
         GL_ARRAY_BUFFER, gl_mesh.vbo,
         RENDER_SCENE_SIZE(max_vertices, num_instances));
}

static bool gl_mesh_scene_end(const struct obj_scene *scene)
{
   unsigned i;
   bool *loaded = NULL;
   bool ret     = gl_upload_end(&gl_mesh.upload) && scene;
   bool keep    = scene && scene->keep_textures && gl_mesh.textures
      && gl_mesh.num_textures == scene->num_textures;

   glBindBuffer(GL_ARRAY_BUFFER, 0);
   if (!keep)
      gl_mesh_free_textures();
   if (!ret)
      return false;

   if (!keep)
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
      if (     !keep && scene->textures[i].used
            && obj_texture_path(&scene->textures[i], path, sizeof(path)))
         gl_mesh.textures[i] = gl_texture_load(path, !scene->nearest,
               &scene->textures[i].translucent);
      loaded[i] = gl_mesh.textures[i] != 0;
   }

   for (i = 0; i < scene->num_parts; i++)
   {
      unsigned diffuse, ambient;
      const struct obj_part *part = &scene->parts[i];
      struct gl_mesh_part *out    = &gl_mesh.parts[i];

      render_fill_material(&out->material, scene, part, loaded);
      render_pick_textures(scene, part, loaded, &diffuse, &ambient);
      out->diffuse = diffuse < scene->num_textures
         ? gl_mesh.textures[diffuse] : gl_mesh.white;
      out->ambient = ambient < scene->num_textures
         ? gl_mesh.textures[ambient] : gl_mesh.white;
      out->first   = part->first;
      out->count   = part->count;
      if (part->first_instance || part->num_instances != 1)
         out->instances  = gl_mesh.instances
            + part->first_instance * sizeof(vec3_t);
      out->num_instances = part->num_instances;
      out->blend         = render_part_blends(scene, part);
   }

   free(loaded);
   return true;
}

static void gl_enable_instances(bool enable)
{
   if (enable)
   {
      glEnableVertexAttribArray(3);
      gl_divisor(3, 1);
      return;
   }
   gl_divisor(3, 0);
   glDisableVertexAttribArray(3);
   /* Undefined after drawing from the array */
   glVertexAttrib3f(3, 0.0f, 0.0f, 0.0f);
}

static void gl_mesh_draw(const struct gl_mesh_program *p,
      const struct render_frame *frame, const struct render_pass *pass)
{
   unsigned i;
   struct render_draw draw;
   GLuint diffuse = 0;
   GLuint ambient = 0;
   bool instanced = false;
   bool blended   = false;
   bool camera    = frame->camera;

   if (camera)
      glBindTexture(camera_texture_target, camera_texture);

   for (i = 0; render_get_draw(pass, i, gl_mesh.num_parts, &draw); i++)
   {
      const struct gl_mesh_part *part = &gl_mesh.parts[draw.part];
      GLint first   = (GLint)(part->first + draw.first);
      GLsizei count = draw.count ? (GLsizei)draw.count : part->count;

      if (!camera && part->ambient != ambient)
      {
         ambient = part->ambient;
         glActiveTexture(GL_TEXTURE1);
         glBindTexture(GL_TEXTURE_2D, ambient);
         glActiveTexture(GL_TEXTURE0);
      }
      if (!camera && part->diffuse != diffuse)
      {
         diffuse = part->diffuse;
         glBindTexture(GL_TEXTURE_2D, diffuse);
      }
      glUniform4fv(p->uniforms[GL_MESH_MTL_AMBIENT], 1,
            part->material.ambient);
      glUniform4fv(p->uniforms[GL_MESH_MTL_DIFFUSE], 1,
            part->material.diffuse);
      glUniform3fv(p->uniforms[GL_MESH_MTL_SPECULAR], 1,
            part->material.specular);
      glUniform2fv(p->uniforms[GL_MESH_MTL_PARAMS], 1,
            part->material.params);
      if (blended != (part->blend && frame->mode != RENDER_MODE_IMAGE))
      {
         blended = !blended;
         if (blended)
            glEnable(GL_BLEND);
         else
            glDisable(GL_BLEND);
      }
      if (instanced != (part->instances != 0))
      {
         instanced = !instanced;
         gl_enable_instances(instanced);
      }
      if (instanced)
      {
         glVertexAttribPointer(3, 3, GL_FLOAT, GL_FALSE, sizeof(vec3_t),
               (const GLvoid*)part->instances);
         gl_draw_instanced(GL_TRIANGLES, first, count,
               part->num_instances);
      }
      else
         glDrawArrays(GL_TRIANGLES, first, count);
   }
   if (instanced)
      gl_enable_instances(false);
   if (blended)
      glDisable(GL_BLEND);

   if (camera)
      glBindTexture(camera_texture_target, 0);
}

static bool gl_mesh_render(const struct render_frame *frame,
      retro_video_refresh_t video_cb)
{
   unsigned i;
   const struct gl_mesh_program *p = &gl_mesh.programs[frame->mode];

   if (!gl_mesh.inited || !gl_mesh.num_parts)
      return false;

#ifdef GL_MESH_EXTERNAL
   if (frame->camera && camera_texture_target != GL_TEXTURE_2D)
   {
      if (!gl_mesh.external.prog)
         return false;
      p = &gl_mesh.external;
   }
#endif

   glBindFramebuffer(GL_FRAMEBUFFER, hw_render.get_current_framebuffer());
   glViewport(0, 0, frame->width, frame->height);
   glClearColor(0.2f, 0.2f, 0.2f, 1.0f);
   glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT);

   glEnable(GL_DEPTH_TEST);
   glFrontFace(GL_CCW);
   glEnable(GL_CULL_FACE);
   glBlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA);
   glDisable(GL_BLEND);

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

   glVertexAttrib3f(3, 0.0f, 0.0f, 0.0f);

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
      render_fill_transform(&transform, frame, pass, NULL);
      glUniformMatrix4fv(p->uniforms[GL_MESH_MVP], 1, GL_FALSE,
            transform.mvp.data);
      glUniform3fv(p->uniforms[GL_MESH_EYE_POS], 1, pass->eye_pos);
      gl_mesh_draw(p, frame, pass);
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
