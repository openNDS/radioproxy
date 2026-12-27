/*
 * radioproxy logging: dedicated log file + syslog for ERR/NOTICE only,
 * matching mesh11sd, apmond and opennds.
 * Copyright (C) 2026 Rob White <rob@blue-wave.net>
 * SPDX-License-Identifier: GPL-2.0-only
 */
#include <errno.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <syslog.h>
#include <time.h>
#include <unistd.h>

#include "radioproxy.h"

static pthread_mutex_t log_lock = PTHREAD_MUTEX_INITIALIZER;
static char log_file[256];
static int log_file_ok;
static int log_debuglevel = 3;
static int log_max_entries = 500;
static int log_listeners_on = 1;
static int log_lines;
static unsigned long entry_num;

/* Deduplication state */
static char last_msg[512];
static enum rp_log_level last_level;
static unsigned long repeat_count;
static time_t last_flush_time;

static int is_mountpoint(const char *path)
{
	FILE *f = fopen("/proc/mounts", "r");
	char line[512];
	int found = 0;

	if (f == NULL) {
		return 0;
	}
	while (fgets(line, sizeof(line), f) != NULL) {
		char dev[256], dir[256];
		if (sscanf(line, "%255s %255s", dev, dir) == 2 &&
		    strcmp(dir, path) == 0) {
			found = 1;
			break;
		}
	}
	fclose(f);
	return found;
}

static int count_lines(const char *path)
{
	FILE *f = fopen(path, "r");
	int c, n = 0;

	if (f == NULL) {
		return 0;
	}
	while ((c = fgetc(f)) != EOF) {
		if (c == '\n') {
			n++;
		}
	}
	fclose(f);
	return n;
}

static void trim_log_file(void)
{
	FILE *in, *out;
	char tmp[280];
	char line[1024];
	int keep = (log_max_entries * 4) / 5;
	int skip;

	if (keep < 10) {
		keep = 10;
	}
	skip = log_lines - keep;
	if (skip <= 0) {
		return;
	}
	snprintf(tmp, sizeof(tmp), "%s.tmp", log_file);
	in = fopen(log_file, "r");
	if (in == NULL) {
		return;
	}
	out = fopen(tmp, "w");
	if (out == NULL) {
		fclose(in);
		return;
	}
	int kept = 0;
	while (fgets(line, sizeof(line), in) != NULL) {
		if (skip > 0) {
			skip--;
			continue;
		}
		fputs(line, out);
		kept++;
	}
	fclose(in);
	fclose(out);
	if (rename(tmp, log_file) == 0) {
		log_lines = kept;
	} else {
		unlink(tmp);
	}
}

int rp_log_path(const struct rp_config *cfg, char *path, size_t path_len,
		char *reason, size_t reason_len, int create)
{
	char mp[128];
	char dir[192];
	size_t len;

	snprintf(mp, sizeof(mp), "%s",
		 (cfg != NULL && cfg->log_mountpoint[0] != '\0') ?
		 cfg->log_mountpoint : "/tmp");
	len = strlen(mp);
	while (len > 1 && mp[len - 1] == '/') {
		mp[--len] = '\0';
	}
	if (len == 0) {
		snprintf(mp, sizeof(mp), "/tmp");
	}

	if (reason != NULL && reason_len > 0) {
		reason[0] = '\0';
	}

	if (strcmp(mp, "/tmp") != 0) {
		if (!is_mountpoint(mp)) {
			if (reason != NULL && reason_len > 0) {
				snprintf(reason, reason_len,
					 "Log location [ %s ] is NOT a mountpoint - logging disabled",
					 mp);
			}
			return -1;
		}
		snprintf(dir, sizeof(dir), "%s/radioproxy", mp);
		if (create && mkdir(dir, 0755) != 0 && errno != EEXIST) {
			if (reason != NULL && reason_len > 0) {
				snprintf(reason, reason_len,
					 "log_mountpoint [ %s ] not writable - falling back to /tmp",
					 mp);
			}
			snprintf(mp, sizeof(mp), "/tmp");
		}
	}

	snprintf(dir, sizeof(dir), "%s/radioproxy", mp);
	if (create) {
		mkdir(dir, 0755);
	}
	snprintf(path, path_len, "%s/radioproxy_log.log", dir);
	return 0;
}

static const char *level_name(enum rp_log_level level)
{
	switch (level) {
	case RP_LOG_ERR:    return "err";
	case RP_LOG_NOTICE: return "notice";
	case RP_LOG_INFO:   return "info";
	case RP_LOG_DEBUG:  return "debug";
	}
	return "info";
}

static void write_file_line(enum rp_log_level level, const char *msg)
{
	FILE *f;
	time_t now;
	struct tm tm_now;
	char ts[32];

	if (!log_file_ok) {
		return;
	}
	now = time(NULL);
	localtime_r(&now, &tm_now);
	strftime(ts, sizeof(ts), "%Y-%m-%d %H:%M:%S", &tm_now);

	f = fopen(log_file, "a");
	if (f == NULL) {
		return;
	}
	entry_num++;
	fprintf(f, "%s daemon.%s radioproxy: [%lu] %s\n",
		ts, level_name(level), entry_num, msg);
	fclose(f);
	log_lines++;

	if (log_max_entries > 0 && log_lines > log_max_entries) {
		trim_log_file();
	}
}

