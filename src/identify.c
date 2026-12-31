#include "identify.h"
#include "app.h"
#include "info.h"
#include "ui.h"
#include <string.h>

#define TAG "identify"

typedef struct {
  int score;          /* of the best guess so far */
  char *kind;
  int query_score;
  char *query;        /* what to search the web for, or NULL */
  GPtrArray *why;     /* evidence lines */
} Guess;

/* one running identification; a newer one replaces it */
typedef struct {
  guint gen;
  char *path;
  char *maker, *model, *web; /* from the device itself / Wikipedia */
  int pending;               /* outstanding GATT reads */
} Job;

static guint cur_gen;
static char *cur_query;

/* ---------- evidence ---------- */

static void guess(Guess *g, int score, const char *kind, const char *query) {
  if (kind && score > g->score) {
    g->score = score;
    g_free(g->kind);
    g->kind = g_strdup(kind);
  }
  if (query && score > g->query_score) {
    g->query_score = score;
    g_free(g->query);
    g->query = g_strdup(query);
  }
}

/* takes line; the same device on several adapters repeats its evidence */
static void why(Guess *g, char *line) {
  if (g_ptr_array_find_with_equal_func(g->why, line, g_str_equal, NULL))
    g_free(line);
  else
    g_ptr_array_add(g->why, line);
}

/* systemd's hardware database: Bluetooth companies, USB products, address blocks */
static char *hwdb(const char *modalias, const char *key) {
  static GHashTable *cache; /* modalias -> output; the report is built several times */
  if (!cache)
    cache = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, g_free);
  const char *argv[] = {"systemd-hwdb", "query", modalias, NULL};
  char *out = g_hash_table_lookup(cache, modalias);
  if (!out) {
    if (!g_spawn_sync(NULL, (char **)argv, NULL, G_SPAWN_SEARCH_PATH | G_SPAWN_STDERR_TO_DEV_NULL,
                      NULL, NULL, &out, NULL, NULL, NULL) || !out)
      return NULL;
    g_hash_table_insert(cache, g_strdup(modalias), out);
  }
  g_auto(GStrv) lines = g_strsplit(out, "\n", -1);
  gsize n = strlen(key);
  for (char **l = lines; *l; l++)
    if (g_str_has_prefix(*l, key) && (*l)[n] == '=')
      return g_strdup(*l + n + 1);
  return NULL;
}

static const char *appearance_name(guint v) {
  static const char *hid[] = {"Input device", "Keyboard", "Mouse", "Joystick", "Gamepad", "Drawing tablet",
                              "Card reader", "Digital pen", "Barcode scanner", "Touchpad"};
  static const char *cat[] = {NULL, "Phone", "Computer", "Watch", "Clock", "Display", "Remote control",
    "Smart glasses", "Tag / tracker", "Key ring", "Media player", "Barcode scanner", "Thermometer",
    "Heart rate sensor", "Blood pressure monitor", NULL, "Glucose meter", "Running / walking sensor",
    "Cycling sensor", "Control device", "Network device", "Sensor", "Light fixture", "Fan", "HVAC",
    "Air conditioner", "Humidifier", "Heater", "Access control (lock, door)", "Motorized device",
    "Power device (plug, battery)", "Light", "Window covering", "Audio receiver / speaker", "Audio source",
    "Vehicle", "Household appliance", "Earbuds / headphones", "Aircraft", "AV equipment", "Display equipment",
    "Hearing aid", "Gaming device", "Signage"};
  guint c = v >> 6, sub = v & 0x3f;
  if (c == 15)
    return hid[sub < G_N_ELEMENTS(hid) ? sub : 0];
  if (c < G_N_ELEMENTS(cat))
    return cat[c];
  switch (c) {
  case 49: return "Pulse oximeter";
  case 50: return "Weight scale";
  case 51: return "Mobility device";
  case 52: return "Glucose monitor";
  case 53: return "Insulin pump";
  case 54: return "Medication delivery device";
  case 55: return "Spirometer";
  case 81: return "Outdoor sports device";
  }
  return NULL;
}

