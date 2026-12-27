/*
 * radioproxy ICY metadata de-interleaver and StreamTitle parser
 * Copyright (C) 2026 Rob White <rob@blue-wave.net>
 * SPDX-License-Identifier: GPL-2.0-only
 */
#include <ctype.h>
#include <string.h>

#include "radioproxy.h"

enum {
	ICY_AUDIO = 0,
	ICY_META_LEN = 1,
	ICY_META_BODY = 2
};

void rp_icy_init(struct rp_icy *icy, size_t metaint,
		 rp_icy_audio_cb on_audio, rp_icy_title_cb on_title, void *ctx)
{
	memset(icy, 0, sizeof(*icy));
	icy->metaint = metaint;
	icy->audio_rem = metaint;
	icy->state = ICY_AUDIO;
	icy->on_audio = on_audio;
	icy->on_title = on_title;
	icy->ctx = ctx;
}

/* Validate UTF-8; if invalid, convert Latin-1 bytes to UTF-8. Strip control chars. */
static int is_valid_utf8(const uint8_t *s, size_t len)
{
	size_t i = 0;

	while (i < len) {
		uint8_t c = s[i];
		if (c < 0x80) {
			i++;
		} else if ((c & 0xE0) == 0xC0) {
			if (i + 1 >= len || (s[i + 1] & 0xC0) != 0x80 || c < 0xC2) {
				return 0;
			}
			i += 2;
		} else if ((c & 0xF0) == 0xE0) {
			if (i + 2 >= len || (s[i + 1] & 0xC0) != 0x80 ||
			    (s[i + 2] & 0xC0) != 0x80) {
				return 0;
			}
			if (c == 0xE0 && s[i + 1] < 0xA0) {
				return 0;
			}
			i += 3;
		} else if ((c & 0xF8) == 0xF0) {
			if (i + 3 >= len || (s[i + 1] & 0xC0) != 0x80 ||
			    (s[i + 2] & 0xC0) != 0x80 || (s[i + 3] & 0xC0) != 0x80) {
				return 0;
			}
			if ((c == 0xF0 && s[i + 1] < 0x90) || c > 0xF4) {
				return 0;
			}
			i += 4;
		} else {
			return 0;
		}
	}
	return 1;
}

static void sanitize_string(const uint8_t *in, size_t in_len, char *out, size_t cap)
{
	size_t o = 0;
	int utf8;

	if (cap == 0) {
		return;
	}
	utf8 = is_valid_utf8(in, in_len);

	for (size_t i = 0; i < in_len && o + 1 < cap; i++) {
		uint8_t c = in[i];
		if (c < 0x20 || c == 0x7F) {
			continue;
		}
		if (!utf8 && c >= 0x80) {
			/* Latin-1 to 2-byte UTF-8 */
			if (o + 2 >= cap) {
				break;
			}
			out[o++] = (char)(0xC0 | (c >> 6));
			out[o++] = (char)(0x80 | (c & 0x3F));
		} else {
			out[o++] = (char)c;
		}
	}
	/* Trim trailing spaces */
	while (o > 0 && out[o - 1] == ' ') {
		o--;
	}
	out[o] = '\0';
}

static void extract_field(const uint8_t *buf, size_t len, const char *key,
			  char *out, size_t cap)
{
	size_t klen = strlen(key);
	size_t i;

	if (out == NULL || cap == 0) {
		return;
	}
	out[0] = '\0';

	for (i = 0; i + klen + 2 <= len; i++) {
		if (strncasecmp((const char *)(buf + i), key, klen) == 0 &&
		    buf[i + klen] == '=' && buf[i + klen + 1] == '\'') {
			size_t start = i + klen + 2;
			size_t end = start;
			/* ICY ends a field at "';" (so apostrophes inside titles survive) */
			while (end < len) {
				if (buf[end] == '\'' &&
				    (end + 1 == len || buf[end + 1] == ';' || buf[end + 1] == '\0')) {
					break;
				}
				end++;
			}
			sanitize_string(buf + start, end - start, out, cap);
			return;
		}
	}
}

void rp_icy_parse_metadata(const uint8_t *buf, size_t len,
			   char *title_out, size_t title_cap,
			   char *url_out, size_t url_cap)
{
	/* Strip trailing NUL padding */
	while (len > 0 && buf[len - 1] == '\0') {
		len--;
	}
	extract_field(buf, len, "StreamTitle", title_out, title_cap);
	extract_field(buf, len, "StreamUrl", url_out, url_cap);
}

void rp_icy_feed(struct rp_icy *icy, const uint8_t *data, size_t len)
{
	size_t pos = 0;

	if (icy == NULL || data == NULL || len == 0) {
		return;
	}

	/* Pure audio pass-through when metaint == 0 */
	if (icy->metaint == 0) {
		if (icy->on_audio != NULL) {
			icy->on_audio(data, len, icy->ctx);
		}
		return;
	}

	while (pos < len) {
		if (icy->state == ICY_AUDIO) {
			size_t take = len - pos;
			if (take > icy->audio_rem) {
				take = icy->audio_rem;
			}
			if (take > 0 && icy->on_audio != NULL) {
				icy->on_audio(data + pos, take, icy->ctx);
			}
			pos += take;
			icy->audio_rem -= take;
			if (icy->audio_rem == 0) {
				icy->state = ICY_META_LEN;
			}
		} else if (icy->state == ICY_META_LEN) {
			size_t mlen = (size_t)data[pos++] * 16;
			if (mlen == 0) {
				icy->audio_rem = icy->metaint;
				icy->state = ICY_AUDIO;
			} else {
				icy->meta_rem = mlen;
				icy->meta_pos = 0;
				icy->state = ICY_META_BODY;
			}
		} else { /* ICY_META_BODY */
			size_t take = len - pos;
			if (take > icy->meta_rem) {
				take = icy->meta_rem;
			}
			if (icy->meta_pos + take <= sizeof(icy->meta_buf)) {
				memcpy(icy->meta_buf + icy->meta_pos, data + pos, take);
				icy->meta_pos += take;
			}
			pos += take;
			icy->meta_rem -= take;
			if (icy->meta_rem == 0) {
				char title[RADIOPROXY_TITLE_MAX];
				char url[256];
				rp_icy_parse_metadata(icy->meta_buf, icy->meta_pos,
						      title, sizeof(title),
						      url, sizeof(url));
				if (icy->on_title != NULL && title[0] != '\0') {
					icy->on_title(title, url, icy->ctx);
				}
				icy->audio_rem = icy->metaint;
				icy->state = ICY_AUDIO;
			}
		}
	}
}
