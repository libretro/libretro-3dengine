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

#include "collision_detection.h"

#include <math.h>
#include <stdlib.h>

#include "../engine/math3d.h"

struct coll_triangle
{
   vec3_t a, b, c;
   vec3_t normal;
   float n0;
};

static struct coll_triangle *coll_triangles;
static size_t coll_num_triangles;
static size_t coll_max_triangles;

/* out = v + scale * dir */
#define COLL_MADD(out, v, scale, dir) \
   out[0] = v[0] + (scale) * dir[0]; \
   out[1] = v[1] + (scale) * dir[1]; \
   out[2] = v[2] + (scale) * dir[2]

#define COLL_SUB(out, u, v) \
   out[0] = u[0] - v[0]; \
   out[1] = u[1] - v[1]; \
   out[2] = u[2] - v[2]

/* Probably not the most efficient way to do collision handling ... :) */
static bool coll_inside_triangle(const struct coll_triangle *tri,
      const vec3_t pos)
{
   vec3_t ab, ac, ap, bp, bc, n;

   COLL_SUB(ab, tri->b, tri->a);
   COLL_SUB(ac, tri->c, tri->a);
   COLL_SUB(ap, pos, tri->a);
   COLL_SUB(bp, pos, tri->b);
   COLL_SUB(bc, tri->c, tri->b);

   /* The stored normal points inward. */
   vec3_cross(n, ab, ap);
   if (vec3_dot(n, tri->normal) > 0.0f)
      return false;
   vec3_cross(n, ap, ac);
   if (vec3_dot(n, tri->normal) > 0.0f)
      return false;
   vec3_cross(n, bc, bp);
   if (vec3_dot(n, tri->normal) > 0.0f)
      return false;
   return true;
}

#define COLL_TWIDDLE_FACTOR (-0.5f)

/* Past 1.0, the end of the frame, so that taking the earliest hit needs
 * no special case. */
#define COLL_NO_HIT 10.0f

/* Here be dragons. 2-3 pages of mathematical derivations. */

/* The earlier root of A t^2 + B t + C that is not too far in the past. */
static float coll_solve(float A, float B, float C)
{
   float d_sqrt, sol0, sol1;
   float d = B * B - 4.0f * A * C;

   if (d < 0.0f)
      return COLL_NO_HIT;

   d_sqrt = (float)sqrt(d);
   sol0   = (-B + d_sqrt) / (2.0f * A);
   sol1   = (-B - d_sqrt) / (2.0f * A);

   if (sol0 >= COLL_TWIDDLE_FACTOR && sol1 >= COLL_TWIDDLE_FACTOR)
      return sol1 < sol0 ? sol1 : sol0;
   if (sol0 >= COLL_TWIDDLE_FACTOR && sol1 < COLL_TWIDDLE_FACTOR)
      return sol0;
   if (sol0 < COLL_TWIDDLE_FACTOR && sol1 >= COLL_TWIDDLE_FACTOR)
      return sol1;
   return COLL_NO_HIT;
}

static float coll_point_crash_time(const vec3_t pos, const vec3_t v,
      const vec3_t edge)
{
   vec3_t l;
   COLL_SUB(l, pos, edge);
   return coll_solve(vec3_dot(v, v), 2 * vec3_dot(l, v),
         vec3_dot(l, l) - 1);
}

static float coll_line_crash_time(const vec3_t pos, const vec3_t v,
      const vec3_t a, const vec3_t b, vec3_t crash_pos)
{
   vec3_t ab, d, V, W, hit;
   float ab_sqr, T, S, solution, k;

   COLL_SUB(ab, b, a);
   COLL_SUB(d, pos, a);
   ab_sqr   = vec3_dot(ab, ab);
   T        = vec3_dot(ab, v) / ab_sqr;
   S        = vec3_dot(ab, d) / ab_sqr;
   COLL_MADD(V, v, -T, ab);
   COLL_MADD(W, d, -S, ab);

   solution = coll_solve(vec3_dot(V, V), 2.0f * vec3_dot(V, W),
         vec3_dot(W, W) - 1.0f);
   if (solution == COLL_NO_HIT)
      return COLL_NO_HIT;

   /* Check if solution hits the actual line ... */
   COLL_MADD(hit, d, solution, v);
   k = vec3_dot(ab, hit) / ab_sqr;
   if (k >= 0.0f && k <= 1.0f)
   {
      COLL_MADD(crash_pos, a, k, ab);
      return solution;
   }
   return COLL_NO_HIT;
}
/* End dragons */

void coll_wall_hug_detection(vec3_t player_pos)
{
   size_t i;
   float min_dist                      = 1.0f;
   const struct coll_triangle *closest = NULL;

   for (i = 0; i < coll_num_triangles; i++)
   {
      const struct coll_triangle *tri = &coll_triangles[i];
      float plane_dist = tri->n0 - vec3_dot(player_pos, tri->normal);

      /* Might be hugging too close. */
      if (plane_dist >= -0.01f && plane_dist < min_dist)
      {
         vec3_t projected;
         COLL_MADD(projected, player_pos, plane_dist, tri->normal);
         if (coll_inside_triangle(tri, projected))
         {
            min_dist = plane_dist;
            closest  = tri;
         }
      }
   }

   if (closest)
   {
      /* Push player out. */
      COLL_MADD(player_pos, player_pos, min_dist - 1.0f, closest->normal);
   }
}

