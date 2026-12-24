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

#include <math.h>
#include "math3d.h"

static void render_vec4(float *out, const float *v)
{
   out[0] = v[0];
   out[1] = v[1];
   out[2] = v[2];
   out[3] = 0.0f;
}

void render_fill_transform(struct render_transform *out,
      const struct render_frame *frame, const struct render_pass *pass,
      const math_matrix_4x4 *clip)
{
   math_matrix_4x4 vp = pass->proj;
   if (clip)
      m3d_mul(&vp, clip, &vp);
   m3d_mul(&vp, &vp, &pass->view);
   m3d_mul(&vp, &vp, &frame->model);
   out->model = frame->model;
   out->mvp   = vp;
}

void render_fill_lighting(struct render_lighting *out,
      const struct render_frame *frame, const struct render_pass *pass)
{
   render_vec4(out->light,   frame->light);
   render_vec4(out->ambient, frame->ambient);
   render_vec4(out->eye,     pass->eye_pos);
}

void render_fill_material(struct render_material *out,
      const struct obj_material *material)
{
   render_vec4(out->ambient,  material->ambient);
   render_vec4(out->diffuse,  material->diffuse);
   render_vec4(out->specular, material->specular);
   out->params[0] = material->specular_power;
   out->params[1] = material->alpha_mod;
   out->params[2] = 0.0f;
   out->params[3] = 0.0f;
}

bool render_get_draw(const struct render_pass *pass, unsigned index,
      unsigned num_parts, struct render_draw *draw)
{
   if (pass->draws)
   {
      if (index >= pass->num_draws)
         return false;
      *draw       = pass->draws[index];
   }
   else
   {
      draw->part  = index;
      draw->first = 0;
      draw->count = 0;
   }
   return draw->part < num_parts;
}

void render_fill_frustum(struct render_frustum *out,
      const struct render_frame *frame, const struct render_pass *pass)
{
   unsigned plane, i;
   math_matrix_4x4 clip;

   m3d_mul(&clip, &pass->view, &frame->model);
   m3d_mul(&clip, &pass->proj, &clip);
   for (plane = 0; plane < 6; plane++)
   {
      float side = (plane & 1) ? -1.0f : 1.0f;
      for (i = 0; i < 4; i++)
         out->planes[plane][i] = MAT_ELEM_4X4(clip, 3, i)
            + side * MAT_ELEM_4X4(clip, plane / 2, i);
   }
}

/* It is when all of it is on the wrong side of one of the planes. */
bool render_box_hidden(const struct render_frustum *frustum,
      const vec3_t center, const vec3_t half)
{
   unsigned i;

   for (i = 0; i < 6; i++)
   {
      const float *plane = frustum->planes[i];
      float x            = plane[0] * center[0];
      float y            = plane[1] * center[1];
      float z            = plane[2] * center[2];
      float reach        = (float)fabs(plane[0]) * half[0]
                         + (float)fabs(plane[1]) * half[1]
                         + (float)fabs(plane[2]) * half[2];
      float distance     = x + y + z + plane[3] + reach;

      /* Not by less than what rounding can do */
      if (     distance < 0.0f
            && distance < -0.00001f * ((float)fabs(x) + (float)fabs(y)
               + (float)fabs(z) + (float)fabs(plane[3]) + reach))
         return true;
   }
   return false;
}

void render_pick_textures(const struct obj_scene *scene,
      const struct obj_part *part, const bool *loaded,
      unsigned *diffuse, unsigned *ambient)
{
   int d    = part->material.diffuse_map;
   int a    = part->material.ambient_map;
   *diffuse = d >= 0 && loaded[d] ? (unsigned)d : scene->num_textures;
   *ambient = a >= 0 && loaded[a] ? (unsigned)a : *diffuse;
}
