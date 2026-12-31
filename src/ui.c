#include "ui.h"
#include "app.h"
#include "audio.h"
#include "config.h"
#include "dsu.h"
#include "gamepad.h"
#include "info.h"
#include "smart.h"
#include "switchctl.h"
#include <stdarg.h>
#include <string.h>

/* Catppuccin Mocha; base shades tinted deep blue (Bluetooth) */
#define C_BG     0x0f172a
#define C_SURF   0x1b2742
#define C_SEL    0x2c3d63
#define C_BORDER 0x48608f
#define C_TEXT   0xcdd6f4
#define C_SUB    0xa6adc8
#define C_DIM    0x6c7086
#define C_BLUE   0x89b4fa
#define C_GREEN  0xa6e3a1
#define C_YELLOW 0xf9e2af
#define C_RED    0xf38ba8
#define C_MAUVE  0xcba6f7
#define C_TEAL   0x94e2d5
#define C_PEACH  0xfab387
#define C_HOVER  0x233252

static struct notcurses *nc;
static struct ncplane *P;

static char *sel_path; /* not the address: several adapters can list the same device */
static int sel_idx;
static int scroll;
static int filter;
static char *search;
static const char *filter_names[] = {"all", "paired", "nearby", "connected", "favorites"};

static const char *spin[] = {"⠦", "⠖", "⠲", "⠴"};

typedef enum { M_MENU, M_PROMPT, M_INFO } ModalKind;

typedef struct {
  ModalKind kind;
  char *title, *text, *tag;
  GPtrArray *items;
  int sel;
  GString *input;
  gboolean numeric;
  MenuCb mcb;
  PromptCb pcb;
  gpointer ud;
  GDestroyNotify free_ud;
} Modal;

static GPtrArray *modals;

/* Mouse: clickable regions are registered while drawing each frame. */
typedef enum { HIT_KEY, HIT_ROW, HIT_ITEM, HIT_MODAL, HIT_SCROLL } HitKind;

typedef struct {
  int y, x, h, w;
  HitKind kind;
  int value; /* key code, list index or menu item index */
} Hit;

static GArray *hits;
static int mouse_y = -1, mouse_x = -1;
static gboolean mouse_inert; /* a modal covers the screen: no hover below it */
static Hit last_hover;
/* Scrollable panels: top = first visible content row, len = content rows,
 * view = visible rows starting at screen row y; x/w = panel, bar_x = scrollbar. */
typedef struct {
  int top, len, view;
  int y, x, w, bar_x;
  gboolean follow; /* stick to the end (event log) */
} Scroll;
enum { SC_LIST, SC_DETAILS, SC_LOG, N_SC };
static Scroll scrolls[N_SC] = {[SC_LOG] = {.follow = TRUE}};
static Scroll *sb_drag; /* scrollbar being dragged */
/* details content is drawn with a row offset, clipped to the visible rows */
static int clip_top = G_MININT, clip_bot = G_MAXINT, y_shift;
static char *det_path;
static gboolean have_hover;
static gboolean button_down;
static int last_click_row = -1;
static gint64 last_click_time;

/* ---------- drawing primitives ---------- */

static const char *spinner(void) {
  return spin[(g_get_monotonic_time() / 150000) % G_N_ELEMENTS(spin)];
}

static int char_w(gunichar c) {
  if (g_unichar_iszerowidth(c))
    return 0;
  return g_unichar_iswide(c) ? 2 : 1;
}

static int text_w(const char *s) {
  int w = 0;
  for (const char *p = s; p && *p; p = g_utf8_next_char(p))
    w += char_w(g_utf8_get_char(p));
  return w;
}

/* bytes of s that fit into cols columns */
static int fit(const char *s, int cols, int *width) {
  int w = 0;
  const char *p = s;
  while (*p) {
    int cw = char_w(g_utf8_get_char(p));
    if (w + cw > cols)
      break;
    w += cw;
    p = g_utf8_next_char(p);
  }
  if (width)
    *width = w;
  return p - s;
}

static void hit_add(int y, int x, int h, int w, HitKind kind, int value) {
  Hit hit = {y, x, h, w, kind, value};
  g_array_append_val(hits, hit);
}

static gboolean hovered(int y, int x, int h, int w) {
  return !mouse_inert && mouse_y >= y && mouse_y < y + h && mouse_x >= x && mouse_x < x + w;
}

static const Hit *hit_at(int y, int x) {
  for (guint i = hits ? hits->len : 0; i > 0; i--) { /* topmost = registered last */
    const Hit *h = &g_array_index(hits, Hit, i - 1);
    if (y >= h->y && y < h->y + h->h && x >= h->x && x < h->x + h->w)
      return h;
  }
  return NULL;
}

static void bg(uint32_t c) { ncplane_set_bg_rgb(P, c); }
static void bold(gboolean on) { ncplane_set_styles(P, on ? NCSTYLE_BOLD : NCSTYLE_NONE); }

static int put(int y, int x, int maxw, uint32_t fg, const char *s) {
  if (!s || maxw <= 0)
    return 0;
  int w;
  int bytes = fit(s, maxw, &w);
  if (!bytes)
    return 0;
  y -= y_shift;
  if (y < clip_top || y >= clip_bot)
    return w;
  ncplane_set_fg_rgb(P, fg);
  ncplane_putnstr_yx(P, y, x, bytes, s);
  return w;
}

G_GNUC_PRINTF(5, 6)
static int putf(int y, int x, int maxw, uint32_t fg, const char *fmt, ...) {
  va_list ap;
  va_start(ap, fmt);
  g_autofree char *s = g_strdup_vprintf(fmt, ap);
  va_end(ap);
  return put(y, x, maxw, fg, s);
}

/* text that sends `key` when clicked; highlighted while hovered */
static int put_link(int y, int x, int maxw, uint32_t fg, uint32_t back, const char *s, uint32_t key) {
  int w = MIN(text_w(s), maxw);
  gboolean hov = hovered(y, x, 1, w);
  if (w > 0)
    hit_add(y, x, 1, w, HIT_KEY, key);
  bg(hov ? C_SEL : back);
  int n = put(y, x, maxw, hov ? C_TEXT : fg, s);
  bg(back);
  return n;
}

static void fill(int y, int x, int h, int w, uint32_t color) {
  bg(color);
  ncplane_set_fg_rgb(P, C_TEXT);
  for (int r = 0; r < h; r++)
    for (int c = 0; c < w; c++)
      ncplane_putchar_yx(P, y + r, x + c, ' ');
}

static void box(int y, int x, int h, int w, uint32_t fg, uint32_t back, const char *title, uint32_t tfg) {
  uint64_t ch = 0;
  ncchannels_set_fg_rgb(&ch, fg);
  ncchannels_set_bg_rgb(&ch, back);
  ncplane_cursor_move_yx(P, y, x);
  ncplane_rounded_box(P, 0, ch, y + h - 1, x + w - 1, 0);
  if (title) {
    bg(back);
    bold(TRUE);
    put(y, x + 2, w - 4, tfg, title);
    bold(FALSE);
  }
}

static uint32_t rssi_color(int rssi) {
  return rssi >= -60 ? C_GREEN : rssi >= -70 ? C_YELLOW : rssi >= -80 ? C_PEACH : C_RED;
}

static int signal_bars(int y, int x, gboolean have, int rssi) {
  int level = !have ? 0 : rssi >= -55 ? 4 : rssi >= -67 ? 3 : rssi >= -78 ? 2 : 1;
  for (int i = 0; i < 4; i++)
    put(y, x + i, 1, i < level ? rssi_color(rssi) : C_BORDER, "━");
  return 4;
}

