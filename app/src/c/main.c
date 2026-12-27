// Ora — Pebble transcript app, watch side (C + single-file PKJS).
//
// Step 6 redesign:
//  - one native ScrollLayer transcript with two bounded in-memory exchanges
//    (newest current + one prior); no paged character buffers, no idle fake-Back;
//  - viewport centred on the round root's inscribed square (~176 px on 260x260),
//    clipped to the unobstructed bounds; Up/Down scroll natively, Back exits;
//  - SELECT is the only primary action and starts system dictation;
//  - RID-correlated AppMessages (256 B inbox/outbox), strictly ordered chunks,
//    complete replies only, readable errors and one 55 s pending deadline;
//  - persistence is the newest complete prompt+reply, split across <=256 B values
//    in two banks selected by a commit marker; legacy key 1 is read best-effort.

#include <pebble.h>
#include <string.h>

#define REPLY_MAX 1200
#define PROMPT_MAX 190
#define STATUS_MAX 96
#define CHUNK_MAX 200
#define PENDING_TIMEOUT_MS 55000

// Persistence keys: key 1 is the legacy reply-only key (never reused for new data).
#define PERSIST_KEY_LEGACY_REPLY 1
#define PERSIST_KEY_COMMIT 2
#define PERSIST_BANK_STRIDE 6
#define PERSIST_KEY_BANK_PROMPT(b) ((uint32_t)(3 + (uint32_t)(b) * PERSIST_BANK_STRIDE))
#define PERSIST_KEY_BANK_REPLY(b, i) ((uint32_t)(4 + (uint32_t)(b) * PERSIST_BANK_STRIDE + (uint32_t)(i)))
#define PERSIST_REPLY_CHUNK 240
#define PERSIST_REPLY_CHUNKS 5
#define PERSIST_MAGIC 0x4F524131u
#define PERSIST_BANK_NONE 2

#define PAD 16
#define GAP_4 4
#define GAP_8 8
#define GAP_16 16
#define TEXT_SLACK 8
#define LABEL_SLACK 4
#define MEASURE_MAX_H 12000

enum {
  EX_EMPTY = 0,
  EX_PENDING,
  EX_COMPLETE,
  EX_ERROR,
};

typedef struct {
  char prompt[PROMPT_MAX + 1];
  char reply[REPLY_MAX + 1];
  char status[STATUS_MAX + 1];
  uint16_t prompt_len;
  uint16_t reply_len;
  uint8_t state;
} Exchange;

typedef struct {
  uint32_t magic;
  uint16_t bank;
  uint16_t prompt_len;
  uint16_t reply_len;
} PersistCommit;

static Window *s_window;
static ScrollLayer *s_scroll;
static TextLayer *s_label[2][2];  // [slot][0=You, 1=Ora]
static TextLayer *s_body[2][2];
static TextLayer *s_notice_layer;
static TextLayer *s_hint_layer;
static Layer *s_cue_up;
static Layer *s_cue_down;

static DictationSession *s_dictation;
static AppTimer *s_deadline_timer;
static int32_t s_deadline_rid;
static GColor s_accent = GColorLightGray;

static Exchange s_ex[2];
static uint8_t s_count;
static uint8_t s_newest;
static uint8_t s_saved_bank = PERSIST_BANK_NONE;
static char s_notice[STATUS_MAX + 1];

static bool s_busy;
static bool s_dictating;
static bool s_user_scrolled;
static bool s_programmatic_scroll;
static int32_t s_rid;
static int32_t s_rx_seq;
static uint16_t s_rx_len;
static int16_t s_content_h;
static int16_t s_newest_y;
static int16_t s_newest_ora_y;
static int16_t s_newest_reply_y;
static int16_t s_notice_y;
static int16_t s_expected_offset_y;
static GRect s_viewport;
static int16_t s_text_w;
static int16_t s_ora_x;
static int16_t s_ora_w;

static const char *const LABEL_YOU = "You";
static const char *const LABEL_ORA = "Ora";
static const char *const TEXT_HINT = "Press SELECT\nto ask Ora";
static const char *const TEXT_THINKING = "Thinking...";

static void prv_render(bool keep_offset);
static void prv_scroll_to_y(int content_y);
static void prv_update_indicator(void);
static void prv_fail_request(const char *msg);
static void prv_set_notice(const char *msg);
static void prv_configure_indicator(void);
static void prv_dictation_status(DictationSession *session, DictationSessionStatus status,
                                 char *transcription, void *context);

// ---- small bounded string helpers -------------------------------------------

static size_t prv_utf8_copy(char *dst, size_t cap, const char *src) {
  if (!dst || cap == 0) return 0;
  if (!src) {
    dst[0] = '\0';
    return 0;
  }
  size_t n = 0;
  size_t max = cap - 1;
  while (src[n] && n < max) n++;
  if (src[n] != '\0') {
    while (n > 0 && ((unsigned char)src[n] & 0xC0) == 0x80) n--;
  }
  memcpy(dst, src, n);
  dst[n] = '\0';
  return n;
}

