/*
 * radioproxy upstream worker: single thread with libcurl multi handle
 * Handles:
 *   - Primary stream fetching + ICY de-interleave
 *   - Per-stream fallback (error, expect_name mismatch, MP3 silence via minimp3)
 *   - Non-disruptive background primary probing & seamless switch-back
 *   - Cascading CPE parent /status polling, parent stream pulling (X-Radioproxy-Hops),
 *     direct fallback (parent_fallback='direct'), and automatic parent recovery
 * Copyright (C) 2026 Rob White <rob@blue-wave.net>
 * SPDX-License-Identifier: GPL-2.0-only
 */
#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include <curl/curl.h>

#include "radioproxy.h"

enum cmd_type {
	CMD_START = 1,
	CMD_STOP = 2,
	CMD_QUIT = 3
};

struct worker_cmd {
	enum cmd_type type;
	struct rp_stream *stream;
};

enum slot_source {
	SRC_PRIMARY = 0,
	SRC_FALLBACK = 1,
	SRC_PARENT = 2
};

enum easy_kind {
	EASY_MAIN = 1,
	EASY_PROBE = 2,
	EASY_PARENT_STATUS = 3
};

struct easy_tag {
	enum easy_kind kind;
	void *ptr;
};

struct upstream_slot {
	struct rp_stream *stream;

	/* Main audio transfer */
	CURL *easy;
	struct easy_tag main_tag;
	struct curl_slist *headers;
	struct rp_icy icy;
	int active;
	int headers_done;
	int expect_mismatch;
	int want_running;
	enum slot_source cur_src;
	int backoff_sec;
	time_t next_retry;

	/* Live silence monitoring when playing primary in silence mode */
	struct rp_mp3_meter *live_meter;
	int silence_triggered;

	/* Non-disruptive background primary probe while on fallback */
	CURL *probe_easy;
	struct easy_tag probe_tag;
	struct curl_slist *probe_headers;
	struct rp_icy probe_icy;
	struct rp_mp3_meter *probe_meter;
	int probe_active;
	int probe_expect_mismatch;
	int probe_got_audio;
	int probe_done_early;
	int probe_passed;
	double probe_level_db;
	time_t probe_started_at;
	time_t next_probe;
};

/* Parent /status polling transfer */
struct parent_poll_ctx {
	CURL *easy;
	struct easy_tag tag;
	int active;
	time_t next_poll;
	char *buf;
	size_t len;
	size_t cap;
};

static pthread_t worker_tid;
static int worker_started;
static int cmd_pipe[2] = { -1, -1 };
static CURLM *multi_handle;
static struct upstream_slot slots[RADIOPROXY_MAX_STREAMS];
static struct parent_poll_ctx parent_poll;

static void wake_main_thread(void)
{
	uint64_t one = 1;
	ssize_t r;

	if (rp.wakeup_fd >= 0) {
		r = write(rp.wakeup_fd, &one, sizeof(one));
		(void)r;
	}
}

void rp_parent_poll_inbox(void)
{
	char *json = NULL;
	int ready = 0;
	int ok = 0;

	pthread_mutex_lock(&rp.parent_inbox_lock);
	if (rp.parent_inbox_ready) {
		ready = 1;
		ok = rp.parent_inbox_ok;
		json = rp.parent_inbox_json;
		rp.parent_inbox_json = NULL;
		rp.parent_inbox_ready = 0;
	}
	pthread_mutex_unlock(&rp.parent_inbox_lock);

	if (ready) {
		rp_parent_apply_status(&rp, json, ok);
		free(json);
	}
}

static int is_silence_mode(const struct rp_stream *s)
{
	return s->cfg.fallback_url[0] != '\0' &&
	       strcmp(s->cfg.fallback_mode, "silence") == 0;
}

static int has_fallback(const struct rp_stream *s)
{
	return s->cfg.fallback_url[0] != '\0';
}

static int has_parent(void)
{
	return rp.cfg.parent[0] != '\0';
}

static int can_direct_fallback(const struct rp_stream *s)
{
	return has_parent() &&
	       strcmp(rp.cfg.parent_fallback, "direct") == 0 &&
	       s->cfg.url[0] != '\0';
}

static struct upstream_slot *find_slot(struct rp_stream *s)
{
	int i;
	for (i = 0; i < RADIOPROXY_MAX_STREAMS; i++) {
		if (slots[i].stream == s) {
			return &slots[i];
		}
	}
	for (i = 0; i < RADIOPROXY_MAX_STREAMS; i++) {
		if (slots[i].stream == NULL) {
			slots[i].stream = s;
			slots[i].main_tag.kind = EASY_MAIN;
			slots[i].main_tag.ptr = &slots[i];
			slots[i].probe_tag.kind = EASY_PROBE;
			slots[i].probe_tag.ptr = &slots[i];
			return &slots[i];
		}
	}
	return NULL;
}

