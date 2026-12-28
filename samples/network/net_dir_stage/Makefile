ROOT   = ../../..
COMMON = $(ROOT)/libretro-common
CFLAGS ?= -O2 -g1 -Wall -Wextra -Wno-unused-parameter
CPPFLAGS += -I$(COMMON)/include -I$(ROOT) -DHAVE_NFSCLIENT -DHAVE_RETRONFS -D_GNU_SOURCE

SRC = net_dir_stage_test.c \
      $(ROOT)/network/net_dir_stage.c \
      $(COMMON)/net/net_nfs3.c \
      $(COMMON)/net/net_socket.c \
      $(COMMON)/net/net_compat.c \
      $(COMMON)/vfs/vfs_implementation_nfs.c \
      $(COMMON)/vfs/vfs_implementation.c \
      $(COMMON)/vfs/vfs_prefetch.c \
      $(COMMON)/streams/file_stream.c \
      $(COMMON)/file/retro_dirent.c \
      $(COMMON)/file/file_path.c \
      $(COMMON)/file/file_path_io.c \
      $(COMMON)/features/features_cpu.c \
      $(COMMON)/time/rtime.c \
      $(COMMON)/compat/compat_strl.c \
      $(COMMON)/compat/compat_strldup.c \
      $(COMMON)/compat/fopen_utf8.c \
      $(COMMON)/string/stdstring.c \
      $(COMMON)/string/rstrtod.c \
      $(COMMON)/encodings/encoding_utf.c

all: net_dir_stage_test

net_dir_stage_test: $(SRC)
	$(CC) $(CPPFLAGS) $(CFLAGS) $(SRC) -o $@

check: net_dir_stage_test
	./net_dir_stage_test

clean:
	rm -f net_dir_stage_test net_dir_stage_test.exe

.PHONY: all check clean
