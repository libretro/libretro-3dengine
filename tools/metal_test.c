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

/* Draws the example files with the Metal renderer, on the Mac's own Metal,
 * and compares each frame with what the other renderers draw. This is what
 * shows that Metal takes the AIR of gen_air.py, which no Apple tool made.
 *
 *    make
 *    cc -Ilibretro-common/include tools/metal_test.c -o metal_test \
 *       -framework Metal -framework Foundation -lobjc
 *    MTL_DEBUG_LAYER=1 ./metal_test ./3dengine_libretro.dylib assets
 *
 * Every frame is written to metal_test_N.ppm. With --print after the
 * arguments the averages compared with are printed instead, for after a
 * change to what is drawn. Exits with 77 if there is no Metal device. */

#include <dlfcn.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <objc/message.h>
#include <objc/runtime.h>

#include <libretro.h>
#include <libretro_metal.h>

#include "metal_test_frames.h"

#define SYNC_INDICES   3
#define FRAMES         100
/* Of a block's average, out of 255: the edge of a triangle can be a pixel
 * further on one GPU than on another. */
#define MAX_DIFFERENCE 16
#define BLOCK          (FRAME_WIDTH / FRAME_COLUMNS)

extern id MTLCreateSystemDefaultDevice(void);

typedef struct { unsigned long x, y, z; } mtl_triple;

static void (*message)(void) = (void (*)(void))objc_msgSend;

static struct retro_hw_render_interface_metal metal;
static struct retro_hw_render_callback hw_render;
static id frame_texture;
static unsigned sync_index;
static unsigned frame_width;
static unsigned frame_height;
static int errors;
static bool fly;

static struct
{
   void *lib;
   void (*init)(void);
   void (*deinit)(void);
   void (*run)(void);
   void (*unload_game)(void);
   bool (*load_game)(const struct retro_game_info *info);
   void (*set_environment)(retro_environment_t cb);
   void (*set_video_refresh)(retro_video_refresh_t cb);
   void (*set_input_poll)(retro_input_poll_t cb);
   void (*set_input_state)(retro_input_state_t cb);
} core;

static id send(id object, const char *name)
{
   return ((id (*)(id, SEL))message)(object, sel_registerName(name));
}

/* ---- the frontend --------------------------------------------------- */

static void set_texture(void *handle, void *texture)
{
   (void)handle;
   if (texture)
      send((id)texture, "retain");
   if (frame_texture)
      send(frame_texture, "release");
   frame_texture = (id)texture;
}

static unsigned get_sync_index(void *handle)
{
   (void)handle;
   return sync_index;
}

static unsigned get_sync_index_mask(void *handle)
{
   (void)handle;
   return (1u << SYNC_INDICES) - 1;
}

static void wait_sync_index(void *handle)
{
   (void)handle;
}

static void log_message(enum retro_log_level level, const char *fmt, ...)
{
   va_list ap;
   if (level >= RETRO_LOG_ERROR)
      errors++;
   va_start(ap, fmt);
   vfprintf(stderr, fmt, ap);
   va_end(ap);
}

static bool environment(unsigned cmd, void *data)
{
   switch (cmd)
   {
      case RETRO_ENVIRONMENT_GET_LOG_INTERFACE:
         ((struct retro_log_callback*)data)->log = log_message;
         return true;
      case RETRO_ENVIRONMENT_SET_PIXEL_FORMAT:
         return true;
      case RETRO_ENVIRONMENT_GET_PREFERRED_HW_RENDER:
         *(unsigned*)data = RETRO_HW_CONTEXT_METAL;
         return true;
      case RETRO_ENVIRONMENT_SET_HW_RENDER:
         hw_render = *(struct retro_hw_render_callback*)data;
         return hw_render.context_type == RETRO_HW_CONTEXT_METAL;
      case RETRO_ENVIRONMENT_GET_HW_RENDER_INTERFACE:
         *(const void**)data = &metal;
         return true;
      case RETRO_ENVIRONMENT_GET_VARIABLE:
         {
            struct retro_variable *var = (struct retro_variable*)data;
            if (!strcmp(var->key, "3dengine-cube-size"))
               var->value = "4";
            else if (!strcmp(var->key, "3dengine-cube-stride"))
               var->value = "3.0";
            else
               return false;
         }
         return true;
      default:
         break;
   }
   return false;
}

static void video_refresh(const void *data, unsigned width, unsigned height,
      size_t pitch)
{
   (void)pitch;
   if (data != RETRO_HW_FRAME_BUFFER_VALID)
      return;
   frame_width  = width;
   frame_height = height;
   sync_index   = (sync_index + 1) % SYNC_INDICES;
}

