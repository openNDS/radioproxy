/*
 * radioproxy host unit tests: ring buffer, ICY stripper/parser, config, status JSON,
 * minimp3 silence detector, and cascading parent /status mirroring.
 * Copyright (C) 2026 Rob White <rob@blue-wave.net>
 * SPDX-License-Identifier: GPL-2.0-only
 */
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdlib.h>
#include <sys/stat.h>
#include <unistd.h>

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

	for (size_t i = 0; i < 20; i++) in[i] = (uint8_t)(i + 1);
	rp_ring_write(&r, in, 20);

	rc = rp_ring_read(&r, &fast_cur, out, sizeof(out), &n);
	assert(rc == RING_OK && n == 20 && fast_cur == 20);
	assert(memcmp(out, in, 20) == 0);

	rc = rp_ring_read(&r, &fast_cur, out, sizeof(out), &n);
	assert(rc == RING_WAIT && n == 0);

	for (size_t i = 0; i < 24; i++) in[i] = (uint8_t)(100 + i);
	rp_ring_write(&r, in, 24);

	rc = rp_ring_read(&r, &fast_cur, out, sizeof(out), &n);
	assert(rc == RING_OK && n == 24 && fast_cur == 44);
	assert(memcmp(out, in, 24) == 0);

	rc = rp_ring_read(&r, &slow_cur, out, sizeof(out), &n);
	assert(rc == RING_EVICTED);

	assert(rp_ring_start_cursor(&r, 10) == 34);
	assert(rp_ring_start_cursor(&r, 100) == 12);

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

	memcpy(wire + wlen, expected_audio, 16); wlen += 16;
	const char *m1 = "StreamTitle='Don't Stop';";
	wire[wlen++] = 2;
	memset(wire + wlen, 0, 32);
	memcpy(wire + wlen, m1, strlen(m1));
	wlen += 32;

	memcpy(wire + wlen, expected_audio + 16, 16); wlen += 16;
	wire[wlen++] = 0;

	memcpy(wire + wlen, expected_audio + 32, 16); wlen += 16;
	const uint8_t m3[] = "StreamTitle='Caf\xe9\x07';";
	wire[wlen++] = 2;
	memset(wire + wlen, 0, 32);
	memcpy(wire + wlen, m3, sizeof(m3) - 1);
	wlen += 32;

	rp_icy_init(&icy, 16, cap_audio, cap_title, &cap);
	for (size_t i = 0; i < wlen; i++) {
		rp_icy_feed(&icy, &wire[i], 1);
	}

	assert(cap.audio_len == sizeof(expected_audio));
	assert(memcmp(cap.audio, expected_audio, sizeof(expected_audio)) == 0);
	assert(cap.num_titles == 2);
	assert(strcmp(cap.titles[0], "Don't Stop") == 0);
	assert(strcmp(cap.titles[1], "Caf\xc3\xa9") == 0);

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
		"config radioproxy 'setup'\n"
		"\toption port '2469'\n"
		"\toption ui_title 'Test \"Radio\"'\n"
		"config stream 'beta'\n"
		"\toption name 'Beta Station'\n"
		"\toption url 'http://example.invalid/beta'\n"
		"\toption order '20'\n"
		"config stream 'alpha'\n"
		"\toption name 'Alpha Station'\n"
		"\toption url 'http://example.invalid/alpha'\n"
		"\toption fallback_url 'http://example.invalid/fb'\n"
		"\toption fallback_mode 'silence'\n"
		"\toption fallback_label 'the backup channel'\n"
		"\toption order '10'\n");
	fclose(f);

	memset(&d, 0, sizeof(d));
	rp_config_defaults(&d.cfg);
	assert(d.cfg.port == 2469);
	assert(d.cfg.log_listeners == 1);
	assert(rp_config_parse_file(&d.cfg, tmpcfg) == 0);
	assert(d.cfg.num_streams == 2);
	assert(strcmp(d.cfg.streams[0].id, "alpha") == 0);
	assert(strcmp(d.cfg.streams[1].id, "beta") == 0);

	d.num_streams = d.cfg.num_streams;
	for (int i = 0; i < d.num_streams; i++) {
		d.streams[i].cfg = d.cfg.streams[i];
		pthread_mutex_init(&d.streams[i].meta_lock, NULL);
		d.streams[i].state = STREAM_PLAYING;
		snprintf(d.streams[i].title, sizeof(d.streams[i].title), "Artist - \"Track\"");
		d.streams[i].fb_level_db = -62.4;
		d.streams[i].fb_on_air = 0;
	}
	snprintf(d.streams[0].source, sizeof(d.streams[0].source), "fallback");
	snprintf(d.streams[0].source_label, sizeof(d.streams[0].source_label), "the backup channel");

	size_t len = 0;
	char *json = rp_status_build_all(&d, &len);
	assert(json != NULL && len > 0);
	assert(strstr(json, "\"port\":2469") != NULL);
	assert(strstr(json, "\"title\":\"Artist - \\\"Track\\\"\"") != NULL);
	assert(strstr(json, "\"source\":\"fallback\"") != NULL);
	assert(strstr(json, "\"source_label\":\"the backup channel\"") != NULL);
	assert(strstr(json, "\"level_db\":-62.4") != NULL);
	assert(strstr(json, "\"on_air\":false") != NULL);
	assert(strstr(json, "example.invalid") == NULL);
	free(json);

	for (int i = 0; i < d.num_streams; i++) {
		pthread_mutex_destroy(&d.streams[i].meta_lock);
	}
	remove(tmpcfg);
	tests_run++;
	printf("  [PASS] test_config_and_status_json\n");
}

