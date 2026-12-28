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

#ifndef __NET_DIR_STAGE_H
#define __NET_DIR_STAGE_H

#include <stddef.h>
#include <boolean.h>
#include <retro_common_api.h>

#include "../core_info.h"

RETRO_BEGIN_DECLS

/* Returns true when @path uses a network VFS scheme (smb:// or nfs://). */
bool net_dir_stage_is_network_path(const char *path);

/* Stage required BIOS / firmware files for the active core from a network
 * system directory (@remote_system_dir) into a local cache subfolder under
 * @cache_dir. Safe to call on local paths (clears active system staging and
 * returns false). Returns true when a staged local system directory is ready. */
bool net_dir_stage_prepare_system(const char *remote_system_dir,
      const char *cache_dir, const core_info_t *core_info);

/* Active local staged system directory, or NULL if system_directory is local
 * or staging was not prepared. */
const char *net_dir_stage_get_system_dir(void);

/* Stage core-managed saves from a network save directory (@remote_save_dir)
 * into a local cache subfolder under @cache_dir and record a baseline snapshot
 * for dirty-file detection on flush. @content_path_basename scopes flat save
 * folders to the current content's stem. Returns true when a staged local save
 * directory is ready. */
bool net_dir_stage_prepare_save(const char *remote_save_dir,
      const char *cache_dir, const char *content_path_basename);

/* Active local staged save directory, or NULL if savefile_dir is local or
 * staging was not prepared. */
const char *net_dir_stage_get_save_dir(void);

/* Upload any new or modified files from the staged local save directory back
 * to the remote network save directory using atomic temp-write + rename.
 * Returns true when no flush is needed or every dirty file synced cleanly. */
bool net_dir_stage_flush_saves(void);

/* Flush staged saves one final time and clear active staging state on core
 * unload. Cached BIOS files remain on disk for reuse on subsequent launches. */
void net_dir_stage_finish(void);

RETRO_END_DECLS

#endif /* __NET_DIR_STAGE_H */