static void emit_syslog(enum rp_log_level level, const char *msg)
{
	/* Keep syslog unspammed: only ERR and NOTICE go to syslog */
	if (level == RP_LOG_ERR) {
		syslog(LOG_ERR, "%s", msg);
	} else if (level == RP_LOG_NOTICE) {
		syslog(LOG_NOTICE, "%s", msg);
	}
}

static void flush_repeats_locked(void)
{
	if (repeat_count > 0) {
		char buf[128];
		snprintf(buf, sizeof(buf), "previous message repeated %lu time%s",
			 repeat_count, repeat_count == 1 ? "" : "s");
		write_file_line(last_level, buf);
		emit_syslog(last_level, buf);
		repeat_count = 0;
	}
}

void rp_log_init(const struct rp_config *cfg)
{
	char reason[256];

	pthread_mutex_lock(&log_lock);
	openlog("radioproxy", LOG_PID, LOG_DAEMON);
	if (cfg != NULL) {
		log_debuglevel = cfg->debuglevel;
		log_max_entries = cfg->max_log_entries > 0 ? cfg->max_log_entries : 500;
		log_listeners_on = cfg->log_listeners;
	}
	if (rp_log_path(cfg, log_file, sizeof(log_file), reason, sizeof(reason), 1) == 0) {
		log_file_ok = 1;
		log_lines = count_lines(log_file);
		if (reason[0] != '\0') {
			write_file_line(RP_LOG_NOTICE, reason);
			emit_syslog(RP_LOG_NOTICE, reason);
		}
	} else {
		log_file_ok = 0;
		syslog(LOG_ERR, "%s", reason);
	}
	last_msg[0] = '\0';
	repeat_count = 0;
	last_flush_time = time(NULL);
	pthread_mutex_unlock(&log_lock);
}

void rp_log_set_level(int level)
{
	pthread_mutex_lock(&log_lock);
	log_debuglevel = rp_debuglevel_clamp(level);
	pthread_mutex_unlock(&log_lock);
}

void rp_log_close(void)
{
	pthread_mutex_lock(&log_lock);
	flush_repeats_locked();
	closelog();
	pthread_mutex_unlock(&log_lock);
}

void rp_log(enum rp_log_level level, const char *fmt, ...)
{
	char msg[512];
	va_list ap;
	time_t now;

	va_start(ap, fmt);
	vsnprintf(msg, sizeof(msg), fmt, ap);
	va_end(ap);

	pthread_mutex_lock(&log_lock);
	if ((int)level > log_debuglevel) {
		pthread_mutex_unlock(&log_lock);
		return;
	}

	now = time(NULL);
	if (strcmp(msg, last_msg) == 0 && level == last_level) {
		repeat_count++;
		if (now - last_flush_time >= 300) {
			flush_repeats_locked();
			last_flush_time = now;
		}
		pthread_mutex_unlock(&log_lock);
		return;
	}

	flush_repeats_locked();
	snprintf(last_msg, sizeof(last_msg), "%s", msg);
	last_level = level;
	last_flush_time = now;

	write_file_line(level, msg);
	emit_syslog(level, msg);
	pthread_mutex_unlock(&log_lock);
}

void rp_log_listener(const char *stream_id, const char *addr,
		     long duration_sec, uint64_t bytes_sent)
{
	char msg[256];

	pthread_mutex_lock(&log_lock);
	if (!log_listeners_on || !log_file_ok) {
		pthread_mutex_unlock(&log_lock);
		return;
	}
	flush_repeats_locked();
	snprintf(msg, sizeof(msg),
		 "listener stream=%s client=%s duration=%lds bytes=%llu",
		 stream_id, addr, duration_sec, (unsigned long long)bytes_sent);
	/* Listener logs go to radioproxy's own log file only (never spam syslog) */
	write_file_line(RP_LOG_INFO, msg);
	pthread_mutex_unlock(&log_lock);
}

int rp_cli_read_log(const struct rp_config *cfg, int follow)
{
	char path[256];
	char reason[256];
	FILE *f;
	char buf[1024];

	if (rp_log_path(cfg, path, sizeof(path), reason, sizeof(reason), 0) != 0) {
		fprintf(stderr, "%s\n", reason);
		return 1;
	}
	f = fopen(path, "r");
	if (f == NULL) {
		fprintf(stderr, "No log file at %s\n", path);
		return 1;
	}

	for (;;) {
		while (fgets(buf, sizeof(buf), f) != NULL) {
			fputs(buf, stdout);
		}
		fflush(stdout);
		if (!follow) {
			break;
		}
		clearerr(f);
		usleep(250000);
		/* Handle log trim/rotation via rename */
		struct stat st_cur, st_path;
		if (fstat(fileno(f), &st_cur) == 0 && stat(path, &st_path) == 0 &&
		    (st_cur.st_ino != st_path.st_ino || st_path.st_size < ftell(f))) {
			fclose(f);
			f = fopen(path, "r");
			if (f == NULL) {
				break;
			}
		}
	}
	if (f != NULL) {
		fclose(f);
	}
	return 0;
}
