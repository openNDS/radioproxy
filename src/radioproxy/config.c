/*
 * radioproxy configuration: UCI loader + built-in UCI file parser for host builds
 * Copyright (C) 2026 Rob White <rob@blue-wave.net>
 * SPDX-License-Identifier: GPL-2.0-only
 */
#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <errno.h>
#include <string.h>
#include <syslog.h>
#include <unistd.h>

#ifdef HAVE_OPENWRT
#include <uci.h>
#endif

#include "radioproxy.h"

static unsigned long detect_mem_mb(void)
{
	FILE *f = fopen("/proc/meminfo", "r");
	char line[128];
	unsigned long kb = 0;

	if (f == NULL) {
		return 128;
	}
	while (fgets(line, sizeof(line), f) != NULL) {
		if (sscanf(line, "MemTotal: %lu kB", &kb) == 1) {
			break;
		}
	}
	fclose(f);
	return kb > 0 ? kb / 1024 : 128;
}

static int valid_stream_id(const char *id)
{
	size_t i;

	if (id == NULL || id[0] == '\0' || strlen(id) >= RADIOPROXY_ID_MAX) {
		return 0;
	}
	for (i = 0; id[i] != '\0'; i++) {
		char c = id[i];
		if (!((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') ||
		      c == '-' || c == '_')) {
			return 0;
		}
	}
	return 1;
}

static void stream_defaults(struct rp_stream_cfg *sc, const char *id, int order)
{
	memset(sc, 0, sizeof(*sc));
	snprintf(sc->id, sizeof(sc->id), "%s", id);
	sc->enabled = 1;
	snprintf(sc->name, sizeof(sc->name), "%s", id);
	snprintf(sc->tab, sizeof(sc->tab), "%s", id);
	snprintf(sc->fallback_mode, sizeof(sc->fallback_mode), "error");
	sc->probe_interval = 300;
	sc->probe_seconds = 4;
	sc->silence_threshold = -40;
	sc->order = order;
}

void rp_config_defaults(struct rp_config *cfg)
{
	unsigned long mem_mb = detect_mem_mb();

	memset(cfg, 0, sizeof(*cfg));
	cfg->enabled = 1;
	cfg->port = RADIOPROXY_DEFAULT_PORT;
	snprintf(cfg->bind, sizeof(cfg->bind), "lan");
	if (mem_mb >= 384) {
		cfg->ring_buffer_kb = 512;
		cfg->max_clients = 128;
	} else {
		cfg->ring_buffer_kb = 256;
		cfg->max_clients = 32;
	}
	cfg->idle_timeout = 30;
	cfg->burst_kb = 32;
	cfg->client_timeout = 20;
	cfg->connect_timeout = 10;
	cfg->stall_timeout = 15;
	cfg->reconnect_max = 30;
	cfg->tls_verify = 1;
	cfg->parent_mirror = 1;
	cfg->parent_refresh = 60;
	snprintf(cfg->parent_fallback, sizeof(cfg->parent_fallback), "direct");
	cfg->max_hops = 4;
	cfg->status_show_urls = 0;
	snprintf(cfg->ui_title, sizeof(cfg->ui_title), "Radio Caroline Player");
	snprintf(cfg->www_root, sizeof(cfg->www_root), "/usr/share/radioproxy/www");
	cfg->log_listeners = 1;
	cfg->debuglevel = 1;
	snprintf(cfg->log_mountpoint, sizeof(cfg->log_mountpoint), "/tmp");
	cfg->max_log_entries = 500;
}

static void apply_general_option(struct rp_config *cfg, const char *k, const char *v)
{
	if (strcmp(k, "enabled") == 0) cfg->enabled = atoi(v) != 0;
	else if (strcmp(k, "port") == 0) cfg->port = atoi(v);
	else if (strcmp(k, "bind") == 0) snprintf(cfg->bind, sizeof(cfg->bind), "%s", v);
	else if (strcmp(k, "hostname") == 0) snprintf(cfg->hostname, sizeof(cfg->hostname), "%s", v);
	else if (strcmp(k, "max_clients") == 0) cfg->max_clients = atoi(v);
	else if (strcmp(k, "idle_timeout") == 0) cfg->idle_timeout = atoi(v);
	else if (strcmp(k, "ring_buffer_kb") == 0) cfg->ring_buffer_kb = atoi(v);
	else if (strcmp(k, "burst_kb") == 0) cfg->burst_kb = atoi(v);
	else if (strcmp(k, "client_timeout") == 0) cfg->client_timeout = atoi(v);
	else if (strcmp(k, "connect_timeout") == 0) cfg->connect_timeout = atoi(v);
	else if (strcmp(k, "stall_timeout") == 0) cfg->stall_timeout = atoi(v);
	else if (strcmp(k, "reconnect_max") == 0) cfg->reconnect_max = atoi(v);
	else if (strcmp(k, "tls_verify") == 0) cfg->tls_verify = atoi(v) != 0;
	else if (strcmp(k, "parent") == 0) snprintf(cfg->parent, sizeof(cfg->parent), "%s", v);
	else if (strcmp(k, "parent_mirror") == 0) cfg->parent_mirror = atoi(v) != 0;
	else if (strcmp(k, "parent_refresh") == 0) cfg->parent_refresh = atoi(v);
	else if (strcmp(k, "parent_fallback") == 0) snprintf(cfg->parent_fallback, sizeof(cfg->parent_fallback), "%s", v);
	else if (strcmp(k, "max_hops") == 0) cfg->max_hops = atoi(v);
	else if (strcmp(k, "status_show_urls") == 0) cfg->status_show_urls = atoi(v) != 0;
	else if (strcmp(k, "ui_title") == 0) snprintf(cfg->ui_title, sizeof(cfg->ui_title), "%s", v);
	else if (strcmp(k, "ui_kicker") == 0) snprintf(cfg->ui_kicker, sizeof(cfg->ui_kicker), "%s", v);
	else if (strcmp(k, "ui_footer") == 0) snprintf(cfg->ui_footer, sizeof(cfg->ui_footer), "%s", v);
	else if (strcmp(k, "ui_default_stream") == 0) snprintf(cfg->ui_default_stream, sizeof(cfg->ui_default_stream), "%s", v);
	else if (strcmp(k, "ui_clock_tz") == 0) snprintf(cfg->ui_clock_tz, sizeof(cfg->ui_clock_tz), "%s", v);
	else if (strcmp(k, "www_root") == 0) snprintf(cfg->www_root, sizeof(cfg->www_root), "%s", v);
	else if (strcmp(k, "log_listeners") == 0) cfg->log_listeners = atoi(v) != 0;
	else if (strcmp(k, "debuglevel") == 0) cfg->debuglevel = atoi(v);
	else if (strcmp(k, "log_mountpoint") == 0) snprintf(cfg->log_mountpoint, sizeof(cfg->log_mountpoint), "%s", v);
	else if (strcmp(k, "max_log_entries") == 0) cfg->max_log_entries = atoi(v);
}

static void apply_stream_option(struct rp_stream_cfg *sc, const char *k, const char *v)
{
	if (strcmp(k, "enabled") == 0) sc->enabled = atoi(v) != 0;
	else if (strcmp(k, "name") == 0) snprintf(sc->name, sizeof(sc->name), "%s", v);
	else if (strcmp(k, "tab") == 0) snprintf(sc->tab, sizeof(sc->tab), "%s", v);
	else if (strcmp(k, "url") == 0) snprintf(sc->url, sizeof(sc->url), "%s", v);
	else if (strcmp(k, "fallback_url") == 0) snprintf(sc->fallback_url, sizeof(sc->fallback_url), "%s", v);
	else if (strcmp(k, "fallback_mode") == 0) snprintf(sc->fallback_mode, sizeof(sc->fallback_mode), "%s", v);
	else if (strcmp(k, "fallback_label") == 0) snprintf(sc->fallback_label, sizeof(sc->fallback_label), "%s", v);
	else if (strcmp(k, "probe_interval") == 0) sc->probe_interval = atoi(v);
	else if (strcmp(k, "probe_seconds") == 0) sc->probe_seconds = atoi(v);
	else if (strcmp(k, "silence_threshold") == 0) sc->silence_threshold = atoi(v);
	else if (strcmp(k, "expect_name") == 0) snprintf(sc->expect_name, sizeof(sc->expect_name), "%s", v);
	else if (strcmp(k, "banner") == 0) snprintf(sc->banner, sizeof(sc->banner), "%s", v);
	else if (strcmp(k, "banner_alt") == 0) snprintf(sc->banner_alt, sizeof(sc->banner_alt), "%s", v);
	else if (strcmp(k, "order") == 0) sc->order = atoi(v);
}

static int cmp_stream_order(const void *a, const void *b)
{
	const struct rp_stream_cfg *sa = a;
	const struct rp_stream_cfg *sb = b;
	return sa->order - sb->order;
}

static void finalize_config(struct rp_config *cfg)
{
	if (cfg->port < 1 || cfg->port > 65535) {
		cfg->port = RADIOPROXY_DEFAULT_PORT;
	}
	if (cfg->ring_buffer_kb < 16) {
		cfg->ring_buffer_kb = 16;
	}
	if (cfg->max_clients < 1) {
		cfg->max_clients = 32;
	}
	if (cfg->idle_timeout < 0) {
		cfg->idle_timeout = 30;
	}
	if (cfg->burst_kb < 0) {
		cfg->burst_kb = 0;
	}
	if (cfg->client_timeout < 2) {
		cfg->client_timeout = 2;
	}
	if (cfg->connect_timeout < 1) {
		cfg->connect_timeout = 10;
	}
	if (cfg->stall_timeout < 2) {
		cfg->stall_timeout = 15;
	}
	if (cfg->reconnect_max < 1) {
		cfg->reconnect_max = 30;
	}
	{
		size_t plen = strlen(cfg->parent);
		while (plen > 0 && cfg->parent[plen - 1] == '/') {
			cfg->parent[--plen] = '\0';
		}
	}
	if (cfg->parent_refresh < 1) {
		cfg->parent_refresh = 60;
	}
	if (cfg->num_streams > 1) {
		qsort(cfg->streams, (size_t)cfg->num_streams,
		      sizeof(cfg->streams[0]), cmp_stream_order);
	}
	if (cfg->ui_default_stream[0] == '\0' && cfg->num_streams > 0) {
		snprintf(cfg->ui_default_stream, sizeof(cfg->ui_default_stream),
			 "%s", cfg->streams[0].id);
	}
}

/* Simple UCI-syntax parser: handles config/option lines with single or double quotes */
static char *next_token(char **p, char *out, size_t cap)
{
	char *s = *p;
	size_t o = 0;

	while (*s && isspace((unsigned char)*s)) {
		s++;
	}
	if (*s == '\0' || *s == '#') {
		*p = s;
		return NULL;
	}
	if (*s == '\'' || *s == '"') {
		char q = *s++;
		while (*s && *s != q && o + 1 < cap) {
			if (*s == '\\' && q == '"' && s[1]) {
				s++;
			}
			out[o++] = *s++;
		}
		if (*s == q) {
			s++;
		}
	} else {
		while (*s && !isspace((unsigned char)*s) && *s != '#' && o + 1 < cap) {
			out[o++] = *s++;
		}
	}
	out[o] = '\0';
	*p = s;
	return out;
}

int rp_config_parse_file(struct rp_config *cfg, const char *path)
{
	FILE *f;
	char line[1024];
	int in_general = 0;
	struct rp_stream_cfg *cur_stream = NULL;

	f = fopen(path, "r");
	if (f == NULL) {
		return -1;
	}

	while (fgets(line, sizeof(line), f) != NULL) {
		char *p = line;
		char kw[64], a[128], b[512];

		if (next_token(&p, kw, sizeof(kw)) == NULL) {
			continue;
		}
		if (strcmp(kw, "config") == 0) {
			in_general = 0;
			cur_stream = NULL;
			if (next_token(&p, a, sizeof(a)) == NULL) {
				continue;
			}
			if (next_token(&p, b, sizeof(b)) == NULL) {
				b[0] = '\0';
			}
			if (strcmp(a, "radioproxy") == 0) {
				in_general = 1;
			} else if (strcmp(a, "stream") == 0 && valid_stream_id(b) &&
				   cfg->num_streams < RADIOPROXY_MAX_STREAMS) {
				cur_stream = &cfg->streams[cfg->num_streams++];
				stream_defaults(cur_stream, b, cfg->num_streams * 10);
			}
		} else if (strcmp(kw, "option") == 0) {
			if (next_token(&p, a, sizeof(a)) == NULL) {
				continue;
			}
			if (next_token(&p, b, sizeof(b)) == NULL) {
				b[0] = '\0';
			}
			if (in_general) {
				apply_general_option(cfg, a, b);
			} else if (cur_stream != NULL) {
				apply_stream_option(cur_stream, a, b);
			}
		}
	}

	fclose(f);
	finalize_config(cfg);
	return 0;
}

int rp_config_load(struct rp_config *cfg, const char *confdir)
{
	rp_config_defaults(cfg);

#ifdef HAVE_OPENWRT
	struct uci_context *ctx = uci_alloc_context();
	struct uci_package *pkg = NULL;
	struct uci_element *e;

	if (ctx == NULL) {
		return -1;
	}
	if (confdir != NULL && confdir[0] != '\0') {
		uci_set_confdir(ctx, confdir);
	}
	if (uci_load(ctx, "radioproxy", &pkg) != UCI_OK || pkg == NULL) {
		char cfgpath[256];
		snprintf(cfgpath, sizeof(cfgpath), "%s/radioproxy",
			 (confdir != NULL && confdir[0] != '\0') ? confdir : "/etc/config");
		if (access(cfgpath, F_OK) == 0 && access(cfgpath, R_OK) != 0) {
			syslog(LOG_ERR, "cannot read %s: %s (ensure group radioproxy has mode 0640)",
			       cfgpath, strerror(errno));
		} else {
			syslog(LOG_ERR, "uci_load(%s) failed", cfgpath);
		}
		uci_free_context(ctx);
		return -1;
	}

	uci_foreach_element(&pkg->sections, e) {
		struct uci_section *sec = uci_to_section(e);
		struct uci_element *oe;

		if (strcmp(sec->type, "radioproxy") == 0) {
			uci_foreach_element(&sec->options, oe) {
				struct uci_option *opt = uci_to_option(oe);
				if (opt->type == UCI_TYPE_STRING) {
					apply_general_option(cfg, oe->name, opt->v.string);
				}
			}
		} else if (strcmp(sec->type, "stream") == 0 &&
			   valid_stream_id(sec->e.name) &&
			   cfg->num_streams < RADIOPROXY_MAX_STREAMS) {
			struct rp_stream_cfg *sc = &cfg->streams[cfg->num_streams++];
			stream_defaults(sc, sec->e.name, cfg->num_streams * 10);
			uci_foreach_element(&sec->options, oe) {
				struct uci_option *opt = uci_to_option(oe);
				if (opt->type == UCI_TYPE_STRING) {
					apply_stream_option(sc, oe->name, opt->v.string);
				}
			}
		}
	}

	uci_unload(ctx, pkg);
	uci_free_context(ctx);
	finalize_config(cfg);
	return 0;
#else
	char path[512];
	if (confdir != NULL && confdir[0] != '\0') {
		snprintf(path, sizeof(path), "%s/radioproxy", confdir);
	} else {
		snprintf(path, sizeof(path), "/etc/config/radioproxy");
	}
	if (rp_config_parse_file(cfg, path) != 0) {
		if (access(path, F_OK) == 0) {
			syslog(LOG_ERR, "cannot read %s: %s", path, strerror(errno));
		}
		return -1;
	}
	return 0;
#endif
}
