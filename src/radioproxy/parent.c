/*
 * radioproxy cascading CPE parent /status parser and stream mirroring
 * Copyright (C) 2026 Rob White <rob@blue-wave.net>
 * SPDX-License-Identifier: GPL-2.0-only
 */
#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "radioproxy.h"

/* ---------- Minimal zero-dependency JSON scanner for /status ---------- */

static const char *skip_ws(const char *p)
{
	while (*p && isspace((unsigned char)*p)) p++;
	return p;
}

static const char *parse_string(const char *p, char *out, size_t cap)
{
	size_t o = 0;

	p = skip_ws(p);
	if (*p != '"') return NULL;
	p++;
	while (*p && *p != '"') {
		char c = *p++;
		if (c == '\\' && *p) {
			char e = *p++;
			switch (e) {
			case '"':  c = '"'; break;
			case '\\': c = '\\'; break;
			case '/':  c = '/'; break;
			case 'b':  c = '\b'; break;
			case 'f':  c = '\f'; break;
			case 'n':  c = '\n'; break;
			case 'r':  c = '\r'; break;
			case 't':  c = '\t'; break;
			case 'u':
				/* Skip 4 hex digits; emit '?' for non-ASCII escapes */
				for (int i = 0; i < 4 && *p; i++) p++;
				c = '?';
				break;
			default: c = e; break;
			}
		}
		if (out != NULL && o + 1 < cap) {
			out[o++] = c;
		}
	}
	if (out != NULL && cap > 0) {
		out[o] = '\0';
	}
	if (*p == '"') p++;
	return p;
}

static const char *skip_value(const char *p);

static const char *skip_container(const char *p, char open_ch, char close_ch)
{
	int depth = 0;

	p = skip_ws(p);
	if (*p != open_ch) return p;
	while (*p) {
		if (*p == '"') {
			p = parse_string(p, NULL, 0);
			if (p == NULL) return NULL;
			continue;
		}
		if (*p == open_ch) depth++;
		else if (*p == close_ch) {
			depth--;
			if (depth == 0) return p + 1;
		}
		p++;
	}
	return p;
}

static const char *skip_value(const char *p)
{
	p = skip_ws(p);
	if (*p == '"') return parse_string(p, NULL, 0);
	if (*p == '{') return skip_container(p, '{', '}');
	if (*p == '[') return skip_container(p, '[', ']');
	while (*p && *p != ',' && *p != '}' && *p != ']' && !isspace((unsigned char)*p)) {
		p++;
	}
	return p;
}

static const char *parse_number_double(const char *p, double *out)
{
	char *end = NULL;
	p = skip_ws(p);
	*out = strtod(p, &end);
	return end ? end : p;
}

static const char *parse_fallback_obj(const char *p, struct rp_parent_stream *ps)
{
	p = skip_ws(p);
	if (*p != '{') return skip_value(p);
	p++;
	ps->has_fallback = 1;
	while (*p) {
		char key[64];
		p = skip_ws(p);
		if (*p == '}') return p + 1;
		if (*p == ',') { p++; continue; }
		p = parse_string(p, key, sizeof(key));
		if (p == NULL) return NULL;
		p = skip_ws(p);
		if (*p != ':') return NULL;
		p = skip_ws(p + 1);
		if (strcmp(key, "mode") == 0 && *p == '"') {
			p = parse_string(p, ps->fb_mode, sizeof(ps->fb_mode));
		} else if (strcmp(key, "last_probe") == 0) {
			double v = 0;
			p = parse_number_double(p, &v);
			ps->fb_last_probe = (time_t)v;
		} else if (strcmp(key, "level_db") == 0) {
			p = parse_number_double(p, &ps->fb_level_db);
		} else if (strcmp(key, "on_air") == 0) {
			ps->fb_on_air = (strncmp(p, "true", 4) == 0);
			p = skip_value(p);
		} else {
			p = skip_value(p);
		}
		if (p == NULL) return NULL;
	}
	return p;
}

