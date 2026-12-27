/*
 * radioproxy UCI helpers: staged debuglevel and single-option commits.
 * Follows the mesh11sd staged-UCI pattern (standard /tmp/.uci deltas, no uci -t).
 * Copyright (C) 2026 Rob White <rob@blue-wave.net>
 * SPDX-License-Identifier: GPL-2.0-only
 */
#include <ctype.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>

#include "radioproxy.h"

#define RP_UCI_CHANGES_MAX 16384

int rp_debuglevel_clamp(int level)
{
	if (level < 0) {
		return 0;
	}
	if (level > 3) {
		return 3;
	}
	return level;
}

int rp_debuglevel_parse(const char *text, int *out)
{
	char *end = NULL;
	long v;

	if (text == NULL || out == NULL) {
		return -1;
	}
	while (*text && isspace((unsigned char)*text)) {
		text++;
	}
	if (*text == '\0') {
		return -1;
	}
	errno = 0;
	v = strtol(text, &end, 10);
	if (errno != 0 || end == text) {
		return -1;
	}
	while (*end && isspace((unsigned char)*end)) {
		end++;
	}
	if (*end != '\0' || v < 0 || v > 3) {
		return -1;
	}
	*out = (int)v;
	return 0;
}

static char poll_confdir[256];

void rp_debuglevel_set_confdir(const char *confdir)
{
	if (confdir == NULL || confdir[0] == '\0') {
		poll_confdir[0] = '\0';
		return;
	}
	snprintf(poll_confdir, sizeof(poll_confdir), "%s", confdir);
}

const char *rp_debuglevel_confdir(void)
{
	return poll_confdir[0] ? poll_confdir : NULL;
}

static const char *savedir_path(void)
{
	const char *env = getenv("RP_UCI_SAVEDIR");
	if (env != NULL && env[0] != '\0') {
		return env;
	}
	return "/tmp/.uci";
}

static void copy_unquoted(const char *src, char *out, size_t cap)
{
	size_t o = 0;

	if (cap == 0) {
		return;
	}
	while (*src && isspace((unsigned char)*src)) {
		src++;
	}
	if (*src == '\'' || *src == '"') {
		char q = *src++;
		while (*src && *src != q && o + 1 < cap) {
			if (q == '\'' && src[0] == '\'' && src[1] == '\\' &&
			    src[2] == '\'' && src[3] == '\'') {
				out[o++] = '\'';
				src += 4;
				continue;
			}
			out[o++] = *src++;
		}
	} else {
		while (*src && !isspace((unsigned char)*src) && o + 1 < cap) {
			out[o++] = *src++;
		}
	}
	out[o] = '\0';
}

/*
 * Overlay one saved-delta line onto debuglevel.
 * Delta lines look like:
 *   radioproxy.setup.debuglevel='2'
 *   -radioproxy.setup.debuglevel
 *   -radioproxy.setup
 */
void rp_uci_apply_delta_debuglevel(const char *line, int *level, int *deleted)
{
	const char *p = line;
	const char *eq;
	char value[32];

	if (line == NULL || level == NULL || deleted == NULL) {
		return;
	}
	while (*p && isspace((unsigned char)*p)) {
		p++;
	}
	if (*p == '-') {
		p++;
		if (strcmp(p, "radioproxy.setup.debuglevel") == 0 ||
		    strcmp(p, "radioproxy.setup") == 0) {
			*level = 3;
			*deleted = 1;
		}
		return;
	}
	if (*p == '+' || *p == '@' || *p == '^' || *p == '|' || *p == '~') {
		return;
	}
	eq = strchr(p, '=');
	if (eq == NULL) {
		return;
	}
	if ((size_t)(eq - p) == strlen("radioproxy.setup.debuglevel") &&
	    strncmp(p, "radioproxy.setup.debuglevel", (size_t)(eq - p)) == 0) {
		copy_unquoted(eq + 1, value, sizeof(value));
		*level = rp_debuglevel_clamp(atoi(value));
		*deleted = 0;
	}
}

static int overlay_delta_file(const char *path, int *level)
{
	FILE *f;
	char line[1024];
	int deleted = 0;

	f = fopen(path, "r");
	if (f == NULL) {
		if (errno == ENOENT) {
			return 0;
		}
		return -1;
	}
	while (fgets(line, sizeof(line), f) != NULL) {
		size_t n = strlen(line);
		while (n > 0 && (line[n - 1] == '\n' || line[n - 1] == '\r')) {
			line[--n] = '\0';
		}
		rp_uci_apply_delta_debuglevel(line, level, &deleted);
	}
	fclose(f);
	(void)deleted;
	return 0;
}

