/*  RetroArch - A frontend for libretro.
 *
 *  RetroArch is free software: you can redistribute it and/or modify it under the terms
 *  of the GNU General Public License as published by the Free Software Found-
 *  ation, either version 3 of the License, or (at your option) any later version.
 *
 *  RetroArch is distributed in the hope that it will be useful, but WITHOUT ANY WARRANTY;
 *  without even the implied warranty of MERCHANTABILITY or FITNESS FOR A PARTICULAR
 *  PURPOSE.  See the GNU General Public License for more details.
 *
 *  You should have received a copy of the GNU General Public License along with RetroArch.
 *  If not, see <http://www.gnu.org/licenses/>.
 */

#include <stdlib.h>
#include <string.h>
#include <stdio.h>
#include <sys/stat.h>
#ifndef _WIN32
#include <utime.h>
#else
#include <sys/utime.h>
#endif

#include <compat/strl.h>
#include <file/file_path.h>
#include <retro_dirent.h>
#include <retro_miscellaneous.h>
#include <streams/file_stream.h>
#include <string/stdstring.h>
#include <vfs/vfs_implementation.h>

#include "net_dir_stage.h"
#include "../verbosity.h"

#define NET_STAGE_MAX_DEPTH       8
#define NET_STAGE_MAX_BIOS_FILES  2048
#define NET_STAGE_MAX_SAVE_FILES  512
#define NET_STAGE_MAX_SAVE_BYTES  ((uint64_t)256 * 1024 * 1024)
#define NET_STAGE_LOCAL_PART_EXT  ".part"
#define NET_STAGE_REMOTE_TMP_EXT  ".rauploading"

typedef struct
{
   char    *rel_path;
   int64_t  size;
   int64_t  mtime;
} net_stage_entry_t;

typedef struct
{
   net_stage_entry_t *items;
   size_t             count;
   size_t             capacity;
} net_stage_manifest_t;

typedef struct
{
   bool                 system_active;
   char                 remote_system_dir[PATH_MAX_LENGTH];
   char                 local_system_dir[PATH_MAX_LENGTH];

   bool                 save_active;
   char                 remote_save_dir[PATH_MAX_LENGTH];
   char                 local_save_dir[PATH_MAX_LENGTH];
   net_stage_manifest_t save_manifest;
} net_dir_stage_state_t;

static net_dir_stage_state_t net_stage_st;

bool net_dir_stage_is_network_path(const char *path)
{
   if (!path || !*path)
      return false;
#ifdef HAVE_SMBCLIENT
   if (string_starts_with_size(path, "smb://", STRLEN_CONST("smb://")))
      return true;
#endif
#ifdef HAVE_NFSCLIENT
   if (string_starts_with_size(path, "nfs://", STRLEN_CONST("nfs://")))
      return true;
#endif
   return false;
}

/* FNV-1a 64-bit hash for deterministic per-remote cache folder names. */
static uint64_t net_stage_fnv64(const char *s)
{
   uint64_t h = UINT64_C(14695981039346656037);
   if (!s)
      return h;
   while (*s)
   {
      h ^= (uint8_t)*s++;
      h *= UINT64_C(1099511628211);
   }
   return h;
}

static bool net_stage_is_temp_name(const char *name)
{
   size_t len;
   if (!name || !*name)
      return true;
   if (string_is_equal(name, ".") || string_is_equal(name, ".."))
      return true;
   len = strlen(name);
   if (string_ends_with_size(name, NET_STAGE_LOCAL_PART_EXT,
            len, STRLEN_CONST(NET_STAGE_LOCAL_PART_EXT)))
      return true;
   if (string_ends_with_size(name, NET_STAGE_REMOTE_TMP_EXT,
            len, STRLEN_CONST(NET_STAGE_REMOTE_TMP_EXT)))
      return true;
   return false;
}

