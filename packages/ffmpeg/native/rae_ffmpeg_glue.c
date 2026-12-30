/* The FFmpeg package's C (rae_ffmpeg.h). Platform reason: the codecs the
 * platforms do not decode (DNxHR, VP9 on a Mac, ...) are FFmpeg's to decode
 * (docs/design.md §3.3: no permissive decoder exists for most of them), and
 * FFmpeg is LGPL, so it is a shared library loaded at run time: a program that
 * does not use this package never links it, and one that does can have its
 * FFmpeg replaced (legal/NOTICE.md).
 *
 * The struct layouts (AVCodecContext, AVFrame, AVPacket) come from the headers
 * of the build this glue is compiled with; at load the libraries' major
 * versions must be those headers', or nothing is used. */
#include "rae_ffmpeg.h"

#if defined(_WIN32)
#include "rae_ffmpeg_windows.h"
#else
#include <dlfcn.h>
#include <sys/stat.h>
#include <unistd.h>
#endif
#include <errno.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#if defined(__APPLE__)
#include <mach-o/dyld.h>
#endif

#include <libavcodec/avcodec.h>
#include <libavutil/avutil.h>
#include <libavutil/buffer.h>
#include <libavutil/channel_layout.h>
#include <libavutil/hwcontext.h>
#include <libavutil/opt.h>
#include <libavutil/pixdesc.h>
#include <libavutil/pixfmt.h>

#ifndef RAE_FFMPEG_LIBRARY_DIR
#define RAE_FFMPEG_LIBRARY_DIR "."
#endif
#ifndef RAE_FFMPEG_LIBRARY_ENDING
#define RAE_FFMPEG_LIBRARY_ENDING "dylib"
#endif

/* The video package's struct (packages/video/native/rae_video.h), the same
 * layout under this file's own name so the two headers never meet */
typedef struct {
  int64_t version;
  int64_t (*open)(uint8_t*, int64_t, int64_t, uint8_t*, int64_t, int64_t, int64_t);
  int64_t (*decode)(int64_t, uint8_t*, int64_t, int64_t, int64_t, int64_t);
  int64_t (*next_frame)(int64_t);
  int64_t (*finish)(int64_t);
  void (*restart)(int64_t);
  int64_t (*on_graphics_card)(int64_t);
  int64_t (*leave_graphics_card)(int64_t);
  void (*close)(int64_t);
  int64_t (*frame_layout)(int64_t);
  int64_t (*frame_bit_depth)(int64_t);
  int64_t (*frame_sample)(int64_t);
  int64_t (*frame_time)(int64_t);
  int64_t (*frame_width)(int64_t);
  int64_t (*frame_height)(int64_t);
  int64_t (*frame_plane_bytes_per_row)(int64_t, int64_t);
  uint8_t* (*frame_plane_address)(int64_t, int64_t);
  int64_t (*frame_tags)(int64_t);
  void (*frame_release)(int64_t);
} RaeFfmpegBackendCalls;
#define RAE_FFMPEG_BACKEND_CALLS_VERSION 2

#define RAE_FFMPEG_FUNCTIONS(X)      \
  X(avutil, avutil_version)          \
  X(avutil, av_version_info)         \
  X(avutil, av_log_set_level)        \
  X(avutil, av_frame_alloc)          \
  X(avutil, av_frame_free)           \
  X(avutil, av_mallocz)              \
  X(avutil, av_frame_get_buffer)     \
  X(avutil, av_opt_set)              \
  X(avutil, av_channel_layout_default) \
  X(avutil, av_frame_copy_props)     \
  X(avutil, av_pix_fmt_desc_get)     \
  X(avutil, av_hwdevice_ctx_create)  \
  X(avutil, av_buffer_pool_init)     \
  X(avutil, av_buffer_pool_get)      \
  X(avutil, av_buffer_pool_uninit)   \
  X(avcodec, avcodec_version)        \
  X(avcodec, avcodec_configuration)  \
  X(avcodec, avcodec_license)        \
  X(avcodec, avcodec_find_decoder_by_name) \
  X(avcodec, avcodec_alloc_context3) \
  X(avcodec, avcodec_get_hw_config)  \
  X(avcodec, avcodec_flush_buffers)  \
  X(avcodec, avcodec_open2)          \
  X(avcodec, avcodec_free_context)   \
  X(avcodec, avcodec_send_packet)    \
  X(avcodec, avcodec_receive_frame)  \
  X(avcodec, av_packet_alloc)        \
  X(avcodec, av_packet_free)         \
  X(avcodec, av_packet_unref)        \
  X(avcodec, av_new_packet)          \
  X(avcodec, avcodec_find_encoder_by_name) \
  X(avcodec, avcodec_send_frame)     \
  X(avcodec, avcodec_receive_packet)

#define RAE_FFMPEG_DECLARE(library, name) static __typeof__(&name) p_##name;
RAE_FFMPEG_FUNCTIONS(RAE_FFMPEG_DECLARE)

static pthread_once_t g_rae_ffmpeg_once = PTHREAD_ONCE_INIT;
static int g_rae_ffmpeg_ready = 0;
static char g_rae_ffmpeg_problem[512] = "";

static char g_rae_ffmpeg_folder[1024] = "";

/* A library's file in a folder: libavcodec.62.dylib on macOS, avcodec-62.dll on
 * Windows, libavcodec.so.62 on Linux */
static void rae_ffmpeg_library_file(char* path, size_t size, const char* folder,
                                     const char* name, int major) {
#if defined(__APPLE__)
  snprintf(path, size, "%s/lib%s.%d.%s", folder, name, major, RAE_FFMPEG_LIBRARY_ENDING);
#elif defined(_WIN32)
  snprintf(path, size, "%s/%s-%d.%s", folder, name, major, RAE_FFMPEG_LIBRARY_ENDING);
#else
  snprintf(path, size, "%s/lib%s.%s.%d", folder, name, RAE_FFMPEG_LIBRARY_ENDING, major);
#endif
}

/* The folder a shipped app keeps them in: Contents/Frameworks of the .app the
 * program runs from (macOS), the folder of the program itself (Windows, Linux); "" when
 * the program is not in one */
