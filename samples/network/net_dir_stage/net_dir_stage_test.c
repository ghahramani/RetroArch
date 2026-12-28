/* Unit and live-NFS integration test for VFS mutating ops and net_dir_stage. */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include <file/file_path.h>
#include <retro_miscellaneous.h>
#include <streams/file_stream.h>
#include <vfs/vfs_implementation.h>
#include <string/stdstring.h>

#include "libretro-common/vfs/vfs_implementation_nfs.h"
#include "network/net_dir_stage.h"

/* Stubs for RetroArch logger */
#include <stdarg.h>
void RARCH_LOG(const char *fmt, ...)  { (void)fmt; }
void RARCH_WARN(const char *fmt, ...) { (void)fmt; }
void RARCH_ERR(const char *fmt, ...)  { (void)fmt; }

static int failures = 0;

#define CHECK(cond, msg) do { \
   if (!(cond)) { \
      fprintf(stderr, "FAIL [%s:%d]: %s\n", __FILE__, __LINE__, (msg)); \
      failures++; \
   } else { \
      printf("  ok: %s\n", (msg)); \
   } \
} while (0)

static void run_unit_tests(void)
{
   printf("== Unit tests ==\n");
   CHECK(net_dir_stage_is_network_path("nfs://192.168.60.25/bios"), "detects nfs://");
   CHECK(!net_dir_stage_is_network_path("/mnt/linux-games/Retro/bios"), "local path is not network");
   CHECK(!net_dir_stage_is_network_path(""), "empty path is not network");
   CHECK(!net_dir_stage_is_network_path(NULL), "NULL path is not network");

   /* Local path clears active state cleanly */
   CHECK(!net_dir_stage_prepare_system("/tmp", "/tmp", NULL), "local system dir does not activate staging");
   CHECK(net_dir_stage_get_system_dir() == NULL, "system staged dir NULL for local path");
   CHECK(!net_dir_stage_prepare_save("/tmp", "/tmp", "game.sfc"), "local save dir does not activate staging");
   CHECK(net_dir_stage_get_save_dir() == NULL, "save staged dir NULL for local path");
   CHECK(net_dir_stage_flush_saves(), "flush is no-op when inactive");

   /* Missing cache dir refuses network staging gracefully */
   CHECK(!net_dir_stage_prepare_system("nfs://192.168.60.25/bios", "", NULL),
         "network system dir without cache dir fails gracefully");
   CHECK(!net_dir_stage_prepare_save("nfs://192.168.60.25/saves", "", "game.sfc"),
         "network save dir without cache dir fails gracefully");

   /* Mixed network/local rename must be rejected */
   CHECK(retro_vfs_file_rename_impl("nfs://192.168.60.25/a", "/tmp/b") == -1,
         "mixed nfs->local rename rejected");
   CHECK(retro_vfs_file_rename_impl("/tmp/a", "nfs://192.168.60.25/b") == -1,
         "mixed local->nfs rename rejected");
}

