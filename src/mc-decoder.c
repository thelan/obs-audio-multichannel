/*
 * obs-audio-multichannel - FFmpeg demux/decode engine
 */
#include "mc-decoder.h"

#include <util/bmem.h>
#include <util/darray.h>
#include <util/dstr.h>
#include <util/platform.h>
#include <util/threading.h>

#include <libavcodec/avcodec.h>
#include <libavformat/avformat.h>
#include <libavutil/channel_layout.h>
#include <libavutil/imgutils.h>
#include <libswscale/swscale.h>

#define NS_PER_SEC 1000000000LL
#define NS_PER_MS 1000000LL
#define MAX_QUEUE_ITEMS 4000
#define MAX_QUEUED_VIDEO 60 /* bounds memory: ~2 s of video */
#define MAX_LIVE_SHIFT (5 * NS_PER_SEC)
#define MC_MAX_CHANNELS 64
#define VIDEO_SLOT MC_MAX_AUDIO_STREAMS /* timestamp slot used by the video stream */

#define dlog(level, fmt, ...) blog(level, "[obs-audio-multichannel] " fmt, ##__VA_ARGS__)

struct frame_item {
	AVFrame *frame;
	int audio_stream; /* -1 = video */
	uint64_t target;  /* play clock time (ns) at which it must be output */
	int64_t media_ns; /* position in the media */
};

struct mc_decoder {
	struct mc_decoder_config cfg;
	struct mc_decoder_callbacks cb;

	pthread_t read_thread;
	pthread_t out_thread;
	bool read_started;
	bool out_started;
	os_event_t *stop_event;
	volatile bool stop;
	volatile bool read_done;

	pthread_mutex_t queue_mutex;
	DARRAY(struct frame_item) queue; /* sorted by target ascending */
	size_t queued_video;

	/* Play clock = system time minus the time spent paused. Frames are
	 * scheduled on it, so pausing just freezes it. Protected by ctl_mutex. */
	pthread_mutex_t ctl_mutex;
	bool paused;
	uint64_t pause_start;
	uint64_t paused_total;
	int64_t seek_request_ms; /* -1 = none */
	bool show_next_video;    /* output one frame even while paused (seek) */

	volatile long state; /* enum obs_media_state */
	int64_t duration_ms; /* protected by ctl_mutex */
	int64_t time_ms;     /* protected by ctl_mutex */

	/* ---- read thread only ---- */
	AVFormatContext *fmt;
	int video_index;
	AVCodecContext *vdec;
	int naudio;
	int audio_index[MC_MAX_AUDIO_STREAMS];
	AVCodecContext *adec[MC_MAX_AUDIO_STREAMS];
	bool decoded_any;

	bool clock_valid;
	int64_t clock_ts0;      /* media time (ns) of the clock origin */
	uint64_t clock_sys0;    /* system time (ns) of the clock origin */
	uint64_t next_base_sys; /* if set, origin of the next clock reset (loop) */
	uint64_t max_end_target;
	bool have_next[MC_MAX_AUDIO_STREAMS + 1];
	int64_t next_pts[MC_MAX_AUDIO_STREAMS + 1];
	uint64_t slot_last_target[MC_MAX_AUDIO_STREAMS + 1]; /* 0 = no frame yet */
	bool slot_expected[MC_MAX_AUDIO_STREAMS + 1];       /* has a decoder */
	uint64_t open_first_target;                          /* first target since open */
	int64_t live_shift;
	int64_t start_ns;         /* media start time */
	int64_t skip_until_ns;    /* drop frames before this pts after a seek */

	/* ---- output thread only ---- */
	struct obs_source_frame obs_frame;
	struct SwsContext *sws;
	AVFrame *sws_frame;
	float *abuf[MC_MAX_CHANNELS];
	int abuf_size;

	/* output statistics, logged periodically */
	uint64_t stat_start;
	uint64_t stat_video;
	uint64_t stat_audio;
	uint64_t stat_late;
	int64_t stat_max_late;
};

/* ------------------------------------------------------------------------ */
/* config helpers                                                           */

void mc_decoder_config_free(struct mc_decoder_config *c)
{
	bfree(c->input);
	bfree(c->format);
	bfree(c->options);
	memset(c, 0, sizeof(*c));
}

static bool str_eq(const char *a, const char *b)
{
	return strcmp(a ? a : "", b ? b : "") == 0;
}

bool mc_decoder_config_equal(const struct mc_decoder_config *a, const struct mc_decoder_config *b)
{
	return str_eq(a->input, b->input) && str_eq(a->format, b->format) && str_eq(a->options, b->options) &&
	       a->is_file == b->is_file && a->loop == b->loop && a->clear_on_end == b->clear_on_end &&
	       a->buffer_ms == b->buffer_ms && a->reconnect_delay_ms == b->reconnect_delay_ms;
}

static void config_copy(struct mc_decoder_config *dst, const struct mc_decoder_config *src)
{
	*dst = *src;
	dst->input = bstrdup(src->input ? src->input : "");
	dst->format = bstrdup(src->format ? src->format : "");
	dst->options = bstrdup(src->options ? src->options : "");
}

static void set_status(struct mc_decoder *d, const char *fmt, ...)
{
	if (!d->cb.status)
		return;
	char buf[512];
	va_list args;
	va_start(args, fmt);
	vsnprintf(buf, sizeof(buf), fmt, args);
	va_end(args);
	d->cb.status(d->cb.opaque, buf);
}

static const char *av_err(int err, char *buf, size_t size)
{
	av_strerror(err, buf, size);
	return buf;
}