static bool prv_tuple_i32(const Tuple *t, int32_t *out) {
  if (!t || !out) return false;
  switch (t->type) {
    case TUPLE_INT:
      if (t->length == 1) *out = t->value->int8;
      else if (t->length == 2) *out = t->value->int16;
      else if (t->length == 4) *out = t->value->int32;
      else return false;
      return true;
    case TUPLE_UINT:
      if (t->length == 1) *out = (int32_t)t->value->uint8;
      else if (t->length == 2) *out = (int32_t)t->value->uint16;
      else if (t->length == 4) *out = (int32_t)t->value->uint32;
      else return false;
      return true;
    default:
      return false;
  }
}

static bool prv_tuple_cstring(const Tuple *t, size_t max_len, const char **str, size_t *len) {
  if (!t || !str || !len || t->type != TUPLE_CSTRING) return false;
  if (t->length < 1 || t->length > max_len + 1) return false;
  const char *s = t->value->cstring;
  if (s[t->length - 1] != '\0') return false;
  size_t n = 0;
  while (n + 1 < t->length && s[n] != '\0') n++;
  if (n + 1 != t->length) return false;
  *str = s;
  *len = n;
  return true;
}

// ---- viewport, text measurement and rendering --------------------------------

// 68 % of the root's short side is the square inscribed with an 8 px bezel margin:
// on 260x260 that is 176 px centred at (42,42), corners at r ~124 of 130.
static GRect prv_viewport_rect(void) {
  Layer *root = window_get_root_layer(s_window);
  GRect rb = layer_get_bounds(root);
  GRect ob = layer_get_unobstructed_bounds(root);
#ifdef PBL_ROUND
  int d = rb.size.w < rb.size.h ? rb.size.w : rb.size.h;
  int side = (d * 68) / 100;
  if (side < 32) side = 32;
  GRect safe = GRect(rb.origin.x + (rb.size.w - side) / 2,
                     rb.origin.y + (rb.size.h - side) / 2, side, side);
#else
  // Rectangular Time 2 uses the full width; reserve a row for each scroll cue.
  GRect safe = GRect(rb.origin.x, rb.origin.y + PAD, rb.size.w, rb.size.h - 2 * PAD);
#endif
  int left = safe.origin.x > ob.origin.x ? safe.origin.x : ob.origin.x;
  int top = safe.origin.y > ob.origin.y ? safe.origin.y : ob.origin.y;
  int sr = safe.origin.x + safe.size.w;
  int sb = safe.origin.y + safe.size.h;
  int oright = ob.origin.x + ob.size.w;
  int obot = ob.origin.y + ob.size.h;
  int right = sr < oright ? sr : oright;
  int bottom = sb < obot ? sb : obot;
  int w = right - left;
  int h = bottom - top;
  if (w < 0) w = 0;
  if (h < 0) h = 0;
  return GRect((int16_t)left, (int16_t)top, (int16_t)w, (int16_t)h);
}

static void prv_update_viewport(void) {
  s_viewport = prv_viewport_rect();
  if (s_scroll) scroll_layer_set_frame(s_scroll, s_viewport);

  int tw = (int)s_viewport.size.w - 2 * PAD;
  if (tw < 32) tw = 32;
  int ow = tw - PAD;
  if (ow < 32) ow = 32;
  s_text_w = (int16_t)tw;
  s_ora_x = (int16_t)(2 * PAD);
  s_ora_w = (int16_t)ow;

  if (s_cue_up && s_cue_down) {
    int ax = s_viewport.origin.x + PAD;
    int upper = s_viewport.origin.y - PAD;
    if (upper < 0) upper = 0;
    int lower = s_viewport.origin.y + s_viewport.size.h;
    layer_set_frame(s_cue_up, GRect((int16_t)ax, (int16_t)upper, s_text_w, PAD));
    layer_set_frame(s_cue_down, GRect((int16_t)ax, (int16_t)lower, s_text_w, PAD));
  }
}

static int16_t prv_measure_h(const char *text, const char *font_key, int16_t width, int16_t slack) {
  if (!text || !text[0] || width <= 0) return 0;
  GFont font = fonts_get_system_font(font_key);
  GRect box = GRect(0, 0, width, MEASURE_MAX_H);
  GSize sz = graphics_text_layout_get_content_size(text, font, box,
                                                   GTextOverflowModeWordWrap, GTextAlignmentLeft);
  int h = (int)sz.h + (int)slack;
  if (h > MEASURE_MAX_H) h = MEASURE_MAX_H;
  if (h < (int)slack) h = slack;
  return (int16_t)h;
}

static int16_t prv_put_text(TextLayer *tl, const char *text, const char *font_key, GColor color,
                            GTextAlignment align, int16_t x, int16_t y, int16_t w, int16_t slack,
                            bool visible) {
  if (!tl) return 0;
  Layer *layer = text_layer_get_layer(tl);
  if (!layer) return 0;
  if (!visible || !text || !text[0]) {
    layer_set_hidden(layer, true);
    return 0;
  }
  int16_t h = prv_measure_h(text, font_key, w, slack);
  text_layer_set_font(tl, fonts_get_system_font(font_key));
  text_layer_set_text_color(tl, color);
  text_layer_set_background_color(tl, GColorClear);
  text_layer_set_text_alignment(tl, align);
  text_layer_set_overflow_mode(tl, GTextOverflowModeWordWrap);
  layer_set_frame(layer, GRect(x, y, w, h));
  text_layer_set_text(tl, text);
  layer_set_hidden(layer, false);
  layer_mark_dirty(layer);
  return h;
}

