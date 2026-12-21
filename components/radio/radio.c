/*
 * radio - standalone internet radio for squeezelite-esp32
 *
 * Architecture
 * ------------
 *  squeezelite  <--slimproto-->  radio task (this file, 127.0.0.1:3483)
 *                                   |
 *                                   +--> resolver task (redirects + DNS, blocking I/O)
 *
 * squeezelite believes it talks to an LMS. We send it "strm s" with the IP, port and
 * raw HTTP request of the final (redirect-resolved) stream; squeezelite connects,
 * buffers and decodes it itself. We watch its STAT events and byte counters to
 * detect failures and stalls, and restart with exponential backoff.
 *
 * Hand-over with Spotify/BT/AirPlay (see decode_external.c):
 *   an external sink that starts playing stops the radio (radio_preempt)
 *   play pressed while that sink is paused starts the last station (radio_takeover)
 *
 * Controls arrive as BUTN packets (requires NVS lms_ctrls_raw = y):
 *   single knob (default, radio_knob = volume):
 *                  turn = volume, press = play/stop, double press = next station
 *   radio_knob = tune: turn = previous/next station (debounced), press = play/stop
 *   optional volume_rotary: volume up/down, push = play/stop
 *   presets 0..9 : direct station select (buttons/IR mapped to presets)
 *
 * Runs without Home Assistant: an on-device schedule (start/stop times per weekday,
 * NVS radio_schedule) and an optional restart at 04:00 while idle (NVS radio_reboot).
 * Local time comes from NTP (NVS radio_ntp) in time zone NVS radio_tz.
 *
 * Flash wear: only a changed setting is written; station 5 s after the change,
 * volume 30 s after the last change.
 */

#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include <string.h>
#include <stddef.h>
#include <stdlib.h>
#include <stdio.h>
#include <stdint.h>
#include <ctype.h>
#include <math.h>
#include <errno.h>
#include <fcntl.h>

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/queue.h"
#include "freertos/semphr.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "esp_system.h"
#include "esp_attr.h"
#include "esp_ota_ops.h"
#include "esp_netif.h"
#include "esp_wifi.h"
#include "esp_task_wdt.h"
#include "esp_sntp.h"
#include <time.h>
#include <sys/time.h>
#include "lwip/sockets.h"
#include "lwip/netdb.h"

#include "platform_config.h"
#include "radio.h"
#include "radio_internal.h"
#include "radio_stations.h"

static const char *TAG = "radio";

/* ---------------------------------------------------------------------------------- */
/* tuning parameters                                                                  */
/* ---------------------------------------------------------------------------------- */

#define SLIM_PORT            3483
#define HEARTBEAT_MS         5000     /* squeezelite drops the server after 35s of silence   */
#define START_TIMEOUT_MS     25000    /* strm s -> STMs (audio actually playing)             */
#define STALL_MS             15000    /* playing but no new stream bytes for this long       */
#define STABLE_MS            60000    /* playing this long resets the backoff                */
#define BACKOFF_MIN_MS       2000
#define BACKOFF_MAX_MS       30000
#define EVENT_GRACE_MS       1500     /* ignore failure events from the previous stream      */
#define TUNE_DEBOUNCE_MS     600      /* knob must rest this long before we tune             */
#define DEFAULT_DBLCLICK_MS  400      /* second press within this window = next station      */
#define SAVE_STATION_MS      5000     /* station written 5 s after a change                  */
#define SAVE_VOLUME_MS       30000    /* volume written 30 s after the last change           */
#define TAKEOVER_IGNORE_MS   1500     /* ignore knob presses right after a take-over          */
#define SQ_SILENT_REBOOT_MS  60000    /* connected squeezelite stopped answering -> reboot   */
#define SQ_ABSENT_REBOOT_MS  180000   /* squeezelite never (re)connects -> reboot            */
#define STATUS_LOG_MS        30000

#define NET_TIMEOUT_S        4
#define MAX_REDIRECTS        5
#define MAX_STATIONS         10
#define REQ_LEN              640
#define RX_BUF_LEN           4096

#define DEFAULT_PREBUFFER_KB 128      /* start playing after this much compressed audio   */
#define DEFAULT_OUT_THRESH   10       /* + this many 1/10 s of decoded audio              */
#define DEFAULT_VOLUME       60
#define DEFAULT_VOL_STEP     4
#ifndef MIN_START_VOLUME
#define MIN_START_VOLUME     4         /* starting the radio raises a lower volume to this   */
#endif
#ifndef NET_LOST_RESTART_MS
#define NET_LOST_RESTART_MS  (5 * 60 * 1000)  /* WiFi gone this long after it worked: restart */
#endif
#ifndef ZERO_VOLUME_STOP_MS
#define ZERO_VOLUME_STOP_MS  30000     /* radio at volume 0 this long: stop it               */
#endif
#define DEFAULT_HTTP_PORT    8080
#define MAX_SCHED            8
#define DEFAULT_TZ           "CET-1CEST,M3.5.0,M10.5.0/3"   /* Europe/Amsterdam */
#define DEFAULT_NTP          "pool.ntp.org"
#ifndef REBOOT_HOUR
#define REBOOT_HOUR          4         /* nightly restart window 04:00-04:59, while idle    */
#endif
#ifndef REBOOT_MIN_UPTIME_MS
#define REBOOT_MIN_UPTIME_MS (2LL * 3600 * 1000)   /* never twice in one night            */
#endif

#define USER_AGENT           "Mozilla/5.0 (compatible; SqueezeESP32-Radio/1.0)"

/* BUTN codes as sent by squeezelite-esp32 controls.c in raw mode */
#define BTN_DOWN_OFS   0x10000
#define BTN_POWER      0x0A
#define BTN_KNOB_PUSH  0x0E
#define BTN_REW        0x10
#define BTN_FWD        0x11
#define BTN_PLAY       0x12
#define BTN_PAUSE      0x17
#define BTN_VOLUP      0x19
#define BTN_VOLDOWN    0x1A
#define BTN_PRESET_0   0x22
#define BTN_KNOB_LEFT  0x5A
#define BTN_KNOB_RIGHT 0x5B

/* ---------------------------------------------------------------------------------- */
/* slimproto wire formats (server -> player payloads follow the 4-byte opcode)        */
/* mirrors struct strm_packet / audg_packet / STAT_packet in squeezelite/slimproto.h  */
/* ---------------------------------------------------------------------------------- */

#pragma pack(push, 1)
typedef struct {
	char     command;
	uint8_t  autostart;
	uint8_t  format;
	uint8_t  pcm_sample_size;
	uint8_t  pcm_sample_rate;
	uint8_t  pcm_channels;
	uint8_t  pcm_endianness;
	uint8_t  threshold;          /* KB of compressed data before decoding starts */
	uint8_t  spdif_enable;
	uint8_t  transition_period;
	uint8_t  transition_type;
	uint8_t  flags;
	uint8_t  output_threshold;   /* 1/10 s of decoded audio before output starts */
	uint8_t  slaves;
	uint32_t replay_gain;
	uint16_t server_port;        /* network order */
	uint32_t server_ip;          /* network order */
} strm_t;

typedef struct {
	uint32_t old_gainL, old_gainR;
	uint8_t  adjust, preamp;
	uint32_t gainL, gainR;       /* 16.16 fixed point, network order */
} audg_t;

typedef struct {
	uint8_t enable_spdif, enable_dac;
} aude_t;

typedef struct {                 /* STAT payload after opcode + length */
	char     event[4];
	uint8_t  num_crlf, mas_initialized, mas_mode;
	uint32_t stream_buffer_size, stream_buffer_fullness;
	uint32_t bytes_received_H, bytes_received_L;
	uint16_t signal_strength;
	uint32_t jiffies;
	uint32_t output_buffer_size, output_buffer_fullness;
	uint32_t elapsed_seconds;
	uint16_t voltage;
	uint32_t elapsed_milliseconds, server_timestamp;
	uint16_t error_code;
} stat_t;
#pragma pack(pop)

_Static_assert(sizeof(strm_t) == 24, "strm payload must be 24 bytes (28 with opcode)");

/* ---------------------------------------------------------------------------------- */
/* state                                                                              */
/* ---------------------------------------------------------------------------------- */

typedef enum { R_IDLE, R_EXTERNAL, R_RESOLVE, R_WAIT_RESOLVE, R_STARTING, R_PLAYING, R_BACKOFF } rstate_t;
static const char *state_name[] = { "idle", "external", "resolve", "resolving", "starting", "playing", "backoff" };