static const char *class_name(guint32 cls) {
  static const char *computer[] = {"Computer", "Desktop computer", "Server", "Laptop", "Handheld computer",
                                   "Palm-size computer", "Wearable computer", "Tablet"};
  static const char *av[] = {"Audio / video device", "Headset", "Hands-free device", NULL, "Microphone", "Speaker",
    "Headphones", "Portable audio player", "Car audio", "Set-top box", "Hi-fi system", "Video recorder",
    "Video camera", "Camcorder", "Video monitor", "TV (display with speakers)", "Video conferencing", NULL, "Game / toy"};
  static const char *hid[] = {NULL, "Joystick", "Gamepad", "Remote control", "Sensing device", "Drawing tablet",
                              "Card reader"};
  static const char *wear[] = {"Wearable", "Watch", "Pager", "Jacket", "Helmet", "Glasses"};
  static const char *toy[] = {"Toy", "Robot", "Toy vehicle", "Doll", "Toy controller", "Game"};
  guint minor = (cls >> 2) & 0x3f;
#define PICK(t, i) ((i) < G_N_ELEMENTS(t) && (t)[i] ? (t)[i] : (t)[0])
  switch ((cls >> 8) & 0x1f) {
  case 1: return PICK(computer, minor);
  case 2: return minor == 3 ? "Smartphone" : "Phone";
  case 3: return "Network access point";
  case 4: return PICK(av, minor);
  case 5: {
    const char *n = PICK(hid, minor & 0xf);
    return n ? n : (minor & 0x30) == 0x10 ? "Keyboard" : (minor & 0x30) == 0x20 ? "Mouse"
         : (minor & 0x30) == 0x30 ? "Keyboard with pointing device" : "Input device";
  }
  case 6: return minor & 0x20 ? "Printer" : minor & 0x10 ? "Scanner" : minor & 0x08 ? "Camera" : "Display";
  case 7: return PICK(wear, minor);
  case 8: return PICK(toy, minor);
  case 9: return "Health device";
  }
#undef PICK
  return NULL;
}

/* Services that reveal the kind of device. 16-bit member IDs: Bluetooth SIG
 * member_uuids.yaml; 128-bit: published by the respective project. */
static const struct { const char *uuid; int score; const char *kind, *query; } services[] = {
  {"6ba1b218-15a8-461f-9fa8-5dcae273eafd", 95, "Meshtastic LoRa mesh radio", "Meshtastic"},
  {"6e400001-b5a3-f393-e0a9-e50e24dcca9e", 35, "Microcontroller gadget (Nordic UART serial link)", NULL},
  {"00001530-1212-efde-1523-785feabcd123", 30, "Gadget with a Nordic chip (firmware update service)", NULL},
  {"feed", 85, "Tile tracker", "Tile tracker"},
  {"fd84", 85, "Tile tracker", "Tile tracker"},
  {"fd5a", 80, "Samsung SmartTag tracker", "Samsung SmartTag"},
  {"fd3d", 80, "SwitchBot smart home device", "SwitchBot"},
  {"fcd2", 75, "Home sensor or button (BTHome / Shelly)", NULL},
  {"fff6", 75, "Matter smart home device waiting for setup", NULL},
  {"fe0f", 75, "Philips Hue / Signify light", "Philips Hue"},
  {"fe07", 75, "Sonos speaker", "Sonos"},
  {"fe03", 65, "Amazon device (e.g. Echo)", NULL},
  {"fe95", 60, "Xiaomi / Mi Home device", NULL},
  {"feaa", 65, "Eddystone beacon", NULL},
  {"fd6f", 65, "Phone (exposure notifications)", NULL},
  {"fe9f", 50, "Google device or Android phone", NULL},
  {"fea0", 60, "Google Cast / Home device", NULL},
  {"fef3", 60, "Android phone, tablet or other Google device (Nearby)", NULL},
  {"fcf1", 50, "Android phone or other Google device", NULL},
  {"fe2c", 45, "Accessory with Google Fast Pair (often audio)", NULL},
  {"1808", 70, "Glucose meter", NULL},
  {"1809", 60, "Thermometer", NULL},
  {"180d", 65, "Heart rate sensor or fitness watch", NULL},
  {"1810", 70, "Blood pressure monitor", NULL},
  {"1814", 65, "Running sensor", NULL},
  {"1816", 65, "Cycling speed / cadence sensor", NULL},
  {"1818", 65, "Cycling power meter", NULL},
  {"181d", 70, "Weight scale", NULL},
  {"1822", 70, "Pulse oximeter", NULL},
  {"1826", 70, "Fitness machine", NULL},
  {"1812", 50, "Input device", NULL},
  {"1124", 40, "Input device", NULL},
  {"110b", 40, "Speaker or headphones", NULL},
  {"111e", 40, "Headset or hands-free device", NULL},
  {"110a", 25, "Audio source (phone, computer, TV)", NULL},
};