static void trim_crlf(char *s)
{
	size_t n = strlen(s);
	while (n > 0 && (s[n - 1] == '\r' || s[n - 1] == '\n' ||
			 s[n - 1] == ' ' || s[n - 1] == '\t')) {
		s[--n] = '\0';
	}
}

/* ---------- Main transfer callbacks ---------- */

static void on_icy_audio(const uint8_t *data, size_t len, void *ctx)
{
	struct upstream_slot *slot = ctx;
	struct rp_stream *s = slot->stream;

	rp_ring_write(&s->ring, data, len);

	pthread_mutex_lock(&s->meta_lock);
	s->bytes_in += len;
	if (s->state != STREAM_PLAYING) {
		s->state = STREAM_PLAYING;
	}
	pthread_mutex_unlock(&s->meta_lock);

	/* Live silence monitoring when playing primary in silence mode */
	if (slot->cur_src == SRC_PRIMARY && is_silence_mode(s) && slot->live_meter != NULL) {
		rp_mp3_meter_feed(slot->live_meter, data, len);
		int target_ms = (s->cfg.probe_seconds > 0 ? s->cfg.probe_seconds : 4) * 1000;
		if (rp_mp3_meter_duration_ms(slot->live_meter) >= target_ms) {
			double db = rp_mp3_meter_peak_db(slot->live_meter);
			double thresh = (double)s->cfg.silence_threshold;
			pthread_mutex_lock(&s->meta_lock);
			s->fb_active_info = 1;
			s->fb_last_probe = time(NULL);
			s->fb_level_db = db;
			s->fb_on_air = (db >= thresh) ? 1 : 0;
			pthread_mutex_unlock(&s->meta_lock);

			if (db < thresh) {
				RP_NOTICE("stream %s primary silent (%.1f dB < %d dB), switching to fallback",
					  s->cfg.id, db, s->cfg.silence_threshold);
				slot->silence_triggered = 1;
			}
			rp_mp3_meter_reset_window(slot->live_meter);
		}
	}

	wake_main_thread();
}

static void on_icy_title(const char *title, const char *url, void *ctx)
{
	struct upstream_slot *slot = ctx;
	struct rp_stream *s = slot->stream;

	(void)url;
	pthread_mutex_lock(&s->meta_lock);
	if (strcmp(s->title, title) != 0) {
		snprintf(s->title, sizeof(s->title), "%s", title);
		s->title_updated = time(NULL);
		RP_INFO("stream %s title: %s", s->cfg.id, title);
	}
	pthread_mutex_unlock(&s->meta_lock);
}

static size_t header_cb(char *buffer, size_t size, size_t nitems, void *userdata)
{
	struct upstream_slot *slot = userdata;
	struct rp_stream *s = slot->stream;
	size_t total = size * nitems;
	char line[512];
	size_t copy = total < sizeof(line) - 1 ? total : sizeof(line) - 1;

	memcpy(line, buffer, copy);
	line[copy] = '\0';
	trim_crlf(line);

	if (line[0] == '\0') {
		slot->headers_done = 1;
		return total;
	}

	char *colon = strchr(line, ':');
	if (colon == NULL) {
		return total;
	}
	*colon = '\0';
	char *val = colon + 1;
	while (*val == ' ' || *val == '\t') {
		val++;
	}

	if (strcasecmp(line, "icy-metaint") == 0) {
		long mi = strtol(val, NULL, 10);
		if (mi > 0 && mi < 1048576) {
			rp_icy_init(&slot->icy, (size_t)mi, on_icy_audio, on_icy_title, slot);
			RP_DEBUG("stream %s icy-metaint=%ld", s->cfg.id, mi);
		}
	} else if (strcasecmp(line, "content-type") == 0) {
		char *semi = strchr(val, ';');
		if (semi) *semi = '\0';
		trim_crlf(val);
		pthread_mutex_lock(&s->meta_lock);
		snprintf(s->content_type, sizeof(s->content_type), "%s", val);
		pthread_mutex_unlock(&s->meta_lock);
	} else if (strcasecmp(line, "icy-name") == 0) {
		if (slot->cur_src == SRC_PRIMARY && s->cfg.expect_name[0] != '\0' &&
		    strcasecmp(val, s->cfg.expect_name) != 0) {
			RP_NOTICE("stream %s icy-name mismatch (got '%s', expected '%s')",
				  s->cfg.id, val, s->cfg.expect_name);
			slot->expect_mismatch = 1;
			return 0; /* abort transfer so we switch to fallback */
		}
		pthread_mutex_lock(&s->meta_lock);
		snprintf(s->icy_name, sizeof(s->icy_name), "%s", val);
		pthread_mutex_unlock(&s->meta_lock);
	} else if (strcasecmp(line, "icy-genre") == 0) {
		pthread_mutex_lock(&s->meta_lock);
		snprintf(s->icy_genre, sizeof(s->icy_genre), "%s", val);
		pthread_mutex_unlock(&s->meta_lock);
	} else if (strcasecmp(line, "icy-br") == 0) {
		int br = atoi(val);
		if (br > 0) {
			pthread_mutex_lock(&s->meta_lock);
			s->bitrate = br;
			pthread_mutex_unlock(&s->meta_lock);
		}
	}

	return total;
}

