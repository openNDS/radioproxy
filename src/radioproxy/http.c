/*
 * radioproxy HTTP server: libmicrohttpd on uloop (OpenWrt) or epoll (host)
 * Copyright (C) 2026 Rob White <rob@blue-wave.net>
 * SPDX-License-Identifier: GPL-2.0-only
 */
#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <net/if.h>
#include <netinet/in.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/epoll.h>
#include <sys/eventfd.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#include <curl/curl.h>
#include <microhttpd.h>

#ifdef HAVE_OPENWRT
#include <libubox/uloop.h>
#endif

#include "radioproxy.h"

static struct MHD_Daemon *mhd;
static int listen_fd = -1;
static volatile int loop_running;

#ifdef HAVE_OPENWRT
static struct uloop_fd uloop_mhd_fd;
static struct uloop_fd uloop_wake_fd;
static struct uloop_timeout uloop_mhd_timer;
static struct uloop_timeout uloop_housekeeping_timer;
#endif

static void schedule_mhd_timeout(void);

void rp_debuglevel_poll(const char *confdir)
{
	static time_t last_poll;
	time_t now = time(NULL);
	int level;

	if (last_poll != 0 && now - last_poll < 2) {
		return;
	}
	last_poll = now;

	if (rp_debuglevel_effective(confdir != NULL ? confdir : rp_debuglevel_confdir(), &level) != 0) {
		return;
	}
	if (level != rp.cfg.debuglevel) {
		rp.cfg.debuglevel = level;
		rp_log_set_level(level);
		RP_NOTICE("debuglevel changed to %d", level);
	}
}


static int open_dual_stack_socket(int port, const char *netdev)
{
	struct sockaddr_in6 sin6;
	int fd, on = 1, off = 0, sndbuf = 32768;

	fd = socket(AF_INET6, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
	if (fd < 0) {
		return -1;
	}
	setsockopt(fd, IPPROTO_IPV6, IPV6_V6ONLY, &off, sizeof(off));
	setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &on, sizeof(on));
	setsockopt(fd, SOL_SOCKET, SO_SNDBUF, &sndbuf, sizeof(sndbuf));

	if (netdev != NULL && netdev[0] != '\0') {
		/* SO_BINDTODEVICE on an unbound socket needs no root since Linux 5.7 (OpenWrt 25.12 runs 6.12) */
		if (setsockopt(fd, SOL_SOCKET, SO_BINDTODEVICE,
			       netdev, (socklen_t)strlen(netdev)) != 0) {
			RP_NOTICE("SO_BINDTODEVICE(%s) failed: %s", netdev, strerror(errno));
			close(fd);
			return -1;
		}
	}

	memset(&sin6, 0, sizeof(sin6));
	sin6.sin6_family = AF_INET6;
	sin6.sin6_port = htons((uint16_t)port);
	sin6.sin6_addr = in6addr_any;

	if (bind(fd, (struct sockaddr *)&sin6, sizeof(sin6)) != 0 || listen(fd, 64) != 0) {
		RP_ERR("dual-stack bind([::]:%d%s%s) failed: %s",
		       port, netdev ? " dev " : "", netdev ? netdev : "", strerror(errno));
		close(fd);
		return -1;
	}
	RP_NOTICE("listening dual-stack on [::]:%d%s%s",
		  port, netdev ? " (device " : "", netdev ? netdev : "");
	return fd;
}

static int open_ipv4_socket(const char *ip_str, int port)
{
	struct sockaddr_in sin;
	int fd, on = 1, sndbuf = 32768;

	fd = socket(AF_INET, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
	if (fd < 0) {
		RP_ERR("socket(AF_INET) failed: %s", strerror(errno));
		return -1;
	}
	setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &on, sizeof(on));
	setsockopt(fd, SOL_SOCKET, SO_SNDBUF, &sndbuf, sizeof(sndbuf));

	memset(&sin, 0, sizeof(sin));
	sin.sin_family = AF_INET;
	sin.sin_port = htons((uint16_t)port);
	if (ip_str != NULL && ip_str[0] != '\0') {
		if (inet_pton(AF_INET, ip_str, &sin.sin_addr) != 1) {
			close(fd);
			return -1;
		}
	} else {
		sin.sin_addr.s_addr = htonl(INADDR_ANY);
	}

	if (bind(fd, (struct sockaddr *)&sin, sizeof(sin)) != 0 || listen(fd, 64) != 0) {
		RP_ERR("bind(%s:%d) failed: %s",
		       (ip_str && ip_str[0]) ? ip_str : "0.0.0.0", port, strerror(errno));
		close(fd);
		return -1;
	}
	RP_NOTICE("listening on %s:%d", (ip_str && ip_str[0]) ? ip_str : "0.0.0.0", port);
	return fd;
}

