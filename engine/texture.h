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

#ifndef ENGINE_TEXTURE_H__
#define ENGINE_TEXTURE_H__

#include <stddef.h>
#include <stdint.h>
#include <boolean.h>
#include <formats/image.h>

/* Where a decoded image goes. The decoder writes its rows there as it
 * makes them, so that a renderer lending its upload memory gets the
 * image without a copy of it ever existing elsewhere.
 *
 * begin is told the size and returns the memory for it, 4 bytes a pixel
 * and *pitch bytes a row, or NULL. It may be called again, and then the
 * last call is the one that counts, and may have been called when
 * texture_load() fails. The memory is written only, never read. */
struct texture_sink
{
   uint8_t *(*begin)(void *userdata, unsigned width, unsigned height,
         size_t *pitch);
   void *userdata;
   bool rgba;            /* R,G,B,A in memory, otherwise B,G,R,A */
   bool mipmap;          /* the renderer wants mips and makes them */
   bool want_compressed; /* it can sample BCn: a file with mips of its
                          * own then comes as TEXTURE_COMPRESSED */
   bool translucent;     /* set by texture_load(): not all of the image is
                          * opaque */
};

enum texture_result
{
   TEXTURE_FAILED = 0,
   TEXTURE_PIXELS,       /* in the sink, bottom row first */
   TEXTURE_COMPRESSED    /* img->compressed holds the file's own BCn
                          * mips, in place; image_texture_free() it */
};

enum texture_result texture_load(const char *path,
      struct texture_sink *sink, struct texture_image *img);

/* A BCn image after all, for a renderer that turns out not to take its
 * format: decodes it into the sink and frees it. */
bool texture_decompress(struct texture_image *img,
      struct texture_sink *sink);

/* Levels down to 1x1. */
unsigned texture_mip_count(unsigned width, unsigned height);

#endif