/* Braille sparkline: two samples per cell, 4 dot rows each. */
static void sparkline(int y, int x, int maxw, const gint16 *v, int len) {
  static const unsigned left[] = {0x40, 0x44, 0x46, 0x47};
  static const unsigned right[] = {0x80, 0xa0, 0xb0, 0xb8};
  int n = MIN(len, maxw * 2);
  const gint16 *s = v + len - n;
  for (int i = 0; i < n; i += 2) {
    int a = s[i], b = i + 1 < n ? s[i + 1] : -200;
    unsigned bits = left[CLAMP((a + 100) * 4 / 50, 0, 3)];
    if (i + 1 < n)
      bits |= right[CLAMP((b + 100) * 4 / 50, 0, 3)];
    char buf[8];
    buf[g_unichar_to_utf8(0x2800 + bits, buf)] = 0;
    put(y, x + i / 2, 1, rssi_color(MAX(a, b)), buf);
  }
}

static uint32_t batt_color(int pct) {
  return pct > 50 ? C_GREEN : pct > 20 ? C_YELLOW : C_RED;
}

/* ---------- device list ---------- */

static gboolean has_rssi(BtDevice *d, gint64 *rssi) {
  int v;
  if (!bz_rssi(d, &v))
    return FALSE;
  *rssi = v;
  return TRUE;
}

static int rank(BtDevice *d) {
  if (bz_bool(d->dev, "Connected")) return 0;
  if (config_is_fav(d->address)) return 1;
  if (bz_bool(d->dev, "Paired")) return 2;
  if (bz_has_name(d)) return 3;
  return 4;
}

static gint dev_cmp(gconstpointer a, gconstpointer b) {
  BtDevice *x = *(BtDevice **)a, *y = *(BtDevice **)b;
  int rx = rank(x), ry = rank(y);
  if (rx != ry)
    return rx - ry;
  gint64 sx = -200, sy = -200;
  has_rssi(x, &sx);
  has_rssi(y, &sy);
  if (sx != sy)
    return sy > sx ? 1 : -1;
  g_autofree char *nx = bz_name(x), *ny = bz_name(y);
  int c = g_ascii_strcasecmp(nx, ny);
  if (!c)
    c = strcmp(x->address, y->address);
  return c ? c : strcmp(x->path, y->path);
}

static gboolean visible_dev(BtDevice *d) {
  gboolean conn = bz_bool(d->dev, "Connected"), paired = bz_bool(d->dev, "Paired");
  gint64 r;
  switch (filter) {
  case 1: if (!paired) return FALSE; break;
  case 2: if (!conn && !has_rssi(d, &r)) return FALSE; break;
  case 3: if (!conn) return FALSE; break;
  case 4: if (!config_is_fav(d->address)) return FALSE; break;
  }
  if (cfg.hide_unnamed && !paired && !bz_has_name(d))
    return FALSE;
  if (search && *search) {
    g_autofree char *name = bz_name(d);
    g_autofree char *hay = g_utf8_casefold(name, -1);
    g_autofree char *needle = g_utf8_casefold(search, -1);
    if (!strstr(hay, needle) && !strcasestr(d->address, search))
      return FALSE;
  }
  return TRUE;
}

static GPtrArray *visible(void) {
  GPtrArray *all = bz_devices();
  GPtrArray *out = g_ptr_array_new();
  for (guint i = 0; i < all->len; i++)
    if (visible_dev(all->pdata[i]))
      g_ptr_array_add(out, all->pdata[i]);
  g_ptr_array_unref(all);
  g_ptr_array_sort(out, dev_cmp);
  return out;
}

static int find_sel(GPtrArray *list) {
  for (guint i = 0; sel_path && i < list->len; i++)
    if (g_str_equal(((BtDevice *)list->pdata[i])->path, sel_path))
      return i;
  return -1;
}

static void select_idx(GPtrArray *list, int idx) {
  if (!list->len) {
    g_clear_pointer(&sel_path, g_free);
    sel_idx = 0;
    return;
  }
  idx = CLAMP(idx, 0, (int)list->len - 1);
  g_free(sel_path);
  sel_path = g_strdup(((BtDevice *)list->pdata[idx])->path);
  sel_idx = idx;
}

static int sync_sel(GPtrArray *list) {
  int i = find_sel(list);
  if (i < 0)
    select_idx(list, sel_idx);  /* device vanished: keep position */
  else
    sel_idx = i;
  return list->len ? sel_idx : -1;
}

BtDevice *ui_selected(void) {
  g_autoptr(GPtrArray) list = visible();
  int i = sync_sel(list);
  return i >= 0 ? list->pdata[i] : NULL;
}

void ui_move(int delta) {
  g_autoptr(GPtrArray) list = visible();
  int i = sync_sel(list);
  if (i >= 0)
    select_idx(list, i + delta);
  app_dirty();
}

void ui_cycle_filter(void) {
  filter = (filter + 1) % G_N_ELEMENTS(filter_names);
  app_log(LOG_INFO, "Filter: %s", filter_names[filter]);
}

void ui_set_search(const char *s) {
  g_free(search);
  search = s && *s ? g_strdup(s) : NULL;
  app_dirty();
}

/* ---------- scrolling ---------- */

static void scroll_set(Scroll *s, int top) {
  s->top = CLAMP(top, 0, MAX(0, s->len - s->view));
  s->follow = s->top >= s->len - s->view;
}

/* thumb on the panel's right border; its size and position follow the view */
static void scrollbar(int id) {
  Scroll *s = &scrolls[id];
  if (s->len <= s->view || s->view < 1)
    return;
  int th = MAX(1, s->view * s->view / s->len);
  int ty = (s->view - th) * s->top / (s->len - s->view);
  gboolean hov = sb_drag == s || (!sb_drag && hovered(s->y, s->bar_x, s->view, 1));
  for (int i = ty; i < ty + th; i++)
    put(s->y + i, s->bar_x, 1, hov ? C_BLUE : C_SUB, "┃");
  hit_add(s->y, s->bar_x, s->view, 1, HIT_SCROLL, id);
}

/* scrollbar click/drag: content position for a screen row */
static int scroll_pos(Scroll *s, int row) {
  int r = CLAMP(row - s->y, 0, s->view - 1);
  return s->view > 1 ? r * MAX(0, s->len - s->view) / (s->view - 1) : 0;
}

static Scroll *scroll_at(int y, int x) {
  for (int i = 0; i < N_SC; i++) {
    Scroll *s = &scrolls[i];
    if (y >= s->y && y < s->y + s->view && x >= s->x && x < s->x + s->w)
      return s;
  }
  return NULL;
}

void ui_scroll_details(int delta) {
  Scroll *s = &scrolls[SC_DETAILS];
  scroll_set(s, s->top + delta);
  app_dirty();
}

/* virtual pad state of a Wii device; NULL when there's nothing to show */
static const char *wii_pad_state(BtDevice *d, uint32_t *col) {
  gboolean conn = bz_bool(d->dev, "Connected");
  if (!bz_is_wii(d) || (!conn && !bz_bool(d->dev, "Paired")))
    return NULL;
  if (!cfg.wii_gamepad) {
    *col = C_DIM;
    return "off";
  }
  if (gamepad_has(d->address)) {
    *col = C_GREEN;
    return "on";
  }
  *col = conn ? C_YELLOW : C_DIM;
  return conn ? "starting" : "when connected";
}