typedef struct {
	char name[32];
	char url[256];
	char fmt;
} station_t;

typedef struct {
	int       gen;
	station_t st;
} resolve_req_t;

typedef struct {
	int      gen;
	bool     ok;
	uint32_t ip;                 /* network order */
	uint16_t port;               /* host order */
	char     fmt;
	char     request[REQ_LEN];
} resolve_res_t;

typedef struct {
	bool https;
	char host[128];
	uint16_t port;
	char path[384];
} url_t;

static station_t stations[MAX_STATIONS];
static int       n_stations;
static int       custom_idx = -1;       /* index of the station set from the web page, -1 = none */

static SemaphoreHandle_t custom_mutex;
static char              custom_name[32], custom_url[256];

static struct {
	rstate_t state;
	int      cur;                /* current station */
	int      gen;                /* incremented on every start/stop to discard stale results */
	int      attempts;
	int      volume;
	int      vol_step;
	int      prebuffer_kb;
	int      out_thresh;
	bool     autoplay;
	bool     helo_seen;
	bool     force;              /* explicit start: may take the player from an external sink */
	int64_t  t_ignore_push;

	int64_t  t_strm;             /* when the current strm s was sent */
	int64_t  t_play;             /* when STMs arrived */
	int64_t  t_progress;         /* last time the byte counter moved */
	int64_t  t_retry;
	uint64_t last_bytes;
	uint32_t buf_fill, buf_size, out_fill, out_size;

	bool     knob_volume;        /* true: knob = volume, double press = next station */
	int      dblclick_ms;
	bool     click_pending;
	int64_t  t_click;

	bool     tune_pending;
	int64_t  t_tune;
	bool     save_station_pending, save_volume_pending;
	int64_t  t_save_station, t_save_volume;
	int      saved_station, saved_volume;   /* what NVS holds, to write only changes */
	int64_t  t_zero_stop;        /* when a radio at volume 0 is stopped, 0 = not pending */
} R;

/* Survives esp_restart() but not a power cycle: set just before the nightly restart so
 * the radio comes back up stopped instead of auto-playing at 4 in the morning. */
#define QUIET_BOOT_MAGIC 0x5171E7B0u
static RTC_NOINIT_ATTR uint32_t quiet_boot;

/* schedule: start (and optionally stop) per weekday, minutes since midnight */
typedef struct {
	uint8_t days;                /* bit 0 = Monday ... bit 6 = Sunday */
	int16_t start;
	int16_t stop;                /* -1: no stop */
	int8_t  station;             /* -1: last played station */
} sched_t;

static sched_t           sched[MAX_SCHED];
static int               n_sched;
static bool              reboot_enabled;
static char              tz_str[64], ntp_server[64];
static SemaphoreHandle_t sched_mutex;

/* settings handed over from the web task to the radio task */
static struct {
	char schedule[MAX_SCHED * 24 + 8];
	char tz[64];
	int  reboot;
} pending_settings;

static void apply_settings(void);
static void clock_tick(void);

static int               client = -1;
static SemaphoreHandle_t tx_mutex;
static QueueHandle_t     req_q, res_q;
static radio_sink_cb_t   sink_cb;
static QueueHandle_t     cmd_q;

typedef struct { int type, arg; } radio_cmd_t;

static bool ext_playing(void) {
	return sink_cb && sink_cb() == RADIO_SINK_PLAYING;
}

static volatile bool     preempt_req;
static volatile bool     preempt_was_active;
static SemaphoreHandle_t preempt_done;

static inline int64_t now_ms(void) { return esp_timer_get_time() / 1000; }

/* ---------------------------------------------------------------------------------- */
/* config                                                                             */
/* ---------------------------------------------------------------------------------- */

static int cfg_int(const char *key, int def, int lo, int hi) {
	char *p = config_alloc_get(NVS_TYPE_STR, key);
	int v = def;
	if (p) {
		if (*p) v = atoi(p);
		free(p);
	}
	if (v < lo) v = lo;
	if (v > hi) v = hi;
	return v;
}

static bool cfg_bool(const char *key, bool def) {
	char *p = config_alloc_get(NVS_TYPE_STR, key);
	bool v = def;
	if (p) {
		if (*p) v = (*p == '1' || *p == 'y' || *p == 'Y');
		free(p);
	}
	return v;
}

static void load_stations(void) {
	char *cfg = config_alloc_get(NVS_TYPE_STR, "radio_stations");
	n_stations = 0;

	if (cfg && *cfg) {
		char *save1, *entry = strtok_r(cfg, ";", &save1);
		while (entry && n_stations < MAX_STATIONS) {
			char *save2;
			char *name = strtok_r(entry, "|", &save2);
			char *url  = strtok_r(NULL, "|", &save2);
			char *fmt  = strtok_r(NULL, "|", &save2);
			while (name && isspace((unsigned char)*name)) name++;
			while (url && isspace((unsigned char)*url)) url++;
			if (name && url && *url) {
				station_t *s = &stations[n_stations++];
				strlcpy(s->name, name, sizeof(s->name));
				strlcpy(s->url, url, sizeof(s->url));
				s->fmt = (fmt && *fmt) ? *fmt : '?';
			}
			entry = strtok_r(NULL, ";", &save1);
		}
		ESP_LOGI(TAG, "loaded %d station(s) from NVS radio_stations", n_stations);
	}
	free(cfg);

	if (!n_stations) {
		for (int i = 0; i < sizeof(radio_default_stations) / sizeof(radio_default_stations[0]) && i < MAX_STATIONS; i++) {
			station_t *s = &stations[n_stations++];
			strlcpy(s->name, radio_default_stations[i].name, sizeof(s->name));
			strlcpy(s->url, radio_default_stations[i].url, sizeof(s->url));
			s->fmt = radio_default_stations[i].fmt;
		}
		ESP_LOGI(TAG, "using %d built-in station(s)", n_stations);
	}

	/* the "own stream" set from the web page (NVS radio_custom = Name|url) is always last */
	custom_idx = -1;
	char *custom = config_alloc_get(NVS_TYPE_STR, "radio_custom");
	if (custom && *custom && n_stations < MAX_STATIONS) {
		char *bar = strchr(custom, '|');
		const char *name = bar ? custom : "Own stream", *url = bar ? bar + 1 : custom;
		if (bar) *bar = '\0';
		if (*url) {
			custom_idx = n_stations++;
			station_t *s = &stations[custom_idx];
			strlcpy(s->name, *name ? name : "Own stream", sizeof(s->name));
			strlcpy(s->url, url, sizeof(s->url));
			s->fmt = '?';
		}
	}
	free(custom);

	for (int i = 0; i < n_stations; i++) {
		ESP_LOGI(TAG, "  [%d] %s  %s (%c)%s", i, stations[i].name, stations[i].url, stations[i].fmt,
		         i == custom_idx ? " [own stream]" : "");
	}
}

static void schedule_save_station(void) {
	R.save_station_pending = true;
	R.t_save_station = now_ms() + SAVE_STATION_MS;
}

static void schedule_save_volume(void) {
	R.save_volume_pending = true;
	R.t_save_volume = now_ms() + SAVE_VOLUME_MS;        /* restarts on every change */
}

static void save_station(void) {
	R.save_station_pending = false;
	if (R.cur == R.saved_station) return;
	char v[12];
	snprintf(v, sizeof(v), "%d", R.cur);
	config_set_value(NVS_TYPE_STR, "radio_station", v);
	R.saved_station = R.cur;
	ESP_LOGI(TAG, "saved station %d", R.cur);
}

static void save_volume(void) {
	R.save_volume_pending = false;
	if (R.volume == R.saved_volume) return;
	char v[12];
	snprintf(v, sizeof(v), "%d", R.volume);
	config_set_value(NVS_TYPE_STR, "radio_volume", v);
	R.saved_volume = R.volume;
	ESP_LOGI(TAG, "saved volume %d", R.volume);
}

/* write whatever is still pending, e.g. before a restart */
static void flush_saves(void) {
	if (R.save_station_pending) save_station();
	if (R.save_volume_pending) save_volume();
}

/* ---------------------------------------------------------------------------------- */
/* URL / HTTP helpers (used by the resolver task)                                     */
/* ---------------------------------------------------------------------------------- */

