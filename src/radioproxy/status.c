/*
 * radioproxy /status JSON builder
 * Copyright (C) 2026 Rob White <rob@blue-wave.net>
 * SPDX-License-Identifier: GPL-2.0-only
 */
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "radioproxy.h"

struct jbuf {
	char *data;
	size_t len;
	size_t cap;
	int err;
};

static void jb_init(struct jbuf *jb)
{
	jb->cap = 1024;
	jb->data = malloc(jb->cap);
	jb->len = 0;
	jb->err = (jb->data == NULL);
	if (!jb->err) {
		jb->data[0] = '\0';
	}
}

static void jb_reserve(struct jbuf *jb, size_t extra)
{
	if (jb->err) {
		return;
	}
	if (jb->len + extra + 1 <= jb->cap) {
		return;
	}
	size_t ncap = jb->cap * 2;
	while (ncap < jb->len + extra + 1) {
		ncap *= 2;
	}
	char *p = realloc(jb->data, ncap);
	if (p == NULL) {
		jb->err = 1;
		return;
	}
	jb->data = p;
	jb->cap = ncap;
}

static void jb_puts(struct jbuf *jb, const char *s)
{
	size_t n = strlen(s);
	jb_reserve(jb, n);
	if (jb->err) {
		return;
	}
	memcpy(jb->data + jb->len, s, n);
	jb->len += n;
	jb->data[jb->len] = '\0';
}

static void jb_printf(struct jbuf *jb, const char *fmt, ...)
{
	va_list ap, ap2;
	int n;

	va_start(ap, fmt);
	va_copy(ap2, ap);
	n = vsnprintf(NULL, 0, fmt, ap);
	va_end(ap);
	if (n < 0) {
		va_end(ap2);
		return;
	}
	jb_reserve(jb, (size_t)n);
	if (!jb->err) {
		vsnprintf(jb->data + jb->len, (size_t)n + 1, fmt, ap2);
		jb->len += (size_t)n;
	}
	va_end(ap2);
}

static void jb_str(struct jbuf *jb, const char *s)
{
	const unsigned char *p = (const unsigned char *)s;

	if (s == NULL) {
		jb_puts(jb, "null");
		return;
	}
	jb_puts(jb, "\"");
	while (*p) {
		unsigned char c = *p++;
		switch (c) {
		case '"':  jb_puts(jb, "\\\""); break;
		case '\\': jb_puts(jb, "\\\\"); break;
		case '\b': jb_puts(jb, "\\b"); break;
		case '\f': jb_puts(jb, "\\f"); break;
		case '\n': jb_puts(jb, "\\n"); break;
		case '\r': jb_puts(jb, "\\r"); break;
		case '\t': jb_puts(jb, "\\t"); break;
		default:
			if (c < 0x20) {
				jb_printf(jb, "\\u%04x", c);
			} else {
				jb_reserve(jb, 1);
				if (!jb->err) {
					jb->data[jb->len++] = (char)c;
					jb->data[jb->len] = '\0';
				}
			}
		}
	}
	jb_puts(jb, "\"");
}

static const char *state_str(enum rp_stream_state st)
{
	switch (st) {
	case STREAM_IDLE:         return "idle";
	case STREAM_CONNECTING:   return "connecting";
	case STREAM_PLAYING:      return "playing";
	case STREAM_RECONNECTING: return "reconnecting";
	case STREAM_UNAVAILABLE:  return "unavailable";
	}
	return "idle";
}

