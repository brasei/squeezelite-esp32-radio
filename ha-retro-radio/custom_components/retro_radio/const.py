"""Constants for the Retro Radio integration."""

from datetime import timedelta

DOMAIN = "retro_radio"
DEFAULT_PORT = 80
SCAN_INTERVAL = timedelta(seconds=5)
REQUEST_TIMEOUT = 5

# states reported by the radio in /api/status
ACTIVE_STATES = ("playing", "tuning", "retrying")