static size_t write_cb(char *ptr, size_t size, size_t nmemb, void *userdata)
{
	struct upstream_slot *slot = userdata;
	size_t total = size * nmemb;

	if (!slot->want_running || slot->expect_mismatch) {
		return 0;
	}
	rp_icy_feed(&slot->icy, (const uint8_t *)ptr, total);
	if (slot->silence_triggered) {
		return 0; /* abort primary transfer so worker switches to fallback */
	}
	return total;
}

/* ---------- Background primary probe callbacks ---------- */

static void on_probe_audio(const uint8_t *data, size_t len, void *ctx)
{
	struct upstream_slot *slot = ctx;
	struct rp_stream *s = slot->stream;

	slot->probe_got_audio = 1;
	if (!is_silence_mode(s)) {
		/* In error mode, receiving audio with no expect_name mismatch means primary is live */
		slot->probe_passed = 1;
		slot->probe_done_early = 1;
		return;
	}
	if (slot->probe_meter != NULL) {
		rp_mp3_meter_feed(slot->probe_meter, data, len);
		int target_ms = (s->cfg.probe_seconds > 0 ? s->cfg.probe_seconds : 4) * 1000;
		if (rp_mp3_meter_duration_ms(slot->probe_meter) >= target_ms) {
			slot->probe_level_db = rp_mp3_meter_peak_db(slot->probe_meter);
			slot->probe_passed = (slot->probe_level_db >= (double)s->cfg.silence_threshold);
			slot->probe_done_early = 1;
		}
	}
}

static size_t probe_header_cb(char *buffer, size_t size, size_t nitems, void *userdata)
{
	struct upstream_slot *slot = userdata;
	struct rp_stream *s = slot->stream;
	size_t total = size * nitems;
	char line[512];
	size_t copy = total < sizeof(line) - 1 ? total : sizeof(line) - 1;

	memcpy(line, buffer, copy);
	line[copy] = '\0';
	trim_crlf(line);

	char *colon = strchr(line, ':');
	if (colon == NULL) {
		return total;
	}
	*colon = '\0';
	char *val = colon + 1;
	while (*val == ' ' || *val == '\t') val++;

	if (strcasecmp(line, "icy-metaint") == 0) {
		long mi = strtol(val, NULL, 10);
		if (mi > 0 && mi < 1048576) {
			rp_icy_init(&slot->probe_icy, (size_t)mi, on_probe_audio, NULL, slot);
		}
	} else if (strcasecmp(line, "icy-name") == 0) {
		if (s->cfg.expect_name[0] != '\0' &&
		    strcasecmp(val, s->cfg.expect_name) != 0) {
			slot->probe_expect_mismatch = 1;
			return 0;
		}
	}
	return total;
}

static size_t probe_write_cb(char *ptr, size_t size, size_t nmemb, void *userdata)
{
	struct upstream_slot *slot = userdata;
	size_t total = size * nmemb;

	if (!slot->want_running || slot->probe_expect_mismatch || slot->probe_done_early) {
		return 0;
	}
	rp_icy_feed(&slot->probe_icy, (const uint8_t *)ptr, total);
	if (slot->probe_done_early) {
		return 0;
	}
	return total;
}

static void detach_probe(struct upstream_slot *slot)
{
	if (slot->probe_easy != NULL) {
		curl_multi_remove_handle(multi_handle, slot->probe_easy);
		curl_easy_cleanup(slot->probe_easy);
		slot->probe_easy = NULL;
	}
	if (slot->probe_headers != NULL) {
		curl_slist_free_all(slot->probe_headers);
		slot->probe_headers = NULL;
	}
	if (slot->probe_meter != NULL) {
		rp_mp3_meter_destroy(slot->probe_meter);
		slot->probe_meter = NULL;
	}
	slot->probe_active = 0;
}