static int open_listen_socket(const char *bind_opt, int port, int *is_ipv6_out)
{
	struct sockaddr_in6 sin6;
	int fd, on = 1, sndbuf = 32768;

	*is_ipv6_out = 0;

	/* 1. "all", "::", or unset -> dual-stack [::]:port (IPv6 + IPv4) */
	if (bind_opt == NULL || bind_opt[0] == '\0' ||
	    strcmp(bind_opt, "all") == 0 || strcmp(bind_opt, "::") == 0) {
		fd = open_dual_stack_socket(port, NULL);
		if (fd >= 0) {
			*is_ipv6_out = 1;
			return fd;
		}
		return open_ipv4_socket(NULL, port);
	}

	/* 2. Literal IPv4 address */
	{
		struct in_addr addr4;
		if (inet_pton(AF_INET, bind_opt, &addr4) == 1) {
			return open_ipv4_socket(bind_opt, port);
		}
	}

	/* 3. Literal IPv6 address */
	memset(&sin6, 0, sizeof(sin6));
	if (inet_pton(AF_INET6, bind_opt, &sin6.sin6_addr) == 1) {
		fd = socket(AF_INET6, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
		if (fd < 0) return -1;
		setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &on, sizeof(on));
		setsockopt(fd, SOL_SOCKET, SO_SNDBUF, &sndbuf, sizeof(sndbuf));
		sin6.sin6_family = AF_INET6;
		sin6.sin6_port = htons((uint16_t)port);
		if (bind(fd, (struct sockaddr *)&sin6, sizeof(sin6)) != 0 || listen(fd, 64) != 0) {
			RP_ERR("bind([%s]:%d) failed: %s", bind_opt, port, strerror(errno));
			close(fd);
			return -1;
		}
		*is_ipv6_out = 1;
		RP_NOTICE("listening on [%s]:%d", bind_opt, port);
		return fd;
	}

	/* 4. Named OpenWrt logical interface (e.g. "lan") or Linux netdev (e.g. "br-lan") */
	{
		char dev[64] = "";
		if (rp_ubus_resolve_iface_dev(bind_opt, dev, sizeof(dev)) == 0 && dev[0] != '\0') {
			RP_INFO("resolved bind interface %s -> device %s", bind_opt, dev);
		} else if (if_nametoindex(bind_opt) != 0) {
			snprintf(dev, sizeof(dev), "%s", bind_opt);
		}
		if (dev[0] != '\0') {
			fd = open_dual_stack_socket(port, dev);
			if (fd >= 0) {
				*is_ipv6_out = 1;
				return fd;
			}
		}
		/* Fallback: IPv4 address from ubus, or dual-stack wildcard */
		char ip[64] = "";
		if (rp_ubus_resolve_iface_ip(bind_opt, ip, sizeof(ip)) == 0 && ip[0] != '\0') {
			return open_ipv4_socket(ip, port);
		}
		RP_NOTICE("could not resolve bind '%s', binding dual-stack [::]:%d", bind_opt, port);
		fd = open_dual_stack_socket(port, NULL);
		if (fd >= 0) {
			*is_ipv6_out = 1;
			return fd;
		}
		return open_ipv4_socket(NULL, port);
	}
}

static enum MHD_Result send_text(struct MHD_Connection *conn, unsigned int status,
				 const char *ctype, const char *body, size_t len)
{
	struct MHD_Response *resp = MHD_create_response_from_buffer(
		len, (void *)body, MHD_RESPMEM_MUST_COPY);
	enum MHD_Result ret;

	if (resp == NULL) {
		return MHD_NO;
	}
	MHD_add_response_header(resp, "Content-Type", ctype);
	MHD_add_response_header(resp, "Cache-Control", "no-cache");
	ret = MHD_queue_response(conn, status, resp);
	MHD_destroy_response(resp);
	return ret;
}

