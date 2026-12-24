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

#ifndef PROGRAM_H__
#define PROGRAM_H__

#include <stdint.h>
#include <boolean.h>
#include <libretro.h>
#include <gfx/math/vector_3.h>

struct renderer;

extern retro_input_poll_t input_poll_cb;
extern retro_input_state_t input_state_cb;
extern struct retro_hw_render_callback hw_render;
extern retro_video_refresh_t video_cb;
extern retro_environment_t environ_cb;
extern retro_log_printf_t log_cb;
extern struct retro_sensor_interface sensor_cb;

extern unsigned engine_width;
extern unsigned engine_height;

/* The camera's image, as OpenGL names it. 0 without one. */
extern unsigned camera_texture;
extern unsigned camera_texture_target;
extern bool camera_enable;

extern bool location_camera_control_enable;
extern bool sensor_enable;

/* The one for the context the frontend gave us */
extern const struct renderer *active_renderer;

typedef struct
{
   float latitude;
   float longitude;
   float horizontal_accuracy;
   float vertical_accuracy;
} retro_position_t;

extern retro_position_t previous_location;
extern retro_position_t current_location;

/* Which way the location has us go: 1 forward, -1 back, 0 neither */
int location_direction(void);

typedef struct engine_program
{
   void (*load_game)(const struct retro_game_info *info);
   void (*unload_game)(void);
   void (*run)(void);
   void (*context_reset)(void);
   void (*context_destroy)(void);
   void (*update_variables)(retro_environment_t environ_cb);
} engine_program_t;

extern const engine_program_t engine_program_instancingviewer;
extern const engine_program_t engine_program_modelviewer;

/* ---- input the programs share --------------------------------------- */

bool input_joypad(unsigned id);
/* An analog axis, 0 within the dead zone */
int input_analog(unsigned index, unsigned id);
/* L2, R2 and R3 raise red, green and blue: of the ambient light, or with
 * Start of the light itself. With Select they lower it. */
void input_adjust_lighting(vec3_t light, vec3_t ambient);

/* ---- VR ------------------------------------------------------------- */

extern bool vr_active;
extern bool vr_user_enable;
extern unsigned vr_eye_width;
extern unsigned vr_eye_height;
bool vr_update(struct retro_vr_frame_state *fs, bool capable, bool *dupe);

#endif
