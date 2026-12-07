"""Retro Radio: control a squeezelite-esp32 radio with the standalone radio add-on."""

from __future__ import annotations

from homeassistant.config_entries import ConfigEntry
from homeassistant.const import Platform
from homeassistant.core import HomeAssistant

from .coordinator import RetroRadioCoordinator

PLATFORMS: list[Platform] = [Platform.MEDIA_PLAYER]

type RetroRadioConfigEntry = ConfigEntry[RetroRadioCoordinator]


async def async_setup_entry(hass: HomeAssistant, entry: RetroRadioConfigEntry) -> bool:
    """Set up a radio from a config entry."""
    coordinator = RetroRadioCoordinator(hass, entry)
    await coordinator.async_config_entry_first_refresh()
    entry.runtime_data = coordinator
    await hass.config_entries.async_forward_entry_setups(entry, PLATFORMS)
    return True


async def async_unload_entry(hass: HomeAssistant, entry: RetroRadioConfigEntry) -> bool:
    """Unload a config entry."""
    return await hass.config_entries.async_unload_platforms(entry, PLATFORMS)