static void start_probe(struct upstream_slot *slot)
{
	struct rp_stream *s = slot->stream;
	char ua[64];

	detach_probe(slot);
	if (s->cfg.url[0] == '\0') {
		return;
	}

	slot->probe_easy = curl_easy_init();
	if (slot->probe_easy == NULL) {
		return;
	}

	rp_icy_init(&slot->probe_icy, 0, on_probe_audio, NULL, slot);
	if (is_silence_mode(s)) {
		slot->probe_meter = rp_mp3_meter_create();
	}
	slot->probe_expect_mismatch = 0;
	slot->probe_got_audio = 0;
	slot->probe_done_early = 0;
	slot->probe_passed = 0;
	slot->probe_level_db = -96.0;
	slot->probe_started_at = time(NULL);

	snprintf(ua, sizeof(ua), "radioproxy/%s", RADIOPROXY_VERSION);
	slot->probe_headers = curl_slist_append(NULL, "Icy-MetaData: 1");

	long timeout_sec = (s->cfg.probe_seconds > 0 ? s->cfg.probe_seconds : 4) + 4;
	curl_easy_setopt(slot->probe_easy, CURLOPT_URL, s->cfg.url);
	curl_easy_setopt(slot->probe_easy, CURLOPT_HTTPHEADER, slot->probe_headers);
	curl_easy_setopt(slot->probe_easy, CURLOPT_USERAGENT, ua);
	curl_easy_setopt(slot->probe_easy, CURLOPT_FOLLOWLOCATION, 1L);
	curl_easy_setopt(slot->probe_easy, CURLOPT_MAXREDIRS, 5L);
	curl_easy_setopt(slot->probe_easy, CURLOPT_HTTP_VERSION, CURL_HTTP_VERSION_1_1);
	curl_easy_setopt(slot->probe_easy, CURLOPT_CONNECTTIMEOUT, (long)rp.cfg.connect_timeout);
	curl_easy_setopt(slot->probe_easy, CURLOPT_TIMEOUT, timeout_sec);
	curl_easy_setopt(slot->probe_easy, CURLOPT_NOSIGNAL, 1L);
	curl_easy_setopt(slot->probe_easy, CURLOPT_FAILONERROR, 1L);
	curl_easy_setopt(slot->probe_easy, CURLOPT_SSL_VERIFYPEER, rp.cfg.tls_verify ? 1L : 0L);
	curl_easy_setopt(slot->probe_easy, CURLOPT_SSL_VERIFYHOST, rp.cfg.tls_verify ? 2L : 0L);
	curl_easy_setopt(slot->probe_easy, CURLOPT_HEADERFUNCTION, probe_header_cb);
	curl_easy_setopt(slot->probe_easy, CURLOPT_HEADERDATA, slot);
	curl_easy_setopt(slot->probe_easy, CURLOPT_WRITEFUNCTION, probe_write_cb);
	curl_easy_setopt(slot->probe_easy, CURLOPT_WRITEDATA, slot);
	curl_easy_setopt(slot->probe_easy, CURLOPT_PRIVATE, &slot->probe_tag);

	if (curl_multi_add_handle(multi_handle, slot->probe_easy) != CURLM_OK) {
		detach_probe(slot);
		return;
	}
	slot->probe_active = 1;
	RP_DEBUG("stream %s probing primary %s", s->cfg.id, s->cfg.url);
}

/* ---------- Parent /status polling callbacks ---------- */

static size_t parent_write_cb(char *ptr, size_t size, size_t nmemb, void *userdata)
{
	struct parent_poll_ctx *pc = userdata;
	size_t total = size * nmemb;

	if (pc->len + total + 1 > 262144) {
		return 0; /* cap at 256 KiB */
	}
	if (pc->len + total + 1 > pc->cap) {
		size_t ncap = pc->cap ? pc->cap * 2 : 4096;
		while (ncap < pc->len + total + 1) ncap *= 2;
		char *p = realloc(pc->buf, ncap);
		if (p == NULL) return 0;
		pc->buf = p;
		pc->cap = ncap;
	}
	memcpy(pc->buf + pc->len, ptr, total);
	pc->len += total;
	pc->buf[pc->len] = '\0';
	return total;
}

static void detach_parent_poll(void)
{
	if (parent_poll.easy != NULL) {
		curl_multi_remove_handle(multi_handle, parent_poll.easy);
		curl_easy_cleanup(parent_poll.easy);
		parent_poll.easy = NULL;
	}
	free(parent_poll.buf);
	parent_poll.buf = NULL;
	parent_poll.len = 0;
	parent_poll.cap = 0;
	parent_poll.active = 0;
}

