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

#include "texture.h"

#include <string.h>

#include <streams/image_texture_file.h>

struct texture_rows
{
   struct image_row_sink_context context; /* first: the loader casts */
   struct texture_sink *sink;
   uint8_t *last;    /* the row of memory the file's top row goes to */
   size_t pitch;
   size_t row_bytes;
   unsigned height;
};

/* The fourth byte is alpha either way around. */
static bool texture_row_opaque(const uint8_t *px, size_t bytes)
{
   size_t i;
   uint8_t alpha = 255;
   for (i = 3; i < bytes; i += 4)
      alpha &= px[i];
   return alpha == 255;
}

/* By its blocks. "No" where finding out takes decoding them. */
static bool texture_bc_opaque(const struct texture_compressed *bc)
{
   size_t i;
   unsigned j;
   const uint8_t *block = (const uint8_t*)bc->mips[0].data;
   size_t size          = bc->mips[0].size;

   switch (bc->format)
   {
      case TEXTURE_GPU_FORMAT_BC1:
         /* With the colors this way around the fourth is transparent. */
         for (i = 0; i + 8 <= size; i += 8, block += 8)
         {
            if ((block[0] | (block[1] << 8)) > (block[2] | (block[3] << 8)))
               continue;
            for (j = 4; j < 8; j++)
               if (block[j] & (block[j] >> 1) & 0x55)
                  return false;
         }
         return true;
      case TEXTURE_GPU_FORMAT_BC2:
         for (i = 0; i + 16 <= size; i += 16, block += 16)
            for (j = 0; j < 8; j++)
               if (block[j] != 255)
                  return false;
         return true;
      case TEXTURE_GPU_FORMAT_BC3:
         /* The first two are alpha values, and then which one each pixel
          * has: 0 the first. */
         for (i = 0; i + 16 <= size; i += 16, block += 16)
         {
            if (block[0] != 255)
               return false;
            for (j = 2; block[1] != 255 && j < 8; j++)
               if (block[j])
                  return false;
            /* Of equal ones 6 is always zero. */
            if (block[1] == 255)
            {
               uint32_t lo = block[2] | (block[3] << 8)
                  | ((uint32_t)block[4] << 16);
               uint32_t hi = block[5] | (block[6] << 8)
                  | ((uint32_t)block[7] << 16);
               for (j = 0; j < 8; j++, lo >>= 3, hi >>= 3)
                  if ((lo & 7) == 6 || (hi & 7) == 6)
                     return false;
            }
         }
         return true;
      case TEXTURE_GPU_FORMAT_BC4:
      case TEXTURE_GPU_FORMAT_BC5:
      case TEXTURE_GPU_FORMAT_BC6H_UF:
      case TEXTURE_GPU_FORMAT_BC6H_SF:
         return true;
      default:
         break;
   }
   return false;
}

static void *texture_rows_begin(void *user, unsigned width, unsigned height)
{
   uint8_t *dst;
   struct texture_rows *rows = (struct texture_rows*)user;

   if (!(dst = rows->sink->begin(rows->sink->userdata, width, height,
               &rows->pitch)))
      return NULL;
   /* OpenGL's origin, which texture coordinates in the files go by, is
    * at the bottom left. */
   rows->last      = dst + (size_t)(height - 1) * rows->pitch;
   rows->row_bytes = (size_t)width * 4;
   rows->height    = height;
   return rows;
}

static void texture_rows_put(void *state, unsigned y, const uint8_t *px)
{
   struct texture_rows *rows = (struct texture_rows*)state;
   memcpy(rows->last - (size_t)y * rows->pitch, px, rows->row_bytes);
   if (!rows->sink->translucent)
      rows->sink->translucent = !texture_row_opaque(px, rows->row_bytes);
}

static bool texture_rows_finish(void *state, uint32_t **pixels,
      unsigned *width, unsigned *height)
{
   struct texture_rows *rows = (struct texture_rows*)state;
   *pixels = NULL;
   *width  = (unsigned)(rows->row_bytes / 4);
   *height = rows->height;
   return true;
}

static void texture_rows_release(void *state)
{
   (void)state;
}

/* DDS files are stored the way they are sampled, first row first. */
static bool texture_copy(const struct texture_image *img,
      struct texture_sink *sink, bool flip)
{
   unsigned y;
   size_t pitch;
   size_t row_bytes   = (size_t)img->width * 4;
   const uint8_t *src = (const uint8_t*)img->pixels;
   uint8_t *dst       = sink->begin(sink->userdata,
         img->width, img->height, &pitch);

   if (!dst)
      return false;
   for (y = 0; y < img->height; y++)
   {
      memcpy(dst + (size_t)(flip ? img->height - 1 - y : y) * pitch,
            src + y * row_bytes, row_bytes);
      if (!sink->translucent)
         sink->translucent = !texture_row_opaque(src + y * row_bytes,
               row_bytes);
   }
   return true;
}

enum texture_result texture_load(const char *path,
      struct texture_sink *sink, struct texture_image *img)
{
   bool copied;
   struct texture_rows rows;
   image_texture_request_t req;

   memset(img, 0, sizeof(*img));
   memset(&req, 0, sizeof(req));
   memset(&rows, 0, sizeof(rows));

   req.rgba                   = sink->rgba;
   req.want_compressed        = sink->want_compressed;
   rows.sink                  = sink;
   sink->translucent          = false;
   rows.context.begin_context = texture_rows_begin;
   rows.context.user          = &rows;
   rows.context.sink.put      = texture_rows_put;
   rows.context.sink.finish   = texture_rows_finish;
   rows.context.sink.release  = texture_rows_release;

   /* A JPEG that is to be turned by its EXIF orientation cannot be given
    * away a row at a time: the loader refuses it once it has the rows. */
   if (!image_texture_load_request_sink(img, path, &req, 1,
            &rows.context.sink))
   {
      if (!rows.last || !image_texture_load_request(img, path, &req,
               NULL, NULL))
         return TEXTURE_FAILED;
      rows.last         = NULL;
      sink->translucent = false;
   }
   if (img->compressed)
   {
      if (!sink->mipmap || img->compressed->num_mips > 1)
      {
         sink->translucent = !texture_bc_opaque(img->compressed);
         return TEXTURE_COMPRESSED;
      }
      return texture_decompress(img, sink) ? TEXTURE_PIXELS : TEXTURE_FAILED;
   }
   if (rows.last)
      return TEXTURE_PIXELS;
   if (!img->pixels)
      return TEXTURE_FAILED;

   copied = texture_copy(img, sink,
         image_texture_get_type(path) != IMAGE_TYPE_DDS);
   image_texture_free(img);
   return copied ? TEXTURE_PIXELS : TEXTURE_FAILED;
}

bool texture_decompress(struct texture_image *img,
      struct texture_sink *sink)
{
   bool ret;
   sink->translucent  = false;
   img->supports_rgba = sink->rgba;
   ret = image_texture_realize_rgba(img) && texture_copy(img, sink, false);
   image_texture_free(img);
   return ret;
}

unsigned texture_mip_count(unsigned width, unsigned height)
{
   unsigned levels = 1;
   unsigned size   = width > height ? width : height;
   while (size > 1)
   {
      size >>= 1;
      levels++;
   }
   return levels;
}
