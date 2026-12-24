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

#include "obj.h"

#include <math.h>
#include <stdlib.h>
#include <string.h>

#include <compat/posix_string.h>
#include <retro_miscellaneous.h>
#include <file/file_path.h>
#include <string/rstrtod.h>
#include <formats/data_transfer.h>
#include <streams/data_transfer_file.h>

struct obj_slice
{
   const char *ptr;
   size_t len;
};

struct obj_named_material
{
   struct obj_slice name;
   struct obj_material material;
};

/* A corner of the face being read. The links are for faces that are cut up
 * by ear: what is left of the outline. */
struct obj_corner
{
   struct obj_vertex vertex;
   unsigned prev;
   unsigned next;
   bool lit;             /* has a normal */
};

/* A face seen from its front, along the axis it faces the most */
struct obj_plane
{
   unsigned x;
   unsigned y;
};

struct obj_file
{
   data_transfer_t *data;
   const char *text;
   size_t len;
   struct obj_named_material *materials;
   unsigned num_materials;
   char path[PATH_MAX_LENGTH];
};

/* ---- text ----------------------------------------------------------- */

/* A line can go on after a backslash and a newline: see obj_next_line(). */
static bool obj_is_blank(char c)
{
   return c == ' ' || c == '\t' || c == '\r' || c == '\n';
}

/* The next line that is not blank, without the space around it. One that
 * ends in a backslash goes on in the next, which stays in there. */
static bool obj_next_line(const char **pos, const char *end,
      struct obj_slice *line)
{
   while (*pos < end)
   {
      const char *ptr = *pos;
      const char *eol = (const char*)memchr(ptr, '\n', end - ptr);

      if (!eol)
         eol = end;
      *pos = eol < end ? eol + 1 : end;

      while (ptr < eol && obj_is_blank(*ptr))
         ptr++;
      while (eol > ptr && obj_is_blank(eol[-1]))
         eol--;
      while (eol > ptr && eol[-1] == '\\' && *pos < end)
      {
         const char *next = (const char*)memchr(*pos, '\n', end - *pos);
         eol  = next ? next : end;
         *pos = next ? next + 1 : end;
         while (eol > ptr && obj_is_blank(eol[-1]))
            eol--;
      }
      if (eol > ptr)
      {
         line->ptr = ptr;
         line->len = eol - ptr;
         return true;
      }
   }
   return false;
}

/* The first space or tab, NULL if there is none */
static const char *obj_find_blank(const char *ptr, size_t len)
{
   for (; len; len--, ptr++)
      if (obj_is_blank(*ptr))
         return ptr;
   return NULL;
}

/* Splits a line at its first space: the keyword is returned, the rest
 * stays in line. */
static struct obj_slice obj_keyword(struct obj_slice *line)
{
   struct obj_slice key;
   const char *space = obj_find_blank(line->ptr, line->len);

   key.ptr = line->ptr;
   if (space)
   {
      key.len    = space - line->ptr;
      line->ptr += key.len + 1;
      line->len -= key.len + 1;
   }
   else
   {
      key.len    = line->len;
      line->ptr += line->len;
      line->len  = 0;
   }
   return key;
}

static bool obj_token(struct obj_slice *line, struct obj_slice *token)
{
   const char *space;

   while (line->len && (obj_is_blank(*line->ptr)
            || (*line->ptr == '\\' && line->len > 1
               && (line->ptr[1] == '\n' || line->ptr[1] == '\r'))))
   {
      line->ptr++;
      line->len--;
   }
   if (!line->len)
      return false;

   space      = obj_find_blank(line->ptr, line->len);
   token->ptr = line->ptr;
   token->len = space ? (size_t)(space - line->ptr) : line->len;
   line->ptr += token->len;
   line->len -= token->len;
   return true;
}

static bool obj_slice_is(const struct obj_slice *s, const char *str)
{
   size_t len = strlen(str);
   return s->len == len && !memcmp(s->ptr, str, len);
}

