/*
 * obs-audio-multichannel - "Multichannel Media Source"
 *
 * Plays a file or a network stream (SRT, UDP, RTMP, HLS... anything FFmpeg
 * opens) and outputs its video plus one selectable audio stream. Every other
 * audio stream is output by a "Multichannel Audio Track" source, created
 * automatically when the input is opened.
 *
 * The media source owns its track sources and reports them as active children
 * (enum_active_sources): they are activated with it, so the mixer shows one
 * fader per audio stream without them being scene items. They are public
 * sources, saved with the scene collection, and re-adopted on load.
 */
#include "mc-common.h"

#include <util/bmem.h>
#include <util/darray.h>
#include <util/dstr.h>
#include <util/threading.h>

#define S_IS_FILE "is_local_file"
#define S_FILE "local_file"
#define S_INPUT "input"
#define S_FORMAT "input_format"
#define S_OPTIONS "ffmpeg_options"
#define S_LOOP "looping"
#define S_BUFFER "buffer_ms"
#define S_RECONNECT "reconnect_delay_sec"
#define S_CLOSE_INACTIVE "close_when_inactive"
#define S_CLEAR_END "clear_on_media_end"
#define S_RESTART_ACTIVE "restart_on_activate"
#define S_MAIN_STREAM "main_audio_stream"
#define S_MAIN_CHANNELS "main_audio_channels"
#define S_INFO "info"
#define S_AUTO_TRACKS "auto_create_tracks"

#define T_(s) obs_module_text(s)

struct mc_media {
	obs_source_t *source;
	char *uuid;

	pthread_mutex_t mutex; /* protects the fields below */
	struct mc_stream_info infos[MC_MAX_AUDIO_STREAMS];
	int ninfos;
	bool has_video;
	bool streams_known;
	char status[512];

	DARRAY(obs_source_t *) tracks; /* owned track sources (refs), protected by mutex */

	volatile long main_stream; /* -1 = none */
	volatile long main_chsel;
	volatile bool auto_tracks;

	/* protected by play_mutex (UI, video and media control threads) */
	pthread_mutex_t play_mutex;
	struct mc_decoder *decoder;
	struct mc_decoder_config cfg;
	bool close_when_inactive;
	bool restart_on_activate;
	bool active;
	bool stopped; /* stopped by the user (media controls) */
};

/* ------------------------------------------------------------------------ */
/* decoder callbacks (decoder threads)                                      */

static void cb_video(void *opaque, struct obs_source_frame *frame)
{
	struct mc_media *s = opaque;
	obs_source_output_video(s->source, frame);
}

static void cb_audio(void *opaque, int audio_stream, const float *const *planes, int channels, uint32_t frames,
		     uint32_t sample_rate, uint64_t timestamp)
{
	struct mc_media *s = opaque;

	if (audio_stream == (int)os_atomic_load_long(&s->main_stream))
		mc_emit_audio(s->source, (int)os_atomic_load_long(&s->main_chsel), planes, channels, frames,
			      sample_rate, timestamp);

	mc_registry_dispatch(s->uuid, audio_stream, planes, channels, frames, sample_rate, timestamp);
}

static void queue_ensure_tracks(struct mc_media *s);

static void cb_streams(void *opaque, const struct mc_stream_info *infos, int count, bool has_video)
{
	struct mc_media *s = opaque;

	pthread_mutex_lock(&s->mutex);
	bool changed = !s->streams_known || count != s->ninfos || has_video != s->has_video ||
		       memcmp(infos, s->infos, sizeof(*infos) * (size_t)count) != 0;
	memcpy(s->infos, infos, sizeof(*infos) * (size_t)count);
	s->ninfos = count;
	s->has_video = has_video;
	s->streams_known = true;
	pthread_mutex_unlock(&s->mutex);

	if (changed)
		obs_source_update_properties(s->source);
	if (count > 0)
		queue_ensure_tracks(s);
}

static void cb_status(void *opaque, const char *status)
{
	struct mc_media *s = opaque;
	pthread_mutex_lock(&s->mutex);
	snprintf(s->status, sizeof(s->status), "%s", status);
	pthread_mutex_unlock(&s->mutex);
}

