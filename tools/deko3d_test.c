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

/* Which context the core asks a frontend for that prefers deko3d: that one,
 * with the origin of its picture where the device has it, if the frontend
 * has the library, and another if it does not. See deko3d_test.sh. */

#include <dlfcn.h>
#include <stdio.h>
#include <stdlib.h>

#include <libretro.h>

static enum retro_hw_context_type asked = RETRO_HW_CONTEXT_NONE;
static bool bottom_left;

static bool RETRO_CALLCONV environment(unsigned cmd, void *data)
{
   const struct retro_hw_render_callback *cb;
   switch (cmd)
   {
      case RETRO_ENVIRONMENT_SET_PIXEL_FORMAT:
         return true;
      case RETRO_ENVIRONMENT_GET_PREFERRED_HW_RENDER:
         *(unsigned*)data = RETRO_HW_CONTEXT_DEKO3D;
         return true;
      case RETRO_ENVIRONMENT_SET_HW_RENDER:
         cb          = (const struct retro_hw_render_callback*)data;
         asked       = cb->context_type;
         bottom_left = cb->bottom_left_origin;
         return true;
      default:
         break;
   }
   return false;
}

int main(int argc, char **argv)
{
   struct retro_game_info game = { NULL, NULL, 0, NULL };
   void (*set_environment)(retro_environment_t);
   void (*init)(void);
   bool (*load_game)(const struct retro_game_info*);
   void *core;
   bool library, right;

   if (argc != 4 || !(core = dlopen(argv[1], RTLD_NOW)))
   {
      fprintf(stderr, "deko3d_test: %s\n", argc == 4 ? dlerror()
            : "takes the core, a file and whether there is a library");
      return 1;
   }
   *(void**)&set_environment = dlsym(core, "retro_set_environment");
   *(void**)&init            = dlsym(core, "retro_init");
   *(void**)&load_game       = dlsym(core, "retro_load_game");
   library                   = atoi(argv[3]) != 0;
   game.path                 = argv[2];

   set_environment(environment);
   init();
   right = load_game(&game) && (library
         ? asked == RETRO_HW_CONTEXT_DEKO3D && !bottom_left
         : asked != RETRO_HW_CONTEXT_DEKO3D && asked != RETRO_HW_CONTEXT_NONE);
   printf("%s: %s the library the core asks for context %d%s\n",
         right ? "ok" : "FAIL", library ? "with" : "without", (int)asked,
         bottom_left ? ", bottom row first" : "");
   return !right;
}