static enum MHD_Result send_owned_json(struct MHD_Connection *conn, unsigned int status,
				       char *json, size_t len)
{
	struct MHD_Response *resp;
	enum MHD_Result ret;

	if (json == NULL) {
		return send_text(conn, MHD_HTTP_INTERNAL_SERVER_ERROR,
				 "text/plain", "out of memory\n", 14);
	}
	resp = MHD_create_response_from_buffer(len, json, MHD_RESPMEM_MUST_FREE);
	if (resp == NULL) {
		free(json);
		return MHD_NO;
	}
	MHD_add_response_header(resp, "Content-Type", "application/json; charset=utf-8");
	MHD_add_response_header(resp, "Cache-Control", "no-cache");
	ret = MHD_queue_response(conn, status, resp);
	MHD_destroy_response(resp);
	return ret;
}

static const char *mime_for_path(const char *path)
{
	const char *dot = strrchr(path, '.');
	if (dot == NULL) return "application/octet-stream";
	if (strcmp(dot, ".html") == 0) return "text/html; charset=utf-8";
	if (strcmp(dot, ".css") == 0)  return "text/css; charset=utf-8";
	if (strcmp(dot, ".js") == 0)   return "application/javascript; charset=utf-8";
	if (strcmp(dot, ".json") == 0) return "application/json; charset=utf-8";
	if (strcmp(dot, ".svg") == 0)  return "image/svg+xml";
	if (strcmp(dot, ".png") == 0)  return "image/png";
	if (strcmp(dot, ".jpg") == 0 || strcmp(dot, ".jpeg") == 0) return "image/jpeg";
	if (strcmp(dot, ".webp") == 0) return "image/webp";
	if (strcmp(dot, ".woff2") == 0) return "font/woff2";
	if (strcmp(dot, ".ico") == 0)  return "image/x-icon";
	return "application/octet-stream";
}

static enum MHD_Result serve_static(struct MHD_Connection *conn, const char *relpath)
{
	char full[PATH_MAX];
	struct stat st;
	int fd;
	struct MHD_Response *resp;
	enum MHD_Result ret;

	if (strstr(relpath, "..") != NULL) {
		return send_text(conn, MHD_HTTP_FORBIDDEN, "text/plain", "forbidden\n", 10);
	}
	snprintf(full, sizeof(full), "%s/%s", rp.cfg.www_root, relpath);
	fd = open(full, O_RDONLY | O_CLOEXEC);
	if (fd < 0 || fstat(fd, &st) != 0 || !S_ISREG(st.st_mode)) {
		if (fd >= 0) close(fd);
		return send_text(conn, MHD_HTTP_NOT_FOUND, "text/plain", "not found\n", 10);
	}
	resp = MHD_create_response_from_fd((size_t)st.st_size, fd);
	if (resp == NULL) {
		close(fd);
		return MHD_NO;
	}
	MHD_add_response_header(resp, "Content-Type", mime_for_path(full));
	MHD_add_response_header(resp, "Cache-Control",
				strcmp(relpath, "index.html") == 0 ? "no-cache" : "public, max-age=3600");
	ret = MHD_queue_response(conn, MHD_HTTP_OK, resp);
	MHD_destroy_response(resp);
	return ret;
}


struct banner_dl {
	uint8_t *data;
	size_t len;
	size_t cap;
	char ctype[64];
};

static size_t banner_write_cb(char *ptr, size_t size, size_t nmemb, void *userdata)
{
	struct banner_dl *dl = userdata;
	size_t total = size * nmemb;

	if (dl->len + total > 524288) {
		return 0; /* cap cached banner at 512 KiB */
	}
	if (dl->len + total > dl->cap) {
		size_t ncap = dl->cap ? dl->cap * 2 : 16384;
		while (ncap < dl->len + total) ncap *= 2;
		uint8_t *p = realloc(dl->data, ncap);
		if (p == NULL) return 0;
		dl->data = p;
		dl->cap = ncap;
	}
	memcpy(dl->data + dl->len, ptr, total);
	dl->len += total;
	return total;
}

static enum MHD_Result serve_file_fd(struct MHD_Connection *conn, const char *full,
				     const char *ctype, const char *cache_ctrl)
{
	struct stat st;
	int fd;
	struct MHD_Response *resp;
	enum MHD_Result ret;

	fd = open(full, O_RDONLY | O_CLOEXEC);
	if (fd < 0 || fstat(fd, &st) != 0 || !S_ISREG(st.st_mode)) {
		if (fd >= 0) close(fd);
		return MHD_NO;
	}
	resp = MHD_create_response_from_fd((size_t)st.st_size, fd);
	if (resp == NULL) {
		close(fd);
		return MHD_NO;
	}
	MHD_add_response_header(resp, "Content-Type", ctype ? ctype : mime_for_path(full));
	MHD_add_response_header(resp, "Cache-Control", cache_ctrl);
	ret = MHD_queue_response(conn, MHD_HTTP_OK, resp);
	MHD_destroy_response(resp);
	return ret;
}

