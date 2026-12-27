#include <errno.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdlib.h>

#include <libubox/blob.h>
#include <libubox/blobmsg.h>
#include <libubus.h>

#include <arpa/inet.h>
#include <net/if.h>
#include <netinet/in.h>
#include <sys/ioctl.h>
#include <sys/socket.h>

#include "defs.h"
#include "ifnet.h"
#include "interfaces.h"
#include "link_set.h"
#include "log.h"
#include "olsr.h"
#include "olsr_cfg.h"
#include "scheduler.h"

#include "ubus.h"

// Shared state maintained throughout calls to handle ubus messages.
static struct ubus_context *shared_ctx;

enum { INTERFACE_IFNAME, INTERFACE_LQM, __INTERFACE_MAX };

static const struct blobmsg_policy interface_policy[__INTERFACE_MAX] = {
    [INTERFACE_IFNAME] = {"ifname", BLOBMSG_TYPE_STRING},
    [INTERFACE_LQM] = {"lqm", BLOBMSG_TYPE_STRING},
};

static int olsrd_ubus_add_interface(struct ubus_context *ctx_local,
                                    struct ubus_object *obj,
                                    struct ubus_request_data *req,
                                    const char *method, struct blob_attr *msg) {
  struct blob_attr *tb[__INTERFACE_MAX];
  struct blob_buf b = {0};
  int ret;
  char *ifname;
  struct olsr_if *tmp_ifs;
  struct olsr_lq_mult **tail;
  double value = 0;

  blobmsg_parse(interface_policy, __INTERFACE_MAX, tb, blob_data(msg),
                blob_len(msg));

  if (!tb[INTERFACE_IFNAME])
    return UBUS_STATUS_INVALID_ARGUMENT;

  ifname = blobmsg_get_string(tb[INTERFACE_IFNAME]);

  if (!*ifname || strlen(ifname) >= IFNAMSIZ)
    return UBUS_STATUS_INVALID_ARGUMENT;
  if (if_ifwithname(ifname))
    return UBUS_STATUS_PERMISSION_DENIED;

  if (tb[INTERFACE_LQM]) {
    const char *lqm = blobmsg_get_string(tb[INTERFACE_LQM]);
    char *end;
    errno = 0;
    value = strtod(lqm, &end);
    if (errno || end == lqm || *end || !(value >= 0 && value <= 1))
      return UBUS_STATUS_INVALID_ARGUMENT;
  }

  tmp_ifs = olsr_create_olsrif(ifname, false);
  if (!tmp_ifs)
    return UBUS_STATUS_PERMISSION_DENIED;

  *tmp_ifs->cnf = *olsr_cnf->interface_defaults;
  /* Each interface owns its complete list, including inherited entries. */
  tail = &tmp_ifs->cnf->lq_mult;
  while (*tail) {
    struct olsr_lq_mult *copy = olsr_malloc(sizeof(*copy), "default LQ multiplier");
    *copy = **tail;
    *tail = copy;
    tail = &copy->next;
  }

  if (tb[INTERFACE_LQM]) {
    struct olsr_lq_mult *mult = olsr_malloc(sizeof(*mult), "LQ multiplier");
    mult->value = (uint32_t)(value * LINK_LOSS_MULTIPLIER);
    mult->next = tmp_ifs->cnf->lq_mult;
    tmp_ifs->cnf->lq_mult = mult;
    tmp_ifs->cnf->orig_lq_mult_cnt++;
  }

  blob_buf_init(&b, 0);
  blobmsg_add_string(&b, "adding", ifname);

  ret = ubus_send_reply(ctx_local, req, b.head);
  if (ret)
    olsr_syslog(OLSR_LOG_ERR, "Failed to send reply: %s\n", ubus_strerror(ret));

  blob_buf_free(&b);

  return ret;
}