/* For the keywords of an .mtl, which not everybody writes alike */
static bool obj_slice_is_word(const struct obj_slice *s, const char *str)
{
   return s->len == strlen(str) && !strncasecmp(s->ptr, str, s->len);
}

static bool obj_slice_eq(const struct obj_slice *a, const struct obj_slice *b)
{
   return a->len == b->len && !memcmp(a->ptr, b->ptr, a->len);
}

/* All of them or none: a short line reads as zeroes. */
static void obj_floats(struct obj_slice line, float *out, unsigned count)
{
   unsigned i;
   struct obj_slice token;

   for (i = 0; i < count; i++)
   {
      if (!obj_token(&line, &token))
      {
         memset(out, 0, count * sizeof(*out));
         return;
      }
      out[i] = rstrtof_len(token.ptr, token.len, NULL);
   }
}

/* The second and third are the first's if there is only that. */
static void obj_color(struct obj_slice line, float *out)
{
   struct obj_slice first = line;
   struct obj_slice token;

   if (obj_token(&line, &token) && !obj_token(&line, &token))
   {
      obj_floats(first, out, 1);
      out[1] = out[0];
      out[2] = out[0];
   }
   else
      obj_floats(first, out, 3);
}

static bool obj_is_number(const struct obj_slice *token)
{
   size_t end = 0;
   rstrtof_len(token->ptr, token->len, &end);
   return end == token->len;
}

static long obj_int(const char **pos, const char *end)
{
   long val        = 0;
   bool neg        = false;
   const char *ptr = *pos;

   if (ptr < end && (*ptr == '-' || *ptr == '+'))
      neg = *ptr++ == '-';
   for (; ptr < end && *ptr >= '0' && *ptr <= '9'; ptr++)
      if (val < 100000000)
         val = val * 10 + (*ptr - '0');

   *pos = ptr;
   return neg ? -val : val;
}

/* ---- files ---------------------------------------------------------- */

/* dir's directory, a slash and name. Names often come from Windows, with
 * backslashes, which only Windows understands. */
static bool obj_join_path(char *s, size_t len, const char *dir,
      const char *name, size_t name_len, const char *suffix)
{
   size_t i;
   size_t suffix_len = strlen(suffix);
   size_t dir_len    = 0;

   for (i = 0; dir[i]; i++)
      if (dir[i] == '/' || dir[i] == '\\')
         dir_len = i + 1;

   if (dir_len + name_len + suffix_len + 1 > len)
      return false;
   memcpy(s, dir, dir_len);
   for (i = 0; i < name_len; i++)
      s[dir_len + i] = name[i] == '\\' ? '/' : name[i];
   memcpy(s + dir_len + name_len, suffix, suffix_len + 1);
   return true;
}

static bool obj_file_open(struct obj_file *file)
{
   if (!(file->data = data_transfer_open_prefix(file->path, 0)))
      return false;
   data_transfer_iterate(file->data, 0);
   if (!data_transfer_complete(file->data))
   {
      data_transfer_free(file->data);
      file->data = NULL;
      return false;
   }
   file->text = (const char*)data_transfer_ptr(file->data, &file->len);
   if (!file->text)
      file->len = 0;
   /* A byte order mark */
   else if (file->len >= 3 && !memcmp(file->text, "\xef\xbb\xbf", 3))
   {
      file->text += 3;
      file->len  -= 3;
   }
   return true;
}

bool obj_texture_path(const struct obj_texture *tex, char *s, size_t len)
{
   size_t i;
   const char *name = tex->name;
   size_t name_len  = tex->name_len;

   /* A full path is most often one of the computer the file was made on:
    * then the texture is looked for next to the file. */
   if (     (name_len > 1 && name[1] == ':')
         || (name_len > 0 && (name[0] == '/' || name[0] == '\\')))
   {
      if (     obj_join_path(s, len, "", name, name_len, tex->suffix)
            && path_is_valid(s))
         return true;
      for (i = name_len; i > 0; i--)
         if (name[i - 1] == '/' || name[i - 1] == '\\' || name[i - 1] == ':')
            break;
      name     += i;
      name_len -= i;
   }
   return obj_join_path(s, len, tex->dir, name, name_len, tex->suffix);
}

