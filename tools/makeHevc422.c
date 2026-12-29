/* Makes tests/media/counterHevc422.mp4: HEVC 4:2:2, 8-bit, 128x64, 10 frames at
 * 29.97 fps, the frame counter as 16 cells at 3/4 of the height. Most graphics
 * cards do not decode 4:2:2 HEVC, so it is the file that must fall back to the
 * CPU (tests/codecs). No LGPL encoder writes it, so this does, in the simplest
 * way the format has: every frame is a keyframe and every 16x16 block holds its
 * samples as they are (pcm_flag). From the format's text (ITU-T H.265).
 *
 *   cc -O2 -o build/tools/makeHevc422 tools/makeHevc422.c
 *   build/tools/makeHevc422 tests/media/counterHevc422.mp4
 */
#include <stdint.h>
#include <stdio.h>
#include <string.h>

enum { WIDTH = 128, HEIGHT = 64, FRAMES = 10, BLOCK = 16, FRAME_TIME = 1001, TIMESCALE = 30000 };

typedef struct {
  uint8_t bytes[1 << 20];
  size_t size;
  int bits; /* bits used of the last byte, 0 when it is full */
} Output;

static void put_bit(Output* out, int bit) {
  if (out->bits == 0) out->bytes[out->size++] = 0;
  if (bit) out->bytes[out->size - 1] |= (uint8_t)(128 >> out->bits);
  out->bits = (out->bits + 1) & 7;
}

static void put(Output* out, int count, uint64_t value) {
  for (int i = count - 1; i >= 0; i--) put_bit(out, (int)((value >> i) & 1));
}

/* the format's variable-length number, ue(v) */
static void put_number(Output* out, unsigned value) {
  int length = 0;
  while (((value + 1) >> (length + 1)) != 0) length++;
  put(out, length, 0);
  put(out, length + 1, value + 1);
}

static void put_zeros_to_byte(Output* out) {
  while (out->bits) put_bit(out, 0);
}

static void put_end(Output* out) {
  put_bit(out, 1);
  put_zeros_to_byte(out);
}

/* the 48 bits after the compatibility flags: progressive frames, and the range
 * extensions profile "Main 4:2:2 10 Intra", which an 8-bit file is within */
static const uint64_t constraints = 0xB00000000000ull | (0x1A5ull << 35);

static void put_profile(Output* out) {
  put(out, 8, 4); /* profile space 0, main tier, profile 4: range extensions */
  put(out, 32, 0x08000000);
  put(out, 48, constraints);
  put(out, 8, 90); /* level 3 */
}

/* ---- the arithmetic coder, as far as these blocks need it -------------------- */
typedef struct {
  unsigned low, range;
  int first, outstanding;
} Coder;

static void coder_start(Coder* coder) {
  coder->low = 0;
  coder->range = 510;
  coder->first = 1;
  coder->outstanding = 0;
}

static void coder_put_bit(Coder* coder, Output* out, int bit) {
  if (coder->first) coder->first = 0;
  else put_bit(out, bit);
  for (; coder->outstanding > 0; coder->outstanding--) put_bit(out, !bit);
}

static void coder_shift(Coder* coder, Output* out) {
  while (coder->range < 256) {
    if (coder->low < 256) {
      coder_put_bit(coder, out, 0);
    } else if (coder->low >= 512) {
      coder->low -= 512;
      coder_put_bit(coder, out, 1);
    } else {
      coder->low -= 256;
      coder->outstanding++;
    }
    coder->range <<= 1;
    coder->low <<= 1;
  }
}

/* part_mode's "one block": always the likelier value, each time more likely.
 * The range is over 448 here, so one column of the format's table is enough. */