static void prv_clamp_offset(void);

static void prv_render(bool keep_offset) {
  prv_update_viewport();

  for (int slot = 0; slot < 2; slot++) {
    for (int row = 0; row < 2; row++) {
      if (s_label[slot][row]) layer_set_hidden(text_layer_get_layer(s_label[slot][row]), true);
      if (s_body[slot][row]) layer_set_hidden(text_layer_get_layer(s_body[slot][row]), true);
    }
  }
  if (s_notice_layer) layer_set_hidden(text_layer_get_layer(s_notice_layer), true);

  int y = PAD;
  s_newest_y = (int16_t)y;
  s_newest_ora_y = (int16_t)y;
  s_newest_reply_y = (int16_t)y;
  s_notice_y = (int16_t)y;

  uint8_t order[2];
  int n = 0;
  if (s_count == 2) {
    order[0] = (uint8_t)(s_newest ^ 1);
    order[1] = s_newest;
    n = 2;
  } else if (s_count == 1) {
    order[0] = s_newest;
    n = 1;
  }

  for (int i = 0; i < n; i++) {
    uint8_t slot = order[i];
    Exchange *e = &s_ex[slot];
    if (slot == s_newest) s_newest_y = (int16_t)y;

    if (e->prompt_len) {
      y += prv_put_text(s_label[slot][0], LABEL_YOU, FONT_KEY_GOTHIC_14_BOLD, GColorWhite,
                        GTextAlignmentLeft, PAD, (int16_t)y, s_text_w, LABEL_SLACK, true);
      y += GAP_4;
      y += prv_put_text(s_body[slot][0], e->prompt, FONT_KEY_GOTHIC_18, GColorWhite,
                        GTextAlignmentLeft, PAD, (int16_t)y, s_text_w, TEXT_SLACK, true);
    }

    const char *ora_text = NULL;
    if (e->state == EX_COMPLETE) ora_text = e->reply;
    else if (e->state == EX_PENDING || e->state == EX_ERROR) ora_text = e->status;
    if (ora_text && ora_text[0]) {
      if (slot == s_newest) s_newest_ora_y = (int16_t)y;
      y += prv_put_text(s_label[slot][1], LABEL_ORA, FONT_KEY_GOTHIC_14_BOLD, GColorWhite,
                        GTextAlignmentRight, s_ora_x, (int16_t)y, s_ora_w, LABEL_SLACK, true);
      y += GAP_4;
      if (slot == s_newest) s_newest_reply_y = (int16_t)y;
      y += prv_put_text(s_body[slot][1], ora_text, FONT_KEY_GOTHIC_18, GColorWhite,
                        GTextAlignmentLeft, s_ora_x, (int16_t)y, s_ora_w, TEXT_SLACK, true);
    }
    y += GAP_8;
  }

  if (s_notice[0]) {
    s_notice_y = (int16_t)y;
    y += prv_put_text(s_notice_layer, s_notice, FONT_KEY_GOTHIC_14, GColorLightGray,
                      GTextAlignmentLeft, PAD, (int16_t)y, s_text_w, TEXT_SLACK, true);
  }
  y += GAP_16;
  if (y > MEASURE_MAX_H) y = MEASURE_MAX_H;

  int vh = s_viewport.size.h;
  int content_h = y < vh ? vh : y;
  s_content_h = (int16_t)content_h;
  if (s_scroll) scroll_layer_set_content_size(s_scroll, GSize(s_viewport.size.w, s_content_h));

  bool show_hint = (s_count == 0 && !s_notice[0]);
  if (s_hint_layer) {
    Layer *hl = text_layer_get_layer(s_hint_layer);
    if (show_hint) {
      int16_t hh = prv_measure_h(TEXT_HINT, FONT_KEY_GOTHIC_18, s_text_w, TEXT_SLACK);
      int hy = (int)s_viewport.origin.y + ((int)s_viewport.size.h - (int)hh) / 2;
      if (hy < s_viewport.origin.y) hy = s_viewport.origin.y;
      layer_set_frame(hl, GRect((int16_t)(s_viewport.origin.x + PAD), (int16_t)hy, s_text_w, hh));
      layer_set_hidden(hl, false);
      layer_mark_dirty(hl);
    } else {
      layer_set_hidden(hl, true);
    }
  }

  if (keep_offset) prv_clamp_offset();
  prv_update_indicator();
}

static void prv_clamp_offset(void) {
  if (!s_scroll) return;
  GPoint off = scroll_layer_get_content_offset(s_scroll);
  int max_down = (int)s_content_h - (int)s_viewport.size.h;
  if (max_down < 0) max_down = 0;
  int y = (int)off.y;
  if (y > 0) y = 0;
  if (y < -max_down) y = -max_down;
  if (y != (int)off.y || off.x != 0) {
    s_programmatic_scroll = true;
    s_expected_offset_y = (int16_t)y;
    scroll_layer_set_content_offset(s_scroll, GPoint(0, (int16_t)y), false);
    s_programmatic_scroll = false;
  }
}