static void service_evidence(Guess *g, const char *uuid) {
  gboolean sig = strlen(uuid) == 36 && g_str_has_prefix(uuid, "0000") &&
                 g_ascii_strcasecmp(uuid + 8, "-0000-1000-8000-00805f9b34fb") == 0;
  g_autofree char *id = g_ascii_strdown(sig ? uuid + 4 : uuid, sig ? 4 : -1);
  for (gsize i = 0; i < G_N_ELEMENTS(services); i++)
    if (g_str_equal(services[i].uuid, id)) {
      guess(g, services[i].score, services[i].kind, services[i].query);
      why(g, g_strdup_printf("Service %.8s: %s", id, services[i].kind));
      return;
    }
  if (!sig && !g_str_equal(id, "00000000-0000-0000-0000-000000000000")) {
    g_autofree char *q = g_strdup_printf("\"%s\"", id);
    guess(g, 20, NULL, q); /* vendor-specific: only a web search can tell */
    why(g, g_strdup_printf("Vendor-specific service %s", id));
  }
}

static void apple_evidence(Guess *g, const guint8 *p, gsize n) {
  /* a list of type, length, value messages */
  for (gsize i = 0; i + 2 <= n; i += 2 + p[i + 1]) {
    gsize len = p[i + 1];
    const char *kind = NULL, *q = NULL;
    int score = 60;
    switch (p[i]) {
    case 0x02: kind = "iBeacon"; score = 75; break;
    case 0x07:
      kind = "AirPods or Beats headphones", q = "AirPods", score = 85;
      if (len >= 3 && i + 5 <= n)
        switch (p[i + 3] << 8 | p[i + 4]) {
        case 0x0220: kind = "AirPods (1st generation)"; break;
        case 0x0f20: kind = "AirPods (2nd generation)"; break;
        case 0x1320: kind = "AirPods (3rd generation)"; break;
        case 0x0e20: kind = q = "AirPods Pro"; break;
        case 0x1420: kind = "AirPods Pro (2nd generation)", q = "AirPods Pro"; break;
        case 0x0a20: kind = q = "AirPods Max"; break;
        }
      break;
    case 0x09: kind = "AirPlay receiver (Apple TV, HomePod, Mac)"; break;
    case 0x0c: kind = "iPhone, iPad or Mac (Handoff)"; break;
    case 0x0e: kind = "iPhone or iPad with personal hotspot"; break;
    case 0x05: case 0x0f: case 0x10: kind = "iPhone, iPad, Mac or Apple Watch"; break;
    case 0x12: kind = "AirTag or other Apple device in the Find My network"; break;
    }
    if (kind) {
      guess(g, score, kind, q);
      why(g, g_strdup_printf("Apple message 0x%02X: %s", p[i], kind));
    }
    if (p[i] == 0x02 || p[i] == 0x07)
      break;
  }
}

