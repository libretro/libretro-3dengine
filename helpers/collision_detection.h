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

#ifndef COLLISION_DETECTION_H__
#define COLLISION_DETECTION_H__

#include <stddef.h>
#include <boolean.h>
#include <gfx/math/vector_3.h>

/* Room for this many triangles in place of whatever was there, so that
 * pushing them allocates nothing. */
bool coll_triangles_reserve(size_t count);
void coll_triangles_push(const vec3_t a, const vec3_t b, const vec3_t c,
      const vec3_t player_size);
/* After the last one: makes finding those near the player quick. Works
 * without, too. */
void coll_triangles_finish(void);
void coll_triangles_free(void);

/* Positions and velocities are in units of the player's size. */
void coll_wall_hug_detection(vec3_t player_pos);
void coll_detection(vec3_t player_pos, vec3_t velocity);

#endif