static enum MHD_Result serve_banner(struct MHD_Connection *conn, const char *stream_id)
{
	struct rp_stream *s = rp_find_stream(stream_id);
	char full[PATH_MAX];
	static const char *const exts[] = { "", ".webp", ".jpg", ".png", ".svg" };

	if (s == NULL) {
		return send_text(conn, MHD_HTTP_NOT_FOUND, "text/plain", "not found\n", 10);
	}

	/* 1. Local banner from <www_root>/img/ */
	if (s->cfg.banner[0] != '\0') {
		if (strstr(s->cfg.banner, "..") != NULL || strchr(s->cfg.banner, '/') != NULL) {
			return send_text(conn, MHD_HTTP_FORBIDDEN, "text/plain", "forbidden\n", 10);
		}
		for (size_t i = 0; i < sizeof(exts) / sizeof(exts[0]); i++) {
			snprintf(full, sizeof(full), "%s/img/%s%s",
				 rp.cfg.www_root, s->cfg.banner, exts[i]);
			struct stat st;
			if (stat(full, &st) == 0 && S_ISREG(st.st_mode)) {
				enum MHD_Result r = serve_file_fd(conn, full, NULL, "public, max-age=86400");
				if (r == MHD_YES) return MHD_YES;
			}
		}
	}

	/* 2. CPE parent banner cache under /tmp/radioproxy/banners/ */
	if (rp.cfg.parent[0] != '\0') {
		char cache_bin[256], cache_ct[256], ctype[64] = "image/webp";
		struct stat st;

		snprintf(cache_bin, sizeof(cache_bin), "/tmp/radioproxy/banners/%s.bin", s->cfg.id);
		snprintf(cache_ct, sizeof(cache_ct), "/tmp/radioproxy/banners/%s.ctype", s->cfg.id);

		if (stat(cache_bin, &st) == 0 && S_ISREG(st.st_mode) && st.st_size > 0) {
			FILE *cf = fopen(cache_ct, "r");
			if (cf != NULL) {
				if (fgets(ctype, sizeof(ctype), cf) != NULL) {
					size_t n = strlen(ctype);
					while (n > 0 && (ctype[n - 1] == '\n' || ctype[n - 1] == '\r')) {
						ctype[--n] = '\0';
					}
				}
				fclose(cf);
			}
			enum MHD_Result r = serve_file_fd(conn, cache_bin, ctype, "public, max-age=3600");
			if (r == MHD_YES) return MHD_YES;
		}

		/* Fetch once from parent and cache */
		CURL *easy = curl_easy_init();
		if (easy != NULL) {
			struct banner_dl dl;
			char url[384];
			memset(&dl, 0, sizeof(dl));
			snprintf(url, sizeof(url), "%s/banner/%s", rp.cfg.parent, s->cfg.id);
			curl_easy_setopt(easy, CURLOPT_URL, url);
			curl_easy_setopt(easy, CURLOPT_FOLLOWLOCATION, 1L);
			curl_easy_setopt(easy, CURLOPT_CONNECTTIMEOUT, 2L);
			curl_easy_setopt(easy, CURLOPT_TIMEOUT, 3L);
			curl_easy_setopt(easy, CURLOPT_NOSIGNAL, 1L);
			curl_easy_setopt(easy, CURLOPT_FAILONERROR, 1L);
			curl_easy_setopt(easy, CURLOPT_SSL_VERIFYPEER, rp.cfg.tls_verify ? 1L : 0L);
			curl_easy_setopt(easy, CURLOPT_SSL_VERIFYHOST, rp.cfg.tls_verify ? 2L : 0L);
			curl_easy_setopt(easy, CURLOPT_WRITEFUNCTION, banner_write_cb);
			curl_easy_setopt(easy, CURLOPT_WRITEDATA, &dl);

			CURLcode res = curl_easy_perform(easy);
			const char *ct = NULL;
			if (res == CURLE_OK && dl.len > 0) {
				curl_easy_getinfo(easy, CURLINFO_CONTENT_TYPE, &ct);
				if (ct != NULL && ct[0] != '\0') {
					snprintf(ctype, sizeof(ctype), "%s", ct);
				}
				mkdir("/tmp/radioproxy", 0755);
				mkdir("/tmp/radioproxy/banners", 0755);
				FILE *bf = fopen(cache_bin, "wb");
				if (bf != NULL) {
					fwrite(dl.data, 1, dl.len, bf);
					fclose(bf);
				}
				FILE *cf = fopen(cache_ct, "w");
				if (cf != NULL) {
					fprintf(cf, "%s\n", ctype);
					fclose(cf);
				}
				curl_easy_cleanup(easy);

				struct MHD_Response *resp = MHD_create_response_from_buffer(
					dl.len, dl.data, MHD_RESPMEM_MUST_FREE);
				if (resp == NULL) {
					free(dl.data);
					return MHD_NO;
				}
				MHD_add_response_header(resp, "Content-Type", ctype);
				MHD_add_response_header(resp, "Cache-Control", "public, max-age=3600");
				enum MHD_Result r = MHD_queue_response(conn, MHD_HTTP_OK, resp);
				MHD_destroy_response(resp);
				return r;
			}
			free(dl.data);
			curl_easy_cleanup(easy);
		}
	}