static void microsoft_evidence(Guess *g, const guint8 *p, gsize n) {
  if (n >= 1 && p[0] == 0x03) {
    guess(g, 45, "Accessory with Microsoft Swift Pair", NULL);
    why(g, g_strdup("Advertises Microsoft Swift Pair"));
  }
  if (n < 2 || p[0] != 0x01)
    return;
  const char *kind = "Windows device";
  switch (p[1] & 0x1f) {
  case 1: kind = "Xbox One"; break;
  case 6: kind = "iPhone"; break;
  case 7: kind = "iPad"; break;
  case 8: kind = "Android device"; break;
  case 9: kind = "Windows desktop computer"; break;
  case 11: kind = "Windows phone"; break;
  case 12: kind = "Linux device"; break;
  case 14: kind = "Surface Hub"; break;
  case 15: kind = "Windows laptop"; break;
  case 16: kind = "Windows tablet"; break;
  }
  guess(g, 70, kind, NULL);
  why(g, g_strdup_printf("Microsoft device beacon: %s", kind));
}

static void maker_data_evidence(Guess *g, BtDevice *d) {
  g_autoptr(GVariant) md = bz_prop(d->dev, "ManufacturerData");
  if (!md || !g_variant_is_of_type(md, G_VARIANT_TYPE("a{qv}")))
    return;
  GVariantIter it;
  guint16 id;
  GVariant *val;
  g_variant_iter_init(&it, md);
  while (g_variant_iter_next(&it, "{qv}", &id, &val)) {
    g_autofree char *key = g_strdup_printf("bluetooth:v%04X", id);
    g_autofree char *co = hwdb(key, "ID_VENDOR_FROM_DATABASE");
    why(g, co ? g_strdup_printf("Advertises data of %s", co)
              : g_strdup_printf("Advertises data of unknown company 0x%04X", id));
    if (g_variant_is_of_type(val, G_VARIANT_TYPE_BYTESTRING)) {
      gsize n;
      const guint8 *p = g_variant_get_fixed_array(val, &n, 1);
      if (id == 0x004c)
        apple_evidence(g, p, n);
      else if (id == 0x0006)
        microsoft_evidence(g, p, n);
    }
    g_variant_unref(val);
  }
}

/* The device's own name, reduced to what may name a model: without an owner
 * ("Anna's iPhone") and bracketed parts. NULL if nothing useful is left. */
static char *model_query(const char *name) {
  g_autoptr(GRegex) owner = g_regex_new("^.*['’]s?\\s+", 0, 0, NULL);
  g_autoptr(GRegex) brackets = g_regex_new("\\s*[(\\[][^)\\]]*[)\\]]", 0, 0, NULL);
  g_autoptr(GRegex) address = g_regex_new("^([0-9a-f]{2}[:_-]){5}[0-9a-f]{2}$", G_REGEX_CASELESS, 0, NULL);
  if (!name || g_regex_match(address, name, 0, NULL))
    return NULL;
  g_autofree char *a = g_regex_replace_literal(owner, name, -1, 0, "", 0, NULL);
  char *q = a ? g_regex_replace_literal(brackets, a, -1, 0, "", 0, NULL) : NULL;
  if (q && !*g_strstrip(q))
    g_clear_pointer(&q, g_free);
  return q;
}

static void name_evidence(Guess *g, BtDevice *d) {
  static const struct { const char *name, *kind, *query; } known[] = {
    {"Nintendo RVL-CNT-01", "Wii Remote", "Wii Remote"},
    {"Nintendo RVL-CNT-01-TR", "Wii Remote Plus", "Wii Remote"},
    {"Nintendo RVL-CNT-01-UC", "Wii U Pro Controller", "Wii U Pro Controller"},
    {"Nintendo RVL-WBC-01", "Wii Balance Board", "Wii Balance Board"},
    {"Pro Controller", "Nintendo Switch Pro Controller", "Nintendo Switch Pro Controller"},
    {"Wireless Controller", "PlayStation controller (DualShock 4 or DualSense)", "DualShock"},
  };
  g_autofree char *name = bz_str(d->dev, "Name");
  if (!name)
    return;
  why(g, g_strdup_printf("Calls itself “%s”", name));
  for (gsize i = 0; i < G_N_ELEMENTS(known); i++)
    if (g_str_equal(name, known[i].name)) {
      guess(g, 85, known[i].kind, known[i].query);
      return;
    }
  g_autofree char *q = model_query(name);
  guess(g, 40, NULL, q);
}