static void draw_device_row(int y, int x, int w, BtDevice *d, int idx, gboolean selected) {
  hit_add(y, x, 1, w, HIT_ROW, idx);
  uint32_t back = selected ? C_SEL : hovered(y, x, 1, w) ? C_HOVER : C_BG;
  fill(y, x, 1, w, back);
  bg(back);
  gboolean conn = bz_bool(d->dev, "Connected"), paired = bz_bool(d->dev, "Paired");
  gboolean trusted = bz_bool(d->dev, "Trusted"), blocked = bz_bool(d->dev, "Blocked");
  gint64 rssi = 0;
  gboolean have_rssi = has_rssi(d, &rssi);
  g_autofree char *icon = bz_str(d->dev, "Icon");
  g_autofree char *name = bz_label(d);

  if (selected)
    put(y, x, 1, C_BLUE, "▌");
  if (config_is_fav(d->address))
    put(y, x + 1, 1, C_YELLOW, "★");
  put(y, x + 3, 1, conn ? C_GREEN : paired ? C_BLUE : C_SUB, info_icon_glyph(icon));

  int right = 14;
  BtAdapter *ad = bz_showing_all() && bz_adapters()->len > 1 ? bz_dev_adapter(d) : NULL;
  g_autofree char *ad_base = ad ? g_path_get_basename(ad->path) : NULL;
  int adw = ad_base ? text_w(ad_base) + 1 : 0;
  if (ad_base && w - 5 - right - adw - 1 >= 8) /* keep at least a short name */
    put(y, x + w - right - adw - 1, adw, C_DIM, ad_base);
  else
    adw = 0;
  guint32 body, buttons;
  gboolean colored = switchctl_colors(d, &body, &buttons);
  if (colored) { /* the coloured Ⓛ / Ⓡ below replaces the name's " (L)" / " (R)" */
    const char *g = switchctl_glyph(d);
    const char *side = g_str_equal(g, "Ⓛ") ? " (L)" : g_str_equal(g, "Ⓡ") ? " (R)" : NULL;
    if (side && g_str_has_suffix(name, side))
      name[strlen(name) - strlen(side)] = '\0';
  }
  bold(conn);
  uint32_t ncol = blocked ? C_RED : conn ? C_TEXT : (paired || have_rssi) ? C_TEXT : C_DIM;
  int nw = put(y, x + 5, w - 5 - right - adw - 1, ncol, name);
  bold(FALSE);
  uint32_t pcol;
  const char *pad = bz_bool(d->dev, "Connected") ? wii_pad_state(d, &pcol) : NULL;
  if (pad) {
    g_autofree char *tag = g_str_equal(pad, "on") ? g_strdup("[pad]") : g_strdup_printf("[pad %s]", pad);
    put(y, x + 6 + nw, w - 6 - nw - right - adw - 1, pcol, tag);
  }
  if (colored) /* the controller's own colour */
    put(y, x + 6 + nw, w - 6 - nw - right - adw - 1, body, switchctl_glyph(d));

  int rx = x + w - right;
  if (d->busy) {
    g_autofree char *b = g_strdup_printf("%s %s", spinner(), d->busy);
    int bw = MIN(text_w(b), right);
    put(y, x + w - bw - 1, bw, C_YELLOW, b);
    return;
  }
  if (blocked)
    put(y, rx, 1, C_RED, "⊘");
  else
    put(y, rx, 1, conn ? C_GREEN : C_BORDER, conn ? "●" : "·");
  put(y, rx + 1, 1, paired ? C_BLUE : C_BORDER, paired ? "◆" : "·");
  put(y, rx + 2, 1, trusted ? C_TEAL : C_BORDER, trusted ? "✓" : "·");
  int pct = bz_battery(d);
  if (pct >= 0)
    putf(y, rx + 4, 4, batt_color(pct), "%3d%%", pct);
  signal_bars(y, rx + 9, have_rssi, (int)rssi);
}

static void draw_devices(int y, int x, int h, int w) {
  g_autoptr(GPtrArray) list = visible();
  g_autofree char *title = NULL;
  GString *t = g_string_new(NULL);
  g_string_printf(t, " Devices %u ", list->len);
  if (filter)
    g_string_append_printf(t, "· %s ", filter_names[filter]);
  if (search)
    g_string_append_printf(t, "· /%s ", search);
  title = g_string_free(t, FALSE);
  bg(C_BG);
  box(y, x, h, w, C_BORDER, C_BG, NULL, 0);
  bold(TRUE);
  put_link(y, x + 2, w - 4, C_BLUE, C_BG, title, NCKEY_TAB);
  bold(FALSE);
  g_autoptr(GPtrArray) all = bz_devices();
  int nconn = 0, npaired = 0;
  for (guint i = 0; i < all->len; i++) {
    nconn += bz_bool(((BtDevice *)all->pdata[i])->dev, "Connected");
    npaired += bz_bool(((BtDevice *)all->pdata[i])->dev, "Paired");
  }
  g_autofree char *counts = g_strdup_printf(" %d connected · %d paired · %u seen ", nconn, npaired, all->len);
  int cw = text_w(counts);
  if (cw + 14 <= w) /* bottom border, right; the scroll position goes left */
    put(y + h - 1, x + w - cw - 2, cw, C_SUB, counts);

  int inner = h - 3;
  bg(C_BG);
  put(y + 1, x + 2, w - 4, C_DIM, "   Name");
  put(y + 1, x + w - 15, 14, C_DIM, "CPT  Bat  Sig");

  if (!list->len) {
    const char *msg = search || filter ? "No matches — Tab: filter, Esc: clear search"
                                       : "No devices — press s to scan";
    put(y + h / 2, x + MAX(2, (w - text_w(msg)) / 2), w - 4, C_DIM, msg);
    scrolls[SC_LIST].view = 0;
    return;
  }
  int sel = sync_sel(list);
  if (sel < scroll)
    scroll = sel;
  if (sel >= scroll + inner)
    scroll = sel - inner + 1;
  scroll = CLAMP(scroll, 0, MAX(0, (int)list->len - inner));
  for (int i = 0; i < inner && scroll + i < (int)list->len; i++)
    draw_device_row(y + 2 + i, x + 1, w - 2, list->pdata[scroll + i], scroll + i, scroll + i == sel);
  /* the list scrolls with the selection; its bar only shows and sets it */
  Scroll *s = &scrolls[SC_LIST];
  *s = (Scroll){.top = scroll, .len = list->len, .view = inner, .y = y + 2, .x = x, .w = w, .bar_x = x + w - 1};
  scrollbar(SC_LIST);
  if ((int)list->len > inner) {
    bg(C_BG);
    putf(y + h - 1, x + 2, 10, C_DIM, " %d/%u ", sel + 1, list->len);
  }
}

/* ---------- details ---------- */

typedef struct {
  int y, x, w, bottom;
} Cursor;

static gboolean row_ok(Cursor *c) { return c->y < c->bottom; }

static void section(Cursor *c, const char *title) {
  if (c->y > 0 && row_ok(c))
    c->y++;
  if (!row_ok(c))
    return;
  bold(TRUE);
  put(c->y++, c->x, c->w, C_MAUVE, title);
  bold(FALSE);
}

static int label(Cursor *c, const char *l) {
  put(c->y, c->x + 1, 12, C_SUB, l);
  return c->x + 14;
}

static void kv(Cursor *c, const char *l, uint32_t col, const char *v) {
  if (!row_ok(c) || !v)
    return;
  int vx = label(c, l);
  put(c->y++, vx, c->w - 14, col, v);
}