static void net_stage_strip_trailing_slash(char *path)
{
   size_t len;
   if (!path)
      return;
   len = strlen(path);
   while (len > 1 && (path[len - 1] == '/' || path[len - 1] == '\\'))
   {
      /* Keep scheme:// intact. */
      if (len >= 3 && path[len - 2] == '/' && path[len - 3] == ':')
         break;
      path[--len] = '\0';
   }
}

static bool net_stage_join_url(char *out, size_t out_size,
      const char *base, const char *rel)
{
   size_t len;
   if (!out || !out_size || !base || !*base)
      return false;
   len = strlcpy(out, base, out_size);
   if (len >= out_size)
      return false;
   if (!rel || !*rel)
      return true;
   while (*rel == '/' || *rel == '\\')
      rel++;
   if (!*rel)
      return true;
   if (len > 0 && out[len - 1] != '/')
   {
      if (len + 1 >= out_size)
         return false;
      out[len++] = '/';
      out[len]   = '\0';
   }
   return strlcpy(out + len, rel, out_size - len) < out_size - len;
}

static int net_stage_stat_remote(const char *path, int64_t *size, int64_t *mtime)
{
   int flags;
   if (size)
      *size = 0;
   if (mtime)
      *mtime = 0;
   flags = retro_vfs_stat_64_impl(path, size);
   if (flags && mtime)
      retro_vfs_get_mtime_impl(path, mtime);
   return flags;
}

static bool net_stage_stat_local(const char *path, int64_t *size,
      int64_t *mtime, bool *is_dir)
{
   struct stat st;
   if (!path || !*path || stat(path, &st) != 0)
      return false;
   if (size)
      *size = (int64_t)st.st_size;
   if (mtime)
      *mtime = (int64_t)st.st_mtime;
   if (is_dir)
      *is_dir = S_ISDIR(st.st_mode);
   return true;
}

static void net_stage_set_local_mtime(const char *path, int64_t mtime)
{
   if (!path || mtime <= 0)
      return;
   {
#ifndef _WIN32
      struct utimbuf tb;
      tb.actime  = (time_t)mtime;
      tb.modtime = (time_t)mtime;
      utime(path, &tb);
#else
      struct _utimbuf tb;
      tb.actime  = (time_t)mtime;
      tb.modtime = (time_t)mtime;
      _utime(path, &tb);
#endif
   }
}

/* ---- Manifest helpers --------------------------------------------- */

static void net_stage_manifest_clear(net_stage_manifest_t *m)
{
   size_t i;
   if (!m)
      return;
   for (i = 0; i < m->count; i++)
      free(m->items[i].rel_path);
   free(m->items);
   m->items    = NULL;
   m->count    = 0;
   m->capacity = 0;
}

static net_stage_entry_t *net_stage_manifest_find(
      net_stage_manifest_t *m, const char *rel_path)
{
   size_t i;
   if (!m || !rel_path)
      return NULL;
   for (i = 0; i < m->count; i++)
   {
      if (string_is_equal(m->items[i].rel_path, rel_path))
         return &m->items[i];
   }
   return NULL;
}

static bool net_stage_manifest_set(net_stage_manifest_t *m,
      const char *rel_path, int64_t size, int64_t mtime)
{
   net_stage_entry_t *existing = net_stage_manifest_find(m, rel_path);
   if (existing)
   {
      existing->size  = size;
      existing->mtime = mtime;
      return true;
   }
   if (m->count == m->capacity)
   {
      size_t new_cap = m->capacity ? m->capacity * 2 : 32;
      net_stage_entry_t *grown = (net_stage_entry_t*)realloc(
            m->items, new_cap * sizeof(*grown));
      if (!grown)
         return false;
      m->items    = grown;
      m->capacity = new_cap;
   }
   m->items[m->count].rel_path = strdup(rel_path);
   if (!m->items[m->count].rel_path)
      return false;
   m->items[m->count].size  = size;
   m->items[m->count].mtime = mtime;
   m->count++;
   return true;
}