static uint8_t *load_fixture(const char *path, size_t *out_len)
{
	FILE *f = fopen(path, "rb");
	if (f == NULL) return NULL;
	fseek(f, 0, SEEK_END);
	long sz = ftell(f);
	fseek(f, 0, SEEK_SET);
	assert(sz > 0);
	uint8_t *buf = malloc((size_t)sz);
	assert(buf != NULL);
	assert(fread(buf, 1, (size_t)sz, f) == (size_t)sz);
	fclose(f);
	*out_len = (size_t)sz;
	return buf;
}

static void test_mp3_silence_detector(void)
{
	size_t slen = 0, tlen = 0;
	uint8_t *silent = load_fixture("../tests/fixtures/silent.mp3", &slen);
	if (silent == NULL) {
		silent = load_fixture("tests/fixtures/silent.mp3", &slen);
	}
	uint8_t *tone = load_fixture("../tests/fixtures/tone.mp3", &tlen);
	if (tone == NULL) {
		tone = load_fixture("tests/fixtures/tone.mp3", &tlen);
	}
	assert(silent != NULL && tone != NULL);

	struct rp_mp3_meter *m = rp_mp3_meter_create();
	assert(m != NULL);

	/* Feed silent MP3 in small 512-byte chunks */
	for (size_t off = 0; off < slen; off += 512) {
		size_t chunk = (slen - off < 512) ? (slen - off) : 512;
		rp_mp3_meter_feed(m, silent + off, chunk);
	}
	rp_mp3_meter_flush(m);
	double silent_db = rp_mp3_meter_peak_db(m);
	int silent_ms = rp_mp3_meter_duration_ms(m);
	assert(rp_mp3_meter_frames(m) > 20);
	assert(silent_ms >= 1000);
	assert(silent_db < -50.0);

	/* Reset window and feed 440Hz tone MP3 */
	rp_mp3_meter_reset_window(m);
	for (size_t off = 0; off < tlen; off += 512) {
		size_t chunk = (tlen - off < 512) ? (tlen - off) : 512;
		rp_mp3_meter_feed(m, tone + off, chunk);
	}
	rp_mp3_meter_flush(m);
	double tone_db = rp_mp3_meter_peak_db(m);
	int tone_ms = rp_mp3_meter_duration_ms(m);
	assert(rp_mp3_meter_frames(m) > 20);
	assert(tone_ms >= 1000);
	assert(tone_db > -10.0);

	rp_mp3_meter_destroy(m);
	free(silent);
	free(tone);
	tests_run++;
	printf("  [PASS] test_mp3_silence_detector (silent=%.1f dB, tone=%.1f dB)\n",
	       silent_db, tone_db);
}

