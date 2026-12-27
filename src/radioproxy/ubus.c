/*
 * radioproxy ubus integration (OpenWrt) + stubs for host builds
 * Copyright (C) 2026 Rob White <rob@blue-wave.net>
 * SPDX-License-Identifier: GPL-2.0-only
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifdef HAVE_OPENWRT
#include <libubox/blobmsg_json.h>
#include <libubus.h>
#endif

#include "radioproxy.h"

#ifdef HAVE_OPENWRT

static struct ubus_context *ubus_ctx;
static struct blob_buf bb;

static int reply_from_json(struct ubus_context *ctx, struct ubus_request_data *req,
			   char *json)
{
	if (json == NULL) {
		return UBUS_STATUS_UNKNOWN_ERROR;
	}
	blob_buf_init(&bb, 0);
	if (!blobmsg_add_json_from_string(&bb, json)) {
		free(json);
		return UBUS_STATUS_UNKNOWN_ERROR;
	}
	free(json);
	ubus_send_reply(ctx, req, bb.head);
	return UBUS_STATUS_OK;
}

static int ubus_status_cb(struct ubus_context *ctx, struct ubus_object *obj,
			  struct ubus_request_data *req, const char *method,
			  struct blob_attr *msg)
{
	(void)obj; (void)method; (void)msg;
	return reply_from_json(ctx, req, rp_status_build_all(&rp, NULL));
}

static int ubus_streams_cb(struct ubus_context *ctx, struct ubus_object *obj,
			   struct ubus_request_data *req, const char *method,
			   struct blob_attr *msg)
{
	(void)obj; (void)method; (void)msg;
	return reply_from_json(ctx, req, rp_status_build_all(&rp, NULL));
}

static int ubus_listeners_cb(struct ubus_context *ctx, struct ubus_object *obj,
			     struct ubus_request_data *req, const char *method,
			     struct blob_attr *msg)
{
	(void)obj; (void)method; (void)msg;
	return reply_from_json(ctx, req, rp_status_build_listeners(&rp, NULL));
}

static const struct ubus_method rp_ubus_methods[] = {
	UBUS_METHOD_NOARG("status", ubus_status_cb),
	UBUS_METHOD_NOARG("streams", ubus_streams_cb),
	UBUS_METHOD_NOARG("listeners", ubus_listeners_cb),
};

static struct ubus_object_type rp_ubus_obj_type =
	UBUS_OBJECT_TYPE("radioproxy", rp_ubus_methods);

static struct ubus_object rp_ubus_obj = {
	.name = "radioproxy",
	.type = &rp_ubus_obj_type,
	.methods = rp_ubus_methods,
	.n_methods = ARRAY_SIZE(rp_ubus_methods),
};

int rp_ubus_init(void)
{
	ubus_ctx = ubus_connect(NULL);
	if (ubus_ctx == NULL) {
		RP_NOTICE("ubus_connect() failed; continuing without ubus");
		return 0;
	}
	ubus_add_uloop(ubus_ctx);
	if (ubus_add_object(ubus_ctx, &rp_ubus_obj) != 0) {
		RP_ERR("ubus_add_object(radioproxy) failed");
		ubus_free(ubus_ctx);
		ubus_ctx = NULL;
		return 0;
	}
	RP_INFO("published ubus object radioproxy");
	return 0;
}

void rp_ubus_cleanup(void)
{
	if (ubus_ctx != NULL) {
		ubus_remove_object(ubus_ctx, &rp_ubus_obj);
		ubus_free(ubus_ctx);
		ubus_ctx = NULL;
	}
	blob_buf_free(&bb);
}

struct iface_ip_ctx {
	char *out;
	size_t cap;
	int found;
};

static void iface_status_cb(struct ubus_request *req, int type, struct blob_attr *msg)
{
	struct iface_ip_ctx *ic = req->priv;
	struct blob_attr *cur;
	int rem;

	(void)type;
	if (msg == NULL || ic == NULL) {
		return;
	}
	blobmsg_for_each_attr(cur, msg, rem) {
		if (strcmp(blobmsg_name(cur), "ipv4-address") == 0 &&
		    blobmsg_type(cur) == BLOBMSG_TYPE_ARRAY) {
			struct blob_attr *elem;
			int erem;
			blobmsg_for_each_attr(elem, cur, erem) {
				struct blob_attr *f;
				int frem;
				blobmsg_for_each_attr(f, elem, frem) {
					if (strcmp(blobmsg_name(f), "address") == 0 &&
					    blobmsg_type(f) == BLOBMSG_TYPE_STRING) {
						snprintf(ic->out, ic->cap, "%s",
							 blobmsg_get_string(f));
						ic->found = 1;
						return;
					}
				}
			}
		}
	}
}

int rp_ubus_resolve_iface_ip(const char *iface, char *ip_out, size_t ip_cap)
{
	struct ubus_context *ctx;
	char objname[96];
	uint32_t id;
	struct iface_ip_ctx ic = { .out = ip_out, .cap = ip_cap, .found = 0 };

	ctx = ubus_connect(NULL);
	if (ctx == NULL) {
		return -1;
	}
	snprintf(objname, sizeof(objname), "network.interface.%s", iface);
	if (ubus_lookup_id(ctx, objname, &id) == 0) {
		ubus_invoke(ctx, id, "status", NULL, iface_status_cb, &ic, 2000);
	}
	ubus_free(ctx);
	return ic.found ? 0 : -1;
}


static void iface_dev_cb(struct ubus_request *req, int type, struct blob_attr *msg)
{
	struct iface_ip_ctx *ic = req->priv;
	struct blob_attr *cur;
	int rem;

	(void)type;
	if (msg == NULL || ic == NULL) {
		return;
	}
	blobmsg_for_each_attr(cur, msg, rem) {
		const char *name = blobmsg_name(cur);
		if (blobmsg_type(cur) == BLOBMSG_TYPE_STRING &&
		    (strcmp(name, "l3_device") == 0 ||
		     (!ic->found && strcmp(name, "device") == 0))) {
			snprintf(ic->out, ic->cap, "%s", blobmsg_get_string(cur));
			ic->found = 1;
			if (strcmp(name, "l3_device") == 0) {
				return;
			}
		}
	}
}

int rp_ubus_resolve_iface_dev(const char *iface, char *dev_out, size_t dev_cap)
{
	struct ubus_context *ctx;
	char objname[96];
	uint32_t id;
	struct iface_ip_ctx ic = { .out = dev_out, .cap = dev_cap, .found = 0 };

	ctx = ubus_connect(NULL);
	if (ctx == NULL) {
		return -1;
	}
	snprintf(objname, sizeof(objname), "network.interface.%s", iface);
	if (ubus_lookup_id(ctx, objname, &id) == 0) {
		ubus_invoke(ctx, id, "status", NULL, iface_dev_cb, &ic, 2000);
	}
	ubus_free(ctx);
	return ic.found ? 0 : -1;
}

#else

int rp_ubus_init(void) { return 0; }
void rp_ubus_cleanup(void) {}
int rp_ubus_resolve_iface_ip(const char *iface, char *ip_out, size_t ip_cap)
{
	(void)iface; (void)ip_out; (void)ip_cap;
	return -1;
}
int rp_ubus_resolve_iface_dev(const char *iface, char *dev_out, size_t dev_cap)
{
	(void)iface; (void)dev_out; (void)dev_cap;
	return -1;
}

#endif