static void start_parent_poll(void)
{
	char url[320];
	char ua[64];

	if (!has_parent() || parent_poll.active) {
		return;
	}
	parent_poll.easy = curl_easy_init();
	if (parent_poll.easy == NULL) {
		return;
	}
	parent_poll.tag.kind = EASY_PARENT_STATUS;
	parent_poll.tag.ptr = &parent_poll;
	parent_poll.len = 0;

	snprintf(url, sizeof(url), "%s/status", rp.cfg.parent);
	snprintf(ua, sizeof(ua), "radioproxy/%s", RADIOPROXY_VERSION);

	curl_easy_setopt(parent_poll.easy, CURLOPT_URL, url);
	curl_easy_setopt(parent_poll.easy, CURLOPT_USERAGENT, ua);
	curl_easy_setopt(parent_poll.easy, CURLOPT_FOLLOWLOCATION, 1L);
	curl_easy_setopt(parent_poll.easy, CURLOPT_MAXREDIRS, 3L);
	curl_easy_setopt(parent_poll.easy, CURLOPT_CONNECTTIMEOUT, 5L);
	curl_easy_setopt(parent_poll.easy, CURLOPT_TIMEOUT, 10L);
	curl_easy_setopt(parent_poll.easy, CURLOPT_NOSIGNAL, 1L);
	curl_easy_setopt(parent_poll.easy, CURLOPT_FAILONERROR, 1L);
	curl_easy_setopt(parent_poll.easy, CURLOPT_SSL_VERIFYPEER, rp.cfg.tls_verify ? 1L : 0L);
	curl_easy_setopt(parent_poll.easy, CURLOPT_SSL_VERIFYHOST, rp.cfg.tls_verify ? 2L : 0L);
	curl_easy_setopt(parent_poll.easy, CURLOPT_WRITEFUNCTION, parent_write_cb);
	curl_easy_setopt(parent_poll.easy, CURLOPT_WRITEDATA, &parent_poll);
	curl_easy_setopt(parent_poll.easy, CURLOPT_PRIVATE, &parent_poll.tag);

	if (curl_multi_add_handle(multi_handle, parent_poll.easy) != CURLM_OK) {
		detach_parent_poll();
		return;
	}
	parent_poll.active = 1;
}

/* ---------- Main transfer start / stop ---------- */

static void detach_easy(struct upstream_slot *slot)
{
	if (slot->easy != NULL) {
		curl_multi_remove_handle(multi_handle, slot->easy);
		curl_easy_cleanup(slot->easy);
		slot->easy = NULL;
	}
	if (slot->headers != NULL) {
		curl_slist_free_all(slot->headers);
		slot->headers = NULL;
	}
	if (slot->live_meter != NULL) {
		rp_mp3_meter_destroy(slot->live_meter);
		slot->live_meter = NULL;
	}
	slot->active = 0;
}

static int start_transfer(struct upstream_slot *slot, enum slot_source src)
{
	struct rp_stream *s = slot->stream;
	char url[640];
	char ua[64];

	detach_easy(slot);
	slot->cur_src = src;
	slot->expect_mismatch = 0;
	slot->silence_triggered = 0;
	slot->headers_done = 0;

	if (src == SRC_PARENT) {
		snprintf(url, sizeof(url), "%s/stream/%s", rp.cfg.parent, s->cfg.id);
	} else if (src == SRC_FALLBACK) {
		snprintf(url, sizeof(url), "%s", s->cfg.fallback_url);
	} else {
		snprintf(url, sizeof(url), "%s", s->cfg.url);
	}

	if (url[0] == '\0') {
		RP_ERR("stream %s has no upstream URL for source %d", s->cfg.id, (int)src);
		return -1;
	}

	slot->easy = curl_easy_init();
	if (slot->easy == NULL) {
		return -1;
	}

	rp_icy_init(&slot->icy, 0, on_icy_audio, on_icy_title, slot);
	if (src == SRC_PRIMARY && is_silence_mode(s)) {
		slot->live_meter = rp_mp3_meter_create();
	}

	snprintf(ua, sizeof(ua), "radioproxy/%s", RADIOPROXY_VERSION);
	slot->headers = curl_slist_append(NULL, "Icy-MetaData: 1");
	if (src == SRC_PARENT) {
		char hops_hdr[64];
		int hops = s->upstream_hops > 0 ? s->upstream_hops : 1;
		snprintf(hops_hdr, sizeof(hops_hdr), "X-Radioproxy-Hops: %d", hops);
		slot->headers = curl_slist_append(slot->headers, hops_hdr);
	}

	curl_easy_setopt(slot->easy, CURLOPT_URL, url);
	curl_easy_setopt(slot->easy, CURLOPT_HTTPHEADER, slot->headers);
	curl_easy_setopt(slot->easy, CURLOPT_USERAGENT, ua);
	curl_easy_setopt(slot->easy, CURLOPT_FOLLOWLOCATION, 1L);
	curl_easy_setopt(slot->easy, CURLOPT_MAXREDIRS, 5L);
	curl_easy_setopt(slot->easy, CURLOPT_HTTP_VERSION, CURL_HTTP_VERSION_1_1);
	curl_easy_setopt(slot->easy, CURLOPT_CONNECTTIMEOUT, (long)rp.cfg.connect_timeout);
	curl_easy_setopt(slot->easy, CURLOPT_LOW_SPEED_LIMIT, 100L);
	curl_easy_setopt(slot->easy, CURLOPT_LOW_SPEED_TIME, (long)rp.cfg.stall_timeout);
	curl_easy_setopt(slot->easy, CURLOPT_NOSIGNAL, 1L);
	curl_easy_setopt(slot->easy, CURLOPT_FAILONERROR, 1L);
	curl_easy_setopt(slot->easy, CURLOPT_SSL_VERIFYPEER, rp.cfg.tls_verify ? 1L : 0L);
	curl_easy_setopt(slot->easy, CURLOPT_SSL_VERIFYHOST, rp.cfg.tls_verify ? 2L : 0L);
	curl_easy_setopt(slot->easy, CURLOPT_HEADERFUNCTION, header_cb);
	curl_easy_setopt(slot->easy, CURLOPT_HEADERDATA, slot);
	curl_easy_setopt(slot->easy, CURLOPT_WRITEFUNCTION, write_cb);
	curl_easy_setopt(slot->easy, CURLOPT_WRITEDATA, slot);
	curl_easy_setopt(slot->easy, CURLOPT_PRIVATE, &slot->main_tag);

	pthread_mutex_lock(&s->meta_lock);
	if (src == SRC_PARENT) {
		snprintf(s->source, sizeof(s->source), "parent");
		s->source_label[0] = '\0';
	} else if (src == SRC_FALLBACK) {
		snprintf(s->source, sizeof(s->source), "fallback");
		snprintf(s->source_label, sizeof(s->source_label), "%s", s->cfg.fallback_label);
		s->fb_active_info = 1;
		s->fb_on_air = 0;
	} else {
		snprintf(s->source, sizeof(s->source), "primary");
		s->source_label[0] = '\0';
		if (has_fallback(s)) {
			s->fb_active_info = 1;
			s->fb_on_air = 1;
		}
	}
	if (s->state == STREAM_IDLE || s->state == STREAM_UNAVAILABLE) {
		s->state = STREAM_CONNECTING;
	}
	pthread_mutex_unlock(&s->meta_lock);

	if (curl_multi_add_handle(multi_handle, slot->easy) != CURLM_OK) {
		detach_easy(slot);
		return -1;
	}
	slot->active = 1;
	RP_INFO("stream %s connecting %s (%s)", s->cfg.id,
		src == SRC_PARENT ? "parent" : (src == SRC_FALLBACK ? "fallback" : "primary"),
		url);
	return 0;
}