static int olsrd_ubus_del_interface(struct ubus_context *ctx_local,
                                    struct ubus_object *obj,
                                    struct ubus_request_data *req,
                                    const char *method, struct blob_attr *msg) {
  struct blob_attr *tb[__INTERFACE_MAX];
  struct blob_buf b = {0};
  int ret;
  char *ifname;
  struct olsr_if *del_if, **prev;

  blobmsg_parse(interface_policy, __INTERFACE_MAX, tb, blob_data(msg),
                blob_len(msg));

  if (!tb[INTERFACE_IFNAME])
    return UBUS_STATUS_INVALID_ARGUMENT;

  ifname = blobmsg_get_string(tb[INTERFACE_IFNAME]);

  /*
   * Look for the configured interface, not for the active one. When the
   * device is already gone, olsrd has taken the active interface down by
   * itself, but the configured entry stays and is polled every
   * NicChgsPollInt seconds forever. The kernel answers each lookup of a
   * device that does not exist with two calls of modprobe.
   */
  for (prev = &olsr_cnf->interfaces; (del_if = *prev) != NULL;
       prev = &del_if->next) {
    if (strcmp(del_if->name, ifname) == 0)
      break;
  }

  if (del_if == NULL)
    return UBUS_STATUS_NOT_FOUND;

  *prev = del_if->next;

  /* only an interface that is up has something to take down */
  if (del_if->interf != NULL)
    olsr_remove_interface(del_if);

  while (del_if->cnf->lq_mult) {
    struct olsr_lq_mult *mult = del_if->cnf->lq_mult;
    del_if->cnf->lq_mult = mult->next;
    free(mult);
  }
  free(del_if->cnf);
  free(del_if->cnfi);
  free(del_if->name);
  free(del_if);

  blob_buf_init(&b, 0);
  blobmsg_add_string(&b, "deleting", ifname);

  ret = ubus_send_reply(ctx_local, req, b.head);
  if (ret)
    olsr_syslog(OLSR_LOG_ERR, "Failed to send reply: %s\n", ubus_strerror(ret));

  blob_buf_free(&b);

  return ret;
}

// List of functions we expose via the ubus bus.
static const struct ubus_method olsrd_methods[] = {
    UBUS_METHOD("add_interface", olsrd_ubus_add_interface, interface_policy),
    UBUS_METHOD("del_interface", olsrd_ubus_del_interface, interface_policy),
};

// Definition of the ubus object type.
static struct ubus_object_type olsrd_object_type =
    UBUS_OBJECT_TYPE("olsrd", olsrd_methods);

// Object we announce via the ubus bus.
static struct ubus_object olsrd_object = {
    .name = "olsrd",
    .type = &olsrd_object_type,
    .methods = olsrd_methods,
    .n_methods = ARRAY_SIZE(olsrd_methods),
};

static void olsrd_ubus_receive(int fd __attribute__((unused)), void *data,
                                unsigned int flags __attribute__((unused))) {
  ubus_handle_event(data);
}

static struct timer_entry *retry_timer;

static void olsrd_ubus_retry(void *data __attribute__((unused))) {
  retry_timer = NULL;
  olsrd_add_ubus();
}

static void olsrd_ubus_lost(struct ubus_context *ctx) {
  remove_olsr_socket(ctx->sock.fd, olsrd_ubus_receive, NULL);
  olsr_set_timer(&retry_timer, MSEC_PER_SEC, 0, OLSR_TIMER_ONESHOT, olsrd_ubus_retry, NULL, NULL);
}

bool olsrd_add_ubus(void) {
  if (shared_ctx) {
    if (ubus_reconnect(shared_ctx, NULL))
      goto retry;
  } else {
    shared_ctx = ubus_connect(NULL);
    if (!shared_ctx)
      goto retry;
    if (ubus_add_object(shared_ctx, &olsrd_object)) {
      olsr_syslog(OLSR_LOG_ERR, "Failed to register olsrd on ubus\n");
      ubus_free(shared_ctx);
      shared_ctx = NULL;
      return false;
    }
    shared_ctx->connection_lost = olsrd_ubus_lost;
  }
  add_olsr_socket(shared_ctx->sock.fd, olsrd_ubus_receive, NULL, shared_ctx, SP_PR_READ);
  return true;

retry:
  olsr_set_timer(&retry_timer, MSEC_PER_SEC, 0, OLSR_TIMER_ONESHOT, olsrd_ubus_retry, NULL, NULL);
  return false;
}
