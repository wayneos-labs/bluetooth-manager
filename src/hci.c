#include "hci.h"
#include <poll.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <unistd.h>

/* Kernel ABI from <net/bluetooth/hci_sock.h>, defined here to avoid
 * depending on libbluetooth-dev. */
#ifndef AF_BLUETOOTH
#define AF_BLUETOOTH 31
#endif
#define BTPROTO_HCI 1
#define SOL_HCI 0
#define HCI_FILTER 2
#define HCI_COMMAND_PKT 0x01
#define HCI_EVENT_PKT 0x04
#define EVT_CMD_COMPLETE 0x0e
#define EVT_CMD_STATUS 0x0f
#define ACL_LINK 0x01
#define LE_LINK 0x80
#define OP_READ_RSSI ((0x05 << 10) | 0x0005)
#define HCIGETCONNINFO _IOR('H', 213, int)

typedef struct { uint8_t b[6]; } __attribute__((packed)) bdaddr_le;

struct sockaddr_hci {
  sa_family_t hci_family;
  unsigned short hci_dev;
  unsigned short hci_channel;
};

struct hci_filter {
  uint32_t type_mask;
  uint32_t event_mask[2];
  uint16_t opcode;
};

struct hci_conn_info {
  uint16_t handle;
  bdaddr_le bdaddr;
  uint8_t type;
  uint8_t out;
  uint16_t state;
  uint32_t link_mode;
};

struct hci_conn_info_req {
  bdaddr_le bdaddr;
  uint8_t type;
  struct hci_conn_info conn_info[];
};

static gboolean parse_addr(const char *s, bdaddr_le *out) {
  unsigned v[6];
  if (sscanf(s, "%2x:%2x:%2x:%2x:%2x:%2x", &v[0], &v[1], &v[2], &v[3], &v[4], &v[5]) != 6)
    return FALSE;
  for (int i = 0; i < 6; i++)
    out->b[5 - i] = v[i]; /* kernel order is little endian */
  return TRUE;
}

static gboolean conn_handle(int sk, const bdaddr_le *addr, uint8_t type, uint16_t *handle) {
  union {
    struct hci_conn_info_req req;
    char buf[sizeof(struct hci_conn_info_req) + sizeof(struct hci_conn_info)];
  } u;
  memset(&u, 0, sizeof(u));
  u.req.bdaddr = *addr;
  u.req.type = type;
  if (ioctl(sk, HCIGETCONNINFO, &u) < 0)
    return FALSE;
  *handle = u.req.conn_info[0].handle;
  return TRUE;
}

gboolean hci_read_rssi(int dev_id, const char *addr, int *rssi, gboolean *le) {
  bdaddr_le ba;
  if (!parse_addr(addr, &ba))
    return FALSE;
  int sk = socket(AF_BLUETOOTH, SOCK_RAW | SOCK_CLOEXEC, BTPROTO_HCI);
  if (sk < 0)
    return FALSE;

  gboolean ok = FALSE;
  struct sockaddr_hci sa = {.hci_family = AF_BLUETOOTH, .hci_dev = dev_id};
  uint16_t handle;
  gboolean is_le = FALSE;
  if (bind(sk, (struct sockaddr *)&sa, sizeof(sa)) < 0)
    goto out;
  if (!conn_handle(sk, &ba, ACL_LINK, &handle)) {
    if (!conn_handle(sk, &ba, LE_LINK, &handle))
      goto out;
    is_le = TRUE;
  }

  struct hci_filter f = {.type_mask = 1u << HCI_EVENT_PKT, .opcode = OP_READ_RSSI};
  f.event_mask[0] = (1u << EVT_CMD_COMPLETE) | (1u << EVT_CMD_STATUS);
  if (setsockopt(sk, SOL_HCI, HCI_FILTER, &f, sizeof(f)) < 0)
    goto out;

  uint8_t cmd[] = {HCI_COMMAND_PKT, OP_READ_RSSI & 0xff, OP_READ_RSSI >> 8, 2, handle & 0xff, handle >> 8};
  if (write(sk, cmd, sizeof(cmd)) != sizeof(cmd))
    goto out;

  for (int tries = 0; tries < 4; tries++) {
    struct pollfd p = {.fd = sk, .events = POLLIN};
    if (poll(&p, 1, 300) <= 0)
      break;
    uint8_t ev[260];
    ssize_t n = read(sk, ev, sizeof(ev));
    /* [pkt][evt][plen][ncmd][op lo][op hi][status][handle lo][handle hi][rssi] */
    if (n < 7 || ev[0] != HCI_EVENT_PKT)
      continue;
    if (ev[1] == EVT_CMD_STATUS)
      break; /* rejected */
    if (ev[1] != EVT_CMD_COMPLETE || (ev[4] | ev[5] << 8) != OP_READ_RSSI)
      continue;
    if (n >= 10 && ev[6] == 0) {
      *rssi = (int8_t)ev[9];
      *le = is_le;
      ok = TRUE;
    }
    break;
  }
out:
  close(sk);
  return ok;
}
