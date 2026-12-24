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

#ifndef VR_SUPPORT_H__
#define VR_SUPPORT_H__

#include <math.h>
#include <string.h>

#include <boolean.h>
#include <libretro.h>
#include <retro_inline.h>

#include "engine/math3d.h"

static INLINE void vr_frame_defaults(struct retro_vr_frame_state *fs)
{
   unsigned i, j;
   memset(fs, 0, sizeof(*fs));
   for (i = 0; i < 2; i++)
   {
      fs->eyes[i].orientation[3] = 1.0f;
      for (j = 0; j < 4; j++)
         fs->eyes[i].fov_tan[j] = 1.0f;
   }
}

/* Eye -> tracking space transform. View matrix is the inverse of this
 * (after applying the rig transform). */
static INLINE void vr_eye_pose_matrix(math_matrix_4x4 *m,
      const struct retro_vr_eye_state *e)
{
   float x   = e->orientation[0];
   float y   = e->orientation[1];
   float z   = e->orientation[2];
   float w   = e->orientation[3];
   float len = (float)sqrt(x * x + y * y + z * z + w * w);

   if (len > 0.0f)
   {
      x /= len;
      y /= len;
      z /= len;
      w /= len;
   }
   else
      w = 1.0f;

   matrix_4x4_translate(*m, e->position[0], e->position[1], e->position[2]);
   MAT_ELEM_4X4(*m, 0, 0) = 1.0f - 2.0f * (y * y + z * z);
   MAT_ELEM_4X4(*m, 1, 0) = 2.0f * (x * y + w * z);
   MAT_ELEM_4X4(*m, 2, 0) = 2.0f * (x * z - w * y);
   MAT_ELEM_4X4(*m, 0, 1) = 2.0f * (x * y - w * z);
   MAT_ELEM_4X4(*m, 1, 1) = 1.0f - 2.0f * (x * x + z * z);
   MAT_ELEM_4X4(*m, 2, 1) = 2.0f * (y * z + w * x);
   MAT_ELEM_4X4(*m, 0, 2) = 2.0f * (x * z + w * y);
   MAT_ELEM_4X4(*m, 1, 2) = 2.0f * (y * z - w * x);
   MAT_ELEM_4X4(*m, 2, 2) = 1.0f - 2.0f * (x * x + y * y);
}

/* Asymmetric frustum from the four tangents. fabs() so it works whether
 * the frontend reports magnitudes or OpenXR-style signed angles
 * (left/down negative). */
static INLINE void vr_projection(math_matrix_4x4 *m, const float t[4],
      float znear, float zfar)
{
   float l = (float)fabs(t[0]) * znear;
   float r = (float)fabs(t[1]) * znear;
   float u = (float)fabs(t[2]) * znear;
   float d = (float)fabs(t[3]) * znear;
   m3d_frustum(m, -l, r, -d, u, znear, zfar);
}

/* Unit vector, in tracking space, of where the head is facing, flattened
 * onto the ground plane. Averages both eyes (some HMDs cant their
 * displays). */
static INLINE void vr_head_forward_xz(vec3_t out,
      const struct retro_vr_frame_state *fs)
{
   unsigned i;

   m3d_set(out, 0.0f, 0.0f, 0.0f);
   for (i = 0; i < 2; i++)
   {
      math_matrix_4x4 m;
      vr_eye_pose_matrix(&m, &fs->eyes[i]);
      out[0] -= MAT_ELEM_4X4(m, 0, 2);
      out[2] -= MAT_ELEM_4X4(m, 2, 2);
   }

   if (vec3_dot(out, out) < 0.001f * 0.001f) /* looking straight up/down */
      m3d_set(out, 0.0f, 0.0f, -1.0f);
   else
      vec3_normalize(out);
}

/* How long a lost headset is waited for before going flat. A video reinit
 * restarts the headset session, and leaving VR changes the geometry, which
 * reinits again. */
#define VR_HOLD_SECONDS 5

struct vr_hold
{
   bool     active;
   unsigned missing;   /* frames without HMD while active */
};

enum vr_hold_step
{
   VR_HOLD_FLAT = 0,
   VR_HOLD_ENTER,
   VR_HOLD_TRACK,
   VR_HOLD_WAIT,       /* active, HMD missing: repeat the last frame */
   VR_HOLD_LEAVE
};

static INLINE enum vr_hold_step vr_hold_update(struct vr_hold *h,
      bool want, bool hmd, unsigned limit)
{
   if (!h->active)
   {
      if (!want || !hmd)
         return VR_HOLD_FLAT;
      h->active  = true;
      h->missing = 0;
      return VR_HOLD_ENTER;
   }
   if (!want || (!hmd && ++h->missing >= limit))
   {
      h->active = false;
      return VR_HOLD_LEAVE;
   }
   if (hmd)
      h->missing = 0;
   return hmd ? VR_HOLD_TRACK : VR_HOLD_WAIT;
}

#endif