/* ---- materials ------------------------------------------------------ */

static void obj_material_init(struct obj_material *mat)
{
   memset(mat, 0, sizeof(*mat));
   mat->specular_power = 60.0f;
   mat->alpha_mod      = 1.0f;
   mat->diffuse_map    = -1;
   mat->ambient_map    = -1;
}

static int obj_add_texture(struct obj_scene *scene, const char *dir,
      const struct obj_slice *name, const char *suffix)
{
   unsigned i;
   struct obj_texture *tex;

   if (!name->len)
      return -1;

   for (i = 0; i < scene->num_textures; i++)
   {
      tex = &scene->textures[i];
      if (     tex->dir == dir
            && tex->name_len == name->len
            && !memcmp(tex->name, name->ptr, name->len)
            && !strcmp(tex->suffix, suffix))
         return (int)i;
   }

   if (scene->num_textures == scene->max_textures)
   {
      unsigned max = scene->max_textures ? scene->max_textures * 2 : 16;
      tex          = (struct obj_texture*)
         realloc(scene->textures, max * sizeof(*tex));
      if (!tex)
         return -1;
      scene->textures     = tex;
      scene->max_textures = max;
   }

   tex           = &scene->textures[scene->num_textures];
   tex->dir      = dir;
   tex->name     = name->ptr;
   tex->name_len = name->len;
   tex->suffix   = suffix;
   tex->used        = false;
   tex->translucent = false;
   return (int)scene->num_textures++;
}

/* A texture's name comes after its options, which are left out. It can have
 * spaces in it. */
static void obj_skip_options(struct obj_slice *line)
{
   static const struct
   {
      const char *name;
      unsigned values;
      bool numbers;       /* as many of them as there are */
   } options[] = {
      { "-blendu",  1, false },
      { "-blendv",  1, false },
      { "-boost",   1, false },
      { "-bm",      1, false },
      { "-cc",      1, false },
      { "-clamp",   1, false },
      { "-imfchan", 1, false },
      { "-mm",      2, false },
      { "-o",       3, true },
      { "-s",       3, true },
      { "-t",       3, true },
      { "-texres",  1, false },
      { "-type",    1, false }
   };
   struct obj_slice token;
   struct obj_slice rest = *line;

   while (obj_token(&rest, &token) && *token.ptr == '-')
   {
      unsigned i, j;
      for (i = 0; i < ARRAY_SIZE(options); i++)
         if (obj_slice_is_word(&token, options[i].name))
            break;
      if (i == ARRAY_SIZE(options))
         return;
      for (j = 0; j < options[i].values; j++)
      {
         struct obj_slice before = rest;
         if (!obj_token(&rest, &token))
            break;
         if (options[i].numbers && !obj_is_number(&token))
         {
            rest = before;
            break;
         }
      }
      *line = rest;
   }

   while (line->len && obj_is_blank(*line->ptr))
   {
      line->ptr++;
      line->len--;
   }
}