static void run_live_nfs_tests(const char *server, const char *export_path)
{
   struct nfs_settings cfg;
   char base_url[256];
   char sub_dir[320];
   char file_a[384], file_b[384];
   char cache_dir[] = "/tmp/ra-net-stage-test-XXXXXX";
   char bios_url[512];
   const char *payload1 = "hello-retroarch-nfs-v1";
   const char *payload2 = "updated-atomic-save-payload-v2!";
   void *read_buf = NULL;
   int64_t read_len = 0;

   printf("== Live NFSv4 tests (%s:%s) ==\n", server, export_path);

   memset(&cfg, 0, sizeof(cfg));
   cfg.server_address = server;
   cfg.export_path    = export_path;
   cfg.timeout        = 10;
   cfg.num_contexts   = 2;
   cfg.version        = 4;
   CHECK(nfs_init_cfg(&cfg), "nfs_init_cfg");
   CHECK(nfs_probe_connection(), "nfs_probe_connection");

   snprintf(base_url, sizeof(base_url), "nfs://%s/.ra_vfs_test_tmp", server);
   snprintf(sub_dir, sizeof(sub_dir), "%s/nested/sub", base_url);
   snprintf(file_a, sizeof(file_a), "%s/test_a.bin", sub_dir);
   snprintf(file_b, sizeof(file_b), "%s/test_b.bin", sub_dir);

   /* 1. Recursive path_mkdir over NFS */
   CHECK(path_mkdir(sub_dir), "path_mkdir creates nested NFS directories");
   CHECK(path_is_directory(sub_dir), "path_is_directory sees created NFS dir");
   CHECK(retro_vfs_mkdir_nfs(sub_dir) == -2, "mkdir on existing NFS dir returns -2");

   /* 2. Write + readback + truncate + atomic rename + remove */
   CHECK(filestream_write_file(file_a, payload1, strlen(payload1)), "filestream_write_file over NFS");
   CHECK(filestream_read_file(file_a, &read_buf, &read_len) == 1
         && read_len == (int64_t)strlen(payload1)
         && memcmp(read_buf, payload1, (size_t)read_len) == 0,
         "filestream_read_file matches written NFS data");
   free(read_buf);
   read_buf = NULL;

   /* Truncate test */
   {
      RFILE *rf = filestream_open(file_a,
            RETRO_VFS_FILE_ACCESS_READ_WRITE | RETRO_VFS_FILE_ACCESS_UPDATE_EXISTING,
            RETRO_VFS_FILE_ACCESS_HINT_NONE);
      CHECK(rf != NULL, "open NFS file for truncate");
      if (rf)
      {
         CHECK(filestream_truncate(rf, 5) == 0, "filestream_truncate over NFS");
         filestream_close(rf);
      }
      CHECK(filestream_read_file(file_a, &read_buf, &read_len) == 1
            && read_len == 5 && memcmp(read_buf, "hello", 5) == 0,
            "truncated NFS file has expected 5 bytes");
      free(read_buf);
      read_buf = NULL;
   }

   /* Atomic rename (including overwrite of existing dest) */
   CHECK(filestream_write_file(file_b, "old", 3), "write initial dest file_b");
   CHECK(filestream_write_file(file_a, payload2, strlen(payload2)), "write new source file_a");
   CHECK(filestream_rename(file_a, file_b) == 0, "filestream_rename overwrites existing NFS file");
   CHECK(!path_is_valid(file_a), "old source removed after NFS rename");
   CHECK(filestream_read_file(file_b, &read_buf, &read_len) == 1
         && read_len == (int64_t)strlen(payload2)
         && memcmp(read_buf, payload2, (size_t)read_len) == 0,
         "renamed NFS file has new contents");
   free(read_buf);
   read_buf = NULL;

   /* 3. Stage BIOS from real NAS bios/ directory */
   CHECK(mkdtemp(cache_dir) != NULL, "create local temp cache dir");
   snprintf(bios_url, sizeof(bios_url), "nfs://%s/bios", server);
   {
      core_info_firmware_t fw[2];
      core_info_t info;
      char staged_fw[PATH_MAX_LENGTH];
      memset(fw, 0, sizeof(fw));
      memset(&info, 0, sizeof(info));
      fw[0].path = (char*)"32X_G_BIOS.BIN";
      fw[1].path = (char*)"../should_be_ignored.bin";
      info.firmware = fw;
      info.firmware_count = 2;

      CHECK(net_dir_stage_prepare_system(bios_url, cache_dir, &info),
            "net_dir_stage_prepare_system stages real NAS BIOS");
      CHECK(net_dir_stage_get_system_dir() != NULL, "staged system dir returned");
      fill_pathname_join_special(staged_fw, net_dir_stage_get_system_dir(),
            "32X_G_BIOS.BIN", sizeof(staged_fw));
      CHECK(path_is_valid(staged_fw), "32X_G_BIOS.BIN staged locally from NAS");
      /* Second call should hit cache cleanly */
      CHECK(net_dir_stage_prepare_system(bios_url, cache_dir, &info),
            "second prepare_system succeeds (cache hit)");
   }

   /* 4. Stage saves -> modify locally -> flush back to NAS -> verify remote! */
   {
      char local_new_save[PATH_MAX_LENGTH];
      char remote_new_save[384];
      const char *core_save_data = "PSX-MEMCARD-SAVE-DATA-12345";

      CHECK(net_dir_stage_prepare_save(sub_dir, cache_dir, "MyGame.chd"),
            "net_dir_stage_prepare_save activates");
      CHECK(net_dir_stage_get_save_dir() != NULL, "staged save dir returned");

      fill_pathname_join_special(local_new_save, net_dir_stage_get_save_dir(),
            "MyGame.mcr", sizeof(local_new_save));
      CHECK(filestream_write_file(local_new_save, core_save_data, strlen(core_save_data)),
            "core writes save file to local staged dir");

      CHECK(net_dir_stage_flush_saves(), "net_dir_stage_flush_saves uploads dirty file to NAS");

      snprintf(remote_new_save, sizeof(remote_new_save), "%s/MyGame.mcr", sub_dir);
      CHECK(filestream_read_file(remote_new_save, &read_buf, &read_len) == 1
            && read_len == (int64_t)strlen(core_save_data)
            && memcmp(read_buf, core_save_data, (size_t)read_len) == 0,
            "NAS received exact core save file after flush");
      free(read_buf);
      read_buf = NULL;

      net_dir_stage_finish();
      CHECK(net_dir_stage_get_save_dir() == NULL, "finish clears save staging");
      CHECK(net_dir_stage_get_system_dir() == NULL, "finish clears system staging");

      /* Cleanup remote test files */
      CHECK(filestream_delete(remote_new_save) == 0, "delete remote MyGame.mcr");
   }

   CHECK(filestream_delete(file_b) == 0, "delete remote test_b.bin");
   /* Remove test dirs bottom-up */
   {
      char mid_dir[320];
      snprintf(mid_dir, sizeof(mid_dir), "%s/nested", base_url);
      retro_vfs_file_remove_nfs(sub_dir);
      retro_vfs_file_remove_nfs(mid_dir);
      retro_vfs_file_remove_nfs(base_url);
   }
   nfs_shutdown();
}

int main(int argc, char **argv)
{
   run_unit_tests();
   if (argc == 4 && strcmp(argv[1], "--live-nfs") == 0)
      run_live_nfs_tests(argv[2], argv[3]);
   printf("Summary: %d failure(s)\n", failures);
   return failures ? 1 : 0;
}
