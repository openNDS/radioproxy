/*
 * radioproxy main entry point: signals, daemon startup, CLI dispatch
 * Copyright (C) 2026 Rob White <rob@blue-wave.net>
 * SPDX-License-Identifier: GPL-2.0-only
 */
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#ifdef HAVE_OPENWRT
#include <libubox/uloop.h>
#endif

#include "radioproxy.h"

struct rp_daemon rp;

static void handle_signal(int sig)
{
	(void)sig;
	rp.shutting_down = 1;
	rp_http_stop_loop();
}

static int run_daemon(int argc, char **argv)
{
	const char *confdir = NULL;
	int port_override = 0;
	int i;

	for (i = 2; i < argc; i++) {
		if (strcmp(argv[i], "-c") == 0 && i + 1 < argc) {
			confdir = argv[++i];
		} else if (strcmp(argv[i], "-p") == 0 && i + 1 < argc) {
			port_override = atoi(argv[++i]);
		}
	}

	memset(&rp, 0, sizeof(rp));
	rp.wakeup_fd = -1;
	rp.started_at = time(NULL);
	pthread_mutex_init(&rp.parent_inbox_lock, NULL);

	rp_debuglevel_set_confdir(confdir);
	int cfg_err = rp_config_load(&rp.cfg, confdir);
	if (cfg_err != 0) {
		rp_config_defaults(&rp.cfg);
	}
	if (port_override > 0) {
		rp.cfg.port = port_override;
	}
	if (rp.cfg.parent[0] != '\0') {
		snprintf(rp.parent_state, sizeof(rp.parent_state), "connecting");
	}

	rp_log_init(&rp.cfg);
	if (cfg_err != 0) {
		RP_ERR("failed to load radioproxy config (check /etc/config/radioproxy permissions: chgrp radioproxy, chmod 0640)");
	}
	RP_NOTICE("radioproxy %s (%s, %s) starting (%d streams)",
		  RADIOPROXY_VERSION, RADIOPROXY_PACKAGE_VERSION,
		  RADIOPROXY_BUILD_COMMIT, rp.cfg.num_streams);

	/* Initialize stream slots */
	rp.num_streams = rp.cfg.num_streams;
	for (i = 0; i < rp.num_streams; i++) {
		struct rp_stream *s = &rp.streams[i];
		s->cfg = rp.cfg.streams[i];
		pthread_mutex_init(&s->meta_lock, NULL);
		pthread_mutex_init(&s->ring.lock, NULL);
		s->state = STREAM_IDLE;
		snprintf(s->source, sizeof(s->source), rp.cfg.parent[0] ? "parent" : "primary");
		snprintf(s->content_type, sizeof(s->content_type), "audio/mpeg");
		s->fb_on_air = 1;
		s->fb_level_db = -96.0;
	}

	signal(SIGPIPE, SIG_IGN);
	signal(SIGINT, handle_signal);
	signal(SIGTERM, handle_signal);

#ifdef HAVE_OPENWRT
	uloop_init();
#endif

	if (rp_upstream_init() != 0) {
		RP_ERR("failed to initialize upstream worker");
		return 1;
	}
	if (rp_http_init() != 0) {
		RP_ERR("failed to initialize HTTP server");
		rp_upstream_shutdown();
		return 1;
	}
	rp_ubus_init();

	rp_http_run();

	RP_NOTICE("radioproxy shutting down");
	rp_ubus_cleanup();
	rp_http_cleanup();
	rp_upstream_shutdown();

	for (i = 0; i < rp.num_streams; i++) {
		struct rp_stream *s = &rp.streams[i];
		if (s->ring_allocated) {
			free(s->ring.buf);
			s->ring.buf = NULL;
			s->ring_allocated = 0;
		}
		pthread_mutex_destroy(&s->ring.lock);
		pthread_mutex_destroy(&s->meta_lock);
	}

#ifdef HAVE_OPENWRT
	uloop_done();
#endif
	free(rp.parent_inbox_json);
	rp.parent_inbox_json = NULL;
	pthread_mutex_destroy(&rp.parent_inbox_lock);
	rp_log_close();
	return 0;
}

int main(int argc, char **argv)
{
	if (argc >= 2 && strcmp(argv[1], "run") == 0) {
		return run_daemon(argc, argv);
	}
	return rp_cli_main(argc, argv);
}