/* ------------------------------------------------------------------------ */
/* queue                                                                    */

static void queue_push(struct mc_decoder *d, AVFrame *frame, int audio_stream, uint64_t target, int64_t media_ns)
{
	struct frame_item item = {frame, audio_stream, target, media_ns};

	pthread_mutex_lock(&d->queue_mutex);
	size_t idx = d->queue.num;
	while (idx > 0 && d->queue.array[idx - 1].target > target)
		idx--;
	da_insert(d->queue, idx, &item);
	if (audio_stream < 0)
		d->queued_video++;
	pthread_mutex_unlock(&d->queue_mutex);
}

static void queue_clear(struct mc_decoder *d)
{
	pthread_mutex_lock(&d->queue_mutex);
	for (size_t i = 0; i < d->queue.num; i++)
		av_frame_free(&d->queue.array[i].frame);
	da_resize(d->queue, 0);
	d->queued_video = 0;
	pthread_mutex_unlock(&d->queue_mutex);
}

/* ------------------------------------------------------------------------ */
/* play clock / controls                                                    */

static void set_i64(struct mc_decoder *d, int64_t *v, int64_t val)
{
	pthread_mutex_lock(&d->ctl_mutex);
	*v = val;
	pthread_mutex_unlock(&d->ctl_mutex);
}

static int64_t get_i64(struct mc_decoder *d, int64_t *v)
{
	pthread_mutex_lock(&d->ctl_mutex);
	int64_t val = *v;
	pthread_mutex_unlock(&d->ctl_mutex);
	return val;
}

static uint64_t play_now(struct mc_decoder *d)
{
	uint64_t now = os_gettime_ns();
	pthread_mutex_lock(&d->ctl_mutex);
	uint64_t v = (d->paused ? d->pause_start : now) - d->paused_total;
	pthread_mutex_unlock(&d->ctl_mutex);
	return v;
}

static uint64_t get_paused_total(struct mc_decoder *d)
{
	pthread_mutex_lock(&d->ctl_mutex);
	uint64_t v = d->paused_total;
	pthread_mutex_unlock(&d->ctl_mutex);
	return v;
}

static bool seek_pending(struct mc_decoder *d)
{
	pthread_mutex_lock(&d->ctl_mutex);
	bool pending = d->seek_request_ms >= 0;
	pthread_mutex_unlock(&d->ctl_mutex);
	return pending;
}

void mc_decoder_set_paused(struct mc_decoder *d, bool paused)
{
	if (!d || !d->cfg.is_file)
		return;
	uint64_t now = os_gettime_ns();
	pthread_mutex_lock(&d->ctl_mutex);
	if (paused && !d->paused) {
		d->paused = true;
		d->pause_start = now;
	} else if (!paused && d->paused) {
		d->paused = false;
		d->paused_total += now - d->pause_start;
	}
	pthread_mutex_unlock(&d->ctl_mutex);

	long st = os_atomic_load_long(&d->state);
	if (st == OBS_MEDIA_STATE_PLAYING || st == OBS_MEDIA_STATE_PAUSED)
		os_atomic_set_long(&d->state, paused ? OBS_MEDIA_STATE_PAUSED : OBS_MEDIA_STATE_PLAYING);
}

void mc_decoder_seek(struct mc_decoder *d, int64_t ms)
{
	if (!d || !d->cfg.is_file)
		return;
	if (ms < 0)
		ms = 0;
	pthread_mutex_lock(&d->ctl_mutex);
	d->seek_request_ms = ms;
	pthread_mutex_unlock(&d->ctl_mutex);
	set_i64(d, &d->time_ms, ms);
}

int64_t mc_decoder_get_time(struct mc_decoder *d)
{
	return d ? get_i64(d, &d->time_ms) : 0;
}

int64_t mc_decoder_get_duration(struct mc_decoder *d)
{
	return d ? get_i64(d, &d->duration_ms) : 0;
}

enum obs_media_state mc_decoder_get_state(struct mc_decoder *d)
{
	return d ? (enum obs_media_state)os_atomic_load_long(&d->state) : OBS_MEDIA_STATE_STOPPED;
}

/* Returns true when every stream still producing frames is queued far enough
 * ahead of real time. Streams are interleaved with an offset in most
 * containers (MPEG-TS muxers put audio up to ~1 s before the matching video),
 * so the most-behind stream decides, not the newest queued frame. */
static bool queue_is_ahead(struct mc_decoder *d, uint64_t horizon)
{
	const uint64_t stale = 2 * NS_PER_SEC;

	if (!d->open_first_target)
		return false; /* nothing decoded since (re)open */

	for (int slot = 0; slot <= MC_MAX_AUDIO_STREAMS; slot++) {
		if (!d->slot_expected[slot])
			continue;
		uint64_t last = d->slot_last_target[slot];
		if (!last) {
			/* decoder still filling up (frame threading delay):
			 * keep feeding it, unless it never produces anything */
			if (d->max_end_target < d->open_first_target + stale)
				return false;
			continue;
		}
		if (last + stale < d->max_end_target)
			continue; /* stream ended or sparse: ignore it */
		if (last < horizon)
			return false;
	}
	return true;
}

/* Blocks the read thread while the queue is far enough ahead of real time. */
static void wait_for_queue_space(struct mc_decoder *d)
{
	const uint64_t ahead = (uint64_t)d->cfg.buffer_ms * NS_PER_MS + 100 * NS_PER_MS;

	while (!d->stop) {
		pthread_mutex_lock(&d->queue_mutex);
		size_t num = d->queue.num;
		size_t video = d->queued_video;
		pthread_mutex_unlock(&d->queue_mutex);

		bool full = num >= MAX_QUEUE_ITEMS || video >= MAX_QUEUED_VIDEO;
		if (num == 0 || seek_pending(d) || (!full && !queue_is_ahead(d, play_now(d) + ahead)))
			return;
		os_event_timedwait(d->stop_event, 5);
	}
}