int rp_debuglevel_effective(const char *confdir, int *out)
{
	struct rp_config cfg;
	char path[512];
	char delta[512];
	const char *dir = (confdir != NULL && confdir[0] != '\0') ? confdir : "/etc/config";
	int level;

	if (out == NULL) {
		return -1;
	}

	rp_config_defaults(&cfg);
	snprintf(path, sizeof(path), "%s/radioproxy", dir);
	if (rp_config_parse_file(&cfg, path) != 0) {
		if (access(path, F_OK) == 0) {
			return -1;
		}
		/* No config file: built-in default. */
	}
	level = rp_debuglevel_clamp(cfg.debuglevel);

	snprintf(delta, sizeof(delta), "%s/radioproxy", savedir_path());
	if (overlay_delta_file(delta, &level) != 0) {
		return -1;
	}
	*out = level;
	return 0;
}

int rp_uci_change_is_option(const char *line, const char *tuple)
{
	const char *t;
	size_t tlen;

	if (line == NULL || tuple == NULL || line[0] == '\0') {
		return 0;
	}
	t = (line[0] == '-') ? line + 1 : line;
	tlen = strlen(tuple);
	return strncmp(t, tuple, tlen) == 0 && (t[tlen] == '=' || t[tlen] == '\0');
}

int rp_uci_restage_command(const char *line, char *out, size_t cap)
{
	const char *op;

	if (line == NULL || out == NULL || cap == 0 || line[0] == '\0') {
		return -1;
	}
	if (line[0] == '-') {
		snprintf(out, cap, "delete %s", line + 1);
	} else if ((op = strstr(line, "+=")) != NULL) {
		snprintf(out, cap, "add_list %.*s=%s", (int)(op - line), line, op + 2);
	} else if ((op = strstr(line, "-=")) != NULL) {
		snprintf(out, cap, "del_list %.*s=%s", (int)(op - line), line, op + 2);
	} else {
		snprintf(out, cap, "set %s", line);
	}
	return 0;
}

static int valid_uci_name(const char *s)
{
	size_t i;

	if (s == NULL || s[0] == '\0' || strlen(s) > 64) {
		return 0;
	}
	for (i = 0; s[i] != '\0'; i++) {
		unsigned char c = (unsigned char)s[i];
		if (!(isalnum(c) || c == '_' || c == '-' || c == '.')) {
			return 0;
		}
	}
	return 1;
}

static int run_cmd(char *const argv[], const char *stdin_data, char *out, size_t out_cap)
{
	int inpipe[2] = { -1, -1 };
	int outpipe[2] = { -1, -1 };
	pid_t pid;
	int status;
	size_t used = 0;

	if (out != NULL && out_cap > 0) {
		out[0] = '\0';
	}
	if (pipe(outpipe) != 0) {
		return -1;
	}
	if (stdin_data != NULL && pipe(inpipe) != 0) {
		close(outpipe[0]);
		close(outpipe[1]);
		return -1;
	}

	pid = fork();
	if (pid < 0) {
		close(outpipe[0]);
		close(outpipe[1]);
		if (inpipe[0] >= 0) {
			close(inpipe[0]);
			close(inpipe[1]);
		}
		return -1;
	}
	if (pid == 0) {
		if (stdin_data != NULL) {
			dup2(inpipe[0], STDIN_FILENO);
			close(inpipe[0]);
			close(inpipe[1]);
		}
		dup2(outpipe[1], STDOUT_FILENO);
		close(outpipe[0]);
		close(outpipe[1]);
		execvp(argv[0], argv);
		_exit(127);
	}

	close(outpipe[1]);
	if (stdin_data != NULL) {
		size_t len = strlen(stdin_data);
		size_t off = 0;
		close(inpipe[0]);
		while (off < len) {
			ssize_t n = write(inpipe[1], stdin_data + off, len - off);
			if (n < 0) {
				if (errno == EINTR) {
					continue;
				}
				break;
			}
			off += (size_t)n;
		}
		close(inpipe[1]);
	}

	if (out != NULL && out_cap > 0) {
		for (;;) {
			char buf[512];
			ssize_t n = read(outpipe[0], buf, sizeof(buf));
			if (n < 0) {
				if (errno == EINTR) {
					continue;
				}
				break;
			}
			if (n == 0) {
				break;
			}
			if (used + 1 < out_cap) {
				size_t room = out_cap - 1 - used;
				size_t copy = (size_t)n < room ? (size_t)n : room;
				memcpy(out + used, buf, copy);
				used += copy;
				out[used] = '\0';
			}
		}
	} else {
		char buf[512];
		while (read(outpipe[0], buf, sizeof(buf)) > 0) {
			/* discard */
		}
	}
	close(outpipe[0]);

	while (waitpid(pid, &status, 0) < 0) {
		if (errno != EINTR) {
			return -1;
		}
	}
	if (!WIFEXITED(status) || WEXITSTATUS(status) != 0) {
		return -1;
	}
	return 0;
}