static void coder_put_whole_block(Coder* coder, Output* out, int* state) {
  static const uint8_t unlikely[] = {240, 227, 216, 205, 195, 185, 175, 166, 158, 150, 142,
                                     135, 128, 122, 116, 110, 104, 99,  94,  89,  85,  80,
                                     76,  72,  69,  65,  62,  59,  56,  53,  50,  48};
  coder->range -= unlikely[*state];
  if (*state < 31) (*state)++;
  coder_shift(coder, out);
}

static void coder_put_last(Coder* coder, Output* out, int last) {
  coder->range -= 2;
  if (last) {
    coder->low += coder->range;
    coder->range = 2;
    coder_shift(coder, out);
    coder_put_bit(coder, out, (coder->low >> 9) & 1);
    put(out, 2, ((coder->low >> 7) & 3) | 1);
  } else {
    coder_shift(coder, out);
  }
}

/* ---- the picture ---------------------------------------------------------------- */
static uint8_t luma_at(int frame, int x, int y) {
  if (y >= HEIGHT * 5 / 8 && y < HEIGHT * 15 / 16) {
    int cell = x * 16 / WIDTH;
    return (frame >> (15 - cell)) & 1 ? 235 : 16;
  }
  return (uint8_t)(40 + x);
}

static uint8_t chroma_at(int plane, int x, int y) {
  return (uint8_t)(plane == 0 ? 96 + x : 160 - y);
}

/* ---- the units of the stream ---------------------------------------------------- */
static Output raw, unit;

static void start_unit(int type) {
  memset(&raw, 0, sizeof(raw));
  put(&raw, 16, (uint64_t)(type << 9 | 1));
}

/* the unit with the 3 put in wherever two zeros and a small byte follow */
static void finish_unit(void) {
  memset(&unit, 0, sizeof(unit));
  int zeros = 0;
  for (size_t i = 0; i < raw.size; i++) {
    if (zeros >= 2 && raw.bytes[i] <= 3) {
      unit.bytes[unit.size++] = 3;
      zeros = 0;
    }
    unit.bytes[unit.size++] = raw.bytes[i];
    zeros = raw.bytes[i] == 0 ? zeros + 1 : 0;
  }
}

static void make_video_parameters(void) {
  start_unit(32);
  put(&raw, 4, 0);
  put(&raw, 2, 3);
  put(&raw, 6, 0);
  put(&raw, 3, 0);
  put(&raw, 1, 1);
  put(&raw, 16, 0xFFFF);
  put_profile(&raw);
  put(&raw, 1, 1);
  for (int i = 0; i < 3; i++) put_number(&raw, 0); /* one frame kept, none reordered */
  put(&raw, 6, 0);
  put_number(&raw, 0);
  put(&raw, 2, 0);
  put_end(&raw);
  finish_unit();
}

static void make_sequence_parameters(void) {
  start_unit(33);
  put(&raw, 4, 0);
  put(&raw, 3, 0);
  put(&raw, 1, 1);
  put_profile(&raw);
  put_number(&raw, 0);
  put_number(&raw, 2); /* 4:2:2 */
  put_number(&raw, WIDTH);
  put_number(&raw, HEIGHT);
  put(&raw, 1, 0);
  put_number(&raw, 0); /* 8 bits */
  put_number(&raw, 0);
  put_number(&raw, 4);
  put(&raw, 1, 1);
  for (int i = 0; i < 3; i++) put_number(&raw, 0);
  put_number(&raw, 1); /* blocks of 16x16 only */
  put_number(&raw, 0);
  put_number(&raw, 0);
  put_number(&raw, 2);
  put_number(&raw, 0);
  put_number(&raw, 0);
  put(&raw, 3, 0);
  put(&raw, 1, 1); /* blocks may hold their samples: 8 bits, 16x16, not filtered */
  put(&raw, 8, 0x77);
  put_number(&raw, 1);
  put_number(&raw, 0);
  put(&raw, 1, 1);
  put_number(&raw, 0);
  put(&raw, 3, 0);
  put(&raw, 1, 1); /* the colors: BT.709, limited range */
  put(&raw, 2, 0);
  put(&raw, 1, 1);
  put(&raw, 3, 5);
  put(&raw, 1, 0);
  put(&raw, 1, 1);
  put(&raw, 24, 0x010101);
  put(&raw, 7, 0); /* and nothing else of that part */
  put(&raw, 1, 0);
  put_end(&raw);
  finish_unit();
}