/* ------------------------------------------------------------------------ */
/* clock                                                                    */

static void reset_clock(struct mc_decoder *d, int64_t pts_ns, uint64_t now)
{
	d->clock_ts0 = pts_ns;
	d->clock_sys0 = d->next_base_sys ? d->next_base_sys : now + (uint64_t)d->cfg.buffer_ms * NS_PER_MS;
	d->next_base_sys = 0;
	d->clock_valid = true;
}

/* Media timestamp of a decoded frame (ns), extrapolated when missing. */
static int64_t frame_pts(struct mc_decoder *d, AVFrame *f, AVStream *st, int slot, int64_t duration_ns)
{
	int64_t ts = f->best_effort_timestamp;
	int64_t pts_ns;

	if (ts != AV_NOPTS_VALUE)
		pts_ns = av_rescale_q(ts, st->time_base, (AVRational){1, (int)NS_PER_SEC});
	else if (d->have_next[slot])
		pts_ns = d->next_pts[slot];
	else
		pts_ns = d->clock_valid ? d->clock_ts0 : 0;

	d->next_pts[slot] = pts_ns + duration_ns;
	d->have_next[slot] = true;
	return pts_ns;
}

/* Maps a media timestamp to the play clock time at which it must be played. */
static uint64_t frame_target(struct mc_decoder *d, int64_t pts_ns, int slot, int64_t duration_ns)
{
	uint64_t now = play_now(d);
	if (!d->clock_valid)
		reset_clock(d, pts_ns, now);

	int64_t target = (int64_t)d->clock_sys0 + (pts_ns - d->clock_ts0);
	int64_t late_limit = (int64_t)now - NS_PER_SEC;
	int64_t early_limit = (int64_t)now + (int64_t)d->cfg.buffer_ms * NS_PER_MS + 5 * NS_PER_SEC;

	/* timestamp jump (wrap, splice, new program) or clock drift: resync */
	if (target < late_limit || target > early_limit) {
		dlog(LOG_INFO, "timestamp discontinuity (%.3f s), resyncing clock",
		     (double)(target - (int64_t)now) / (double)NS_PER_SEC);
		reset_clock(d, pts_ns, now);
		target = (int64_t)d->clock_sys0;
	} else if (!d->cfg.is_file && target < (int64_t)now + (int64_t)(10 * NS_PER_MS) &&
		   d->live_shift < MAX_LIVE_SHIFT) {
		/* live input: a stream arrives later than the buffer allows
		 * (interleaving offset, network jitter): add latency once
		 * instead of playing it late forever */
		int64_t shift = (int64_t)now + 50 * NS_PER_MS - target;
		d->clock_sys0 += (uint64_t)shift;
		d->live_shift += shift;
		target += shift;
		dlog(LOG_INFO, "input late, adding %.0f ms of latency (total %.0f ms)", (double)shift / NS_PER_MS,
		     (double)d->live_shift / NS_PER_MS);
	}

	uint64_t end = (uint64_t)target + (uint64_t)duration_ns;
	if (end > d->max_end_target)
		d->max_end_target = end;
	d->slot_last_target[slot] = (uint64_t)target;
	if (!d->open_first_target)
		d->open_first_target = (uint64_t)target;

	return (uint64_t)target;
}

/* ------------------------------------------------------------------------ */
/* input                                                                    */

static int interrupt_cb(void *opaque)
{
	struct mc_decoder *d = opaque;
	return d->stop ? 1 : 0;
}

static AVCodecContext *open_codec(AVStream *st, bool video)
{
	const AVCodec *codec = avcodec_find_decoder(st->codecpar->codec_id);
	if (!codec) {
		dlog(LOG_WARNING, "no decoder for stream %d (%s)", st->index, avcodec_get_name(st->codecpar->codec_id));
		return NULL;
	}

	AVCodecContext *ctx = avcodec_alloc_context3(codec);
	if (!ctx)
		return NULL;

	if (avcodec_parameters_to_context(ctx, st->codecpar) < 0)
		goto fail;

	ctx->pkt_timebase = st->time_base;
	if (video)
		ctx->thread_count = 0; /* auto */

	int ret = avcodec_open2(ctx, codec, NULL);
	if (ret < 0) {
		char err[128];
		dlog(LOG_WARNING, "failed to open decoder %s: %s", codec->name, av_err(ret, err, sizeof(err)));
		goto fail;
	}
	return ctx;

fail:
	avcodec_free_context(&ctx);
	return NULL;
}

static void close_input(struct mc_decoder *d)
{
	avcodec_free_context(&d->vdec);
	for (int i = 0; i < d->naudio; i++)
		avcodec_free_context(&d->adec[i]);
	d->naudio = 0;
	d->video_index = -1;
	avformat_close_input(&d->fmt);
}

