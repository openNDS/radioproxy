/*
 * radioproxy host unit tests: ring buffer, ICY stripper/parser, config, status JSON
 * Copyright (C) 2026 Rob White <rob@blue-wave.net>
 * SPDX-License-Identifier: GPL-2.0-only
 */
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "radioproxy.h"

static int tests_run;

static void test_ring_wraparound_and_eviction(void)
{
	struct rp_ring r;
	uint8_t in[64], out[64];
	uint64_t fast_cur = 0, slow_cur = 0;
	size_t n = 0;
	enum rp_ring_rc rc;

	assert(rp_ring_init(&r, 32) == 0);

	/* Write 20 bytes */
	for (size_t i = 0; i < 20; i++) in[i] = (uint8_t)(i + 1);
	rp_ring_write(&r, in, 20);

	/* Fast reader reads 20 bytes */
	rc = rp_ring_read(&r, &fast_cur, out, sizeof(out), &n);
	assert(rc == RING_OK && n == 20 && fast_cur == 20);
	assert(memcmp(out, in, 20) == 0);

	/* Caught up -> RING_WAIT */
	rc = rp_ring_read(&r, &fast_cur, out, sizeof(out), &n);
	assert(rc == RING_WAIT && n == 0);

	/* Write 24 more bytes (total 44, wraps around 32-byte ring; tail = 12) */
	for (size_t i = 0; i < 24; i++) in[i] = (uint8_t)(100 + i);
	rp_ring_write(&r, in, 24);

	/* Fast reader (at 20 >= tail 12) reads across wraparound */
	rc = rp_ring_read(&r, &fast_cur, out, sizeof(out), &n);
	assert(rc == RING_OK && n == 24 && fast_cur == 44);
	assert(memcmp(out, in, 24) == 0);

	/* Slow reader (still at 0 < tail 12) is evicted */
	rc = rp_ring_read(&r, &slow_cur, out, sizeof(out), &n);
	assert(rc == RING_EVICTED);

	/* Burst cursor clamps to tail */
	assert(rp_ring_start_cursor(&r, 10) == 34);
	assert(rp_ring_start_cursor(&r, 100) == 12);

	/* Oversized write (> ring size) keeps last 32 bytes */
	for (size_t i = 0; i < 64; i++) in[i] = (uint8_t)(0xA0 + (i & 0x3F));
	rp_ring_write(&r, in, 64);
	uint64_t c = rp_ring_start_cursor(&r, 32);
	rc = rp_ring_read(&r, &c, out, sizeof(out), &n);
	assert(rc == RING_OK && n == 32);
	assert(memcmp(out, in + 32, 32) == 0);

	rp_ring_free(&r);
	tests_run++;
	printf("  [PASS] test_ring_wraparound_and_eviction\n");
}

struct icy_cap {
	uint8_t audio[1024];
	size_t audio_len;
	char titles[8][RADIOPROXY_TITLE_MAX];
	int num_titles;
};

static void cap_audio(const uint8_t *data, size_t len, void *ctx)
{
	struct icy_cap *c = ctx;
	assert(c->audio_len + len <= sizeof(c->audio));
	memcpy(c->audio + c->audio_len, data, len);
	c->audio_len += len;
}

static void cap_title(const char *title, const char *url, void *ctx)
{
	struct icy_cap *c = ctx;
	(void)url;
	assert(c->num_titles < 8);
	snprintf(c->titles[c->num_titles++], RADIOPROXY_TITLE_MAX, "%s", title);
}