static bool parse_url(const char *u, url_t *o) {
	memset(o, 0, sizeof(*o));
	if (!strncasecmp(u, "http://", 7)) { u += 7; o->port = 80; }
	else if (!strncasecmp(u, "https://", 8)) { u += 8; o->port = 443; o->https = true; }
	else return false;

	const char *path = strchr(u, '/');
	size_t hostlen = path ? (size_t)(path - u) : strlen(u);
	if (!hostlen || hostlen >= sizeof(o->host)) return false;
	memcpy(o->host, u, hostlen);

	char *colon = strchr(o->host, ':');
	if (colon) {
		*colon = '\0';
		o->port = atoi(colon + 1);
		if (!o->port) return false;
	}
	strlcpy(o->path, path ? path : "/", sizeof(o->path));
	return true;
}

static int build_request(const url_t *u, char *buf, size_t len) {
	char host[160];
	if (u->port == 80) strlcpy(host, u->host, sizeof(host));
	else snprintf(host, sizeof(host), "%s:%u", u->host, u->port);

	/* HTTP/1.0 on purpose: no chunked transfer encoding, which squeezelite can't parse.
	 * Icy-MetaData: 0 so no metadata is interleaved with the audio. */
	return snprintf(buf, len,
		"GET %s HTTP/1.0\r\n"
		"Host: %s\r\n"
		"User-Agent: " USER_AGENT "\r\n"
		"Accept: */*\r\n"
		"Icy-MetaData: 0\r\n"
		"Connection: close\r\n\r\n",
		u->path, host);
}

static bool dns_lookup(const char *host, uint32_t *ip) {
	struct addrinfo hints = { .ai_family = AF_INET, .ai_socktype = SOCK_STREAM };
	struct addrinfo *res = NULL;
	int err = getaddrinfo(host, NULL, &hints, &res);
	if (err || !res) {
		ESP_LOGW(TAG, "DNS lookup for %s failed (%d)", host, err);
		return false;
	}
	*ip = ((struct sockaddr_in *)res->ai_addr)->sin_addr.s_addr;
	freeaddrinfo(res);
	return true;
}