static bool open_input(struct mc_decoder *d)
{
	char err[128];
	int ret;

	if (!d->cfg.input || !*d->cfg.input) {
		set_status(d, "No input");
		return false;
	}

	set_status(d, "Opening %s", d->cfg.input);

	d->fmt = avformat_alloc_context();
	d->fmt->interrupt_callback.callback = interrupt_cb;
	d->fmt->interrupt_callback.opaque = d;

	AVDictionary *opts = NULL;
	if (d->cfg.options && *d->cfg.options) {
		if (av_dict_parse_string(&opts, d->cfg.options, "=", " ", 0) < 0)
			dlog(LOG_WARNING, "failed to parse FFmpeg options '%s'", d->cfg.options);
	}

	const AVInputFormat *ifmt = NULL;
	if (d->cfg.format && *d->cfg.format) {
		ifmt = av_find_input_format(d->cfg.format);
		if (!ifmt)
			dlog(LOG_WARNING, "unknown input format '%s', autodetecting", d->cfg.format);
	}

	ret = avformat_open_input(&d->fmt, d->cfg.input, ifmt, &opts);
	if (opts) {
		const AVDictionaryEntry *e = NULL;
		while ((e = av_dict_iterate(opts, e)))
			dlog(LOG_WARNING, "unused FFmpeg option '%s'", e->key);
		av_dict_free(&opts);
	}
	if (ret < 0) {
		if (!d->stop) {
			dlog(LOG_WARNING, "failed to open '%s': %s", d->cfg.input, av_err(ret, err, sizeof(err)));
			set_status(d, "Failed to open: %s", err);
		}
		return false;
	}

	ret = avformat_find_stream_info(d->fmt, NULL);
	if (ret < 0) {
		dlog(LOG_WARNING, "failed to find stream info: %s", av_err(ret, err, sizeof(err)));
		set_status(d, "Failed to read stream info: %s", err);
		avformat_close_input(&d->fmt);
		return false;
	}

	d->video_index = av_find_best_stream(d->fmt, AVMEDIA_TYPE_VIDEO, -1, -1, NULL, 0);
	if (d->video_index >= 0) {
		AVStream *st = d->fmt->streams[d->video_index];
		if (st->disposition & AV_DISPOSITION_ATTACHED_PIC) {
			d->video_index = -1;
		} else {
			d->vdec = open_codec(st, true);
			if (!d->vdec)
				d->video_index = -1;
		}
	}

	struct mc_stream_info infos[MC_MAX_AUDIO_STREAMS];
	memset(infos, 0, sizeof(infos));
	d->naudio = 0;

	for (unsigned i = 0; i < d->fmt->nb_streams; i++) {
		AVStream *st = d->fmt->streams[i];
		if (st->codecpar->codec_type != AVMEDIA_TYPE_AUDIO)
			continue;
		if (d->naudio >= MC_MAX_AUDIO_STREAMS) {
			dlog(LOG_WARNING, "more than %d audio streams, ignoring stream %u", MC_MAX_AUDIO_STREAMS, i);
			continue;
		}

		int a = d->naudio++;
		struct mc_stream_info *info = &infos[a];
		info->stream_index = (int)i;
		info->channels = st->codecpar->ch_layout.nb_channels;
		info->sample_rate = st->codecpar->sample_rate;
		snprintf(info->codec, sizeof(info->codec), "%s", avcodec_get_name(st->codecpar->codec_id));

		const AVDictionaryEntry *e = av_dict_get(st->metadata, "language", NULL, 0);
		if (e)
			snprintf(info->language, sizeof(info->language), "%s", e->value);
		e = av_dict_get(st->metadata, "title", NULL, 0);
		if (e)
			snprintf(info->title, sizeof(info->title), "%s", e->value);

		d->audio_index[a] = (int)i;
		d->adec[a] = open_codec(st, false); /* may be NULL: stream kept, silent */
	}

	dlog(LOG_INFO, "opened '%s' (%s): video=%s, %d audio stream(s)", d->cfg.input, d->fmt->iformat->name,
	     d->video_index >= 0 ? avcodec_get_name(d->fmt->streams[d->video_index]->codecpar->codec_id) : "none",
	     d->naudio);
	for (int a = 0; a < d->naudio; a++)
		dlog(LOG_INFO, "  audio %d: #%d %s %dch %d Hz lang=%s title=%s", a + 1, infos[a].stream_index,
		     infos[a].codec, infos[a].channels, infos[a].sample_rate, infos[a].language, infos[a].title);

	if (d->cb.streams)
		d->cb.streams(d->cb.opaque, infos, d->naudio, d->video_index >= 0);

	for (int s = 0; s <= MC_MAX_AUDIO_STREAMS; s++) {
		d->have_next[s] = false;
		d->slot_last_target[s] = 0;
		d->slot_expected[s] = s == VIDEO_SLOT ? d->vdec != NULL : (s < d->naudio && d->adec[s] != NULL);
	}
	d->open_first_target = 0;
	d->live_shift = 0;
	d->skip_until_ns = INT64_MIN;
	d->start_ns = d->fmt->start_time != AV_NOPTS_VALUE ? d->fmt->start_time * 1000 : 0;
	set_i64(d, &d->duration_ms, d->fmt->duration > 0 ? d->fmt->duration / 1000 : 0);
	os_atomic_set_long(&d->state, d->paused ? OBS_MEDIA_STATE_PAUSED : OBS_MEDIA_STATE_PLAYING);

	set_status(d, "Playing");
	return true;
}

/* ------------------------------------------------------------------------ */
/* decoding                                                                 */

static int64_t video_duration_ns(AVStream *st, AVFrame *f)
{
	if (f->duration > 0)
		return av_rescale_q(f->duration, st->time_base, (AVRational){1, (int)NS_PER_SEC});

	AVRational rate = st->avg_frame_rate.num ? st->avg_frame_rate : st->r_frame_rate;
	if (rate.num > 0 && rate.den > 0)
		return av_rescale(NS_PER_SEC, rate.den, rate.num);
	return NS_PER_SEC / 30;
}