/* a device's own colour: glyph in that colour, official name if known, hex */
static void color_row(Cursor *c, const char *l, const char *glyph, guint32 rgb) {
  if (!row_ok(c))
    return;
  int vx = label(c, l);
  put(c->y, vx, 2, rgb, glyph);
  const char *name = switchctl_color_name(rgb);
  g_autofree char *v = name ? g_strdup_printf("%s · #%06X", name, rgb) : g_strdup_printf("#%06X", rgb);
  put(c->y++, vx + 2, c->w - 16, C_TEXT, v);
}

/* DSU motion server rows of a Wii device's details */
static void wii_motion_rows(Cursor *c, BtDevice *d, gboolean conn) {
  DsuState st = dsu_state();
  switch (st) {
  case DSU_OFF:       kv(c, "Motion", C_DIM, "○ off (e: on)"); return;
  case DSU_PORT_BUSY: kv(c, "Motion", C_RED, "○ UDP port " G_STRINGIFY(DSU_PORT) " busy: another motion server? (e: off)"); return;
  case DSU_STARTING:  kv(c, "Motion", C_YELLOW, "○ starting (e: off)"); return;
  default:            kv(c, "Motion", C_GREEN, "● on · UDP 127.0.0.1:" G_STRINGIFY(DSU_PORT) " (e: off)");
  }
  int rs = dsu_slot(d->address, FALSE), ns = dsu_slot(d->address, TRUE);
  if (rs >= 0) {
    g_autofree char *v = ns >= 0 ? g_strdup_printf("Remote %d · Nunchuk %d", rs, ns) : g_strdup_printf("Remote %d", rs);
    kv(c, "Motion slots", C_TEXT, v);
  } else {
    kv(c, "Motion slots", conn ? C_YELLOW : C_DIM, conn ? "starting" : "when connected");
  }
  kv(c, "Emulator", st == DSU_READING ? C_GREEN : C_DIM, st == DSU_READING ? "● reading motion" : "○ none reading yet");
}

static char *ago(gint64 t) {
  if (!t)
    return g_strdup("never (this session)");
  gint64 s = (g_get_monotonic_time() - t) / G_USEC_PER_SEC;
  if (s < 2) return g_strdup("just now");
  if (s < 120) return g_strdup_printf("%llds ago", (long long)s);
  return g_strdup_printf("%lldm ago", (long long)s / 60);
}

/* hid-wiimote sysfs values (devtype, extension) → display names */
static const char *wii_name(const char *v) {
  static const char *names[][2] = {
    {"gen10", "Wii Remote"}, {"gen20", "Wii Remote Plus"}, {"balanceboard", "Balance Board"},
    {"procontroller", "Wii U Pro Controller"}, {"none", "none plugged in"}, {"nunchuk", "Nunchuk"},
    {"classic", "Classic Controller"}, {"motionp", "MotionPlus"}, {"motionp+nunchuk", "MotionPlus + Nunchuk"},
    {"motionp+classic", "MotionPlus + Classic Controller"}, {"drums", "Drums"}, {"guitar", "Guitar"},
  };
  for (gsize i = 0; v && i < G_N_ELEMENTS(names); i++)
    if (g_str_equal(v, names[i][0]))
      return names[i][1];
  return v;
}