/* ---- File copy helpers -------------------------------------------- */

/* Copy one remote file to a local destination if missing or stale. */
static bool net_stage_pull_file(const char *remote_path, const char *local_path,
      int64_t remote_size, int64_t remote_mtime, bool *copied)
{
   int64_t local_size = 0, local_mtime = 0;
   bool local_is_dir = false;
   char parent_dir[PATH_MAX_LENGTH];
   char part_path[PATH_MAX_LENGTH];

   if (copied)
      *copied = false;

   if (net_stage_stat_local(local_path, &local_size, &local_mtime, &local_is_dir)
         && !local_is_dir)
   {
      if (local_size == remote_size
            && (remote_mtime <= 0 || local_mtime >= remote_mtime))
         return true;
   }

   fill_pathname_basedir(parent_dir, local_path, sizeof(parent_dir));
   if (*parent_dir && !path_is_directory(parent_dir) && !path_mkdir(parent_dir))
      return false;

   strlcpy(part_path, local_path, sizeof(part_path));
   if (strlcat(part_path, NET_STAGE_LOCAL_PART_EXT, sizeof(part_path))
         >= sizeof(part_path))
      return false;

   if (filestream_copy(remote_path, part_path) != 0
         || filestream_rename(part_path, local_path) != 0)
   {
      filestream_delete(part_path);
      return false;
   }

   if (remote_mtime > 0)
      net_stage_set_local_mtime(local_path, remote_mtime);

   if (copied)
      *copied = true;
   return true;
}

static bool net_stage_join_rel(char *out, size_t out_size,
      const char *prefix, const char *name)
{
   size_t len;
   if (!prefix || !*prefix)
      return strlcpy(out, name, out_size) < out_size;
   len = strlcpy(out, prefix, out_size);
   if (len + 1 >= out_size)
      return false;
   out[len++] = '/';
   out[len]   = '\0';
   return strlcpy(out + len, name, out_size - len) < out_size - len;
}

/* Recursively stage a remote directory into a local directory. */
static void net_stage_pull_dir(const char *remote_dir, const char *local_dir,
      unsigned depth, unsigned *files_seen, unsigned max_files,
      uint64_t *bytes_seen, uint64_t max_bytes, unsigned *copied_count)
{
   struct RDIR *dh;

   if (depth > NET_STAGE_MAX_DEPTH || *files_seen >= max_files)
      return;

   dh = retro_opendir(remote_dir);
   if (!dh)
      return;

   if (!path_is_directory(local_dir))
      path_mkdir(local_dir);

   while (retro_readdir(dh))
   {
      const char *name = retro_dirent_get_name(dh);
      bool is_dir      = retro_dirent_is_dir(dh, NULL);
      char child_remote[PATH_MAX_LENGTH];
      char child_local[PATH_MAX_LENGTH];

      if (net_stage_is_temp_name(name))
         continue;
      if (*files_seen >= max_files)
         break;

      if (!net_stage_join_url(child_remote, sizeof(child_remote), remote_dir, name))
         continue;
      fill_pathname_join_special(child_local, local_dir, name, sizeof(child_local));

      if (is_dir)
      {
         net_stage_pull_dir(child_remote, child_local, depth + 1,
               files_seen, max_files, bytes_seen, max_bytes, copied_count);
      }
      else
      {
         int64_t rsize = 0, rmtime = 0;
         int st_flags = net_stage_stat_remote(child_remote, &rsize, &rmtime);
         bool did_copy = false;
         if (!(st_flags & RETRO_VFS_STAT_IS_VALID)
               || (st_flags & RETRO_VFS_STAT_IS_DIRECTORY))
            continue;
         if (max_bytes > 0 && rsize > 0
               && *bytes_seen + (uint64_t)rsize > max_bytes)
            continue;
         (*files_seen)++;
         if (rsize > 0)
            *bytes_seen += (uint64_t)rsize;
         if (net_stage_pull_file(child_remote, child_local,
                  rsize, rmtime, &did_copy) && did_copy && copied_count)
            (*copied_count)++;
      }
   }

   retro_closedir(dh);
}

