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
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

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

/* ---- finding the triangles near the player ---------------------------
 * A tree of boxes over the triangles in the order of a space filling
 * curve. Each box of the first level holds COLL_FANOUT triangles and each
 * one above it as many boxes, so a level needs no more than its boxes. */

#define COLL_FANOUT     8
#define COLL_MAX_LEVELS 12

struct coll_box
{
   vec3_t box_min;
   vec3_t box_max;
};

struct coll_key
{
   uint32_t key_code;
   uint32_t key_index;
};

static struct
{
   void *tree_memory;
   struct coll_box *tree_levels[COLL_MAX_LEVELS];
   size_t tree_counts[COLL_MAX_LEVELS];
   uint32_t *tree_order;    /* triangles as the first level has them */
   uint32_t *tree_near;     /* a bit for each triangle found */
   size_t tree_near_first;  /* the words with some */
   size_t tree_near_end;
   unsigned tree_num_levels; /* 0: there is no tree */
} coll_tree;

static void coll_box_empty(struct coll_box *box)
{
   unsigned i;
   for (i = 0; i < 3; i++)
   {
      box->box_min[i] = 1e38f;
      box->box_max[i] = -1e38f;
   }
}

static void coll_box_add(struct coll_box *box, const vec3_t lo,
      const vec3_t hi)
{
   unsigned i;
   for (i = 0; i < 3; i++)
   {
      if (lo[i] < box->box_min[i])
         box->box_min[i] = lo[i];
      if (hi[i] > box->box_max[i])
         box->box_max[i] = hi[i];
   }
}

static bool coll_box_overlaps(const struct coll_box *a,
      const struct coll_box *b)
{
   return a->box_min[0] <= b->box_max[0] && a->box_max[0] >= b->box_min[0]
       && a->box_min[1] <= b->box_max[1] && a->box_max[1] >= b->box_min[1]
       && a->box_min[2] <= b->box_max[2] && a->box_max[2] >= b->box_min[2];
}

/* Two zero bits before each of the low ten */
static uint32_t coll_spread_bits(uint32_t v)
{
   v = (v | (v << 16)) & 0x030000ffu;
   v = (v | (v <<  8)) & 0x0300f00fu;
   v = (v | (v <<  4)) & 0x030c30c3u;
   v = (v | (v <<  2)) & 0x09249249u;
   return v;
}

static uint32_t coll_code(const struct coll_triangle *tri,
      const struct coll_box *all)
{
   unsigned i;
   uint32_t code = 0;

   for (i = 0; i < 3; i++)
   {
      float size = all->box_max[i] - all->box_min[i];
      float at   = (tri->a[i] + tri->b[i] + tri->c[i]) / 3.0f
         - all->box_min[i];
      at         = size > 0.0f ? at / size * 1023.0f : 0.0f;
      /* Not a number is neither. */
      if (at >= 1023.0f)
         code |= coll_spread_bits(1023) << i;
      else if (at > 0.0f)
         code |= coll_spread_bits((uint32_t)at) << i;
   }
   return code;
}

/* Three passes, so the result is in the other array. */
static void coll_sort(struct coll_key *keys, struct coll_key *sorted,
      size_t count)
{
   unsigned shift;
   size_t i;

   for (shift = 0; shift < 30; shift += 10)
   {
      size_t starts[1024];
      size_t sum            = 0;
      struct coll_key *swap = keys;

      memset(starts, 0, sizeof(starts));
      for (i = 0; i < count; i++)
         starts[(keys[i].key_code >> shift) & 1023]++;
      for (i = 0; i < 1024; i++)
      {
         size_t next = sum + starts[i];
         starts[i]   = sum;
         sum         = next;
      }
      for (i = 0; i < count; i++)
         sorted[starts[(keys[i].key_code >> shift) & 1023]++] = keys[i];
      keys   = sorted;
      sorted = swap;
   }
}

static void coll_tree_free(void)
{
   free(coll_tree.tree_memory);
   memset(&coll_tree, 0, sizeof(coll_tree));
}