	return send_text(conn, MHD_HTTP_NOT_FOUND, "text/plain", "not found\n", 10);
}

static void client_addr_str(struct MHD_Connection *conn, char *out, size_t cap)
{
	const union MHD_ConnectionInfo *ci =
		MHD_get_connection_info(conn, MHD_CONNECTION_INFO_CLIENT_ADDRESS);

	if (ci != NULL && ci->client_addr != NULL) {
		if (ci->client_addr->sa_family == AF_INET) {
			const struct sockaddr_in *sin =
				(const struct sockaddr_in *)ci->client_addr;
			if (inet_ntop(AF_INET, &sin->sin_addr, out, (socklen_t)cap) != NULL) {
				return;
			}
		} else if (ci->client_addr->sa_family == AF_INET6) {
			const struct sockaddr_in6 *sin6 =
				(const struct sockaddr_in6 *)ci->client_addr;
			if (IN6_IS_ADDR_V4MAPPED(&sin6->sin6_addr)) {
				struct in_addr v4;
				memcpy(&v4, &sin6->sin6_addr.s6_addr[12], 4);
				if (inet_ntop(AF_INET, &v4, out, (socklen_t)cap) != NULL) {
					return;
				}
			}
			if (inet_ntop(AF_INET6, &sin6->sin6_addr, out, (socklen_t)cap) != NULL) {
				return;
			}
		}
	}
	snprintf(out, cap, "unknown");
}

static enum MHD_Result serve_stream(struct MHD_Connection *conn, const char *method,
				    const char *stream_id)
{
	struct rp_stream *s = rp_find_stream(stream_id);
	struct rp_client *c;
	struct MHD_Response *resp;
	enum MHD_Result ret;
	char addr[64];
	char ctype[64];

	if (s == NULL) {
		return send_text(conn, MHD_HTTP_NOT_FOUND, "text/plain",
				 "unknown stream\n", 15);
	}
	if (rp.total_listeners >= rp.cfg.max_clients) {
		return send_text(conn, MHD_HTTP_TOO_MANY_REQUESTS, "text/plain",
				 "too many listeners\n", 19);
	}

	/* Check loop guard header X-Radioproxy-Hops */
	const char *hops_hdr = MHD_lookup_connection_value(
		conn, MHD_HEADER_KIND, "X-Radioproxy-Hops");
	int req_hops = hops_hdr != NULL ? atoi(hops_hdr) : 0;
	if (req_hops >= rp.cfg.max_hops) {
		return send_text(conn, 508, "text/plain", "loop detected\n", 14);
	}
	if (req_hops + 1 > s->upstream_hops) {
		s->upstream_hops = req_hops + 1;
	}

	pthread_mutex_lock(&s->meta_lock);
	snprintf(ctype, sizeof(ctype), "%s",
		 s->content_type[0] ? s->content_type : "audio/mpeg");
	pthread_mutex_unlock(&s->meta_lock);

	if (strcmp(method, "HEAD") == 0) {
		resp = MHD_create_response_from_buffer(0, "", MHD_RESPMEM_PERSISTENT);
		if (resp == NULL) return MHD_NO;
		MHD_add_response_header(resp, "Content-Type", ctype);
		MHD_add_response_header(resp, "Cache-Control", "no-cache, no-store");
		MHD_add_response_header(resp, "icy-name", s->cfg.name);
		ret = MHD_queue_response(conn, MHD_HTTP_OK, resp);
		MHD_destroy_response(resp);
		return ret;
	}

	client_addr_str(conn, addr, sizeof(addr));
	c = rp_client_create(s, conn, addr);
	if (c == NULL) {
		return send_text(conn, MHD_HTTP_INTERNAL_SERVER_ERROR,
				 "text/plain", "out of memory\n", 14);
	}

	resp = MHD_create_response_from_callback(
		MHD_SIZE_UNKNOWN, 8192, rp_client_read_cb, c, rp_client_free_cb);
	if (resp == NULL) {
		rp_client_destroy(c);
		return MHD_NO;
	}
	MHD_add_response_header(resp, "Content-Type", ctype);
	MHD_add_response_header(resp, "Cache-Control", "no-cache, no-store");
	MHD_add_response_header(resp, "Connection", "close");
	MHD_add_response_header(resp, "icy-name", s->cfg.name);
	ret = MHD_queue_response(conn, MHD_HTTP_OK, resp);
	MHD_destroy_response(resp);
	return ret;
}