static void obj_parse_mtl(struct obj_scene *scene, struct obj_file *file)
{
   struct obj_slice line;
   unsigned count           = 0;
   bool has_d               = false;
   struct obj_material *mat = NULL;
   const char *pos          = file->text;
   const char *end          = file->text + file->len;

   while (obj_next_line(&pos, end, &line))
   {
      struct obj_slice key = obj_keyword(&line);
      if (obj_slice_is_word(&key, "newmtl"))
         count++;
   }

   if (!count || !(file->materials = (struct obj_named_material*)
            malloc(count * sizeof(*file->materials))))
      return;

   pos = file->text;
   while (obj_next_line(&pos, end, &line))
   {
      struct obj_slice key = obj_keyword(&line);

      if (obj_slice_is_word(&key, "newmtl"))
      {
         struct obj_named_material *named =
            &file->materials[file->num_materials++];
         named->name = line;
         mat         = &named->material;
         has_d       = false;
         obj_material_init(mat);
      }
      else if (!mat)
         continue;
      else if (obj_slice_is_word(&key, "Ka"))
      {
         obj_color(line, mat->ambient);
         mat->has_ambient = true;
      }
      else if (obj_slice_is_word(&key, "Kd"))
      {
         obj_color(line, mat->diffuse);
         mat->has_diffuse = true;
      }
      else if (obj_slice_is_word(&key, "Ks"))
         obj_color(line, mat->specular);
      else if (obj_slice_is_word(&key, "Ns"))
         obj_floats(line, &mat->specular_power, 1);
      else if (obj_slice_is_word(&key, "d"))
      {
         obj_floats(line, &mat->alpha_mod, 1);
         has_d = true;
      }
      /* The opposite of d, but some take it for the same: d counts if
       * there are both, and nobody means a material that is not there. */
      else if (obj_slice_is_word(&key, "Tr"))
      {
         float tr;
         obj_floats(line, &tr, 1);
         if (!has_d)
            mat->alpha_mod = tr < 1.0f ? 1.0f - tr : 1.0f;
      }
      else if (obj_slice_is_word(&key, "map_Kd"))
      {
         obj_skip_options(&line);
         mat->diffuse_map = obj_add_texture(scene, file->path, &line, "");
      }
      else if (obj_slice_is_word(&key, "map_Ka"))
      {
         obj_skip_options(&line);
         mat->ambient_map = obj_add_texture(scene, file->path, &line, "");
      }
   }
}

/* The last of that name so far. The first file is the .obj. */
static void obj_find_material(const struct obj_scene *scene,
      const struct obj_slice *name, struct obj_material *mat)
{
   unsigned i, j;
   for (j = scene->num_files; j > 1; j--)
   {
      const struct obj_file *file = &scene->files[j - 1];
      for (i = file->num_materials; i > 0; i--)
      {
         if (obj_slice_eq(&file->materials[i - 1].name, name))
         {
            *mat = file->materials[i - 1].material;
            return;
         }
      }
   }
   obj_material_init(mat);
}

static bool obj_add_mtl(struct obj_scene *scene, const char *dir,
      const struct obj_slice *name)
{
   struct obj_file *lib = &scene->files[scene->num_files];

   if (     !obj_join_path(lib->path, sizeof(lib->path), dir,
               name->ptr, name->len, "")
         || !obj_file_open(lib))
      return false;
   scene->num_files++;
   obj_parse_mtl(scene, lib);
   return true;
}

/* A face's next corner */
static bool obj_face_token(struct obj_slice *line, struct obj_slice *token)
{
   return obj_token(line, token) && *token->ptr != '#';
}

/* ---- scene ---------------------------------------------------------- */

bool obj_scene_open(struct obj_scene *scene, const char *path)
{
   const char *pos, *end;
   struct obj_slice line, token;
   struct obj_file first;
   unsigned max_parts = 1;
   unsigned max_files = 1;
   unsigned max_corners = 3;
   size_t path_len    = strlen(path);

   memset(scene, 0, sizeof(*scene));
   memset(&first, 0, sizeof(first));

   if (path_len >= sizeof(first.path))
      return false;
   memcpy(first.path, path, path_len + 1);
   if (!obj_file_open(&first))
      return false;

   pos = first.text;
   end = first.text + first.len;
   while (obj_next_line(&pos, end, &line))
   {
      struct obj_slice key = obj_keyword(&line);
      if (obj_slice_is(&key, "v"))
         scene->num_positions++;
      else if (obj_slice_is(&key, "vt"))
         scene->num_texcoords++;
      else if (obj_slice_is(&key, "vn"))
         scene->num_normals++;
      else if (obj_slice_is(&key, "f"))
      {
         unsigned corners = 0;
         while (obj_face_token(&line, &token))
            corners++;
         if (corners > 2)
            scene->max_vertices += (corners - 2) * 3;
         if (corners > max_corners)
            max_corners = corners;
      }
      else if (obj_slice_is(&key, "usemtl") || obj_slice_is(&key, "texture"))
         max_parts++;
      else if (obj_slice_is(&key, "mtllib"))
         while (obj_token(&line, &token))
            max_files++;
   }

   scene->max_parts = max_parts;
   scene->parts = (struct obj_part*)calloc(max_parts, sizeof(*scene->parts));
   scene->files = (struct obj_file*)calloc(max_files, sizeof(*scene->files));
   /* Index 0, no vertex in the file's numbering, reads as zeroes. */
   scene->arena = calloc(1, sizeof(float) *
         (  ((size_t)scene->num_positions + 1) * 3
          + ((size_t)scene->num_normals   + 1) * 3
          + ((size_t)scene->num_texcoords + 1) * 2)
         + (size_t)max_corners * sizeof(struct obj_corner));

   if (!scene->files)
      data_transfer_free(first.data);
   else
   {
      scene->files[0]  = first;
      scene->num_files = 1;
   }

   if (!scene->parts || !scene->files || !scene->arena)
   {
      obj_scene_close(scene);
      return false;
   }
   return true;
}