static void handle_commands(int *quit)
{
	struct worker_cmd cmd;

	while (read(cmd_pipe[0], &cmd, sizeof(cmd)) == (ssize_t)sizeof(cmd)) {
		if (cmd.type == CMD_QUIT) {
			*quit = 1;
			return;
		}
		struct upstream_slot *slot = find_slot(cmd.stream);
		if (slot == NULL) {
			continue;
		}
		if (cmd.type == CMD_START) {
			if (!slot->want_running) {
				slot->want_running = 1;
				slot->backoff_sec = 1;
				slot->next_retry = 0;
				slot->next_probe = 0;
				enum slot_source init_src = has_parent() ? SRC_PARENT : SRC_PRIMARY;
				start_transfer(slot, init_src);
			}
		} else if (cmd.type == CMD_STOP) {
			slot->want_running = 0;
			slot->next_retry = 0;
			slot->next_probe = 0;
			detach_probe(slot);
			detach_easy(slot);
			pthread_mutex_lock(&cmd.stream->meta_lock);
			cmd.stream->state = STREAM_IDLE;
			cmd.stream->title[0] = '\0';
			cmd.stream->title_updated = 0;
			pthread_mutex_unlock(&cmd.stream->meta_lock);
			RP_INFO("stream %s upstream stopped", cmd.stream->cfg.id);
			wake_main_thread();
		}
	}
}

static void on_main_done(struct upstream_slot *slot, CURLcode res)
{
	struct rp_stream *s = slot->stream;
	int switched = 0;
	int was_silence = slot->silence_triggered;
	int was_mismatch = slot->expect_mismatch;

	detach_easy(slot);
	if (!slot->want_running) {
		return;
	}

	/* 1. Primary failed/mismatched/silent and fallback_url is configured -> switch immediately */
	if (slot->cur_src == SRC_PRIMARY && has_fallback(s)) {
		RP_NOTICE("stream %s switching to fallback (%s)", s->cfg.id,
			  was_silence ? "silence" : (was_mismatch ? "icy-name mismatch" : curl_easy_strerror(res)));
		pthread_mutex_lock(&s->meta_lock);
		s->fb_active_info = 1;
		s->fb_on_air = 0;
		s->fb_last_probe = time(NULL);
		pthread_mutex_unlock(&s->meta_lock);

		slot->backoff_sec = 1;
		int pint = s->cfg.probe_interval > 0 ? s->cfg.probe_interval : 300;
		slot->next_probe = time(NULL) + pint;
		start_transfer(slot, SRC_FALLBACK);
		switched = 1;
	}
	/* 2. Parent failed and parent_fallback == 'direct' with local URL -> switch to primary */
	else if (slot->cur_src == SRC_PARENT && can_direct_fallback(s)) {
		RP_NOTICE("stream %s parent failed (%s), falling back to direct primary",
			  s->cfg.id, curl_easy_strerror(res));
		slot->backoff_sec = 1;
		start_transfer(slot, SRC_PRIMARY);
		switched = 1;
	}

	if (!switched) {
		RP_NOTICE("stream %s upstream ended (%s), reconnecting in %ds",
			  s->cfg.id, curl_easy_strerror(res), slot->backoff_sec);
		pthread_mutex_lock(&s->meta_lock);
		s->state = STREAM_RECONNECTING;
		s->reconnects++;
		pthread_mutex_unlock(&s->meta_lock);
		slot->next_retry = time(NULL) + slot->backoff_sec;
		slot->backoff_sec *= 2;
		if (slot->backoff_sec > rp.cfg.reconnect_max) {
			slot->backoff_sec = rp.cfg.reconnect_max;
		}
	}
	wake_main_thread();
}

