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

#include "math3d.h"

#include <string.h>

void m3d_set(vec3_t out, float x, float y, float z)
{
   out[0] = x;
   out[1] = y;
   out[2] = z;
}

void m3d_mul(math_matrix_4x4 *out,
      const math_matrix_4x4 *a, const math_matrix_4x4 *b)
{
   math_matrix_4x4 r;
   matrix_4x4_multiply(r, *a, *b);
   *out = r;
}

void m3d_rotation_x(math_matrix_4x4 *out, float degrees)
{
   matrix_4x4_rotate_x(*out, M3D_RADIANS(degrees));
}

void m3d_rotation_y(math_matrix_4x4 *out, float degrees)
{
   /* libretro-common turns the other way around this axis. */
   matrix_4x4_rotate_y(*out, -M3D_RADIANS(degrees));
}

void m3d_frustum(math_matrix_4x4 *out, float left, float right,
      float bottom, float top, float znear, float zfar)
{
   memset(out, 0, sizeof(*out));
   MAT_ELEM_4X4(*out, 0, 0) = (2.0f * znear) / (right - left);
   MAT_ELEM_4X4(*out, 1, 1) = (2.0f * znear) / (top - bottom);
   MAT_ELEM_4X4(*out, 0, 2) = (right + left) / (right - left);
   MAT_ELEM_4X4(*out, 1, 2) = (top + bottom) / (top - bottom);
   MAT_ELEM_4X4(*out, 2, 2) = -(zfar + znear) / (zfar - znear);
   MAT_ELEM_4X4(*out, 3, 2) = -1.0f;
   MAT_ELEM_4X4(*out, 2, 3) = -(2.0f * zfar * znear) / (zfar - znear);
}

void m3d_invert_rigid(math_matrix_4x4 *out, const math_matrix_4x4 *m)
{
   unsigned i, j;
   math_matrix_4x4 r;

   matrix_4x4_identity(r);
   for (i = 0; i < 3; i++)
   {
      float t = 0.0f;
      for (j = 0; j < 3; j++)
      {
         MAT_ELEM_4X4(r, i, j) = MAT_ELEM_4X4(*m, j, i);
         t += MAT_ELEM_4X4(*m, j, i) * MAT_ELEM_4X4(*m, j, 3);
      }
      MAT_ELEM_4X4(r, i, 3) = -t;
   }
   *out = r;
}

void m3d_rotate(vec3_t out, const math_matrix_4x4 *m, const vec3_t v)
{
   float x = v[0];
   float y = v[1];
   float z = v[2];
   unsigned i;
   for (i = 0; i < 3; i++)
      out[i] = MAT_ELEM_4X4(*m, i, 0) * x
             + MAT_ELEM_4X4(*m, i, 1) * y
             + MAT_ELEM_4X4(*m, i, 2) * z;
}
