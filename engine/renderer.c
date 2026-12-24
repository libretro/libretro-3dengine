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

void render_pick_textures(const struct obj_scene *scene,
      const struct obj_part *part, const bool *loaded,
      unsigned *diffuse, unsigned *ambient)
{
   int d    = part->material.diffuse_map;
   int a    = part->material.ambient_map;
   *diffuse = d >= 0 && loaded[d] ? (unsigned)d : scene->num_textures;
   *ambient = a >= 0 && loaded[a] ? (unsigned)a : *diffuse;
}