static void draw_details(int y, int x, int h, int w) {
  bg(C_BG);
  box(y, x, h, w, C_BORDER, C_BG, " Details ", C_BLUE);
  BtDevice *d = ui_selected();
  if (!d) {
    put(y + 2, x + 3, w - 6, C_DIM, "Select a device");
    scrolls[SC_DETAILS].view = 0;
    return;
  }
  Scroll *s = &scrolls[SC_DETAILS];
  if (g_strcmp0(det_path, d->path) != 0) { /* new selection starts at the top */
    g_free(det_path);
    det_path = g_strdup(d->path);
    s->top = 0;
  }
  s->y = y + 1, s->x = x, s->w = w, s->bar_x = x + w - 1, s->view = h - 2;
  scroll_set(s, s->top); /* len is from the last frame */
  Cursor c = {.y = y + 1, .x = x + 2, .w = w - 4, .bottom = G_MAXINT};
  clip_top = y + 1, clip_bot = y + h - 1, y_shift = s->top;
  bg(C_BG);

  g_autofree char *alias = bz_name(d);
  g_autofree char *name = bz_str(d->dev, "Name");
  g_autofree char *atype = bz_str(d->dev, "AddressType");
  g_autofree char *icon = bz_str(d->dev, "Icon");
  g_autofree char *modalias = bz_str(d->dev, "Modalias");
  gint64 cls = 0, appearance = 0, rssi = 0, txp = 0;
  gboolean have_cls = bz_int(d->dev, "Class", &cls);
  gboolean have_app = bz_int(d->dev, "Appearance", &appearance);
  gboolean have_rssi = has_rssi(d, &rssi);
  gboolean have_tx = bz_int(d->dev, "TxPower", &txp);
  gboolean conn = bz_bool(d->dev, "Connected"), paired = bz_bool(d->dev, "Paired");

  bold(TRUE);
  put(c.y, c.x, 2, C_BLUE, info_icon_glyph(icon));
  put(c.y++, c.x + 2, c.w - 2, C_TEXT, alias);
  bold(FALSE);
  if (name && !g_str_equal(name, alias))
    kv(&c, "Real name", C_TEXT, name);
  g_autofree char *addr = g_strdup_printf("%s  (%s)", d->address, atype ? atype : "?");
  kv(&c, "Address", C_TEXT, addr);
  BtAdapter *ad = bz_dev_adapter(d);
  if (ad) {
    g_autofree char *ad_alias = bz_str(ad->proxy, "Alias");
    g_autofree char *ad_addr = bz_str(ad->proxy, "Address");
    g_autofree char *ad_base = g_path_get_basename(ad->path);
    g_autofree char *ad_s = g_strdup_printf("%s · %s · %s", ad_base, ad_alias ? ad_alias : "?", ad_addr ? ad_addr : "?");
    kv(&c, "Adapter", C_TEXT, ad_s);
  }
  g_autofree char *type = have_cls
      ? g_strdup_printf("%s · %s · class 0x%06llX", info_icon_label(icon), info_major_class(cls), (long long)cls)
      : g_strdup(info_icon_label(icon));
  kv(&c, "Type", C_TEXT, type);
  if (have_app) {
    g_autofree char *a = g_strdup_printf("0x%04llX", (long long)appearance);
    kv(&c, "Appearance", C_TEXT, a);
  }
  g_autofree char *vendor = info_modalias(modalias);
  if (!vendor) {
    g_autoptr(GVariant) md = bz_prop(d->dev, "ManufacturerData");
    if (md && g_variant_n_children(md) > 0) {
      guint16 id;
      g_autoptr(GVariant) val = NULL;
      g_variant_get_child(md, 0, "{qv}", &id, &val);
      const char *co = info_company(id);
      vendor = co ? g_strdup_printf("%s (advertised)", co) : g_strdup_printf("company 0x%04X", id);
    }
  }
  kv(&c, "Vendor", C_TEXT, vendor);

  section(&c, "State");
  if (row_ok(&c)) {
    int vx = label(&c, "Connection");
    if (conn)
      put(c.y, vx, c.w - 14, C_GREEN,
          bz_bool(d->dev, "ServicesResolved") ? "● Connected · services ready" : "● Connected");
    else
      put(c.y, vx, c.w - 14, C_DIM, "○ Disconnected");
    c.y++;
  }
  kv(&c, "Pairing", paired ? C_BLUE : C_DIM,
     paired ? (bz_bool(d->dev, "Bonded") ? "◆ Paired · bonded" : "◆ Paired")
            : bz_bool(d->dev, "LegacyPairing") ? "○ Not paired (legacy PIN)" : "○ Not paired");
  if (bz_bool(d->dev, "Blocked"))
    kv(&c, "Trust", C_RED, "⊘ Blocked");
  else
    kv(&c, "Trust", bz_bool(d->dev, "Trusted") ? C_TEAL : C_DIM,
       bz_bool(d->dev, "Trusted") ? "✓ Trusted · auto-accepts connections" : "✗ Not trusted");
  kv(&c, "Favorite", config_is_fav(d->address) ? C_YELLOW : C_DIM,
     config_is_fav(d->address) ? "★ Auto-reconnect" : "– (f to add)");
  if (d->busy) {
    g_autofree char *b = g_strdup_printf("%s %s", spinner(), d->busy);
    kv(&c, "Activity", C_YELLOW, b);
  }

  section(&c, "Signal");
  if (row_ok(&c)) {
    int vx = label(&c, "RSSI");
    g_autoptr(GVariant) scan = bz_prop(d->dev, "RSSI");
    if (have_rssi) {
      gboolean est = !scan && !d->link_le; /* BR/EDR link value is relative */
      int n = putf(c.y, vx, c.w - 14, rssi_color(rssi), "%s%lld dBm  ", est ? "≈ " : "", (long long)rssi);
      signal_bars(c.y, vx + n, TRUE, rssi);
      const char *q = rssi >= -55 ? "excellent" : rssi >= -67 ? "good" : rssi >= -78 ? "fair" : "weak";
      put(c.y, vx + n + 5, c.w - 14 - n - 5, C_SUB, q);
      c.y++;
      if (!scan) {
        g_autofree char *src = est ? g_strdup_printf("live link, %+d dB vs. golden range", d->link_rssi)
                                   : g_strdup("live link");
        kv(&c, "Source", C_SUB, src);
      }
    } else {
      put(c.y++, vx, c.w - 14, C_DIM, conn ? "measuring…" : "not in range / not scanning");
    }
  }
  if (d->hist_len > 1 && row_ok(&c)) {
    int vx = label(&c, "History");
    sparkline(c.y++, vx, c.w - 14, d->rssi_hist, d->hist_len);
  }
  if (have_tx) {
    g_autofree char *t = g_strdup_printf("%lld dBm", (long long)txp);
    kv(&c, "Tx power", C_TEXT, t);
  }
  g_autofree char *seen = ago(d->last_seen);
  kv(&c, "Last seen", C_TEXT, seen);
  int pct = bz_battery(d);
  if (pct >= 0 && row_ok(&c)) {
    int vx = label(&c, "Battery");
    for (int i = 0; i < 10; i++)
      put(c.y, vx + i, 1, i < (pct + 5) / 10 ? batt_color(pct) : C_BORDER, "━");
    putf(c.y++, vx + 11, 6, batt_color(pct), "%d%%", pct);
  }
  guint32 body, buttons;
  if (switchctl_colors(d, &body, &buttons)) {
    color_row(&c, "Color", switchctl_glyph(d), body);
    color_row(&c, "Buttons", switchctl_glyph(d), buttons);
  }

  if (bz_is_wii(d)) {
    section(&c, "Wii");
    if (!paired)
      kv(&c, "Pairing", C_TEXT, "press the red SYNC button, then Enter (not 1+2)");
    g_autofree char *dev = conn ? bz_hid_attr(d, "devtype") : NULL;
    g_autofree char *ext = conn ? bz_hid_attr(d, "extension") : NULL;
    const char *model = wii_name(dev), *extn = wii_name(ext);
    kv(&c, "Model", C_TEXT, model);
    kv(&c, "Extension", ext && g_str_equal(ext, "none") ? C_DIM : C_TEXT, extn);
    uint32_t pcol;
    const char *pad = wii_pad_state(d, &pcol);
    if (pad) {
      g_autofree char *v = g_str_equal(pad, "on") ? g_strdup("● on · \"" GAMEPAD_NAME "\" (w: off)")
                         : g_str_equal(pad, "off") ? g_strdup("○ off (w: on)")
                         : g_strdup_printf("○ %s", pad);
      kv(&c, "Virtual pad", pcol, v);
    }
    if (pad) /* shown for the same devices as the pad */
      wii_motion_rows(&c, d, conn);
  }

  if (conn && smart_is_audio(d)) {
    const AudioInfo *ai = audio_cached(d->address);
    section(&c, "Audio");
    if (!ai->card) {
      kv(&c, "Status", C_DIM, "no PipeWire card yet");
    } else {
      kv(&c, "Profile", C_TEXT, audio_profile_desc(ai, ai->active));
      if (ai->sink)
        kv(&c, "Output", ai->is_default ? C_GREEN : C_SUB,
           ai->is_default ? "● default output" : "○ not default (u to use)");
      else
        kv(&c, "Output", C_DIM, "no sink in this profile");
    }
  }

  g_auto(GStrv) uuids = bz_strv(d->dev, "UUIDs");
  if (uuids && *uuids) {
    section(&c, "Services");
    int col = 0, colw = MAX(20, (c.w - 1) / 2);
    for (char **u = uuids; *u && row_ok(&c); u++) {
      const char *n = info_uuid_name(*u);
      g_autofree char *s = n ? g_strdup_printf("• %s", n) : g_strdup_printf("• %.8s…", *u);
      put(c.y, c.x + 1 + col * colw, colw - 1, n ? C_TEXT : C_DIM, s);
      if (++col * colw + colw > c.w) {
        col = 0;
        c.y++;
      }
    }
    if (col)
      c.y++;
  }
  s->len = c.y - (y + 1);
  clip_top = G_MININT, clip_bot = G_MAXINT, y_shift = 0;
  scrollbar(SC_DETAILS);
}

/* ---------- header, log, footer ---------- */