/* ------------------------------------------------------------------------ */
/* playback control                                                         */

static void cb_ended(void *opaque)
{
	struct mc_media *s = opaque;
	obs_source_media_ended(s->source);
}

/* the functions below are called with play_mutex held */

static void stop_decoder(struct mc_media *s)
{
	if (s->decoder) {
		mc_decoder_destroy(s->decoder);
		s->decoder = NULL;
	}
}

static void start_decoder(struct mc_media *s)
{
	stop_decoder(s);
	s->stopped = false;

	if (!s->cfg.input || !*s->cfg.input) {
		cb_status(s, T_("Status.NoInput"));
		obs_source_output_video(s->source, NULL);
		return;
	}

	struct mc_decoder_callbacks cb = {
		.opaque = s,
		.video = cb_video,
		.audio = cb_audio,
		.streams = cb_streams,
		.status = cb_status,
		.ended = cb_ended,
	};
	s->decoder = mc_decoder_create(&s->cfg, &cb);
}

static bool decoder_finished(struct mc_media *s)
{
	if (!s->decoder)
		return true;
	enum obs_media_state st = mc_decoder_get_state(s->decoder);
	return st == OBS_MEDIA_STATE_ENDED || st == OBS_MEDIA_STATE_ERROR;
}

static bool should_play(struct mc_media *s)
{
	return !s->close_when_inactive || s->active;
}

bool mc_media_get_streams(obs_source_t *source, struct mc_stream_info *out, int max, int *count)
{
	if (!source || strcmp(obs_source_get_unversioned_id(source), MC_MEDIA_SOURCE_ID) != 0)
		return false;

	struct mc_media *s = obs_obj_get_data(source);
	if (!s)
		return false;

	pthread_mutex_lock(&s->mutex);
	int n = s->ninfos < max ? s->ninfos : max;
	memcpy(out, s->infos, sizeof(*out) * (size_t)n);
	*count = n;
	pthread_mutex_unlock(&s->mutex);
	return true;
}

/* ------------------------------------------------------------------------ */
/* obs_source_info                                                          */

static const char *media_get_name(void *type_data)
{
	UNUSED_PARAMETER(type_data);
	return T_("MediaSource");
}

static void media_update(void *data, obs_data_t *settings)
{
	struct mc_media *s = data;
	struct mc_decoder_config cfg = {0};

	cfg.is_file = obs_data_get_bool(settings, S_IS_FILE);
	cfg.input = bstrdup(obs_data_get_string(settings, cfg.is_file ? S_FILE : S_INPUT));
	cfg.format = bstrdup(cfg.is_file ? "" : obs_data_get_string(settings, S_FORMAT));
	cfg.options = bstrdup(obs_data_get_string(settings, S_OPTIONS));
	cfg.loop = cfg.is_file && obs_data_get_bool(settings, S_LOOP);
	cfg.clear_on_end = obs_data_get_bool(settings, S_CLEAR_END);
	cfg.buffer_ms = (int)obs_data_get_int(settings, S_BUFFER);
	cfg.reconnect_delay_ms = (int)obs_data_get_int(settings, S_RECONNECT) * 1000;

	os_atomic_set_long(&s->main_stream, (long)obs_data_get_int(settings, S_MAIN_STREAM));
	os_atomic_set_long(&s->main_chsel, (long)obs_data_get_int(settings, S_MAIN_CHANNELS));

	pthread_mutex_lock(&s->play_mutex);

	bool auto_tracks = obs_data_get_bool(settings, S_AUTO_TRACKS);
	bool was_auto = os_atomic_set_bool(&s->auto_tracks, auto_tracks);
	if (auto_tracks && !was_auto && s->decoder)
		queue_ensure_tracks(s);

	bool close_when_inactive = obs_data_get_bool(settings, S_CLOSE_INACTIVE);
	bool restart = !mc_decoder_config_equal(&cfg, &s->cfg) || close_when_inactive != s->close_when_inactive ||
		       (!s->decoder && !s->stopped);

	mc_decoder_config_free(&s->cfg);
	s->cfg = cfg;
	s->close_when_inactive = close_when_inactive;
	s->restart_on_activate = cfg.is_file && obs_data_get_bool(settings, S_RESTART_ACTIVE);

	if (restart) {
		if (should_play(s)) {
			start_decoder(s);
		} else {
			stop_decoder(s);
			cb_status(s, T_("Status.Inactive"));
		}
	}

	pthread_mutex_unlock(&s->play_mutex);
}