static void device_evidence(Guess *g, BtDevice *d) {
  name_evidence(g, d);

  g_autofree char *modalias = bz_str(d->dev, "Modalias");
  if (modalias && (g_str_has_prefix(modalias, "usb:") || g_str_has_prefix(modalias, "bluetooth:"))) {
    g_autofree char *vendor = hwdb(modalias, "ID_VENDOR_FROM_DATABASE");
    g_autofree char *model = hwdb(modalias, "ID_MODEL_FROM_DATABASE");
    if (model) {
      g_autofree char *kind = vendor ? g_strdup_printf("%s · %s", model, vendor) : g_strdup(model);
      g_autofree char *q = model_query(model);
      guess(g, 90, kind, q);
      why(g, g_strdup_printf("Product ID: %s", kind));
    } else if (vendor) {
      why(g, g_strdup_printf("Vendor ID: %s", vendor));
    }
  }

  gint64 v;
  const char *k;
  if (bz_int(d->dev, "Appearance", &v) && (k = appearance_name(v))) {
    guess(g, 70, k, NULL);
    why(g, g_strdup_printf("Appearance: %s", k));
  }
  if (bz_int(d->dev, "Class", &v) && (k = class_name(v))) {
    guess(g, 65, k, NULL);
    why(g, g_strdup_printf("Device class: %s", k));
  }

  maker_data_evidence(g, d);
  g_auto(GStrv) uuids = bz_strv(d->dev, "UUIDs");
  for (char **u = uuids; u && *u; u++)
    service_evidence(g, *u);
  g_autoptr(GVariant) sd = bz_prop(d->dev, "ServiceData");
  if (sd && g_variant_is_of_type(sd, G_VARIANT_TYPE_VARDICT)) {
    GVariantIter it;
    const char *uuid;
    g_variant_iter_init(&it, sd);
    while (g_variant_iter_next(&it, "{&sv}", &uuid, NULL))
      service_evidence(g, uuid);
  }

  g_autofree char *atype = bz_str(d->dev, "AddressType");
  if (g_strcmp0(atype, "public") == 0) {
    g_auto(GStrv) hex = g_strsplit(d->address, ":", -1);
    g_autofree char *mac = g_strjoinv("", hex);
    g_autofree char *key = g_strconcat("OUI:", mac, NULL);
    g_autofree char *oui = hwdb(key, "ID_OUI_FROM_DATABASE");
    if (oui)
      why(g, g_strdup_printf("Address registered to %s (device or chip maker)", oui));
  } else if (atype) {
    int top = g_ascii_xdigit_value(d->address[0]) >> 2;
    why(g, g_strdup(top == 3 ? "Random address, stays the same (typical for BLE gadgets)"
                             : "Random address, changes regularly (typical for phones, watches, computers)"));
  }
}

/* ---------- report ---------- */

static void job_free(Job *j) {
  g_free(j->path);
  g_free(j->maker);
  g_free(j->model);
  g_free(j->web);
  g_free(j);
}