static void receive_frames(struct mc_decoder *d, AVCodecContext *dec, AVStream *st, int audio_stream)
{
	for (;;) {
		AVFrame *f = av_frame_alloc();
		int ret = avcodec_receive_frame(dec, f);
		if (ret < 0) {
			av_frame_free(&f);
			return;
		}

		int64_t dur;
		int slot;
		if (audio_stream < 0) {
			dur = video_duration_ns(st, f);
			slot = VIDEO_SLOT;
		} else {
			dur = f->sample_rate > 0 ? av_rescale(f->nb_samples, NS_PER_SEC, f->sample_rate) : 0;
			slot = audio_stream;
		}

		int64_t pts_ns = frame_pts(d, f, st, slot, dur);
		d->decoded_any = true;

		/* after a seek: drop what precedes the requested position */
		if (pts_ns + dur <= d->skip_until_ns) {
			av_frame_free(&f);
			continue;
		}

		uint64_t target = frame_target(d, pts_ns, slot, dur);
		queue_push(d, f, audio_stream, target, pts_ns - d->start_ns);
	}
}

static void decode_packet(struct mc_decoder *d, AVCodecContext *dec, AVStream *st, int audio_stream,
			  const AVPacket *pkt)
{
	int ret = avcodec_send_packet(dec, pkt);
	if (ret == AVERROR(EAGAIN)) {
		receive_frames(d, dec, st, audio_stream);
		ret = avcodec_send_packet(dec, pkt);
	}
	if (ret < 0 && ret != AVERROR_EOF && ret != AVERROR(EAGAIN)) {
		char err[128];
		dlog(LOG_DEBUG, "decode error on stream %d: %s", st->index, av_err(ret, err, sizeof(err)));
	}
	receive_frames(d, dec, st, audio_stream);
}

static void flush_decoders(struct mc_decoder *d)
{
	if (d->vdec)
		decode_packet(d, d->vdec, d->fmt->streams[d->video_index], -1, NULL);
	for (int a = 0; a < d->naudio; a++)
		if (d->adec[a])
			decode_packet(d, d->adec[a], d->fmt->streams[d->audio_index[a]], a, NULL);
}

static void do_seek(struct mc_decoder *d)
{
	pthread_mutex_lock(&d->ctl_mutex);
	int64_t ms = d->seek_request_ms;
	d->seek_request_ms = -1;
	pthread_mutex_unlock(&d->ctl_mutex);

	int64_t ts = ms * 1000 + (d->fmt->start_time != AV_NOPTS_VALUE ? d->fmt->start_time : 0);
	int ret = avformat_seek_file(d->fmt, -1, INT64_MIN, ts, ts, 0);
	if (ret < 0) {
		char err[128];
		dlog(LOG_WARNING, "seek to %lld ms failed: %s", (long long)ms, av_err(ret, err, sizeof(err)));
	}

	if (d->vdec)
		avcodec_flush_buffers(d->vdec);
	for (int a = 0; a < d->naudio; a++)
		if (d->adec[a])
			avcodec_flush_buffers(d->adec[a]);

	queue_clear(d);
	d->clock_valid = false;
	d->next_base_sys = 0;
	for (int s = 0; s <= MC_MAX_AUDIO_STREAMS; s++) {
		d->have_next[s] = false;
		d->slot_last_target[s] = 0;
	}
	d->open_first_target = 0;
	d->skip_until_ns = ts * 1000;

	/* only now that the old frames are gone: show the new position even if paused */
	pthread_mutex_lock(&d->ctl_mutex);
	d->show_next_video = true;
	pthread_mutex_unlock(&d->ctl_mutex);

	dlog(LOG_INFO, "seek to %lld ms", (long long)ms);
}

enum demux_result { DEMUX_STOPPED, DEMUX_EOF, DEMUX_ERROR };

static enum demux_result demux_loop(struct mc_decoder *d)
{
	AVPacket *pkt = av_packet_alloc();
	enum demux_result result = DEMUX_STOPPED;

	while (!d->stop) {
		wait_for_queue_space(d);
		if (d->stop)
			break;

		if (seek_pending(d))
			do_seek(d);

		int ret = av_read_frame(d->fmt, pkt);
		if (ret < 0) {
			if (d->stop)
				break;
			char err[128];
			if (ret == AVERROR_EOF || avio_feof(d->fmt->pb)) {
				dlog(LOG_INFO, "end of input");
				result = DEMUX_EOF;
			} else {
				dlog(LOG_WARNING, "read error: %s", av_err(ret, err, sizeof(err)));
				set_status(d, "Read error: %s", err);
				result = DEMUX_ERROR;
			}
			flush_decoders(d);
			break;
		}

		if (pkt->stream_index == d->video_index && d->vdec) {
			decode_packet(d, d->vdec, d->fmt->streams[pkt->stream_index], -1, pkt);
		} else {
			for (int a = 0; a < d->naudio; a++) {
				if (d->audio_index[a] == pkt->stream_index) {
					if (d->adec[a])
						decode_packet(d, d->adec[a], d->fmt->streams[pkt->stream_index], a,
							      pkt);
					break;
				}
			}
		}
		av_packet_unref(pkt);
	}

	av_packet_free(&pkt);
	return result;
}