void coll_detection(vec3_t player_pos, vec3_t velocity)
{
   size_t i;
   vec3_t crash_point;
   float min_time                      = 1.0f;
   bool crash                          = false;
   const struct coll_triangle *closest = NULL;

   if (velocity[0] == 0.0f && velocity[1] == 0.0f && velocity[2] == 0.0f)
      return;

   m3d_set(crash_point, 0.0f, 0.0f, 0.0f);

   for (i = 0; i < coll_num_triangles; i++)
   {
      const struct coll_triangle *tri = &coll_triangles[i];
      float plane_dist      = tri->n0 - vec3_dot(player_pos, tri->normal);
      float towards_plane_v = vec3_dot(velocity, tri->normal);
      float ticks_to_hit;

      /* Only what we're moving towards. */
      if (!(towards_plane_v > 0.00001f))
         continue;

      ticks_to_hit = (plane_dist - 1.0f) / towards_plane_v;

      /* We'll hit the plane in this frame. */
      if (ticks_to_hit >= 0.0f && ticks_to_hit < min_time)
      {
         vec3_t projected;
         projected[0] = (player_pos[0] + tri->normal[0]) + ticks_to_hit * velocity[0];
         projected[1] = (player_pos[1] + tri->normal[1]) + ticks_to_hit * velocity[1];
         projected[2] = (player_pos[2] + tri->normal[2]) + ticks_to_hit * velocity[2];

         if (coll_inside_triangle(tri, projected))
         {
            min_time = ticks_to_hit;
            closest  = tri;
            crash    = false;
         }
      }
      /* Can potentially hit vertex ... */
      else if (plane_dist >= 0.0f && plane_dist < 1.0f + towards_plane_v)
      {
         unsigned j;
         const float *corner[3];
         const float *hit = NULL;
         float hit_time   = COLL_NO_HIT;
         vec3_t line_pos[3];

         corner[0] = tri->a;
         corner[1] = tri->b;
         corner[2] = tri->c;

         /* Check how we can hit the triangle: its corners, then its
          * edges ab, ac and bc. */
         for (j = 0; j < 3; j++)
         {
            float t = coll_point_crash_time(player_pos, velocity, corner[j]);
            if (t < hit_time)
            {
               hit      = corner[j];
               hit_time = t;
            }
         }
         for (j = 0; j < 3; j++)
         {
            float t = coll_line_crash_time(player_pos, velocity,
                  corner[j == 2 ? 1 : 0], corner[j == 0 ? 1 : 2],
                  line_pos[j]);
            if (t < hit_time)
            {
               hit      = line_pos[j];
               hit_time = t;
            }
         }

         if (hit && hit_time < min_time)
         {
            min_time = hit_time;
            closest  = tri;
            crash    = true;
            vec3_copy(crash_point, hit);
         }
      }
   }

   if (closest)
   {
      vec3_t normal;
      float k;

      /* Move player to the wall, or fully to the crash point: that
       * avoids possible numerical inaccuracies. */
      COLL_MADD(player_pos, player_pos, min_time, velocity);

      if (crash)
      {
         COLL_SUB(normal, crash_point, player_pos);
         k = vec3_dot(velocity, normal) / vec3_dot(normal, normal);
      }
      else
      {
         vec3_copy(normal, closest->normal);
         k = vec3_dot(velocity, normal);
      }

      /* Make velocity vector parallel with plane, less the time used up
       * moving to it. */
      COLL_MADD(velocity, velocity, -k, normal);
      vec3_scale(velocity, (1.0f - min_time));
   }
}

bool coll_triangles_reserve(size_t count)
{
   coll_num_triangles = 0;
   if (count > coll_max_triangles)
   {
      free(coll_triangles);
      coll_max_triangles = 0;
      coll_triangles     = (struct coll_triangle*)
         malloc(count * sizeof(*coll_triangles));
      if (!coll_triangles)
         return false;
      coll_max_triangles = count;
   }
   return true;
}

void coll_triangles_push(const vec3_t a, const vec3_t b, const vec3_t c,
      const vec3_t player_size)
{
   unsigned i;
   vec3_t ab, ac;
   struct coll_triangle *tri;

   if (coll_num_triangles >= coll_max_triangles)
      return;
   tri = &coll_triangles[coll_num_triangles++];

   for (i = 0; i < 3; i++)
   {
      tri->a[i] = a[i] / player_size[i];
      tri->b[i] = b[i] / player_size[i];
      tri->c[i] = c[i] / player_size[i];
   }

   /* Make normals point inward. Makes for simpler computation. */
   COLL_SUB(ab, tri->b, tri->a);
   COLL_SUB(ac, tri->c, tri->a);
   vec3_cross(tri->normal, ab, ac);
   vec3_normalize(tri->normal);
   vec3_scale(tri->normal, -1.0f);

   /* Plane constant */
   tri->n0 = vec3_dot(tri->normal, tri->a);
}

void coll_triangles_free(void)
{
   free(coll_triangles);
   coll_triangles     = NULL;
   coll_num_triangles = 0;
   coll_max_triangles = 0;
}