static void prv_scroll_to_y(int content_y) {
  if (!s_scroll) return;
  int target = content_y - PAD;
  if (target < 0) target = 0;
  int max_down = (int)s_content_h - (int)s_viewport.size.h;
  if (max_down < 0) max_down = 0;
  if (target > max_down) target = max_down;
  int oy = -target;
  s_programmatic_scroll = true;
  s_expected_offset_y = (int16_t)oy;
  scroll_layer_set_content_offset(s_scroll, GPoint(0, (int16_t)oy), false);
  s_programmatic_scroll = false;
  prv_update_indicator();
}

static void prv_pan_scroll(const Recognizer *pan, RecognizerEvent event) {
  if (!s_scroll || event != RecognizerEvent_Updated || s_content_h <= s_viewport.size.h) return;
  int dy = pan_recognizer_get_delta_since_prev(pan).y;
  if (!dy) return;
  if (s_busy) s_user_scrolled = true;
  prv_scroll_to_y(PAD - scroll_layer_get_content_offset(s_scroll).y - dy);
}

static void prv_update_indicator(void) {
  if (!s_scroll) return;
  ContentIndicator *ci = scroll_layer_get_content_indicator(s_scroll);
  if (!ci) return;
  GPoint off = scroll_layer_get_content_offset(s_scroll);
  int max_down = (int)s_content_h - (int)s_viewport.size.h;
  if (max_down < 0) max_down = 0;
  bool up = off.y < 0;
  bool down = (int)off.y > -max_down;
  content_indicator_set_content_available(ci, ContentIndicatorDirectionUp, up);
  content_indicator_set_content_available(ci, ContentIndicatorDirectionDown, down);
}

static void prv_configure_indicator(void) {
  if (!s_scroll || !s_cue_up || !s_cue_down) return;
  ContentIndicator *ci = scroll_layer_get_content_indicator(s_scroll);
  if (!ci) return;
  ContentIndicatorConfig cfg = {
    .layer = s_cue_up,
    .times_out = false,
    .alignment = GAlignCenter,
    .colors = { .foreground = s_accent, .background = GColorBlack },
  };
  content_indicator_configure_direction(ci, ContentIndicatorDirectionUp, &cfg);
  cfg.layer = s_cue_down;
  content_indicator_configure_direction(ci, ContentIndicatorDirectionDown, &cfg);
}

static void prv_offset_changed(ScrollLayer *scroll_layer, void *context) {
  if (!s_programmatic_scroll && s_scroll) {
    GPoint off = scroll_layer_get_content_offset(s_scroll);
    if (s_busy && off.y != s_expected_offset_y) s_user_scrolled = true;
  }
  prv_update_indicator();
}

static void prv_unobstructed_did_change(void *context) { prv_render(true); }

// ---- notices and request state -----------------------------------------------

static void prv_cancel_deadline(void) {
  if (s_deadline_timer) {
    app_timer_cancel(s_deadline_timer);
    s_deadline_timer = NULL;
  }
  s_deadline_rid = 0;
}

static void prv_deadline_cb(void *context) {
  s_deadline_timer = NULL;
  if (s_busy && s_deadline_rid == s_rid) {
    APP_LOG(APP_LOG_LEVEL_WARNING, "ask timeout");
    prv_fail_request("Timed out waiting for Ora");
  }
}

static void prv_start_deadline(void) {
  prv_cancel_deadline();
  s_deadline_rid = s_rid;
  s_deadline_timer = app_timer_register(PENDING_TIMEOUT_MS, prv_deadline_cb, NULL);
  if (!s_deadline_timer) APP_LOG(APP_LOG_LEVEL_WARNING, "timer register failed");
}

static void prv_fail_request(const char *msg) {
  if (!s_busy) return;
  s_busy = false;
  prv_cancel_deadline();
  if (s_count > 0) {
    Exchange *e = &s_ex[s_newest];
    e->state = EX_ERROR;
    e->reply_len = 0;
    e->reply[0] = '\0';
    prv_utf8_copy(e->status, sizeof(e->status), msg && msg[0] ? msg : "Request failed");
  }
  APP_LOG(APP_LOG_LEVEL_WARNING, "request failed");
  prv_render(true);
  s_user_scrolled = false;
}

static void prv_set_notice(const char *msg) {
  if (msg && msg[0]) prv_utf8_copy(s_notice, sizeof(s_notice), msg);
  else s_notice[0] = '\0';
  prv_render(true);
  if (s_notice[0]) prv_scroll_to_y(s_notice_y);
}

// ---- persistence: newest complete prompt+reply in two banks + commit --------

