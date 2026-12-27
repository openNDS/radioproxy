/*
 * radioproxy ring buffer: fixed-size byte ring with 64-bit absolute offsets
 * Copyright (C) 2026 Rob White <rob@blue-wave.net>
 * SPDX-License-Identifier: GPL-2.0-only
 */
#include <stdlib.h>
#include <string.h>

#include "radioproxy.h"

int rp_ring_init(struct rp_ring *r, size_t size)
{
	if (r == NULL || size == 0) {
		return -1;
	}
	memset(r, 0, sizeof(*r));
	pthread_mutex_init(&r->lock, NULL);
	if (rp_ring_alloc_buf(r, size) != 0) {
		pthread_mutex_destroy(&r->lock);
		return -1;
	}
	return 0;
}

void rp_ring_free(struct rp_ring *r)
{
	if (r == NULL) {
		return;
	}
	rp_ring_release_buf(r);
	pthread_mutex_destroy(&r->lock);
}

int rp_ring_alloc_buf(struct rp_ring *r, size_t size)
{
	uint8_t *p;

	if (r == NULL || size == 0) {
		return -1;
	}
	p = malloc(size);
	if (p == NULL) {
		return -1;
	}
	pthread_mutex_lock(&r->lock);
	free(r->buf);
	r->buf = p;
	r->size = size;
	r->head = 0;
	r->tail = 0;
	pthread_mutex_unlock(&r->lock);
	return 0;
}

void rp_ring_release_buf(struct rp_ring *r)
{
	if (r == NULL) {
		return;
	}
	pthread_mutex_lock(&r->lock);
	free(r->buf);
	r->buf = NULL;
	r->size = 0;
	r->head = 0;
	r->tail = 0;
	pthread_mutex_unlock(&r->lock);
}

void rp_ring_reset(struct rp_ring *r)
{
	if (r == NULL) {
		return;
	}
	pthread_mutex_lock(&r->lock);
	r->head = 0;
	r->tail = 0;
	pthread_mutex_unlock(&r->lock);
}

void rp_ring_write(struct rp_ring *r, const uint8_t *data, size_t len)
{
	size_t off;
	size_t first;

	if (r == NULL || data == NULL || len == 0) {
		return;
	}

	pthread_mutex_lock(&r->lock);
	if (r->buf == NULL || r->size == 0) {
		pthread_mutex_unlock(&r->lock);
		return;
	}

	/* If a single write exceeds ring size, keep only the final r->size bytes */
	if (len >= r->size) {
		data += (len - r->size);
		r->head += (len - r->size);
		len = r->size;
	}

	off = (size_t)(r->head % r->size);
	first = r->size - off;
	if (first > len) {
		first = len;
	}
	memcpy(r->buf + off, data, first);
	if (len > first) {
		memcpy(r->buf, data + first, len - first);
	}

	r->head += len;
	if (r->head > r->size) {
		r->tail = r->head - r->size;
	} else {
		r->tail = 0;
	}

	pthread_mutex_unlock(&r->lock);
}

enum rp_ring_rc rp_ring_read(struct rp_ring *r, uint64_t *cursor, uint8_t *out,
			     size_t max_len, size_t *out_len)
{
	uint64_t avail;
	size_t to_copy;
	size_t off;
	size_t first;

	if (out_len != NULL) {
		*out_len = 0;
	}
	if (r == NULL || cursor == NULL || out == NULL || max_len == 0) {
		return RING_WAIT;
	}

	pthread_mutex_lock(&r->lock);
	if (r->buf == NULL || r->size == 0) {
		pthread_mutex_unlock(&r->lock);
		return RING_WAIT;
	}

	if (*cursor < r->tail) {
		pthread_mutex_unlock(&r->lock);
		return RING_EVICTED;
	}
	if (*cursor >= r->head) {
		pthread_mutex_unlock(&r->lock);
		return RING_WAIT;
	}

	avail = r->head - *cursor;
	to_copy = (avail < max_len) ? (size_t)avail : max_len;

	off = (size_t)(*cursor % r->size);
	first = r->size - off;
	if (first > to_copy) {
		first = to_copy;
	}
	memcpy(out, r->buf + off, first);
	if (to_copy > first) {
		memcpy(out + first, r->buf, to_copy - first);
	}

	*cursor += to_copy;
	if (out_len != NULL) {
		*out_len = to_copy;
	}

	pthread_mutex_unlock(&r->lock);
	return RING_OK;
}

uint64_t rp_ring_start_cursor(struct rp_ring *r, size_t burst_bytes)
{
	uint64_t cur;

	if (r == NULL) {
		return 0;
	}
	pthread_mutex_lock(&r->lock);
	if (r->head > burst_bytes) {
		cur = r->head - burst_bytes;
	} else {
		cur = 0;
	}
	if (cur < r->tail) {
		cur = r->tail;
	}
	pthread_mutex_unlock(&r->lock);
	return cur;
}
