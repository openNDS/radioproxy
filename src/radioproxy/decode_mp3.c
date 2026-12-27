/*
 * radioproxy MP3 peak level meter for silence detection (uses CC0 minimp3)
 * Copyright (C) 2026 Rob White <rob@blue-wave.net>
 * SPDX-License-Identifier: GPL-2.0-only
 */
#include <math.h>
#include <stdlib.h>
#include <string.h>

#if defined(__GNUC__) || defined(__clang__)
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wunused-parameter"
#pragma GCC diagnostic ignored "-Wsign-compare"
#pragma GCC diagnostic ignored "-Wmaybe-uninitialized"
#pragma GCC diagnostic ignored "-Wunused-function"
#endif
#define MINIMP3_IMPLEMENTATION
#include "minimp3.h"
#if defined(__GNUC__) || defined(__clang__)
#pragma GCC diagnostic pop
#endif

#include "radioproxy.h"

struct rp_mp3_meter {
	mp3dec_t dec;
	uint8_t buf[16384];
	size_t buf_len;
	int max_peak;
	uint64_t total_samples;
	int sample_rate;
	int frames_decoded;
};

struct rp_mp3_meter *rp_mp3_meter_create(void)
{
	struct rp_mp3_meter *m = calloc(1, sizeof(*m));
	if (m == NULL) {
		return NULL;
	}
	mp3dec_init(&m->dec);
	return m;
}

void rp_mp3_meter_destroy(struct rp_mp3_meter *m)
{
	free(m);
}

void rp_mp3_meter_reset_window(struct rp_mp3_meter *m)
{
	if (m == NULL) {
		return;
	}
	m->max_peak = 0;
	m->total_samples = 0;
	m->frames_decoded = 0;
}

void rp_mp3_meter_feed(struct rp_mp3_meter *m, const uint8_t *data, size_t len)
{
	mp3d_sample_t pcm[MINIMP3_MAX_SAMPLES_PER_FRAME];
	size_t pos = 0;

	if (m == NULL || data == NULL || len == 0) {
		return;
	}

	while (pos < len) {
		size_t space = sizeof(m->buf) - m->buf_len;
		size_t take = len - pos;
		if (take > space) {
			take = space;
		}
		memcpy(m->buf + m->buf_len, data + pos, take);
		m->buf_len += take;
		pos += take;

		/* Decode complete frames while we have at least one full MP3 frame buffer */
		while (m->buf_len >= 1024) {
			mp3dec_frame_info_t info;
			memset(&info, 0, sizeof(info));
			int samples = mp3dec_decode_frame(&m->dec, m->buf, (int)m->buf_len, pcm, &info);
			if (info.frame_bytes <= 0) {
				/* No valid frame found in buffer; drop oldest half to resync */
				size_t drop = m->buf_len / 2;
				memmove(m->buf, m->buf + drop, m->buf_len - drop);
				m->buf_len -= drop;
				break;
			}
			if (samples > 0 && info.channels > 0 && info.hz > 0) {
				int total = samples * info.channels;
				for (int i = 0; i < total; i++) {
					int v = pcm[i] < 0 ? -(int)pcm[i] : (int)pcm[i];
					if (v > m->max_peak) {
						m->max_peak = v;
					}
				}
				m->sample_rate = info.hz;
				m->total_samples += (uint64_t)samples;
				m->frames_decoded++;
			}
			if ((size_t)info.frame_bytes >= m->buf_len) {
				m->buf_len = 0;
			} else {
				memmove(m->buf, m->buf + info.frame_bytes,
					m->buf_len - (size_t)info.frame_bytes);
				m->buf_len -= (size_t)info.frame_bytes;
			}
		}
	}
}

void rp_mp3_meter_flush(struct rp_mp3_meter *m)
{
	mp3d_sample_t pcm[MINIMP3_MAX_SAMPLES_PER_FRAME];

	if (m == NULL) {
		return;
	}
	while (m->buf_len >= 4) {
		mp3dec_frame_info_t info;
		memset(&info, 0, sizeof(info));
		int samples = mp3dec_decode_frame(&m->dec, m->buf, (int)m->buf_len, pcm, &info);
		if (info.frame_bytes <= 0) {
			break;
		}
		if (samples > 0 && info.channels > 0 && info.hz > 0) {
			int total = samples * info.channels;
			for (int i = 0; i < total; i++) {
				int v = pcm[i] < 0 ? -(int)pcm[i] : (int)pcm[i];
				if (v > m->max_peak) {
					m->max_peak = v;
				}
			}
			m->sample_rate = info.hz;
			m->total_samples += (uint64_t)samples;
			m->frames_decoded++;
		}
		if ((size_t)info.frame_bytes >= m->buf_len) {
			m->buf_len = 0;
		} else {
			memmove(m->buf, m->buf + info.frame_bytes,
				m->buf_len - (size_t)info.frame_bytes);
			m->buf_len -= (size_t)info.frame_bytes;
		}
	}
}

int rp_mp3_meter_duration_ms(const struct rp_mp3_meter *m)
{
	if (m == NULL || m->sample_rate <= 0) {
		return 0;
	}
	return (int)((m->total_samples * 1000ULL) / (uint64_t)m->sample_rate);
}

int rp_mp3_meter_frames(const struct rp_mp3_meter *m)
{
	return m ? m->frames_decoded : 0;
}

double rp_mp3_meter_peak_db(const struct rp_mp3_meter *m)
{
	if (m == NULL || m->max_peak <= 0) {
		return -96.0;
	}
	double norm = (double)m->max_peak / 32768.0;
	if (norm > 1.0) {
		norm = 1.0;
	}
	double db = 20.0 * log10(norm);
	if (db < -96.0) {
		db = -96.0;
	}
	return db;
}
