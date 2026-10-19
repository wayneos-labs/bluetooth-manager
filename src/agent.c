#include "agent.h"

#define AGENT_PATH "/org/bluez/bluetooth_manager/agent"

static const char agent_xml[] =
  "<node><interface name='org.bluez.Agent1'>"
  "<method name='Release'/>"
  "<method name='RequestPinCode'><arg type='o' direction='in'/><arg type='s' direction='out'/></method>"
  "<method name='DisplayPinCode'><arg type='o' direction='in'/><arg type='s' direction='in'/></method>"
  "<method name='RequestPasskey'><arg type='o' direction='in'/><arg type='u' direction='out'/></method>"
  "<method name='DisplayPasskey'><arg type='o' direction='in'/><arg type='u' direction='in'/>"
  "<arg type='q' direction='in'/></method>"
  "<method name='RequestConfirmation'><arg type='o' direction='in'/><arg type='u' direction='in'/></method>"
  "<method name='RequestAuthorization'><arg type='o' direction='in'/></method>"
  "<method name='AuthorizeService'><arg type='o' direction='in'/><arg type='s' direction='in'/></method>"
  "<method name='Cancel'/>"
  "</interface></node>";

static GDBusConnection *bus;
static guint reg_id;
static AgentHandler on_request;

void agent_req_free(AgentReq *req) {
  if (!req)
    return;
  g_free(req->device);
  g_free(req->pin);
  g_free(req->uuid);
  g_free(req);
}

static void on_call(GDBusConnection *c, const char *sender, const char *path, const char *iface,
                    const char *method, GVariant *params, GDBusMethodInvocation *inv, gpointer ud) {
  (void)c; (void)sender; (void)path; (void)iface; (void)ud;
  AgentReq *req = g_new0(AgentReq, 1);

  if (g_str_equal(method, "Release") || g_str_equal(method, "Cancel")) {
    g_dbus_method_invocation_return_value(inv, NULL);
    req->kind = AG_CANCEL;
    on_request(req);
    return;
  }
  if (g_str_equal(method, "DisplayPinCode")) {
    g_variant_get(params, "(os)", &req->device, &req->pin);
    req->kind = AG_DISPLAY_PIN;
    g_dbus_method_invocation_return_value(inv, NULL);
  } else if (g_str_equal(method, "DisplayPasskey")) {
    g_variant_get(params, "(ouq)", &req->device, &req->passkey, &req->entered);
    req->kind = AG_DISPLAY_PASSKEY;
    g_dbus_method_invocation_return_value(inv, NULL);
  } else {
    req->inv = inv;
    if (g_str_equal(method, "RequestPinCode")) {
      g_variant_get(params, "(o)", &req->device);
      req->kind = AG_PIN;
    } else if (g_str_equal(method, "RequestPasskey")) {
      g_variant_get(params, "(o)", &req->device);
      req->kind = AG_PASSKEY;
    } else if (g_str_equal(method, "RequestConfirmation")) {
      g_variant_get(params, "(ou)", &req->device, &req->passkey);
      req->kind = AG_CONFIRM;
    } else if (g_str_equal(method, "RequestAuthorization")) {
      g_variant_get(params, "(o)", &req->device);
      req->kind = AG_AUTHORIZE;
    } else { /* AuthorizeService */
      g_variant_get(params, "(os)", &req->device, &req->uuid);
      req->kind = AG_SERVICE;
    }
  }
  on_request(req);
}

static const GDBusInterfaceVTable vtable = { .method_call = on_call };

gboolean agent_register(GDBusConnection *conn, AgentHandler handler, GError **err) {
  bus = conn;
  on_request = handler;
  g_autoptr(GDBusNodeInfo) info = g_dbus_node_info_new_for_xml(agent_xml, err);
  if (!info)
    return FALSE;
  reg_id = g_dbus_connection_register_object(conn, AGENT_PATH, info->interfaces[0], &vtable,
                                             NULL, NULL, err);
  if (!reg_id)
    return FALSE;

  g_autoptr(GVariant) r1 = g_dbus_connection_call_sync(
      conn, "org.bluez", "/org/bluez", "org.bluez.AgentManager1", "RegisterAgent",
      g_variant_new("(os)", AGENT_PATH, "KeyboardDisplay"), NULL, G_DBUS_CALL_FLAGS_NONE, 5000, NULL, err);
  if (!r1)
    return FALSE;
  g_autoptr(GVariant) r2 = g_dbus_connection_call_sync(
      conn, "org.bluez", "/org/bluez", "org.bluez.AgentManager1", "RequestDefaultAgent",
      g_variant_new("(o)", AGENT_PATH), NULL, G_DBUS_CALL_FLAGS_NONE, 5000, NULL, err);
  return r2 != NULL;
}

void agent_unregister(void) {
  if (!reg_id)
    return;
  g_autoptr(GVariant) r = g_dbus_connection_call_sync(
      bus, "org.bluez", "/org/bluez", "org.bluez.AgentManager1", "UnregisterAgent",
      g_variant_new("(o)", AGENT_PATH), NULL, G_DBUS_CALL_FLAGS_NONE, 2000, NULL, NULL);
  g_dbus_connection_unregister_object(bus, reg_id);
  reg_id = 0;
}

void agent_reply_ok(AgentReq *req) {
  g_dbus_method_invocation_return_value(req->inv, NULL);
  agent_req_free(req);
}

void agent_reply_pin(AgentReq *req, const char *pin) {
  g_dbus_method_invocation_return_value(req->inv, g_variant_new("(s)", pin));
  agent_req_free(req);
}

void agent_reply_passkey(AgentReq *req, guint32 passkey) {
  g_dbus_method_invocation_return_value(req->inv, g_variant_new("(u)", passkey));
  agent_req_free(req);
}

void agent_reject(AgentReq *req) {
  g_dbus_method_invocation_return_dbus_error(req->inv, "org.bluez.Error.Rejected", "Rejected by user");
  agent_req_free(req);
}