static void *read_thread(void *data)
{
	struct mc_decoder *d = data;
	os_set_thread_name("mc-media: read");

	while (!d->stop) {
		d->decoded_any = false;

		if (!open_input(d)) {
			if (d->stop)
				break;
			if (d->cfg.is_file) {
				os_atomic_set_long(&d->state, OBS_MEDIA_STATE_ERROR);
				break;
			}
			os_atomic_set_long(&d->state, OBS_MEDIA_STATE_BUFFERING);
			os_event_timedwait(d->stop_event, (unsigned long)d->cfg.reconnect_delay_ms);
			continue;
		}

		enum demux_result res = demux_loop(d);
		close_input(d);

		if (d->stop)
			break;

		if (d->cfg.is_file) {
			if (res == DEMUX_EOF && d->cfg.loop && d->decoded_any) {
				/* continue seamlessly right after the last queued frame */
				d->clock_valid = false;
				d->next_base_sys = d->max_end_target;
				continue;
			}
			set_status(d, res == DEMUX_EOF ? "Ended" : "Stopped after an error");
			break;
		}

		/* network input: reconnect */
		os_atomic_set_long(&d->state, OBS_MEDIA_STATE_BUFFERING);
		set_status(d, "Disconnected, reconnecting in %d s", d->cfg.reconnect_delay_ms / 1000);
		d->clock_valid = false;
		d->next_base_sys = 0;
		os_event_timedwait(d->stop_event, (unsigned long)d->cfg.reconnect_delay_ms);
	}

	d->read_done = true;
	return NULL;
}

/* ------------------------------------------------------------------------ */
/* output conversion                                                        */

static enum video_format convert_pixel_format(int f)
{
	switch (f) {
	case AV_PIX_FMT_YUV420P:
	case AV_PIX_FMT_YUVJ420P:
		return VIDEO_FORMAT_I420;
	case AV_PIX_FMT_NV12:
		return VIDEO_FORMAT_NV12;
	case AV_PIX_FMT_YUYV422:
		return VIDEO_FORMAT_YUY2;
	case AV_PIX_FMT_YVYU422:
		return VIDEO_FORMAT_YVYU;
	case AV_PIX_FMT_UYVY422:
		return VIDEO_FORMAT_UYVY;
	case AV_PIX_FMT_YUV422P:
	case AV_PIX_FMT_YUVJ422P:
		return VIDEO_FORMAT_I422;
	case AV_PIX_FMT_YUV444P:
	case AV_PIX_FMT_YUVJ444P:
		return VIDEO_FORMAT_I444;
	case AV_PIX_FMT_RGBA:
		return VIDEO_FORMAT_RGBA;
	case AV_PIX_FMT_BGRA:
		return VIDEO_FORMAT_BGRA;
	case AV_PIX_FMT_BGR0:
		return VIDEO_FORMAT_BGRX;
	case AV_PIX_FMT_YUVA420P:
		return VIDEO_FORMAT_I40A;
	case AV_PIX_FMT_YUVA422P:
		return VIDEO_FORMAT_I42A;
	case AV_PIX_FMT_YUVA444P:
		return VIDEO_FORMAT_YUVA;
	case AV_PIX_FMT_YUV420P10LE:
		return VIDEO_FORMAT_I010;
	case AV_PIX_FMT_P010LE:
		return VIDEO_FORMAT_P010;
	case AV_PIX_FMT_YUV422P10LE:
		return VIDEO_FORMAT_I210;
	case AV_PIX_FMT_YUV444P12LE:
		return VIDEO_FORMAT_I412;
	case AV_PIX_FMT_YUVA444P12LE:
		return VIDEO_FORMAT_YA2L;
	default:
		return VIDEO_FORMAT_NONE;
	}
}

static bool is_full_range_pix_fmt(int f)
{
	return f == AV_PIX_FMT_YUVJ420P || f == AV_PIX_FMT_YUVJ422P || f == AV_PIX_FMT_YUVJ444P;
}

static enum video_colorspace convert_color_space(enum AVColorSpace s, enum AVColorTransferCharacteristic trc,
						 enum AVColorPrimaries primaries)
{
	switch (s) {
	case AVCOL_SPC_BT709:
		return (trc == AVCOL_TRC_IEC61966_2_1) ? VIDEO_CS_SRGB : VIDEO_CS_709;
	case AVCOL_SPC_FCC:
	case AVCOL_SPC_BT470BG:
	case AVCOL_SPC_SMPTE170M:
	case AVCOL_SPC_SMPTE240M:
		return VIDEO_CS_601;
	case AVCOL_SPC_BT2020_NCL:
		return (trc == AVCOL_TRC_ARIB_STD_B67) ? VIDEO_CS_2100_HLG : VIDEO_CS_2100_PQ;
	default:
		if (primaries == AVCOL_PRI_BT2020)
			return (trc == AVCOL_TRC_ARIB_STD_B67) ? VIDEO_CS_2100_HLG : VIDEO_CS_2100_PQ;
		return VIDEO_CS_DEFAULT;
	}
}

