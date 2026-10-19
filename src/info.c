#include "info.h"
#include <stdio.h>
#include <string.h>

static const struct { guint16 id; const char *name; } uuids[] = {
  {0x1101, "Serial Port"},          {0x1103, "Dial-up Networking"},
  {0x1105, "OBEX Object Push"},     {0x1106, "OBEX File Transfer"},
  {0x1108, "Headset"},              {0x110a, "Audio Source"},
  {0x110b, "Audio Sink"},           {0x110c, "Remote Control Target"},
  {0x110d, "Advanced Audio"},       {0x110e, "Remote Control"},
  {0x110f, "Remote Control Ctrl"},  {0x1112, "Headset Gateway"},
  {0x1115, "PAN User"},             {0x1116, "Network Access Point"},
  {0x111e, "Handsfree"},            {0x111f, "Handsfree Gateway"},
  {0x1124, "HID"},                  {0x112d, "SIM Access"},
  {0x112f, "Phonebook Access"},     {0x1132, "Message Access"},
  {0x1200, "PnP Information"},      {0x1203, "Generic Audio"},
  {0x1800, "Generic Access"},       {0x1801, "Generic Attribute"},
  {0x180a, "Device Information"},   {0x180d, "Heart Rate"},
  {0x180f, "Battery Service"},      {0x1812, "HID over GATT"},
  {0x1816, "Cycling Speed"},        {0x181c, "User Data"},
  {0x184e, "LE Audio Stream Ctrl"}, {0x184f, "LE Broadcast Scan"},
  {0x1850, "LE Audio Capabilities"},{0x1853, "LE Common Audio"},
  {0xfe2c, "Google Fast Pair"},
};

const char *info_uuid_name(const char *uuid) {
  unsigned v;
  if (!uuid || strlen(uuid) != 36 || g_ascii_strcasecmp(uuid + 8, "-0000-1000-8000-00805f9b34fb") != 0 ||
      sscanf(uuid, "%8x", &v) != 1 || v > 0xffff)
    return NULL;
  for (gsize i = 0; i < G_N_ELEMENTS(uuids); i++)
    if (uuids[i].id == v)
      return uuids[i].name;
  return NULL;
}

static const struct { const char *icon, *glyph, *label; } icons[] = {
  {"audio-headset",     "♫", "Headset"},
  {"audio-headphones",  "♫", "Headphones"},
  {"audio-card",        "♪", "Speaker"},
  {"audio-speakers",    "♪", "Speaker"},
  {"input-keyboard",    "⌨", "Keyboard"},
  {"input-mouse",       "↖", "Mouse"},
  {"input-gaming",      "◈", "Gamepad"},
  {"input-tablet",      "✎", "Tablet"},
  {"phone",             "☏", "Phone"},
  {"computer",          "▣", "Computer"},
  {"camera-photo",      "◙", "Camera"},
  {"camera-video",      "◙", "Camera"},
  {"printer",           "⎙", "Printer"},
  {"scanner",           "⎙", "Scanner"},
  {"modem",             "≋", "Modem"},
  {"network-wireless",  "≋", "Network"},
  {"video-display",     "▭", "Display"},
  {"multimedia-player", "▶", "Media player"},
};

const char *info_icon_glyph(const char *icon) {
  for (gsize i = 0; icon && i < G_N_ELEMENTS(icons); i++)
    if (g_str_equal(icon, icons[i].icon))
      return icons[i].glyph;
  return "•";
}

const char *info_icon_label(const char *icon) {
  for (gsize i = 0; icon && i < G_N_ELEMENTS(icons); i++)
    if (g_str_equal(icon, icons[i].icon))
      return icons[i].label;
  return icon ? icon : "Unknown";
}

const char *info_major_class(guint32 cls) {
  static const char *names[] = {"Misc", "Computer", "Phone", "Network", "Audio/Video",
                                "Peripheral", "Imaging", "Wearable", "Toy", "Health"};
  guint major = (cls >> 8) & 0x1f;
  if (major < G_N_ELEMENTS(names))
    return names[major];
  return "Uncategorized";
}

static const struct { guint16 id; const char *name; } companies[] = {
  {0x0002, "Intel"},   {0x0006, "Microsoft"}, {0x000f, "Broadcom"}, {0x001d, "Qualcomm"},
  {0x004c, "Apple"},   {0x0059, "Nordic Semiconductor"}, {0x0075, "Samsung"},
  {0x0087, "Garmin"},  {0x009e, "Bose"}, {0x00e0, "Google"}, {0x012d, "Sony"},
  {0x0171, "Amazon"},  {0x02e5, "Espressif"}, {0x038f, "Xiaomi"},
};

static const struct { guint16 id; const char *name; } usb_vendors[] = {
  {0x045e, "Microsoft"}, {0x046d, "Logitech"}, {0x054c, "Sony"},
  {0x057e, "Nintendo"},  {0x05ac, "Apple"},    {0x0a12, "Cambridge Silicon Radio"},
};

const char *info_company(guint16 id) {
  for (gsize i = 0; i < G_N_ELEMENTS(companies); i++)
    if (companies[i].id == id)
      return companies[i].name;
  return NULL;
}

char *info_modalias(const char *modalias) {
  unsigned v, p, d;
  char src[16];
  if (!modalias || sscanf(modalias, "%15[^:]:v%4Xp%4Xd%4X", src, &v, &p, &d) != 4)
    return g_strdup(modalias);
  const char *vendor = NULL;
  if (g_str_equal(src, "bluetooth")) {
    vendor = info_company(v);
  } else if (g_str_equal(src, "usb")) {
    for (gsize i = 0; i < G_N_ELEMENTS(usb_vendors); i++)
      if (usb_vendors[i].id == v)
        vendor = usb_vendors[i].name;
  }
  if (vendor)
    return g_strdup_printf("%s · product %04X rev %04X", vendor, p, d);
  return g_strdup_printf("%s vendor %04X product %04X rev %04X", src, v, p, d);
}