static enum MHD_Result serve_m3u(struct MHD_Connection *conn, const char *single_id)
{
	const char *host = MHD_lookup_connection_value(conn, MHD_HEADER_KIND, "Host");
	char buf[8192];
	size_t off = 0;
	int i;

	if (host == NULL || host[0] == '\0') {
		host = "localhost";
	}
	off += (size_t)snprintf(buf + off, sizeof(buf) - off, "#EXTM3U\r\n");
	for (i = 0; i < rp.num_streams && off + 256 < sizeof(buf); i++) {
		struct rp_stream *s = &rp.streams[i];
		if (!s->cfg.enabled) continue;
		if (single_id != NULL && strcmp(s->cfg.id, single_id) != 0) continue;
		off += (size_t)snprintf(buf + off, sizeof(buf) - off,
					"#EXTINF:-1,%s\r\nhttp://%s/stream/%s\r\n",
					s->cfg.name, host, s->cfg.id);
	}
	{
		struct MHD_Response *resp = MHD_create_response_from_buffer(
			off, buf, MHD_RESPMEM_MUST_COPY);
		enum MHD_Result ret;
		char disp[128];
		if (resp == NULL) return MHD_NO;
		snprintf(disp, sizeof(disp), "attachment; filename=\"%s.m3u\"",
			 single_id ? single_id : "radioproxy-playlist");
		MHD_add_response_header(resp, "Content-Type", "audio/x-mpegurl; charset=utf-8");
		MHD_add_response_header(resp, "Content-Disposition", disp);
		MHD_add_response_header(resp, "Cache-Control", "no-cache");
		ret = MHD_queue_response(conn, MHD_HTTP_OK, resp);
		MHD_destroy_response(resp);
		return ret;
	}
}

static enum MHD_Result access_handler(void *cls, struct MHD_Connection *conn,
				      const char *url, const char *method,
				      const char *version, const char *upload_data,
				      size_t *upload_data_size, void **con_cls)
{
	(void)cls;
	(void)version;
	(void)upload_data;
	(void)upload_data_size;

	if (*con_cls == NULL) {
		*con_cls = (void *)1;
		return MHD_YES;
	}

	if (strcmp(method, "GET") != 0 && strcmp(method, "HEAD") != 0) {
		return send_text(conn, MHD_HTTP_METHOD_NOT_ALLOWED,
				 "text/plain", "method not allowed\n", 19);
	}

	if (strcmp(url, "/healthz") == 0) {
		return send_text(conn, MHD_HTTP_OK, "text/plain", "ok\n", 3);
	}
	if (strcmp(url, "/status") == 0) {
		size_t len = 0;
		char *json = rp_status_build_all(&rp, &len);
		return send_owned_json(conn, MHD_HTTP_OK, json, len);
	}
	if (strncmp(url, "/status/", 8) == 0) {
		struct rp_stream *s = rp_find_stream(url + 8);
		if (s == NULL) {
			return send_text(conn, MHD_HTTP_NOT_FOUND,
					 "text/plain", "unknown stream\n", 15);
		}
		size_t len = 0;
		char *json = rp_status_build_stream(&rp, s, &len);
		return send_owned_json(conn, MHD_HTTP_OK, json, len);
	}
	if (strncmp(url, "/stream/", 8) == 0) {
		return serve_stream(conn, method, url + 8);
	}
	if (strcmp(url, "/playlist.m3u") == 0) {
		return serve_m3u(conn, NULL);
	}
	if (url[0] == '/' && strlen(url) > 5 &&
	    strcmp(url + strlen(url) - 4, ".m3u") == 0) {
		char id[RADIOPROXY_ID_MAX];
		size_t idlen = strlen(url) - 5;
		if (idlen < sizeof(id)) {
			memcpy(id, url + 1, idlen);
			id[idlen] = '\0';
			if (rp_find_stream(id) != NULL) {
				return serve_m3u(conn, id);
			}
		}
	}
	if (strncmp(url, "/banner/", 8) == 0) {
		return serve_banner(conn, url + 8);
	}
	if (strcmp(url, "/") == 0) {
		return serve_static(conn, "index.html");
	}
	if (strcmp(url, "/favicon.svg") == 0) {
		return serve_static(conn, "favicon.svg");
	}
	if (strcmp(url, "/favicon.ico") == 0) {
		return serve_static(conn, "favicon.ico");
	}
	if (strncmp(url, "/assets/", 8) == 0) {
		return serve_static(conn, url + 1);
	}
	if (strncmp(url, "/img/", 5) == 0) {
		return serve_static(conn, url + 1);
	}

	return send_text(conn, MHD_HTTP_NOT_FOUND, "text/plain", "not found\n", 10);
}

