/*
 * Default NVS settings for this board, registered at boot before squeezelite-esp32's own
 * defaults. A key is only written when it does not exist yet, so anything changed in the
 * web UI or NVS editor is never overwritten, and an erased board boots ready to play.
 *
 * Board: Deurbel-ESP32 rev 2.0 (ESP32-WROVER-E, MAX98357A + PCM5100A, PEC12R encoder)
 */
#pragma once

typedef struct { const char *key, *value; } radio_default_t;

/* GitHub repo ("user/repo") whose releases the setup UI lists under "Check for updates".
 * Empty: keep squeezelite-esp32's own release list. */
#ifndef RADIO_RELEASE_REPO
#define RADIO_RELEASE_REPO ""
#endif

static const radio_default_t radio_defaults[] = {
	/* audio: I2S to MAX98357A and PCM5100A, amp enabled via SD while playing */
	{ "dac_config",      "model=I2S,bck=19,ws=21,do=18" },
	{ "set_GPIO",        "2=amp:1" },
	/* knob: turn = volume, press = play/stop, double press = next station */
	{ "rotary_config",   "A=22,B=23,SW=5" },
	{ "lms_ctrls_raw",   "y" },
	/* squeezelite talks to the built-in radio server */
	{ "autoexec1",       "squeezelite -o I2S -b 500:2000 -C 30 -W -s 127.0.0.1 -n Radio" },
	/* radio page on port 80, squeezelite-esp32 setup UI on 8080 (needs patch 0003) */
	{ "http_port",       "8080" },
	{ "radio_http_port", "80" },
	/* radio: schedule (empty), restart at 04:00 when idle, clock */
	{ "radio_schedule",  "" },
	{ "radio_reboot",    "y" },
	{ "radio_tz",        "CET-1CEST,M3.5.0,M10.5.0/3" },
	{ "radio_ntp",       "pool.ntp.org" },
	{ "pollmx",          "60" },          /* retry a lost WiFi network at least every minute */
};

/* names of the services, "%s" becomes the last 4 hex digits of the WiFi MAC address;
 * hyphens everywhere, as underscores are not allowed in DNS/mDNS/DHCP host names. */
static const radio_default_t radio_named_defaults[] = {
	{ "host_name",    "retro-radio-%s" },                                       /* retro-radio-26e1.local */
	{ "bt_name",      "retro-radio-%s" },                                       /* Bluetooth */
	{ "airplay_name", "retro-radio-%s" },                                       /* AirPlay */
	{ "ap_ssid",      "retro-radio-%s" },                                       /* setup hotspot */
	{ "cspot_config", "{\"deviceName\":\"retro-radio-%s\",\"bitrate\":160}" }, /* Spotify */
};
