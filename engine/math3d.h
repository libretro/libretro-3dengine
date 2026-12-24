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

#ifndef ENGINE_MATH3D_H__
#define ENGINE_MATH3D_H__

#include <gfx/math/vector_3.h>
#include <gfx/math/matrix_4x4.h>

/* What the engine needs past libretro-common's vector and matrix macros.
 * Matrices are column-major with OpenGL clip space, angles in degrees.
 * out may be one of the inputs. */

void m3d_set(vec3_t out, float x, float y, float z);
void m3d_normalize(vec3_t v);

void m3d_mul(math_matrix_4x4 *out,
      const math_matrix_4x4 *a, const math_matrix_4x4 *b);
void m3d_translation(math_matrix_4x4 *out, float x, float y, float z);
void m3d_scaling(math_matrix_4x4 *out, float x, float y, float z);
void m3d_rotation_x(math_matrix_4x4 *out, float degrees);
void m3d_rotation_y(math_matrix_4x4 *out, float degrees);

void m3d_perspective(math_matrix_4x4 *out, float fovy, float aspect,
      float znear, float zfar);
void m3d_frustum(math_matrix_4x4 *out, float left, float right,
      float bottom, float top, float znear, float zfar);
void m3d_look_at(math_matrix_4x4 *out, const vec3_t eye,
      const vec3_t center, const vec3_t up);

/* The inverse of a rotation and translation, nothing else. */
void m3d_invert_rigid(math_matrix_4x4 *out, const math_matrix_4x4 *m);

/* The upper 3x3 of m times v. */
void m3d_rotate(vec3_t out, const math_matrix_4x4 *m, const vec3_t v);

#endif