/* Negative counts back from the last one read. 0 if there is no such. */
static size_t obj_index(const char **pos, const char *end, unsigned count)
{
   long index = obj_int(pos, end);
   if (index < 0)
      index += (long)count + 1;
   return index > 0 && index <= (long)count ? (size_t)index : 0;
}

/* Vertex, Vertex/Texcoord, Vertex//Normal or Vertex/Texcoord/Normal */
static void obj_parse_corner(const struct obj_slice *token,
      vec3_t *positions, vec3_t *normals, const float *texcoords,
      unsigned nv, unsigned nn, unsigned nt, struct obj_corner *corner)
{
   struct obj_vertex *out = &corner->vertex;
   const char *ptr    = token->ptr;
   const char *finish = token->ptr + token->len;
   size_t vert        = obj_index(&ptr, finish, nv);
   size_t tex         = 0;
   size_t normal      = 0;

   if (ptr < finish && *ptr == '/')
   {
      ptr++;
      tex = obj_index(&ptr, finish, nt);
      if (ptr < finish && *ptr == '/')
      {
         ptr++;
         normal = obj_index(&ptr, finish, nn);
      }
   }

   vec3_copy(out->vert, positions[vert]);
   vec3_copy(out->normal, normals[normal]);
   out->tex[0] = texcoords[tex * 2 + 0];
   out->tex[1] = texcoords[tex * 2 + 1];
   corner->lit = normal != 0;
}

/* Corners without a normal get the triangle's own. */
static void obj_put_triangle(struct obj_vertex *dst,
      const struct obj_corner *a, const struct obj_corner *b,
      const struct obj_corner *c)
{
   unsigned i;
   const struct obj_corner *corners[3];
   vec3_t face = { 0.0f, 0.0f, 0.0f };

   corners[0] = a;
   corners[1] = b;
   corners[2] = c;

   if (!a->lit || !b->lit || !c->lit)
   {
      vec3_t ab, ac;
      vec3_copy(ab, b->vertex.vert);
      vec3_subtract(ab, a->vertex.vert);
      vec3_copy(ac, c->vertex.vert);
      vec3_subtract(ac, a->vertex.vert);
      vec3_cross(face, ab, ac);
      /* Nothing is seen of one without an area. */
      if (vec3_dot(face, face) > 0.0f)
      {
         vec3_normalize(face);
      }
   }

   for (i = 0; i < 3; i++)
   {
      struct obj_vertex vertex = corners[i]->vertex;
      if (!corners[i]->lit)
      {
         vec3_copy(vertex.normal, face);
      }
      memcpy(&dst[i], &vertex, sizeof(vertex));
   }
}

/* ---- faces of more than three corners -------------------------------- */

