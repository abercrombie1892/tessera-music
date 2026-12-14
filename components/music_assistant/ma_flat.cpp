#include "ma_flat.h"

#include <esp_heap_caps.h>

#include <algorithm>
#include <cstring>

namespace esphome {
namespace music_assistant {
namespace ma_flat {

static constexpr int SMALL_W = 40, SMALL_H = 25, BLUR_RADIUS = 3, BLUR_PASSES = 3;
static constexpr float DIM = 0.55f;
// Square glass: the cover is solid down to 44 % of the height and gone at 70 %; from 36 % it darkens under the words.
static constexpr float FADE_FROM = 0.44f, FADE_TO = 0.70f, SHADE_FROM = 0.36f, SHADE_TO = 0.66f, SHADE = 0.5f;
// The cover's box is 52 % of the screen wide; it stays solid to 64 % of that and is gone at its right edge.
static constexpr float COVER_WIDTH = 0.52f;
static constexpr float STOPS[][2] = {{0.64f, 1.0f},    {0.685f, 0.957f}, {0.73f, 0.844f},  {0.775f, 0.684f}, {0.82f, 0.5f},
                                     {0.865f, 0.316f}, {0.91f, 0.156f},  {0.955f, 0.043f}, {1.0f, 0.0f}};

static uint16_t *s_cover = nullptr;
static size_t s_capacity = 0;
static int s_side = 0, s_width = 0, s_height = 0;
static uint8_t s_small[SMALL_H][SMALL_W][3];
static lv_image_dsc_t s_dsc{};

struct Rgb {
  int r, g, b;
};

static Rgb unpack(uint16_t p) {
  return {((p >> 11) & 0x1F) * 255 / 31, ((p >> 5) & 0x3F) * 255 / 63, (p & 0x1F) * 255 / 31};
}

// Ordered dither: the dim gradients would band in RGB565.
static uint16_t pack(Rgb c, int x, int y) {
  static constexpr int BAYER[4][4] = {{0, 8, 2, 10}, {12, 4, 14, 6}, {3, 11, 1, 9}, {15, 7, 13, 5}};
  const int d = BAYER[y & 3][x & 3];
  const int r = std::min(255, c.r + d / 2), g = std::min(255, c.g + d / 4), b = std::min(255, c.b + d / 2);
  return uint16_t(((r >> 3) << 11) | ((g >> 2) << 5) | (b >> 3));
}

static float cover_alpha(float f) {
  if (f <= STOPS[0][0]) return 1.0f;
  for (int i = 1; i < 9; i++) {
    if (f > STOPS[i][0]) continue;
    const float t = (f - STOPS[i - 1][0]) / (STOPS[i][0] - STOPS[i - 1][0]);
    return STOPS[i - 1][1] + (STOPS[i][1] - STOPS[i - 1][1]) * t;
  }
  return 0.0f;
}

static void blur_pass(bool horizontal) {
  static uint8_t out[SMALL_H][SMALL_W][3];
  for (int y = 0; y < SMALL_H; y++)
    for (int x = 0; x < SMALL_W; x++) {
      int sum[3] = {0, 0, 0};
      for (int k = -BLUR_RADIUS; k <= BLUR_RADIUS; k++) {
        const int xx = horizontal ? std::clamp(x + k, 0, SMALL_W - 1) : x;
        const int yy = horizontal ? y : std::clamp(y + k, 0, SMALL_H - 1);
        for (int c = 0; c < 3; c++) sum[c] += s_small[yy][xx][c];
      }
      for (int c = 0; c < 3; c++) out[y][x][c] = sum[c] / (2 * BLUR_RADIUS + 1);
    }
  std::memcpy(s_small, out, sizeof(s_small));
}

static void make_small() {
  const int band = s_side * SMALL_H / SMALL_W, top = (s_side - band) / 2;
  for (int y = 0; y < SMALL_H; y++)
    for (int x = 0; x < SMALL_W; x++) {
      const Rgb c = unpack(s_cover[(top + y * band / SMALL_H) * s_side + x * s_side / SMALL_W]);
      s_small[y][x][0] = c.r * DIM, s_small[y][x][1] = c.g * DIM, s_small[y][x][2] = c.b * DIM;
    }
  for (int pass = 0; pass < BLUR_PASSES; pass++) {
    blur_pass(true);
    blur_pass(false);
  }
}

bool prepare(const lv_image_dsc_t *cover, int width, int height) {
  if (cover == nullptr || cover->data == nullptr || cover->header.cf != LV_COLOR_FORMAT_RGB565 ||
      cover->header.w < SMALL_W || cover->header.h < cover->header.w)
    return false;
  const int side = cover->header.w;
  const size_t bytes = size_t(side) * side * 2;
  if (s_capacity < bytes) {
    heap_caps_free(s_cover);
    s_cover = static_cast<uint16_t *>(heap_caps_malloc(bytes, MALLOC_CAP_SPIRAM));
    s_capacity = s_cover == nullptr ? 0 : bytes;
    if (s_cover == nullptr) return false;
  }
  const size_t stride = cover->header.stride != 0 ? cover->header.stride : side * 2;
  for (int y = 0; y < side; y++) std::memcpy(s_cover + y * side, cover->data + y * stride, side * 2);
  s_side = side, s_width = width, s_height = height;
  make_small();
  s_dsc.header.magic = LV_IMAGE_HEADER_MAGIC;
  s_dsc.header.cf = LV_COLOR_FORMAT_RGB565;
  s_dsc.header.w = s_dsc.header.h = side;
  s_dsc.header.stride = side * 2;
  s_dsc.data = reinterpret_cast<const uint8_t *>(s_cover);
  s_dsc.data_size = bytes;
  return true;
}

const lv_image_dsc_t *cover() { return s_dsc.data == nullptr ? nullptr : &s_dsc; }

// Bilinear in 8-bit fixed point.
static Rgb sample_small(int x, int y) {
  const int fx = x * (SMALL_W - 1) * 256 / (s_width - 1), fy = y * (SMALL_H - 1) * 256 / (s_height - 1);
  const int x0 = fx >> 8, y0 = fy >> 8, x1 = std::min(x0 + 1, SMALL_W - 1), y1 = std::min(y0 + 1, SMALL_H - 1);
  const int ax = fx & 255, ay = fy & 255;
  int out[3];
  for (int c = 0; c < 3; c++) {
    const int top = s_small[y0][x0][c] * (256 - ax) + s_small[y0][x1][c] * ax;
    const int bottom = s_small[y1][x0][c] * (256 - ax) + s_small[y1][x1][c] * ax;
    out[c] = (top * (256 - ay) + bottom * ay) >> 16;
  }
  return {out[0], out[1], out[2]};
}

// The cover as high as the screen, centred in its box (the sides are trimmed).
static Rgb sample_cover(int x, int y, int box) {
  const int inset = (s_height - box) / 2;
  const int fx = (x + inset) * (s_side - 1) * 256 / (s_height - 1), fy = y * (s_side - 1) * 256 / (s_height - 1);
  const int x0 = fx >> 8, y0 = fy >> 8, x1 = std::min(x0 + 1, s_side - 1), y1 = std::min(y0 + 1, s_side - 1);
  const int ax = fx & 255, ay = fy & 255;
  const Rgb a = unpack(s_cover[y0 * s_side + x0]), b = unpack(s_cover[y0 * s_side + x1]);
  const Rgb c = unpack(s_cover[y1 * s_side + x0]), d = unpack(s_cover[y1 * s_side + x1]);
  auto mix = [ax, ay](int p, int q, int r, int s) {
    return ((p * (256 - ax) + q * ax) * (256 - ay) + (r * (256 - ax) + s * ax) * ay) >> 16;
  };
  return {mix(a.r, b.r, c.r, d.r), mix(a.g, b.g, c.g, d.g), mix(a.b, b.b, c.b, d.b)};
}

static float smooth(float from, float to, float v) {
  const float t = std::clamp((v - from) / (to - from), 0.0f, 1.0f);
  return t * t * (3 - 2 * t);
}

static void paint_square_row(uint16_t *row, int y) {
  const float f = float(y) / s_height;
  const int alpha = int((1 - smooth(FADE_FROM, FADE_TO, f)) * 256);
  const int light = int((1 - SHADE * smooth(SHADE_FROM, SHADE_TO, f)) * 256);
  for (int x = 0; x < s_width; x++) {
    Rgb c = alpha < 256 ? sample_small(x, y) : Rgb{0, 0, 0};
    if (alpha > 0) {
      Rgb sharp = sample_cover(x, y, s_height);
      sharp = {sharp.r * light / 256, sharp.g * light / 256, sharp.b * light / 256};
      c = {c.r + (sharp.r - c.r) * alpha / 256, c.g + (sharp.g - c.g) * alpha / 256, c.b + (sharp.b - c.b) * alpha / 256};
    }
    row[x] = pack(c, x, y);
  }
}

void paint_row(uint16_t *row, int y) {
  if (s_width == s_height) {
    paint_square_row(row, y);
    return;
  }
  const int box = int(s_width * COVER_WIDTH);
  for (int x = 0; x < s_width; x++) {
    const int alpha = x < box ? int(cover_alpha(float(x) / box) * 256) : 0;
    Rgb c = alpha < 256 ? sample_small(x, y) : Rgb{0, 0, 0};
    if (alpha > 0) {
      const Rgb sharp = sample_cover(x, y, box);
      c = {c.r + (sharp.r - c.r) * alpha / 256, c.g + (sharp.g - c.g) * alpha / 256, c.b + (sharp.b - c.b) * alpha / 256};
    }
    row[x] = pack(c, x, y);
  }
}

void paint_blur_row(uint16_t *row, int width, int y) {
  for (int x = 0; x < width; x++) row[x] = pack(sample_small(x, y), x, y);
}

}  // namespace ma_flat
}  // namespace music_assistant
}  // namespace esphome
