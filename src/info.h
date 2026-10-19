#pragma once
#include <glib.h>

const char *info_uuid_name(const char *uuid);   /* NULL if unknown */
const char *info_icon_glyph(const char *icon);
const char *info_icon_label(const char *icon);
const char *info_major_class(guint32 cls);
const char *info_company(guint16 id);           /* NULL if unknown */
char *info_modalias(const char *modalias);      /* human readable vendor/product */