static void make_delta_readable(const char *package)
{
	char path[256];
	struct stat st;
	const char *dir = savedir_path();

	if (stat(dir, &st) == 0 && S_ISDIR(st.st_mode) && (st.st_mode & 0111) != 0111) {
		chmod(dir, (st.st_mode & 07777) | 0111);
	}
	snprintf(path, sizeof(path), "%s/%s", dir, package);
	if (access(path, F_OK) == 0) {
		chmod(path, 0644);
	}
}

static void restore_radioproxy_config_mode(const char *package)
{
	if (strcmp(package, "radioproxy") != 0) {
		return;
	}
	{
		char *chgrp_argv[] = { "chgrp", "radioproxy", "/etc/config/radioproxy", NULL };
		run_cmd(chgrp_argv, NULL, NULL, 0);
	}
	chmod("/etc/config/radioproxy", 0640);
}

static int quote_uci_value(const char *value, char *out, size_t cap)
{
	size_t o = 0;
	size_t i;

	if (cap < 3) {
		return -1;
	}
	out[o++] = '\'';
	for (i = 0; value[i] != '\0'; i++) {
		if (value[i] == '\'') {
			if (o + 4 >= cap) {
				return -1;
			}
			out[o++] = '\'';
			out[o++] = '\\';
			out[o++] = '\'';
			out[o++] = '\'';
		} else {
			if (o + 1 >= cap) {
				return -1;
			}
			out[o++] = value[i];
		}
	}
	if (o + 2 > cap) {
		return -1;
	}
	out[o++] = '\'';
	out[o] = '\0';
	return 0;
}

int rp_uci_stage_option(const char *package, const char *section,
			const char *option, const char *value)
{
	char tuple[192];
	char quoted[512];
	char assign[768];
	char *argv[4];

	if (!valid_uci_name(package) || !valid_uci_name(section) ||
	    !valid_uci_name(option) || value == NULL) {
		return -1;
	}
	if (quote_uci_value(value, quoted, sizeof(quoted)) != 0) {
		return -1;
	}
	snprintf(tuple, sizeof(tuple), "%s.%s.%s", package, section, option);
	snprintf(assign, sizeof(assign), "%s=%s", tuple, quoted);
	argv[0] = "uci";
	argv[1] = "set";
	argv[2] = assign;
	argv[3] = NULL;
	if (run_cmd(argv, NULL, NULL, 0) != 0) {
		return -1;
	}
	make_delta_readable(package);
	return 0;
}

int rp_uci_commit_option(const char *package, const char *section,
			 const char *option, const char *value)
{
	char changes[RP_UCI_CHANGES_MAX];
	char tuple[192];
	char batch[RP_UCI_CHANGES_MAX + 4096];
	char *argv_changes[4];
	char *argv_revert[4];
	char *argv_commit[4];
	char *argv_batch[3];
	char *cursor;
	char *line;
	size_t used = 0;
	int rc;

	if (!valid_uci_name(package) || !valid_uci_name(section) ||
	    !valid_uci_name(option) || value == NULL) {
		return -1;
	}
	snprintf(tuple, sizeof(tuple), "%s.%s.%s", package, section, option);

	argv_changes[0] = "uci";
	argv_changes[1] = "changes";
	argv_changes[2] = (char *)package;
	argv_changes[3] = NULL;
	changes[0] = '\0';
	if (run_cmd(argv_changes, NULL, changes, sizeof(changes)) != 0) {
		/* No pending changes is not fatal; treat as empty. */
		changes[0] = '\0';
	}

	argv_revert[0] = "uci";
	argv_revert[1] = "revert";
	argv_revert[2] = (char *)package;
	argv_revert[3] = NULL;
	run_cmd(argv_revert, NULL, NULL, 0);

	if (rp_uci_stage_option(package, section, option, value) != 0) {
		return -1;
	}

	argv_commit[0] = "uci";
	argv_commit[1] = "commit";
	argv_commit[2] = (char *)package;
	argv_commit[3] = NULL;
	rc = run_cmd(argv_commit, NULL, NULL, 0);
	restore_radioproxy_config_mode(package);

	batch[0] = '\0';
	cursor = changes;
	while ((line = strsep(&cursor, "\n")) != NULL) {
		char cmd[1024];
		size_t n = strlen(line);
		while (n > 0 && (line[n - 1] == '\r')) {
			line[--n] = '\0';
		}
		if (line[0] == '\0') {
			continue;
		}
		if (rp_uci_change_is_option(line, tuple)) {
			continue;
		}
		if (rp_uci_restage_command(line, cmd, sizeof(cmd)) != 0) {
			continue;
		}
		n = strlen(cmd);
		if (used + n + 2 >= sizeof(batch)) {
			break;
		}
		memcpy(batch + used, cmd, n);
		used += n;
		batch[used++] = '\n';
		batch[used] = '\0';
	}
	if (used > 0) {
		argv_batch[0] = "uci";
		argv_batch[1] = "batch";
		argv_batch[2] = NULL;
		run_cmd(argv_batch, batch, NULL, 0);
		make_delta_readable(package);
	}
	return rc;
}
