/* shared between radio.c and radio_web.c */
#pragma once
#include <stdbool.h>
#include <stddef.h>

typedef enum {
	RADIO_CMD_TAKEOVER, RADIO_CMD_PLAY, RADIO_CMD_STOP, RADIO_CMD_TOGGLE,
	RADIO_CMD_STATION, RADIO_CMD_NEXT, RADIO_CMD_PREV, RADIO_CMD_VOLUME,
	RADIO_CMD_CUSTOM, RADIO_CMD_SETTINGS,
} radio_cmd_type_t;

/* queue a command for the radio task (thread safe, non blocking) */
bool radio_cmd(radio_cmd_type_t type, int arg);

/* set (url non-empty) or remove (url empty) the own stream; starts playing it when set.
 * Returns false for an invalid url. Thread safe. */
bool radio_set_custom(const char *name, const char *url);

/* schedule / nightly restart / time zone. schedule: "1111100,07:00,09:00,-1;..."
 * (days Mon..Sun, start, optional stop, station or -1 = last). Returns false when invalid. */
bool radio_settings_set(const char *schedule, int reboot, const char *tz);
void radio_settings_json(char *buf, size_t len);

/* current state as JSON */
void radio_status_json(char *buf, size_t len);

/* port of the squeezelite-esp32 setup UI, reported in the status JSON */
extern int radio_setup_port;

/* identity used in the status JSON and the mDNS announcement */
const char *radio_device_id(void);
const char *radio_device_name(void);

/* web page */
void radio_web_start(int port);