static void append_stream_json(struct jbuf *jb, const struct rp_daemon *d,
			       const struct rp_stream *s)
{
	enum rp_stream_state st;
	char source[16], source_label[128], ctype[64], icy_name[128], icy_genre[128];
	char title[RADIOPROXY_TITLE_MAX];
	int bitrate, fb_info, fb_on_air;
	time_t title_updated, fb_last_probe;
	double fb_level_db;
	uint64_t bytes_in;
	uint32_t reconnects;

	pthread_mutex_lock((pthread_mutex_t *)&s->meta_lock);
	st = s->state;
	snprintf(source, sizeof(source), "%s", s->source[0] ? s->source : "primary");
	snprintf(source_label, sizeof(source_label), "%s", s->source_label);
	snprintf(ctype, sizeof(ctype), "%s", s->content_type[0] ? s->content_type : "audio/mpeg");
	snprintf(icy_name, sizeof(icy_name), "%s", s->icy_name);
	snprintf(icy_genre, sizeof(icy_genre), "%s", s->icy_genre);
	snprintf(title, sizeof(title), "%s", s->title);
	bitrate = s->bitrate;
	title_updated = s->title_updated;
	bytes_in = s->bytes_in;
	reconnects = s->reconnects;
	fb_info = s->fb_active_info || (s->cfg.fallback_url[0] != '\0');
	fb_last_probe = s->fb_last_probe;
	fb_level_db = s->fb_level_db;
	fb_on_air = s->fb_on_air;
	pthread_mutex_unlock((pthread_mutex_t *)&s->meta_lock);

	jb_puts(jb, "{");
	jb_puts(jb, "\"id\":"); jb_str(jb, s->cfg.id);
	jb_puts(jb, ",\"tab\":"); jb_str(jb, s->cfg.tab);
	jb_puts(jb, ",\"name\":"); jb_str(jb, s->cfg.name);
	jb_printf(jb, ",\"order\":%d", s->cfg.order);
	if (s->cfg.banner[0] != '\0' || s->parent_has_banner) {
		char bpath[128];
		snprintf(bpath, sizeof(bpath), "/banner/%s", s->cfg.id);
		jb_puts(jb, ",\"banner\":"); jb_str(jb, bpath);
	}
	jb_puts(jb, ",\"state\":"); jb_str(jb, state_str(st));
	jb_puts(jb, ",\"source\":"); jb_str(jb, source);
	if (source_label[0] != '\0') {
		jb_puts(jb, ",\"source_label\":"); jb_str(jb, source_label);
	}
	jb_printf(jb, ",\"listeners\":%d", s->listener_count);
	jb_puts(jb, ",\"content_type\":"); jb_str(jb, ctype);
	jb_printf(jb, ",\"bitrate\":%d", bitrate);
	jb_puts(jb, ",\"icy_name\":");
	if (icy_name[0]) jb_str(jb, icy_name); else jb_puts(jb, "null");
	jb_puts(jb, ",\"icy_genre\":");
	if (icy_genre[0]) jb_str(jb, icy_genre); else jb_puts(jb, "null");
	jb_puts(jb, ",\"title\":");
	if (title[0]) jb_str(jb, title); else jb_puts(jb, "null");
	jb_printf(jb, ",\"title_updated\":%lld", (long long)title_updated);
	if (fb_info) {
		jb_puts(jb, ",\"fallback\":{");
		jb_puts(jb, "\"mode\":");
		jb_str(jb, s->cfg.fallback_mode[0] ? s->cfg.fallback_mode : "error");
		jb_printf(jb, ",\"last_probe\":%lld", (long long)fb_last_probe);
		jb_printf(jb, ",\"level_db\":%.1f", fb_level_db);
		jb_printf(jb, ",\"on_air\":%s", fb_on_air ? "true" : "false");
		jb_puts(jb, "}");
	}
	jb_printf(jb, ",\"bytes_in\":%llu", (unsigned long long)bytes_in);
	jb_printf(jb, ",\"reconnects\":%u", reconnects);
	if (d->cfg.status_show_urls) {
		jb_puts(jb, ",\"url\":"); jb_str(jb, s->cfg.url);
	}
	jb_puts(jb, "}");
}