static void prv_save_exchange(const Exchange *e) {
  if (!e || e->state != EX_COMPLETE || e->prompt_len == 0 || e->reply_len == 0) return;
  if (e->prompt_len > PROMPT_MAX || e->reply_len > REPLY_MAX) return;

  uint8_t bank = (s_saved_bank <= 1) ? (uint8_t)(s_saved_bank ^ 1) : 0;
  int pr = persist_write_data(PERSIST_KEY_BANK_PROMPT(bank), e->prompt, e->prompt_len);
  if (pr != (int)e->prompt_len) {
    APP_LOG(APP_LOG_LEVEL_WARNING, "persist prompt failed");
    return;
  }

  size_t offset = 0;
  uint8_t idx = 0;
  while (offset < e->reply_len && idx < PERSIST_REPLY_CHUNKS) {
    size_t take = (size_t)e->reply_len - offset;
    if (take > PERSIST_REPLY_CHUNK) take = PERSIST_REPLY_CHUNK;
    int wr = persist_write_data(PERSIST_KEY_BANK_REPLY(bank, idx), e->reply + offset, take);
    if (wr != (int)take) {
      APP_LOG(APP_LOG_LEVEL_WARNING, "persist reply failed");
      return;
    }
    offset += take;
    idx++;
  }
  if (offset != e->reply_len) return;

  PersistCommit c;
  memset(&c, 0, sizeof(c));
  c.magic = PERSIST_MAGIC;
  c.bank = bank;
  c.prompt_len = e->prompt_len;
  c.reply_len = e->reply_len;
  int r = persist_write_data(PERSIST_KEY_COMMIT, &c, sizeof(c));
  if (r != (int)sizeof(c)) {
    APP_LOG(APP_LOG_LEVEL_WARNING, "persist commit failed %d", r);
    return;
  }
  s_saved_bank = bank;
  APP_LOG(APP_LOG_LEVEL_INFO, "persisted reply %u B", (unsigned)e->reply_len);
}

static bool prv_load_bank(const PersistCommit *c) {
  if (!c || c->magic != PERSIST_MAGIC || c->bank > 1) return false;
  if (c->prompt_len == 0 || c->prompt_len > PROMPT_MAX) return false;
  if (c->reply_len == 0 || c->reply_len > REPLY_MAX) return false;

  Exchange *e = &s_ex[0];
  memset(e, 0, sizeof(*e));
  int pr = persist_read_data(PERSIST_KEY_BANK_PROMPT(c->bank), e->prompt, c->prompt_len);
  if (pr != (int)c->prompt_len) return false;
  e->prompt[c->prompt_len] = '\0';

  size_t offset = 0;
  uint8_t idx = 0;
  while (offset < c->reply_len && idx < PERSIST_REPLY_CHUNKS) {
    size_t take = (size_t)c->reply_len - offset;
    if (take > PERSIST_REPLY_CHUNK) take = PERSIST_REPLY_CHUNK;
    int rr = persist_read_data(PERSIST_KEY_BANK_REPLY(c->bank, idx), e->reply + offset, take);
    if (rr != (int)take) return false;
    offset += take;
    idx++;
  }
  if (offset != c->reply_len) return false;

  e->prompt_len = c->prompt_len;
  e->reply_len = c->reply_len;
  e->reply[e->reply_len] = '\0';
  e->status[0] = '\0';
  e->state = EX_COMPLETE;
  return true;
}

static void prv_load_persisted(void) {
  s_count = 0;
  s_newest = 0;
  s_saved_bank = PERSIST_BANK_NONE;
  memset(s_ex, 0, sizeof(s_ex));

  PersistCommit c;
  memset(&c, 0, sizeof(c));
  int r = persist_read_data(PERSIST_KEY_COMMIT, &c, sizeof(c));
  if (r == (int)sizeof(c) && prv_load_bank(&c)) {
    s_count = 1;
    s_newest = 0;
    s_saved_bank = (uint8_t)c.bank;
    APP_LOG(APP_LOG_LEVEL_INFO, "restored saved exchange");
    return;
  }

  memset(&s_ex[0], 0, sizeof(s_ex[0]));
  char *legacy = s_ex[0].reply;
  legacy[0] = '\0';
  int lr = persist_read_string(PERSIST_KEY_LEGACY_REPLY, legacy, sizeof(s_ex[0].reply));
  if (lr > 0) {
    legacy[REPLY_MAX] = '\0';
    size_t n = 0;
    while (n < REPLY_MAX && legacy[n] != '\0') n++;
    if (n > 0) {
      s_ex[0].reply_len = (uint16_t)n;
      s_ex[0].prompt_len = 0;
      s_ex[0].prompt[0] = '\0';
      s_ex[0].status[0] = '\0';
      s_ex[0].state = EX_COMPLETE;
      s_count = 1;
      s_newest = 0;
      APP_LOG(APP_LOG_LEVEL_INFO, "restored legacy reply");
    }
  }
}

// ---- exchange allocation and completion --------------------------------------

static uint8_t prv_alloc_slot(void) {
  uint8_t slot;
  if (s_count == 0) {
    slot = 0;
    s_count = 1;
  } else {
    slot = (uint8_t)(s_newest ^ 1);
    if (s_count < 2) s_count = 2;
  }
  s_newest = slot;
  memset(&s_ex[slot], 0, sizeof(s_ex[slot]));
  return slot;
}

static void prv_complete_reply(void) {
  if (!s_busy || s_count == 0) return;
  Exchange *e = &s_ex[s_newest];
  if (s_rx_len == 0 || s_rx_len > REPLY_MAX) {
    prv_fail_request("Empty reply");
    return;
  }
  e->reply[s_rx_len] = '\0';
  e->reply_len = s_rx_len;
  e->status[0] = '\0';
  e->state = EX_COMPLETE;
  s_busy = false;
  prv_cancel_deadline();
  APP_LOG(APP_LOG_LEVEL_INFO, "reply complete %u B", (unsigned)e->reply_len);
  prv_save_exchange(e);
  bool preserve = s_user_scrolled;
  prv_render(true);
  if (preserve) {
    prv_clamp_offset();
  } else {
    int16_t anchor = s_newest_y;
    if (s_newest_ora_y > s_newest_y && s_newest_reply_y >= s_newest_ora_y) {
      int vh = (int)s_viewport.size.h;
      int line_h = (int)prv_measure_h("A", FONT_KEY_GOTHIC_18, s_ora_w, 0);
      if ((int)s_newest_reply_y - (int)s_newest_y + line_h + PAD > vh) anchor = s_newest_ora_y;
    }
    prv_scroll_to_y(anchor);
  }
  s_user_scrolled = false;
}

