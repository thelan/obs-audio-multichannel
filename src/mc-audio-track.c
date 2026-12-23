/*
 * obs-audio-multichannel - "Multichannel Audio Track" source
 *
 * An audio-only source that outputs one audio stream (or a channel / pair of
 * channels of it) of a Multichannel Media Source. Each track is a regular OBS
 * source, so it gets its own mixer fader, filters, monitoring and track routing.
 *
 * The link to the media source is its UUID (stable across renames). Tracks are
 * kept in a global registry that the media sources' output threads walk.
 */
#include "mc-common.h"

#include <util/bmem.h>
#include <util/dstr.h>
#include <util/threading.h>

#define S_PARENT "parent_uuid"
#define S_STREAM "audio_stream"
#define S_CHANNELS "channels"

#define T_(s) obs_module_text(s)

struct mc_track {
	obs_source_t *source;

	/* protected by the registry mutex */
	char *parent_uuid;
	int audio_stream;
	int chsel;

	struct mc_track *next;
	struct mc_track **prev_next;
};

/* ------------------------------------------------------------------------ */
/* registry                                                                 */

static pthread_mutex_t registry_mutex;
static struct mc_track *registry_first;
static float *silence;
#define SILENCE_FRAMES 65536

void mc_registry_init(void)
{
	pthread_mutex_init(&registry_mutex, NULL);
	silence = bzalloc(sizeof(float) * SILENCE_FRAMES);
}

void mc_registry_free(void)
{
	pthread_mutex_destroy(&registry_mutex);
	bfree(silence);
	silence = NULL;
}

static void registry_add(struct mc_track *t)
{
	pthread_mutex_lock(&registry_mutex);
	t->next = registry_first;
	t->prev_next = &registry_first;
	if (registry_first)
		registry_first->prev_next = &t->next;
	registry_first = t;
	pthread_mutex_unlock(&registry_mutex);
}

static void registry_remove(struct mc_track *t)
{
	pthread_mutex_lock(&registry_mutex);
	if (t->prev_next) {
		*t->prev_next = t->next;
		if (t->next)
			t->next->prev_next = t->prev_next;
		t->next = NULL;
		t->prev_next = NULL;
	}
	pthread_mutex_unlock(&registry_mutex);
}

void mc_registry_dispatch(const char *parent_uuid, int audio_stream, const float *const *planes, int channels,
			  uint32_t frames, uint32_t sample_rate, uint64_t timestamp)
{
	pthread_mutex_lock(&registry_mutex);
	for (struct mc_track *t = registry_first; t; t = t->next) {
		if (t->audio_stream == audio_stream && t->parent_uuid && strcmp(t->parent_uuid, parent_uuid) == 0)
			mc_emit_audio(t->source, t->chsel, planes, channels, frames, sample_rate, timestamp);
	}
	pthread_mutex_unlock(&registry_mutex);
}

int mc_registry_count(const char *parent_uuid, int audio_stream)
{
	int count = 0;
	pthread_mutex_lock(&registry_mutex);
	for (struct mc_track *t = registry_first; t; t = t->next) {
		if (t->audio_stream == audio_stream && t->parent_uuid && strcmp(t->parent_uuid, parent_uuid) == 0)
			count++;
	}
	pthread_mutex_unlock(&registry_mutex);
	return count;
}

/* ------------------------------------------------------------------------ */
/* shared helpers                                                           */

void mc_emit_audio(obs_source_t *dst, int chsel, const float *const *planes, int channels, uint32_t frames,
		   uint32_t sample_rate, uint64_t timestamp)
{
	static const enum speaker_layout layouts[9] = {
		SPEAKERS_UNKNOWN, SPEAKERS_MONO,    SPEAKERS_STEREO,  SPEAKERS_2POINT1, SPEAKERS_4POINT0,
		SPEAKERS_4POINT1, SPEAKERS_5POINT1, SPEAKERS_7POINT1, SPEAKERS_7POINT1,
	};

	struct obs_source_audio a = {0};
	a.frames = frames;
	a.samples_per_sec = sample_rate;
	a.format = AUDIO_FORMAT_FLOAT_PLANAR;
	a.timestamp = timestamp;

	if (chsel >= MC_CH_STEREO_BASE) {
		int k = chsel - MC_CH_STEREO_BASE;
		if (k >= channels)
			return;
		a.data[0] = (const uint8_t *)planes[k];
		a.data[1] = (const uint8_t *)planes[k + 1 < channels ? k + 1 : k];
		a.speakers = SPEAKERS_STEREO;
	} else if (chsel >= MC_CH_MONO_BASE) {
		int k = chsel - MC_CH_MONO_BASE;
		if (k >= channels)
			return;
		a.data[0] = (const uint8_t *)planes[k];
		a.speakers = SPEAKERS_MONO;
	} else {
		int n = channels > 8 ? 8 : channels;
		for (int i = 0; i < n; i++)
			a.data[i] = (const uint8_t *)planes[i];
		if (n == 7) {
			/* no 7-channel layout in OBS: pad to 7.1 */
			a.data[7] = (const uint8_t *)(frames <= SILENCE_FRAMES && silence ? silence : planes[6]);
		}
		a.speakers = layouts[n];
	}

	obs_source_output_audio(dst, &a);
}

