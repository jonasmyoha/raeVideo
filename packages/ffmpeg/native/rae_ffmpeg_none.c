/* The FFmpeg package on Windows, where FFmpeg itself is not built yet: every
 * question gets the answer rae_ffmpeg.h gives for "not available", so a program
 * that uses the package builds and runs without FFmpeg's codecs. */
#include "rae_ffmpeg.h"

#include <string.h>

int64_t rae_ffmpeg_available(void) { return 0; }

void* rae_ffmpeg_backend_calls(void) { return 0; }

void* rae_ffmpeg_encoder_calls(void) { return 0; }

int64_t rae_ffmpeg_text(int64_t which, uint8_t* into, int64_t capacity) {
  static const char problem[] = "this package does not build FFmpeg on Windows yet";
  if (which != 4 || !into || capacity <= 0) return 0;
  int64_t length = (int64_t)strlen(problem);
  if (length > capacity) length = capacity;
  memcpy(into, problem, (size_t)length);
  return length;
}
