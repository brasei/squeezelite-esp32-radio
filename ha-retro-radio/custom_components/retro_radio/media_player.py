"""Media player entity for a Retro Radio."""

from __future__ import annotations

from typing import Any

from homeassistant.components.media_player import (
    MediaPlayerEntity,
    MediaPlayerEntityFeature,
    MediaPlayerState,
    MediaType,
)
from homeassistant.core import HomeAssistant, callback
from homeassistant.helpers.device_registry import CONNECTION_NETWORK_MAC, DeviceInfo
from homeassistant.helpers.entity_platform import AddEntitiesCallback
from homeassistant.helpers.update_coordinator import CoordinatorEntity

from . import RetroRadioConfigEntry
from .const import ACTIVE_STATES, DOMAIN
from .coordinator import RetroRadioCoordinator


async def async_setup_entry(
    hass: HomeAssistant,
    entry: RetroRadioConfigEntry,
    async_add_entities: AddEntitiesCallback,
) -> None:
    """Add the media player for this radio."""
    async_add_entities([RetroRadioPlayer(entry.runtime_data, entry)])


class RetroRadioPlayer(CoordinatorEntity[RetroRadioCoordinator], MediaPlayerEntity):
    """The radio: stations as sources, play/stop, volume, next/previous."""

    _attr_has_entity_name = True
    _attr_name = None
    _attr_media_content_type = MediaType.CHANNEL
    _attr_volume_step = 0.05
    _attr_supported_features = (
        MediaPlayerEntityFeature.PLAY
        | MediaPlayerEntityFeature.PAUSE
        | MediaPlayerEntityFeature.STOP
        | MediaPlayerEntityFeature.VOLUME_SET
        | MediaPlayerEntityFeature.VOLUME_STEP
        | MediaPlayerEntityFeature.NEXT_TRACK
        | MediaPlayerEntityFeature.PREVIOUS_TRACK
        | MediaPlayerEntityFeature.SELECT_SOURCE
    )

    def __init__(self, coordinator: RetroRadioCoordinator, entry: RetroRadioConfigEntry) -> None:
        super().__init__(coordinator)
        dev_id = coordinator.data.get("id") or entry.unique_id or entry.entry_id
        self._attr_unique_id = dev_id
        connections = set()
        if len(dev_id) == 12:
            mac = ":".join(dev_id[i : i + 2] for i in range(0, 12, 2))
            connections.add((CONNECTION_NETWORK_MAC, mac))
        self._attr_device_info = DeviceInfo(
            identifiers={(DOMAIN, dev_id)},
            connections=connections,
            name=coordinator.data.get("name") or entry.title,
            manufacturer="DIY",
            model="squeezelite-esp32 radio",
            sw_version=coordinator.data.get("version"),
        )
        self._update_attrs()

    @property
    def _data(self) -> dict[str, Any]:
        return self.coordinator.data or {}

    @callback
    def _update_attrs(self) -> None:
        data = self._data
        stations: list[str] = list(data.get("stations") or [])
        idx = data.get("station", -1)
        current = stations[idx] if isinstance(idx, int) and 0 <= idx < len(stations) else None
        radio_on = data.get("state") in ACTIVE_STATES
        external = data.get("external", "none")

        if radio_on:
            self._attr_state = MediaPlayerState.PLAYING
        elif external == "playing":
            self._attr_state = MediaPlayerState.ON
        else:
            self._attr_state = MediaPlayerState.IDLE

        self._attr_source_list = stations
        self._attr_source = current
        self._attr_volume_level = max(0, min(100, int(data.get("volume", 0)))) / 100
        self._attr_media_title = current if radio_on else None
        self._attr_app_name = (
            "Spotify / Bluetooth / AirPlay" if not radio_on and external != "none" else "Radio"
        )
        setup_port = data.get("setup_port", 80)
        self._attr_device_info["configuration_url"] = (
            f"http://{self.coordinator.host}"
            + ("" if setup_port == 80 else f":{setup_port}")
            + "/"
        )

    @callback
    def _handle_coordinator_update(self) -> None:
        self._update_attrs()
        super()._handle_coordinator_update()

    async def async_media_play(self) -> None:
        await self.coordinator.async_command("play")

    async def async_media_pause(self) -> None:
        # a live stream cannot pause: stop, the next play tunes in fresh
        await self.coordinator.async_command("stop")

    async def async_media_stop(self) -> None:
        await self.coordinator.async_command("stop")

    async def async_media_next_track(self) -> None:
        await self.coordinator.async_command("next")

    async def async_media_previous_track(self) -> None:
        await self.coordinator.async_command("prev")

    async def async_set_volume_level(self, volume: float) -> None:
        await self.coordinator.async_command("volume", round(volume * 100))

    async def async_select_source(self, source: str) -> None:
        stations = list(self._data.get("stations") or [])
        if source not in stations:
            raise ValueError(f"Unknown station: {source}")
        await self.coordinator.async_command("station", stations.index(source))
