/*
 * radio - standalone internet radio for squeezelite-esp32
 *
 * Runs a minimal slimproto (LMS) server on 127.0.0.1:3483 so squeezelite's own,
 * proven HTTP/codec/buffer pipeline plays the stations. No external server needed.
 * Optional web page (default port 8080) for volume, stations and play/stop.
 */
#pragma once
#include <stdbool.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef enum {
	RADIO_SINK_NONE,        /* no external sink owns the player */
	RADIO_SINK_PLAYING,     /* Spotify/BT/AirPlay owns the player and is playing */
	RADIO_SINK_IDLE,        /* Spotify/BT/AirPlay owns the player but is paused/stopped */
} radio_sink_state_t;

typedef radio_sink_state_t (*radio_sink_cb_t)(void);

/* start the radio service (idempotent) - called from squeezelite's register_external() */
void radio_init(radio_sink_cb_t sink_state);

/* an external sink wants the player: stop the radio. Returns true if the radio was active.
 * Safe to call from any task; blocks for at most ~1s. */
bool radio_preempt(void);

/* play was pressed while an external sink is paused: start the last station.
 * Safe to call from any task, does not block. */
void radio_takeover(void);

/* register this board's default NVS settings (radio_defaults.h); keys that already
 * exist are left alone. Called from main before squeezelite-esp32's own defaults. */
void radio_register_defaults(void);

#ifdef __cplusplus
}
#endif
