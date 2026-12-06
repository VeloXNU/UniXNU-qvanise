/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <time.h>
#include <unistd.h>

#include "diskbench_spec.h"

#define BENCH_DIR "/data/local/tmp/nt01_diskbench"

static uint64_t now_ns(void)
{
  struct timespec ts;
  clock_gettime(CLOCK_MONOTONIC, &ts);
  return (uint64_t)ts.tv_sec * 1000000000ULL + (uint64_t)ts.tv_nsec;
}

static void emit_result(const char *test, uint32_t files, uint64_t bytes, uint32_t chunk,
                        uint64_t elapsed_ns, const char *mode, uint32_t errors)
{
  if (!elapsed_ns) elapsed_ns = 1;
  uint64_t ms = (elapsed_ns + 500000ULL) / 1000000ULL;
  uint64_t ops = (test[0] == 'w' && strstr(test, "small")) || (test[0] == 'r' && strstr(test, "small"))
                     ? files
                     : (bytes / (chunk ? chunk : 1));
  if (!ops) ops = 1;
  /* MB/s with 2 decimals using MiB? Standard decimal MB/s = bytes / (elapsed_ns / 1e3). */
  double secs = (double)elapsed_ns / 1e9;
  double mbps = ((double)bytes / (1024.0 * 1024.0)) / secs;
  uint64_t iops = (uint64_t)((double)ops / secs + 0.5);
  uint64_t avg_us = (elapsed_ns / 1000ULL) / ops;
  printf("NT01_DISKBENCH os=android test=%s files=%u bytes=%" PRIu64 " chunk=%u ms=%" PRIu64
         " mbps=%.2f iops=%" PRIu64 " avg_us=%" PRIu64 " mode=%s err=%u\n",
         test, files, bytes, chunk, ms, mbps, iops, avg_us, mode, errors);
  fflush(stdout);
}

static int fsync_dir(const char *path)
{
  int dfd = open(path, O_RDONLY | O_DIRECTORY);
  if (dfd < 0) return -1;
  int rc = fsync(dfd);
  close(dfd);
  return rc;
}

static int write_exact(int fd, const uint8_t *buf, size_t len)
{
  size_t off = 0;
  while (off < len) {
    ssize_t n = write(fd, buf + off, len - off);
    if (n <= 0) return -1;
    off += (size_t)n;
  }
  return 0;
}

static int read_exact(int fd, uint8_t *buf, size_t len)
{
  size_t off = 0;
  while (off < len) {
    ssize_t n = read(fd, buf + off, len - off);
    if (n <= 0) return -1;
    off += (size_t)n;
  }
  return 0;
}

static void cleanup_dir(void)
{
  char path[256];
  for (uint32_t i = 0; i < DISKBENCH_SMALL_COUNT; ++i) {
    snprintf(path, sizeof(path), BENCH_DIR "/s_%03u.bin", i);
    unlink(path);
  }
  for (uint32_t i = 0; i < DISKBENCH_SMALL_SYNC_COUNT; ++i) {
    snprintf(path, sizeof(path), BENCH_DIR "/ss_%03u.bin", i);
    unlink(path);
  }
  snprintf(path, sizeof(path), BENCH_DIR "/large.bin");
  unlink(path);
  rmdir(BENCH_DIR);
}