static const char *parse_stream_obj(const char *p, struct rp_parent_stream *ps)
{
	memset(ps, 0, sizeof(*ps));
	ps->fb_on_air = 1;
	ps->fb_level_db = -96.0;

	p = skip_ws(p);
	if (*p != '{') return skip_value(p);
	p++;
	while (*p) {
		char key[64];
		p = skip_ws(p);
		if (*p == '}') return p + 1;
		if (*p == ',') { p++; continue; }
		p = parse_string(p, key, sizeof(key));
		if (p == NULL) return NULL;
		p = skip_ws(p);
		if (*p != ':') return NULL;
		p = skip_ws(p + 1);

		if (strcmp(key, "id") == 0 && *p == '"') {
			p = parse_string(p, ps->id, sizeof(ps->id));
		} else if (strcmp(key, "tab") == 0 && *p == '"') {
			p = parse_string(p, ps->tab, sizeof(ps->tab));
		} else if (strcmp(key, "name") == 0 && *p == '"') {
			p = parse_string(p, ps->name, sizeof(ps->name));
		} else if (strcmp(key, "order") == 0) {
			double v = 0;
			p = parse_number_double(p, &v);
			ps->order = (int)v;
		} else if (strcmp(key, "banner") == 0 && *p == '"') {
			ps->has_banner = 1;
			p = skip_value(p);
		} else if (strcmp(key, "source") == 0 && *p == '"') {
			p = parse_string(p, ps->source, sizeof(ps->source));
		} else if (strcmp(key, "source_label") == 0 && *p == '"') {
			p = parse_string(p, ps->source_label, sizeof(ps->source_label));
		} else if (strcmp(key, "content_type") == 0 && *p == '"') {
			p = parse_string(p, ps->content_type, sizeof(ps->content_type));
		} else if (strcmp(key, "bitrate") == 0) {
			double v = 0;
			p = parse_number_double(p, &v);
			ps->bitrate = (int)v;
		} else if (strcmp(key, "icy_name") == 0 && *p == '"') {
			p = parse_string(p, ps->icy_name, sizeof(ps->icy_name));
		} else if (strcmp(key, "icy_genre") == 0 && *p == '"') {
			p = parse_string(p, ps->icy_genre, sizeof(ps->icy_genre));
		} else if (strcmp(key, "title") == 0 && *p == '"') {
			p = parse_string(p, ps->title, sizeof(ps->title));
		} else if (strcmp(key, "title_updated") == 0) {
			double v = 0;
			p = parse_number_double(p, &v);
			ps->title_updated = (time_t)v;
		} else if (strcmp(key, "fallback") == 0 && *p == '{') {
			p = parse_fallback_obj(p, ps);
		} else {
			p = skip_value(p);
		}
		if (p == NULL) return NULL;
	}
	return p;
}

int rp_parent_parse_status(const char *json, struct rp_parent_stream *out, int max_out)
{
	const char *p = skip_ws(json);
	int count = 0;

	if (p == NULL || *p != '{') {
		return -1;
	}
	p++;
	while (*p) {
		char key[64];
		p = skip_ws(p);
		if (*p == '}') break;
		if (*p == ',') { p++; continue; }
		p = parse_string(p, key, sizeof(key));
		if (p == NULL) return -1;
		p = skip_ws(p);
		if (*p != ':') return -1;
		p = skip_ws(p + 1);

		if (strcmp(key, "streams") == 0 && *p == '[') {
			p++;
			while (*p) {
				p = skip_ws(p);
				if (*p == ']') { p++; break; }
				if (*p == ',') { p++; continue; }
				if (*p == '{' && count < max_out) {
					p = parse_stream_obj(p, &out[count]);
					if (p == NULL) return -1;
					if (out[count].id[0] != '\0') {
						count++;
					}
				} else {
					p = skip_value(p);
					if (p == NULL) return -1;
				}
			}
		} else {
			p = skip_value(p);
			if (p == NULL) return -1;
		}
	}
	return count;
}