void mc_fill_channel_list(obs_property_t *list, int channels, long long current)
{
	struct dstr name = {0};
	bool has_current = current == MC_CH_ALL;

	obs_property_list_clear(list);
	obs_property_list_add_int(list, T_("Channels.All"), MC_CH_ALL);

	if (channels <= 0)
		channels = 8; /* unknown: offer the usual range */
	if (channels > 64)
		channels = 64;

	if (channels > 1) {
		for (int c = 0; c + 1 < channels; c += 2) {
			dstr_printf(&name, T_("Channels.Pair"), c + 1, c + 2);
			obs_property_list_add_int(list, name.array, MC_CH_STEREO_BASE + c);
			has_current |= current == MC_CH_STEREO_BASE + c;
		}
	}
	for (int c = 0; c < channels; c++) {
		dstr_printf(&name, T_("Channels.Mono"), c + 1);
		obs_property_list_add_int(list, name.array, MC_CH_MONO_BASE + c);
		has_current |= current == MC_CH_MONO_BASE + c;
	}

	if (!has_current) {
		dstr_printf(&name, "%s (%lld)", T_("Channels.Unavailable"), current);
		size_t idx = obs_property_list_add_int(list, name.array, current);
		obs_property_list_item_disable(list, idx, true);
	}
	dstr_free(&name);
}

void mc_stream_label(char *buf, size_t size, int ordinal, const struct mc_stream_info *info)
{
	struct dstr s = {0};
	dstr_printf(&s, "%s %d", T_("Audio"), ordinal + 1);
	if (info) {
		if (*info->language)
			dstr_catf(&s, " [%s]", info->language);
		dstr_catf(&s, " %s %dch %d Hz", info->codec, info->channels, info->sample_rate);
		if (*info->title)
			dstr_catf(&s, " - %s", info->title);
	}
	snprintf(buf, size, "%s", s.array);
	dstr_free(&s);
}

/* ------------------------------------------------------------------------ */
/* source                                                                   */

static const char *track_get_name(void *type_data)
{
	UNUSED_PARAMETER(type_data);
	return T_("AudioTrack");
}

static void track_apply(struct mc_track *t, obs_data_t *settings)
{
	const char *uuid = obs_data_get_string(settings, S_PARENT);

	pthread_mutex_lock(&registry_mutex);
	bfree(t->parent_uuid);
	t->parent_uuid = bstrdup(uuid);
	t->audio_stream = (int)obs_data_get_int(settings, S_STREAM);
	t->chsel = (int)obs_data_get_int(settings, S_CHANNELS);
	pthread_mutex_unlock(&registry_mutex);
}

static void track_update(void *data, obs_data_t *settings)
{
	struct mc_track *t = data;
	track_apply(t, settings);
	/* the user may have linked it to another media source */
	mc_media_adopt_track(obs_data_get_string(settings, S_PARENT), t->source);
}

/* scene collection load: every source exists now, let the parent own it */
static void track_load(void *data, obs_data_t *settings)
{
	struct mc_track *t = data;
	mc_media_adopt_track(obs_data_get_string(settings, S_PARENT), t->source);
}

static void *track_create(obs_data_t *settings, obs_source_t *source)
{
	struct mc_track *t = bzalloc(sizeof(*t));
	t->source = source;
	track_apply(t, settings);
	registry_add(t);
	return t;
}

static void track_destroy(void *data)
{
	struct mc_track *t = data;
	registry_remove(t);
	bfree(t->parent_uuid);
	bfree(t);
}

static void track_defaults(obs_data_t *settings)
{
	obs_data_set_default_string(settings, S_PARENT, "");
	obs_data_set_default_int(settings, S_STREAM, 0);
	obs_data_set_default_int(settings, S_CHANNELS, MC_CH_ALL);
}

struct enum_parents {
	obs_property_t *list;
	const char *current;
	bool found;
};