// ---- outbox / inbox transport (RID correlated) -------------------------------

static bool prv_send_ask(const char *prompt, int32_t rid) {
  DictionaryIterator *it = NULL;
  if (app_message_outbox_begin(&it) != APP_MSG_OK || !it) return false;
  if (dict_write_cstring(it, MESSAGE_KEY_ASK, prompt) != DICT_OK) return false;
  if (dict_write_int32(it, MESSAGE_KEY_RID, rid) != DICT_OK) return false;
  return app_message_outbox_send() == APP_MSG_OK;
}

static void prv_start_exchange(const char *prompt) {
  if (!prompt || !prompt[0]) {
    prv_set_notice("Heard nothing");
    return;
  }
  uint8_t slot = prv_alloc_slot();
  Exchange *e = &s_ex[slot];
  size_t plen = prv_utf8_copy(e->prompt, sizeof(e->prompt), prompt);
  if (plen == 0) {
    e->state = EX_EMPTY;
    prv_set_notice("Heard nothing");
    return;
  }
  e->prompt_len = (uint16_t)plen;
  e->reply_len = 0;
  e->reply[0] = '\0';
  prv_utf8_copy(e->status, sizeof(e->status), TEXT_THINKING);
  e->state = EX_PENDING;

  s_notice[0] = '\0';
  s_rx_seq = 0;
  s_rx_len = 0;
  s_rid++;
  if (s_rid <= 0) s_rid = 1;
  s_busy = true;
  s_dictating = false;

  prv_render(false);
  prv_scroll_to_y(s_newest_y);
  s_user_scrolled = false;
  APP_LOG(APP_LOG_LEVEL_INFO, "ask out");
  if (!prv_send_ask(e->prompt, s_rid)) {
    prv_fail_request("Send failed");
    return;
  }
  prv_start_deadline();
}

static int32_t prv_iter_rid(DictionaryIterator *iter) {
  if (!iter) return 0;
  Tuple *t = dict_find(iter, MESSAGE_KEY_RID);
  int32_t rid = 0;
  if (t && prv_tuple_i32(t, &rid)) return rid;
  return 0;
}

static void prv_inbox_received(DictionaryIterator *iter, void *context) {
  Tuple *t_acc = dict_find(iter, MESSAGE_KEY_ACCENT);
  if (t_acc) {
    int32_t v = 0;
    if (prv_tuple_i32(t_acc, &v)) {
      s_accent.argb = (uint8_t)v;
      prv_configure_indicator();
    }
  }

  Tuple *t_err = dict_find(iter, MESSAGE_KEY_ERR);
  Tuple *t_rep = dict_find(iter, MESSAGE_KEY_REPLY);
  Tuple *t_seq = dict_find(iter, MESSAGE_KEY_SEQ);
  Tuple *t_done = dict_find(iter, MESSAGE_KEY_DONE);
  Tuple *t_rid = dict_find(iter, MESSAGE_KEY_RID);

  if (!t_rid) {
    if (!t_err && !t_rep && !t_seq && !t_done) return;  // accent-only message
    if (s_busy) prv_fail_request("Bad reply frame");
    return;
  }
  if (!s_busy) return;  // late frames from a closed request are ignored

  int32_t rid = 0;
  if (!prv_tuple_i32(t_rid, &rid)) {
    prv_fail_request("Bad reply frame");
    return;
  }
  if (rid != s_rid) return;  // old RID ignored

  if (t_err) {
    if (t_rep || t_seq || t_done) {
      prv_fail_request("Bad reply frame");
      return;
    }
    const char *es = NULL;
    size_t el = 0;
    if (!prv_tuple_cstring(t_err, STATUS_MAX, &es, &el) || el == 0) {
      prv_fail_request("Bad reply frame");
      return;
    }
    prv_fail_request(es);
    return;
  }

  if (!t_rep || !t_seq || !t_done) {
    prv_fail_request("Bad reply frame");
    return;
  }
  const char *rs = NULL;
  size_t rl = 0;
  if (!prv_tuple_cstring(t_rep, CHUNK_MAX, &rs, &rl) || rl == 0 || rl > CHUNK_MAX) {
    prv_fail_request("Bad reply frame");
    return;
  }
  int32_t seq = 0;
  int32_t done = 0;
  if (!prv_tuple_i32(t_seq, &seq) || !prv_tuple_i32(t_done, &done)) {
    prv_fail_request("Bad reply frame");
    return;
  }
  if (done != 0 && done != 1) {
    prv_fail_request("Bad reply frame");
    return;
  }
  if (seq != s_rx_seq) {
    prv_fail_request("Reply incomplete");
    return;
  }
  if ((size_t)s_rx_len + rl > REPLY_MAX) {
    prv_fail_request("Reply too long");
    return;
  }

  Exchange *e = &s_ex[s_newest];
  memcpy(e->reply + s_rx_len, rs, rl);
  s_rx_len = (uint16_t)(s_rx_len + (uint16_t)rl);
  e->reply[s_rx_len] = '\0';
  s_rx_seq++;
  if (done) prv_complete_reply();
}