static void test_parent_status_mirroring(void)
{
	const char *parent_json =
		"{\"radioproxy\":{\"version\":\"1.0.0\",\"role\":\"portal\"},"
		"\"streams\":["
		"{\"id\":\"north\",\"tab\":\"North\",\"name\":\"Radio Caroline North\","
		"\"order\":10,\"state\":\"playing\",\"source\":\"fallback\","
		"\"source_label\":\"the Radio Caroline main channel\","
		"\"content_type\":\"audio/mpeg\",\"bitrate\":128,"
		"\"icy_name\":\"Radio Caroline\",\"title\":\"The Beatles - Help!\","
		"\"title_updated\":1766745590,"
		"\"fallback\":{\"mode\":\"silence\",\"last_probe\":1766745500,\"level_db\":-62.4,\"on_air\":false}},"
		"{\"id\":\"flashback\",\"tab\":\"Flashback\",\"name\":\"Radio Caroline Flashback\","
		"\"order\":30,\"state\":\"idle\",\"source\":\"primary\","
		"\"content_type\":\"audio/mpeg\",\"bitrate\":128,\"title\":null}"
		"]}";

	struct rp_daemon d;
	memset(&d, 0, sizeof(d));
	rp_config_defaults(&d.cfg);
	snprintf(d.cfg.parent, sizeof(d.cfg.parent), "http://192.168.1.1:2469");
	d.cfg.parent_mirror = 1;

	rp_parent_apply_status(&d, parent_json, 1);
	assert(strcmp(d.parent_state, "ok") == 0);
	assert(d.num_streams == 2);
	assert(strcmp(d.streams[0].cfg.id, "north") == 0);
	assert(d.streams[0].mirrored == 1);
	assert(strcmp(d.streams[0].title, "The Beatles - Help!") == 0);
	assert(strcmp(d.streams[0].source_label, "the Radio Caroline main channel") == 0);
	assert(d.streams[0].fb_active_info == 1);
	assert(d.streams[0].fb_on_air == 0);
	assert(d.streams[0].fb_level_db < -60.0);
	assert(strcmp(d.streams[1].cfg.id, "flashback") == 0);

	/* Verify /status JSON includes parent object */
	size_t len = 0;
	char *out = rp_status_build_all(&d, &len);
	assert(out != NULL);
	assert(strstr(out, "\"role\":\"cpe\"") != NULL);
	assert(strstr(out, "\"parent\":{\"url\":\"http://192.168.1.1:2469\",\"state\":\"ok\"") != NULL);
	free(out);

	/* Unreachable parent updates state cleanly */
	rp_parent_apply_status(&d, NULL, 0);
	assert(strcmp(d.parent_state, "unreachable") == 0);

	for (int i = 0; i < d.num_streams; i++) {
		pthread_mutex_destroy(&d.streams[i].meta_lock);
		pthread_mutex_destroy(&d.streams[i].ring.lock);
	}
	tests_run++;
	printf("  [PASS] test_parent_status_mirroring\n");
}