static void media_removed(void *data, calldata_t *cd);
static void media_renamed(void *data, calldata_t *cd);

static void *media_create(obs_data_t *settings, obs_source_t *source)
{
	struct mc_media *s = bzalloc(sizeof(*s));
	s->source = source;
	s->uuid = bstrdup(obs_source_get_uuid(source));
	pthread_mutex_init(&s->mutex, NULL);
	pthread_mutex_init(&s->play_mutex, NULL);
	da_init(s->tracks);

	signal_handler_t *sh = obs_source_get_signal_handler(source);
	signal_handler_connect(sh, "remove", media_removed, s);
	signal_handler_connect(sh, "rename", media_renamed, s);

	media_update(s, settings);
	return s;
}

static void media_destroy(void *data)
{
	struct mc_media *s = data;

	signal_handler_t *sh = obs_source_get_signal_handler(s->source);
	signal_handler_disconnect(sh, "remove", media_removed, s);
	signal_handler_disconnect(sh, "rename", media_renamed, s);

	pthread_mutex_lock(&s->play_mutex);
	stop_decoder(s);
	pthread_mutex_unlock(&s->play_mutex);

	for (size_t i = 0; i < s->tracks.num; i++)
		obs_source_release(s->tracks.array[i]);
	da_free(s->tracks);

	mc_decoder_config_free(&s->cfg);
	pthread_mutex_destroy(&s->play_mutex);
	pthread_mutex_destroy(&s->mutex);
	bfree(s->uuid);
	bfree(s);
}

static void media_activate(void *data)
{
	struct mc_media *s = data;
	bool started = false;

	pthread_mutex_lock(&s->play_mutex);
	s->active = true;
	if ((s->close_when_inactive && !s->decoder && !s->stopped) || s->restart_on_activate) {
		start_decoder(s);
		started = true;
	}
	pthread_mutex_unlock(&s->play_mutex);

	if (started)
		obs_source_media_started(s->source);
}

static void media_deactivate(void *data)
{
	struct mc_media *s = data;

	pthread_mutex_lock(&s->play_mutex);
	s->active = false;
	if (s->close_when_inactive) {
		stop_decoder(s);
		obs_source_output_video(s->source, NULL);
		cb_status(s, T_("Status.Inactive"));
	}
	pthread_mutex_unlock(&s->play_mutex);
}

/* ------------------------------------------------------------------------ */
/* media controls (play / pause / stop / restart / seek)                    */

static void media_play_pause(void *data, bool pause)
{
	struct mc_media *s = data;
	bool started = false;

	pthread_mutex_lock(&s->play_mutex);
	if (decoder_finished(s)) {
		if (!pause) {
			start_decoder(s); /* play after stop / end: start over */
			started = true;
		}
	} else {
		mc_decoder_set_paused(s->decoder, pause);
	}
	pthread_mutex_unlock(&s->play_mutex);

	if (started)
		obs_source_media_started(s->source);
}

static void media_restart(void *data)
{
	struct mc_media *s = data;
	pthread_mutex_lock(&s->play_mutex);
	start_decoder(s);
	pthread_mutex_unlock(&s->play_mutex);
	obs_source_media_started(s->source);
}

static void media_stop(void *data)
{
	struct mc_media *s = data;
	pthread_mutex_lock(&s->play_mutex);
	stop_decoder(s);
	s->stopped = true;
	pthread_mutex_unlock(&s->play_mutex);

	obs_source_output_video(s->source, NULL);
	cb_status(s, T_("Status.Stopped"));
}