static void output_video(struct mc_decoder *d, AVFrame *f, uint64_t ts)
{
	struct obs_source_frame *out = &d->obs_frame;
	enum video_format format = convert_pixel_format(f->format);
	AVFrame *src = f;

	if (format == VIDEO_FORMAT_NONE) {
		/* uncommon pixel format: convert to BGRA */
		d->sws = sws_getCachedContext(d->sws, f->width, f->height, f->format, f->width, f->height,
					      AV_PIX_FMT_BGRA, SWS_BILINEAR, NULL, NULL, NULL);
		if (!d->sws)
			return;

		if (!d->sws_frame || d->sws_frame->width != f->width || d->sws_frame->height != f->height) {
			av_frame_free(&d->sws_frame);
			d->sws_frame = av_frame_alloc();
			d->sws_frame->format = AV_PIX_FMT_BGRA;
			d->sws_frame->width = f->width;
			d->sws_frame->height = f->height;
			if (av_frame_get_buffer(d->sws_frame, 0) < 0) {
				av_frame_free(&d->sws_frame);
				return;
			}
		}
		sws_scale(d->sws, (const uint8_t *const *)f->data, f->linesize, 0, f->height, d->sws_frame->data,
			  d->sws_frame->linesize);
		src = d->sws_frame;
		format = VIDEO_FORMAT_BGRA;
	}

	memset(out, 0, sizeof(*out));
	for (int i = 0; i < MAX_AV_PLANES && i < AV_NUM_DATA_POINTERS; i++) {
		out->data[i] = src->data[i];
		out->linesize[i] = (uint32_t)abs(src->linesize[i]);
	}
	out->width = (uint32_t)f->width;
	out->height = (uint32_t)f->height;
	out->format = format;
	out->timestamp = ts;

	enum video_range_type range = (f->color_range == AVCOL_RANGE_JPEG || is_full_range_pix_fmt(f->format))
					      ? VIDEO_RANGE_FULL
					      : VIDEO_RANGE_PARTIAL;
	enum video_colorspace cs = convert_color_space(f->colorspace, f->color_trc, f->color_primaries);

	out->full_range = range == VIDEO_RANGE_FULL;
	video_format_get_parameters_for_format(cs, range, format, out->color_matrix, out->color_range_min,
					       out->color_range_max);

	switch (f->color_trc) {
	case AVCOL_TRC_SMPTE2084:
		out->trc = VIDEO_TRC_PQ;
		break;
	case AVCOL_TRC_ARIB_STD_B67:
		out->trc = VIDEO_TRC_HLG;
		break;
	default:
		out->trc = VIDEO_TRC_DEFAULT;
		break;
	}

	d->cb.video(d->cb.opaque, out);
}

static bool ensure_abuf(struct mc_decoder *d, int channels, int samples)
{
	if (samples <= d->abuf_size)
		return true;
	for (int c = 0; c < MC_MAX_CHANNELS; c++) {
		bfree(d->abuf[c]);
		d->abuf[c] = NULL;
	}
	d->abuf_size = 0;
	for (int c = 0; c < MC_MAX_CHANNELS; c++)
		d->abuf[c] = bmalloc(sizeof(float) * (size_t)samples);
	d->abuf_size = samples;
	UNUSED_PARAMETER(channels);
	return true;
}

/* Converts any FFmpeg sample format to float planar. */
static const float *const *audio_to_float_planar(struct mc_decoder *d, AVFrame *f, int channels)
{
	const int n = f->nb_samples;

	if (f->format == AV_SAMPLE_FMT_FLTP)
		return (const float *const *)f->extended_data;

	ensure_abuf(d, channels, n);

	const bool planar = av_sample_fmt_is_planar(f->format) != 0;
	const enum AVSampleFormat packed = av_get_packed_sample_fmt(f->format);

	for (int c = 0; c < channels; c++) {
		float *dst = d->abuf[c];
		const uint8_t *plane = planar ? f->extended_data[c] : f->extended_data[0];
		const int step = planar ? 1 : channels;
		const int off = planar ? 0 : c;

		switch (packed) {
		case AV_SAMPLE_FMT_U8:
			for (int i = 0; i < n; i++)
				dst[i] = ((float)plane[i * step + off] - 128.0f) / 128.0f;
			break;
		case AV_SAMPLE_FMT_S16:
			for (int i = 0; i < n; i++)
				dst[i] = (float)((const int16_t *)plane)[i * step + off] / 32768.0f;
			break;
		case AV_SAMPLE_FMT_S32:
			for (int i = 0; i < n; i++)
				dst[i] = (float)((double)((const int32_t *)plane)[i * step + off] / 2147483648.0);
			break;
		case AV_SAMPLE_FMT_S64:
			for (int i = 0; i < n; i++)
				dst[i] = (float)((double)((const int64_t *)plane)[i * step + off] /
						 9223372036854775808.0);
			break;
		case AV_SAMPLE_FMT_FLT:
			for (int i = 0; i < n; i++)
				dst[i] = ((const float *)plane)[i * step + off];
			break;
		case AV_SAMPLE_FMT_DBL:
			for (int i = 0; i < n; i++)
				dst[i] = (float)((const double *)plane)[i * step + off];
			break;
		default:
			memset(dst, 0, sizeof(float) * (size_t)n);
			break;
		}
	}
	return (const float *const *)d->abuf;
}

static void output_audio(struct mc_decoder *d, AVFrame *f, int audio_stream, uint64_t ts)
{
	int channels = f->ch_layout.nb_channels;
	if (channels <= 0 || f->nb_samples <= 0 || f->sample_rate <= 0)
		return;
	if (channels > MC_MAX_CHANNELS)
		channels = MC_MAX_CHANNELS;

	const float *const *planes = audio_to_float_planar(d, f, channels);
	d->cb.audio(d->cb.opaque, audio_stream, planes, channels, (uint32_t)f->nb_samples, (uint32_t)f->sample_rate,
		    ts);
}