static void input_poll(void) { }

/* Turns, and flies on in the image viewer */
static int16_t input_state(unsigned port, unsigned device, unsigned index,
      unsigned id)
{
   if (port)
      return 0;
   if (device == RETRO_DEVICE_ANALOG)
      return index == RETRO_DEVICE_INDEX_ANALOG_LEFT
         && id == RETRO_DEVICE_ID_ANALOG_X ? 9000 : 0;
   return fly && device == RETRO_DEVICE_JOYPAD
      && id == RETRO_DEVICE_ID_JOYPAD_UP;
}

/* ---- the test ------------------------------------------------------- */

/* The last frame's pixels, RGBA. The caller's to free. */
static unsigned char *read_frame(void)
{
   mtl_triple origin, size;
   id buffer, commands, blit;
   unsigned char *out;
   unsigned long bytes = (unsigned long)FRAME_WIDTH * FRAME_HEIGHT * 4;

   if (     !frame_texture || frame_width != FRAME_WIDTH
         || frame_height != FRAME_HEIGHT
         || !(out = (unsigned char*)malloc(bytes)))
      return NULL;
   memset(&origin, 0, sizeof(origin));
   size.x   = FRAME_WIDTH;
   size.y   = FRAME_HEIGHT;
   size.z   = 1;
   buffer   = ((id (*)(id, SEL, unsigned long, unsigned long))message)(
         (id)metal.device, sel_registerName("newBufferWithLength:options:"),
         bytes, 0);
   commands = send((id)metal.command_queue, "commandBuffer");
   blit     = send(commands, "blitCommandEncoder");
   ((void (*)(id, SEL, id, unsigned long, unsigned long, mtl_triple,
         mtl_triple, id, unsigned long, unsigned long,
         unsigned long))message)(blit,
         sel_registerName("copyFromTexture:sourceSlice:sourceLevel:"
            "sourceOrigin:sourceSize:toBuffer:destinationOffset:"
            "destinationBytesPerRow:destinationBytesPerImage:"),
         frame_texture, 0, 0, origin, size, buffer, 0,
         (unsigned long)FRAME_WIDTH * 4, bytes);
   send(blit, "endEncoding");
   send(commands, "commit");
   send(commands, "waitUntilCompleted");
   if (send(commands, "error"))
   {
      printf("The GPU reports an error: %s\n", (const char*)send(send(
                  send(commands, "error"), "localizedDescription"),
               "UTF8String"));
      errors++;
   }
   memcpy(out, (const void*)send(buffer, "contents"), bytes);
   send(buffer, "release");
   return out;
}

static void write_frame(const unsigned char *pixels, unsigned number)
{
   unsigned i;
   FILE *file;
   char name[32];
   sprintf(name, "metal_test_%u.ppm", number);
   if (!(file = fopen(name, "wb")))
      return;
   fprintf(file, "P6\n%d %d\n255\n", FRAME_WIDTH, FRAME_HEIGHT);
   for (i = 0; i < FRAME_WIDTH * FRAME_HEIGHT; i++)
      fwrite(pixels + i * 4, 1, 3, file);
   fclose(file);
}

static unsigned block_average(const unsigned char *pixels, unsigned column,
      unsigned row, unsigned channel)
{
   unsigned x, y;
   unsigned sum = 0;
   for (y = row * BLOCK; y < (row + 1) * BLOCK; y++)
      for (x = column * BLOCK; x < (column + 1) * BLOCK; x++)
         sum += pixels[(y * FRAME_WIDTH + x) * 4 + channel];
   return sum / (BLOCK * BLOCK);
}

/* The largest difference of a block, or the averages printed */
static unsigned compare_frame(const unsigned char *pixels, unsigned number,
      bool print)
{
   unsigned i;
   unsigned worst = 0;
   for (i = 0; i < FRAME_VALUES; i++)
   {
      unsigned block  = i / 3;
      unsigned value  = block_average(pixels, block % FRAME_COLUMNS,
            block / FRAME_COLUMNS, i % 3);
      unsigned wanted = metal_test_frames[number][i];
      unsigned off    = value > wanted ? value - wanted : wanted - value;
      if (off > worst)
         worst = off;
      if (print)
         printf("%s%3u%s", i % 16 ? " " : "      ", value,
               i + 1 == FRAME_VALUES ? "\n" : i % 16 == 15 ? ",\n" : ",");
   }
   return worst;
}