/* text of the dialog; updates cur_query. NULL: device vanished */
static char *report(Job *j) {
  BtDevice *d = bz_find(j->path);
  if (!d)
    return NULL;
  Guess g = {.why = g_ptr_array_new_with_free_func(g_free)};
  if (j->model) {
    g_autofree char *kind = j->maker ? g_strdup_printf("%s · %s", j->model, j->maker) : g_strdup(j->model);
    guess(&g, 40, kind, NULL); /* often just an internal code */
    guess(&g, 80, NULL, j->model);
    why(&g, g_strdup_printf("Reports model: %s", kind));
  } else if (j->maker) {
    why(&g, g_strdup_printf("Reports manufacturer: %s", j->maker));
  }
  device_evidence(&g, d);
  g_autoptr(GPtrArray) all = bz_devices(); /* other adapters may have seen more */
  for (guint i = 0; i < all->len; i++) {
    BtDevice *o = all->pdata[i];
    if (o != d && g_str_equal(o->address, d->address))
      device_evidence(&g, o);
  }

  GString *s = g_string_new(NULL);
  g_string_printf(s, "%s: %s\n\n", g.score >= 60 ? "Most likely" : g.kind ? "Possibly" : "Result",
                  g.kind ? g.kind : "unknown, the device reveals too little");
  g_string_append_printf(s, "%s\n", j->web ? j->web : g.query ? "Searching Wikipedia…" : "Nothing to search the web for.");
  for (guint i = 0; i < g.why->len; i++)
    g_string_append_printf(s, "\n• %s", (char *)g.why->pdata[i]);

  g_free(cur_query);
  cur_query = g.query;
  g_free(g.kind);
  g_ptr_array_unref(g.why);
  return g_string_free(s, FALSE);
}

/* FALSE: dialog closed, replaced, or device gone */
static gboolean refresh(Job *j) {
  if (j->gen != cur_gen)
    return FALSE;
  g_autofree char *text = report(j);
  return text && ui_set_text(TAG, text);
}

/* ---------- Wikipedia ---------- */

typedef struct {
  const char *query;
  int best;           /* search rank of the chosen page */
  char *title, *desc; /* page being parsed */
  int index;
  gboolean in_extract, error;
  char *result;
} Wiki;

/* lower-case words, each surrounded by single spaces */
static char *words(const char *s) {
  GString *out = g_string_new(" ");
  for (; *s; s = g_utf8_next_char(s)) {
    gunichar c = g_utf8_get_char(s);
    if (g_unichar_isalnum(c))
      g_string_append_unichar(out, g_unichar_tolower(c));
    else if (out->str[out->len - 1] != ' ')
      g_string_append_c(out, ' ');
  }
  g_string_append_c(out, ' ');
  return g_string_free(out, FALSE);
}

/* The search always returns something: accept only pages with every word of the
 * query, apart from single letters and plain numbers ("DualShock 4"). */
static gboolean relevant(const char *query, const char *text) {
  g_autofree char *q = words(query), *t = words(text);
  g_auto(GStrv) toks = g_strsplit(q, " ", -1);
  int n = 0;
  for (char **w = toks; *w; w++) {
    if (g_utf8_strlen(*w, -1) < 2 || strspn(*w, "0123456789") == strlen(*w))
      continue;
    g_autofree char *needle = g_strdup_printf(" %s ", *w);
    if (!strstr(t, needle))
      return FALSE;
    n++;
  }
  return n > 0;
}

static void wiki_start(GMarkupParseContext *c, const char *el, const char **names, const char **vals,
                       gpointer ud, GError **err) {
  (void)c; (void)err;
  Wiki *w = ud;
  if (g_str_equal(el, "error"))
    w->error = TRUE;
  w->in_extract = g_str_equal(el, "extract");
  if (!g_str_equal(el, "page"))
    return;
  g_clear_pointer(&w->title, g_free);
  g_clear_pointer(&w->desc, g_free);
  w->index = G_MAXINT;
  for (int i = 0; names[i]; i++) {
    if (g_str_equal(names[i], "title"))
      w->title = g_strdup(vals[i]);
    else if (g_str_equal(names[i], "description"))
      w->desc = g_strdup(vals[i]);
    else if (g_str_equal(names[i], "index"))
      w->index = (int)g_ascii_strtoll(vals[i], NULL, 10);
  }
}

