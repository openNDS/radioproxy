/*
 * radioproxy: on-demand internet radio stream proxy daemon
 * Copyright (C) 2026 Rob White <rob@blue-wave.net>
 * SPDX-License-Identifier: GPL-2.0-only
 */
#ifndef RADIOPROXY_H
#define RADIOPROXY_H

#include <pthread.h>
#include <stddef.h>
#include <stdint.h>
#include <sys/types.h>
#include <time.h>

#ifndef RADIOPROXY_VERSION
#define RADIOPROXY_VERSION "1.0.0beta"
#endif
#ifndef RADIOPROXY_PACKAGE_VERSION
#define RADIOPROXY_PACKAGE_VERSION "1.0.0_beta-r1"
#endif
#ifndef RADIOPROXY_BUILD_COMMIT
#define RADIOPROXY_BUILD_COMMIT "dev"
#endif

#define RADIOPROXY_DEFAULT_PORT 2469
#define RADIOPROXY_MAX_STREAMS 32
#define RADIOPROXY_TITLE_MAX 512
#define RADIOPROXY_ID_MAX 64

enum rp_log_level {
	RP_LOG_ERR = 0,
	RP_LOG_NOTICE = 1,
	RP_LOG_INFO = 2,
	RP_LOG_DEBUG = 3
};

enum rp_stream_state {
	STREAM_IDLE = 0,
	STREAM_CONNECTING,
	STREAM_PLAYING,
	STREAM_RECONNECTING,
	STREAM_UNAVAILABLE
};

enum rp_ring_rc {
	RING_OK = 0,
	RING_WAIT = 1,
	RING_EVICTED = 2
};

/* ---------- Ring buffer ---------- */

struct rp_ring {
	uint8_t *buf;
	size_t size;
	uint64_t head;      /* total bytes ever written (absolute offset) */
	uint64_t tail;      /* oldest byte still valid in buf */
	pthread_mutex_t lock;
};

int rp_ring_init(struct rp_ring *r, size_t size);
void rp_ring_free(struct rp_ring *r);
int rp_ring_alloc_buf(struct rp_ring *r, size_t size);
void rp_ring_release_buf(struct rp_ring *r);
void rp_ring_reset(struct rp_ring *r);
void rp_ring_write(struct rp_ring *r, const uint8_t *data, size_t len);
enum rp_ring_rc rp_ring_read(struct rp_ring *r, uint64_t *cursor, uint8_t *out,
			     size_t max_len, size_t *out_len);
uint64_t rp_ring_start_cursor(struct rp_ring *r, size_t burst_bytes);

/* ---------- ICY metadata stripper & parser ---------- */

typedef void (*rp_icy_audio_cb)(const uint8_t *data, size_t len, void *ctx);
typedef void (*rp_icy_title_cb)(const char *title, const char *url, void *ctx);

struct rp_icy {
	size_t metaint;        /* 0 = no ICY metadata interleaved */
	size_t audio_rem;      /* audio bytes remaining before length byte */
	int state;             /* 0 = audio, 1 = meta_len, 2 = meta_body */
	size_t meta_rem;       /* metadata bytes remaining in current block */
	size_t meta_pos;
	uint8_t meta_buf[4096]; /* max ICY metadata block is 255 * 16 = 4080 */
	rp_icy_audio_cb on_audio;
	rp_icy_title_cb on_title;
	void *ctx;
};

void rp_icy_init(struct rp_icy *icy, size_t metaint,
		 rp_icy_audio_cb on_audio, rp_icy_title_cb on_title, void *ctx);
void rp_icy_feed(struct rp_icy *icy, const uint8_t *data, size_t len);
void rp_icy_parse_metadata(const uint8_t *buf, size_t len,
			   char *title_out, size_t title_cap,
			   char *url_out, size_t url_cap);

/* ---------- MP3 peak level meter (minimp3) ---------- */

struct rp_mp3_meter;