/* ---- System / BIOS staging ---------------------------------------- */

static bool net_stage_build_cache_subdir(char *out, size_t out_size,
      const char *cache_dir, const char *category, const char *remote_dir)
{
   char cat_dir[PATH_MAX_LENGTH];
   char hash_str[24];
   char norm[PATH_MAX_LENGTH];

   if (!cache_dir || !*cache_dir || !remote_dir || !*remote_dir)
      return false;

   strlcpy(norm, remote_dir, sizeof(norm));
   net_stage_strip_trailing_slash(norm);

   snprintf(hash_str, sizeof(hash_str), "%016llx",
         (unsigned long long)net_stage_fnv64(norm));
   fill_pathname_join_special(cat_dir, cache_dir, category, sizeof(cat_dir));
   fill_pathname_join_special(out, cat_dir, hash_str, out_size);

   return path_is_directory(out) || path_mkdir(out);
}

bool net_dir_stage_prepare_system(const char *remote_system_dir,
      const char *cache_dir, const core_info_t *core_info)
{
   char norm_remote[PATH_MAX_LENGTH];
   char local_dir[PATH_MAX_LENGTH];
   unsigned files_seen = 0, copied_count = 0;
   uint64_t bytes_seen = 0;
   size_t i;

   net_stage_st.system_active        = false;
   net_stage_st.remote_system_dir[0] = '\0';
   net_stage_st.local_system_dir[0]  = '\0';

   if (!net_dir_stage_is_network_path(remote_system_dir))
      return false;

   if (!cache_dir || !*cache_dir || net_dir_stage_is_network_path(cache_dir))
   {
      RARCH_WARN("[NetStage] Cannot stage network system directory \"%s\": "
            "local Cache Directory is not set.\n", remote_system_dir);
      return false;
   }

   strlcpy(norm_remote, remote_system_dir, sizeof(norm_remote));
   net_stage_strip_trailing_slash(norm_remote);

   if (!net_stage_build_cache_subdir(local_dir, sizeof(local_dir),
            cache_dir, "net_system", norm_remote))
   {
      RARCH_WARN("[NetStage] Failed to create local system staging dir under \"%s\".\n",
            cache_dir);
      return false;
   }

   if (core_info && core_info->firmware && core_info->firmware_count > 0)
   {
      /* Stage every declared firmware file (or directory) for the active core. */
      for (i = 0; i < core_info->firmware_count; i++)
      {
         const char *fw_rel = core_info->firmware[i].path;
         char remote_fw[PATH_MAX_LENGTH];
         char local_fw[PATH_MAX_LENGTH];
         int64_t rsize = 0, rmtime = 0;
         int st_flags;

         if (!fw_rel || !*fw_rel)
            continue;
         /* Reject parent traversal in third-party .info files. */
         if (strstr(fw_rel, ".."))
            continue;

         if (!net_stage_join_url(remote_fw, sizeof(remote_fw), norm_remote, fw_rel))
            continue;
         fill_pathname_join_special(local_fw, local_dir, fw_rel, sizeof(local_fw));

         st_flags = net_stage_stat_remote(remote_fw, &rsize, &rmtime);
         if (!(st_flags & RETRO_VFS_STAT_IS_VALID))
            continue;

         if (st_flags & RETRO_VFS_STAT_IS_DIRECTORY)
         {
            net_stage_pull_dir(remote_fw, local_fw, 0,
                  &files_seen, NET_STAGE_MAX_BIOS_FILES,
                  &bytes_seen, 0, &copied_count);
         }
         else
         {
            bool did_copy = false;
            files_seen++;
            if (net_stage_pull_file(remote_fw, local_fw,
                     rsize, rmtime, &did_copy) && did_copy)
               copied_count++;
         }
      }
   }

   strlcpy(net_stage_st.remote_system_dir, norm_remote,
         sizeof(net_stage_st.remote_system_dir));
   strlcpy(net_stage_st.local_system_dir, local_dir,
         sizeof(net_stage_st.local_system_dir));
   net_stage_st.system_active = true;

   RARCH_LOG("[NetStage] System directory \"%s\" staged to \"%s\" "
         "(%u checked, %u downloaded).\n",
         norm_remote, local_dir, files_seen, copied_count);
   return true;
}