static void prv_inbox_dropped(AppMessageResult reason, void *context) {
  APP_LOG(APP_LOG_LEVEL_WARNING, "inbox dropped %d", (int)reason);
  if (s_busy) prv_fail_request("Reply dropped");
}

static void prv_outbox_sent(DictionaryIterator *iter, void *context) {
  int32_t rid = prv_iter_rid(iter);
  if (s_busy && rid == s_rid) APP_LOG(APP_LOG_LEVEL_INFO, "ask acked");
  else APP_LOG(APP_LOG_LEVEL_INFO, "stale ack ignored");
}

static void prv_outbox_failed(DictionaryIterator *iter, AppMessageResult reason, void *context) {
  int32_t rid = prv_iter_rid(iter);
  if (!s_busy || rid != s_rid) {
    APP_LOG(APP_LOG_LEVEL_INFO, "stale send fail ignored");
    return;
  }
  const char *msg = "Send failed";
  if (reason & APP_MSG_NOT_CONNECTED) msg = "Phone not connected";
  else if (reason & APP_MSG_SEND_TIMEOUT) msg = "Send timed out";
  else if (reason & APP_MSG_SEND_REJECTED) msg = "Send rejected";
  APP_LOG(APP_LOG_LEVEL_WARNING, "outbox failed %d", (int)reason);
  prv_fail_request(msg);
}

// ---- dictation ---------------------------------------------------------------

static bool prv_dictation_ensure(void) {
  if (s_dictation) return true;
  s_dictation = dictation_session_create(200, prv_dictation_status, NULL);
  if (!s_dictation) return false;
  dictation_session_enable_confirmation(s_dictation, false);
  dictation_session_enable_error_dialogs(s_dictation, false);
  return true;
}

static const char *prv_dictation_status_text(DictationSessionStatus status) {
  switch (status) {
    case DictationSessionStatusFailureTranscriptionRejected:
    case DictationSessionStatusFailureTranscriptionRejectedWithError:
      return "Not accepted";
    case DictationSessionStatusFailureSystemAborted:
      return "Dictation aborted";
    case DictationSessionStatusFailureNoSpeechDetected:
      return "Didn't hear you";
    case DictationSessionStatusFailureConnectivityError:
      return "No network";
    case DictationSessionStatusFailureDisabled:
      return "Dictation off";
    case DictationSessionStatusFailureInternalError:
    case DictationSessionStatusFailureRecognizerError:
    default:
      return "Dictation failed";
  }
}

static void prv_dictation_status(DictationSession *session, DictationSessionStatus status,
                                 char *transcription, void *context) {
  s_dictating = false;
  APP_LOG(APP_LOG_LEVEL_INFO, "dictation status %d", (int)status);
  if (status == DictationSessionStatusSuccess) {
    if (transcription && transcription[0]) prv_start_exchange(transcription);
    else prv_set_notice("Heard nothing");
  } else {
    prv_set_notice(prv_dictation_status_text(status));
  }
}

static void prv_select_click(ClickRecognizerRef recognizer, void *context) {
  if (s_busy || s_dictating) {
    APP_LOG(APP_LOG_LEVEL_INFO, "select busy");
    return;
  }
  if (!prv_dictation_ensure()) {
    prv_set_notice("Dictation unavailable");
    return;
  }
  prv_set_notice("Listening...");
  s_dictating = true;
  DictationSessionStatus st = dictation_session_start(s_dictation);
  if (st != DictationSessionStatusSuccess) {
    s_dictating = false;
    APP_LOG(APP_LOG_LEVEL_WARNING, "dictation start %d", (int)st);
    prv_set_notice(prv_dictation_status_text(st));
  }
}

static void prv_click_config(void *context) {
  window_single_click_subscribe(BUTTON_ID_SELECT, prv_select_click);
}

// ---- lifecycle ---------------------------------------------------------------

