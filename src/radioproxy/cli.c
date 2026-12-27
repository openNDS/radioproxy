/*
 * radioproxy CLI: status, streams, listeners, read_log [-f], -v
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

static void usage(void)
{
	printf("radioproxy %s (%s, %s) - on-demand radio stream proxy\n"
	       "\n"
	       "Usage: radioproxy <command> [options]\n"
	       "\n"
	       "  run [-c confdir] [-p port]  run the daemon\n"
	       "  status                      show daemon and station status (JSON)\n"
	       "  streams                     show station list (JSON)\n"
	       "  listeners                   show active listeners (JSON)\n"
	       "  read_log [-f] [-c confdir]  print radioproxy log; -f follows\n"
	       "  debuglevel                  print the effective debug level\n"
	       "  debuglevel <n>              stage runtime debug level 0-3 (not committed)\n"
	       "  debuglevel <n> commit       set debug level and commit only that option\n"
	       "  -v, --version               print version and exit\n"
	       "  help, -h, --help            show this help\n",
	       RADIOPROXY_VERSION, RADIOPROXY_PACKAGE_VERSION, RADIOPROXY_BUILD_COMMIT);
}

#ifdef HAVE_OPENWRT
struct cli_reply {
	char *json;
};

static void cli_cb(struct ubus_request *req, int type, struct blob_attr *msg)
{
	struct cli_reply *r = req->priv;
	(void)type;
	if (msg != NULL) {
		r->json = blobmsg_format_json_indent(msg, true, 0);
	}
}

static int ubus_call_print(const char *method)
{
	struct ubus_context *ctx;
	uint32_t id;
	struct cli_reply r = { .json = NULL };
	int ret;

	ctx = ubus_connect(NULL);
	if (ctx == NULL) {
		fprintf(stderr, "cannot connect to ubus\n");
		return 1;
	}
	if (ubus_lookup_id(ctx, "radioproxy", &id) != 0) {
		fprintf(stderr, "radioproxy is not running (service radioproxy start)\n");
		ubus_free(ctx);
		return 1;
	}
	ret = ubus_invoke(ctx, id, method, NULL, cli_cb, &r, 5000);
	ubus_free(ctx);
	if (ret != 0 || r.json == NULL) {
		fprintf(stderr, "ubus call radioproxy %s failed (%d)\n", method, ret);
		free(r.json);
		return 1;
	}
	printf("%s\n", r.json);
	free(r.json);
	return 0;
}
#endif

int rp_cli_main(int argc, char **argv)
{
	const char *cmd;

	if (argc < 2) {
		usage();
		return 0;
	}
	cmd = argv[1];

	if (strcmp(cmd, "-v") == 0 || strcmp(cmd, "--version") == 0) {
		printf("radioproxy %s (%s, %s)\n",
		       RADIOPROXY_VERSION, RADIOPROXY_PACKAGE_VERSION,
		       RADIOPROXY_BUILD_COMMIT);
		return 0;
	}
	if (strcmp(cmd, "help") == 0 || strcmp(cmd, "-h") == 0 ||
	    strcmp(cmd, "--help") == 0) {
		usage();
		return 0;
	}
	if (strcmp(cmd, "read_log") == 0) {
		struct rp_config cfg;
		const char *confdir = NULL;
		int follow = 0;
		for (int i = 2; i < argc; i++) {
			if (strcmp(argv[i], "-f") == 0) {
				follow = 1;
			} else if (strcmp(argv[i], "-c") == 0 && i + 1 < argc) {
				confdir = argv[++i];
			}
		}
		if (rp_config_load(&cfg, confdir) != 0) {
			rp_config_defaults(&cfg);
		}
		return rp_cli_read_log(&cfg, follow);
	}
	if (strcmp(cmd, "status") == 0 || strcmp(cmd, "streams") == 0 ||
	    strcmp(cmd, "listeners") == 0) {
#ifdef HAVE_OPENWRT
		return ubus_call_print(cmd);
#else
		fprintf(stderr, "ubus CLI is available on OpenWrt; use HTTP GET /status on host\n");
		return 1;
#endif
	}


	if (strcmp(cmd, "debuglevel") == 0) {
		int level;

		if (argc == 2) {
			if (rp_debuglevel_effective(NULL, &level) != 0) {
				fprintf(stderr, "cannot read radioproxy debuglevel\n");
				return 1;
			}
			printf("%d\n", level);
			return 0;
		}
		if (rp_debuglevel_parse(argv[2], &level) != 0) {
			fprintf(stderr, "Invalid debuglevel requested (use 0-3)\n");
			return 1;
		}
		if (argc == 3) {
			if (rp_uci_stage_option("radioproxy", "setup", "debuglevel", argv[2]) != 0) {
				fprintf(stderr, "failed to stage radioproxy.setup.debuglevel\n");
				return 1;
			}
			printf("%d\n", level);
			return 0;
		}
		if (argc == 4 && strcmp(argv[3], "commit") == 0) {
			char val[8];
			snprintf(val, sizeof(val), "%d", level);
			if (rp_uci_commit_option("radioproxy", "setup", "debuglevel", val) != 0) {
				fprintf(stderr, "failed to commit radioproxy.setup.debuglevel\n");
				return 1;
			}
			printf("%d\n", level);
			return 0;
		}
		fprintf(stderr, "Usage: radioproxy debuglevel [<n> [commit]]\n");
		return 1;
	}

	fprintf(stderr, "Unknown command: %s\n", cmd);
	usage();
	return 1;
}