static void make_picture_parameters(void) {
  start_unit(34);
  put_number(&raw, 0);
  put_number(&raw, 0);
  put(&raw, 7, 0);
  put_number(&raw, 0);
  put_number(&raw, 0);
  put_number(&raw, 0);
  put(&raw, 3, 0);
  put_number(&raw, 0);
  put_number(&raw, 0);
  put(&raw, 7, 0);
  put(&raw, 3, 5); /* no deblocking */
  put(&raw, 2, 0);
  put_number(&raw, 0);
  put(&raw, 2, 0);
  put_end(&raw);
  finish_unit();
}

static void make_frame(int frame) {
  start_unit(19);
  put(&raw, 2, 2);
  put_number(&raw, 0);
  put_number(&raw, 2);
  put_number(&raw, 0);
  put_end(&raw);
  Coder coder;
  int state = 0;
  coder_start(&coder);
  for (int top = 0; top < HEIGHT; top += BLOCK) {
    for (int left = 0; left < WIDTH; left += BLOCK) {
      coder_put_whole_block(&coder, &raw, &state);
      coder_put_last(&coder, &raw, 1); /* pcm_flag */
      put_zeros_to_byte(&raw);
      for (int y = 0; y < BLOCK; y++) {
        for (int x = 0; x < BLOCK; x++) put(&raw, 8, luma_at(frame, left + x, top + y));
      }
      for (int plane = 0; plane < 2; plane++) {
        for (int y = 0; y < BLOCK; y++) {
          for (int x = 0; x < BLOCK / 2; x++) put(&raw, 8, chroma_at(plane, left / 2 + x, top + y));
        }
      }
      coder_start(&coder);
      coder_put_last(&coder, &raw, top + BLOCK == HEIGHT && left + BLOCK == WIDTH);
    }
  }
  put_zeros_to_byte(&raw); /* the coder's last bit was the unit's end bit */
  finish_unit();
}

/* ---- the MP4 ---------------------------------------------------------------------- */
static Output file;

static void number(int bytes, uint64_t value) { put(&file, bytes * 8, value); }

static void text(const char* name) {
  for (int i = 0; i < 4; i++) number(1, (uint8_t)name[i]);
}

static size_t box(const char* name) {
  size_t at = file.size;
  number(4, 0);
  text(name);
  return at;
}

static void end_box(size_t at) {
  size_t size = file.size - at;
  for (int i = 0; i < 4; i++) file.bytes[at + i] = (uint8_t)(size >> (24 - 8 * i));
}

static void zeros(int count) {
  for (int i = 0; i < count; i++) number(1, 0);
}

static void matrix(void) {
  static const uint32_t values[9] = {0x10000, 0, 0, 0, 0x10000, 0, 0, 0, 0x40000000};
  for (int i = 0; i < 9; i++) number(4, values[i]);
}

static void put_unit(int size_bytes) {
  number(size_bytes, unit.size);
  for (size_t i = 0; i < unit.size; i++) number(1, unit.bytes[i]);
}

static void put_configuration(void) {
  size_t at = box("hvcC");
  number(1, 1);
  number(1, 4);
  number(4, 0x08000000);
  number(6, constraints);
  number(1, 90);
  number(2, 0xF000);
  number(1, 0xFC);
  number(1, 0xFE); /* 4:2:2 */
  number(2, 0xF8F8);
  number(2, 0);
  number(1, 0x0F);
  number(1, 3);
  for (int type = 32; type < 35; type++) {
    if (type == 32) make_video_parameters();
    else if (type == 33) make_sequence_parameters();
    else make_picture_parameters();
    number(1, (uint64_t)(0x80 | type));
    number(2, 1);
    put_unit(2);
  }
  end_box(at);
}

