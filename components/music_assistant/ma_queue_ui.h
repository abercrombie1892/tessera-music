#pragma once

// Screen 3 "Warteschlange": scrollable list with tabs for the queue, playlists,
// radio stations and favourites.
// Everything is created in C++ inside the YAML ma_screen3 container.

#include "esphome/components/music_assistant/music_assistant.h"
#include "esphome/components/music_assistant/ma_widgets.h"

#include "esphome/components/lvgl/lvgl_esphome.h"
#include "esphome/components/music_assistant/ma_artwork.h"

#include <functional>

namespace esphome {
namespace music_assistant {
namespace ma_queue {

// Thumbnail downloaders, re-assigned to whichever rows are on screen.
static constexpr int THUMB_SLOTS = 8;

struct Hooks {
  std::function<void()> go_back;  // show screen 1
  std::function<void()> touched;  // clear the screensaver wake guard
};

void build(lv_obj_t *screen, MusicAssistant *client, const widgets::Fonts &fonts,
           artwork_image::ArtworkImage *const thumb_dl[THUMB_SLOTS],
           bool flat, bool square, Hooks hooks);  // flat: inside a player (square: the 4-inch one)
int tab();                           // the tab last shown
void leave();                        // the list closes: back to small pages
void shown(int tab = 0);             // screen became visible, on this tab (0 = queue)
void release();                      // dashboard closed: drop pending fetches
void refresh();                      // data changed
void tick(const char *clock_text);   // 1 s while visible: clock, covers

}  // namespace ma_queue
}  // namespace music_assistant
}  // namespace esphome
