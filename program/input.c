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

#include <stdlib.h>

#include "../program.h"
#include "../helpers/location_math.h"

#define INPUT_DEADZONE 10000

bool input_joypad(unsigned id)
{
   return input_state_cb(0, RETRO_DEVICE_JOYPAD, 0, id) != 0;
}

int input_analog(unsigned index, unsigned id)
{
   int val = input_state_cb(0, RETRO_DEVICE_ANALOG, index, id);
   return abs(val) < INPUT_DEADZONE ? 0 : val;
}

void input_adjust_lighting(vec3_t light, vec3_t ambient)
{
   static const unsigned ids[3] = {
      RETRO_DEVICE_ID_JOYPAD_L2,
      RETRO_DEVICE_ID_JOYPAD_R2,
      RETRO_DEVICE_ID_JOYPAD_R3
   };
   unsigned i;
   double step = input_joypad(RETRO_DEVICE_ID_JOYPAD_SELECT) ? -0.01 : 0.01;
   float *dst  = input_joypad(RETRO_DEVICE_ID_JOYPAD_START) ? light : ambient;

   for (i = 0; i < 3; i++)
      if (input_joypad(ids[i]))
         dst[i] = (float)(dst[i] + step);
}

int location_direction(void)
{
   if (!location_camera_control_enable)
      return 0;
   if (loc_float_greater_than(current_location.longitude,
            previous_location.longitude))
      return 1;
   if (loc_float_lesser_than(current_location.longitude,
            previous_location.longitude))
      return -1;
   return 0;
}