static void draw_header(int width) {
  fill(0, 0, 1, width, C_SURF);
  /* the clock stays at the right edge; everything else is clipped before it */
  g_autoptr(GDateTime) now = g_date_time_new_now_local();
  g_autofree char *clock = g_date_time_format(now, " %H:%M:%S ");
  int cw = text_w(clock);
  if (width >= 40)
    put(0, width - cw, cw, C_SUB, clock);
  int cols = width >= 40 ? width - cw - 1 : width;
  bg(C_SURF);
  bold(TRUE);
  int x = put(0, 1, cols, C_BLUE, " ᛒ Bluetooth Manager ") + 1;
  bold(FALSE);
  x += put(0, x, cols - x, C_DIM, "v" APP_VERSION " ");
  BtAdapter *a = bz_adapter();
  if (!a) {
    put(0, x + 1, cols - x, C_RED, "no adapter");
    return;
  }
  GPtrArray *ads = bz_adapters();
  gboolean multi = bz_showing_all() && ads->len > 1;
  guint npw = 0, npair = 0, nvis = 0;
  for (guint i = 0; i < ads->len; i++) {
    BtAdapter *o = ads->pdata[i];
    if (multi || o == a) {
      npw += bz_bool(o->proxy, "Powered");
      npair += bz_bool(o->proxy, "Pairable");
      nvis += bz_bool(o->proxy, "Discoverable");
    }
  }
  g_autofree char *info = NULL;
  if (multi) {
    info = g_strdup_printf(" All adapters (%u) ", ads->len);
  } else {
    g_autofree char *alias = bz_str(a->proxy, "Alias");
    g_autofree char *base = g_path_get_basename(a->path);
    info = g_strdup_printf(" %s · %s ", base, alias ? alias : "?");
  }
  x += put_link(0, x, cols - x, C_SUB, C_SURF, info, 'a');

  gboolean pw = npw > 0;
  g_autofree char *pws = multi && pw && npw < ads->len ? g_strdup_printf("● %u/%u ON", npw, ads->len)
                                                       : g_strdup(pw ? "● ON" : "○ OFF");
  x += put_link(0, x + 1, cols - x, !pw ? C_RED : multi && npw < ads->len ? C_YELLOW : C_GREEN, C_SURF, pws, 'a') + 2;
  if (bz_discovering()) {
    g_autofree char *s = g_strdup_printf("%s Scanning", spinner());
    x += put_link(0, x + 1, cols - x, C_TEAL, C_SURF, s, 's') + 2;
  } else if (pw) {
    x += put_link(0, x + 1, cols - x, C_DIM, C_SURF, "○ Idle", 's') + 2;
  }
  if (npair)
    x += put(0, x + 1, cols - x, C_MAUVE, "Pairable") + 2;
  if (nvis)
    x += put(0, x + 1, cols - x, C_PEACH, "Visible") + 2;

  g_autoptr(GPtrArray) all = bz_devices();
  int wii = 0, wii_conn = 0;
  for (guint i = 0; i < all->len; i++) {
    BtDevice *d = all->pdata[i];
    gboolean c = bz_bool(d->dev, "Connected");
    if ((c || bz_bool(d->dev, "Paired")) && bz_is_wii(d)) {
      wii++;
      wii_conn += c;
    }
  }
  if (wii) { /* virtual Wii pad: w toggles it */
    if (!cfg.wii_gamepad)
      x += put_link(0, x + 1, cols - x, C_DIM, C_SURF, "○ Wii pad off", 'w') + 2;
    else if (gamepad_count())
      x += put_link(0, x + 1, cols - x, C_GREEN, C_SURF, "● Wii pad", 'w') + 2;
    else
      x += put_link(0, x + 1, cols - x, wii_conn ? C_YELLOW : C_DIM, C_SURF,
                    wii_conn ? "○ Wii pad starting" : "○ Wii pad", 'w') + 2;
    DsuState st = dsu_state(); /* motion server: e toggles it */
    uint32_t mcol = st == DSU_OFF ? C_DIM : st == DSU_PORT_BUSY ? C_RED : st == DSU_STARTING ? C_YELLOW : C_GREEN;
    const char *mtxt = st == DSU_OFF ? "○ Wii motion off" : st == DSU_PORT_BUSY ? "○ Wii motion port busy"
                     : st == DSU_STARTING ? "○ Wii motion starting" : "● Wii motion";
    x += put_link(0, x + 1, cols - x, mcol, C_SURF, mtxt, 'e') + 2;
  }
}

static void draw_log(int y, int x, int h, int w) {
  bg(C_BG);
  box(y, x, h, w, C_BORDER, C_BG, " Events ", C_BLUE);
  GQueue *q = app_logs();
  int lines = h - 2;
  Scroll *s = &scrolls[SC_LOG];
  s->len = q->length, s->view = lines, s->y = y + 1, s->x = x, s->w = w, s->bar_x = x + w - 1;
  scroll_set(s, s->follow ? s->len : s->top); /* follow: newest at the bottom */
  GList *l = g_queue_peek_nth_link(q, s->top);
  static const char *glyph[] = {"·", "✔", "⚠", "✖"};
  static const uint32_t col[] = {C_SUB, C_GREEN, C_YELLOW, C_RED};
  for (int row = 0; l && row < lines; l = l->next, row++) {
    LogEntry *e = l->data;
    g_autoptr(GDateTime) t = g_date_time_new_from_unix_local(e->time / G_USEC_PER_SEC);
    g_autofree char *ts = g_date_time_format(t, "%H:%M:%S");
    int yy = y + 1 + row;
    put(yy, x + 2, 8, C_DIM, ts);
    put(yy, x + 11, 1, col[e->level], glyph[e->level]);
    put(yy, x + 13, w - 15, e->level == LOG_INFO ? C_TEXT : col[e->level], e->msg);
  }
  scrollbar(SC_LOG);
}

#define FOOTER_ROWS 3

/* all shortcuts as a table: each column holds three related keys */
static void draw_footer(int y, int cols) {
  static const struct { const char *key, *label; uint32_t code; } keys[][FOOTER_ROWS] = {
    {{"⏎", "connect", NCKEY_ENTER},  {"c", "connect only", 'c'}, {"d", "disconnect", 'd'}},
    {{"p", "pair", 'p'},             {"R", "re-pair", 'R'},      {"x", "remove", 'x'}},
    {{"t", "trust", 't'},            {"b", "block", 'b'},        {"f", "favorite", 'f'}},
    {{"n", "rename", 'n'},           {"h", "profile", 'h'},      {"u", "output", 'u'}},
    {{"␣", "menu", ' '},             {"↑↓", "select", 0},        {"/", "search", '/'}},
    {{"s", "scan", 's'},             {"a", "adapter", 'a'},      {"⇥", "filter", NCKEY_TAB}},
    {{"J", "details ↓", 'J'},        {"K", "details ↑", 'K'},    {NULL, NULL, 0}},
    {{"w", "wii pad", 'w'},          {"e", "wii motion", 'e'},   {NULL, NULL, 0}},
    {{"o", "settings", 'o'},         {"?", "help", '?'},         {"q", "quit", 'q'}},
  };
  enum { NCOLS = G_N_ELEMENTS(keys) };
  int width[NCOLS], total = 0, shown = 0;
  for (int c = 0; c < NCOLS; c++) {
    width[c] = 0;
    for (int r = 0; r < FOOTER_ROWS; r++)
      if (keys[c][r].key)
        width[c] = MAX(width[c], text_w(keys[c][r].key) + 1 + text_w(keys[c][r].label));
    if (1 + total + width[c] + 2 * shown > cols - 1)
      break; /* narrow terminal: drop trailing columns */
    total += width[c];
    shown++;
  }
  /* spread the spare room evenly between the columns */
  int gap = shown > 1 ? MAX(2, (cols - 2 - total) / (shown - 1)) : 2;

  fill(y, 0, FOOTER_ROWS, cols, C_SURF);
  bg(C_SURF);
  for (int c = 0, x = 1; c < shown; x += width[c] + gap, c++)
    for (int r = 0; r < FOOTER_ROWS; r++) {
      if (!keys[c][r].key)
        continue;
      int ew = text_w(keys[c][r].key) + 1 + text_w(keys[c][r].label);
      gboolean hov = keys[c][r].code && hovered(y + r, x - 1, 1, ew + 2);
      if (keys[c][r].code)
        hit_add(y + r, x - 1, 1, ew + 2, HIT_KEY, keys[c][r].code);
      if (hov)
        fill(y + r, x - 1, 1, ew + 2, C_SEL);
      bg(hov ? C_SEL : C_SURF);
      bold(TRUE);
      int kw = put(y + r, x, cols - x, C_BLUE, keys[c][r].key);
      bold(FALSE);
      put(y + r, x + kw + 1, cols - x - kw - 1, hov ? C_TEXT : C_SUB, keys[c][r].label);
      bg(C_SURF);
    }
}

/* ---------- modals ---------- */

static GPtrArray *wrap(const char *text, int width) {
  GPtrArray *out = g_ptr_array_new_with_free_func(g_free);
  g_auto(GStrv) paras = g_strsplit(text ? text : "", "\n", -1);
  for (char **p = paras; text && *p; p++) {
    g_auto(GStrv) words = g_strsplit(*p, " ", -1);
    GString *line = g_string_new(NULL);
    for (char **w = words; *w; w++) {
      if (line->len && text_w(line->str) + 1 + text_w(*w) > width) {
        g_ptr_array_add(out, g_string_free(line, FALSE));
        line = g_string_new(NULL);
      }
      if (line->len)
        g_string_append_c(line, ' ');
      g_string_append(line, *w);
    }
    g_ptr_array_add(out, g_string_free(line, FALSE));
  }
  return out;
}