static void rae_ffmpeg_bundle_folder(char* folder, size_t size) {
  folder[0] = 0;
  char program[1024];
#if defined(__APPLE__)
  uint32_t length = sizeof(program);
  if (_NSGetExecutablePath(program, &length) != 0) return;
#elif defined(_WIN32)
  if (!rae_ffmpeg_program_path(program, sizeof(program))) return;
#else
  ssize_t length = readlink("/proc/self/exe", program, sizeof(program) - 1);
  if (length <= 0) return;
  program[length] = 0;
#endif
  char* slash = strrchr(program, '/');
  if (!slash) return;
  *slash = 0;
#if defined(__APPLE__)
  /* .../Name.app/Contents/MacOS/program */
  size_t folderLength = strlen(program);
  const char* inBundle = "/Contents/MacOS";
  size_t inBundleLength = strlen(inBundle);
  if (folderLength < inBundleLength || strcmp(program + folderLength - inBundleLength, inBundle) != 0) {
    return;
  }
  program[folderLength - inBundleLength] = 0;
  snprintf(folder, size, "%s/Contents/Frameworks", program);
#else
  snprintf(folder, size, "%s", program);
#endif
}

#if !defined(_WIN32)
static int rae_ffmpeg_has_file(const char* path) {
  struct stat info;
  return stat(path, &info) == 0 && S_ISREG(info.st_mode);
}
#endif

static void* rae_ffmpeg_open_library(const char* folder, const char* name, int major) {
  char path[1024];
  rae_ffmpeg_library_file(path, sizeof(path), folder, name, major);
  void* library = dlopen(path, RTLD_NOW | RTLD_LOCAL);
  if (!library) {
    const char* reason = dlerror();
    snprintf(g_rae_ffmpeg_problem, sizeof(g_rae_ffmpeg_problem), "cannot load %s%s%s", path,
             reason ? ": " : "", reason ? reason : "");
  }
  return library;
}

/* Where the libraries come from, the first folder that has libavutil:
 * RAE_FFMPEG_LIBRARY_DIR when it is set, else the app bundle's Frameworks,
 * else the package's own build */
static void rae_ffmpeg_choose_folder(void) {
  char path[1024];
  const char* chosen = getenv("RAE_FFMPEG_LIBRARY_DIR");
  if (chosen && chosen[0]) {
    snprintf(g_rae_ffmpeg_folder, sizeof(g_rae_ffmpeg_folder), "%s", chosen);
    return;
  }
  char bundle[1024];
  rae_ffmpeg_bundle_folder(bundle, sizeof(bundle));
  if (bundle[0]) {
    rae_ffmpeg_library_file(path, sizeof(path), bundle, "avutil", LIBAVUTIL_VERSION_MAJOR);
    if (rae_ffmpeg_has_file(path)) {
      snprintf(g_rae_ffmpeg_folder, sizeof(g_rae_ffmpeg_folder), "%s", bundle);
      return;
    }
  }
  snprintf(g_rae_ffmpeg_folder, sizeof(g_rae_ffmpeg_folder), "%s", RAE_FFMPEG_LIBRARY_DIR);
}