static int64_t media_get_duration(void *data)
{
	struct mc_media *s = data;
	pthread_mutex_lock(&s->play_mutex);
	int64_t v = s->cfg.is_file ? mc_decoder_get_duration(s->decoder) : 0;
	pthread_mutex_unlock(&s->play_mutex);
	return v;
}

static int64_t media_get_time(void *data)
{
	struct mc_media *s = data;
	pthread_mutex_lock(&s->play_mutex);
	int64_t v = s->cfg.is_file ? mc_decoder_get_time(s->decoder) : 0;
	pthread_mutex_unlock(&s->play_mutex);
	return v;
}

static void media_set_time(void *data, int64_t ms)
{
	struct mc_media *s = data;
	bool started = false;

	pthread_mutex_lock(&s->play_mutex);
	if (s->cfg.is_file) {
		if (decoder_finished(s)) {
			start_decoder(s);
			started = true;
		}
		mc_decoder_seek(s->decoder, ms);
	}
	pthread_mutex_unlock(&s->play_mutex);

	if (started)
		obs_source_media_started(s->source);
}

static enum obs_media_state media_get_state(void *data)
{
	struct mc_media *s = data;
	pthread_mutex_lock(&s->play_mutex);
	enum obs_media_state st = s->decoder ? mc_decoder_get_state(s->decoder) : OBS_MEDIA_STATE_STOPPED;
	pthread_mutex_unlock(&s->play_mutex);
	return st;
}

static void media_defaults(obs_data_t *settings)
{
	obs_data_set_default_bool(settings, S_IS_FILE, true);
	obs_data_set_default_bool(settings, S_LOOP, true);
	obs_data_set_default_int(settings, S_BUFFER, 300);
	obs_data_set_default_int(settings, S_RECONNECT, 2);
	obs_data_set_default_bool(settings, S_CLOSE_INACTIVE, false);
	obs_data_set_default_bool(settings, S_CLEAR_END, true);
	obs_data_set_default_bool(settings, S_RESTART_ACTIVE, false);
	obs_data_set_default_int(settings, S_MAIN_STREAM, 0);
	obs_data_set_default_int(settings, S_MAIN_CHANNELS, MC_CH_ALL);
	obs_data_set_default_bool(settings, S_AUTO_TRACKS, true);
}

/* ------------------------------------------------------------------------ */
/* owned track sources                                                      */

static char *unique_source_name(const char *base)
{
	struct dstr name = {0};
	dstr_copy(&name, base);

	for (int i = 2;; i++) {
		obs_source_t *existing = obs_get_source_by_name(name.array);
		if (!existing)
			break;
		obs_source_release(existing);
		dstr_printf(&name, "%s (%d)", base, i);
	}
	return name.array;
}

/* UI thread: creates a track source for each audio stream that has no fader */
static void ensure_tracks(struct mc_media *s)
{
	if (!os_atomic_load_bool(&s->auto_tracks))
		return;

	struct mc_stream_info infos[MC_MAX_AUDIO_STREAMS];
	int count = 0;
	mc_media_get_streams(s->source, infos, MC_MAX_AUDIO_STREAMS, &count);

	int main_stream = (int)os_atomic_load_long(&s->main_stream);

	for (int i = 0; i < count; i++) {
		if (i == main_stream || mc_registry_count(s->uuid, i) > 0)
			continue;

		char label[256];
		struct dstr base = {0};
		mc_stream_label(label, sizeof(label), i, NULL);
		dstr_printf(&base, "%s - %s", obs_source_get_name(s->source), label);
		if (*infos[i].language)
			dstr_catf(&base, " [%s]", infos[i].language);
		if (*infos[i].title)
			dstr_catf(&base, " %s", infos[i].title);
		char *name = unique_source_name(base.array);
		dstr_free(&base);

		obs_data_t *settings = obs_data_create();
		obs_data_set_string(settings, "parent_uuid", s->uuid);
		obs_data_set_int(settings, "audio_stream", i);
		obs_data_set_int(settings, "channels", MC_CH_ALL);
		obs_source_t *track = obs_source_create(MC_AUDIO_TRACK_ID, name, settings, NULL);
		obs_data_release(settings);

		if (track) {
			pthread_mutex_lock(&s->mutex);
			da_push_back(s->tracks, &track); /* keeps the creation reference */
			pthread_mutex_unlock(&s->mutex);
			obs_source_add_active_child(s->source, track);
			mclog(LOG_INFO, "created audio track source '%s'", name);
		}
		bfree(name);
	}
}