static void drain_wakeup_fd(void)
{
	uint64_t val;
	while (read(rp.wakeup_fd, &val, sizeof(val)) == (ssize_t)sizeof(val)) {
		/* drain */
	}
	rp_parent_poll_inbox();
	rp_clients_wake_all();
	if (mhd != NULL) {
		MHD_run(mhd);
		schedule_mhd_timeout();
	}
}

#ifdef HAVE_OPENWRT
static void uloop_mhd_cb(struct uloop_fd *u, unsigned int events)
{
	(void)u;
	(void)events;
	if (mhd != NULL) {
		MHD_run(mhd);
		schedule_mhd_timeout();
	}
}

static void uloop_wake_cb(struct uloop_fd *u, unsigned int events)
{
	(void)u;
	(void)events;
	drain_wakeup_fd();
}

static void uloop_mhd_timer_cb(struct uloop_timeout *t)
{
	(void)t;
	if (mhd != NULL) {
		MHD_run(mhd);
		schedule_mhd_timeout();
	}
}

static void uloop_housekeeping_cb(struct uloop_timeout *t)
{
	rp_clients_housekeeping(time(NULL));
	rp_debuglevel_poll(NULL);
	if (mhd != NULL) {
		MHD_run(mhd);
		schedule_mhd_timeout();
	}
	uloop_timeout_set(t, 1000);
}

static void schedule_mhd_timeout(void)
{
	unsigned long long ms = 0;

	if (mhd == NULL) {
		return;
	}
	if (MHD_get_timeout(mhd, &ms) == MHD_YES) {
		int to = (ms > 60000ULL) ? 60000 : (int)ms;
		uloop_timeout_set(&uloop_mhd_timer, to);
	}
}
#else
static void schedule_mhd_timeout(void)
{
	/* Host epoll loop queries MHD_get_timeout directly on each iteration */
}
#endif

