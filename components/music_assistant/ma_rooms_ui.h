#pragma once

// Screen 2 "Räume & Player": one row per (filtered) MA player. Everything is created in C++ inside the YAML ma_screen2 container.

#include "esphome/components/music_assistant/music_assistant.h"
#include "esphome/components/music_assistant/ma_widgets.h"

#include "esphome/components/lvgl/lvgl_esphome.h"
#include "esphome/components/music_assistant/ma_artwork.h"

#include <functional>

namespace esphome {
namespace music_assistant {
namespace ma_rooms {

static constexpr int MAX_CARDS = 9;    // rooms shown
static constexpr int COVER_SLOTS = 8;  // cover downloaders, shared by the cards that have media

using Fonts = widgets::Fonts;

struct Hooks {
  std::function<void()> go_back;  // show screen 1
  std::function<void()> touched;  // clear the screensaver wake guard
};

// flat: the 10-inch player's right column, else 720x720
void build(lv_obj_t *screen, MusicAssistant *client, const Fonts &fonts,
           artwork_image::ArtworkImage *const cover_dl[COVER_SLOTS], bool flat, bool square, Hooks hooks);
void refresh();                      // player data changed or screen shown
void set_playing_only(bool only);    // list just the rooms that play, to join one of them
bool playing_only();
void tick(const char *clock_text);   // 1 s while visible: clock + cover arrivals

}  // namespace ma_rooms
}  // namespace music_assistant
}  // namespace esphome
