#pragma once

// The 10-inch panel's backdrop: the cover sharp on the left, running out softly into a blurred and darkened copy of
// itself that fills the screen. Painted a row at a time into the caller's RGB565 buffer.

#include <cstdint>

#include "lvgl.h"

namespace esphome {
namespace music_assistant {
namespace ma_flat {

// Takes a copy of the cover (RGB565), so the loader may reuse its own pixels while the rows are painted.
bool prepare(const lv_image_dsc_t *cover, int width, int height);
// One row of the picture, `width` pixels.
void paint_row(uint16_t *row, int y);
// The same row without the cover, its first `width` pixels: lies over the cover while a list is open.
void paint_blur_row(uint16_t *row, int width, int y);
// The prepared cover (square, RGB565); nullptr before the first one.
const lv_image_dsc_t *cover();

}  // namespace ma_flat
}  // namespace music_assistant
}  // namespace esphome