static void draw_modal(Modal *m, int rows, int cols) {
  int w = MAX(40, text_w(m->title) + 6);
  for (guint i = 0; m->items && i < m->items->len; i++)
    w = MAX(w, text_w(m->items->pdata[i]) + 8);
  g_auto(GStrv) paras = g_strsplit(m->text ? m->text : "", "\n", -1);
  for (char **p = paras; *p; p++)
    w = MAX(w, MIN(72, text_w(*p) + 6));
  w = MIN(w, cols - 4);
  g_autoptr(GPtrArray) lines = wrap(m->text, w - 6);
  int items = m->items ? (int)m->items->len : 0;
  int h = 2 + 1 + lines->len + (lines->len && (items || m->kind == M_PROMPT) ? 1 : 0) + items +
          (m->kind == M_PROMPT ? 2 : 0) + 2;
  h = MIN(h, rows - 2);
  int y = (rows - h) / 2, x = (cols - w) / 2;

  fill(y, x, h, w, C_SURF);
  hit_add(y, x, h, w, HIT_MODAL, 0);
  g_autofree char *title = g_strdup_printf(" %s ", m->title);
  box(y, x, h, w, C_BLUE, C_SURF, title, C_BLUE);
  bg(C_SURF);
  int yy = y + 2;
  /* a text too long for the screen is cut, the items stay reachable */
  int text_end = y + h - 2 - (items ? MIN(items, 3) + 1 : 0);
  for (guint i = 0; i < lines->len && yy < text_end; i++)
    put(yy++, x + 3, w - 6, C_TEXT, lines->pdata[i]);
  if (lines->len && (items || m->kind == M_PROMPT))
    yy++;

  int first = 0, room = y + h - 2 - yy;
  if (items > room)
    first = CLAMP(m->sel - room + 1, 0, items - room);
  for (int i = first; i < items && yy < y + h - 2; i++, yy++) {
    gboolean s = i == m->sel;
    hit_add(yy, x + 2, 1, w - 4, HIT_ITEM, i);
    if (s) {
      fill(yy, x + 2, 1, w - 4, C_SEL);
      bold(TRUE);
    }
    bg(s ? C_SEL : C_SURF);
    put(yy, x + 3, 2, C_BLUE, s ? "›" : " ");
    put(yy, x + 5, w - 8, s ? C_TEXT : C_SUB, m->items->pdata[i]);
    bold(FALSE);
  }
  if (m->kind == M_PROMPT) {
    fill(yy, x + 3, 1, w - 6, C_BG);
    bg(C_BG);
    const char *in = m->input->str;
    int iw = text_w(in), avail = w - 8;
    const char *shown = in;
    while (iw > avail) { /* keep the tail visible */
      iw -= char_w(g_utf8_get_char(shown));
      shown = g_utf8_next_char(shown);
    }
    int n = put(yy, x + 4, avail, C_TEXT, shown);
    put(yy, x + 4 + n, 1, C_BLUE, "▏");
  }
  bg(C_SURF);
  const char *hint = m->kind == M_MENU ? "↑↓/click select  ⏎ ok  q cancel"
                   : m->kind == M_PROMPT ? "⏎ ok  esc cancel" : "any key closes";
  put(y + h - 2, x + w - text_w(hint) - 3, w - 4, C_DIM, hint);
}

static Modal *modal_new(ModalKind kind, const char *title, const char *text, const char *tag) {
  if (!modals)
    modals = g_ptr_array_new();
  Modal *m = g_new0(Modal, 1);
  m->kind = kind;
  m->title = g_strdup(title);
  m->text = g_strdup(text);
  m->tag = g_strdup(tag);
  g_ptr_array_add(modals, m);
  app_dirty();
  return m;
}

static void modal_free(Modal *m) {
  if (m->free_ud)
    m->free_ud(m->ud);
  g_free(m->title);
  g_free(m->text);
  g_free(m->tag);
  if (m->items)
    g_ptr_array_unref(m->items);
  if (m->input)
    g_string_free(m->input, TRUE);
  g_free(m);
}

/* removes m from the stack, runs its callback, frees it */
static void modal_close(Modal *m, int idx, const char *text) {
  g_ptr_array_remove(modals, m);
  if (m->kind == M_MENU && m->mcb)
    m->mcb(idx, m->ud);
  else if (m->kind == M_PROMPT && m->pcb)
    m->pcb(text, m->ud);
  modal_free(m);
  app_dirty();
}

void ui_menu(const char *title, const char *text, char **items, int sel, const char *tag,
             MenuCb cb, gpointer ud, GDestroyNotify free_ud) {
  Modal *m = modal_new(M_MENU, title, text, tag);
  m->items = g_ptr_array_new_with_free_func(g_free);
  for (char **i = items; i && *i; i++)
    g_ptr_array_add(m->items, g_strdup(*i));
  m->sel = CLAMP(sel, 0, MAX(0, (int)m->items->len - 1));
  m->mcb = cb;
  m->ud = ud;
  m->free_ud = free_ud;
}

void ui_prompt(const char *title, const char *text, const char *initial, gboolean numeric,
               const char *tag, PromptCb cb, gpointer ud, GDestroyNotify free_ud) {
  Modal *m = modal_new(M_PROMPT, title, text, tag);
  m->input = g_string_new(initial);
  m->numeric = numeric;
  m->pcb = cb;
  m->ud = ud;
  m->free_ud = free_ud;
}

void ui_info(const char *title, const char *text, const char *tag) {
  modal_new(M_INFO, title, text, tag);
}

gboolean ui_set_text(const char *tag, const char *text) {
  for (guint i = 0; modals && i < modals->len; i++) {
    Modal *m = modals->pdata[i];
    if (m->tag && g_str_equal(m->tag, tag)) {
      g_free(m->text);
      m->text = g_strdup(text);
      app_dirty();
      return TRUE;
    }
  }
  return FALSE;
}

void ui_close_tag(const char *tag) {
  for (guint i = modals ? modals->len : 0; i > 0; i--) {
    Modal *m = modals->pdata[i - 1];
    if (m->tag && g_str_equal(m->tag, tag)) {
      modal_close(m, -1, NULL);
      i = modals->len + 1; /* stack may have changed in the callback */
    }
  }
}

gboolean ui_modal_active(void) {
  return modals && modals->len > 0;
}

void ui_modal_input(const ncinput *ni) {
  Modal *m = modals->pdata[modals->len - 1];
  uint32_t k = ni->id;
  gboolean enter = k == NCKEY_ENTER || k == '\n' || k == '\r';
  gboolean esc = k == NCKEY_ESC;

  switch (m->kind) {
  case M_INFO:
    modal_close(m, -1, NULL); /* any key */
    break;
  case M_MENU: {
    int n = m->items->len;
    if (k == NCKEY_UP || k == 'k')
      m->sel = (m->sel + n - 1) % MAX(n, 1);
    else if (k == NCKEY_DOWN || k == 'j' || k == NCKEY_TAB)
      m->sel = (m->sel + 1) % MAX(n, 1);
    else if (k == NCKEY_HOME)
      m->sel = 0;
    else if (k == NCKEY_END)
      m->sel = MAX(0, n - 1);
    else if (k >= '1' && k <= '9' && (int)(k - '1') < n)
      modal_close(m, k - '1', NULL);
    else if (enter && n)
      modal_close(m, m->sel, NULL);
    else if (esc || k == 'q' || k == NCKEY_LEFT || k == NCKEY_BACKSPACE || k == 0x7f)
      modal_close(m, -1, NULL);
    break;
  }
  case M_PROMPT:
    if (enter) {
      g_autofree char *t = g_strdup(m->input->str);
      modal_close(m, 0, t);
    } else if (esc || (ncinput_ctrl_p(ni) && (k == 'c' || k == 'C'))) {
      modal_close(m, -1, NULL);
    } else if (k == NCKEY_BACKSPACE || k == 0x7f || k == 0x08) {
      if (m->input->len) {
        const char *prev = g_utf8_find_prev_char(m->input->str, m->input->str + m->input->len);
        g_string_truncate(m->input, prev ? (gsize)(prev - m->input->str) : 0);
      }
    } else if (!nckey_synthesized_p(k) && k >= 0x20 && !ncinput_ctrl_p(ni)) {
      if (!m->numeric || g_ascii_isdigit(k))
        g_string_append_unichar(m->input, k);
    }
    break;
  }
  app_dirty();
}