char *rp_status_build_all(const struct rp_daemon *d, size_t *out_len)
{
	struct jbuf jb;
	time_t now = time(NULL);
	long uptime = (d->started_at > 0 && now >= d->started_at) ? (long)(now - d->started_at) : 0;
	const char *role = d->cfg.parent[0] ? "cpe" : "portal";
	int i;

	jb_init(&jb);
	jb_puts(&jb, "{\"radioproxy\":{");
	jb_puts(&jb, "\"version\":"); jb_str(&jb, RADIOPROXY_VERSION);
	jb_puts(&jb, ",\"package_version\":"); jb_str(&jb, RADIOPROXY_PACKAGE_VERSION);
	jb_puts(&jb, ",\"build_commit\":"); jb_str(&jb, RADIOPROXY_BUILD_COMMIT);
	jb_printf(&jb, ",\"uptime\":%ld", uptime);
	jb_puts(&jb, ",\"role\":"); jb_str(&jb, role);
	jb_printf(&jb, ",\"port\":%d", d->cfg.port);
	jb_printf(&jb, ",\"listeners\":%d", d->total_listeners);
	jb_printf(&jb, ",\"max_clients\":%d", d->cfg.max_clients);
	jb_puts(&jb, "}");

	if (d->cfg.parent[0] != '\0') {
		jb_puts(&jb, ",\"parent\":{");
		jb_puts(&jb, "\"url\":"); jb_str(&jb, d->cfg.parent);
		jb_puts(&jb, ",\"state\":");
		jb_str(&jb, d->parent_state[0] ? d->parent_state : "connecting");
		jb_printf(&jb, ",\"mirrored\":%s", d->cfg.parent_mirror ? "true" : "false");
		jb_printf(&jb, ",\"last_sync\":%lld", (long long)d->parent_last_sync);
		jb_puts(&jb, "}");
	}

	jb_puts(&jb, ",\"ui\":{");
	jb_puts(&jb, "\"title\":"); jb_str(&jb, d->cfg.ui_title);
	jb_puts(&jb, ",\"kicker\":");
	if (d->cfg.ui_kicker[0]) jb_str(&jb, d->cfg.ui_kicker); else jb_puts(&jb, "null");
	jb_puts(&jb, ",\"default_stream\":");
	if (d->cfg.ui_default_stream[0]) jb_str(&jb, d->cfg.ui_default_stream); else jb_puts(&jb, "null");
	jb_puts(&jb, ",\"clock_tz\":");
	if (d->cfg.ui_clock_tz[0]) jb_str(&jb, d->cfg.ui_clock_tz); else jb_puts(&jb, "null");
	jb_puts(&jb, ",\"footer\":");
	if (d->cfg.ui_footer[0]) jb_str(&jb, d->cfg.ui_footer); else jb_puts(&jb, "null");
	jb_puts(&jb, "},\"streams\":[");

	for (i = 0; i < d->num_streams; i++) {
		if (i > 0) jb_puts(&jb, ",");
		append_stream_json(&jb, d, &d->streams[i]);
	}
	jb_puts(&jb, "]}\n");

	if (jb.err) {
		free(jb.data);
		if (out_len) *out_len = 0;
		return NULL;
	}
	if (out_len) *out_len = jb.len;
	return jb.data;
}

char *rp_status_build_stream(const struct rp_daemon *d, const struct rp_stream *s,
			     size_t *out_len)
{
	struct jbuf jb;

	jb_init(&jb);
	append_stream_json(&jb, d, s);
	jb_puts(&jb, "\n");
	if (jb.err) {
		free(jb.data);
		if (out_len) *out_len = 0;
		return NULL;
	}
	if (out_len) *out_len = jb.len;
	return jb.data;
}

char *rp_status_build_listeners(const struct rp_daemon *d, size_t *out_len)
{
	struct jbuf jb;
	time_t now = time(NULL);
	int i, first = 1;

	jb_init(&jb);
	jb_puts(&jb, "{\"listeners\":[");
	for (i = 0; i < d->num_streams; i++) {
		const struct rp_client *c;
		for (c = d->streams[i].clients; c != NULL; c = c->next) {
			if (!first) jb_puts(&jb, ",");
			first = 0;
			jb_puts(&jb, "{");
			jb_puts(&jb, "\"stream\":"); jb_str(&jb, d->streams[i].cfg.id);
			jb_puts(&jb, ",\"client\":"); jb_str(&jb, c->addr);
			jb_printf(&jb, ",\"duration\":%ld",
				  (long)(now >= c->connected_at ? now - c->connected_at : 0));
			jb_printf(&jb, ",\"bytes_sent\":%llu",
				  (unsigned long long)c->bytes_sent);
			jb_puts(&jb, "}");
		}
	}
	jb_puts(&jb, "]}\n");
	if (jb.err) {
		free(jb.data);
		if (out_len) *out_len = 0;
		return NULL;
	}
	if (out_len) *out_len = jb.len;
	return jb.data;
}
