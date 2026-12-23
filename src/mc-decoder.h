/*
 * obs-audio-multichannel - FFmpeg demux/decode engine
 *
 * A decoder runs two threads:
 *  - the read thread opens the input, demuxes and decodes every audio stream
 *    (and the best video stream), maps each frame to a system-clock target
 *    time and pushes it into a queue sorted by target time;
 *  - the output thread pops frames when they are due and hands them to the
 *    callbacks (converted to OBS video frames / float planar audio).
 */
#pragma once

#include <stdio.h>
#include <obs-module.h>

#ifdef __cplusplus
extern "C" {
#endif

#define MC_MAX_AUDIO_STREAMS 32

struct mc_stream_info {
	int stream_index; /* FFmpeg stream index */
	int channels;
	int sample_rate;
	char codec[32];
	char language[16];
	char title[128];
};

struct mc_decoder_config {
	char *input;   /* file path or URL */
	char *format;  /* forced input format (optional) */
	char *options; /* "key=value key2=value2" passed to avformat_open_input */
	bool is_file;
	bool loop;
	bool clear_on_end;
	int buffer_ms;
	int reconnect_delay_ms;
};

struct mc_decoder_callbacks {
	void *opaque;
	/* frame == NULL clears the video */
	void (*video)(void *opaque, struct obs_source_frame *frame);
	void (*audio)(void *opaque, int audio_stream, const float *const *planes, int channels, uint32_t frames,
		      uint32_t sample_rate, uint64_t timestamp);
	void (*streams)(void *opaque, const struct mc_stream_info *infos, int count, bool has_video);
	void (*status)(void *opaque, const char *status);
	/* local file reached its end (not looping) and everything was played */
	void (*ended)(void *opaque);
};

struct mc_decoder;

struct mc_decoder *mc_decoder_create(const struct mc_decoder_config *config, const struct mc_decoder_callbacks *cb);
void mc_decoder_destroy(struct mc_decoder *d);

/* media controls (local files) */
void mc_decoder_set_paused(struct mc_decoder *d, bool paused);
void mc_decoder_seek(struct mc_decoder *d, int64_t ms);
int64_t mc_decoder_get_time(struct mc_decoder *d);     /* ms */
int64_t mc_decoder_get_duration(struct mc_decoder *d); /* ms, 0 = unknown */
enum obs_media_state mc_decoder_get_state(struct mc_decoder *d);

void mc_decoder_config_free(struct mc_decoder_config *config);
bool mc_decoder_config_equal(const struct mc_decoder_config *a, const struct mc_decoder_config *b);

#ifdef __cplusplus
}
#endif