static void rae_ffmpeg_load(void) {
  rae_ffmpeg_choose_folder();
  /* libavutil first: libavcodec names it (by the path its build gave it, or
   * @loader_path in a bundle, tools/bundleFfmpeg.sh), and the one already
   * loaded is used */
  void* avutil = rae_ffmpeg_open_library(g_rae_ffmpeg_folder, "avutil", LIBAVUTIL_VERSION_MAJOR);
  if (!avutil) return;
  void* avcodec = rae_ffmpeg_open_library(g_rae_ffmpeg_folder, "avcodec", LIBAVCODEC_VERSION_MAJOR);
  if (!avcodec) return;
  int ready = 1;
#define RAE_FFMPEG_LOAD(library, name)                       \
  p_##name = (__typeof__(&name))dlsym(library, #name);       \
  if (!p_##name) {                                           \
    ready = 0;                                               \
    snprintf(g_rae_ffmpeg_problem, sizeof(g_rae_ffmpeg_problem), "no %s in lib%s", #name, #library); \
  }
  RAE_FFMPEG_FUNCTIONS(RAE_FFMPEG_LOAD)
  if (ready && ((p_avcodec_version() >> 16) != LIBAVCODEC_VERSION_MAJOR ||
                (p_avutil_version() >> 16) != LIBAVUTIL_VERSION_MAJOR)) {
    snprintf(g_rae_ffmpeg_problem, sizeof(g_rae_ffmpeg_problem),
             "libavcodec %u / libavutil %u are not the majors %d / %d this glue was built for",
             p_avcodec_version() >> 16, p_avutil_version() >> 16, LIBAVCODEC_VERSION_MAJOR,
             LIBAVUTIL_VERSION_MAJOR);
    ready = 0;
  }
  /* its errors, not its remarks about a file, on the program's error output */
  if (ready) p_av_log_set_level(AV_LOG_ERROR);
  g_rae_ffmpeg_ready = ready;
}

int64_t rae_ffmpeg_available(void) {
  pthread_once(&g_rae_ffmpeg_once, rae_ffmpeg_load);
  return g_rae_ffmpeg_ready;
}

int64_t rae_ffmpeg_text(int64_t which, uint8_t* into, int64_t capacity) {
  const char* text = g_rae_ffmpeg_problem;
  if (which == 5) {
    if (!rae_ffmpeg_available()) return 0;
    text = g_rae_ffmpeg_folder;
  } else if (which != 4) {
    if (!rae_ffmpeg_available()) return 0;
    text = which == 1 ? p_avcodec_configuration()
         : which == 2 ? p_avcodec_license()
         : p_av_version_info();
  }
  if (!text || !into || capacity <= 0) return 0;
  int64_t length = (int64_t)strlen(text);
  if (length > capacity) length = capacity;
  memcpy(into, text, (size_t)length);
  return length;
}

/* ---- the decoder ------------------------------------------------------------
 * On Windows a codec FFmpeg can decode on the graphics card (H.264, HEVC) is
 * opened for it through D3D11 (NVIDIA, AMD, Intel) unless the caller says not
 * to. When the card does not take the stream (get_format is not offered it, or
 * the first packet fails), the same packet goes to FFmpeg's own decoder on the
 * CPU's threads: the caller sees no error, and on_graphics_card says which one
 * it is. */
#define RAE_FFMPEG_SOURCE_DEPTH 1
#define RAE_FFMPEG_NO_GRAPHICS_CARD 2


/* The frames this makes itself (from the graphics card, or from more than 8
 * bits) take their memory from a pool: a 4K frame is 12 MB, and new memory of
 * that size costs milliseconds a frame. A frame still held keeps the pool. */
typedef struct {
  AVBufferPool* pool;
  size_t size;
} RaeFfmpegFrames;

/* A frame of `like`'s size, time and colors; NULL when there is no memory */
static AVFrame* rae_ffmpeg_new_frame(RaeFfmpegFrames* frames, enum AVPixelFormat pixels, const AVFrame* like) {
  const AVPixFmtDescriptor* format = p_av_pix_fmt_desc_get(pixels);
  int two_planes = format->comp[1].plane == format->comp[2].plane;
  int bytes = format->comp[0].depth > 8 ? 2 : 1;
  int chroma_width = (like->width + (1 << format->log2_chroma_w) - 1) >> format->log2_chroma_w;
  int chroma_height = (like->height + (1 << format->log2_chroma_h) - 1) >> format->log2_chroma_h;
  /* a row of two-plane chroma is as long as a full row, one more when the width is odd */
  size_t luma_row = ((size_t)(like->width + 1) * bytes + 63) & ~(size_t)63;
  size_t chroma_row = ((size_t)chroma_width * (two_planes ? 2 : 1) * bytes + 63) & ~(size_t)63;
  size_t luma = luma_row * like->height;
  size_t chroma = chroma_row * chroma_height;
  size_t size = luma + chroma * (two_planes ? 1 : 2) + 64;
  if (!frames->pool || frames->size != size) {
    if (frames->pool) p_av_buffer_pool_uninit(&frames->pool);
    frames->pool = p_av_buffer_pool_init(size, NULL);
    frames->size = size;
  }
  AVFrame* frame = p_av_frame_alloc();
  if (!frame) return NULL;
  frame->buf[0] = frames->pool ? p_av_buffer_pool_get(frames->pool) : NULL;
  if (!frame->buf[0] || p_av_frame_copy_props(frame, like) < 0) {
    p_av_frame_free(&frame);
    return NULL;
  }
  frame->format = pixels;
  frame->width = like->width;
  frame->height = like->height;
  uint8_t* start = (uint8_t*)(((uintptr_t)frame->buf[0]->data + 63) & ~(uintptr_t)63);
  frame->data[0] = start;
  frame->linesize[0] = (int)luma_row;
  frame->data[1] = start + luma;
  frame->linesize[1] = (int)chroma_row;
  if (!two_planes) {
    frame->data[2] = start + luma + chroma;
    frame->linesize[2] = (int)chroma_row;
  }
  return frame;
}

/* Samples of more than 8 bits rounded to 8, `down` bits taken away: written so
 * that the compiler does many at a time */
static void rae_ffmpeg_row_to_8_bits(uint8_t* to, const uint16_t* from, int samples, int down) {
  for (int i = 0; i < samples; i++) {
    uint16_t rounded = (uint16_t)((uint16_t)(from[i] >> down) + (uint16_t)((from[i] >> (down - 1)) & 1));
    to[i] = (uint8_t)(rounded - (rounded >> 8)); /* 256 is 255 */
  }
}

#include "rae_ffmpeg_card.h"

typedef struct {
  const AVCodec* codec;
  AVCodecContext* context;
  AVPacket* packet;
  int width;
  int height;
  int reorder;
  int64_t flags;
  uint8_t* config;
  int64_t config_size;
  int started;     /* a packet was decoded */
  int on_card;     /* its frames come from the graphics card */
  int finished;    /* no packet follows */
  RaeFfmpegFrames frames;
#if defined(_WIN32)
  RaeFfmpegCard card;
#endif
} RaeFfmpegDecoder;

static void rae_ffmpeg_close(int64_t handle) {
  RaeFfmpegDecoder* decoder = (RaeFfmpegDecoder*)(intptr_t)handle;
  if (!decoder) return;
#if defined(_WIN32)
  rae_ffmpeg_card_close(&decoder->card);
#endif
  if (decoder->frames.pool) p_av_buffer_pool_uninit(&decoder->frames.pool);
  if (decoder->packet) p_av_packet_free(&decoder->packet);
  if (decoder->context) p_avcodec_free_context(&decoder->context);
  free(decoder->config);
  free(decoder);
}

#if defined(_WIN32)
/* FFmpeg asks which of the formats the stream can come in to use; its own
 * decoder's is the last one */
static enum AVPixelFormat rae_ffmpeg_choose_format(AVCodecContext* context,
                                                   const enum AVPixelFormat* formats) {
  RaeFfmpegDecoder* decoder = (RaeFfmpegDecoder*)context->opaque;
  enum AVPixelFormat last = AV_PIX_FMT_NONE;
  decoder->on_card = 0;
  for (int i = 0; formats[i] != AV_PIX_FMT_NONE; i++) {
    if (formats[i] == AV_PIX_FMT_D3D11) {
      decoder->on_card = 1;
      return formats[i];
    }
    last = formats[i];
  }
  return last;
}

static int rae_ffmpeg_codec_has_card(const AVCodec* codec) {
  for (int i = 0;; i++) {
    const AVCodecHWConfig* config = p_avcodec_get_hw_config(codec, i);
    if (!config) return 0;
    if (config->pix_fmt == AV_PIX_FMT_D3D11 &&
        (config->methods & AV_CODEC_HW_CONFIG_METHOD_HW_DEVICE_CTX)) return 1;
  }
}
#endif

/* Opens the decoder's context, for the graphics card or for the CPU. 1, or 0. */
static int rae_ffmpeg_open_context(RaeFfmpegDecoder* decoder, int card) {
#if defined(_WIN32)
  rae_ffmpeg_card_close(&decoder->card);
#endif
  if (decoder->context) p_avcodec_free_context(&decoder->context);
  decoder->on_card = 0;
  decoder->finished = 0;
  AVCodecContext* context = decoder->context = p_avcodec_alloc_context3(decoder->codec);
  if (!context) return 0;
  context->width = decoder->width;
  context->height = decoder->height;
  /* each frame carries its packet's sample number (AVPacket.opaque) */
  context->flags |= AV_CODEC_FLAG_COPY_OPAQUE | AV_CODEC_FLAG_OUTPUT_CORRUPT;
  /* how many frames may wait for one shown before them: the container knows,
   * and a decoder that guessed too few would drop frames */
  context->has_b_frames = decoder->reorder;
  if (decoder->config_size > 0) {
    context->extradata = (uint8_t*)p_av_mallocz((size_t)decoder->config_size + AV_INPUT_BUFFER_PADDING_SIZE);
    if (!context->extradata) return 0;
    memcpy(context->extradata, decoder->config, (size_t)decoder->config_size);
    context->extradata_size = (int)decoder->config_size;
  }
  if (card) {
#if defined(_WIN32)
    if (p_av_hwdevice_ctx_create(&context->hw_device_ctx, AV_HWDEVICE_TYPE_D3D11VA, NULL, NULL, 0) < 0) return 0;
    context->opaque = decoder;
    context->get_format = rae_ffmpeg_choose_format;
    context->thread_count = 1;
#else
    return 0;
#endif
  } else {
    /* a frame of H.264, HEVC or VP9 is often one slice, so whole frames are
     * decoded side by side; the others split a frame, and give it at once */
    int id = decoder->codec->id;
    context->thread_count = 0;
    context->thread_type = id == AV_CODEC_ID_H264 || id == AV_CODEC_ID_HEVC || id == AV_CODEC_ID_VP9
                               ? FF_THREAD_FRAME | FF_THREAD_SLICE
                               : FF_THREAD_SLICE;
  }
  return p_avcodec_open2(context, decoder->codec, NULL) >= 0;
}

static int64_t rae_ffmpeg_open(uint8_t* codec_z, int64_t width, int64_t height, uint8_t* config,
                               int64_t config_size, int64_t reorder, int64_t flags) {
  if (!rae_ffmpeg_available() || !codec_z) return 0;
  const AVCodec* codec = p_avcodec_find_decoder_by_name((const char*)codec_z);
  if (!codec) return 0;
  RaeFfmpegDecoder* decoder = (RaeFfmpegDecoder*)calloc(1, sizeof(RaeFfmpegDecoder));
  if (!decoder) return 0;
  decoder->codec = codec;
  decoder->width = (int)width;
  decoder->height = (int)height;
  decoder->reorder = (int)reorder;
  decoder->flags = flags;
  decoder->packet = p_av_packet_alloc();
  if (config && config_size > 0) {
    decoder->config = (uint8_t*)malloc((size_t)config_size);
    if (decoder->config) {
      memcpy(decoder->config, config, (size_t)config_size);
      decoder->config_size = config_size;
    }
  }
  int opened = 0;
#if defined(_WIN32)
  if (decoder->packet && !(flags & RAE_FFMPEG_NO_GRAPHICS_CARD) && rae_ffmpeg_codec_has_card(codec)) {
    opened = rae_ffmpeg_open_context(decoder, 1);
  }
#endif
  if (!decoder->packet || (!opened && !rae_ffmpeg_open_context(decoder, 0))) {
    rae_ffmpeg_close((int64_t)(intptr_t)decoder);
    return 0;
  }
  return (int64_t)(intptr_t)decoder;
}


/* A frame deeper than 8 bits as the caller takes it: 8 bits in the same planes,
 * or, asked for the source's depth, 4:2:0 and 4:2:2 as two planes of 16-bit
 * samples with the code in the top bits (P010 and its like). The frame itself
 * when it is one of those already; NULL when there is no memory. */
static AVFrame* rae_ffmpeg_fit_depth(RaeFfmpegDecoder* decoder, AVFrame* frame) {
  const AVPixFmtDescriptor* format = p_av_pix_fmt_desc_get((enum AVPixelFormat)frame->format);
  if (!format || format->nb_components < 3 || format->comp[0].depth <= 8 ||
      (format->flags & (AV_PIX_FMT_FLAG_RGB | AV_PIX_FMT_FLAG_BE | AV_PIX_FMT_FLAG_HWACCEL))) return frame;
  int depth = format->comp[0].depth;
  int two_planes = format->comp[1].plane == format->comp[2].plane;
  int half_width = format->log2_chroma_w == 1;
  int half_height = format->log2_chroma_h == 1;
  int deep = (decoder->flags & RAE_FFMPEG_SOURCE_DEPTH) && half_width && depth <= 12;
  if (deep && two_planes) return frame;
  enum AVPixelFormat target;
  if (deep) {
    target = half_height ? (depth == 10 ? AV_PIX_FMT_P010LE : AV_PIX_FMT_P012LE)
                         : (depth == 10 ? AV_PIX_FMT_P210LE : AV_PIX_FMT_P212LE);
  } else if (two_planes) {
    if (!half_width || !half_height) return frame;
    target = AV_PIX_FMT_NV12;
  } else {
    target = half_height ? AV_PIX_FMT_YUV420P : half_width ? AV_PIX_FMT_YUV422P : AV_PIX_FMT_YUV444P;
  }
  AVFrame* fitted = rae_ffmpeg_new_frame(&decoder->frames, target, frame);
  if (!fitted) return NULL;
  int chroma_width = half_width ? (frame->width + 1) / 2 : frame->width;
  int chroma_height = half_height ? (frame->height + 1) / 2 : frame->height;
  int up = 16 - depth;
  for (int plane = 0; plane < (two_planes ? 2 : 3); plane++) {
    int samples = plane == 0 ? frame->width : two_planes ? chroma_width * 2 : chroma_width;
    int rows = plane == 0 ? frame->height : chroma_height;
    for (int row = 0; row < rows; row++) {
      const uint16_t* from = (const uint16_t*)(frame->data[plane] + (ptrdiff_t)row * frame->linesize[plane]);
      if (!deep) {
        uint8_t* to = fitted->data[plane] + (ptrdiff_t)row * fitted->linesize[plane];
        /* the code is in the top bits of P010 and its like, else in the low ones */
        rae_ffmpeg_row_to_8_bits(to, from, samples, two_planes ? 8 : depth - 8);
      } else if (plane == 0) {
        uint16_t* to = (uint16_t*)(fitted->data[0] + (ptrdiff_t)row * fitted->linesize[0]);
        for (int i = 0; i < samples; i++) to[i] = (uint16_t)(from[i] << up);
      } else if (plane == 1) {
        const uint16_t* red = (const uint16_t*)(frame->data[2] + (ptrdiff_t)row * frame->linesize[2]);
        uint16_t* to = (uint16_t*)(fitted->data[1] + (ptrdiff_t)row * fitted->linesize[1]);
        for (int i = 0; i < samples; i++) {
          to[2 * i] = (uint16_t)(from[i] << up);
          to[2 * i + 1] = (uint16_t)(red[i] << up);
        }
      }
    }
  }
  p_av_frame_free(&frame);
  return fitted;
}

/* The next frame the decoder has ready, in memory and at the caller's depth; 0
 * when it needs another packet (or is finished), or a negative error */
static int64_t rae_ffmpeg_next_frame(int64_t handle) {
  RaeFfmpegDecoder* decoder = (RaeFfmpegDecoder*)(intptr_t)handle;
  if (!decoder) return -1;
  for (;;) {
#if defined(_WIN32)
    if (decoder->card.count == RAE_FFMPEG_CARD_COPIES) break;
#endif
    AVFrame* frame = p_av_frame_alloc();
    if (!frame) return -1;
    int status = p_avcodec_receive_frame(decoder->context, frame);
    if (status < 0) {
      p_av_frame_free(&frame);
      if (status != AVERROR(EAGAIN) && status != AVERROR_EOF) return status;
      if (!decoder->finished) return 0;
      break;
    }
#if defined(_WIN32)
    if (frame->format == AV_PIX_FMT_D3D11) {
      int asked = rae_ffmpeg_card_ask(&decoder->card, decoder->context, frame);
      p_av_frame_free(&frame);
      if (!asked) return -1;
      continue;
    }
#endif
    AVFrame* fitted = rae_ffmpeg_fit_depth(decoder, frame);
    if (fitted) return (int64_t)(intptr_t)fitted;
    p_av_frame_free(&frame);
    return -1;
  }
#if defined(_WIN32)
  if (decoder->card.count > 0) {
    AVFrame* frame = rae_ffmpeg_card_take(&decoder->card, &decoder->frames, decoder->context,
                                          (decoder->flags & RAE_FFMPEG_SOURCE_DEPTH) != 0);
    return frame ? (int64_t)(intptr_t)frame : -1;
  }
#endif
  return 0;
}
static int rae_ffmpeg_send(RaeFfmpegDecoder* decoder, uint8_t* bytes, int64_t size, int64_t time,
                           int64_t sample) {
  /* av_new_packet gives the padding FFmpeg's readers may read past the end */
  int status = p_av_new_packet(decoder->packet, (int)size);
  if (status < 0) return status;
  memcpy(decoder->packet->data, bytes, (size_t)size);
  decoder->packet->pts = time;
  decoder->packet->opaque = (void*)(intptr_t)sample;
  status = p_avcodec_send_packet(decoder->context, decoder->packet);
  p_av_packet_unref(decoder->packet);
  return status;
}

static int64_t rae_ffmpeg_decode(int64_t handle, uint8_t* bytes, int64_t size, int64_t time,
                                 int64_t timescale, int64_t sample) {
  (void)timescale;
  RaeFfmpegDecoder* decoder = (RaeFfmpegDecoder*)(intptr_t)handle;
  if (!decoder || !bytes || size <= 0) return -1;
  int status = rae_ffmpeg_send(decoder, bytes, size, time, sample);
  if (!decoder->started && decoder->context->hw_device_ctx && (status < 0 || !decoder->on_card)) {
    if (!rae_ffmpeg_open_context(decoder, 0)) return -1;
    status = rae_ffmpeg_send(decoder, bytes, size, time, sample);
  }
  if (status < 0) return status;
  decoder->started = 1;
  return rae_ffmpeg_next_frame(handle);
}

/* No packet follows: the frames still inside come out of next_frame */
static int64_t rae_ffmpeg_finish(int64_t handle) {
  RaeFfmpegDecoder* decoder = (RaeFfmpegDecoder*)(intptr_t)handle;
  if (!decoder) return -1;
  int status = p_avcodec_send_packet(decoder->context, NULL);
  decoder->finished = 1;
  return status == AVERROR_EOF ? 0 : status;
}

/* Drops what is inside: the next packet is a keyframe somewhere else */
static void rae_ffmpeg_restart(int64_t handle) {
  RaeFfmpegDecoder* decoder = (RaeFfmpegDecoder*)(intptr_t)handle;
  if (!decoder || !decoder->started) return;
#if defined(_WIN32)
  rae_ffmpeg_card_clear(&decoder->card);
#endif
  p_avcodec_flush_buffers(decoder->context);
  decoder->finished = 0;
}

static int64_t rae_ffmpeg_on_graphics_card(int64_t handle) {
  RaeFfmpegDecoder* decoder = (RaeFfmpegDecoder*)(intptr_t)handle;
  return decoder ? decoder->on_card : 0;
}

/* Decodes on the CPU from the next packet (a keyframe) on. 1, or 0. */
static int64_t rae_ffmpeg_leave_graphics_card(int64_t handle) {
  RaeFfmpegDecoder* decoder = (RaeFfmpegDecoder*)(intptr_t)handle;
  return decoder ? rae_ffmpeg_open_context(decoder, 0) : 0;
}

/* ---- frames (AVFrame) ---------------------------------------------------------- */
#define RAE_FFMPEG_FRAME(handle) ((AVFrame*)(intptr_t)(handle))

static int64_t rae_ffmpeg_frame_layout(int64_t handle) {
  switch (RAE_FFMPEG_FRAME(handle)->format) {
    case AV_PIX_FMT_NV12: case AV_PIX_FMT_P010LE: case AV_PIX_FMT_P012LE: return 1;
    case AV_PIX_FMT_YUV420P: case AV_PIX_FMT_YUVJ420P: return 2;
    case AV_PIX_FMT_YUV422P: case AV_PIX_FMT_YUVJ422P: return 3;
    case AV_PIX_FMT_YUV444P: case AV_PIX_FMT_YUVJ444P: return 4;
    case AV_PIX_FMT_P210LE: case AV_PIX_FMT_P212LE: return 5;
    default: return 0;
  }
}

static int64_t rae_ffmpeg_frame_bit_depth(int64_t handle) {
  const AVPixFmtDescriptor* format = p_av_pix_fmt_desc_get((enum AVPixelFormat)RAE_FFMPEG_FRAME(handle)->format);
  return format ? format->comp[0].depth : 8;
}

static int64_t rae_ffmpeg_frame_sample(int64_t handle) {
  return (int64_t)(intptr_t)RAE_FFMPEG_FRAME(handle)->opaque;
}

static int64_t rae_ffmpeg_frame_time(int64_t handle) { return RAE_FFMPEG_FRAME(handle)->pts; }

static int64_t rae_ffmpeg_frame_width(int64_t handle) { return RAE_FFMPEG_FRAME(handle)->width; }

static int64_t rae_ffmpeg_frame_height(int64_t handle) { return RAE_FFMPEG_FRAME(handle)->height; }

static int64_t rae_ffmpeg_frame_plane_bytes_per_row(int64_t handle, int64_t plane) {
  if (plane < 0 || plane >= AV_NUM_DATA_POINTERS) return 0;
  return RAE_FFMPEG_FRAME(handle)->linesize[plane];
}

static uint8_t* rae_ffmpeg_frame_plane_address(int64_t handle, int64_t plane) {
  if (plane < 0 || plane >= AV_NUM_DATA_POINTERS) return NULL;
  return RAE_FFMPEG_FRAME(handle)->data[plane];
}

/* matrix | primaries << 8 | transfer << 16 | full range << 24: FFmpeg's enums
 * are the H.273 code points the video package takes */
static int64_t rae_ffmpeg_frame_tags(int64_t handle) {
  const AVFrame* frame = RAE_FFMPEG_FRAME(handle);
  int full = frame->color_range == AVCOL_RANGE_JPEG || frame->format == AV_PIX_FMT_YUVJ420P ||
             frame->format == AV_PIX_FMT_YUVJ422P || frame->format == AV_PIX_FMT_YUVJ444P;
  return ((int64_t)(frame->colorspace & 255)) | ((int64_t)(frame->color_primaries & 255) << 8) |
         ((int64_t)(frame->color_trc & 255) << 16) | ((int64_t)full << 24);
}

static void rae_ffmpeg_frame_release(int64_t handle) {
  AVFrame* frame = RAE_FFMPEG_FRAME(handle);
  p_av_frame_free(&frame);
}

static const RaeFfmpegBackendCalls g_rae_ffmpeg_calls = {
    RAE_FFMPEG_BACKEND_CALLS_VERSION,
    rae_ffmpeg_open,
    rae_ffmpeg_decode,
    rae_ffmpeg_next_frame,
    rae_ffmpeg_finish,
    rae_ffmpeg_restart,
    rae_ffmpeg_on_graphics_card,
    rae_ffmpeg_leave_graphics_card,
    rae_ffmpeg_close,
    rae_ffmpeg_frame_layout,
    rae_ffmpeg_frame_bit_depth,
    rae_ffmpeg_frame_sample,
    rae_ffmpeg_frame_time,
    rae_ffmpeg_frame_width,
    rae_ffmpeg_frame_height,
    rae_ffmpeg_frame_plane_bytes_per_row,
    rae_ffmpeg_frame_plane_address,
    rae_ffmpeg_frame_tags,
    rae_ffmpeg_frame_release,
};

void* rae_ffmpeg_backend_calls(void) {
  return rae_ffmpeg_available() ? (void*)&g_rae_ffmpeg_calls : NULL;
}

/* ---- the encoder ------------------------------------------------------------
 * Frames come in as 8-bit planar Y'CbCr, the planes packed one after another
 * (video's RaeVideoEncoderCalls); packets are kept until the caller takes them.
 * The encode runs on the caller's thread and FFmpeg's own threads. */
typedef struct {
  int64_t version;
  int64_t (*open)(uint8_t*, uint8_t*, int64_t, int64_t, int64_t, int64_t, int64_t, int64_t);
  int64_t (*input_layout)(int64_t);
  int64_t (*encode)(int64_t, uint8_t*, int64_t);
  int64_t (*finish)(int64_t);
  int64_t (*packet_count)(int64_t);
  int64_t (*packet_info)(int64_t, int64_t*);
  int64_t (*take_packet)(int64_t, uint8_t*, int64_t);
  int64_t (*config_size)(int64_t, int64_t*);
  int64_t (*copy_config)(int64_t, uint8_t*, int64_t);
  void (*close)(int64_t);
} RaeFfmpegEncoderCalls;

typedef struct {
  uint8_t* bytes;
  int64_t size;
  int64_t time;
  int64_t decode_time;
  int64_t keyframe;
} RaeFfmpegPacket;

typedef struct {
  AVCodecContext* context;
  AVPacket* packet;
  int64_t layout;
  int64_t frame_duration;
  RaeFfmpegPacket* packets;
  int64_t count;
  int64_t capacity;
} RaeFfmpegEncoder;

static void rae_ffmpeg_encoder_close(int64_t handle) {
  RaeFfmpegEncoder* encoder = (RaeFfmpegEncoder*)(intptr_t)handle;
  if (!encoder) return;
  for (int64_t i = 0; i < encoder->count; i++) free(encoder->packets[i].bytes);
  free(encoder->packets);
  if (encoder->packet) p_av_packet_free(&encoder->packet);
  if (encoder->context) p_avcodec_free_context(&encoder->context);
  free(encoder);
}

/* What H.264 and HEVC are opened with: NVIDIA's encoder in its driver
 * (h264_nvenc, hevc_nvenc) or the one Windows has (h264_mf, hevc_mf). 4:2:0 at
 * 8 bits, no B-frames (a packet's decode time is its time), a keyframe at
 * least every 2 seconds, the parameter sets apart from the packets. */
static void rae_ffmpeg_encoder_set_up_h26x(AVCodecContext* context, const char* name,
                                           const char* profile, int64_t timescale, int64_t keyframe_interval,
                                           int64_t frame_duration) {
  context->max_b_frames = 0;
  context->flags |= AV_CODEC_FLAG_GLOBAL_HEADER;
  if (keyframe_interval <= 0) {
    int64_t frames = 2 * timescale / (frame_duration > 0 ? frame_duration : timescale / 30 + 1);
    context->gop_size = frames > 0 ? (int)frames : 1;
  }
  if (strstr(name, "_nvenc")) {
    p_av_opt_set(context->priv_data, "preset", "p5", 0);
    p_av_opt_set(context->priv_data, "rc", "vbr", 0);
    p_av_opt_set(context->priv_data, "profile", strncmp(name, "h264", 4) == 0 ? "high" : "main", 0);
    if (context->bit_rate > 0) {
      context->rc_max_rate = context->bit_rate * 3 / 2;
      context->rc_buffer_size = (int)(context->bit_rate < 500000000 ? context->bit_rate * 2 : 1000000000);
    }
  } else {
    /* "card": only an encoder of a graphics card (AMD's, Intel's), not Windows' software */
    if (strcmp(profile, "card") == 0) {
      p_av_opt_set(context->priv_data, "hw_encoding", "1", 0);
      context->pix_fmt = AV_PIX_FMT_NV12;
    }
    if (strncmp(name, "h264", 4) == 0) context->profile = AV_PROFILE_H264_HIGH;
  }
}

static int64_t rae_ffmpeg_encoder_open(uint8_t* encoder_z, uint8_t* profile_z, int64_t width,
                                       int64_t height, int64_t timescale, int64_t bit_rate,
                                       int64_t keyframe_interval,
                                       int64_t frame_duration) {
  if (!rae_ffmpeg_available() || !encoder_z) return 0;
  const AVCodec* codec = p_avcodec_find_encoder_by_name((const char*)encoder_z);
  if (!codec) return 0;
  RaeFfmpegEncoder* encoder = (RaeFfmpegEncoder*)calloc(1, sizeof(RaeFfmpegEncoder));
  if (!encoder) return 0;
  encoder->context = p_avcodec_alloc_context3(codec);
  encoder->packet = p_av_packet_alloc();
  if (!encoder->context || !encoder->packet) {
    rae_ffmpeg_encoder_close((int64_t)(intptr_t)encoder);
    return 0;
  }
  AVCodecContext* context = encoder->context;
  int dnxhd = strcmp((const char*)encoder_z, "dnxhd") == 0;
  int ffv1 = strcmp((const char*)encoder_z, "ffv1") == 0;
  encoder->frame_duration = frame_duration;
  /* DNxHR takes 4:2:2, the others are given 4:2:0 */
  encoder->layout = dnxhd ? 3 : 2;
  context->pix_fmt = dnxhd ? AV_PIX_FMT_YUV422P : AV_PIX_FMT_YUV420P;
  context->width = (int)width;
  context->height = (int)height;
  context->time_base = (AVRational){1, (int)timescale};
  if (frame_duration > 0) context->framerate = (AVRational){(int)timescale, (int)frame_duration};
  context->color_primaries = AVCOL_PRI_BT709;
  context->color_trc = AVCOL_TRC_BT709;
  context->colorspace = AVCOL_SPC_BT709;
  context->color_range = AVCOL_RANGE_MPEG;
  if (bit_rate > 0) context->bit_rate = bit_rate;
  if (keyframe_interval > 0) context->gop_size = (int)keyframe_interval;
  /* FFV1 keeps its configuration in extradata (MOV's glbl box) when asked to */
  if (ffv1) context->flags |= AV_CODEC_FLAG_GLOBAL_HEADER;
  if (profile_z && profile_z[0]) {
    p_av_opt_set(context->priv_data, "profile", (const char*)profile_z, 0);
  }
  /* threads: as many as the machine has; slices of a frame where the codec
   * splits one (DNxHR's macroblock rows, FFV1's slices), frames side by side
   * where it encodes them so (DNxHR). Frame threads hold packets back a few
   * frames: drain queues what comes out, and finish flushes the rest. */
  context->thread_count = 0;
  context->thread_type = FF_THREAD_SLICE | FF_THREAD_FRAME;
  if (ffv1) {
    /* FFV1 encodes slices in parallel only when the frame has several
     * (version 3, which also checksums each slice by default) */
    p_av_opt_set(context->priv_data, "slices", "24", 0);
    context->level = 3;
  } else if (!dnxhd) {
    rae_ffmpeg_encoder_set_up_h26x(context, (const char*)encoder_z, (const char*)profile_z, timescale, keyframe_interval, frame_duration);
  }
  if (p_avcodec_open2(context, codec, NULL) < 0) {
    rae_ffmpeg_encoder_close((int64_t)(intptr_t)encoder);
    return 0;
  }
  return (int64_t)(intptr_t)encoder;
}

static int64_t rae_ffmpeg_encoder_input_layout(int64_t handle) {
  RaeFfmpegEncoder* encoder = (RaeFfmpegEncoder*)(intptr_t)handle;
  return encoder ? encoder->layout : 0;
}

/* Moves every packet the encoder has into the queue */
static int64_t rae_ffmpeg_encoder_drain(RaeFfmpegEncoder* encoder) {
  for (;;) {
    int status = p_avcodec_receive_packet(encoder->context, encoder->packet);
    if (status == AVERROR(EAGAIN) || status == AVERROR_EOF) return 0;
    if (status < 0) return status;
    if (encoder->count == encoder->capacity) {
      int64_t capacity = encoder->capacity ? encoder->capacity * 2 : 16;
      RaeFfmpegPacket* grown =
          (RaeFfmpegPacket*)realloc(encoder->packets, (size_t)capacity * sizeof(RaeFfmpegPacket));
      if (!grown) return -1;
      encoder->packets = grown;
      encoder->capacity = capacity;
    }
    RaeFfmpegPacket* packet = &encoder->packets[encoder->count];
    packet->size = encoder->packet->size;
    packet->bytes = (uint8_t*)malloc(packet->size ? (size_t)packet->size : 1);
    memcpy(packet->bytes, encoder->packet->data, (size_t)packet->size);
    packet->time = encoder->packet->pts;
    packet->decode_time = encoder->packet->dts == AV_NOPTS_VALUE ? packet->time : encoder->packet->dts;
    packet->keyframe = (encoder->packet->flags & AV_PKT_FLAG_KEY) ? 1 : 0;
    encoder->count += 1;
    p_av_packet_unref(encoder->packet);
  }
}

static int64_t rae_ffmpeg_encoder_encode(int64_t handle, uint8_t* planes, int64_t time) {
  RaeFfmpegEncoder* encoder = (RaeFfmpegEncoder*)(intptr_t)handle;
  if (!encoder || !planes) return -1;
  AVCodecContext* context = encoder->context;
  AVFrame* frame = p_av_frame_alloc();
  if (!frame) return -1;
  frame->format = context->pix_fmt;
  frame->width = context->width;
  frame->height = context->height;
  frame->pts = time;
  frame->duration = encoder->frame_duration;
  frame->color_primaries = AVCOL_PRI_BT709;
  frame->color_trc = AVCOL_TRC_BT709;
  frame->colorspace = AVCOL_SPC_BT709;
  frame->color_range = AVCOL_RANGE_MPEG;
  int status = p_av_frame_get_buffer(frame, 0);
  if (status < 0) {
    p_av_frame_free(&frame);
    return status;
  }
  int chroma_width = (context->width + 1) / 2;
  int chroma_rows = encoder->layout == 2 ? 2 : 1;
  int chroma_height = (context->height + chroma_rows - 1) / chroma_rows;
  int widths[3] = {context->width, chroma_width, chroma_width};
  int heights[3] = {context->height, chroma_height, chroma_height};
  const uint8_t* source = planes;
  int interleaved = context->pix_fmt == AV_PIX_FMT_NV12; /* one plane of U, V, U, V ... */
  for (int plane = 0; plane < 3; plane++) {
    for (int row = 0; row < heights[plane]; row++) {
      if (plane > 0 && interleaved) {
        uint8_t* pairs = frame->data[1] + (size_t)row * (size_t)frame->linesize[1] + (plane - 1);
        for (int x = 0; x < chroma_width; x++) pairs[x * 2] = source[x];
        source += chroma_width;
        continue;
      }
      memcpy(frame->data[plane] + (size_t)row * (size_t)frame->linesize[plane], source, (size_t)widths[plane]);
      source += widths[plane];
    }
  }
  status = p_avcodec_send_frame(context, frame);
  p_av_frame_free(&frame);
  if (status < 0) return status;
  return rae_ffmpeg_encoder_drain(encoder);
}

static int64_t rae_ffmpeg_encoder_finish(int64_t handle) {
  RaeFfmpegEncoder* encoder = (RaeFfmpegEncoder*)(intptr_t)handle;
  if (!encoder) return -1;
  int status = p_avcodec_send_frame(encoder->context, NULL);
  if (status < 0 && status != AVERROR_EOF) return status;
  return rae_ffmpeg_encoder_drain(encoder);
}

static int64_t rae_ffmpeg_encoder_packet_count(int64_t handle) {
  RaeFfmpegEncoder* encoder = (RaeFfmpegEncoder*)(intptr_t)handle;
  return encoder ? encoder->count : 0;
}

static int64_t rae_ffmpeg_encoder_packet_info(int64_t handle, int64_t* out) {
  RaeFfmpegEncoder* encoder = (RaeFfmpegEncoder*)(intptr_t)handle;
  if (!encoder || !out || encoder->count == 0) return -1;
  out[0] = encoder->packets[0].size;
  out[1] = encoder->packets[0].time;
  out[2] = encoder->packets[0].decode_time;
  out[3] = encoder->packets[0].keyframe;
  return 0;
}

static int64_t rae_ffmpeg_encoder_take_packet(int64_t handle, uint8_t* into, int64_t capacity) {
  RaeFfmpegEncoder* encoder = (RaeFfmpegEncoder*)(intptr_t)handle;
  if (!encoder || !into || encoder->count == 0 || encoder->packets[0].size > capacity) return -1;
  int64_t size = encoder->packets[0].size;
  memcpy(into, encoder->packets[0].bytes, (size_t)size);
  free(encoder->packets[0].bytes);
  memmove(encoder->packets, encoder->packets + 1, (size_t)(encoder->count - 1) * sizeof(RaeFfmpegPacket));
  encoder->count -= 1;
  return size;
}

/* The extradata (FFV1's configuration), as MOV's 'glbl' box carries it */
static int64_t rae_ffmpeg_encoder_config_size(int64_t handle, int64_t* out) {
  RaeFfmpegEncoder* encoder = (RaeFfmpegEncoder*)(intptr_t)handle;
  if (out) out[0] = ((int64_t)'g' << 24) | ((int64_t)'l' << 16) | ((int64_t)'b' << 8) | (int64_t)'l';
  return encoder && encoder->context->extradata ? encoder->context->extradata_size : 0;
}

static int64_t rae_ffmpeg_encoder_copy_config(int64_t handle, uint8_t* into, int64_t capacity) {
  RaeFfmpegEncoder* encoder = (RaeFfmpegEncoder*)(intptr_t)handle;
  if (!encoder || !into || !encoder->context->extradata) return -1;
  int64_t size = encoder->context->extradata_size;
  if (size > capacity) return -1;
  memcpy(into, encoder->context->extradata, (size_t)size);
  return size;
}

static const RaeFfmpegEncoderCalls g_rae_ffmpeg_encoder_calls = {
    2,
    rae_ffmpeg_encoder_open,
    rae_ffmpeg_encoder_input_layout,
    rae_ffmpeg_encoder_encode,
    rae_ffmpeg_encoder_finish,
    rae_ffmpeg_encoder_packet_count,
    rae_ffmpeg_encoder_packet_info,
    rae_ffmpeg_encoder_take_packet,
    rae_ffmpeg_encoder_config_size,
    rae_ffmpeg_encoder_copy_config,
    rae_ffmpeg_encoder_close,
};

void* rae_ffmpeg_encoder_calls(void) {
  return rae_ffmpeg_available() ? (void*)&g_rae_ffmpeg_encoder_calls : NULL;
}

/* ---- the AAC encoder -------------------------------------------------------- */
#include "rae_ffmpeg_aac.h"