int main(void)
{
  uint8_t *small_buf = NULL;
  uint8_t *large_buf = NULL;
  if (posix_memalign((void **)&small_buf, 4096, DISKBENCH_SMALL_BYTES) != 0 ||
      posix_memalign((void **)&large_buf, 4096, DISKBENCH_LARGE_CHUNK) != 0) {
    fprintf(stderr, "posix_memalign failed\n");
    return 1;
  }

  cleanup_dir();
  if (mkdir(BENCH_DIR, 0755) != 0 && errno != EEXIST) {
    perror("mkdir");
    return 1;
  }

  /* 1. write_small: 500 x 4 KiB create/write/close + fsync dir + syncfs */
  {
    uint32_t errors = 0;
    char path[256];
    uint64_t t0 = now_ns();
    for (uint32_t i = 0; i < DISKBENCH_SMALL_COUNT; ++i) {
      snprintf(path, sizeof(path), BENCH_DIR "/s_%03u.bin", i);
      diskbench_fill_buffer(small_buf, DISKBENCH_SMALL_BYTES, i, 0);
      int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0644);
      if (fd < 0) {
        ++errors;
        continue;
      }
      if (write_exact(fd, small_buf, DISKBENCH_SMALL_BYTES) != 0) ++errors;
      close(fd);
    }
    int dfd = open(BENCH_DIR, O_RDONLY | O_DIRECTORY);
    if (dfd >= 0) {
      syncfs(dfd);
      fsync(dfd);
      close(dfd);
    }
    uint64_t dt = now_ns() - t0;
    emit_result("write_small", DISKBENCH_SMALL_COUNT,
                (uint64_t)DISKBENCH_SMALL_COUNT * DISKBENCH_SMALL_BYTES,
                DISKBENCH_SMALL_BYTES, dt, "syncfs", errors);
  }

  /* 2. write_small_sync: 100 x 4 KiB create/write/fsync/close */
  {
    uint32_t errors = 0;
    char path[256];
    uint64_t t0 = now_ns();
    for (uint32_t i = 0; i < DISKBENCH_SMALL_SYNC_COUNT; ++i) {
      snprintf(path, sizeof(path), BENCH_DIR "/ss_%03u.bin", i);
      diskbench_fill_buffer(small_buf, DISKBENCH_SMALL_BYTES, 1000U + i, 0);
      int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0644);
      if (fd < 0) {
        ++errors;
        continue;
      }
      if (write_exact(fd, small_buf, DISKBENCH_SMALL_BYTES) != 0 || fsync(fd) != 0) ++errors;
      close(fd);
    }
    fsync_dir(BENCH_DIR);
    uint64_t dt = now_ns() - t0;
    emit_result("write_small_sync", DISKBENCH_SMALL_SYNC_COUNT,
                (uint64_t)DISKBENCH_SMALL_SYNC_COUNT * DISKBENCH_SMALL_BYTES,
                DISKBENCH_SMALL_BYTES, dt, "fsync", errors);
  }

  /* 3. write_large: 64 MiB sequential in 128 KiB chunks (O_DIRECT if supported, else buffered+fsync) */
  {
    uint32_t errors = 0;
    const char *mode = "direct";
    char path[256];
    snprintf(path, sizeof(path), BENCH_DIR "/large.bin");
    int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC | O_DIRECT, 0644);
    if (fd < 0) {
      mode = "fsync";
      fd = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    }
    uint64_t t0 = now_ns();
    if (fd < 0) {
      ++errors;
    } else {
      for (uint64_t off = 0; off < DISKBENCH_LARGE_BYTES; off += DISKBENCH_LARGE_CHUNK) {
        diskbench_fill_buffer(large_buf, DISKBENCH_LARGE_CHUNK, 777U, off);
        ssize_t n = write(fd, large_buf, DISKBENCH_LARGE_CHUNK);
        if (n < 0 && errno == EINVAL && strcmp(mode, "direct") == 0) {
          close(fd);
          mode = "fsync";
          fd = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0644);
          t0 = now_ns();
          if (fd < 0 || write_exact(fd, large_buf, DISKBENCH_LARGE_CHUNK) != 0) {
            ++errors;
            break;
          }
          continue;
        }
        if (n != (ssize_t)DISKBENCH_LARGE_CHUNK) {
          if (n <= 0 || write_exact(fd, large_buf + n, DISKBENCH_LARGE_CHUNK - (size_t)n) != 0) {
            ++errors;
            break;
          }
        }
      }
      if (fd >= 0) {
        if (fsync(fd) != 0) ++errors;
        posix_fadvise(fd, 0, (off_t)DISKBENCH_LARGE_BYTES, POSIX_FADV_DONTNEED);
        close(fd);
      }
    }
    fsync_dir(BENCH_DIR);
    uint64_t dt = now_ns() - t0;
    emit_result("write_large", 1, DISKBENCH_LARGE_BYTES, DISKBENCH_LARGE_CHUNK, dt, mode, errors);
  }

  /* Evict page cache on small files before cold read_small */
  {
    char path[256];
    for (uint32_t i = 0; i < DISKBENCH_SMALL_COUNT; ++i) {
      snprintf(path, sizeof(path), BENCH_DIR "/s_%03u.bin", i);
      int fd = open(path, O_RDONLY);
      if (fd >= 0) {
        posix_fadvise(fd, 0, DISKBENCH_SMALL_BYTES, POSIX_FADV_DONTNEED);
        close(fd);
      }
    }
  }

  /* 4. read_small: cold O_DIRECT (fallback POSIX_FADV_DONTNEED) read of 500 x 4 KiB files */
  {
    uint32_t errors = 0;
    const char *mode = "direct";
    char path[256];
    uint64_t t0 = now_ns();
    for (uint32_t i = 0; i < DISKBENCH_SMALL_COUNT; ++i) {
      snprintf(path, sizeof(path), BENCH_DIR "/s_%03u.bin", i);
      int fd = open(path, O_RDONLY | O_DIRECT);
      if (fd < 0) {
        mode = "fadvise";
        fd = open(path, O_RDONLY);
        if (fd >= 0) posix_fadvise(fd, 0, DISKBENCH_SMALL_BYTES, POSIX_FADV_DONTNEED);
      }
      if (fd < 0) {
        ++errors;
        continue;
      }
      ssize_t n = read(fd, small_buf, DISKBENCH_SMALL_BYTES);
      if (n < 0 && errno == EINVAL && strcmp(mode, "direct") == 0) {
        close(fd);
        mode = "fadvise";
        fd = open(path, O_RDONLY);
        if (fd >= 0) {
          posix_fadvise(fd, 0, DISKBENCH_SMALL_BYTES, POSIX_FADV_DONTNEED);
          if (read_exact(fd, small_buf, DISKBENCH_SMALL_BYTES) != 0) ++errors;
        } else {
          ++errors;
        }
      } else if (n != (ssize_t)DISKBENCH_SMALL_BYTES) {
        ++errors;
      }
      if (small_buf[0] != diskbench_pattern_byte(i, 0)) ++errors;
      if (fd >= 0) close(fd);
    }
    uint64_t dt = now_ns() - t0;
    emit_result("read_small", DISKBENCH_SMALL_COUNT,
                (uint64_t)DISKBENCH_SMALL_COUNT * DISKBENCH_SMALL_BYTES,
                DISKBENCH_SMALL_BYTES, dt, mode, errors);
  }

  /* 5. read_large: cold O_DIRECT (fallback POSIX_FADV_DONTNEED) read of 64 MiB in 128 KiB chunks */
  {
    uint32_t errors = 0;
    const char *mode = "direct";
    char path[256];
    snprintf(path, sizeof(path), BENCH_DIR "/large.bin");
    int fd = open(path, O_RDONLY | O_DIRECT);
    if (fd < 0) {
      mode = "fadvise";
      fd = open(path, O_RDONLY);
      if (fd >= 0) posix_fadvise(fd, 0, (off_t)DISKBENCH_LARGE_BYTES, POSIX_FADV_DONTNEED);
    }
    uint64_t t0 = now_ns();
    if (fd < 0) {
      ++errors;
    } else {
      for (uint64_t off = 0; off < DISKBENCH_LARGE_BYTES; off += DISKBENCH_LARGE_CHUNK) {
        ssize_t n = read(fd, large_buf, DISKBENCH_LARGE_CHUNK);
        if (n < 0 && errno == EINVAL && strcmp(mode, "direct") == 0) {
          close(fd);
          mode = "fadvise";
          fd = open(path, O_RDONLY);
          if (fd >= 0) posix_fadvise(fd, 0, (off_t)DISKBENCH_LARGE_BYTES, POSIX_FADV_DONTNEED);
          t0 = now_ns();
          if (fd < 0 || read_exact(fd, large_buf, DISKBENCH_LARGE_CHUNK) != 0) {
            ++errors;
            break;
          }
        } else if (n != (ssize_t)DISKBENCH_LARGE_CHUNK) {
          if (n <= 0 || read_exact(fd, large_buf + n, DISKBENCH_LARGE_CHUNK - (size_t)n) != 0) {
            ++errors;
            break;
          }
        }
        if (large_buf[0] != diskbench_pattern_byte(777U, off)) ++errors;
      }
      if (fd >= 0) close(fd);
    }
    uint64_t dt = now_ns() - t0;
    emit_result("read_large", 1, DISKBENCH_LARGE_BYTES, DISKBENCH_LARGE_CHUNK, dt, mode, errors);
  }

  cleanup_dir();
  free(small_buf);
  free(large_buf);
  return 0;
}