static bool enum_parent_cb(void *param, obs_source_t *source)
{
	struct enum_parents *ep = param;
	if (strcmp(obs_source_get_unversioned_id(source), MC_MEDIA_SOURCE_ID) != 0)
		return true;

	const char *uuid = obs_source_get_uuid(source);
	obs_property_list_add_string(ep->list, obs_source_get_name(source), uuid);
	if (strcmp(uuid, ep->current) == 0)
		ep->found = true;
	return true;
}

static void fill_parent_list(obs_property_t *list, const char *current)
{
	struct enum_parents ep = {list, current, false};

	obs_property_list_clear(list);
	obs_property_list_add_string(list, T_("Track.NoParent"), "");
	obs_enum_sources(enum_parent_cb, &ep);

	if (*current && !ep.found) {
		size_t idx = obs_property_list_add_string(list, T_("Track.MissingParent"), current);
		obs_property_list_item_disable(list, idx, true);
	}
}

/* Refills the stream and channel lists from the parent's detected streams. */
static void fill_stream_lists(obs_properties_t *props, obs_data_t *settings)
{
	obs_property_t *streams = obs_properties_get(props, S_STREAM);
	obs_property_t *chans = obs_properties_get(props, S_CHANNELS);
	const char *uuid = obs_data_get_string(settings, S_PARENT);
	long long cur_stream = obs_data_get_int(settings, S_STREAM);

	struct mc_stream_info infos[MC_MAX_AUDIO_STREAMS];
	int count = 0;
	bool known = false;

	if (*uuid) {
		obs_source_t *parent = obs_get_source_by_uuid(uuid);
		if (parent) {
			known = mc_media_get_streams(parent, infos, MC_MAX_AUDIO_STREAMS, &count) && count > 0;
			obs_source_release(parent);
		}
	}

	char label[256];
	obs_property_list_clear(streams);
	if (known) {
		for (int i = 0; i < count; i++) {
			mc_stream_label(label, sizeof(label), i, &infos[i]);
			obs_property_list_add_int(streams, label, i);
		}
		if (cur_stream >= count) {
			snprintf(label, sizeof(label), "%s %lld (%s)", T_("Audio"), cur_stream + 1,
				 T_("Channels.Unavailable"));
			size_t idx = obs_property_list_add_int(streams, label, cur_stream);
			obs_property_list_item_disable(streams, idx, true);
		}
	} else {
		/* parent not playing yet: offer generic stream numbers */
		int n = cur_stream >= 8 ? (int)cur_stream + 1 : 8;
		for (int i = 0; i < n; i++) {
			mc_stream_label(label, sizeof(label), i, NULL);
			obs_property_list_add_int(streams, label, i);
		}
	}

	int channels = (known && cur_stream >= 0 && cur_stream < count) ? infos[cur_stream].channels : 0;
	mc_fill_channel_list(chans, channels, obs_data_get_int(settings, S_CHANNELS));
}

static bool parent_or_stream_modified(obs_properties_t *props, obs_property_t *p, obs_data_t *settings)
{
	UNUSED_PARAMETER(p);
	fill_stream_lists(props, settings);
	return true;
}

static obs_properties_t *track_properties(void *data)
{
	struct mc_track *t = data;
	obs_properties_t *props = obs_properties_create();

	obs_property_t *p = obs_properties_add_list(props, S_PARENT, T_("Track.Parent"), OBS_COMBO_TYPE_LIST,
						    OBS_COMBO_FORMAT_STRING);
	obs_property_set_modified_callback(p, parent_or_stream_modified);

	p = obs_properties_add_list(props, S_STREAM, T_("Track.Stream"), OBS_COMBO_TYPE_LIST, OBS_COMBO_FORMAT_INT);
	obs_property_set_modified_callback(p, parent_or_stream_modified);

	obs_properties_add_list(props, S_CHANNELS, T_("Track.Channels"), OBS_COMBO_TYPE_LIST, OBS_COMBO_FORMAT_INT);

	if (t) {
		obs_data_t *settings = obs_source_get_settings(t->source);
		fill_parent_list(obs_properties_get(props, S_PARENT), obs_data_get_string(settings, S_PARENT));
		fill_stream_lists(props, settings);
		obs_data_release(settings);
	} else {
		fill_parent_list(obs_properties_get(props, S_PARENT), "");
	}

	return props;
}

struct obs_source_info mc_audio_track_info = {
	.id = MC_AUDIO_TRACK_ID,
	.type = OBS_SOURCE_TYPE_INPUT,
	.output_flags = OBS_SOURCE_AUDIO,
	.get_name = track_get_name,
	.create = track_create,
	.destroy = track_destroy,
	.update = track_update,
	.load = track_load,
	.get_defaults = track_defaults,
	.get_properties = track_properties,
	.icon_type = OBS_ICON_TYPE_AUDIO_OUTPUT,
};