static void test_icy_stripper_byte_by_byte(void)
{
	struct rp_icy icy;
	struct icy_cap cap;
	uint8_t wire[512];
	size_t wlen = 0;
	uint8_t expected_audio[48];

	memset(&cap, 0, sizeof(cap));
	for (size_t i = 0; i < sizeof(expected_audio); i++) {
		expected_audio[i] = (uint8_t)('A' + (i % 26));
	}

	/* Block 1: 16 bytes audio + metadata "StreamTitle='Don't Stop';" (32 bytes, L=2) */
	memcpy(wire + wlen, expected_audio, 16); wlen += 16;
	const char *m1 = "StreamTitle='Don't Stop';";
	wire[wlen++] = 2; /* 2 * 16 = 32 bytes */
	memset(wire + wlen, 0, 32);
	memcpy(wire + wlen, m1, strlen(m1));
	wlen += 32;

	/* Block 2: 16 bytes audio + empty metadata (L=0) */
	memcpy(wire + wlen, expected_audio + 16, 16); wlen += 16;
	wire[wlen++] = 0;

	/* Block 3: 16 bytes audio + Latin-1 title with control char: "StreamTitle='Caf\xe9\x07';" */
	memcpy(wire + wlen, expected_audio + 32, 16); wlen += 16;
	const uint8_t m3[] = "StreamTitle='Caf\xe9\x07';";
	wire[wlen++] = 2;
	memset(wire + wlen, 0, 32);
	memcpy(wire + wlen, m3, sizeof(m3) - 1);
	wlen += 32;

	/* Feed 1 byte at a time to stress state transitions */
	rp_icy_init(&icy, 16, cap_audio, cap_title, &cap);
	for (size_t i = 0; i < wlen; i++) {
		rp_icy_feed(&icy, &wire[i], 1);
	}

	assert(cap.audio_len == sizeof(expected_audio));
	assert(memcmp(cap.audio, expected_audio, sizeof(expected_audio)) == 0);
	assert(cap.num_titles == 2);
	assert(strcmp(cap.titles[0], "Don't Stop") == 0);
	/* Latin-1 0xE9 -> UTF-8 0xC3 0xA9, control char 0x07 stripped */
	assert(strcmp(cap.titles[1], "Caf\xc3\xa9") == 0);

	/* metaint == 0 passthrough */
	memset(&cap, 0, sizeof(cap));
	rp_icy_init(&icy, 0, cap_audio, cap_title, &cap);
	rp_icy_feed(&icy, expected_audio, sizeof(expected_audio));
	assert(cap.audio_len == sizeof(expected_audio));
	assert(memcmp(cap.audio, expected_audio, sizeof(expected_audio)) == 0);
	assert(cap.num_titles == 0);

	tests_run++;
	printf("  [PASS] test_icy_stripper_byte_by_byte\n");
}

static void test_config_and_status_json(void)
{
	struct rp_daemon d;
	const char *tmpcfg = "/tmp/test_radioproxy.conf";
	FILE *f = fopen(tmpcfg, "w");
	assert(f != NULL);
	fprintf(f,
		"config radioproxy 'general'\n"
		"\toption port '2469'\n"
		"\toption ui_title 'Test \"Radio\"'\n"
		"config stream 'beta'\n"
		"\toption name 'Beta Station'\n"
		"\toption url 'http://example.invalid/beta'\n"
		"\toption order '20'\n"
		"config stream 'alpha'\n"
		"\toption name 'Alpha Station'\n"
		"\toption url 'http://example.invalid/alpha'\n"
		"\toption order '10'\n");
	fclose(f);

	memset(&d, 0, sizeof(d));
	rp_config_defaults(&d.cfg);
	assert(d.cfg.port == 2469);
	assert(d.cfg.log_listeners == 1);
	assert(rp_config_parse_file(&d.cfg, tmpcfg) == 0);
	assert(d.cfg.num_streams == 2);
	/* Sorted by order: alpha (10) before beta (20) */
	assert(strcmp(d.cfg.streams[0].id, "alpha") == 0);
	assert(strcmp(d.cfg.streams[1].id, "beta") == 0);

	d.num_streams = d.cfg.num_streams;
	for (int i = 0; i < d.num_streams; i++) {
		d.streams[i].cfg = d.cfg.streams[i];
		pthread_mutex_init(&d.streams[i].meta_lock, NULL);
		d.streams[i].state = STREAM_PLAYING;
		snprintf(d.streams[i].title, sizeof(d.streams[i].title), "Artist - \"Track\"");
	}

	size_t len = 0;
	char *json = rp_status_build_all(&d, &len);
	assert(json != NULL && len > 0);
	assert(strstr(json, "\"port\":2469") != NULL);
	assert(strstr(json, "\"title\":\"Artist - \\\"Track\\\"\"") != NULL);
	/* status_show_urls defaults to 0: upstream URL must not leak */
	assert(strstr(json, "example.invalid") == NULL);
	free(json);

	for (int i = 0; i < d.num_streams; i++) {
		pthread_mutex_destroy(&d.streams[i].meta_lock);
	}
	remove(tmpcfg);
	tests_run++;
	printf("  [PASS] test_config_and_status_json\n");
}

int main(void)
{
	printf("Running radioproxy unit tests...\n");
	test_ring_wraparound_and_eviction();
	test_icy_stripper_byte_by_byte();
	test_config_and_status_json();
	printf("All %d unit tests passed.\n", tests_run);
	return 0;
}
