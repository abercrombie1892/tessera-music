#include "ma_queue_ui.h"
#include "ma_theme.h"

#include "esphome/core/hal.h"
#include "esphome/core/log.h"

#include <algorithm>
#include <esp_heap_caps.h>
#include <cstring>
#include <cctype>

namespace esphome {
namespace music_assistant {
namespace ma_queue {

using namespace theme;
using namespace widgets;

static const char *const TAG = "ma_queue";

// 720x720: full-width tabs and list. Flat: inside the 10-inch player. The playing row is highlighted in both.
struct Geometry {
  int list_x, list_y, list_w, list_h, row_h, row_step, thumb;
  int thumb_x, text_x, text_w;
  int seg_x, seg_y, seg_w, seg_h;
  int back_x, back_y, back_size, title_x, title_w, clock_x;
  int scrub_x, scrub_w;  // the strip right of the list that slides through it
  bool flat = false;     // inside a player: pills and a headline instead of the topbar
  bool square = false;   // the 4-inch player: headline and pills share one line
};
static constexpr Geometry COMPACT{20, 156, 632, 548, 64, 70, 44,
                                  54, 112, 420,
                                  20, 88, 680, 52,
                                  20, 20, 52, 86, 380, 500,
                                  662, 44};
// 620 x 596, right of the player's cover
static constexpr Geometry FLAT{0, 122, 560, 474, 80, 84, 64,
                               4, 84, 386,
                               0, 0, 560, 56,
                               0, 0, 0, 0, 560, 0,
                               572, 48, true};
// 672 x 490, between the 4-inch player's head and its keys
static constexpr Geometry SQUARE{0, 62, 620, 428, 80, 84, 64,
                                 4, 84, 446,
                                 0, 0, 672, 52,
                                 0, 0, 0, 0, 480, 0,
                                 624, 48, true, true};
static Geometry G = COMPACT;
// queue: up to MAX_QUEUE_ROWS; library lists: two pages (rows live in PSRAM)
static constexpr int MAX_ROWS = 2 * MusicAssistant::LIBRARY_PAGE;
static constexpr int PAGE = 20;
static constexpr uint32_t COL_CURRENT_TITLE = 0xF7B98C;

// Cache and rows key thumbnails by a hash of the URL: URL strings would sit
// in internal RAM (96 of them ~13 KB), the pixels themselves are in PSRAM.
static uint32_t url_key(const std::string &url) {
  if (url.empty()) return 0;
  uint32_t h = 2166136261u;  // FNV-1a
  for (unsigned char c : url) h = (h ^ c) * 16777619u;
  return h != 0 ? h : 1;
}

struct Row {
  lv_obj_t *root = nullptr, *num = nullptr, *cover = nullptr, *cover_ph = nullptr;
  lv_obj_t *title = nullptr, *artist = nullptr, *dur = nullptr;
  uint32_t cover_key = 0;   // cached thumbnail shown in this row (0 = placeholder)
  int current = -1;         // tri-state so the first refresh always styles
};

// Decoded thumbnails are copied into a PSRAM cache keyed by URL, so switching
// tabs back shows known covers at once — no second download, no second HW
// decode (each decode burst competes with the display refresh and flashed
// the screen). The downloaders are only a fetch pool.
struct Thumb {
  uint32_t key = 0;
  lv_image_dsc_t dsc{};
  uint8_t *pixels = nullptr;
  uint32_t used_ms = 0;
};
static constexpr int CACHE_SIZE = 96;  // ~5.4 KB each at 52x52 RGB565
static constexpr uint32_t FETCH_TIMEOUT_MS = 10000;

static MusicAssistant *s_client = nullptr;
static Fonts F;
static Hooks s_hooks;
static artwork_image::ArtworkImage *s_thumb_dl[THUMB_SLOTS] = {};
static Thumb s_cache[CACHE_SIZE];
static std::string s_fetch_url[THUMB_SLOTS];  // URL each downloader is fetching ("" = idle)
static uint32_t s_fetch_ms[THUMB_SLOTS] = {};
static Row s_rows[MAX_ROWS];
static int s_rows_built = 0;
static lv_obj_t *s_list = nullptr, *s_more = nullptr, *s_more_lbl = nullptr;
static lv_obj_t *s_scrub = nullptr, *s_scrub_thumb = nullptr, *s_bubble = nullptr, *s_bubble_lbl = nullptr;
static lv_obj_t *s_kicker = nullptr, *s_clock = nullptr, *s_subtitle = nullptr;
static lv_obj_t *s_tabs[4] = {}, *s_tab_lbl[4] = {};
static int s_tab = 0;  // 0 = queue, 1..3 = library lists
static const char *const TABS[] = {"Warteschlange", "Playlists", "Radio", "Favoriten"};
static const MALibrary TAB_LIBRARY[] = {MALibrary::PLAYLISTS, MALibrary::PLAYLISTS, MALibrary::RADIOS,
                                        MALibrary::FAVORITES};
static bool s_built = false;
// Thumbnails have their own 100 ms pacing (the 1 s refresh would make one
// decode at a time crawl) and start only after a list redraw has settled.
static lv_timer_t *s_thumb_timer = nullptr;
static uint32_t s_thumbs_not_before_ms = 0;
// flat: shuffle and repeat above the queue, the library tabs above the lists
static lv_obj_t *s_queue_pills = nullptr, *s_library_pills = nullptr;
static lv_obj_t *s_shuffle = nullptr, *s_repeat = nullptr, *s_shuffle_icon = nullptr, *s_repeat_icon = nullptr;
static uint32_t s_note_until_ms = 0;
static constexpr uint32_t THUMB_SETTLE_MS = 300;

static std::string fmt_mmss(uint32_t s) {
  char b[12];
  snprintf(b, sizeof(b), "%u:%02u", (unsigned) (s / 60), (unsigned) (s % 60));
  return b;
}

static void touched() {
  if (s_hooks.touched) s_hooks.touched();
}

// ── events ──────────────────────────────────────────────────────────────────

void leave() {
  if (!s_built) return;
  s_client->set_queue_limit(PAGE);  // big pages only while the list is open
  s_client->clear_library();
}

int tab() { return s_tab; }

static void on_back(lv_event_t *) {
  touched();
  leave();
  if (s_hooks.go_back) s_hooks.go_back();
}

static void select_tab(int tab);
static void kick_thumbs(uint32_t settle_ms);
static void thumb_timer_cb(lv_timer_t *timer);

static void play_library_row(int i) {
  const auto &lib = s_client->library();
  if (i < 0 || i >= (int) lib.size()) return;
  const MALibraryItem &item = lib[i];
  ESP_LOGI(TAG, "play %s: %s", item.media_type.c_str(), item.name.c_str());
  // a single track joins the current queue; lists and stations replace it
  s_client->cmd_play_media(item.uri, item.media_type == "track" ? "play" : "replace");
  if (!G.flat) {
    select_tab(0);  // show what is playing now
    return;
  }
  leave();  // the player shows what is playing now
  if (s_hooks.go_back) s_hooks.go_back();
}

// flat: holding a list entry adds it to the end of the queue
static void on_row_held(lv_event_t *e) {
  const int i = (int) (intptr_t) lv_event_get_user_data(e);
  const auto &lib = s_client->library();
  if (s_tab == 0 || i < 0 || i >= (int) lib.size()) return;
  touched();
  cancel_hold();
  s_client->cmd_play_media(lib[i].uri, "add");
  s_note_until_ms = millis() + 2500;
  set_text(s_subtitle, "Hinten angehängt");
}

static void on_row(lv_event_t *e) {
  const int i = (int) (intptr_t) lv_event_get_user_data(e);
  touched();
  if (s_tab != 0) {
    play_library_row(i);
    return;
  }
  const auto &q = s_client->queue();
  if (i <= 0 || i >= (int) q.size()) return;  // row 0 is already playing
  ESP_LOGI(TAG, "play row %d: %s", i, q[i].title.c_str());
  s_client->cmd_play_item(q[i].queue_item_id);
}

static void on_more(lv_event_t *) {
  touched();
  if (s_tab == 0)
    s_client->set_queue_limit(s_client->queue_limit() + PAGE);
  else if (!s_client->library_loading())
    s_client->request_library(TAB_LIBRARY[s_tab], true);
  set_text(s_more_lbl, "Lade …");
}

static void on_tab(lv_event_t *e) {
  touched();
  select_tab((int) (intptr_t) lv_event_get_user_data(e));
}

static void on_scroll_end(lv_event_t *) {
  kick_thumbs(THUMB_SETTLE_MS);
  refresh();
}

// ── scrub strip ─────────────────────────────────────────────────────────────
// A finger on the strip right of the list slides through it: the list follows the finger at once, a bubble beside it
// says where (the first letter of the row, its number in the queue), and the bottom of the strip loads the next page.

static int list_rows();
static constexpr int BUBBLE = 88, LINE_W = 3, GRIP_W = 5, GRIP_HELD_W = 9;

static void size_grip(int width) {
  lv_obj_set_width(s_scrub_thumb, width);
  lv_obj_set_x(s_scrub_thumb, (G.scrub_w - width) / 2);
  lv_obj_set_style_radius(s_scrub_thumb, width / 2, LV_PART_MAIN);
}

static int scroll_range() {
  return std::max(0, (int) (lv_obj_get_scroll_y(s_list) + lv_obj_get_scroll_bottom(s_list)));
}

static void place_scrub_thumb() {
  if (s_scrub == nullptr) return;
  const int range = scroll_range();
  set_visible(s_scrub, range > 0);
  if (range <= 0) return;
  const int track = G.list_h - 8;
  const int content = range + G.list_h;
  const int thumb_h = std::max(40, track * G.list_h / content);
  const int y = 4 + (int) ((int64_t) (track - thumb_h) * lv_obj_get_scroll_y(s_list) / range);
  if (lv_obj_get_height(s_scrub_thumb) != thumb_h) lv_obj_set_height(s_scrub_thumb, thumb_h);
  if (lv_obj_get_y(s_scrub_thumb) != y) lv_obj_set_y(s_scrub_thumb, std::max(4, y));
}

static void on_list_scroll(lv_event_t *) { place_scrub_thumb(); }

static std::string row_mark(int row) {
  if (s_tab == 0) return to_string(std::max(row, 1));  // the playing row has no number of its own
  const std::string &name = s_client->library()[row].name;
  if (name.empty()) return "";
  // one UTF-8 character, upper case
  size_t n = 1;
  while (n < name.size() && ((unsigned char) name[n] & 0xC0) == 0x80) n++;
  return to_upper(name.substr(0, n));
}

static void on_scrub(lv_event_t *e) {
  const lv_event_code_t code = lv_event_get_code(e);
  if (code == LV_EVENT_RELEASED || code == LV_EVENT_PRESS_LOST) {
    set_visible(s_bubble, false);
    lv_obj_set_style_bg_opa(s_scrub_thumb, 150, LV_PART_MAIN);
    size_grip(GRIP_W);
    kick_thumbs(THUMB_SETTLE_MS);
    refresh();
    return;
  }
  touched();
  lv_point_t at;
  lv_indev_get_point(lv_indev_active(), &at);
  lv_area_t box;
  lv_obj_get_coords(s_scrub, &box);
  const float f = std::clamp((float) (at.y - box.y1) / std::max(1, (int) lv_area_get_height(&box)), 0.0f, 1.0f);
  const int range = scroll_range();
  lv_obj_scroll_to_y(s_list, (int) (f * range), LV_ANIM_OFF);
  lv_obj_set_style_bg_opa(s_scrub_thumb, LV_OPA_COVER, LV_PART_MAIN);
  size_grip(GRIP_HELD_W);

  const int rows = list_rows();
  if (rows == 0) return;
  const int row = std::min(rows - 1, (int) (lv_obj_get_scroll_y(s_list) / G.row_step));
  set_text(s_bubble_lbl, row_mark(row).c_str());
  lv_area_t parent;
  lv_obj_get_coords(lv_obj_get_parent(s_bubble), &parent);
  lv_obj_set_pos(s_bubble, G.scrub_x - BUBBLE - 16,
                 std::clamp((int) (at.y - parent.y1) - BUBBLE / 2, G.list_y, G.list_y + G.list_h - BUBBLE));
  set_visible(s_bubble, true);
  // at the foot: the next page of the list
  if (f > 0.97f && s_tab != 0 && s_client->library_has_more() && !s_client->library_loading() && rows < MAX_ROWS)
    s_client->request_library(TAB_LIBRARY[s_tab], true);
}

static void build_scrub(lv_obj_t *screen) {
  // The strip itself is only a hairline; the box around it is the touch target.
  s_scrub = make_box(screen, G.scrub_x, G.list_y, G.scrub_w, G.list_h, 0);
  lv_obj_t *line = make_box(s_scrub, (G.scrub_w - LINE_W) / 2, 4, LINE_W, G.list_h - 8, LINE_W / 2);
  style_fill(line, COL_TEXT, 46);
  lv_obj_remove_flag(line, LV_OBJ_FLAG_CLICKABLE);
  lv_obj_add_flag(s_scrub, LV_OBJ_FLAG_CLICKABLE);
  lv_obj_set_ext_click_area(s_scrub, 8);
  lv_obj_add_event_cb(s_scrub, on_scrub, LV_EVENT_PRESSED, nullptr);
  lv_obj_add_event_cb(s_scrub, on_scrub, LV_EVENT_PRESSING, nullptr);
  lv_obj_add_event_cb(s_scrub, on_scrub, LV_EVENT_RELEASED, nullptr);
  lv_obj_add_event_cb(s_scrub, on_scrub, LV_EVENT_PRESS_LOST, nullptr);
  s_scrub_thumb = make_box(s_scrub, 0, 4, GRIP_W, 40, GRIP_W / 2);
  style_fill(s_scrub_thumb, COL_TEXT, 150);
  size_grip(GRIP_W);
  lv_obj_remove_flag(s_scrub_thumb, LV_OBJ_FLAG_CLICKABLE);
  set_visible(s_scrub, false);

  s_bubble = make_box(screen, 0, 0, BUBBLE, BUBBLE, BUBBLE / 2);
  style_fill(s_bubble, G.flat ? COL_TEXT : COL_ACCENT, LV_OPA_COVER);
  lv_obj_remove_flag(s_bubble, LV_OBJ_FLAG_CLICKABLE);
  s_bubble_lbl = make_icon(s_bubble, F.text30, "", G.flat ? COL_FLAT_ON_LIGHT : COL_ON_ACCENT);
  set_visible(s_bubble, false);
}

// ── build ───────────────────────────────────────────────────────────────────

static void build_topbar(lv_obj_t *screen) {
  lv_obj_t *back = make_box(screen, G.back_x, G.back_y, G.back_size, G.back_size, G.back_size / 2);
  style_glass(back);
  add_press_feedback(back, OPA_GLASS + 26);
  make_icon(back, F.icon34, GLYPH_BACK, COL_TEXT);
  lv_obj_add_event_cb(back, on_back, LV_EVENT_CLICKED, nullptr);

  s_kicker = make_label(screen, F.text14, COL_MUTED, G.title_x, G.back_y + 4, G.title_w);
  lv_obj_set_style_text_letter_space(s_kicker, 2, LV_PART_MAIN);
  s_subtitle = make_label(screen, F.text20, COL_TEXT, G.title_x, G.back_y + 21, G.title_w);
  lv_label_set_text(s_subtitle, TABS[0]);

  lv_obj_t *seg = make_box(screen, G.seg_x, G.seg_y, G.seg_w, G.seg_h, G.seg_h / 2);
  style_glass(seg);
  lv_obj_remove_flag(seg, LV_OBJ_FLAG_CLICKABLE);
  // Each tab as wide as its word, the rest of the pill shared out evenly: the plugin's Outfit is larger than the
  // YAML's, and "Warteschlange" ran over a quarter of the pill.
  const int tab_h = G.seg_h - 12;
  int word_w[4], words = 0;
  for (int i = 0; i < 4; i++) {
    lv_point_t size;
    lv_text_get_size(&size, TABS[i], F.text17, 0, 0, LV_COORD_MAX, LV_TEXT_FLAG_NONE);
    word_w[i] = size.x;
    words += size.x;
  }
  const int spare = std::max(0, G.seg_w - 12 - words) / 4;
  for (int i = 0, x = 6; i < 4; x += word_w[i] + spare, i++) {
    s_tabs[i] = make_box(seg, x, 6, word_w[i] + spare, tab_h, tab_h / 2);
    style_fill(s_tabs[i], COL_TEXT, LV_OPA_TRANSP);
    add_press_feedback(s_tabs[i], 26);
    s_tab_lbl[i] = make_icon(s_tabs[i], F.text17, TABS[i], COL_MUTED);
    lv_obj_add_event_cb(s_tabs[i], on_tab, LV_EVENT_CLICKED, (void *) (intptr_t) i);
  }

  s_clock = make_label(screen, F.text30, COL_TEXT, G.clock_x, G.back_y + 8, 200);
  lv_obj_set_style_text_align(s_clock, LV_TEXT_ALIGN_RIGHT, LV_PART_MAIN);
}

// ── flat: pills and headline ────────────────────────────────────────────────

static void style_pill(lv_obj_t *pill, lv_obj_t *label, bool on) {
  style_fill(pill, COL_TEXT, on ? 140 : 41);
  lv_obj_set_style_text_color(label, lv_color_hex(on ? COL_FLAT_ON_LIGHT : COL_TEXT), LV_PART_MAIN);
}

static void on_shuffle(lv_event_t *) {
  touched();
  s_client->cmd_shuffle(!s_client->now_playing().shuffle);
}

static void on_repeat(lv_event_t *) {
  touched();
  const std::string &mode = s_client->now_playing().repeat;
  s_client->cmd_repeat(mode == "off" ? "all" : (mode == "all" ? "one" : "off"));
}

static lv_obj_t *make_pill_row(lv_obj_t *screen) {
  lv_obj_t *row = make_box(screen, 0, 0, G.seg_w, G.seg_h, 0);
  lv_obj_remove_flag(row, LV_OBJ_FLAG_CLICKABLE);
  return row;
}

static lv_obj_t *make_pill(lv_obj_t *row, int x, int w, lv_event_cb_t cb, int data) {
  lv_obj_t *pill = make_box(row, x, 0, w, G.seg_h, G.seg_h / 2);
  lv_obj_add_event_cb(pill, cb, LV_EVENT_CLICKED, (void *) (intptr_t) data);
  return pill;
}

static void build_flat_top(lv_obj_t *screen) {
  constexpr int GAP = 12;
  s_queue_pills = make_pill_row(screen);
  const int half = G.square ? 78 : (G.seg_w - GAP) / 2;
  if (G.square) {
    lv_obj_set_width(s_queue_pills, 2 * half + GAP);
    lv_obj_set_x(s_queue_pills, G.seg_w - 2 * half - GAP);
  }
  s_shuffle = make_pill(s_queue_pills, 0, half, on_shuffle, 0);
  s_shuffle_icon = make_icon(s_shuffle, F.icon34, "\U000F049F", COL_TEXT);
  s_repeat = make_pill(s_queue_pills, half + GAP, half, on_repeat, 0);
  s_repeat_icon = make_icon(s_repeat, F.icon34, "\U000F0457", COL_TEXT);
  s_library_pills = make_pill_row(screen);
  const int third = (G.seg_w - 2 * GAP) / 3;
  for (int i = 1; i < 4; i++) {
    s_tabs[i] = make_pill(s_library_pills, (i - 1) * (third + GAP), third, on_tab, i);
    s_tab_lbl[i] = make_icon(s_tabs[i], F.text20, TABS[i], COL_TEXT);
  }
  s_subtitle = make_label(screen, F.text30, COL_TEXT, 4, G.square ? 8 : 72, G.title_w - 4);
}

static void update_flat_top() {
  const MANowPlaying &np = s_client->now_playing();
  style_pill(s_shuffle, s_shuffle_icon, np.shuffle);
  set_text(s_repeat_icon, np.repeat == "one" ? "\U000F0458" : (np.repeat == "all" ? "\U000F0456" : "\U000F0457"));
  style_pill(s_repeat, s_repeat_icon, np.repeat != "off" && !np.repeat.empty());
  const bool noting = millis() < s_note_until_ms;
  if (G.square) {  // the library's pills lie where the headline is: they make room for the note
    set_visible(s_library_pills, s_tab != 0 && !noting);
    set_visible(s_subtitle, s_tab == 0 || noting);
  }
  if (noting) return;
  std::string head = s_tab == 0 ? "Warteliste" : TABS[s_tab];
  const int total = s_client->queue_total_items();
  if (s_tab == 0 && total > 0)
    head += " · " + to_string((int) s_client->queue_current_index() + 1) + " von " + to_string(total);
  set_text(s_subtitle, head.c_str());
}

static void build_row(int i) {
  Row &r = s_rows[i];
  const int ROW_H = G.row_h, THUMB = G.thumb;
  r.root = make_box(s_list, 0, i * G.row_step, G.list_w, ROW_H, 18);
  style_fill(r.root, COL_TEXT, G.flat ? 0 : 10 /* 4 % */);
  add_press_feedback(r.root, 36);
  // hold and let go plays; flat: held on, a library entry goes to the end of the queue
  require_hold(r.root);
  lv_obj_add_event_cb(r.root, on_row, static_cast<lv_event_code_t>(chosen_event()), (void *) (intptr_t) i);
  if (G.flat)
    lv_obj_add_event_cb(r.root, on_row_held, static_cast<lv_event_code_t>(held_long_event()), (void *) (intptr_t) i);

  r.num = make_label(r.root, F.text17, COL_GRAY, 0, 0, 36);
  lv_obj_set_style_text_align(r.num, LV_TEXT_ALIGN_CENTER, LV_PART_MAIN);
  lv_obj_align(r.num, LV_ALIGN_LEFT_MID, 10, 0);

  if (G.flat) set_visible(r.num, false);

  const int thumb_radius = G.flat ? 6 : 10;
  r.cover_ph = make_box(r.root, G.thumb_x, (ROW_H - THUMB) / 2, THUMB, THUMB, thumb_radius);
  style_glass(r.cover_ph);
  make_icon(r.cover_ph, F.icon24, GLYPH_MUSIC, COL_DIM);
  r.cover = lv_image_create(r.root);
  lv_obj_set_pos(r.cover, G.thumb_x, (ROW_H - THUMB) / 2);
  lv_obj_set_size(r.cover, THUMB, THUMB);
  lv_obj_set_style_radius(r.cover, thumb_radius, LV_PART_MAIN);
  lv_obj_set_style_clip_corner(r.cover, true, LV_PART_MAIN);
  lv_obj_remove_flag(r.cover, LV_OBJ_FLAG_CLICKABLE);
  lv_obj_add_flag(r.cover, LV_OBJ_FLAG_HIDDEN);

  const int title_y = G.flat ? 8 : 7, artist_y = G.flat ? 47 : 38;  // room for the larger fonts
  r.title = make_label(r.root, G.flat ? F.text26 : F.text20, COL_TEXT, G.text_x, title_y, G.text_w);
  r.artist = make_label(r.root, G.flat ? F.text17 : F.text14, COL_DIM, G.text_x, artist_y, G.text_w);
  r.dur = make_label(r.root, F.text17, COL_DIM, 0, 0, G.flat ? 80 : 60);
  lv_obj_set_style_text_align(r.dur, LV_TEXT_ALIGN_RIGHT, LV_PART_MAIN);
  lv_obj_align(r.dur, LV_ALIGN_RIGHT_MID, G.flat ? -22 : -20, 0);
}

static void build_list(lv_obj_t *screen) {
  s_list = make_box(screen, G.list_x, G.list_y, G.list_w, G.list_h, 0);
  lv_obj_add_flag(s_list, LV_OBJ_FLAG_SCROLLABLE);
  lv_obj_set_scroll_dir(s_list, LV_DIR_VER);
  lv_obj_set_scrollbar_mode(s_list, LV_SCROLLBAR_MODE_OFF);
  lv_obj_remove_flag(s_list, LV_OBJ_FLAG_CLICKABLE);
  lv_obj_add_event_cb(s_list, on_scroll_end, LV_EVENT_SCROLL_END, nullptr);
  lv_obj_add_event_cb(s_list, on_list_scroll, LV_EVENT_SCROLL, nullptr);

  s_more = make_box(s_list, 0, 0, G.list_w, G.row_h, 20);
  if (G.flat)
    style_fill(s_more, COL_TEXT, 41);
  else
    style_glass(s_more);
  add_press_feedback(s_more, OPA_GLASS + 62);
  s_more_lbl = make_icon(s_more, F.text17, "", COL_TEXT);
  lv_obj_add_event_cb(s_more, on_more, LV_EVENT_CLICKED, nullptr);
  lv_obj_add_flag(s_more, LV_OBJ_FLAG_HIDDEN);
}

void build(lv_obj_t *screen, MusicAssistant *client, const widgets::Fonts &fonts,
           artwork_image::ArtworkImage *const thumb_dl[THUMB_SLOTS], bool flat, bool square, Hooks hooks) {
  if (screen == nullptr || client == nullptr) return;
  G = flat ? (square ? SQUARE : FLAT) : COMPACT;
  s_client = client;
  F = fonts;
  s_hooks = std::move(hooks);
  for (int i = 0; i < THUMB_SLOTS; i++) s_thumb_dl[i] = thumb_dl[i];
  lv_obj_clean(screen);  // drop the YAML placeholder
  if (G.flat) {
    build_flat_top(screen);
  } else {
    build_topbar(screen);
  }
  build_list(screen);
  build_scrub(screen);
  s_thumb_timer = lv_timer_create(thumb_timer_cb, 100, nullptr);
  lv_timer_pause(s_thumb_timer);
  s_built = true;
  ESP_LOGI(TAG, "screen 3 built");
}

// ── refresh ─────────────────────────────────────────────────────────────────

static void update_headline() {
  if (G.flat) {
    update_flat_top();
    return;
  }
  const MAPlayer *p = s_client->player(s_client->selected_player());
  std::string room = p != nullptr ? p->display_name : "";
  if (p != nullptr && p->group_members.size() > 1) room += " +" + to_string((int) p->group_members.size() - 1);
  // kicker = list, subtitle = room
  std::string kicker = TABS[s_tab];
  if (s_tab == 0) kicker += " · " + to_string((int) s_client->queue_total_items()) + " Titel";
  set_text(s_kicker, to_upper(kicker).c_str());
  set_text(s_subtitle, room.c_str());
}

static void style_row_current(Row &r, bool current) {
  if ((int) current == r.current) return;
  r.current = current;
  if (G.flat) {
    lv_obj_set_style_text_color(r.title, lv_color_hex(current ? COL_FLAT_CURRENT : COL_TEXT), LV_PART_MAIN);
    return;
  }
  if (current) {
    style_fill(r.root, COL_ACCENT, OPA_SELECTED);
    style_border(r.root, 1, COL_ACCENT, 140);
  } else {
    style_fill(r.root, COL_TEXT, 10);
    style_border(r.root, 0, COL_ACCENT, LV_OPA_TRANSP);
  }
  const lv_font_t *num_font = current ? F.icon24 : F.text17;
  lv_obj_set_style_text_font(r.num, num_font, LV_PART_MAIN);
  lv_obj_set_height(r.num, lv_font_get_line_height(num_font));  // single-line box follows the font
  lv_obj_set_style_text_color(r.num, lv_color_hex(current ? COL_ACCENT : COL_GRAY), LV_PART_MAIN);
  lv_obj_set_style_text_color(r.title, lv_color_hex(current ? COL_CURRENT_TITLE : COL_TEXT), LV_PART_MAIN);
}

static void fill_row(int i, bool current, const char *num, const std::string &title, const std::string &sub,
                     uint32_t duration_s) {
  Row &r = s_rows[i];
  style_row_current(r, current);
  set_text(r.num, num);
  set_text(r.title, title.c_str());
  set_text(r.artist, sub.c_str());
  set_text(r.dur, duration_s > 0 ? fmt_mmss(duration_s).c_str() : "");
}

static void update_queue_row(int i, const MAQueueItem &item) {
  // the loaded window starts at the playing track
  fill_row(i, i == 0, i == 0 ? GLYPH_PLAY : to_string(i).c_str(), item.title, item.artist, item.duration_s);
}

static void update_library_row(int i, const MALibraryItem &item) {
  fill_row(i, false, "", item.name, item.subtitle, item.duration_s);
}

static std::string row_image_url(int row) {
  if (s_tab == 0) return s_client->queue()[row].image_url;
  return s_client->library()[row].image_url;
}

static int list_rows() {
  const int n = s_tab == 0 ? (int) s_client->queue().size() : (int) s_client->library().size();
  return std::min(n, MAX_ROWS);
}

// The row after the list: "load more", or the loading / empty state.
static void update_more_button(int rows) {
  std::string text;
  if (s_tab == 0) {
    const int remaining = s_client->queue_total_items() - s_client->queue_current_index() - rows;
    if (rows >= s_client->queue_limit() && s_client->queue_limit() < MusicAssistant::MAX_QUEUE_ROWS &&
        remaining > 0)
      text = "Weitere " + to_string(std::min(PAGE, remaining)) + " Titel laden";
  } else if (s_client->library_loading()) {
    text = "Lade …";
  } else if (rows == 0) {
    text = "Keine Einträge";
  } else if (s_client->library_has_more() && rows < MAX_ROWS) {
    text = "Weitere laden";
  }
  set_visible(s_more, !text.empty());
  if (text.empty()) return;
  lv_obj_set_y(s_more, rows * G.row_step);
  set_text(s_more_lbl, text.c_str());
}

static Thumb *cache_find(const std::string &url) {
  const uint32_t key = url_key(url);
  for (Thumb &t : s_cache) {
    if (t.pixels == nullptr || t.key != key) continue;
    t.used_ms = millis();
    return &t;
  }
  return nullptr;
}

static bool shown_on_a_row(uint32_t key) {
  for (int i = 0; i < s_rows_built; i++)
    if (s_rows[i].cover_key == key) return true;
  return false;
}

// Free entry first, else the least recently used one no row is showing.
static Thumb *cache_victim() {
  Thumb *victim = nullptr;
  for (Thumb &t : s_cache) {
    if (t.pixels == nullptr) return &t;
    if (!shown_on_a_row(t.key) && (victim == nullptr || t.used_ms < victim->used_ms)) victim = &t;
  }
  return victim;
}

static void cache_store(const std::string &url, const lv_image_dsc_t *src) {
  Thumb *t = cache_victim();
  if (t == nullptr || src == nullptr || src->data == nullptr) return;
  const size_t bytes = src->data_size != 0 ? src->data_size : (size_t) src->header.stride * src->header.h;
  if (t->pixels == nullptr || t->dsc.data_size != bytes) {
    heap_caps_free(t->pixels);
    t->pixels = static_cast<uint8_t *>(heap_caps_malloc(bytes, MALLOC_CAP_SPIRAM));
    if (t->pixels == nullptr) return;
  }
  memcpy(t->pixels, src->data, bytes);
  t->dsc = *src;
  t->dsc.data = t->pixels;
  t->dsc.data_size = bytes;
  t->key = url_key(url);
  t->used_ms = millis();
}

static void show_thumb(Row &r, const Thumb *t) {
  const uint32_t key = t != nullptr ? t->key : 0;
  if (r.cover_key == key) return;
  r.cover_key = key;
  if (t != nullptr) {
    lv_image_set_src(r.cover, nullptr);
    lv_image_set_src(r.cover, &t->dsc);
  }
  set_visible(r.cover, t != nullptr);
  set_visible(r.cover_ph, t == nullptr);
}

static bool fetching(const std::string &url) {
  for (const std::string &f : s_fetch_url)
    if (f == url) return true;
  return false;
}

// Finished downloads move into the cache; a failed one frees its downloader
// after FETCH_TIMEOUT_MS so the queue cannot jam.
static void harvest_fetches() {
  for (int k = 0; k < THUMB_SLOTS; k++) {
    if (s_fetch_url[k].empty()) continue;
    if (image_ready(s_thumb_dl[k], s_fetch_url[k])) {
      cache_store(s_fetch_url[k], s_thumb_dl[k]->get_lv_image_dsc());
      s_fetch_url[k].clear();
    } else if (millis() - s_fetch_ms[k] > FETCH_TIMEOUT_MS) {
      s_fetch_url[k].clear();
    }
  }
}

static int visible_row_range(int rows, int *first) {
  *first = std::max(0, (int) (lv_obj_get_scroll_y(s_list) / G.row_step));
  return std::min(rows, *first + G.list_h / G.row_step + 2);
}

// HW-JPEG decodes, the PPA rotation and the DMA2D flush of a list redraw all
// share the PSRAM bus with the display refresh (code runs from PSRAM too):
// one fetch at a time, none until THUMB_SETTLE_MS after a tab/list change,
// only for rows on screen.
static void start_fetches(int rows) {
  constexpr int MAX_INFLIGHT = 1;
  if (millis() < s_thumbs_not_before_ms) return;
  int inflight = 0;
  for (const std::string &f : s_fetch_url) inflight += !f.empty();
  int first;
  const int last = visible_row_range(rows, &first);
  for (int i = first; i < last && inflight < MAX_INFLIGHT; i++) {
    const std::string url = row_image_url(i);
    if (url.empty() || cache_find(url) != nullptr || fetching(url)) continue;
    for (int k = 0; k < THUMB_SLOTS; k++) {
      if (!s_fetch_url[k].empty() || s_thumb_dl[k] == nullptr) continue;
      if (!download_slot()) return;  // shared pacing across all screens
      s_fetch_url[k] = url;
      s_fetch_ms[k] = millis();
      s_thumb_dl[k]->request_update_url(url);
      inflight++;
      break;
    }
  }
}

static void update_thumbs(int rows) {
  harvest_fetches();
  for (int i = 0; i < s_rows_built; i++) {
    const std::string url = i < rows ? row_image_url(i) : "";
    show_thumb(s_rows[i], url.empty() ? nullptr : cache_find(url));
  }
  start_fetches(rows);
}

static bool thumbs_pending() {
  for (const std::string &f : s_fetch_url)
    if (!f.empty()) return true;
  int first;
  const int last = visible_row_range(list_rows(), &first);
  for (int i = first; i < last; i++)
    if (!row_image_url(i).empty() && s_rows[i].cover_key == 0) return true;
  return false;
}

static void thumb_timer_cb(lv_timer_t *) {
  if (!lv_obj_is_visible(s_list)) {
    lv_timer_pause(s_thumb_timer);
    return;
  }
  update_thumbs(list_rows());
  if (!thumbs_pending()) lv_timer_pause(s_thumb_timer);
}

static void kick_thumbs(uint32_t settle_ms) {
  s_thumbs_not_before_ms = millis() + settle_ms;
  if (s_thumb_timer != nullptr) lv_timer_resume(s_thumb_timer);
}

void refresh() {
  if (!s_built) return;
  update_headline();
  const int rows = list_rows();
  while (s_rows_built < rows) build_row(s_rows_built++);
  for (int i = 0; i < s_rows_built; i++) {
    set_visible(s_rows[i].root, i < rows);
    if (i >= rows) continue;
    if (s_tab == 0)
      update_queue_row(i, s_client->queue()[i]);
    else
      update_library_row(i, s_client->library()[i]);
  }
  update_more_button(rows);
  lv_obj_update_layout(s_list);  // the strip measures the list as it is now
  place_scrub_thumb();
  update_thumbs(rows);
  if (thumbs_pending() && s_thumb_timer != nullptr) lv_timer_resume(s_thumb_timer);
}

static void select_tab(int tab) {
  s_tab = tab;
  s_note_until_ms = 0;
  if (G.flat) {
    set_visible(s_queue_pills, tab == 0);
    set_visible(s_library_pills, tab != 0);
    for (int i = 1; i < 4; i++) style_pill(s_tabs[i], s_tab_lbl[i], i == tab);
  } else {
    for (int i = 0; i < 4; i++) {
      style_fill(s_tabs[i], COL_TEXT, i == tab ? LV_OPA_COVER : LV_OPA_TRANSP);
      lv_obj_set_style_text_color(s_tab_lbl[i], lv_color_hex(i == tab ? 0x141414 : COL_MUTED), LV_PART_MAIN);
    }
  }
  if (tab != 0) s_client->request_library(TAB_LIBRARY[tab]);
  kick_thumbs(THUMB_SETTLE_MS);  // let the list redraw finish before decoding
  lv_obj_scroll_to_y(s_list, 0, LV_ANIM_OFF);
  refresh();
}

void shown(int tab) {
  if (!s_built) return;
  select_tab(tab);  // the list button lands on the queue, the library button on the playlists
}

void tick(const char *clock_text) {
  if (!s_built) return;
  if (clock_text != nullptr && s_clock != nullptr) set_text(s_clock, clock_text);
  refresh();  // change-detected; picks up finished cover downloads
}

void release() {
  if (!s_built) return;
  if (s_thumb_timer != nullptr) lv_timer_pause(s_thumb_timer);
  for (std::string &f : s_fetch_url) std::string().swap(f);
}

}  // namespace ma_queue
}  // namespace music_assistant
}  // namespace esphome