static void *out_thread(void *data)
{
	struct mc_decoder *d = data;
	os_set_thread_name("mc-media: output");

	while (!d->stop) {
		pthread_mutex_lock(&d->queue_mutex);
		if (!d->queue.num) {
			bool done = d->read_done;
			pthread_mutex_unlock(&d->queue_mutex);
			if (done)
				break;
			os_event_timedwait(d->stop_event, 2);
			continue;
		}

		pthread_mutex_lock(&d->ctl_mutex);
		bool show_one = d->show_next_video && d->paused;
		if (!d->paused)
			d->show_next_video = false;
		pthread_mutex_unlock(&d->ctl_mutex);

		if (show_one) {
			/* paused seek: show the first video frame at the new position */
			size_t v = 0;
			while (v < d->queue.num && d->queue.array[v].audio_stream >= 0)
				v++;
			if (v == d->queue.num) {
				pthread_mutex_unlock(&d->queue_mutex);
				os_event_timedwait(d->stop_event, 2);
				continue;
			}
			struct frame_item vitem = d->queue.array[v];
			da_erase(d->queue, v);
			d->queued_video--;
			pthread_mutex_unlock(&d->queue_mutex);

			pthread_mutex_lock(&d->ctl_mutex);
			d->show_next_video = false;
			pthread_mutex_unlock(&d->ctl_mutex);

			set_i64(d, &d->time_ms, vitem.media_ns / NS_PER_MS);
			output_video(d, vitem.frame, os_gettime_ns());
			av_frame_free(&vitem.frame);
			continue;
		}

		struct frame_item item = d->queue.array[0];
		uint64_t now = play_now(d);
		if (item.target > now + NS_PER_MS) {
			pthread_mutex_unlock(&d->queue_mutex);
			uint64_t wait = item.target - now - NS_PER_MS / 2;
			if (wait > 2 * NS_PER_MS)
				wait = 2 * NS_PER_MS;
			os_sleepto_ns(os_gettime_ns() + wait);
			continue;
		}
		size_t queued = d->queue.num - 1;
		da_erase(d->queue, 0);
		if (item.audio_stream < 0)
			d->queued_video--;
		pthread_mutex_unlock(&d->queue_mutex);

		set_i64(d, &d->time_ms, item.media_ns / NS_PER_MS);
		/* OBS timestamps are system time: add back the time spent paused */
		uint64_t out_ts = item.target + get_paused_total(d);

		int64_t late = (int64_t)(now - item.target);
		if (item.target < now && late > 20 * NS_PER_MS) {
			d->stat_late++;
			if (late > d->stat_max_late)
				d->stat_max_late = late;
		}
		if (item.audio_stream < 0)
			d->stat_video++;
		else
			d->stat_audio++;
		if (!d->stat_start)
			d->stat_start = now;
		if (now - d->stat_start >= 10 * NS_PER_SEC) {
			double secs = (double)(now - d->stat_start) / (double)NS_PER_SEC;
			dlog(LOG_DEBUG, "output: %.1f video fps, %.1f audio blocks/s, %llu late (max %.1f ms), %zu queued",
			     (double)d->stat_video / secs, (double)d->stat_audio / secs,
			     (unsigned long long)d->stat_late, (double)d->stat_max_late / (double)NS_PER_MS, queued);
			d->stat_start = now;
			d->stat_video = d->stat_audio = d->stat_late = 0;
			d->stat_max_late = 0;
		}

		if (item.audio_stream < 0)
			output_video(d, item.frame, out_ts);
		else
			output_audio(d, item.frame, item.audio_stream, out_ts);

		av_frame_free(&item.frame);
	}

	if (!d->stop) {
		if (os_atomic_load_long(&d->state) != OBS_MEDIA_STATE_ERROR)
			os_atomic_set_long(&d->state, OBS_MEDIA_STATE_ENDED);
		if (d->cfg.clear_on_end)
			d->cb.video(d->cb.opaque, NULL);
		if (d->cb.ended)
			d->cb.ended(d->cb.opaque);
	}

	return NULL;
}

/* ------------------------------------------------------------------------ */
/* lifetime                                                                 */

struct mc_decoder *mc_decoder_create(const struct mc_decoder_config *config, const struct mc_decoder_callbacks *cb)
{
	struct mc_decoder *d = bzalloc(sizeof(*d));
	config_copy(&d->cfg, config);
	d->cb = *cb;
	d->video_index = -1;

	if (d->cfg.buffer_ms < 0)
		d->cfg.buffer_ms = 0;
	if (d->cfg.reconnect_delay_ms < 100)
		d->cfg.reconnect_delay_ms = 100;

	pthread_mutex_init(&d->queue_mutex, NULL);
	pthread_mutex_init(&d->ctl_mutex, NULL);
	d->seek_request_ms = -1;
	d->skip_until_ns = INT64_MIN;
	d->state = OBS_MEDIA_STATE_OPENING;
	da_init(d->queue);
	os_event_init(&d->stop_event, OS_EVENT_TYPE_MANUAL);

	if (pthread_create(&d->read_thread, NULL, read_thread, d) == 0)
		d->read_started = true;
	if (pthread_create(&d->out_thread, NULL, out_thread, d) == 0)
		d->out_started = true;

	if (!d->read_started || !d->out_started) {
		dlog(LOG_ERROR, "failed to start decoder threads");
		mc_decoder_destroy(d);
		return NULL;
	}
	return d;
}

void mc_decoder_destroy(struct mc_decoder *d)
{
	if (!d)
		return;

	d->stop = true;
	os_event_signal(d->stop_event);

	if (d->read_started)
		pthread_join(d->read_thread, NULL);
	if (d->out_started)
		pthread_join(d->out_thread, NULL);

	close_input(d);
	queue_clear(d);
	da_free(d->queue);

	sws_freeContext(d->sws);
	av_frame_free(&d->sws_frame);
	for (int c = 0; c < MC_MAX_CHANNELS; c++)
		bfree(d->abuf[c]);

	os_event_destroy(d->stop_event);
	pthread_mutex_destroy(&d->queue_mutex);
	pthread_mutex_destroy(&d->ctl_mutex);
	mc_decoder_config_free(&d->cfg);
	bfree(d);
}