static bool test_content(const char *assets, unsigned number, bool print)
{
   static const char *const files[FRAME_COUNT] = {
      "example-model/box.obj",
      "example-model/box.mtl",
      "blockDiamond.png"
   };
   unsigned i, worst;
   unsigned char *pixels;
   struct retro_game_info info;
   char path[1024];

   if (strlen(assets) + 32 > sizeof(path))
      return false;
   sprintf(path, "%s/%s", assets, files[number]);
   memset(&info, 0, sizeof(info));
   info.path = path;
   if (!core.load_game(&info))
   {
      printf("FAIL %s: not loaded\n", files[number]);
      return false;
   }

   fly = number == 2;
   /* The context is lost and made again on the way */
   hw_render.context_reset();
   for (i = 0; i < FRAMES; i++)
   {
      if (i == FRAMES / 2)
      {
         hw_render.context_destroy();
         hw_render.context_reset();
      }
      core.run();
   }
   pixels = read_frame();
   hw_render.context_destroy();
   core.unload_game();
   if (!pixels)
   {
      printf("FAIL %s: no frame\n", files[number]);
      return false;
   }

   write_frame(pixels, number);
   if (print)
      printf("   { /* %s */\n", files[number]);
   worst = compare_frame(pixels, number, print);
   free(pixels);
   if (print)
   {
      printf("   }%s\n", number + 1 < FRAME_COUNT ? "," : "");
      return true;
   }
   printf("%s %s: off by at most %u\n",
         worst > MAX_DIFFERENCE ? "FAIL" : "PASS", files[number], worst);
   return worst <= MAX_DIFFERENCE;
}

static bool load_core(const char *path)
{
   unsigned i;
   struct { const char *name; void **function; } functions[9];

   functions[0].name = "retro_init";
   functions[0].function = (void**)&core.init;
   functions[1].name = "retro_deinit";
   functions[1].function = (void**)&core.deinit;
   functions[2].name = "retro_run";
   functions[2].function = (void**)&core.run;
   functions[3].name = "retro_unload_game";
   functions[3].function = (void**)&core.unload_game;
   functions[4].name = "retro_load_game";
   functions[4].function = (void**)&core.load_game;
   functions[5].name = "retro_set_environment";
   functions[5].function = (void**)&core.set_environment;
   functions[6].name = "retro_set_video_refresh";
   functions[6].function = (void**)&core.set_video_refresh;
   functions[7].name = "retro_set_input_poll";
   functions[7].function = (void**)&core.set_input_poll;
   functions[8].name = "retro_set_input_state";
   functions[8].function = (void**)&core.set_input_state;

   if (!(core.lib = dlopen(path, RTLD_NOW)))
   {
      printf("FAIL %s\n", dlerror());
      return false;
   }
   for (i = 0; i < 9; i++)
      if (!(*functions[i].function = dlsym(core.lib, functions[i].name)))
      {
         printf("FAIL no %s\n", functions[i].name);
         return false;
      }
   return true;
}

int main(int argc, char **argv)
{
   unsigned i;
   id pool, device;
   bool print = argc > 3 && !strcmp(argv[3], "--print");
   bool ret   = true;

   if (argc < 3)
   {
      printf("Usage: metal_test CORE ASSETS [--print]\n");
      return 1;
   }
   pool = send((id)objc_getClass("NSAutoreleasePool"), "new");
   if (!(device = MTLCreateSystemDefaultDevice()))
   {
      printf("There is no Metal device.\n");
      return 77;
   }
   if (!print)
      printf("On %s\n", (const char*)send(send(device, "name"),
               "UTF8String"));
   if (!load_core(argv[1]))
      return 1;

   metal.interface_type      = RETRO_HW_RENDER_INTERFACE_METAL;
   metal.interface_version   = RETRO_HW_RENDER_INTERFACE_METAL_VERSION;
   metal.handle              = &metal;
   metal.device              = device;
   metal.command_queue       = send(device, "newCommandQueue");
   metal.set_texture         = set_texture;
   metal.get_sync_index      = get_sync_index;
   metal.get_sync_index_mask = get_sync_index_mask;
   metal.wait_sync_index     = wait_sync_index;

   core.set_environment(environment);
   core.set_video_refresh(video_refresh);
   core.set_input_poll(input_poll);
   core.set_input_state(input_state);
   core.init();
   for (i = 0; i < FRAME_COUNT; i++)
      ret = test_content(argv[2], i, print) && ret;
   core.deinit();

   set_texture(NULL, NULL);
   send((id)metal.command_queue, "release");
   send(device, "release");
   send(pool, "drain");
   if (errors)
      printf("FAIL %d errors were logged\n", errors);
   return ret && !errors ? 0 : 1;
}