static void ensure_tracks_task(void *param)
{
	obs_weak_source_t *weak = param;
	obs_source_t *source = obs_weak_source_get_source(weak);
	obs_weak_source_release(weak);
	if (!source)
		return;

	struct mc_media *s = obs_obj_get_data(source);
	if (s && !obs_source_removed(source))
		ensure_tracks(s);
	obs_source_release(source);
}

static void queue_ensure_tracks(struct mc_media *s)
{
	if (!os_atomic_load_bool(&s->auto_tracks))
		return;
	obs_queue_task(OBS_TASK_UI, ensure_tracks_task, obs_source_get_weak_source(s->source), false);
}

/* Takes a reference on a track linked to a media source (scene collection
 * load, or a track re-linked by the user), so it is activated with it. */
void mc_media_adopt_track(const char *parent_uuid, obs_source_t *track)
{
	if (!parent_uuid || !*parent_uuid)
		return;

	obs_source_t *parent = obs_get_source_by_uuid(parent_uuid);
	if (!parent)
		return;

	if (strcmp(obs_source_get_unversioned_id(parent), MC_MEDIA_SOURCE_ID) == 0) {
		struct mc_media *s = obs_obj_get_data(parent);
		obs_source_t *ref = NULL;

		if (s) {
			pthread_mutex_lock(&s->mutex);
			bool owned = false;
			for (size_t i = 0; i < s->tracks.num; i++)
				owned |= s->tracks.array[i] == track;
			if (!owned) {
				ref = obs_source_get_ref(track);
				if (ref)
					da_push_back(s->tracks, &ref);
			}
			pthread_mutex_unlock(&s->mutex);
		}
		if (ref)
			obs_source_add_active_child(parent, track);
	}
	obs_source_release(parent);
}

#define MAX_CHILDREN 64

static size_t copy_tracks(struct mc_media *s, obs_source_t **out)
{
	size_t n = 0;
	pthread_mutex_lock(&s->mutex);
	for (size_t i = 0; i < s->tracks.num && n < MAX_CHILDREN; i++) {
		obs_source_t *ref = obs_source_get_ref(s->tracks.array[i]);
		if (ref)
			out[n++] = ref;
	}
	pthread_mutex_unlock(&s->mutex);
	return n;
}

static void media_enum_active_sources(void *data, obs_source_enum_proc_t enum_callback, void *param)
{
	struct mc_media *s = data;
	obs_source_t *children[MAX_CHILDREN];
	size_t n = copy_tracks(s, children);

	for (size_t i = 0; i < n; i++) {
		enum_callback(s->source, children[i], param);
		obs_source_release(children[i]);
	}
}

/* the user deleted the media source: delete its tracks too */
static void media_removed(void *data, calldata_t *cd)
{
	UNUSED_PARAMETER(cd);
	struct mc_media *s = data;
	obs_source_t *children[MAX_CHILDREN];
	size_t n = copy_tracks(s, children);

	for (size_t i = 0; i < n; i++) {
		obs_source_remove(children[i]);
		obs_source_release(children[i]);
	}
}

/* the media source was renamed: rename its "<old> - ..." tracks to "<new> - ..." */
static void media_renamed(void *data, calldata_t *cd)
{
	struct mc_media *s = data;
	const char *prev = calldata_string(cd, "prev_name");
	const char *next = calldata_string(cd, "new_name");
	if (!prev || !next)
		return;

	obs_source_t *children[MAX_CHILDREN];
	size_t n = copy_tracks(s, children);
	size_t prev_len = strlen(prev);

	for (size_t i = 0; i < n; i++) {
		const char *name = obs_source_get_name(children[i]);
		if (name && strncmp(name, prev, prev_len) == 0 && strncmp(name + prev_len, " - ", 3) == 0) {
			struct dstr base = {0};
			dstr_printf(&base, "%s%s", next, name + prev_len);
			char *unique = unique_source_name(base.array);
			obs_source_set_name(children[i], unique);
			bfree(unique);
			dstr_free(&base);
		}
		obs_source_release(children[i]);
	}
}

