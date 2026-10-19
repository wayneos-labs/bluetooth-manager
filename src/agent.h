#pragma once
#include <gio/gio.h>

typedef enum {
  AG_PIN,             /* reply with agent_reply_pin */
  AG_PASSKEY,         /* reply with agent_reply_passkey */
  AG_CONFIRM,         /* reply with agent_reply_ok / agent_reject */
  AG_AUTHORIZE,       /* reply with agent_reply_ok / agent_reject */
  AG_SERVICE,         /* reply with agent_reply_ok / agent_reject */
  AG_DISPLAY_PIN,     /* informational, no reply */
  AG_DISPLAY_PASSKEY, /* informational, no reply */
  AG_CANCEL,          /* informational, no reply */
} AgentKind;

typedef struct {
  AgentKind kind;
  char *device;      /* object path */
  guint32 passkey;
  guint16 entered;
  char *pin;
  char *uuid;
  GDBusMethodInvocation *inv;
} AgentReq;

/* Handler takes ownership of req. Requests with inv must be answered
 * (which frees req), informational ones freed with agent_req_free. */
typedef void (*AgentHandler)(AgentReq *req);

gboolean agent_register(GDBusConnection *conn, AgentHandler handler, GError **err);
void agent_unregister(void);

void agent_reply_ok(AgentReq *req);
void agent_reply_pin(AgentReq *req, const char *pin);
void agent_reply_passkey(AgentReq *req, guint32 passkey);
void agent_reject(AgentReq *req);
void agent_req_free(AgentReq *req);
