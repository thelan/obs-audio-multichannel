/*
 * obs-audio-multichannel - shared definitions
 */
#pragma once

#include <stdio.h>
#include <obs-module.h>
#include "mc-decoder.h"

#define MC_MEDIA_SOURCE_ID "mc_media_source"
#define MC_AUDIO_TRACK_ID "mc_audio_track"

#define mclog(level, fmt, ...) blog(level, "[obs-audio-multichannel] " fmt, ##__VA_ARGS__)

/*
 * Channel selection, stored as an integer setting:
 *   0            all channels of the stream (up to 8)
 *   1 .. 64      a single channel (value - 1), output as mono
 *   1001 .. 1064 a stereo pair starting at channel (value - 1001)
 */
#define MC_CH_ALL 0
#define MC_CH_MONO_BASE 1
#define MC_CH_STEREO_BASE 1001

/* Outputs (a selection of) a float planar audio block on a source. */
void mc_emit_audio(obs_source_t *dst, int chsel, const float *const *planes, int channels, uint32_t frames,
		   uint32_t sample_rate, uint64_t timestamp);

/* Fills a channel selection list for a stream with `channels` channels. */
void mc_fill_channel_list(obs_property_t *list, int channels, long long current);

/* "Audio 2 [eng] aac 2ch 48 kHz - Commentary" */
void mc_stream_label(char *buf, size_t size, int ordinal, const struct mc_stream_info *info);

/* ---- media source (mc-media-source.c) ---- */

/* Copies the audio streams detected by a media source. Returns false if `source`
 * is not a multichannel media source. */
bool mc_media_get_streams(obs_source_t *source, struct mc_stream_info *out, int max, int *count);

/* Lets the media source `parent_uuid` own (and activate) a track source. */
void mc_media_adopt_track(const char *parent_uuid, obs_source_t *track);

/* ---- track registry (mc-audio-track.c) ---- */

void mc_registry_init(void);
void mc_registry_free(void);

/* Sends one audio stream block of a media source to all the linked tracks. */
void mc_registry_dispatch(const char *parent_uuid, int audio_stream, const float *const *planes, int channels,
			  uint32_t frames, uint32_t sample_rate, uint64_t timestamp);

/* Number of tracks linked to a stream of a media source. */
int mc_registry_count(const char *parent_uuid, int audio_stream);

extern struct obs_source_info mc_media_source_info;
extern struct obs_source_info mc_audio_track_info;