void coll_triangles_finish(void)
{
   size_t i, words, count, boxes;
   unsigned level, levels;
   struct coll_box all;
   struct coll_box *box;
   struct coll_key *keys;

   coll_tree_free();
   /* As quick without */
   if (coll_num_triangles <= COLL_FANOUT * 2)
      return;

   words  = (coll_num_triangles + 31) / 32;
   levels = 0;
   boxes  = 0;
   count  = coll_num_triangles;
   do
   {
      count                           = (count + COLL_FANOUT - 1) / COLL_FANOUT;
      coll_tree.tree_counts[levels++] = count;
      boxes                          += count;
   } while (count > COLL_FANOUT && levels < COLL_MAX_LEVELS);

   coll_tree.tree_memory = malloc(boxes * sizeof(struct coll_box)
         + (coll_num_triangles + words) * sizeof(uint32_t));
   keys                  = (struct coll_key*)
      malloc(coll_num_triangles * 2 * sizeof(*keys));
   if (!coll_tree.tree_memory || !keys)
   {
      free(keys);
      coll_tree_free();
      return;
   }

   box = (struct coll_box*)coll_tree.tree_memory;
   for (level = 0; level < levels; level++)
   {
      coll_tree.tree_levels[level] = box;
      box                         += coll_tree.tree_counts[level];
   }
   coll_tree.tree_order = (uint32_t*)box;
   coll_tree.tree_near  = coll_tree.tree_order + coll_num_triangles;
   memset(coll_tree.tree_near, 0, words * sizeof(uint32_t));

   coll_box_empty(&all);
   for (i = 0; i < coll_num_triangles; i++)
   {
      const struct coll_triangle *tri = &coll_triangles[i];
      coll_box_add(&all, tri->a, tri->a);
      coll_box_add(&all, tri->b, tri->b);
      coll_box_add(&all, tri->c, tri->c);
   }
   for (i = 0; i < coll_num_triangles; i++)
   {
      keys[i].key_code  = coll_code(&coll_triangles[i], &all);
      keys[i].key_index = (uint32_t)i;
   }
   coll_sort(keys, keys + coll_num_triangles, coll_num_triangles);
   for (i = 0; i < coll_num_triangles; i++)
      coll_tree.tree_order[i] = keys[coll_num_triangles + i].key_index;
   free(keys);

   box = coll_tree.tree_levels[0];
   for (i = 0; i < coll_num_triangles; i++)
   {
      const struct coll_triangle *tri =
         &coll_triangles[coll_tree.tree_order[i]];
      if (i % COLL_FANOUT == 0)
         coll_box_empty(&box[i / COLL_FANOUT]);
      coll_box_add(&box[i / COLL_FANOUT], tri->a, tri->a);
      coll_box_add(&box[i / COLL_FANOUT], tri->b, tri->b);
      coll_box_add(&box[i / COLL_FANOUT], tri->c, tri->c);
   }
   for (level = 1; level < levels; level++)
   {
      const struct coll_box *below = coll_tree.tree_levels[level - 1];
      box                          = coll_tree.tree_levels[level];
      for (i = 0; i < coll_tree.tree_counts[level - 1]; i++)
      {
         if (i % COLL_FANOUT == 0)
            coll_box_empty(&box[i / COLL_FANOUT]);
         coll_box_add(&box[i / COLL_FANOUT], below[i].box_min,
               below[i].box_max);
      }
   }
   coll_tree.tree_num_levels = levels;
}

/* first and end are of the boxes of a level. */
static void coll_tree_find(const struct coll_box *area, unsigned level,
      size_t first, size_t end)
{
   size_t i, j;

   for (i = first; i < end; i++)
   {
      size_t below     = i * COLL_FANOUT;
      size_t below_end = below + COLL_FANOUT;
      size_t limit     = level ? coll_tree.tree_counts[level - 1]
         : coll_num_triangles;

      if (!coll_box_overlaps(&coll_tree.tree_levels[level][i], area))
         continue;
      if (below_end > limit)
         below_end = limit;
      if (level)
      {
         coll_tree_find(area, level - 1, below, below_end);
         continue;
      }
      for (j = below; j < below_end; j++)
      {
         uint32_t index = coll_tree.tree_order[j];
         size_t word    = index / 32;
         coll_tree.tree_near[word] |= (uint32_t)1 << (index % 32);
         if (word < coll_tree.tree_near_first)
            coll_tree.tree_near_first = word;
         if (word >= coll_tree.tree_near_end)
            coll_tree.tree_near_end   = word + 1;
      }
   }
}