static int valid_mirrored_id(const char *id)
{
	if (id == NULL || id[0] == '\0' || strlen(id) >= RADIOPROXY_ID_MAX) {
		return 0;
	}
	for (size_t i = 0; id[i] != '\0'; i++) {
		char c = id[i];
		if (!((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') ||
		      c == '-' || c == '_')) {
			return 0;
		}
	}
	return 1;
}

void rp_parent_apply_status(struct rp_daemon *d, const char *json, int ok)
{
	struct rp_parent_stream parsed[RADIOPROXY_MAX_STREAMS];
	int n, i;

	if (!ok || json == NULL) {
		snprintf(d->parent_state, sizeof(d->parent_state), "unreachable");
		return;
	}

	n = rp_parent_parse_status(json, parsed, RADIOPROXY_MAX_STREAMS);
	if (n < 0) {
		snprintf(d->parent_state, sizeof(d->parent_state), "unreachable");
		return;
	}

	snprintf(d->parent_state, sizeof(d->parent_state), "ok");
	d->parent_last_sync = time(NULL);

	for (i = 0; i < n; i++) {
		struct rp_parent_stream *ps = &parsed[i];
		struct rp_stream *s = NULL;
		int j;

		if (!valid_mirrored_id(ps->id)) {
			continue;
		}
		for (j = 0; j < d->num_streams; j++) {
			if (strcmp(d->streams[j].cfg.id, ps->id) == 0) {
				s = &d->streams[j];
				break;
			}
		}
		if (s == NULL && d->cfg.parent_mirror && d->num_streams < RADIOPROXY_MAX_STREAMS) {
			s = &d->streams[d->num_streams++];
			memset(s, 0, sizeof(*s));
			pthread_mutex_init(&s->meta_lock, NULL);
			pthread_mutex_init(&s->ring.lock, NULL);
			snprintf(s->cfg.id, sizeof(s->cfg.id), "%s", ps->id);
			s->cfg.enabled = 1;
			snprintf(s->cfg.name, sizeof(s->cfg.name), "%s",
				 ps->name[0] ? ps->name : ps->id);
			snprintf(s->cfg.tab, sizeof(s->cfg.tab), "%.63s",
				 ps->tab[0] ? ps->tab : s->cfg.name);
			s->cfg.order = ps->order > 0 ? ps->order : d->num_streams * 10;
			s->mirrored = 1;
			s->parent_has_banner = ps->has_banner;
			s->state = STREAM_IDLE;
			snprintf(s->source, sizeof(s->source), "parent");
			snprintf(s->content_type, sizeof(s->content_type), "%s",
				 ps->content_type[0] ? ps->content_type : "audio/mpeg");
			s->fb_on_air = 1;
			s->fb_level_db = -96.0;
			RP_INFO("mirrored stream '%s' (%s) from parent", s->cfg.id, s->cfg.name);
		}
		if (s == NULL) {
			continue;
		}

		if (ps->has_banner) { s->parent_has_banner = 1; }
		/* Sync live metadata from parent when this stream is using the parent */
		pthread_mutex_lock(&s->meta_lock);
		if (strcmp(s->source, "parent") == 0 || s->state == STREAM_IDLE) {
			if (ps->title[0] != '\0') {
				snprintf(s->title, sizeof(s->title), "%s", ps->title);
				s->title_updated = ps->title_updated;
			} else if (s->state == STREAM_IDLE) {
				s->title[0] = '\0';
				s->title_updated = 0;
			}
			if (ps->icy_name[0] != '\0') {
				snprintf(s->icy_name, sizeof(s->icy_name), "%s", ps->icy_name);
			}
			if (ps->icy_genre[0] != '\0') {
				snprintf(s->icy_genre, sizeof(s->icy_genre), "%s", ps->icy_genre);
			}
			if (ps->bitrate > 0) {
				s->bitrate = ps->bitrate;
			}
			if (ps->content_type[0] != '\0') {
				snprintf(s->content_type, sizeof(s->content_type), "%s", ps->content_type);
			}
			if (ps->source_label[0] != '\0') {
				snprintf(s->source_label, sizeof(s->source_label), "%s", ps->source_label);
			} else {
				s->source_label[0] = '\0';
			}
			if (ps->has_fallback) {
				s->fb_active_info = 1;
				s->fb_last_probe = ps->fb_last_probe;
				s->fb_level_db = ps->fb_level_db;
				s->fb_on_air = ps->fb_on_air;
				if (ps->fb_mode[0] != '\0' && s->cfg.fallback_mode[0] == '\0') {
					snprintf(s->cfg.fallback_mode, sizeof(s->cfg.fallback_mode),
						 "%s", ps->fb_mode);
				}
			}
		}
		pthread_mutex_unlock(&s->meta_lock);
	}
}
