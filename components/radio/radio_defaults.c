/* Registers the board defaults from radio_defaults.h; called from main (patch 0005). */
#include <stdlib.h>
#include <string.h>
#include <stdio.h>
#include "esp_log.h"
#include "esp_system.h"
#include "platform_config.h"
#include "radio.h"
#include "radio_defaults.h"

static void register_default(const char *key, const char *value) {
	char *existing = config_alloc_get(NVS_TYPE_STR, key);
	if (!existing) {
		ESP_LOGI("radio", "default %s = %s", key, value);
		config_set_default(NVS_TYPE_STR, key, value, 0);
	}
	free(existing);
}

void radio_register_defaults(void) {
	for (int i = 0; i < sizeof(radio_defaults) / sizeof(radio_defaults[0]); i++)
		register_default(radio_defaults[i].key, radio_defaults[i].value);

	/* squeezelite's own default retries a lost WiFi network at most every 10 minutes; a
	 * radio should come back sooner, so move that stock value to 1 minute */
	char *poll = config_alloc_get(NVS_TYPE_STR, "pollmx");
	if (poll && !strcmp(poll, "600")) {
		ESP_LOGI("radio", "pollmx 600 -> 60");
		config_set_value(NVS_TYPE_STR, "pollmx", "60");
	}
	free(poll);

	if (RADIO_RELEASE_REPO[0]) register_default("rel_api", "https://api.github.com/repos/" RADIO_RELEASE_REPO "/releases");

	uint8_t mac[6] = { 0 };
	esp_read_mac(mac, ESP_MAC_WIFI_STA);
	char suffix[8];
	snprintf(suffix, sizeof(suffix), "%02x%02x", mac[4], mac[5]);

	for (int i = 0; i < sizeof(radio_named_defaults) / sizeof(radio_named_defaults[0]); i++) {
		const char *fmt = radio_named_defaults[i].value, *pos = strstr(fmt, "%s");
		char value[96];
		if (pos) snprintf(value, sizeof(value), "%.*s%s%s", (int)(pos - fmt), fmt, suffix, pos + 2);
		else strlcpy(value, fmt, sizeof(value));
		register_default(radio_named_defaults[i].key, value);
	}
}