static void wiki_text(GMarkupParseContext *c, const char *text, gsize len, gpointer ud, GError **err) {
  (void)c; (void)err;
  Wiki *w = ud;
  if (!w->in_extract || !w->title || w->index >= w->best)
    return;
  g_autofree char *ex = g_strndup(text, len);
  const char *desc = w->desc ? w->desc : "";
  g_autofree char *hay = g_strjoin(" ", w->title, desc, ex, NULL);
  if (!relevant(w->query, hay))
    return;
  if (g_utf8_strlen(ex, -1) > 300)
    strcpy(g_utf8_offset_to_pointer(ex, 297), "…"); /* more than 3 bytes follow, so … fits */
  w->best = w->index;
  g_free(w->result);
  w->result = g_strdup_printf("Wikipedia, possible match: %s%s%s\n%s", w->title, *desc ? " – " : "", desc,
                              g_strdelimit(ex, "\n\t\r", ' '));
}

static char *wiki_result(const char *query, const char *xml) {
  static const GMarkupParser parser = {.start_element = wiki_start, .text = wiki_text};
  Wiki w = {.query = query, .best = G_MAXINT};
  GMarkupParseContext *c = g_markup_parse_context_new(&parser, 0, &w, NULL);
  gboolean ok = g_markup_parse_context_parse(c, xml, -1, NULL) && g_markup_parse_context_end_parse(c, NULL);
  g_markup_parse_context_free(c);
  g_free(w.title);
  g_free(w.desc);
  if (w.result)
    return w.result;
  return !ok || w.error ? g_strdup("Wikipedia is busy or gave no valid answer, try again later.")
                        : g_strdup_printf("No Wikipedia article matches “%s”.", query);
}

typedef struct {
  Job *job;
  char *query;
} WikiCtx;

static void wiki_done(GObject *src, GAsyncResult *res, gpointer ud) {
  WikiCtx *c = ud;
  g_autofree char *out = NULL;
  gboolean ok = g_subprocess_communicate_utf8_finish(G_SUBPROCESS(src), res, &out, NULL, NULL) &&
                g_subprocess_get_successful(G_SUBPROCESS(src));
  c->job->web = ok && out ? wiki_result(c->query, out)
                          : g_strdup("Wikipedia lookup failed (offline or too many requests).");
  refresh(c->job);
  job_free(c->job);
  g_free(c->query);
  g_free(c);
}

/* takes the job. Only the query leaves the computer, never the address. */
static void wiki_search(Job *j) {
  if (!refresh(j) || !cur_query || cur_query[0] == '"') { /* quoted: UUID, nothing for Wikipedia */
    if (cur_query && j->gen == cur_gen) {
      j->web = g_strdup("Not searched on Wikipedia: only a service ID is known. Try the browser.");
      refresh(j);
    }
    job_free(j);
    return;
  }
  g_autofree char *q = g_uri_escape_string(cur_query, NULL, FALSE);
  g_autofree char *url = g_strconcat(
      "https://en.wikipedia.org/w/api.php?action=query&format=xml&generator=search&gsrlimit=5"
      "&prop=description%7Cextracts&exintro=1&explaintext=1&exsentences=2&exlimit=5&gsrsearch=", q, NULL);
  g_autoptr(GError) err = NULL;
  g_autoptr(GSubprocess) p = g_subprocess_new(G_SUBPROCESS_FLAGS_STDOUT_PIPE | G_SUBPROCESS_FLAGS_STDERR_SILENCE,
                                              &err, "curl", "-sS", "--fail", "--max-time", "10", "--proto", "=https",
                                              url, NULL);
  if (!p) {
    j->web = g_strdup_printf("Wikipedia lookup needs curl: %s", err->message);
    refresh(j);
    job_free(j);
    return;
  }
  WikiCtx *c = g_new0(WikiCtx, 1);
  c->job = j;
  c->query = g_strdup(cur_query);
  g_subprocess_communicate_utf8_async(p, NULL, NULL, wiki_done, c);
}