/* ------------------------------------------------------------------------ */
/* properties                                                               */

static bool is_file_modified(obs_properties_t *props, obs_property_t *p, obs_data_t *settings)
{
	UNUSED_PARAMETER(p);
	bool is_file = obs_data_get_bool(settings, S_IS_FILE);
	obs_property_set_visible(obs_properties_get(props, S_FILE), is_file);
	obs_property_set_visible(obs_properties_get(props, S_LOOP), is_file);
	obs_property_set_visible(obs_properties_get(props, S_RESTART_ACTIVE), is_file);
	obs_property_set_visible(obs_properties_get(props, S_INPUT), !is_file);
	obs_property_set_visible(obs_properties_get(props, S_FORMAT), !is_file);
	obs_property_set_visible(obs_properties_get(props, S_RECONNECT), !is_file);
	return true;
}

static void fill_main_lists(struct mc_media *s, obs_properties_t *props, obs_data_t *settings)
{
	obs_property_t *streams = obs_properties_get(props, S_MAIN_STREAM);
	obs_property_t *chans = obs_properties_get(props, S_MAIN_CHANNELS);
	long long cur = obs_data_get_int(settings, S_MAIN_STREAM);

	struct mc_stream_info infos[MC_MAX_AUDIO_STREAMS];
	int count = 0;
	bool known = s && mc_media_get_streams(s->source, infos, MC_MAX_AUDIO_STREAMS, &count) && count > 0;

	char label[256];
	obs_property_list_clear(streams);
	obs_property_list_add_int(streams, T_("Main.None"), -1);
	int n = known ? count : 8;
	for (int i = 0; i < n; i++) {
		mc_stream_label(label, sizeof(label), i, known ? &infos[i] : NULL);
		obs_property_list_add_int(streams, label, i);
	}
	if (cur >= n) {
		snprintf(label, sizeof(label), "%s %lld (%s)", T_("Audio"), cur + 1, T_("Channels.Unavailable"));
		size_t idx = obs_property_list_add_int(streams, label, cur);
		obs_property_list_item_disable(streams, idx, true);
	}

	int channels = (known && cur >= 0 && cur < count) ? infos[cur].channels : 0;
	mc_fill_channel_list(chans, channels, obs_data_get_int(settings, S_MAIN_CHANNELS));
}

static bool main_stream_modified(void *priv, obs_properties_t *props, obs_property_t *p, obs_data_t *settings)
{
	UNUSED_PARAMETER(p);
	fill_main_lists(priv, props, settings);
	return true;
}

static void build_info_text(struct mc_media *s, struct dstr *text)
{
	char label[256];

	pthread_mutex_lock(&s->mutex);
	dstr_printf(text, "%s: %s", T_("Info.Status"), *s->status ? s->status : "-");
	if (s->streams_known) {
		dstr_catf(text, "\n%s: %s", T_("Info.Video"), s->has_video ? T_("Yes") : T_("No"));
		dstr_catf(text, "\n%s: %d", T_("Info.AudioStreams"), s->ninfos);
		for (int i = 0; i < s->ninfos; i++) {
			mc_stream_label(label, sizeof(label), i, &s->infos[i]);
			int linked = mc_registry_count(s->uuid, i);
			dstr_catf(text, "\n  - %s", label);
			if (i == (int)os_atomic_load_long(&s->main_stream))
				dstr_catf(text, "  (%s)", T_("Info.ThisSource"));
			if (linked)
				dstr_catf(text, "  (%d %s)", linked, T_("Info.Tracks"));
		}
	}
	pthread_mutex_unlock(&s->mutex);
}

