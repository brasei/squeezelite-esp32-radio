/*
 * Hardcoded default stations. Can be overridden without recompiling by setting
 * the NVS key "radio_stations" (web UI > NVS editor), format:
 *     Name|http://url|fmt;Name|http://url|fmt
 * fmt: 'm' = mp3, 'a' = aac, 'o' = ogg/vorbis, '?' = detect from Content-Type
 *
 * Use plain http:// - squeezelite-esp32 is built without TLS. Redirects are
 * followed by the radio component on every (re)connect, so use the stable
 * entry URL (e.g. the Streamtheworld "livestream-redirect"), not an edge server.
 */
#pragma once

typedef struct {
	const char *name;
	const char *url;
	char fmt;
} radio_station_default_t;

static const radio_station_default_t radio_default_stations[] = {
	{ "KINK",        "http://playerservices.streamtheworld.com/api/livestream-redirect/KINK.mp3", 'm' },
	{ "NPO Radio 2", "http://icecast.omroep.nl/radio2-bb-mp3",                                   'm' },
	{ "Tukker FM",   "http://stream.tukkerfm.nl/tukkerfm",                                       '?' },
};