static void test_uci_restage_and_delta_overlay(void)
{
	char cmd[256];
	int level = 3;
	int deleted = 0;
	char dir[] = "/tmp/rp-uci-test-XXXXXX";
	char confdir[256];
	char savedir[256];
	char path[320];
	FILE *f;
	int got = -1;

	assert(rp_uci_restage_command("-radioproxy.setup.hostname", cmd, sizeof(cmd)) == 0);
	assert(strcmp(cmd, "delete radioproxy.setup.hostname") == 0);

	assert(rp_uci_restage_command("radioproxy.north.alias+='extra'", cmd, sizeof(cmd)) == 0);
	assert(strcmp(cmd, "add_list radioproxy.north.alias='extra'") == 0);

	assert(rp_uci_restage_command("radioproxy.north.alias-='extra'", cmd, sizeof(cmd)) == 0);
	assert(strcmp(cmd, "del_list radioproxy.north.alias='extra'") == 0);

	assert(rp_uci_restage_command("radioproxy.setup.port='2470'", cmd, sizeof(cmd)) == 0);
	assert(strcmp(cmd, "set radioproxy.setup.port='2470'") == 0);

	assert(rp_uci_restage_command("radioproxy.setup.idle_timeout='45'", cmd, sizeof(cmd)) == 0);
	assert(strcmp(cmd, "set radioproxy.setup.idle_timeout='45'") == 0);
	assert(strstr(cmd, "''") == NULL);

	assert(rp_uci_change_is_option("radioproxy.setup.debuglevel='1'", "radioproxy.setup.debuglevel") == 1);
	assert(rp_uci_change_is_option("-radioproxy.setup.debuglevel", "radioproxy.setup.debuglevel") == 1);
	assert(rp_uci_change_is_option("radioproxy.setup.debuglevel_extra='1'", "radioproxy.setup.debuglevel") == 0);
	assert(rp_uci_change_is_option("radioproxy.setup.port='2469'", "radioproxy.setup.debuglevel") == 0);

	rp_uci_apply_delta_debuglevel("radioproxy.setup.debuglevel='1'", &level, &deleted);
	assert(level == 1 && deleted == 0);
	rp_uci_apply_delta_debuglevel("radioproxy.setup.debuglevel='2'", &level, &deleted);
	assert(level == 2 && deleted == 0);
	rp_uci_apply_delta_debuglevel("radioproxy.setup.debuglevel=2", &level, &deleted);
	assert(level == 2 && deleted == 0);
	rp_uci_apply_delta_debuglevel("radioproxy.setup.port='2470'", &level, &deleted);
	assert(level == 2);
	rp_uci_apply_delta_debuglevel("-radioproxy.setup.debuglevel", &level, &deleted);
	assert(level == 3 && deleted == 1);
	rp_uci_apply_delta_debuglevel("radioproxy.setup.debuglevel='9'", &level, &deleted);
	assert(level == 3);

	assert(rp_debuglevel_clamp(-4) == 0);
	assert(rp_debuglevel_clamp(8) == 3);
	assert(rp_debuglevel_parse("2", &got) == 0 && got == 2);
	assert(rp_debuglevel_parse("4", &got) != 0);
	assert(rp_debuglevel_parse("nope", &got) != 0);

	assert(mkdtemp(dir) != NULL);
	snprintf(confdir, sizeof(confdir), "%s/config", dir);
	snprintf(savedir, sizeof(savedir), "%s/saved", dir);
	assert(mkdir(confdir, 0755) == 0);
	assert(mkdir(savedir, 0755) == 0);

	snprintf(path, sizeof(path), "%s/radioproxy", confdir);
	f = fopen(path, "w");
	assert(f != NULL);
	fprintf(f, "config radioproxy 'setup'\n\toption debuglevel '1'\n");
	fclose(f);

	setenv("RP_UCI_SAVEDIR", savedir, 1);
	assert(rp_debuglevel_effective(confdir, &got) == 0);
	assert(got == 1);

	snprintf(path, sizeof(path), "%s/radioproxy", savedir);
	f = fopen(path, "w");
	assert(f != NULL);
	fprintf(f, "radioproxy.setup.debuglevel='2'\n");
	fclose(f);
	assert(rp_debuglevel_effective(confdir, &got) == 0);
	assert(got == 2);

	f = fopen(path, "w");
	assert(f != NULL);
	fprintf(f, "-radioproxy.setup.debuglevel\n");
	fclose(f);
	assert(rp_debuglevel_effective(confdir, &got) == 0);
	assert(got == 3);

	unsetenv("RP_UCI_SAVEDIR");
	tests_run++;
	printf("  [PASS] test_uci_restage_and_delta_overlay\n");
}

int main(void)
{
	printf("Running radioproxy unit tests...\n");
	test_ring_wraparound_and_eviction();
	test_icy_stripper_byte_by_byte();
	test_config_and_status_json();
	test_mp3_silence_detector();
	test_parent_status_mirroring();
	test_uci_restage_and_delta_overlay();
	printf("All %d unit tests passed.\n", tests_run);
	return 0;
}