static void on_probe_done(struct upstream_slot *slot, CURLcode res)
{
	struct rp_stream *s = slot->stream;
	int passed = slot->probe_passed;
	double db = slot->probe_level_db;

	/* If probe ended by timeout before full target_ms, flush remaining MP3 frames */
	if (!passed && is_silence_mode(s) && slot->probe_meter != NULL &&
	    !slot->probe_expect_mismatch && slot->probe_got_audio) {
		rp_mp3_meter_flush(slot->probe_meter);
		if (rp_mp3_meter_frames(slot->probe_meter) > 0) {
			db = rp_mp3_meter_peak_db(slot->probe_meter);
			passed = (db >= (double)s->cfg.silence_threshold);
		}
	}
	if (!is_silence_mode(s) && res != CURLE_OK && !slot->probe_done_early) {
		passed = 0;
	}

	detach_probe(slot);

	pthread_mutex_lock(&s->meta_lock);
	s->fb_active_info = 1;
	s->fb_last_probe = time(NULL);
	if (is_silence_mode(s)) {
		s->fb_level_db = db;
	}
	s->fb_on_air = passed ? 1 : 0;
	pthread_mutex_unlock(&s->meta_lock);

	if (passed && slot->want_running && slot->cur_src == SRC_FALLBACK) {
		RP_NOTICE("stream %s primary probe passed (%.1f dB), switching back to primary",
			  s->cfg.id, db);
		slot->next_probe = 0;
		start_transfer(slot, SRC_PRIMARY);
		wake_main_thread();
	} else if (slot->want_running && slot->cur_src == SRC_FALLBACK) {
		int pint = s->cfg.probe_interval > 0 ? s->cfg.probe_interval : 300;
		slot->next_probe = time(NULL) + pint;
		RP_DEBUG("stream %s primary probe still off-air (%.1f dB), next probe in %ds",
			 s->cfg.id, db, pint);
	}
}

static void on_parent_poll_done(CURLcode res)
{
	int ok = (res == CURLE_OK && parent_poll.buf != NULL && parent_poll.len > 0);
	char *copy = NULL;

	if (ok) {
		copy = malloc(parent_poll.len + 1);
		if (copy != NULL) {
			memcpy(copy, parent_poll.buf, parent_poll.len + 1);
		} else {
			ok = 0;
		}
	}
	detach_parent_poll();

	pthread_mutex_lock(&rp.parent_inbox_lock);
	free(rp.parent_inbox_json);
	rp.parent_inbox_json = copy;
	rp.parent_inbox_ok = ok;
	rp.parent_inbox_ready = 1;
	pthread_mutex_unlock(&rp.parent_inbox_lock);

	/* If parent recovered and any stream was on direct fallback, switch it back to parent */
	if (ok) {
		for (int i = 0; i < RADIOPROXY_MAX_STREAMS; i++) {
			struct upstream_slot *slot = &slots[i];
			if (slot->stream != NULL && slot->want_running &&
			    slot->cur_src != SRC_PARENT) {
				RP_NOTICE("stream %s parent recovered, switching back to parent",
					  slot->stream->cfg.id);
				start_transfer(slot, SRC_PARENT);
			}
		}
	}

	/* Poll faster while any stream is active so title metadata stays fresh */
	int any_active = 0;
	for (int i = 0; i < RADIOPROXY_MAX_STREAMS; i++) {
		if (slots[i].stream != NULL && slots[i].want_running) {
			any_active = 1;
			break;
		}
	}
	int interval = rp.cfg.parent_refresh > 0 ? rp.cfg.parent_refresh : 60;
	if (any_active && interval > 5) {
		interval = 5;
	}
	parent_poll.next_poll = time(NULL) + interval;
	wake_main_thread();
}