/* ---------- Device Information service (connected LE devices) ---------- */

static char *read_text(GObject *src, GAsyncResult *res) {
  g_autoptr(GVariant) r = g_dbus_connection_call_finish(G_DBUS_CONNECTION(src), res, NULL);
  if (!r)
    return NULL;
  g_autoptr(GVariant) ay = g_variant_get_child_value(r, 0);
  gsize n;
  const char *p = g_variant_get_fixed_array(ay, &n, 1);
  g_autofree char *raw = g_strndup(p ? p : "", n);
  char *s = g_utf8_make_valid(raw, -1);
  for (char *c = s; *c; c++)
    if (g_ascii_iscntrl(*c))
      *c = ' ';
  if (!*g_strstrip(s))
    g_clear_pointer(&s, g_free);
  return s;
}

static void read_done(Job *j) {
  if (--j->pending == 0)
    wiki_search(j);
}

static void maker_read(GObject *src, GAsyncResult *res, gpointer ud) {
  ((Job *)ud)->maker = read_text(src, res);
  read_done(ud);
}

static void model_read(GObject *src, GAsyncResult *res, gpointer ud) {
  ((Job *)ud)->model = read_text(src, res);
  read_done(ud);
}

static void read_char(Job *j, BtDevice *d, const char *uuid, GAsyncReadyCallback cb) {
  g_autofree char *path = bz_gatt_char(d, uuid);
  if (!path)
    return;
  j->pending++;
  g_dbus_connection_call(bz_conn(), "org.bluez", path, BZ_GATT_CHAR, "ReadValue", g_variant_new("(a{sv})", NULL),
                         G_VARIANT_TYPE("(ay)"), G_DBUS_CALL_FLAGS_NONE, 5000, NULL, cb, j);
}

/* ---------- dialog ---------- */

static void browser_done(GObject *src, GAsyncResult *res, gpointer ud) {
  (void)ud;
  if (!g_subprocess_wait_check_finish(G_SUBPROCESS(src), res, NULL))
    app_log(LOG_ERR, "Could not open a web browser");
}

static void dialog_cb(int idx, gpointer ud) {
  (void)ud;
  cur_gen++; /* closed: drop late results */
  if (idx != 0)
    return;
  if (!cur_query) {
    app_log(LOG_WARN, "Nothing to search for: the device reveals no name, model or service");
    return;
  }
  g_autofree char *full = g_strconcat(cur_query, " bluetooth", NULL);
  g_autofree char *q = g_uri_escape_string(full, NULL, FALSE);
  g_autofree char *url = g_strconcat("https://duckduckgo.com/?q=", q, NULL);
  g_autoptr(GError) err = NULL;
  /* own session: a browser started here must survive closing the terminal */
  g_autoptr(GSubprocess) p = g_subprocess_new(G_SUBPROCESS_FLAGS_STDOUT_SILENCE | G_SUBPROCESS_FLAGS_STDERR_SILENCE,
                                              &err, "setsid", "xdg-open", url, NULL);
  if (!p) {
    app_log(LOG_ERR, "Could not open a web browser: %s", err->message);
    return;
  }
  app_log(LOG_INFO, "Searching the web for %s", full);
  g_subprocess_wait_check_async(p, NULL, browser_done, NULL);
}

void identify_device(BtDevice *d) {
  Job *j = g_new0(Job, 1);
  j->gen = ++cur_gen;
  j->path = g_strdup(d->path);
  g_autofree char *text = report(j);
  g_autofree char *name = bz_label(d);
  g_autofree char *title = g_strdup_printf("Identify %s", name);
  ui_menu(title, text, (char *[]){"Search the web in the browser", "Close", NULL}, 1, TAG, dialog_cb, NULL, NULL);
  if (bz_bool(d->dev, "Connected")) {
    read_char(j, d, "2a29", maker_read);
    read_char(j, d, "2a24", model_read);
  }
  if (!j->pending)
    wiki_search(j);
}
