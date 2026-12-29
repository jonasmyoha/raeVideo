/* What the video package's file calls need on Windows, included ahead of the
 * system headers. Platform reason: Windows' C library has no pread or pwrite,
 * and its off_t and st_size are 32 bits unless _FILE_OFFSET_BITS says 64 (a
 * video file is often over 2 GB). */
#ifndef RAE_VIDEO_WINDOWS_H
#define RAE_VIDEO_WINDOWS_H
#ifdef _WIN32

#ifndef _FILE_OFFSET_BITS
#define _FILE_OFFSET_BITS 64
#endif
#define WIN32_LEAN_AND_MEAN
#include <windows.h>

#include <errno.h>
#include <io.h>
#include <stdint.h>
#include <sys/types.h>

/* The position goes with each call, so threads can share one open file */
static inline OVERLAPPED rae_video_windows_at(int64_t offset) {
  OVERLAPPED at = {0};
  at.Offset = (DWORD)((uint64_t)offset & 0xffffffffu);
  at.OffsetHigh = (DWORD)((uint64_t)offset >> 32);
  return at;
}

static inline DWORD rae_video_windows_count(size_t count) {
  return count > 0x40000000u ? 0x40000000u : (DWORD)count;
}

static inline ssize_t pread(int file, void* into, size_t count, off_t offset) {
  OVERLAPPED at = rae_video_windows_at(offset);
  DWORD got = 0;
  if (ReadFile((HANDLE)_get_osfhandle(file), into, rae_video_windows_count(count), &got, &at)) return got;
  if (GetLastError() == ERROR_HANDLE_EOF) return 0;
  errno = EIO;
  return -1;
}

static inline ssize_t pwrite(int file, const void* bytes, size_t count, off_t offset) {
  OVERLAPPED at = rae_video_windows_at(offset);
  DWORD wrote = 0;
  if (WriteFile((HANDLE)_get_osfhandle(file), bytes, rae_video_windows_count(count), &wrote, &at)) return wrote;
  errno = GetLastError() == ERROR_DISK_FULL ? ENOSPC : EIO;
  return -1;
}

#endif
#endif