const char *net_dir_stage_get_system_dir(void)
{
   return net_stage_st.system_active ? net_stage_st.local_system_dir : NULL;
}

/* ---- Core Save staging & write-back ------------------------------- */

/* Snapshot all regular files currently in @local_dir into @manifest. */
static void net_stage_snapshot_local(const char *root_dir, const char *rel_prefix,
      unsigned depth, net_stage_manifest_t *manifest)
{
   char scan_dir[PATH_MAX_LENGTH];
   struct RDIR *dh;

   if (depth > NET_STAGE_MAX_DEPTH)
      return;

   if (rel_prefix && *rel_prefix)
      fill_pathname_join_special(scan_dir, root_dir, rel_prefix, sizeof(scan_dir));
   else
      strlcpy(scan_dir, root_dir, sizeof(scan_dir));

   dh = retro_opendir(scan_dir);
   if (!dh)
      return;

   while (retro_readdir(dh))
   {
      const char *name = retro_dirent_get_name(dh);
      bool is_dir      = retro_dirent_is_dir(dh, NULL);
      char rel[PATH_MAX_LENGTH];
      char full[PATH_MAX_LENGTH];

      if (net_stage_is_temp_name(name))
         continue;

      if (!net_stage_join_rel(rel, sizeof(rel), rel_prefix, name))
         continue;

      fill_pathname_join_special(full, root_dir, rel, sizeof(full));

      if (is_dir)
         net_stage_snapshot_local(root_dir, rel, depth + 1, manifest);
      else
      {
         int64_t lsize = 0, lmtime = 0;
         bool ldir = false;
         if (net_stage_stat_local(full, &lsize, &lmtime, &ldir) && !ldir)
            net_stage_manifest_set(manifest, rel, lsize, lmtime);
      }
   }

   retro_closedir(dh);
}

static bool net_stage_name_matches_stem(const char *name, const char *stem)
{
   size_t stem_len;
   if (!stem || !*stem)
      return true;
   if (!name || !*name)
      return false;
   stem_len = strlen(stem);
   if (!string_starts_with_size(name, stem, stem_len))
      return false;
   return name[stem_len] == '\0' || name[stem_len] == '.';
}