/* Twice the area of a triangle, negative if it is seen from behind */
static double obj_area(const struct obj_plane *plane,
      const struct obj_corner *a, const struct obj_corner *b,
      const struct obj_corner *c)
{
   double ax = a->vertex.vert[plane->x];
   double ay = a->vertex.vert[plane->y];
   return (b->vertex.vert[plane->x] - ax) * (c->vertex.vert[plane->y] - ay)
        - (b->vertex.vert[plane->y] - ay) * (c->vertex.vert[plane->x] - ax);
}

/* Whether triangles around the first corner would not make up the face:
 * some would lie outside it, turned the other way. */
static bool obj_face_is_concave(const struct obj_corner *corners,
      unsigned count, struct obj_plane *plane)
{
   unsigned i, axis;
   double normal[3]   = { 0.0, 0.0, 0.0 };
   const float *first = corners[0].vertex.vert;

   for (i = 2; i < count; i++)
   {
      const float *b = corners[i - 1].vertex.vert;
      const float *c = corners[i].vertex.vert;
      for (axis = 0; axis < 3; axis++)
      {
         unsigned x    = (axis + 1) % 3;
         unsigned y    = (axis + 2) % 3;
         normal[axis] +=
              ((double)b[x] - first[x]) * ((double)c[y] - first[y])
            - ((double)b[y] - first[y]) * ((double)c[x] - first[x]);
      }
   }

   axis = 0;
   for (i = 1; i < 3; i++)
      if (fabs(normal[i]) > fabs(normal[axis]))
         axis = i;
   plane->x = (axis + (normal[axis] < 0.0 ? 2 : 1)) % 3;
   plane->y = (axis + (normal[axis] < 0.0 ? 1 : 2)) % 3;

   for (i = 2; i < count; i++)
      if (obj_area(plane, &corners[0], &corners[i - 1], &corners[i]) < 0.0)
         return true;
   return false;
}

static bool obj_same_place(const struct obj_plane *plane,
      const struct obj_corner *a, const struct obj_corner *b)
{
   return a->vertex.vert[plane->x] == b->vertex.vert[plane->x]
       && a->vertex.vert[plane->y] == b->vertex.vert[plane->y];
}

/* Whether the triangle at this corner is all inside what is left of the
 * face. Only a corner that points inwards can be in its way. */
static bool obj_is_ear(const struct obj_plane *plane,
      const struct obj_corner *corners, const struct obj_corner *b)
{
   const struct obj_corner *a = &corners[b->prev];
   const struct obj_corner *c = &corners[b->next];
   const struct obj_corner *p;
   double area                = obj_area(plane, a, b, c);

   if (area <= 0.0)
      return area == 0.0;

   for (p = &corners[c->next]; p != a; p = &corners[p->next])
   {
      if (     obj_area(plane, a, b, p) >= 0.0
            && obj_area(plane, b, c, p) >= 0.0
            && obj_area(plane, c, a, p) >= 0.0
            && obj_area(plane, &corners[p->prev], p,
               &corners[p->next]) <= 0.0
            && !obj_same_place(plane, p, a)
            && !obj_same_place(plane, p, b)
            && !obj_same_place(plane, p, c))
         return false;
   }
   return true;
}

/* The corner to cut off next. An outline that crosses itself can have none
 * that is right: any will do then. */
static unsigned obj_find_ear(const struct obj_plane *plane,
      const struct obj_corner *corners, unsigned start, unsigned count)
{
   unsigned at = start;
   for (; count; count--, at = corners[at].next)
      if (obj_is_ear(plane, corners, &corners[at]))
         return at;
   return start;
}