int rp_http_init(void)
{
	int conn_limit = rp.cfg.max_clients + 16;

	rp.wakeup_fd = eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
	if (rp.wakeup_fd < 0) {
		RP_ERR("eventfd() failed: %s", strerror(errno));
		return -1;
	}

	int listen_is_ipv6 = 0;
	listen_fd = open_listen_socket(rp.cfg.bind, rp.cfg.port, &listen_is_ipv6);
	if (listen_fd < 0) {
		return -1;
	}

	mhd = MHD_start_daemon(
		MHD_USE_EPOLL | MHD_ALLOW_SUSPEND_RESUME | (listen_is_ipv6 ? MHD_USE_DUAL_STACK : 0),
		(uint16_t)rp.cfg.port,
		NULL, NULL,
		access_handler, NULL,
		MHD_OPTION_LISTEN_SOCKET, listen_fd,
		MHD_OPTION_CONNECTION_LIMIT, (unsigned int)conn_limit,
		MHD_OPTION_CONNECTION_MEMORY_LIMIT, (size_t)16384,
		MHD_OPTION_CONNECTION_TIMEOUT, (unsigned int)rp.cfg.client_timeout,
		MHD_OPTION_END);

	if (mhd == NULL) {
		RP_ERR("MHD_start_daemon() failed");
		close(listen_fd);
		listen_fd = -1;
		return -1;
	}

#ifdef HAVE_OPENWRT
	const union MHD_DaemonInfo *info =
		MHD_get_daemon_info(mhd, MHD_DAEMON_INFO_EPOLL_FD);
	if (info == NULL || info->epoll_fd < 0) {
		RP_ERR("MHD_DAEMON_INFO_EPOLL_FD unavailable");
		MHD_stop_daemon(mhd);
		mhd = NULL;
		return -1;
	}

	uloop_mhd_fd.fd = info->epoll_fd;
	uloop_mhd_fd.cb = uloop_mhd_cb;
	uloop_fd_add(&uloop_mhd_fd, ULOOP_READ);

	uloop_wake_fd.fd = rp.wakeup_fd;
	uloop_wake_fd.cb = uloop_wake_cb;
	uloop_fd_add(&uloop_wake_fd, ULOOP_READ);

	uloop_mhd_timer.cb = uloop_mhd_timer_cb;
	uloop_housekeeping_timer.cb = uloop_housekeeping_cb;
	uloop_timeout_set(&uloop_housekeeping_timer, 1000);
	schedule_mhd_timeout();
#endif

	return 0;
}

void rp_http_run(void)
{
	loop_running = 1;

#ifdef HAVE_OPENWRT
	uloop_run();
#else
	const union MHD_DaemonInfo *info =
		MHD_get_daemon_info(mhd, MHD_DAEMON_INFO_EPOLL_FD);
	int ep = epoll_create1(EPOLL_CLOEXEC);
	struct epoll_event ev;
	struct epoll_event events[8];
	time_t last_hk = time(NULL);

	if (ep < 0 || info == NULL || info->epoll_fd < 0) {
		RP_ERR("host epoll setup failed");
		if (ep >= 0) close(ep);
		return;
	}

	memset(&ev, 0, sizeof(ev));
	ev.events = EPOLLIN;
	ev.data.fd = info->epoll_fd;
	epoll_ctl(ep, EPOLL_CTL_ADD, info->epoll_fd, &ev);

	ev.events = EPOLLIN;
	ev.data.fd = rp.wakeup_fd;
	epoll_ctl(ep, EPOLL_CTL_ADD, rp.wakeup_fd, &ev);

	while (loop_running) {
		unsigned long long mhd_to = 0;
		int timeout_ms = 500;
		int n, i;

		if (MHD_get_timeout(mhd, &mhd_to) == MHD_YES && mhd_to < (unsigned long long)timeout_ms) {
			timeout_ms = (int)mhd_to;
		}
		n = epoll_wait(ep, events, 8, timeout_ms);
		if (n < 0 && errno == EINTR) {
			continue;
		}
		for (i = 0; i < n; i++) {
			if (events[i].data.fd == rp.wakeup_fd) {
				drain_wakeup_fd();
			} else if (events[i].data.fd == info->epoll_fd) {
				MHD_run(mhd);
			}
		}
		MHD_run(mhd);

		time_t now = time(NULL);
		if (now != last_hk) {
			last_hk = now;
			rp_clients_housekeeping(now);
			rp_debuglevel_poll(NULL);
			MHD_run(mhd);
		}
	}
	close(ep);
#endif
}

void rp_http_stop_loop(void)
{
	loop_running = 0;
#ifdef HAVE_OPENWRT
	uloop_end();
#endif
}

void rp_http_cleanup(void)
{
#ifdef HAVE_OPENWRT
	uloop_timeout_cancel(&uloop_mhd_timer);
	uloop_timeout_cancel(&uloop_housekeeping_timer);
	uloop_fd_delete(&uloop_mhd_fd);
	uloop_fd_delete(&uloop_wake_fd);
#endif
	if (mhd != NULL) {
		/* MHD_stop_daemon() must not be called while connections are suspended */
		rp.shutting_down = 1;
		rp_clients_begin_shutdown();
		for (int i = 0; i < 20 && rp.total_listeners > 0; i++) {
			MHD_run(mhd);
			usleep(10000);
		}
		MHD_stop_daemon(mhd);
		mhd = NULL;
	}
	if (rp.wakeup_fd >= 0) {
		close(rp.wakeup_fd);
		rp.wakeup_fd = -1;
	}
}
