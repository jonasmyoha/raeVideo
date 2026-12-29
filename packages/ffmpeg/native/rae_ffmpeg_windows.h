/* What the FFmpeg glue needs on Windows to load the .dll files. Platform
 * reason: Windows has LoadLibrary where the others have dlopen, and its paths
 * are UTF-16. */
#ifndef RAE_FFMPEG_WINDOWS_H
#define RAE_FFMPEG_WINDOWS_H
#ifdef _WIN32

#define WIN32_LEAN_AND_MEAN
#include <windows.h>

#include <stdio.h>

#define RTLD_NOW 0
#define RTLD_LOCAL 0

/* The library and the ones it names, which are looked for beside it */
static void* dlopen(const char* path, int flags) {
  (void)flags;
  wchar_t wide[1024];
  if (!MultiByteToWideChar(CP_UTF8, 0, path, -1, wide, 1024)) return NULL;
  for (wchar_t* at = wide; *at; at++) {
    if (*at == L'/') *at = L'\\';
  }
  return (void*)LoadLibraryExW(wide, NULL, LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR | LOAD_LIBRARY_SEARCH_DEFAULT_DIRS);
}

static void* dlsym(void* library, const char* name) {
  return (void*)GetProcAddress((HMODULE)library, name);
}

static const char* dlerror(void) {
  static char text[64];
  snprintf(text, sizeof(text), "Windows error %lu", GetLastError());
  return text;
}

/* The running program's path, with '/'; 1, or 0 */
static int rae_ffmpeg_program_path(char* path, int size) {
  wchar_t wide[1024];
  DWORD length = GetModuleFileNameW(NULL, wide, 1024);
  if (length == 0 || length >= 1024) return 0;
  if (!WideCharToMultiByte(CP_UTF8, 0, wide, -1, path, size, NULL, NULL)) return 0;
  for (char* at = path; *at; at++) {
    if (*at == '\\') *at = '/';
  }
  return 1;
}

static int rae_ffmpeg_has_file(const char* path) {
  wchar_t wide[1024];
  if (!MultiByteToWideChar(CP_UTF8, 0, path, -1, wide, 1024)) return 0;
  DWORD attributes = GetFileAttributesW(wide);
  return attributes != INVALID_FILE_ATTRIBUTES && !(attributes & FILE_ATTRIBUTE_DIRECTORY);
}

#endif
#endif
