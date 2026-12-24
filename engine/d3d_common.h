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

#ifndef ENGINE_D3D_COMMON_H__
#define ENGINE_D3D_COMMON_H__

/* What the Direct3D renderers share. All use the C interfaces. */

#define D3D_RELEASE(object) \
   do \
   { \
      if (object) \
         (object)->lpVtbl->Release(object); \
      (object) = NULL; \
   } while (0)

/* The most sync indices a frontend can have, the bits of its mask */
#define D3D_MAX_SLOTS 32

#endif