struct rp_mp3_meter *rp_mp3_meter_create(void);
void rp_mp3_meter_destroy(struct rp_mp3_meter *m);
void rp_mp3_meter_reset_window(struct rp_mp3_meter *m);
void rp_mp3_meter_feed(struct rp_mp3_meter *m, const uint8_t *data, size_t len);
void rp_mp3_meter_flush(struct rp_mp3_meter *m);
int rp_mp3_meter_duration_ms(const struct rp_mp3_meter *m);
int rp_mp3_meter_frames(const struct rp_mp3_meter *m);
double rp_mp3_meter_peak_db(const struct rp_mp3_meter *m);

/* ---------- Configuration ---------- */

struct rp_stream_cfg {
	char id[RADIOPROXY_ID_MAX];
	int enabled;
	char name[128];
	char tab[64];
	char url[512];
	char fallback_url[512];
	char fallback_mode[16];
	char fallback_label[128];
	int probe_interval;
	int probe_seconds;
	int silence_threshold;
	char expect_name[128];
	char banner[256];
	char banner_alt[128];
	int order;
};

struct rp_config {
	int enabled;
	int port;
	char bind[64];
	char hostname[128];
	int max_clients;
	int idle_timeout;
	int ring_buffer_kb;
	int burst_kb;
	int client_timeout;
	int connect_timeout;
	int stall_timeout;
	int reconnect_max;
	int tls_verify;
	char parent[256];
	int parent_mirror;
	int parent_refresh;
	char parent_fallback[16];
	int max_hops;
	int status_show_urls;
	char ui_title[128];
	char ui_kicker[128];
	char ui_footer[128];
	char ui_default_stream[RADIOPROXY_ID_MAX];
	char ui_clock_tz[64];
	char www_root[256];
	int log_listeners;
	int debuglevel;
	char log_mountpoint[128];
	int max_log_entries;

	struct rp_stream_cfg streams[RADIOPROXY_MAX_STREAMS];
	int num_streams;
};

void rp_config_defaults(struct rp_config *cfg);
int rp_config_load(struct rp_config *cfg, const char *confdir);
int rp_config_parse_file(struct rp_config *cfg, const char *path);

int rp_debuglevel_clamp(int level);
int rp_debuglevel_parse(const char *text, int *out);
int rp_debuglevel_effective(const char *confdir, int *out);
void rp_debuglevel_set_confdir(const char *confdir);
const char *rp_debuglevel_confdir(void);
void rp_debuglevel_poll(const char *confdir);
void rp_uci_apply_delta_debuglevel(const char *line, int *level, int *deleted);
int rp_uci_change_is_option(const char *line, const char *tuple);
int rp_uci_restage_command(const char *line, char *out, size_t cap);
int rp_uci_stage_option(const char *package, const char *section,
			const char *option, const char *value);
int rp_uci_commit_option(const char *package, const char *section,
			const char *option, const char *value);

/* ---------- Parent /status mirroring ---------- */

struct rp_parent_stream {
	char id[RADIOPROXY_ID_MAX];
	char tab[64];
	char name[128];
	int order;
	char source[16];
	char source_label[128];
	char content_type[64];
	int bitrate;
	char icy_name[128];
	char icy_genre[128];
	char title[RADIOPROXY_TITLE_MAX];
	time_t title_updated;
	int has_banner;
	int has_fallback;
	char fb_mode[16];
	time_t fb_last_probe;
	double fb_level_db;
	int fb_on_air;
};

struct rp_daemon;

int rp_parent_parse_status(const char *json, struct rp_parent_stream *out, int max_out);
void rp_parent_apply_status(struct rp_daemon *d, const char *json, int ok);
void rp_parent_poll_inbox(void);

/* ---------- Runtime stream & client state ---------- */

struct MHD_Connection;
struct rp_stream;

struct rp_client {
	struct rp_stream *stream;
	struct MHD_Connection *conn;
	uint64_t cursor;
	int cursor_initialized;
	int suspended;
	int evicted;
	int ending;
	time_t connected_at;
	time_t last_progress;
	uint64_t bytes_sent;
	char addr[64];
	struct rp_client *next;
};

struct rp_stream {
	struct rp_stream_cfg cfg;
	struct rp_ring ring;
	int ring_allocated;
	int mirrored;
	int parent_has_banner;

