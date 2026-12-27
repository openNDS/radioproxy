/*
 * radioproxy stream client: per-listener state, MHD content reader,
 * suspend/resume, slow-client eviction, and idle_timeout management.
 * Copyright (C) 2026 Rob White <rob@blue-wave.net>
 * SPDX-License-Identifier: GPL-2.0-only
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <time.h>

#include <microhttpd.h>

#include "radioproxy.h"

struct rp_stream *rp_find_stream(const char *id)
{
	int i;

	if (id == NULL) {
		return NULL;
	}
	for (i = 0; i < rp.num_streams; i++) {
		if (rp.streams[i].cfg.enabled && strcmp(rp.streams[i].cfg.id, id) == 0) {
			return &rp.streams[i];
		}
	}
	return NULL;
}

struct rp_client *rp_client_create(struct rp_stream *s,
				   struct MHD_Connection *conn,
				   const char *addr)
{
	struct rp_client *c = calloc(1, sizeof(*c));
	time_t now = time(NULL);

	if (c == NULL) {
		return NULL;
	}
	c->stream = s;
	c->conn = conn;
	c->connected_at = now;
	c->last_progress = now;
	snprintf(c->addr, sizeof(c->addr), "%s", addr ? addr : "unknown");

	c->next = s->clients;
	s->clients = c;
	s->listener_count++;
	s->idle_since = 0;
	rp.total_listeners++;

	if (!s->upstream_wanted) {
		rp_upstream_start(s);
	}

	RP_INFO("listener connected stream=%s client=%s (listeners=%d)",
		s->cfg.id, c->addr, s->listener_count);
	return c;
}

void rp_client_destroy(struct rp_client *c)
{
	struct rp_stream *s;
	struct rp_client **pp;
	time_t now;
	long dur;

	if (c == NULL) {
		return;
	}
	s = c->stream;
	now = time(NULL);
	dur = (now >= c->connected_at) ? (long)(now - c->connected_at) : 0;

	/* Unlink from stream's client list */
	for (pp = &s->clients; *pp != NULL; pp = &(*pp)->next) {
		if (*pp == c) {
			*pp = c->next;
			break;
		}
	}
	if (s->listener_count > 0) {
		s->listener_count--;
	}
	if (rp.total_listeners > 0) {
		rp.total_listeners--;
	}

	rp_log_listener(s->cfg.id, c->addr, dur, c->bytes_sent);
	RP_INFO("listener disconnected stream=%s client=%s duration=%lds bytes=%llu%s",
		s->cfg.id, c->addr, dur, (unsigned long long)c->bytes_sent,
		c->evicted ? " (evicted)" : "");

	if (s->listener_count == 0 && s->upstream_wanted) {
		s->idle_since = now;
	}

	free(c);
}

ssize_t rp_client_read_cb(void *cls, uint64_t pos, char *buf, size_t max)
{
	struct rp_client *c = cls;
	struct rp_stream *s = c->stream;
	size_t n = 0;
	enum rp_ring_rc rc;

	(void)pos;

	if (rp.shutting_down || c->ending) {
		return MHD_CONTENT_READER_END_OF_STREAM;
	}
	if (c->evicted) {
		return MHD_CONTENT_READER_END_WITH_ERROR;
	}

	if (!s->ring_allocated) {
		c->suspended = 1;
		MHD_suspend_connection(c->conn);
		return 0;
	}

	if (!c->cursor_initialized) {
		/* Wait until at least 1 byte has arrived in the ring */
		pthread_mutex_lock(&s->ring.lock);
		uint64_t head = s->ring.head;
		pthread_mutex_unlock(&s->ring.lock);
		if (head == 0) {
			c->suspended = 1;
			MHD_suspend_connection(c->conn);
			return 0;
		}
		c->cursor = rp_ring_start_cursor(&s->ring, (size_t)rp.cfg.burst_kb * 1024);
		c->cursor_initialized = 1;
	}

	rc = rp_ring_read(&s->ring, &c->cursor, (uint8_t *)buf, max, &n);
	if (rc == RING_OK) {
		c->last_progress = time(NULL);
		c->bytes_sent += n;
		return (ssize_t)n;
	}
	if (rc == RING_EVICTED) {
		c->evicted = 1;
		RP_NOTICE("evicting slow listener stream=%s client=%s",
			  s->cfg.id, c->addr);
		return MHD_CONTENT_READER_END_WITH_ERROR;
	}

	/* RING_WAIT: caught up to ring head -> suspend until worker wakes us */
	c->suspended = 1;
	MHD_suspend_connection(c->conn);
	return 0;
}

void rp_client_free_cb(void *cls)
{
	struct rp_client *c = cls;
	rp_client_destroy(c);
}

void rp_clients_wake_all(void)
{
	int i;

	for (i = 0; i < rp.num_streams; i++) {
		struct rp_client *c;
		for (c = rp.streams[i].clients; c != NULL; c = c->next) {
			if (c->suspended) {
				c->suspended = 0;
				MHD_resume_connection(c->conn);
			}
		}
	}
}

void rp_clients_housekeeping(time_t now)
{
	int i;

	for (i = 0; i < rp.num_streams; i++) {
		struct rp_stream *s = &rp.streams[i];
		struct rp_client *c;

		uint64_t ring_tail = 0;
		if (s->ring_allocated) {
			pthread_mutex_lock(&s->ring.lock);
			ring_tail = s->ring.tail;
			pthread_mutex_unlock(&s->ring.lock);
		}

		for (c = s->clients; c != NULL; c = c->next) {
			int should_evict = 0;
			if (!c->evicted) {
				if ((now - c->last_progress) >= rp.cfg.client_timeout) {
					should_evict = 1;
					RP_NOTICE("evicting timed-out listener stream=%s client=%s",
						  s->cfg.id, c->addr);
				} else if (s->ring_allocated && c->cursor_initialized &&
					   c->cursor < ring_tail) {
					should_evict = 1;
					RP_NOTICE("evicting slow listener (lagged past ring) stream=%s client=%s",
						  s->cfg.id, c->addr);
				}
			}
			if (should_evict) {
				c->evicted = 1;
				const union MHD_ConnectionInfo *ci = MHD_get_connection_info(
					c->conn, MHD_CONNECTION_INFO_CONNECTION_FD);
				if (ci != NULL && ci->connect_fd >= 0) {
					shutdown(ci->connect_fd, SHUT_RDWR);
				}
			}
			/* Watchdog resume so MHD detects closed sockets even when stream is quiet */
			if (c->suspended) {
				c->suspended = 0;
				MHD_resume_connection(c->conn);
			}
		}

		/* Stop idle upstream after idle_timeout seconds with 0 listeners */
		if (s->listener_count == 0 && s->upstream_wanted &&
		    s->idle_since > 0 && (now - s->idle_since) >= rp.cfg.idle_timeout) {
			RP_INFO("stream %s idle timeout (%ds) reached, stopping upstream",
				s->cfg.id, rp.cfg.idle_timeout);
			rp_upstream_stop(s);
			if (s->ring_allocated) {
				rp_ring_release_buf(&s->ring);
				s->ring_allocated = 0;
			}
		}
	}
}

void rp_clients_begin_shutdown(void)
{
	int i;

	for (i = 0; i < rp.num_streams; i++) {
		struct rp_client *c;
		for (c = rp.streams[i].clients; c != NULL; c = c->next) {
			c->ending = 1;
			if (c->suspended) {
				c->suspended = 0;
				MHD_resume_connection(c->conn);
			}
		}
	}
}