static obs_properties_t *media_properties(void *data)
{
	struct mc_media *s = data;
	obs_properties_t *props = obs_properties_create();
	obs_property_t *p;

	p = obs_properties_add_bool(props, S_IS_FILE, T_("LocalFile"));
	obs_property_set_modified_callback(p, is_file_modified);

	obs_properties_add_path(props, S_FILE, T_("File"), OBS_PATH_FILE,
				"Media (*.mp4 *.ts *.m2ts *.mts *.mkv *.mov *.mxf *.flv *.webm *.avi *.wav *.mka "
				"*.mp3 *.m4a *.aac *.ac3 *.flac);;All files (*.*)",
				NULL);
	p = obs_properties_add_text(props, S_INPUT, T_("Input"), OBS_TEXT_DEFAULT);
	obs_property_set_long_description(p, T_("Input.Help"));
	p = obs_properties_add_text(props, S_FORMAT, T_("InputFormat"), OBS_TEXT_DEFAULT);
	obs_property_set_long_description(p, T_("InputFormat.Help"));
	p = obs_properties_add_text(props, S_OPTIONS, T_("FFmpegOptions"), OBS_TEXT_DEFAULT);
	obs_property_set_long_description(p, T_("FFmpegOptions.Help"));

	obs_properties_add_bool(props, S_LOOP, T_("Loop"));
	obs_properties_add_bool(props, S_RESTART_ACTIVE, T_("RestartOnActivate"));
	p = obs_properties_add_int(props, S_BUFFER, T_("Buffer"), 0, 10000, 50);
	obs_property_int_set_suffix(p, " ms");
	obs_property_set_long_description(p, T_("Buffer.Help"));
	p = obs_properties_add_int(props, S_RECONNECT, T_("ReconnectDelay"), 1, 60, 1);
	obs_property_int_set_suffix(p, " s");
	obs_properties_add_bool(props, S_CLOSE_INACTIVE, T_("CloseWhenInactive"));
	obs_properties_add_bool(props, S_CLEAR_END, T_("ClearOnEnd"));

	p = obs_properties_add_list(props, S_MAIN_STREAM, T_("Main.Stream"), OBS_COMBO_TYPE_LIST,
				    OBS_COMBO_FORMAT_INT);
	obs_property_set_long_description(p, T_("Main.Stream.Help"));
	obs_property_set_modified_callback2(p, main_stream_modified, s);
	obs_properties_add_list(props, S_MAIN_CHANNELS, T_("Main.Channels"), OBS_COMBO_TYPE_LIST,
				OBS_COMBO_FORMAT_INT);

	struct dstr info = {0};
	if (s)
		build_info_text(s, &info);
	p = obs_properties_add_text(props, S_INFO, info.array ? info.array : "", OBS_TEXT_INFO);
	dstr_free(&info);

	p = obs_properties_add_bool(props, S_AUTO_TRACKS, T_("AutoTracks"));
	obs_property_set_long_description(p, T_("AutoTracks.Help"));

	if (s) {
		obs_data_t *settings = obs_source_get_settings(s->source);
		fill_main_lists(s, props, settings);
		is_file_modified(props, NULL, settings);
		obs_data_release(settings);
	}

	return props;
}

struct obs_source_info mc_media_source_info = {
	.id = MC_MEDIA_SOURCE_ID,
	.type = OBS_SOURCE_TYPE_INPUT,
	.output_flags = OBS_SOURCE_ASYNC_VIDEO | OBS_SOURCE_AUDIO | OBS_SOURCE_DO_NOT_DUPLICATE |
			OBS_SOURCE_CONTROLLABLE_MEDIA,
	.get_name = media_get_name,
	.create = media_create,
	.destroy = media_destroy,
	.update = media_update,
	.get_defaults = media_defaults,
	.get_properties = media_properties,
	.enum_active_sources = media_enum_active_sources,
	.activate = media_activate,
	.deactivate = media_deactivate,
	.media_play_pause = media_play_pause,
	.media_restart = media_restart,
	.media_stop = media_stop,
	.media_get_duration = media_get_duration,
	.media_get_time = media_get_time,
	.media_set_time = media_set_time,
	.media_get_state = media_get_state,
	.icon_type = OBS_ICON_TYPE_MEDIA,
};