/* Finds what a player who moves from pos by from to until times velocity
 * can touch. coll_next() then returns them in the order they were pushed:
 * which of two at the same distance counts depends on that. */
static void coll_find(const vec3_t pos, const vec3_t velocity, float from,
      float until)
{
   unsigned i;
   struct coll_box area;

   if (!coll_tree.tree_num_levels)
      return;

   for (i = 0; i < 3; i++)
   {
      float a         = pos[i] + from  * velocity[i];
      float b         = pos[i] + until * velocity[i];
      /* The player's radius is 1. The rest is for rounding. */
      float margin    = 1.25f + 0.001f * (float)fabs(pos[i]);
      area.box_min[i] = (a < b ? a : b) - margin;
      area.box_max[i] = (a < b ? b : a) + margin;
   }

   i = coll_tree.tree_num_levels - 1;
   coll_tree.tree_near_first = (coll_num_triangles + 31) / 32;
   coll_tree.tree_near_end   = 0;
   coll_tree_find(&area, i, 0, coll_tree.tree_counts[i]);
}

/* index is 0 at first, then where the last call left it. NULL at the end,
 * which has to be reached. */
static const struct coll_triangle *coll_next(size_t *index)
{
   if (!coll_tree.tree_num_levels)
      return *index < coll_num_triangles
         ? &coll_triangles[(*index)++] : NULL;

   for (; coll_tree.tree_near_first < coll_tree.tree_near_end;
         coll_tree.tree_near_first++, *index = 0)
   {
      uint32_t *word = &coll_tree.tree_near[coll_tree.tree_near_first];
      for (; *word; (*index)++)
      {
         uint32_t bit = (uint32_t)1 << *index;
         if (*word & bit)
         {
            *word &= ~bit;
            return &coll_triangles[coll_tree.tree_near_first * 32
               + (*index)++];
         }
      }
   }
   return NULL;
}

/* ---- what they do to the player -------------------------------------- */

/* out = v + scale * dir */
#define COLL_MADD(out, v, scale, dir) \
   out[0] = v[0] + (scale) * dir[0]; \
   out[1] = v[1] + (scale) * dir[1]; \
   out[2] = v[2] + (scale) * dir[2]

#define COLL_SUB(out, u, v) \
   out[0] = u[0] - v[0]; \
   out[1] = u[1] - v[1]; \
   out[2] = u[2] - v[2]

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
   static const vec3_t still           = { 0.0f, 0.0f, 0.0f };
   size_t i                            = 0;
   float min_dist                      = 1.0f;
   const struct coll_triangle *tri;
   const struct coll_triangle *closest = NULL;

   coll_find(player_pos, still, 0.0f, 0.0f);
   while ((tri = coll_next(&i)))
   {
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
   size_t i                            = 0;
   vec3_t crash_point;
   const struct coll_triangle *tri;
   float min_time                      = 1.0f;
   bool crash                          = false;
   const struct coll_triangle *closest = NULL;

   if (velocity[0] == 0.0f && velocity[1] == 0.0f && velocity[2] == 0.0f)
      return;

   m3d_set(crash_point, 0.0f, 0.0f, 0.0f);

   coll_find(player_pos, velocity, COLL_TWIDDLE_FACTOR, 1.0f);
   while ((tri = coll_next(&i)))
   {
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
   coll_tree_free();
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
   coll_tree_free();
   free(coll_triangles);
   coll_triangles     = NULL;
   coll_num_triangles = 0;
   coll_max_triangles = 0;
}
