#pragma once
#include <glib.h>

typedef enum { LOG_INFO, LOG_OK, LOG_WARN, LOG_ERR } LogLevel;

typedef struct {
  gint64 time;   /* wall clock, µs */
  LogLevel level;
  char *msg;
} LogEntry;

void app_log(LogLevel level, const char *fmt, ...) G_GNUC_PRINTF(2, 3);
GQueue *app_logs(void);
void app_dirty(void);
void app_quit(void);
