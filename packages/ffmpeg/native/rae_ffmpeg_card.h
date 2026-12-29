/* Frames from the graphics card to memory (Windows, D3D11). Platform reason:
 * the copy is the card's own to make, and only its driver can say when it is
 * done. Included by rae_ffmpeg_glue.c.
 *
 * The copy of a frame is asked for right after its decode, into a texture the
 * CPU can read, and read when RAE_FFMPEG_CARD_COPIES of them are asked for: by
 * then the card has finished the oldest and is busy with the others. Reading
 * each frame at once (av_hwframe_transfer_data) waits for its decode and copy
 * every time: a 4K frame took 12 ms that way, and 6.5 ms this way (RTX 3060,
 * docs/measurements.md). */
#ifndef RAE_FFMPEG_CARD_H
#define RAE_FFMPEG_CARD_H
#ifdef _WIN32

#define COBJMACROS
#include <libavutil/hwcontext_d3d11va.h>

#define RAE_FFMPEG_CARD_COPIES 3

typedef struct {
  ID3D11Texture2D* texture;
  D3D11_TEXTURE2D_DESC shape;
  AVFrame* properties; /* the frame's time, colors and size, without its picture */
} RaeFfmpegCardCopy;

typedef struct {
  RaeFfmpegCardCopy copies[RAE_FFMPEG_CARD_COPIES];
  int first;
  int count;
} RaeFfmpegCard;

/* Forgets the copies asked for (their textures are used again) */
static void rae_ffmpeg_card_clear(RaeFfmpegCard* card) {
  for (int i = 0; i < RAE_FFMPEG_CARD_COPIES; i++) {
    if (card->copies[i].properties) p_av_frame_free(&card->copies[i].properties);
  }
  card->first = 0;
  card->count = 0;
}

static void rae_ffmpeg_card_close(RaeFfmpegCard* card) {
  rae_ffmpeg_card_clear(card);
  for (int i = 0; i < RAE_FFMPEG_CARD_COPIES; i++) {
    if (card->copies[i].texture) ID3D11Texture2D_Release(card->copies[i].texture);
    card->copies[i].texture = NULL;
  }
}

static AVD3D11VADeviceContext* rae_ffmpeg_card_device(const AVCodecContext* context) {
  return (AVD3D11VADeviceContext*)((AVHWDeviceContext*)context->hw_device_ctx->data)->hwctx;
}

/* Asks the card for a copy of `frame`; 1, or 0 when it cannot give one */
static int rae_ffmpeg_card_ask(RaeFfmpegCard* card, const AVCodecContext* context, const AVFrame* frame) {
  AVD3D11VADeviceContext* device = rae_ffmpeg_card_device(context);
  RaeFfmpegCardCopy* copy = &card->copies[(card->first + card->count) % RAE_FFMPEG_CARD_COPIES];
  ID3D11Texture2D* from = (ID3D11Texture2D*)frame->data[0];
  D3D11_TEXTURE2D_DESC shape;
  ID3D11Texture2D_GetDesc(from, &shape);
  if (shape.Format != DXGI_FORMAT_NV12 && shape.Format != DXGI_FORMAT_P010) return 0;
  if (copy->texture && (copy->shape.Width != shape.Width || copy->shape.Height != shape.Height ||
                        copy->shape.Format != shape.Format)) {
    ID3D11Texture2D_Release(copy->texture);
    copy->texture = NULL;
  }
  if (!copy->texture) {
    shape.ArraySize = 1;
    shape.MipLevels = 1;
    shape.Usage = D3D11_USAGE_STAGING;
    shape.BindFlags = 0;
    shape.MiscFlags = 0;
    shape.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    if (FAILED(ID3D11Device_CreateTexture2D(device->device, &shape, NULL, &copy->texture))) {
      copy->texture = NULL;
      return 0;
    }
    copy->shape = shape;
  }
  copy->properties = p_av_frame_alloc();
  if (!copy->properties || p_av_frame_copy_props(copy->properties, frame) < 0) return 0;
  copy->properties->width = frame->width;
  copy->properties->height = frame->height;
  device->lock(device->lock_ctx);
  ID3D11DeviceContext_CopySubresourceRegion(device->device_context, (ID3D11Resource*)copy->texture, 0, 0, 0, 0,
                                            (ID3D11Resource*)from, (UINT)(intptr_t)frame->data[1], NULL);
  ID3D11DeviceContext_Flush(device->device_context);
  device->unlock(device->lock_ctx);
  card->count++;
  return 1;
}

/* The oldest copy, in a frame of the decoder's; NULL when the card failed */
static AVFrame* rae_ffmpeg_card_take(RaeFfmpegCard* card, RaeFfmpegFrames* frames,
                                     const AVCodecContext* context, int source_depth) {
  AVD3D11VADeviceContext* device = rae_ffmpeg_card_device(context);
  RaeFfmpegCardCopy* copy = &card->copies[card->first];
  int deep = copy->shape.Format == DXGI_FORMAT_P010;
  int keep = deep && source_depth;
  AVFrame* properties = copy->properties;
  copy->properties = NULL;
  card->first = (card->first + 1) % RAE_FFMPEG_CARD_COPIES;
  card->count--;
  AVFrame* frame = rae_ffmpeg_new_frame(frames, keep ? AV_PIX_FMT_P010LE : AV_PIX_FMT_NV12, properties);
  p_av_frame_free(&properties);
  if (!frame) return NULL;
  D3D11_MAPPED_SUBRESOURCE mapped;
  device->lock(device->lock_ctx);
  HRESULT status = ID3D11DeviceContext_Map(device->device_context, (ID3D11Resource*)copy->texture, 0,
                                           D3D11_MAP_READ, 0, &mapped);
  if (SUCCEEDED(status)) {
    int samples = (frame->width + 1) / 2 * 2;
    for (int plane = 0; plane < 2; plane++) {
      const uint8_t* from = (const uint8_t*)mapped.pData + (plane ? (size_t)mapped.RowPitch * copy->shape.Height : 0);
      int rows = plane ? (frame->height + 1) / 2 : frame->height;
      for (int row = 0; row < rows; row++) {
        const uint8_t* source = from + (size_t)row * mapped.RowPitch;
        uint8_t* to = frame->data[plane] + (ptrdiff_t)row * frame->linesize[plane];
        if (deep && !keep) rae_ffmpeg_row_to_8_bits(to, (const uint16_t*)source, samples, 8);
        else memcpy(to, source, (size_t)samples * (deep ? 2 : 1));
      }
    }
    ID3D11DeviceContext_Unmap(device->device_context, (ID3D11Resource*)copy->texture, 0);
  }
  device->unlock(device->lock_ctx);
  if (FAILED(status)) p_av_frame_free(&frame);
  return frame;
}

#endif
#endif