static int connect_timeout(uint32_t ip, uint16_t port, int timeout_s) {
	int s = socket(AF_INET, SOCK_STREAM, 0);
	if (s < 0) return -1;

	struct sockaddr_in a = { .sin_family = AF_INET, .sin_port = htons(port), .sin_addr.s_addr = ip };
	int fl = fcntl(s, F_GETFL, 0);
	fcntl(s, F_SETFL, fl | O_NONBLOCK);

	int r = connect(s, (struct sockaddr *)&a, sizeof(a));
	if (r < 0 && errno != EINPROGRESS) { close(s); return -1; }

	if (r < 0) {
		fd_set w;
		FD_ZERO(&w);
		FD_SET(s, &w);
		struct timeval tv = { .tv_sec = timeout_s };
		int err = 0;
		socklen_t el = sizeof(err);
		if (select(s + 1, NULL, &w, NULL, &tv) <= 0 ||
			getsockopt(s, SOL_SOCKET, SO_ERROR, &err, &el) < 0 || err) {
			close(s);
			return -1;
		}
	}

	fcntl(s, F_SETFL, fl);
	struct timeval tv = { .tv_sec = timeout_s };
	setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
	setsockopt(s, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
	return s;
}

/* case-insensitive header lookup in a raw response header block */
static bool header_value(const char *hdr, const char *key, char *out, size_t outlen) {
	size_t kl = strlen(key);
	for (const char *p = hdr; p && *p; ) {
		if (!strncasecmp(p, key, kl) && p[kl] == ':') {
			p += kl + 1;
			while (*p == ' ' || *p == '\t') p++;
			size_t n = strcspn(p, "\r\n");
			if (n >= outlen) n = outlen - 1;
			memcpy(out, p, n);
			out[n] = '\0';
			return true;
		}
		p = strchr(p, '\n');
		if (p) p++;
	}
	return false;
}

/* Open the URL with exactly the request squeezelite will send, read only the response
 * header, then close. Tolerates "ICY 200 OK" (shoutcast v1). Returns HTTP status or -1. */
static int http_probe(const url_t *u, uint32_t ip, char *location, size_t loclen, char *ctype, size_t ctlen) {
	char req[REQ_LEN];
	int len = build_request(u, req, sizeof(req));
	int s = connect_timeout(ip, u->port, NET_TIMEOUT_S);
	if (s < 0) {
		ESP_LOGW(TAG, "cannot connect to %s:%u", u->host, u->port);
		return -1;
	}

	int status = -1;
	char *hdr = malloc(2048);
	if (!hdr) { close(s); return -1; }

	if (send(s, req, len, 0) == len) {
		int got = 0;
		while (got < 2047) {
			int n = recv(s, hdr + got, 2047 - got, 0);
			if (n <= 0) break;
			got += n;
			hdr[got] = '\0';
			if (strstr(hdr, "\r\n\r\n") || strstr(hdr, "\n\n")) break;
		}
		hdr[got] = '\0';

		const char *sp = strchr(hdr, ' ');
		if (got > 0 && sp && (!strncmp(hdr, "HTTP/", 5) || !strncmp(hdr, "ICY", 3))) {
			status = atoi(sp + 1);
			location[0] = ctype[0] = '\0';
			header_value(hdr, "Location", location, loclen);
			header_value(hdr, "Content-Type", ctype, ctlen);
		} else {
			ESP_LOGW(TAG, "unexpected response from %s", u->host);
		}
	}

	free(hdr);
	close(s);
	return status;
}

static char fmt_from_ctype(const char *ct, char def) {
	if (!ct || !*ct) return def == '?' ? 'm' : def;
	if (strcasestr(ct, "mpeg") || strcasestr(ct, "mp3")) return 'm';
	if (strcasestr(ct, "aac")) return 'a';
	if (strcasestr(ct, "ogg") || strcasestr(ct, "vorbis")) return 'o';
	if (strcasestr(ct, "flac")) return 'f';
	return def == '?' ? 'm' : def;
}

static void resolve(const station_t *st, resolve_res_t *res) {
	char url[384], location[384], ctype[64];
	url_t u;

	res->ok = false;
	strlcpy(url, st->url, sizeof(url));

	for (int hop = 0; hop <= MAX_REDIRECTS; hop++) {
		if (!parse_url(url, &u)) {
			ESP_LOGE(TAG, "bad url %s", url);
			return;
		}
		if (u.https) {
			/* no TLS in squeezelite-esp32: most stream servers also answer on plain http */
			ESP_LOGW(TAG, "%s is https, trying plain http instead", u.host);
			u.https = false;
			if (u.port == 443) u.port = 80;
		}

		uint32_t ip;
		if (!dns_lookup(u.host, &ip)) return;

		int status = http_probe(&u, ip, location, sizeof(location), ctype, sizeof(ctype));
		ESP_LOGI(TAG, "hop %d: http://%s:%u%s -> %d", hop, u.host, u.port, u.path, status);

		if (status == 200) {
			res->ok = true;
			res->ip = ip;
			res->port = u.port;
			res->fmt = fmt_from_ctype(ctype, st->fmt);
			build_request(&u, res->request, sizeof(res->request));
			return;
		}

		if (status >= 300 && status < 400 && *location) {
			if (location[0] == '/') {
				/* relative redirect: same host */
				char abs[560];
				snprintf(abs, sizeof(abs), "http://%s:%u%s", u.host, (unsigned)u.port, location);
				strlcpy(url, abs, sizeof(url));
			} else {
				strlcpy(url, location, sizeof(url));
			}
			continue;
		}

		return;   /* 4xx/5xx/-1 */
	}
	ESP_LOGW(TAG, "too many redirects");
}

static void resolver_task(void *arg) {
	static resolve_req_t req;
	resolve_res_t *res = malloc(sizeof(resolve_res_t));

	for (;;) {
		if (xQueueReceive(req_q, &req, portMAX_DELAY) != pdTRUE) continue;
		/* drain: only the most recent request matters (knob turned quickly) */
		while (xQueueReceive(req_q, &req, 0) == pdTRUE);

		memset(res, 0, sizeof(*res));
		res->gen = req.gen;
		resolve(&req.st, res);
		xQueueSend(res_q, res, portMAX_DELAY);
	}
}

/* ---------------------------------------------------------------------------------- */
/* slimproto transmit                                                                 */
/* ---------------------------------------------------------------------------------- */

static bool send_all(int s, const void *buf, size_t len) {
	const uint8_t *p = buf;
	while (len) {
		int n = send(s, p, len, 0);
		if (n <= 0) return false;
		p += n;
		len -= n;
	}
	return true;
}

/* server -> player framing: [2-byte BE length of opcode+payload][opcode][payload] */
static bool send_frame(const char *op, const void *payload, size_t len, const void *extra, size_t extra_len) {
	if (client < 0) return false;
	uint8_t hdr[6];
	size_t total = 4 + len + extra_len;
	hdr[0] = (total >> 8) & 0xff;
	hdr[1] = total & 0xff;
	memcpy(hdr + 2, op, 4);

	xSemaphoreTake(tx_mutex, portMAX_DELAY);
	bool ok = send_all(client, hdr, sizeof(hdr)) &&
	          (!len || send_all(client, payload, len)) &&
	          (!extra_len || send_all(client, extra, extra_len));
	xSemaphoreGive(tx_mutex);

	if (!ok) ESP_LOGW(TAG, "send %.4s failed", op);
	return ok;
}

static void send_strm_cmd(char cmd, uint32_t replay_gain) {
	strm_t s;
	memset(&s, 0, sizeof(s));
	s.command = cmd;
	s.autostart = '0';
	s.format = '?';
	s.pcm_sample_size = s.pcm_sample_rate = s.pcm_channels = s.pcm_endianness = '?';
	s.transition_type = '0';
	s.replay_gain = htonl(replay_gain);
	send_frame("strm", &s, sizeof(s), NULL, 0);
}

static void send_strm_start(const resolve_res_t *res) {
	strm_t s;
	memset(&s, 0, sizeof(s));
	s.command = 's';
	s.autostart = '1';                       /* start output as soon as buffered */
	s.format = res->fmt;
	s.pcm_sample_size = s.pcm_sample_rate = s.pcm_channels = s.pcm_endianness = '?';
	s.threshold = R.prebuffer_kb;
	s.spdif_enable = '0';
	s.transition_type = '0';
	s.output_threshold = R.out_thresh;
	s.server_port = htons(res->port);
	s.server_ip = res->ip;
	send_frame("strm", &s, sizeof(s), res->request, strlen(res->request));
}

static void send_volume(void) {
	audg_t a;
	memset(&a, 0, sizeof(a));
	uint32_t gain = 0;
	if (R.volume > 0) {
		/* 0..100 -> -50..0 dB, like a normal log volume pot */
		double db = (R.volume - 100) * 0.5;
		gain = (uint32_t)(65536.0 * pow(10.0, db / 20.0) + 0.5);
	}
	a.adjust = 1;
	a.gainL = a.gainR = htonl(gain);
	send_frame("audg", &a, sizeof(a), NULL, 0);
}

static void send_aude(void) {
	aude_t a = { .enable_spdif = 1, .enable_dac = 1 };
	send_frame("aude", &a, sizeof(a), NULL, 0);
}

/* ---------------------------------------------------------------------------------- */
/* state machine                                                                      */
/* ---------------------------------------------------------------------------------- */

static void set_state(rstate_t s) {
	if (R.state != s) ESP_LOGI(TAG, "%s -> %s", state_name[R.state], state_name[s]);
	R.state = s;
}

static bool radio_active(void) {
	return R.state == R_RESOLVE || R.state == R_WAIT_RESOLVE || R.state == R_STARTING ||
	       R.state == R_PLAYING || R.state == R_BACKOFF;
}

static void start_station(int idx) {
	if (!n_stations) return;
	R.cur = ((idx % n_stations) + n_stations) % n_stations;
	R.attempts = 0;
	if (R.volume < MIN_START_VOLUME) {
		R.volume = MIN_START_VOLUME;
		send_volume();
		schedule_save_volume();
		ESP_LOGI(TAG, "volume raised to %d to start", R.volume);
	}
	R.tune_pending = false;
	R.gen++;
	schedule_save_station();
	ESP_LOGI(TAG, "tuning to [%d] %s", R.cur, stations[R.cur].name);
	set_state(R_RESOLVE);
}

static void stop_radio(rstate_t new_state) {
	R.gen++;
	R.force = false;
	R.tune_pending = false;
	send_strm_cmd('q', 0);
	set_state(new_state);
}

static void fail(const char *why) {
	R.attempts++;
	int shift = R.attempts - 1 > 4 ? 4 : R.attempts - 1;
	int delay = BACKOFF_MIN_MS << shift;
	if (delay > BACKOFF_MAX_MS) delay = BACKOFF_MAX_MS;

	ESP_LOGW(TAG, "%s: %s - retry #%d in %d s", stations[R.cur].name, why, R.attempts, delay / 1000);
	R.gen++;
	send_strm_cmd('q', 0);
	R.t_retry = now_ms() + delay;
	set_state(R_BACKOFF);
}

static void on_resolved(const resolve_res_t *res) {
	if (res->gen != R.gen || R.state != R_WAIT_RESOLVE) return;   /* stale */

	if (!res->ok) {
		fail("could not resolve stream");
		return;
	}
	if (!R.force && ext_playing()) {
		ESP_LOGI(TAG, "external sink is playing, not starting radio");
		set_state(R_EXTERNAL);
		return;
	}

	struct in_addr a = { .s_addr = res->ip };
	ESP_LOGI(TAG, "streaming %s from %s:%u (%c), prebuffer %d KB",
	         stations[R.cur].name, inet_ntoa(a), res->port, res->fmt, R.prebuffer_kb);

	send_strm_cmd('q', 0);        /* stop whatever was playing, like LMS does */
	send_strm_start(res);
	R.t_strm = R.t_progress = now_ms();
	R.last_bytes = 0;
	set_state(R_STARTING);
}

static void tune_relative(int delta) {
	if (!n_stations) return;
	/* first turn after idle starts from the current station; further turns move */
	R.cur = ((R.cur + delta) % n_stations + n_stations) % n_stations;
	R.tune_pending = true;
	R.t_tune = now_ms() + TUNE_DEBOUNCE_MS;
	ESP_LOGI(TAG, "dial -> [%d] %s", R.cur, stations[R.cur].name);
}

static void toggle(void) {
	if (radio_active()) {
		ESP_LOGI(TAG, "stop");
		stop_radio(R_IDLE);
	} else {
		start_station(R.cur);
	}
}

static void change_volume(int delta) {
	int v = R.volume + delta;
	if (v < 0) v = 0;
	if (v > 100) v = 100;
	if (v == R.volume) return;
	R.volume = v;
	send_volume();
	schedule_save_volume();
	ESP_LOGI(TAG, "volume %d", R.volume);
}

static void knob_push(void) {
	if (now_ms() < R.t_ignore_push) return;   /* tail of the press that caused a take-over */
	if (!R.knob_volume) {
		toggle();
	} else if (R.click_pending) {
		/* second press inside the window: next station (also starts playback) */
		R.click_pending = false;
		ESP_LOGI(TAG, "double press");
		tune_relative(+1);
		R.t_tune = now_ms();                  /* no extra debounce needed */
	} else {
		/* wait to see whether a second press follows */
		R.click_pending = true;
		R.t_click = now_ms() + R.dblclick_ms;
	}
}

static void handle_button(uint32_t code) {
	if (!(code & BTN_DOWN_OFS) || (code & 0x20000)) return;   /* act on press only */
	uint32_t b = code & 0xffff;

	switch (b) {
	case BTN_KNOB_LEFT:
		if (R.knob_volume) change_volume(-R.vol_step); else tune_relative(-1);
		break;
	case BTN_KNOB_RIGHT:
		if (R.knob_volume) change_volume(+R.vol_step); else tune_relative(+1);
		break;
	case BTN_KNOB_PUSH:                    knob_push(); break;
	case BTN_REW:                          tune_relative(-1); break;
	case BTN_FWD:                          tune_relative(+1); break;
	case BTN_PAUSE:      case BTN_POWER:   toggle(); break;
	case BTN_PLAY:       if (!radio_active()) start_station(R.cur); break;
	case BTN_VOLUP:                        change_volume(+R.vol_step); break;
	case BTN_VOLDOWN:                      change_volume(-R.vol_step); break;
	default:
		if (b >= BTN_PRESET_0 && b < BTN_PRESET_0 + 10) {
			int p = b - BTN_PRESET_0;
			if (p < n_stations) start_station(p);
		} else {
			ESP_LOGD(TAG, "unhandled button 0x%x", b);
		}
		break;
	}
}

static void set_volume_abs(int v) {
	change_volume(v - R.volume);
}

static void handle_cmd(const radio_cmd_t *c) {
	switch (c->type) {
	case RADIO_CMD_TAKEOVER:
		R.t_ignore_push = now_ms() + TAKEOVER_IGNORE_MS;
		if (!radio_active()) {
			ESP_LOGI(TAG, "taking the player back from a paused external sink");
			start_station(R.cur);
			R.force = true;
		}
		break;
	case RADIO_CMD_PLAY:
		if (!radio_active()) { start_station(R.cur); R.force = true; }
		break;
	case RADIO_CMD_STOP:
		if (radio_active()) stop_radio(R_IDLE);
		break;
	case RADIO_CMD_TOGGLE:
		if (radio_active()) stop_radio(R_IDLE);
		else { start_station(R.cur); R.force = true; }
		break;
	case RADIO_CMD_STATION:
		if (c->arg >= 0 && c->arg < n_stations) { start_station(c->arg); R.force = true; }
		break;
	case RADIO_CMD_NEXT:
		start_station(R.cur + 1); R.force = true;
		break;
	case RADIO_CMD_PREV:
		start_station(R.cur - 1); R.force = true;
		break;
	case RADIO_CMD_VOLUME:
		set_volume_abs(c->arg);
		break;
	case RADIO_CMD_SETTINGS:
		apply_settings();
		break;
	case RADIO_CMD_CUSTOM: {
		char name[32], url[256];
		xSemaphoreTake(custom_mutex, portMAX_DELAY);
		strlcpy(name, custom_name, sizeof(name));
		strlcpy(url, custom_url, sizeof(url));
		xSemaphoreGive(custom_mutex);

		if (!*url) {
			/* remove the own stream */
			if (custom_idx < 0) break;
			bool was_playing = R.cur == custom_idx && radio_active();
			config_set_value(NVS_TYPE_STR, "radio_custom", "");
			n_stations = custom_idx;
			custom_idx = -1;
			ESP_LOGI(TAG, "own stream removed");
			if (R.cur >= n_stations) {
				R.cur = 0;
				schedule_save_station();
				if (was_playing) stop_radio(R_IDLE);
			}
			break;
		}

		if (custom_idx < 0) {
			if (n_stations >= MAX_STATIONS) {
				ESP_LOGW(TAG, "no room for an own stream (max %d stations)", MAX_STATIONS);
				break;
			}
			custom_idx = n_stations++;
		}
		station_t *st = &stations[custom_idx];
		strlcpy(st->name, *name ? name : "Own stream", sizeof(st->name));
		strlcpy(st->url, url, sizeof(st->url));
		st->fmt = '?';

		char nvs[sizeof(name) + sizeof(url) + 2];
		snprintf(nvs, sizeof(nvs), "%s|%s", st->name, st->url);
		config_set_value(NVS_TYPE_STR, "radio_custom", nvs);
		ESP_LOGI(TAG, "own stream set: %s  %s", st->name, st->url);

		start_station(custom_idx);
		R.force = true;
		break;
	}
	}
}

bool radio_set_custom(const char *name, const char *url) {
	if (!custom_mutex) return false;
	if (url && *url && strncasecmp(url, "http://", 7) && strncasecmp(url, "https://", 8)) return false;
	if (url && strlen(url) >= sizeof(custom_url)) return false;

	xSemaphoreTake(custom_mutex, portMAX_DELAY);
	strlcpy(custom_name, name ? name : "", sizeof(custom_name));
	strlcpy(custom_url, url ? url : "", sizeof(custom_url));
	xSemaphoreGive(custom_mutex);
	return radio_cmd(RADIO_CMD_CUSTOM, 0);
}

bool radio_cmd(radio_cmd_type_t type, int arg) {
	radio_cmd_t c = { .type = type, .arg = arg };
	return cmd_q && xQueueSend(cmd_q, &c, 0) == pdTRUE;
}

static void json_escape(char *dst, size_t len, const char *src) {
	size_t o = 0;
	for (; *src && o + 7 < len; src++) {
		unsigned char ch = (unsigned char)*src;
		if (ch == '"' || ch == '\\') { dst[o++] = '\\'; dst[o++] = ch; }
		else if (ch < 0x20) o += snprintf(dst + o, len - o, "\\u%04x", ch);
		else dst[o++] = ch;
	}
	dst[o] = '\0';
}

void radio_status_json(char *buf, size_t len) {
	static const char *sink_names[] = { "none", "playing", "paused" };
	radio_sink_state_t sink = sink_cb ? sink_cb() : RADIO_SINK_NONE;
	rstate_t st = R.state;
	const char *state = radio_active() ? (st == R_PLAYING ? "playing" : (st == R_BACKOFF ? "retrying" : "tuning"))
	                                   : (st == R_EXTERNAL ? "external" : "stopped");
	char devname[80];
	json_escape(devname, sizeof(devname), radio_device_name());
	int o = snprintf(buf, len, "{\"id\":\"%s\",\"name\":\"%s\",\"state\":\"%s\",\"station\":%d,\"volume\":%d,\"external\":\"%s\",\"stations\":[",
	                 radio_device_id(), devname, state, R.cur, R.volume, sink_names[sink]);
	for (int i = 0; i < n_stations && o < (int)len - 80; i++) {
		char name[80];
		json_escape(name, sizeof(name), stations[i].name);
		o += snprintf(buf + o, len - o, "%s\"%s\"", i ? "," : "", name);
	}
	char url[300] = "";
	if (custom_idx >= 0) json_escape(url, sizeof(url), stations[custom_idx].url);
	if (o < (int)len - 110 - (int)strlen(url))
		snprintf(buf + o, len - o, "],\"custom\":%d,\"custom_url\":\"%s\",\"setup_port\":%d,\"version\":\"%s\"}", custom_idx, url, radio_setup_port, esp_ota_get_app_description()->version);
	else if (o < (int)len - 3)
		snprintf(buf + o, len - o, "]}");
}

static bool failure_event_valid(void) {
	return (R.state == R_STARTING || R.state == R_PLAYING) && now_ms() - R.t_strm > EVENT_GRACE_MS;
}

static void handle_stat(const uint8_t *p, uint32_t len) {
	if (len < 4) return;
	stat_t st;
	memset(&st, 0, sizeof(st));
	memcpy(&st, p, len < sizeof(st) ? len : sizeof(st));

	/* progress tracking: stream byte counter must keep moving while playing */
	if (len >= offsetof(stat_t, signal_strength)) {
		uint64_t bytes = ((uint64_t)ntohl(st.bytes_received_H) << 32) | ntohl(st.bytes_received_L);
		if (bytes != R.last_bytes) {
			R.last_bytes = bytes;
			R.t_progress = now_ms();
		}
		R.buf_fill = ntohl(st.stream_buffer_fullness);
		R.buf_size = ntohl(st.stream_buffer_size);
	}
	if (len >= offsetof(stat_t, elapsed_seconds)) {
		R.out_fill = ntohl(st.output_buffer_fullness);
		R.out_size = ntohl(st.output_buffer_size);
	}

	const char *ev = st.event;
	if (!memcmp(ev, "STMt", 4) || !memcmp(ev, "STMf", 4) || !memcmp(ev, "STMc", 4) ||
	    !memcmp(ev, "STMh", 4) || !memcmp(ev, "STMl", 4)) {
		return;
	}

	if (!memcmp(ev, "STMs", 4)) {
		if (R.state == R_STARTING) {
			R.t_play = now_ms();
			ESP_LOGI(TAG, "playing %s (%.1f s after request)", stations[R.cur].name,
			         (R.t_play - R.t_strm) / 1000.0);
			set_state(R_PLAYING);
		}
		return;
	}

	if (!failure_event_valid()) return;

	if      (!memcmp(ev, "STMd", 4)) fail("stream ended");
	else if (!memcmp(ev, "STMu", 4)) fail("buffer underrun after stream end");
	else if (!memcmp(ev, "STMo", 4)) fail("output underrun (network too slow)");
	else if (!memcmp(ev, "STMn", 4)) fail("decoder error");
}

static void handle_resp(const uint8_t *p, uint32_t len) {
	/* squeezelite forwards the stream server's response header */
	char line[64];
	size_t n = len < sizeof(line) - 1 ? len : sizeof(line) - 1;
	memcpy(line, p, n);
	line[n] = '\0';
	line[strcspn(line, "\r\n")] = '\0';
	ESP_LOGI(TAG, "stream response: %s", line);

	const char *sp = strchr(line, ' ');
	int status = sp ? atoi(sp + 1) : 0;
	if (status != 200 && failure_event_valid()) fail("stream server refused");
}

static void handle_packet(const char *op, const uint8_t *p, uint32_t len) {
	if (!memcmp(op, "HELO", 4)) {
		bool first = !R.helo_seen;
		R.helo_seen = true;
		ESP_LOGI(TAG, "squeezelite connected%s", first ? "" : " again");
		send_aude();
		send_volume();
		if (first) {
			if (R.autoplay) start_station(R.cur);
		} else if (radio_active()) {
			/* squeezelite reconnected: it lost the stream, restart it */
			start_station(R.cur);
		}
	} else if (!memcmp(op, "STAT", 4)) {
		handle_stat(p, len);
	} else if (!memcmp(op, "DSCO", 4)) {
		ESP_LOGI(TAG, "stream disconnected (reason %d)", len ? p[0] : -1);
		if (failure_event_valid()) fail("stream disconnected");
	} else if (!memcmp(op, "RESP", 4)) {
		handle_resp(p, len);
	} else if (!memcmp(op, "BUTN", 4)) {
		if (len >= 8) {
			uint32_t code;
			memcpy(&code, p + 4, 4);
			handle_button(ntohl(code));
		}
	} else if (!memcmp(op, "IR  ", 4) || !memcmp(op, "META", 4) || !memcmp(op, "SETD", 4) ||
	           !memcmp(op, "BYE!", 4) || !memcmp(op, "ALSS", 4)) {
		/* ignored */
	} else {
		ESP_LOGD(TAG, "unhandled %.4s (%u bytes)", op, (unsigned)len);
	}
}

/* player -> server framing: [opcode][4-byte BE length][payload] */
static bool read_packet(int s, uint8_t *buf) {
	uint8_t hdr[8];
	int got = 0;
	while (got < 8) {
		int n = recv(s, hdr + got, 8 - got, 0);
		if (n <= 0) return false;
		got += n;
	}
	uint32_t len;
	memcpy(&len, hdr + 4, 4);
	len = ntohl(len);

	uint32_t keep = len < RX_BUF_LEN ? len : RX_BUF_LEN;
	uint32_t done = 0;
	while (done < len) {
		uint8_t dummy[64];
		uint8_t *dst = done < keep ? buf + done : dummy;
		uint32_t want = done < keep ? keep - done : (len - done > sizeof(dummy) ? sizeof(dummy) : len - done);
		int n = recv(s, dst, want, 0);
		if (n <= 0) return false;
		done += n;
	}
	handle_packet((const char *)hdr, buf, keep);
	return true;
}

/* ---------------------------------------------------------------------------------- */
/* clock, schedule and nightly restart                                                */
/* ---------------------------------------------------------------------------------- */

static int parse_hhmm(const char *s) {
	int h, m;
	if (!s || sscanf(s, "%d:%d", &h, &m) != 2 || h < 0 || h > 23 || m < 0 || m > 59) return -1;
	return h * 60 + m;
}

/* "1111100,07:00,09:00,-1;0000011,08:30,,2"  days Mon..Sun, start, stop (optional),
 * station (-1 = last played). Returns the number of valid rules. */
static int parse_schedule(const char *str, sched_t *out) {
	int n = 0;
	char buf[sizeof(pending_settings.schedule)];
	strlcpy(buf, str ? str : "", sizeof(buf));
	char *save1, *rule = strtok_r(buf, ";", &save1);
	while (rule && n < MAX_SCHED) {
		char *f[4] = { NULL, NULL, NULL, NULL };
		int nf = 0;
		for (char *p = rule; nf < 4; ) {           /* split on ',' keeping empty fields */
			f[nf++] = p;
			char *c = strchr(p, ',');
			if (!c) break;
			*c = '\0';
			p = c + 1;
		}
		sched_t r = { 0, -1, -1, -1 };
		if (f[0] && strlen(f[0]) == 7) {
			for (int d = 0; d < 7; d++) if (f[0][d] == '1') r.days |= 1 << d;
		}
		r.start = parse_hhmm(f[1]);
		r.stop = (f[2] && *f[2]) ? parse_hhmm(f[2]) : -1;
		r.station = f[3] && *f[3] ? (int8_t)atoi(f[3]) : -1;
		if (r.days && r.start >= 0) out[n++] = r;
		rule = strtok_r(NULL, ";", &save1);
	}
	return n;
}

static void format_schedule(const sched_t *in, int n, char *buf, size_t len) {
	size_t o = 0;
	buf[0] = '\0';
	for (int i = 0; i < n && o < len; i++) {
		char days[8];
		for (int d = 0; d < 7; d++) days[d] = (in[i].days & (1 << d)) ? '1' : '0';
		days[7] = '\0';
		char stop[12] = "";
		if (in[i].stop >= 0) snprintf(stop, sizeof(stop), "%02d:%02d", in[i].stop / 60, in[i].stop % 60);
		o += snprintf(buf + o, len - o, "%s%s,%02d:%02d,%s,%d", i ? ";" : "", days,
		              in[i].start / 60, in[i].start % 60, stop, in[i].station);
	}
}

static bool local_time(struct tm *tm) {
	time_t t = time(NULL);
	if (t < 1700000000) return false;            /* not synchronised yet */
	localtime_r(&t, tm);
	return true;
}

static void clock_init(void) {
	char *v = config_alloc_get(NVS_TYPE_STR, "radio_tz");
	strlcpy(tz_str, v && *v ? v : DEFAULT_TZ, sizeof(tz_str));
	free(v);
	setenv("TZ", tz_str, 1);
	tzset();

	v = config_alloc_get(NVS_TYPE_STR, "radio_ntp");
	strlcpy(ntp_server, v && *v ? v : DEFAULT_NTP, sizeof(ntp_server));
	free(v);
	if (!sntp_enabled()) {
		sntp_setoperatingmode(SNTP_OPMODE_POLL);
		sntp_setservername(0, ntp_server);
		sntp_init();
	}

	v = config_alloc_get(NVS_TYPE_STR, "radio_schedule");
	n_sched = parse_schedule(v, sched);
	free(v);
	reboot_enabled = cfg_bool("radio_reboot", true);
	ESP_LOGI(TAG, "clock: tz %s, ntp %s, %d schedule rule(s), nightly restart %s",
	         tz_str, ntp_server, n_sched, reboot_enabled ? "on" : "off");
}

static void sched_start(const sched_t *r) {
	if (ext_playing()) {
		ESP_LOGI(TAG, "schedule: Spotify/Bluetooth/AirPlay is playing, not starting the radio");
		return;
	}
	int st = (r->station >= 0 && r->station < n_stations) ? r->station : R.cur;
	if (radio_active() && R.cur == st) return;
	ESP_LOGI(TAG, "schedule: start");
	start_station(st);
}

static void sched_stop(void) {
	if (!radio_active()) return;
	ESP_LOGI(TAG, "schedule: stop");
	stop_radio(R_IDLE);
}

/* runs every loop; does its work once per new minute */
static void clock_tick(void) {
	static int last_min = -1;
	struct tm tm;
	if (!local_time(&tm)) return;
	int m = tm.tm_hour * 60 + tm.tm_min;
	if (m == last_min) return;
	bool first = last_min < 0;
	last_min = m;
	if (first) return;                           /* do not fire on the first synced minute */

	int today = (tm.tm_wday + 6) % 7;            /* Monday = 0 */
	int yesterday = (today + 6) % 7;

	xSemaphoreTake(sched_mutex, portMAX_DELAY);
	sched_t rules[MAX_SCHED];
	int n = n_sched;
	memcpy(rules, sched, sizeof(rules));
	bool reboot = reboot_enabled;
	xSemaphoreGive(sched_mutex);

	/* stops first, so a rule ending when the next one begins leaves the radio playing */
	for (int i = 0; i < n; i++) {
		const sched_t *r = &rules[i];
		if (r->stop < 0 || r->stop == r->start || r->stop != m) continue;
		int owner = r->stop > r->start ? today : yesterday;   /* past midnight: day before */
		if (r->days & (1 << owner)) sched_stop();
	}
	for (int i = 0; i < n; i++) {
		const sched_t *r = &rules[i];
		if (r->start == m && (r->days & (1 << today))) sched_start(r);
	}

	if (reboot && tm.tm_hour == REBOOT_HOUR && now_ms() >= REBOOT_MIN_UPTIME_MS) {
		bool busy = radio_active() || (sink_cb && sink_cb() == RADIO_SINK_PLAYING);
		if (!busy) {
			ESP_LOGW(TAG, "nightly restart (%02d:%02d, nothing playing)", tm.tm_hour, tm.tm_min);
			flush_saves();
			quiet_boot = QUIET_BOOT_MAGIC;
			vTaskDelay(pdMS_TO_TICKS(1000));
			esp_restart();
		}
	}
}

/* web task: validate and queue new settings for the radio task */
bool radio_settings_set(const char *schedule, int reboot, const char *tz) {
	if (!sched_mutex) return false;
	sched_t tmp[MAX_SCHED];
	if (schedule && *schedule && parse_schedule(schedule, tmp) == 0) return false;
	if (tz) {
		if (strlen(tz) >= sizeof(tz_str)) return false;
		for (const char *p = tz; *p; p++) if (*p < 0x20 || *p > 0x7e) return false;
	}
	xSemaphoreTake(sched_mutex, portMAX_DELAY);
	strlcpy(pending_settings.schedule, schedule ? schedule : "", sizeof(pending_settings.schedule));
	strlcpy(pending_settings.tz, tz && *tz ? tz : DEFAULT_TZ, sizeof(pending_settings.tz));
	pending_settings.reboot = reboot;
	xSemaphoreGive(sched_mutex);
	return radio_cmd(RADIO_CMD_SETTINGS, 0);
}

/* radio task: apply, and write to NVS only what changed */
static void apply_settings(void) {
	char sched_str[sizeof(pending_settings.schedule)], tz[64], cur[sizeof(sched_str)];
	sched_t rules[MAX_SCHED];

	xSemaphoreTake(sched_mutex, portMAX_DELAY);
	int n = parse_schedule(pending_settings.schedule, rules);
	strlcpy(tz, pending_settings.tz, sizeof(tz));
	bool reboot = pending_settings.reboot;
	format_schedule(rules, n, sched_str, sizeof(sched_str));
	format_schedule(sched, n_sched, cur, sizeof(cur));
	bool sched_changed = strcmp(sched_str, cur) != 0;
	memcpy(sched, rules, sizeof(sched));
	n_sched = n;
	bool reboot_changed = reboot != reboot_enabled;
	reboot_enabled = reboot;
	xSemaphoreGive(sched_mutex);

	if (sched_changed) config_set_value(NVS_TYPE_STR, "radio_schedule", sched_str);
	if (reboot_changed) config_set_value(NVS_TYPE_STR, "radio_reboot", reboot ? "y" : "n");
	if (strcmp(tz, tz_str)) {
		strlcpy(tz_str, tz, sizeof(tz_str));
		config_set_value(NVS_TYPE_STR, "radio_tz", tz_str);
		setenv("TZ", tz_str, 1);
		tzset();
	}
	ESP_LOGI(TAG, "settings: %d schedule rule(s), nightly restart %s, tz %s",
	         n, reboot ? "on" : "off", tz_str);
}

void radio_settings_json(char *buf, size_t len) {
	static const char *wd[] = { "Sun", "Mon", "Tue", "Wed", "Thu", "Fri", "Sat" };
	struct tm tm;
	char now[24] = "";
	bool synced = local_time(&tm);
	if (synced) snprintf(now, sizeof(now), "%s %02d:%02d", wd[tm.tm_wday], tm.tm_hour, tm.tm_min);

	xSemaphoreTake(sched_mutex, portMAX_DELAY);
	sched_t rules[MAX_SCHED];
	int n = n_sched;
	memcpy(rules, sched, sizeof(rules));
	bool reboot = reboot_enabled;
	char tz[sizeof(tz_str) * 2];
	json_escape(tz, sizeof(tz), tz_str);
	xSemaphoreGive(sched_mutex);

	int o = snprintf(buf, len, "{\"time\":\"%s\",\"synced\":%s,\"tz\":\"%s\",\"reboot\":%s,\"schedule\":[",
	                 now, synced ? "true" : "false", tz, reboot ? "true" : "false");
	for (int i = 0; i < n && o < (int)len - 80; i++) {
		char days[8], stop[12] = "";
		for (int d = 0; d < 7; d++) days[d] = (rules[i].days & (1 << d)) ? '1' : '0';
		days[7] = '\0';
		if (rules[i].stop >= 0) snprintf(stop, sizeof(stop), "%02d:%02d", rules[i].stop / 60, rules[i].stop % 60);
		o += snprintf(buf + o, len - o, "%s{\"days\":\"%s\",\"start\":\"%02d:%02d\",\"stop\":\"%s\",\"station\":%d}",
		              i ? "," : "", days, rules[i].start / 60, rules[i].start % 60, stop, rules[i].station);
	}
	o += snprintf(buf + o, len - o, "],\"stations\":[");
	for (int i = 0; i < n_stations && o < (int)len - 80; i++) {
		char name[80];
		json_escape(name, sizeof(name), stations[i].name);
		o += snprintf(buf + o, len - o, "%s\"%s\"", i ? "," : "", name);
	}
	if (o < (int)len - 3) snprintf(buf + o, len - o, "]}");
}

static bool sta_has_ip(void) {
	esp_netif_t *sta = esp_netif_get_handle_from_ifkey("WIFI_STA_DEF");
	esp_netif_ip_info_t ip;
	return sta && esp_netif_get_ip_info(sta, &ip) == ESP_OK && ip.ip.addr != 0;
}

static bool ap_has_client(void) {
	wifi_sta_list_t list;
	return esp_wifi_ap_get_sta_list(&list) == ESP_OK && list.num > 0;
}

/* The network manager retries a lost WiFi connection, but some routers leave it stuck
 * (seen after a router restart or channel change) until the power is cycled. If WiFi
 * worked during this boot and has been gone for NET_LOST_RESTART_MS, restart instead.
 * Never while a phone plays over Bluetooth or someone uses the setup hotspot; a radio
 * that was stopped comes back stopped. */
static void net_watchdog(int64_t now) {
	static int64_t last_check, last_ok;
	static bool had_ip;
	if (now - last_check < 10000) return;
	last_check = now;
	if (sta_has_ip()) { last_ok = now; had_ip = true; return; }
	if (!had_ip || now - last_ok < NET_LOST_RESTART_MS) return;
	if (ext_playing() || ap_has_client()) { last_ok = now; return; }
	ESP_LOGW(TAG, "WiFi lost for %d min, restarting", NET_LOST_RESTART_MS / 60000);
	flush_saves();
	if (!radio_active()) quiet_boot = QUIET_BOOT_MAGIC;
	vTaskDelay(pdMS_TO_TICKS(500));
	esp_restart();
}

static void tick(void) {
	int64_t now = now_ms();
	static int64_t last_hb, last_log;

	if (client >= 0 && now - last_hb >= HEARTBEAT_MS) {
		send_strm_cmd('t', (uint32_t)now);
		last_hb = now;
	}

	if (R.click_pending && now >= R.t_click) {
		R.click_pending = false;
		toggle();                             /* single press: play / stop */
	}

	if (R.tune_pending && now >= R.t_tune) {
		start_station(R.cur);
	}

	/* turned all the way down: stop the stream after a while instead of playing silence */
	if (radio_active() && R.volume == 0) {
		if (!R.t_zero_stop) R.t_zero_stop = now + ZERO_VOLUME_STOP_MS;
		else if (now >= R.t_zero_stop) {
			ESP_LOGI(TAG, "volume 0 for %d s, stopping", ZERO_VOLUME_STOP_MS / 1000);
			stop_radio(R_IDLE);
			R.t_zero_stop = 0;
		}
	} else {
		R.t_zero_stop = 0;
	}

	if (R.save_station_pending && now >= R.t_save_station) save_station();
	if (R.save_volume_pending && now >= R.t_save_volume) save_volume();

	clock_tick();
	net_watchdog(now);

	switch (R.state) {
	case R_RESOLVE:
		if (client < 0 || !R.helo_seen) break;       /* wait for squeezelite */
		if (!R.force && ext_playing()) {
			ESP_LOGI(TAG, "external sink is playing, radio stays off");
			set_state(R_EXTERNAL);
			break;
		}
		{
			static resolve_req_t req;
			req.gen = R.gen;
			req.st = stations[R.cur];
			xQueueSend(req_q, &req, 0);
			set_state(R_WAIT_RESOLVE);
			R.t_strm = now;
		}
		break;
	case R_WAIT_RESOLVE:
		/* resolver has its own socket timeouts; this is a safety net */
		if (now - R.t_strm > 60000) fail("resolver timeout");
		break;
	case R_STARTING:
		if (now - R.t_strm > START_TIMEOUT_MS) fail("no audio within timeout");
		break;
	case R_PLAYING:
		if (now - R.t_progress > STALL_MS) {
			fail("stream stalled (no data)");
		} else if (R.attempts && now - R.t_play > STABLE_MS) {
			ESP_LOGI(TAG, "stable again, backoff reset");
			R.attempts = 0;
		}
		if (now - last_log > STATUS_LOG_MS) {
			last_log = now;
			ESP_LOGI(TAG, "%s: stream buf %u/%u KB, output buf %u/%u KB, %llu KB received",
			         stations[R.cur].name, R.buf_fill / 1024, R.buf_size / 1024,
			         R.out_fill / 1024, R.out_size / 1024, (unsigned long long)(R.last_bytes / 1024));
		}
		break;
	case R_BACKOFF:
		if (now >= R.t_retry) set_state(R_RESOLVE);
		break;
	default:
		break;
	}
}

static void radio_task(void *arg) {
	uint8_t *rx = malloc(RX_BUF_LEN);
	int lsock = socket(AF_INET, SOCK_STREAM, 0);
	int one = 1;
	setsockopt(lsock, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));

	struct sockaddr_in a = {
		.sin_family = AF_INET,
		.sin_port = htons(SLIM_PORT),
		.sin_addr.s_addr = htonl(INADDR_LOOPBACK),   /* local only, not visible on the LAN */
	};
	if (!rx || lsock < 0 || bind(lsock, (struct sockaddr *)&a, sizeof(a)) < 0 || listen(lsock, 1) < 0) {
		ESP_LOGE(TAG, "cannot listen on 127.0.0.1:%d (errno %d) - radio disabled", SLIM_PORT, errno);
		if (lsock >= 0) close(lsock);
		free(rx);
		vTaskDelete(NULL);
		return;
	}
	ESP_LOGI(TAG, "slimproto server listening on 127.0.0.1:%d", SLIM_PORT);

	esp_task_wdt_add(NULL);
	int64_t last_rx = now_ms(), absent_since = now_ms();

	for (;;) {
		esp_task_wdt_reset();

		fd_set rd;
		FD_ZERO(&rd);
		FD_SET(lsock, &rd);
		int maxfd = lsock;
		if (client >= 0) {
			FD_SET(client, &rd);
			if (client > maxfd) maxfd = client;
		}
		struct timeval tv = { .tv_sec = 0, .tv_usec = 100000 };
		int r = select(maxfd + 1, &rd, NULL, NULL, &tv);
		int64_t now = now_ms();

		if (r > 0 && FD_ISSET(lsock, &rd)) {
			int c = accept(lsock, NULL, NULL);
			if (c >= 0) {
				if (client >= 0) close(client);
				setsockopt(c, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
				struct timeval rtv = { .tv_sec = 2 };
				setsockopt(c, SOL_SOCKET, SO_RCVTIMEO, &rtv, sizeof(rtv));
				client = c;
				last_rx = now;
			}
		}

		if (r > 0 && client >= 0 && FD_ISSET(client, &rd)) {
			if (read_packet(client, rx)) {
				last_rx = now;
			} else {
				ESP_LOGW(TAG, "squeezelite disconnected");
				close(client);
				client = -1;
				absent_since = now;
			}
		}

		/* external sink wants the player (called from its task) */
		if (preempt_req) {
			preempt_was_active = radio_active();
			if (preempt_was_active) {
				ESP_LOGI(TAG, "yielding to external sink");
				stop_radio(R_EXTERNAL);
			}
			preempt_req = false;
			xSemaphoreGive(preempt_done);
		}

		radio_cmd_t cmd;
		while (xQueueReceive(cmd_q, &cmd, 0) == pdTRUE) handle_cmd(&cmd);

		resolve_res_t *res = NULL;
		static resolve_res_t res_buf;
		if (xQueueReceive(res_q, &res_buf, 0) == pdTRUE) res = &res_buf;
		if (res) on_resolved(res);

		tick();

		/* soft watchdog on squeezelite itself */
		if (client >= 0 && now - last_rx > SQ_SILENT_REBOOT_MS) {
			ESP_LOGE(TAG, "squeezelite not responding for %d s - rebooting", SQ_SILENT_REBOOT_MS / 1000);
			flush_saves();
			vTaskDelay(pdMS_TO_TICKS(500));
			esp_restart();
		}
		if (client < 0 && now - absent_since > SQ_ABSENT_REBOOT_MS) {
			ESP_LOGE(TAG, "squeezelite did not connect for %d s - rebooting", SQ_ABSENT_REBOOT_MS / 1000);
			flush_saves();
			vTaskDelay(pdMS_TO_TICKS(500));
			esp_restart();
		}
	}
}

/* ---------------------------------------------------------------------------------- */
/* public API                                                                         */
/* ---------------------------------------------------------------------------------- */

void radio_init(radio_sink_cb_t sink_state) {
	static bool started;
	sink_cb = sink_state;
	if (started) return;

	if (!cfg_bool("radio_enable", true)) {
		ESP_LOGI(TAG, "radio disabled (NVS radio_enable)");
		return;
	}
	started = true;

	load_stations();
	R.state        = R_IDLE;
	R.cur          = cfg_int("radio_station", 0, 0, MAX_STATIONS - 1);
	R.saved_station = R.cur;
	if (R.cur >= n_stations) R.cur = 0;
	R.volume       = cfg_int("radio_volume", DEFAULT_VOLUME, 0, 100);
	R.saved_volume = R.volume;
	R.vol_step     = cfg_int("radio_vol_step", DEFAULT_VOL_STEP, 1, 20);
	R.prebuffer_kb = cfg_int("radio_prebuffer", DEFAULT_PREBUFFER_KB, 16, 255);
	R.out_thresh   = cfg_int("radio_out_thresh", DEFAULT_OUT_THRESH, 1, 50);
	R.autoplay     = cfg_bool("radio_autoplay", true);
	if (quiet_boot == QUIET_BOOT_MAGIC) {
		if (esp_reset_reason() == ESP_RST_SW) {
			ESP_LOGI(TAG, "back from the nightly restart, staying stopped");
			R.autoplay = false;
		}
	}
	quiet_boot = 0;
	{
		char *k = config_alloc_get(NVS_TYPE_STR, "radio_knob");
		R.knob_volume = !(k && !strcasecmp(k, "tune"));
		free(k);
	}
	R.dblclick_ms  = cfg_int("radio_dblclick", DEFAULT_DBLCLICK_MS, 150, 1000);

	ESP_LOGI(TAG, "station %d, volume %d, prebuffer %d KB + %d.%d s, autoplay %d, knob %s",
	         R.cur, R.volume, R.prebuffer_kb, R.out_thresh / 10, R.out_thresh % 10, R.autoplay,
	         R.knob_volume ? "volume (double press = next station)" : "tuning");

	tx_mutex     = xSemaphoreCreateMutex();
	preempt_done = xSemaphoreCreateBinary();
	req_q        = xQueueCreate(2, sizeof(resolve_req_t));
	res_q        = xQueueCreate(1, sizeof(resolve_res_t));
	cmd_q        = xQueueCreate(8, sizeof(radio_cmd_t));
	custom_mutex = xSemaphoreCreateMutex();
	sched_mutex  = xSemaphoreCreateMutex();

	clock_init();

	xTaskCreatePinnedToCore(resolver_task, "radio_dns", 6 * 1024, NULL, 5, NULL, tskNO_AFFINITY);
	xTaskCreatePinnedToCore(radio_task, "radio", 5 * 1024, NULL, 6, NULL, tskNO_AFFINITY);

	int port = cfg_int("radio_http_port", DEFAULT_HTTP_PORT, 0, 65535);
	if (port) radio_web_start(port);
}

void radio_takeover(void) {
	radio_cmd(RADIO_CMD_TAKEOVER, 0);
}

bool radio_preempt(void) {
	if (!preempt_done) return false;          /* radio not running */
	xSemaphoreTake(preempt_done, 0);          /* clear stale give */
	preempt_req = true;
	if (xSemaphoreTake(preempt_done, pdMS_TO_TICKS(1000)) != pdTRUE) {
		ESP_LOGW(TAG, "preempt not acknowledged");
		return false;
	}
	return preempt_was_active;
}
