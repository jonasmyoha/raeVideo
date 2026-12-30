/* FFmpeg's own AAC-LC encoder as the video package's (RaeVideoAacCalls,
 * packages/video/native/rae_video.h), where there is no AudioToolbox. Part of
 * rae_ffmpeg_glue.c, which includes it once. */
typedef struct {
  int64_t version;
  int64_t (*open)(int64_t, int64_t, int64_t);
  int64_t (*priming)(int64_t);
  int64_t (*feed)(int64_t, float*, int64_t);
  int64_t (*pull)(int64_t, uint8_t*, int64_t, int64_t);
  void (*close)(int64_t);
} RaeFfmpegAacCalls;

typedef struct {
  AVCodecContext* context;
  AVPacket* packet;
  /* interleaved PCM fed and not encoded yet: `count` frames from `first` */
  float* pcm;
  int64_t first;
  int64_t count;
  int64_t capacity;
  int64_t sent;
  int finished;
} RaeFfmpegAac;

static void rae_ffmpeg_aac_close(int64_t handle) {
  RaeFfmpegAac* aac = (RaeFfmpegAac*)(intptr_t)handle;
  if (!aac) return;
  if (aac->packet) p_av_packet_free(&aac->packet);
  if (aac->context) p_avcodec_free_context(&aac->context);
  free(aac->pcm);
  free(aac);
}

static int64_t rae_ffmpeg_aac_open(int64_t sample_rate, int64_t channels, int64_t bit_rate) {
  if (!rae_ffmpeg_available()) return 0;
  const AVCodec* codec = p_avcodec_find_encoder_by_name("aac");
  RaeFfmpegAac* aac = codec ? (RaeFfmpegAac*)calloc(1, sizeof(RaeFfmpegAac)) : NULL;
  if (!aac) return 0;
  aac->context = p_avcodec_alloc_context3(codec);
  aac->packet = p_av_packet_alloc();
  if (aac->context && aac->packet) {
    aac->context->sample_fmt = AV_SAMPLE_FMT_FLTP;
    aac->context->sample_rate = (int)sample_rate;
    aac->context->time_base = (AVRational){1, (int)sample_rate};
    p_av_channel_layout_default(&aac->context->ch_layout, (int)channels);
    if (bit_rate > 0) aac->context->bit_rate = bit_rate;
    /* the AudioSpecificConfig goes in the file, not in the packets */
    aac->context->flags |= AV_CODEC_FLAG_GLOBAL_HEADER;
    if (p_avcodec_open2(aac->context, codec, NULL) >= 0) return (int64_t)(intptr_t)aac;
  }
  rae_ffmpeg_aac_close((int64_t)(intptr_t)aac);
  return 0;
}

static int64_t rae_ffmpeg_aac_priming(int64_t handle) {
  RaeFfmpegAac* aac = (RaeFfmpegAac*)(intptr_t)handle;
  return aac ? aac->context->initial_padding : -1;
}

static int64_t rae_ffmpeg_aac_feed(int64_t handle, float* samples, int64_t frames) {
  RaeFfmpegAac* aac = (RaeFfmpegAac*)(intptr_t)handle;
  if (!aac || !samples || frames < 0) return -1;
  size_t frame_bytes = (size_t)aac->context->ch_layout.nb_channels * sizeof(float);
  if (aac->first > 0) {
    memmove(aac->pcm, (uint8_t*)aac->pcm + (size_t)aac->first * frame_bytes, (size_t)aac->count * frame_bytes);
    aac->first = 0;
  }
  if (aac->count + frames > aac->capacity) {
    int64_t capacity = (aac->count + frames) * 2;
    float* grown = (float*)realloc(aac->pcm, (size_t)capacity * frame_bytes);
    if (!grown) return -1;
    aac->pcm = grown;
    aac->capacity = capacity;
  }
  memcpy((uint8_t*)aac->pcm + (size_t)aac->count * frame_bytes, samples, (size_t)frames * frame_bytes);
  aac->count += frames;
  return 0;
}

/* Gives the encoder `frames` frames of what was fed, one plane a channel */
static int rae_ffmpeg_aac_send(RaeFfmpegAac* aac, int64_t frames) {
  int channels = aac->context->ch_layout.nb_channels;
  AVFrame* frame = p_av_frame_alloc();
  if (!frame) return -1;
  frame->format = AV_SAMPLE_FMT_FLTP;
  frame->sample_rate = aac->context->sample_rate;
  frame->nb_samples = (int)frames;
  p_av_channel_layout_default(&frame->ch_layout, channels);
  frame->pts = aac->sent;
  int status = p_av_frame_get_buffer(frame, 0);
  if (status >= 0) {
    const float* from = aac->pcm + aac->first * channels;
    for (int channel = 0; channel < channels; channel++) {
      float* into = (float*)frame->extended_data[channel];
      for (int64_t i = 0; i < frames; i++) into[i] = from[i * channels + channel];
    }
    status = p_avcodec_send_frame(aac->context, frame);
  }
  p_av_frame_free(&frame);
  aac->first += frames;
  aac->count -= frames;
  aac->sent += frames;
  return status;
}

static int64_t rae_ffmpeg_aac_pull(int64_t handle, uint8_t* into, int64_t capacity, int64_t flush) {
  RaeFfmpegAac* aac = (RaeFfmpegAac*)(intptr_t)handle;
  if (!aac || !into) return -1;
  for (;;) {
    int status = p_avcodec_receive_packet(aac->context, aac->packet);
    if (status >= 0) {
      int64_t size = aac->packet->size;
      if (size <= capacity) memcpy(into, aac->packet->data, (size_t)size);
      p_av_packet_unref(aac->packet);
      return size <= capacity ? size : -1;
    }
    if (status == AVERROR_EOF) return 0;
    if (status != AVERROR(EAGAIN)) return status;
    int64_t whole = aac->context->frame_size;
    if (aac->count >= whole) {
      status = rae_ffmpeg_aac_send(aac, whole);
    } else if (!flush || aac->finished) {
      return 0;
    } else if (aac->count > 0) {
      status = rae_ffmpeg_aac_send(aac, aac->count);
    } else {
      status = p_avcodec_send_frame(aac->context, NULL);
      aac->finished = 1;
    }
    if (status < 0) return status;
  }
}

static const RaeFfmpegAacCalls g_rae_ffmpeg_aac_calls = {
    1, rae_ffmpeg_aac_open, rae_ffmpeg_aac_priming, rae_ffmpeg_aac_feed, rae_ffmpeg_aac_pull,
    rae_ffmpeg_aac_close,
};

void* rae_ffmpeg_aac_calls(void) {
  return rae_ffmpeg_available() ? (void*)&g_rae_ffmpeg_aac_calls : NULL;
}