/* ---------- mouse ---------- */

static gboolean same_hit(const Hit *a, const Hit *b) {
  return a->kind == b->kind && a->value == b->value && a->y == b->y && a->x == b->x;
}

uint32_t ui_mouse(const ncinput *ni) {
  mouse_y = ni->y;
  mouse_x = ni->x;
  const Hit *h = hit_at(mouse_y, mouse_x);
  Modal *m = ui_modal_active() ? modals->pdata[modals->len - 1] : NULL;

  /* notcurses reports plain motion as NCKEY_MOTION/release, and motion with
   * a held button as repeated button presses: treat those as motion too */
  gboolean button = ni->id >= NCKEY_BUTTON1 && ni->id <= NCKEY_BUTTON3;
  if (button && ni->evtype == NCTYPE_RELEASE) {
    button_down = FALSE;
    sb_drag = NULL;
    return 0;
  }
  gboolean drag = button && button_down;
  if (button)
    button_down = TRUE;
  if (!m && ni->id == NCKEY_BUTTON1 && (sb_drag || (!drag && h && h->kind == HIT_SCROLL))) {
    if (!sb_drag)
      sb_drag = &scrolls[h->value]; /* keeps tracking when the pointer leaves the bar */
    if (sb_drag == &scrolls[SC_LIST]) { /* the list follows its selection */
      g_autoptr(GPtrArray) list = visible();
      int r = CLAMP(mouse_y - sb_drag->y, 0, sb_drag->view - 1);
      select_idx(list, sb_drag->view > 1 ? r * (sb_drag->len - 1) / (sb_drag->view - 1) : 0);
    } else {
      scroll_set(sb_drag, scroll_pos(sb_drag, mouse_y));
    }
    app_dirty();
    return 0;
  }

  if (ni->id == NCKEY_MOTION || drag) {
    if (m && m->kind == M_MENU && h && h->kind == HIT_ITEM && m->sel != h->value)
      m->sel = h->value; /* hover selects menu items */
    if (have_hover != (h != NULL) || (h && !same_hit(h, &last_hover)))
      app_dirty();
    have_hover = h != NULL;
    if (h)
      last_hover = *h;
    return 0;
  }

  if (ni->id == NCKEY_SCROLL_UP || ni->id == NCKEY_SCROLL_DOWN) {
    int delta = ni->id == NCKEY_SCROLL_UP ? -1 : 1;
    Scroll *s = m ? NULL : scroll_at(mouse_y, mouse_x);
    if (s && s != &scrolls[SC_LIST]) { /* the list keeps moving its selection */
      scroll_set(s, s->top + delta * 2);
      app_dirty();
      return 0;
    }
    if (!m)
      return delta < 0 ? NCKEY_UP : NCKEY_DOWN;
    if (m->kind == M_MENU && m->items->len) {
      m->sel = (m->sel + delta + (int)m->items->len) % (int)m->items->len;
      app_dirty();
    }
    return 0;
  }

  gboolean left = ni->id == NCKEY_BUTTON1, right = ni->id == NCKEY_BUTTON3;
  if (m) {
    if (!left)
      return 0;
    if (h && h->kind == HIT_ITEM)
      modal_close(m, h->value, NULL);
    else if (!h || m->kind == M_INFO)
      modal_close(m, -1, NULL); /* click outside cancels */
    return 0;
  }
  if (!h || !(left || right))
    return 0;

  if (h->kind == HIT_KEY)
    return left ? (uint32_t)h->value : 0;
  if (h->kind == HIT_ROW) {
    g_autoptr(GPtrArray) list = visible();
    select_idx(list, h->value);
    app_dirty();
    if (right)
      return ' '; /* device menu */
    gint64 now = g_get_monotonic_time();
    if (last_click_row == h->value && now - last_click_time < 400 * 1000) {
      last_click_row = -1;
      return NCKEY_ENTER; /* double-click */
    }
    last_click_row = h->value;
    last_click_time = now;
  }
  return 0;
}

/* ---------- lifecycle & render ---------- */

gboolean ui_init(void) {
  struct notcurses_options o = {.flags = NCOPTION_SUPPRESS_BANNERS};
  nc = notcurses_core_init(&o, NULL);
  if (!nc)
    return FALSE;
  P = notcurses_stdplane(nc);
  uint64_t ch = 0;
  ncchannels_set_fg_rgb(&ch, C_TEXT);
  ncchannels_set_bg_rgb(&ch, C_BG);
  ncplane_set_base(P, " ", 0, ch);
  notcurses_mice_enable(nc, NCMICE_MOVE_EVENT | NCMICE_BUTTON_EVENT);
  hits = g_array_new(FALSE, FALSE, sizeof(Hit));
  return TRUE;
}

void ui_stop(void) {
  if (nc)
    notcurses_stop(nc);
  nc = NULL;
}

int ui_input_fd(void) { return notcurses_inputready_fd(nc); }

gboolean ui_next_input(ncinput *ni) {
  uint32_t id = notcurses_get_nblock(nc, ni);
  return id != 0 && id != (uint32_t)-1;
}

gboolean ui_animating(void) {
  if (bz_discovering())
    return TRUE;
  g_autoptr(GPtrArray) all = bz_devices();
  for (guint i = 0; i < all->len; i++)
    if (((BtDevice *)all->pdata[i])->busy)
      return TRUE;
  return FALSE;
}

void ui_render(void) {
  unsigned rows, cols;
  ncplane_dim_yx(P, &rows, &cols);
  ncplane_set_styles(P, NCSTYLE_NONE);
  bg(C_BG);
  ncplane_erase(P);
  g_array_set_size(hits, 0);
  mouse_inert = ui_modal_active();

  if (rows < 20 || cols < 72) {
    put(rows / 2, 2, cols - 4, C_YELLOW, "Terminal too small (need 72×20)");
    notcurses_render(nc);
    return;
  }
  int log_h = MAX(6, (int)rows / 4);
  int main_h = rows - 1 - FOOTER_ROWS - log_h;
  int left_w = CLAMP((int)cols * 11 / 20, 44, (int)cols - 38);

  draw_header(cols);
  draw_devices(1, 0, main_h, left_w);
  draw_details(1, left_w, main_h, cols - left_w);
  draw_log(1 + main_h, 0, log_h, cols);
  draw_footer(rows - FOOTER_ROWS, cols);
  if (ui_modal_active()) {
    g_array_set_size(hits, 0); /* only the modal is clickable */
    mouse_inert = FALSE;
  }
  for (guint i = 0; modals && i < modals->len; i++)
    draw_modal(modals->pdata[i], rows, cols);
  notcurses_render(nc);
}