static void prv_window_load(Window *window) {
  Layer *root = window_get_root_layer(window);

  s_scroll = scroll_layer_create(GRect(0, 0, 1, 1));
  if (!s_scroll) {
    APP_LOG(APP_LOG_LEVEL_ERROR, "scroll layer failed");
    return;
  }
  layer_add_child(root, scroll_layer_get_layer(s_scroll));

  for (int slot = 0; slot < 2; slot++) {
    for (int row = 0; row < 2; row++) {
      s_label[slot][row] = text_layer_create(GRect(0, 0, 1, 1));
      s_body[slot][row] = text_layer_create(GRect(0, 0, 1, 1));
      if (s_label[slot][row]) {
        Layer *l = text_layer_get_layer(s_label[slot][row]);
        text_layer_set_background_color(s_label[slot][row], GColorClear);
        scroll_layer_add_child(s_scroll, l);
        layer_set_hidden(l, true);
      }
      if (s_body[slot][row]) {
        Layer *l = text_layer_get_layer(s_body[slot][row]);
        text_layer_set_background_color(s_body[slot][row], GColorClear);
        scroll_layer_add_child(s_scroll, l);
        layer_set_hidden(l, true);
      }
    }
  }

  s_notice_layer = text_layer_create(GRect(0, 0, 1, 1));
  if (s_notice_layer) {
    Layer *l = text_layer_get_layer(s_notice_layer);
    text_layer_set_background_color(s_notice_layer, GColorClear);
    scroll_layer_add_child(s_scroll, l);
    layer_set_hidden(l, true);
  }

  s_hint_layer = text_layer_create(GRect(0, 0, 1, 1));
  if (s_hint_layer) {
    Layer *l = text_layer_get_layer(s_hint_layer);
    text_layer_set_background_color(s_hint_layer, GColorClear);
    text_layer_set_text_color(s_hint_layer, GColorWhite);
    text_layer_set_font(s_hint_layer, fonts_get_system_font(FONT_KEY_GOTHIC_18));
    text_layer_set_text_alignment(s_hint_layer, GTextAlignmentCenter);
    text_layer_set_overflow_mode(s_hint_layer, GTextOverflowModeWordWrap);
    text_layer_set_text(s_hint_layer, TEXT_HINT);
    layer_add_child(root, l);
    layer_set_hidden(l, true);
  }

  s_cue_up = layer_create(GRect(0, 0, 1, 1));
  s_cue_down = layer_create(GRect(0, 0, 1, 1));
  if (s_cue_up) layer_add_child(root, s_cue_up);
  if (s_cue_down) layer_add_child(root, s_cue_down);

  scroll_layer_set_callbacks(s_scroll, (ScrollLayerCallbacks){
                                           .click_config_provider = prv_click_config,
                                           .content_offset_changed_handler = prv_offset_changed,
                                       });
  scroll_layer_set_click_config_onto_window(s_scroll, window);
  // SDK pebble.h: a bare ScrollLayer needs a window-owned pan recognizer for drag scrolling.
  Recognizer *pan = pan_recognizer_create(prv_pan_scroll, NULL, PanAxis_Vertical);
  if (pan) {
    window_set_touch_bridge_disabled(window, true);
    window_attach_recognizer(window, pan);
    // PebbleOS recognizer/touch_nav.c:628: opt in to get events for our own recognizer.
    app_touch_navigation_enable(true);
  }
  prv_configure_indicator();

  prv_load_persisted();
  unobstructed_area_service_subscribe((UnobstructedAreaHandlers){
                                           .did_change = prv_unobstructed_did_change,
                                       },
                                       NULL);
  prv_render(false);
  prv_scroll_to_y(s_newest_y);
}

static void prv_window_unload(Window *window) {
  prv_cancel_deadline();
  if (s_dictating && s_dictation) {
    DictationSessionStatus st = dictation_session_stop(s_dictation);
    APP_LOG(APP_LOG_LEVEL_INFO, "dictation stop %d", (int)st);
    s_dictating = false;
  }
  unobstructed_area_service_unsubscribe();

  for (int slot = 0; slot < 2; slot++) {
    for (int row = 0; row < 2; row++) {
      if (s_label[slot][row]) {
        text_layer_destroy(s_label[slot][row]);
        s_label[slot][row] = NULL;
      }
      if (s_body[slot][row]) {
        text_layer_destroy(s_body[slot][row]);
        s_body[slot][row] = NULL;
      }
    }
  }
  if (s_notice_layer) {
    text_layer_destroy(s_notice_layer);
    s_notice_layer = NULL;
  }
  if (s_hint_layer) {
    text_layer_destroy(s_hint_layer);
    s_hint_layer = NULL;
  }
  if (s_scroll) {
    scroll_layer_destroy(s_scroll);
    s_scroll = NULL;
  }
  if (s_cue_up) {
    layer_destroy(s_cue_up);
    s_cue_up = NULL;
  }
  if (s_cue_down) {
    layer_destroy(s_cue_down);
    s_cue_down = NULL;
  }
  s_busy = false;
}

static void prv_init(void) {
  app_message_register_inbox_received(prv_inbox_received);
  app_message_register_inbox_dropped(prv_inbox_dropped);
  app_message_register_outbox_failed(prv_outbox_failed);
  app_message_register_outbox_sent(prv_outbox_sent);
  AppMessageResult ar = app_message_open(256, 256);
  if (ar != APP_MSG_OK) APP_LOG(APP_LOG_LEVEL_ERROR, "app_message_open %d", (int)ar);

  if (!prv_dictation_ensure()) APP_LOG(APP_LOG_LEVEL_WARNING, "dictation unavailable");

  s_window = window_create();
  if (!s_window) {
    APP_LOG(APP_LOG_LEVEL_ERROR, "window create failed");
    return;
  }
  window_set_background_color(s_window, GColorBlack);
  window_set_window_handlers(s_window, (WindowHandlers){
                                           .load = prv_window_load,
                                           .unload = prv_window_unload,
                                       });
  window_stack_push(s_window, true);
}

static void prv_deinit(void) {
  if (s_window) {
    window_destroy(s_window);
    s_window = NULL;
  }
  if (s_dictation) {
    dictation_session_destroy(s_dictation);
    s_dictation = NULL;
  }
  app_message_deregister_callbacks();
}

int main(void) {
  prv_init();
  APP_LOG(APP_LOG_LEVEL_INFO, "ora init dictation=%d", s_dictation ? 1 : 0);
  app_event_loop();
  prv_deinit();
  return 0;
}