static void *worker_thread(void *arg)
{
	int quit = 0;
	int running = 0;

	(void)arg;

	if (has_parent()) {
		parent_poll.next_poll = time(NULL);
	}

	while (!quit) {
		struct curl_waitfd extra_fd;
		extra_fd.fd = cmd_pipe[0];
		extra_fd.events = CURL_WAIT_POLLIN;
		extra_fd.revents = 0;

		curl_multi_poll(multi_handle, &extra_fd, 1, 200, NULL);

		if (extra_fd.revents & CURL_WAIT_POLLIN) {
			handle_commands(&quit);
			if (quit) {
				break;
			}
		}

		time_t now = time(NULL);

		/* Parent /status poll timer */
		if (has_parent() && !parent_poll.active && now >= parent_poll.next_poll) {
			start_parent_poll();
		}

		/* Per-stream reconnect & primary probe timers */
		for (int i = 0; i < RADIOPROXY_MAX_STREAMS; i++) {
			struct upstream_slot *slot = &slots[i];
			if (slot->stream == NULL || !slot->want_running) {
				continue;
			}
			if (!slot->active && slot->next_retry > 0 && now >= slot->next_retry) {
				slot->next_retry = 0;
				start_transfer(slot, slot->cur_src);
			}
			if (slot->cur_src == SRC_FALLBACK && !slot->probe_active &&
			    slot->next_probe > 0 && now >= slot->next_probe) {
				slot->next_probe = 0;
				start_probe(slot);
			}
		}

		curl_multi_perform(multi_handle, &running);

		CURLMsg *msg;
		int msgs_left;
		while ((msg = curl_multi_info_read(multi_handle, &msgs_left)) != NULL) {
			if (msg->msg != CURLMSG_DONE) {
				continue;
			}
			struct easy_tag *tag = NULL;
			curl_easy_getinfo(msg->easy_handle, CURLINFO_PRIVATE, &tag);
			CURLcode res = msg->data.result;
			if (tag == NULL) {
				continue;
			}
			if (tag->kind == EASY_MAIN) {
				on_main_done(tag->ptr, res);
			} else if (tag->kind == EASY_PROBE) {
				on_probe_done(tag->ptr, res);
			} else if (tag->kind == EASY_PARENT_STATUS) {
				on_parent_poll_done(res);
			}
		}
	}

	detach_parent_poll();
	for (int i = 0; i < RADIOPROXY_MAX_STREAMS; i++) {
		detach_probe(&slots[i]);
		detach_easy(&slots[i]);
	}
	return NULL;
}

int rp_upstream_init(void)
{
	int flags;

	memset(slots, 0, sizeof(slots));
	memset(&parent_poll, 0, sizeof(parent_poll));
	if (curl_global_init(CURL_GLOBAL_DEFAULT) != 0) {
		return -1;
	}
	multi_handle = curl_multi_init();
	if (multi_handle == NULL) {
		curl_global_cleanup();
		return -1;
	}
	if (pipe(cmd_pipe) != 0) {
		curl_multi_cleanup(multi_handle);
		curl_global_cleanup();
		return -1;
	}
	flags = fcntl(cmd_pipe[0], F_GETFL, 0);
	if (flags >= 0) {
		fcntl(cmd_pipe[0], F_SETFL, flags | O_NONBLOCK);
	}
	if (pthread_create(&worker_tid, NULL, worker_thread, NULL) != 0) {
		close(cmd_pipe[0]);
		close(cmd_pipe[1]);
		curl_multi_cleanup(multi_handle);
		curl_global_cleanup();
		return -1;
	}
	worker_started = 1;
	return 0;
}

static void send_cmd(enum cmd_type type, struct rp_stream *s)
{
	struct worker_cmd cmd;
	ssize_t r;

	if (!worker_started || cmd_pipe[1] < 0) {
		return;
	}
	cmd.type = type;
	cmd.stream = s;
	r = write(cmd_pipe[1], &cmd, sizeof(cmd));
	(void)r;
}

void rp_upstream_start(struct rp_stream *s)
{
	if (!s->ring_allocated) {
		size_t sz = (size_t)rp.cfg.ring_buffer_kb * 1024;
		if (rp_ring_alloc_buf(&s->ring, sz) != 0) {
			RP_ERR("stream %s failed to allocate %zu byte ring", s->cfg.id, sz);
			return;
		}
		s->ring_allocated = 1;
	}
	s->upstream_wanted = 1;
	s->idle_since = 0;
	send_cmd(CMD_START, s);
}

void rp_upstream_stop(struct rp_stream *s)
{
	s->upstream_wanted = 0;
	s->idle_since = 0;
	s->upstream_hops = 0;
	send_cmd(CMD_STOP, s);
}

void rp_upstream_shutdown(void)
{
	if (!worker_started) {
		return;
	}
	send_cmd(CMD_QUIT, NULL);
	pthread_join(worker_tid, NULL);
	worker_started = 0;
	if (cmd_pipe[0] >= 0) { close(cmd_pipe[0]); cmd_pipe[0] = -1; }
	if (cmd_pipe[1] >= 0) { close(cmd_pipe[1]); cmd_pipe[1] = -1; }
	if (multi_handle != NULL) {
		curl_multi_cleanup(multi_handle);
		multi_handle = NULL;
	}
	curl_global_cleanup();
}