int main(int count, char** arguments) {
  if (count < 2) {
    fprintf(stderr, "makeHevc422 <file.mp4>\n");
    return 1;
  }
  uint32_t sizes[FRAMES];
  size_t at = box("ftyp");
  text("isom");
  number(4, 512);
  text("isom");
  text("iso2");
  text("mp41");
  end_box(at);
  at = box("mdat");
  size_t data = file.size;
  for (int frame = 0; frame < FRAMES; frame++) {
    make_frame(frame);
    put_unit(4);
    sizes[frame] = (uint32_t)unit.size + 4;
  }
  end_box(at);
  size_t moov = box("moov");
  at = box("mvhd");
  zeros(12);
  number(4, TIMESCALE);
  number(4, FRAMES * FRAME_TIME);
  number(4, 0x10000);
  number(2, 0x100);
  zeros(10);
  matrix();
  zeros(24);
  number(4, 2);
  end_box(at);
  size_t trak = box("trak");
  at = box("tkhd");
  number(4, 3);
  zeros(8);
  number(4, 1);
  zeros(4);
  number(4, FRAMES * FRAME_TIME);
  zeros(16);
  matrix();
  number(4, WIDTH << 16);
  number(4, HEIGHT << 16);
  end_box(at);
  size_t mdia = box("mdia");
  at = box("mdhd");
  zeros(12);
  number(4, TIMESCALE);
  number(4, FRAMES * FRAME_TIME);
  number(2, 0x55C4);
  zeros(2);
  end_box(at);
  at = box("hdlr");
  zeros(8);
  text("vide");
  zeros(13);
  end_box(at);
  size_t minf = box("minf");
  at = box("vmhd");
  number(4, 1);
  zeros(8);
  end_box(at);
  size_t dinf = box("dinf");
  at = box("dref");
  zeros(4);
  number(4, 1);
  size_t url = box("url ");
  number(4, 1);
  end_box(url);
  end_box(at);
  end_box(dinf);
  size_t stbl = box("stbl");
  size_t stsd = box("stsd");
  zeros(4);
  number(4, 1);
  size_t entry = box("hvc1");
  zeros(6);
  number(2, 1);
  zeros(16);
  number(2, WIDTH);
  number(2, HEIGHT);
  number(4, 0x480000);
  number(4, 0x480000);
  zeros(4);
  number(2, 1);
  zeros(32);
  number(2, 24);
  number(2, 0xFFFF);
  put_configuration();
  at = box("colr");
  text("nclx");
  number(2, 1);
  number(2, 1);
  number(2, 1);
  number(1, 0);
  end_box(at);
  end_box(entry);
  end_box(stsd);
  at = box("stts");
  zeros(4);
  number(4, 1);
  number(4, FRAMES);
  number(4, FRAME_TIME);
  end_box(at);
  at = box("stsc");
  zeros(4);
  number(4, 1);
  number(4, 1);
  number(4, FRAMES);
  number(4, 1);
  end_box(at);
  at = box("stsz");
  zeros(8);
  number(4, FRAMES);
  for (int frame = 0; frame < FRAMES; frame++) number(4, sizes[frame]);
  end_box(at);
  at = box("stco");
  zeros(4);
  number(4, 1);
  number(4, data);
  end_box(at);
  end_box(stbl);
  end_box(minf);
  end_box(mdia);
  end_box(trak);
  end_box(moov);
  FILE* written = fopen(arguments[1], "wb");
  if (!written) {
    perror(arguments[1]);
    return 1;
  }
  size_t wrote = fwrite(file.bytes, 1, file.size, written);
  return fclose(written) != 0 || wrote != file.size;
}