bool net_dir_stage_prepare_save(const char *remote_save_dir,
      const char *cache_dir, const char *content_path_basename)
{
   char norm_remote[PATH_MAX_LENGTH];
   char local_dir[PATH_MAX_LENGTH];
   char content_stem[PATH_MAX_LENGTH];
   struct RDIR *dh;
   unsigned files_seen = 0, copied_count = 0;
   uint64_t bytes_seen = 0;

   /* Flush any prior staged save session before replacing it. */
   if (net_stage_st.save_active)
      net_dir_stage_flush_saves();

   net_stage_manifest_clear(&net_stage_st.save_manifest);
   net_stage_st.save_active        = false;
   net_stage_st.remote_save_dir[0] = '\0';
   net_stage_st.local_save_dir[0]  = '\0';

   if (!net_dir_stage_is_network_path(remote_save_dir))
      return false;

   if (!cache_dir || !*cache_dir || net_dir_stage_is_network_path(cache_dir))
   {
      RARCH_WARN("[NetStage] Cannot stage network save directory \"%s\": "
            "local Cache Directory is not set.\n", remote_save_dir);
      return false;
   }

   strlcpy(norm_remote, remote_save_dir, sizeof(norm_remote));
   net_stage_strip_trailing_slash(norm_remote);

   if (!net_stage_build_cache_subdir(local_dir, sizeof(local_dir),
            cache_dir, "net_saves", norm_remote))
   {
      RARCH_WARN("[NetStage] Failed to create local save staging dir under \"%s\".\n",
            cache_dir);
      return false;
   }

   content_stem[0] = '\0';
   if (content_path_basename && *content_path_basename)
   {
      const char *base = path_basename(content_path_basename);
      if (base && *base)
      {
         strlcpy(content_stem, base, sizeof(content_stem));
         path_remove_extension(content_stem);
      }
   }

   /* Pull existing save files matching this content stem plus subdirectories
    * (for cores like PPSSPP, Dolphin, Flycast that organize saves in folders). */
   dh = retro_opendir(norm_remote);
   if (dh)
   {
      while (retro_readdir(dh))
      {
         const char *name = retro_dirent_get_name(dh);
         bool is_dir      = retro_dirent_is_dir(dh, NULL);
         char child_remote[PATH_MAX_LENGTH];
         char child_local[PATH_MAX_LENGTH];

         if (net_stage_is_temp_name(name))
            continue;
         if (files_seen >= NET_STAGE_MAX_SAVE_FILES)
            break;
         if (!net_stage_join_url(child_remote, sizeof(child_remote), norm_remote, name))
            continue;
         fill_pathname_join_special(child_local, local_dir, name, sizeof(child_local));

         if (is_dir)
         {
            net_stage_pull_dir(child_remote, child_local, 1,
                  &files_seen, NET_STAGE_MAX_SAVE_FILES,
                  &bytes_seen, NET_STAGE_MAX_SAVE_BYTES, &copied_count);
         }
         else if (net_stage_name_matches_stem(name, content_stem))
         {
            int64_t rsize = 0, rmtime = 0;
            int st_flags = net_stage_stat_remote(child_remote, &rsize, &rmtime);
            bool did_copy = false;
            if (!(st_flags & RETRO_VFS_STAT_IS_VALID)
                  || (st_flags & RETRO_VFS_STAT_IS_DIRECTORY))
               continue;
            if (rsize > 0 && bytes_seen + (uint64_t)rsize > NET_STAGE_MAX_SAVE_BYTES)
               continue;
            files_seen++;
            if (rsize > 0)
               bytes_seen += (uint64_t)rsize;
            if (net_stage_pull_file(child_remote, child_local,
                     rsize, rmtime, &did_copy) && did_copy)
               copied_count++;
         }
      }
      retro_closedir(dh);
   }

   /* Record baseline of every local file present before the core runs so only
    * files created or modified by the core are uploaded back to the NAS. */
   net_stage_snapshot_local(local_dir, NULL, 0, &net_stage_st.save_manifest);

   strlcpy(net_stage_st.remote_save_dir, norm_remote,
         sizeof(net_stage_st.remote_save_dir));
   strlcpy(net_stage_st.local_save_dir, local_dir,
         sizeof(net_stage_st.local_save_dir));
   net_stage_st.save_active = true;

   RARCH_LOG("[NetStage] Save directory \"%s\" staged to \"%s\" "
         "(%u checked, %u downloaded).\n",
         norm_remote, local_dir, files_seen, copied_count);
   return true;
}

const char *net_dir_stage_get_save_dir(void)
{
   return net_stage_st.save_active ? net_stage_st.local_save_dir : NULL;
}

