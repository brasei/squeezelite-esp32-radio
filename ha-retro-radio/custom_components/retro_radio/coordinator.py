"""Polling coordinator for a Retro Radio (squeezelite-esp32 radio add-on)."""

from __future__ import annotations

import asyncio
import logging
from typing import Any

import aiohttp

from homeassistant.config_entries import ConfigEntry
from homeassistant.const import CONF_HOST, CONF_PORT
from homeassistant.core import HomeAssistant
from homeassistant.exceptions import HomeAssistantError
from homeassistant.helpers.aiohttp_client import async_get_clientsession
from homeassistant.helpers.update_coordinator import DataUpdateCoordinator, UpdateFailed

from .const import DEFAULT_PORT, DOMAIN, REQUEST_TIMEOUT, SCAN_INTERVAL

_LOGGER = logging.getLogger(__name__)


class CannotConnect(HomeAssistantError):
    """The radio could not be reached or gave an invalid answer."""


async def async_get_status(
    session: aiohttp.ClientSession, host: str, port: int
) -> dict[str, Any]:
    """Fetch /api/status from a radio."""
    try:
        async with asyncio.timeout(REQUEST_TIMEOUT):
            resp = await session.get(f"http://{host}:{port}/api/status")
            resp.raise_for_status()
            data = await resp.json(content_type=None)
    except (aiohttp.ClientError, TimeoutError, ValueError) as err:
        raise CannotConnect(str(err)) from err
    if not isinstance(data, dict) or "stations" not in data:
        raise CannotConnect("unexpected answer from /api/status")
    return data


class RetroRadioCoordinator(DataUpdateCoordinator[dict[str, Any]]):
    """Polls the radio and sends commands to it."""

    config_entry: ConfigEntry

    def __init__(self, hass: HomeAssistant, entry: ConfigEntry) -> None:
        super().__init__(
            hass,
            _LOGGER,
            config_entry=entry,
            name=DOMAIN,
            update_interval=SCAN_INTERVAL,
        )
        self.session = async_get_clientsession(hass)

    @property
    def host(self) -> str:
        return self.config_entry.data[CONF_HOST]

    @property
    def port(self) -> int:
        return self.config_entry.data.get(CONF_PORT, DEFAULT_PORT)

    async def _async_update_data(self) -> dict[str, Any]:
        try:
            return await async_get_status(self.session, self.host, self.port)
        except CannotConnect as err:
            raise UpdateFailed(f"Radio at {self.host} not reachable: {err}") from err

    async def async_command(self, action: str, value: int | None = None) -> None:
        """Send a command; the radio answers with its new status."""
        params = {"action": action}
        if value is not None:
            params["value"] = str(value)
        try:
            async with asyncio.timeout(REQUEST_TIMEOUT):
                resp = await self.session.post(
                    f"http://{self.host}:{self.port}/api/cmd", params=params
                )
                resp.raise_for_status()
                data = await resp.json(content_type=None)
        except (aiohttp.ClientError, TimeoutError, ValueError) as err:
            raise HomeAssistantError(f"Command {action} failed: {err}") from err
        if isinstance(data, dict) and "stations" in data:
            self.async_set_updated_data(data)
        else:
            await self.async_request_refresh()
