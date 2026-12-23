/*
 * obs-audio-multichannel
 * Copyright (C) 2026 thelan
 *
 * This program is free software; you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation; either version 2 of the License, or
 * (at your option) any later version.
 */
#include "mc-common.h"

#include <libavformat/avformat.h>

OBS_DECLARE_MODULE()
OBS_MODULE_USE_DEFAULT_LOCALE("obs-audio-multichannel", "en-US")

const char *obs_module_name(void)
{
	return "Audio Multichannel Media Source";
}

const char *obs_module_description(void)
{
	return "FFmpeg media source exposing each audio stream as its own mixer source.";
}

bool obs_module_load(void)
{
	avformat_network_init();
	mc_registry_init();
	obs_register_source(&mc_media_source_info);
	obs_register_source(&mc_audio_track_info);
	mclog(LOG_INFO, "plugin loaded (version %s, libavformat %s)", PLUGIN_VERSION, LIBAVFORMAT_IDENT);
	return true;
}

void obs_module_unload(void)
{
	mc_registry_free();
	avformat_network_deinit();
}