bool obj_scene_build(struct obj_scene *scene, struct obj_vertex *dst,
      obj_triangle_t triangle, void *userdata)
{
   struct obj_slice line, token;
   struct obj_material material;
   unsigned i;
   struct obj_part *part       = NULL;
   unsigned nv                 = 0;
   unsigned nn                 = 0;
   unsigned nt                 = 0;
   vec3_t *positions           = (vec3_t*)scene->arena;
   vec3_t *normals             = positions + scene->num_positions + 1;
   float  *texcoords           = (float*)(normals + scene->num_normals + 1);
   struct obj_corner *corners  = (struct obj_corner*)
      (texcoords + ((size_t)scene->num_texcoords + 1) * 2);
   const struct obj_file *file = &scene->files[0];
   const char *pos             = file->text;
   const char *end             = file->text + file->len;

   obj_material_init(&material);

   while (obj_next_line(&pos, end, &line))
   {
      struct obj_slice key = obj_keyword(&line);

      if (obj_slice_is(&key, "v"))
         obj_floats(line, positions[++nv], 3);
      else if (obj_slice_is(&key, "vn"))
         obj_floats(line, normals[++nn], 3);
      else if (obj_slice_is(&key, "vt"))
         obj_floats(line, &texcoords[++nt * 2], 2);
      else if (obj_slice_is(&key, "f"))
      {
         struct obj_plane plane;
         unsigned left;
         bool concave   = false;
         unsigned at    = 1;
         unsigned count = 0;

         while (obj_face_token(&line, &token))
            obj_parse_corner(&token, positions, normals, texcoords,
                  nv, nn, nt, &corners[count++]);
         if (count < 3)
            continue;

         if (!part)
         {
            part           = &scene->parts[scene->num_parts++];
            part->material = material;
            part->first    = scene->num_vertices;
            part->num_instances = 1;
         }

         if (count > 3)
            concave = obj_face_is_concave(corners, count, &plane);
         for (i = 0; concave && i < count; i++)
         {
            corners[i].prev = (i ? i : count) - 1;
            corners[i].next = i + 1 < count ? i + 1 : 0;
         }

         /* A triangle at a time: around the first corner, or a corner that
          * can be cut off */
         for (left = count; left > 2; left--)
         {
            struct obj_corner *a = &corners[0];
            struct obj_corner *b = &corners[at];
            struct obj_corner *c = &corners[at + 1];

            if (concave)
            {
               b       = &corners[obj_find_ear(&plane, corners, at, left)];
               a       = &corners[b->prev];
               c       = &corners[b->next];
               a->next = b->next;
               c->prev = b->prev;
               /* Not the one next to it: that makes slivers. */
               at      = c->next;
            }
            else
               at++;

            obj_put_triangle(&dst[scene->num_vertices], a, b, c);
            scene->num_vertices += 3;
            part->count         += 3;
            if (triangle)
               triangle(userdata, a->vertex.vert, b->vertex.vert,
                     c->vertex.vert);
         }
      }
      /* Not standard OBJ, but do it like this for simplicity ... */
      else if (obj_slice_is(&key, "texture"))
      {
         part                 = NULL;
         obj_material_init(&material);
         material.diffuse_map = obj_add_texture(scene, file->path,
               &line, ".png");
         material.ambient_map = material.diffuse_map;
      }
      else if (obj_slice_is(&key, "usemtl"))
      {
         part = NULL;
         obj_find_material(scene, &line, &material);
      }
      /* One name with spaces in it, or several */
      else if (     obj_slice_is(&key, "mtllib") && line.len
            && !obj_add_mtl(scene, file->path, &line))
      {
         while (obj_token(&line, &token))
            obj_add_mtl(scene, file->path, &token);
      }
   }

   for (i = 0; i < scene->num_parts; i++)
   {
      const struct obj_material *mat = &scene->parts[i].material;
      if (mat->diffuse_map >= 0)
         scene->textures[mat->diffuse_map].used = true;
      if (mat->ambient_map >= 0)
         scene->textures[mat->ambient_map].used = true;
   }

   return scene->num_vertices > 0;
}

void obj_scene_close(struct obj_scene *scene)
{
   unsigned i;
   for (i = 0; i < scene->num_files; i++)
   {
      data_transfer_free(scene->files[i].data);
      free(scene->files[i].materials);
   }
   free(scene->files);
   free(scene->parts);
   free(scene->textures);
   free(scene->arena);
   memset(scene, 0, sizeof(*scene));
}