	pthread_mutex_t meta_lock;
	enum rp_stream_state state;
	char source[16];          /* "primary", "fallback", "parent" */
	char source_label[128];
	char content_type[64];
	char icy_name[128];
	char icy_genre[128];
	int bitrate;
	char title[RADIOPROXY_TITLE_MAX];
	time_t title_updated;
	uint64_t bytes_in;
	uint32_t reconnects;

	/* Fallback / probe telemetry */
	int fb_active_info;
	time_t fb_last_probe;
	double fb_level_db;
	int fb_on_air;

	/* Managed on main thread */
	struct rp_client *clients;
	int listener_count;
	int upstream_wanted;
	int upstream_hops;        /* outgoing X-Radioproxy-Hops when pulling from parent */
	time_t idle_since;        /* 0 while listeners > 0 or stopped */
};

struct rp_daemon {
	struct rp_config cfg;
	struct rp_stream streams[RADIOPROXY_MAX_STREAMS];
	int num_streams;
	int total_listeners;
	time_t started_at;
	int wakeup_fd;            /* eventfd signalled by upstream worker */
	int shutting_down;

	/* Cascading parent state */
	char parent_state[16];    /* "connecting", "ok", "unreachable" */
	time_t parent_last_sync;
	pthread_mutex_t parent_inbox_lock;
	int parent_inbox_ready;
	int parent_inbox_ok;
	char *parent_inbox_json;
};

extern struct rp_daemon rp;

/* ---------- Logging ---------- */

void rp_log_init(const struct rp_config *cfg);
void rp_log_set_level(int level);
void rp_log_close(void);
void rp_log(enum rp_log_level level, const char *fmt, ...)
	__attribute__((format(printf, 2, 3)));
void rp_log_listener(const char *stream_id, const char *addr,
		     long duration_sec, uint64_t bytes_sent);
int rp_log_path(const struct rp_config *cfg, char *path, size_t path_len,
		char *reason, size_t reason_len, int create);
int rp_cli_read_log(const struct rp_config *cfg, int follow);

#define RP_ERR(fmt, ...)    rp_log(RP_LOG_ERR, fmt, ##__VA_ARGS__)
#define RP_NOTICE(fmt, ...) rp_log(RP_LOG_NOTICE, fmt, ##__VA_ARGS__)
#define RP_INFO(fmt, ...)   rp_log(RP_LOG_INFO, fmt, ##__VA_ARGS__)
#define RP_DEBUG(fmt, ...)  rp_log(RP_LOG_DEBUG, fmt, ##__VA_ARGS__)

/* ---------- Upstream worker ---------- */

int rp_upstream_init(void);
void rp_upstream_shutdown(void);
void rp_upstream_start(struct rp_stream *s);
void rp_upstream_stop(struct rp_stream *s);

/* ---------- Stream clients ---------- */

struct rp_stream *rp_find_stream(const char *id);
struct rp_client *rp_client_create(struct rp_stream *s,
				   struct MHD_Connection *conn,
				   const char *addr);
void rp_client_destroy(struct rp_client *c);
ssize_t rp_client_read_cb(void *cls, uint64_t pos, char *buf, size_t max);
void rp_client_free_cb(void *cls);
void rp_clients_wake_all(void);
void rp_clients_housekeeping(time_t now);
void rp_clients_begin_shutdown(void);

/* ---------- HTTP server & event loop ---------- */

int rp_http_init(void);
void rp_http_run(void);
void rp_http_stop_loop(void);
void rp_http_cleanup(void);

/* ---------- Status JSON ---------- */

char *rp_status_build_all(const struct rp_daemon *d, size_t *out_len);
char *rp_status_build_stream(const struct rp_daemon *d, const struct rp_stream *s,
			     size_t *out_len);
char *rp_status_build_listeners(const struct rp_daemon *d, size_t *out_len);

/* ---------- ubus (OpenWrt) ---------- */

int rp_ubus_init(void);
void rp_ubus_cleanup(void);
int rp_ubus_resolve_iface_ip(const char *iface, char *ip_out, size_t ip_cap);
int rp_ubus_resolve_iface_dev(const char *iface, char *dev_out, size_t dev_cap);

/* ---------- CLI ---------- */

int rp_cli_main(int argc, char **argv);

#endif /* RADIOPROXY_H */