static bool net_stage_push_file(const char *local_path, const char *remote_path)
{
   char remote_parent[PATH_MAX_LENGTH];
   char remote_tmp[PATH_MAX_LENGTH];

   fill_pathname_basedir(remote_parent, remote_path, sizeof(remote_parent));
   net_stage_strip_trailing_slash(remote_parent);
   if (*remote_parent && !path_is_directory(remote_parent)
         && !path_mkdir(remote_parent))
      return false;

   strlcpy(remote_tmp, remote_path, sizeof(remote_tmp));
   if (strlcat(remote_tmp, NET_STAGE_REMOTE_TMP_EXT, sizeof(remote_tmp))
         >= sizeof(remote_tmp))
      return false;

   if (filestream_copy(local_path, remote_tmp) != 0
         || filestream_rename(remote_tmp, remote_path) != 0)
   {
      filestream_delete(remote_tmp);
      return false;
   }
   return true;
}

static void net_stage_flush_walk(const char *root_dir, const char *rel_prefix,
      unsigned depth, unsigned *uploaded, unsigned *failed)
{
   char scan_dir[PATH_MAX_LENGTH];
   struct RDIR *dh;

   if (depth > NET_STAGE_MAX_DEPTH)
      return;

   if (rel_prefix && *rel_prefix)
      fill_pathname_join_special(scan_dir, root_dir, rel_prefix, sizeof(scan_dir));
   else
      strlcpy(scan_dir, root_dir, sizeof(scan_dir));

   dh = retro_opendir(scan_dir);
   if (!dh)
      return;

   while (retro_readdir(dh))
   {
      const char *name = retro_dirent_get_name(dh);
      bool is_dir      = retro_dirent_is_dir(dh, NULL);
      char rel[PATH_MAX_LENGTH];
      char full_local[PATH_MAX_LENGTH];

      if (net_stage_is_temp_name(name))
         continue;

      if (!net_stage_join_rel(rel, sizeof(rel), rel_prefix, name))
         continue;

      fill_pathname_join_special(full_local, root_dir, rel, sizeof(full_local));

      if (is_dir)
         net_stage_flush_walk(root_dir, rel, depth + 1, uploaded, failed);
      else
      {
         int64_t lsize = 0, lmtime = 0;
         bool ldir = false;
         net_stage_entry_t *prev;
         char full_remote[PATH_MAX_LENGTH];

         if (!net_stage_stat_local(full_local, &lsize, &lmtime, &ldir) || ldir)
            continue;

         prev = net_stage_manifest_find(&net_stage_st.save_manifest, rel);
         if (prev && prev->size == lsize && prev->mtime == lmtime)
            continue;

         if (!net_stage_join_url(full_remote, sizeof(full_remote),
                  net_stage_st.remote_save_dir, rel))
         {
            (*failed)++;
            continue;
         }

         if (net_stage_push_file(full_local, full_remote))
         {
            net_stage_manifest_set(&net_stage_st.save_manifest, rel, lsize, lmtime);
            (*uploaded)++;
         }
         else
         {
            RARCH_ERR("[NetStage] Failed to sync save file \"%s\" -> \"%s\".\n",
                  full_local, full_remote);
            (*failed)++;
         }
      }
   }

   retro_closedir(dh);
}

bool net_dir_stage_flush_saves(void)
{
   unsigned uploaded = 0, failed = 0;

   if (!net_stage_st.save_active)
      return true;

   net_stage_flush_walk(net_stage_st.local_save_dir, NULL, 0, &uploaded, &failed);
   if (uploaded || failed)
      RARCH_LOG("[NetStage] Flushed staged saves to \"%s\" "
            "(%u uploaded, %u failed).\n",
            net_stage_st.remote_save_dir, uploaded, failed);
   return failed == 0;
}

void net_dir_stage_finish(void)
{
   if (net_stage_st.save_active)
      net_dir_stage_flush_saves();

   net_stage_manifest_clear(&net_stage_st.save_manifest);
   net_stage_st.save_active        = false;
   net_stage_st.remote_save_dir[0] = '\0';
   net_stage_st.local_save_dir[0]  = '\0';

   net_stage_st.system_active        = false;
   net_stage_st.remote_system_dir[0] = '\0';
   net_stage_st.local_system_dir[0]  = '\0';
}
