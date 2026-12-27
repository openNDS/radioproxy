/*
 * radioproxy upstream worker: single thread with libcurl multi handle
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

struct upstream_slot {
	struct rp_stream *stream;
	CURL *easy;
	struct curl_slist *headers;
	struct rp_icy icy;
	int active;
	int headers_done;
	int want_running;
	int backoff_sec;
	time_t next_retry;
};

static pthread_t worker_tid;
static int worker_started;
static int cmd_pipe[2] = { -1, -1 };
static CURLM *multi_handle;
static struct upstream_slot slots[RADIOPROXY_MAX_STREAMS];

static void wake_main_thread(void)
{
	uint64_t one = 1;
	ssize_t r;

	if (rp.wakeup_fd >= 0) {
		r = write(rp.wakeup_fd, &one, sizeof(one));
		(void)r;
	}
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
			return &slots[i];
		}
	}
	return NULL;
}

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

static void trim_crlf(char *s)
{
	size_t n = strlen(s);
	while (n > 0 && (s[n - 1] == '\r' || s[n - 1] == '\n' || s[n - 1] == ' ' || s[n - 1] == '\t')) {
		s[--n] = '\0';
	}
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
		/* Strip any ;charset=... parameters */
		char *semi = strchr(val, ';');
		if (semi) *semi = '\0';
		trim_crlf(val);
		pthread_mutex_lock(&s->meta_lock);
		snprintf(s->content_type, sizeof(s->content_type), "%s", val);
		pthread_mutex_unlock(&s->meta_lock);
	} else if (strcasecmp(line, "icy-name") == 0) {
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

	if (!slot->want_running) {
		return 0; /* abort transfer */
	}
	rp_icy_feed(&slot->icy, (const uint8_t *)ptr, total);
	return total;
}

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
	slot->active = 0;
}

static int start_transfer(struct upstream_slot *slot)
{
	struct rp_stream *s = slot->stream;
	char ua[64];

	detach_easy(slot);
	if (s->cfg.url[0] == '\0') {
		RP_ERR("stream %s has no upstream URL configured", s->cfg.id);
		return -1;
	}

	slot->easy = curl_easy_init();
	if (slot->easy == NULL) {
		return -1;
	}

	rp_icy_init(&slot->icy, 0, on_icy_audio, on_icy_title, slot);
	slot->headers_done = 0;

	snprintf(ua, sizeof(ua), "radioproxy/%s", RADIOPROXY_VERSION);
	slot->headers = curl_slist_append(NULL, "Icy-MetaData: 1");

	curl_easy_setopt(slot->easy, CURLOPT_URL, s->cfg.url);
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
	curl_easy_setopt(slot->easy, CURLOPT_PRIVATE, slot);

	pthread_mutex_lock(&s->meta_lock);
	snprintf(s->source, sizeof(s->source), "primary");
	if (s->state == STREAM_IDLE || s->state == STREAM_UNAVAILABLE) {
		s->state = STREAM_CONNECTING;
	}
	pthread_mutex_unlock(&s->meta_lock);

	if (curl_multi_add_handle(multi_handle, slot->easy) != CURLM_OK) {
		detach_easy(slot);
		return -1;
	}
	slot->active = 1;
	RP_INFO("stream %s connecting upstream", s->cfg.id);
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
				start_transfer(slot);
			}
		} else if (cmd.type == CMD_STOP) {
			slot->want_running = 0;
			slot->next_retry = 0;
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

static void *worker_thread(void *arg)
{
	int quit = 0;
	int running = 0;

	(void)arg;

	while (!quit) {
		struct curl_waitfd extra_fd;
		extra_fd.fd = cmd_pipe[0];
		extra_fd.events = CURL_WAIT_POLLIN;
		extra_fd.revents = 0;

		curl_multi_poll(multi_handle, &extra_fd, 1, 250, NULL);

		if (extra_fd.revents & CURL_WAIT_POLLIN) {
			handle_commands(&quit);
			if (quit) {
				break;
			}
		}

		/* Check pending reconnect timers */
		time_t now = time(NULL);
		int i;
		for (i = 0; i < RADIOPROXY_MAX_STREAMS; i++) {
			struct upstream_slot *slot = &slots[i];
			if (slot->stream != NULL && slot->want_running &&
			    !slot->active && slot->next_retry > 0 && now >= slot->next_retry) {
				slot->next_retry = 0;
				start_transfer(slot);
			}
		}

		curl_multi_perform(multi_handle, &running);

		/* Inspect completed/failed transfers */
		CURLMsg *msg;
		int msgs_left;
		while ((msg = curl_multi_info_read(multi_handle, &msgs_left)) != NULL) {
			if (msg->msg != CURLMSG_DONE) {
				continue;
			}
			struct upstream_slot *slot = NULL;
			curl_easy_getinfo(msg->easy_handle, CURLINFO_PRIVATE, &slot);
			CURLcode res = msg->data.result;
			if (slot == NULL) {
				continue;
			}
			detach_easy(slot);
			if (slot->want_running) {
				struct rp_stream *s = slot->stream;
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
				wake_main_thread();
			}
		}
	}

	int i;
	for (i = 0; i < RADIOPROXY_MAX_STREAMS; i++) {
		detach_easy(&slots[i]);
	}
	return NULL;
}

int rp_upstream_init(void)
{
	int flags;

	memset(slots, 0, sizeof(slots));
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
