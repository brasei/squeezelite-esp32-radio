from ipaddress import ip_address

from homeassistant import config_entries
from homeassistant.const import CONF_HOST, CONF_PORT
from homeassistant.core import HomeAssistant
from homeassistant.data_entry_flow import FlowResultType
from homeassistant.helpers.service_info.zeroconf import ZeroconfServiceInfo
from pytest_homeassistant_custom_component.common import MockConfigEntry

from custom_components.retro_radio.const import DOMAIN

STATUS = {
    "id": "c44f335426e1", "name": "buizenradio", "state": "playing", "station": 1,
    "volume": 60, "external": "none",
    "stations": ["KINK", "NPO Radio 2", "Tukker FM"],
    "custom": -1, "custom_url": "", "setup_port": 8080,
}


def zc(ip="192.168.1.243", port=80, props=None):
    return ZeroconfServiceInfo(
        ip_address=ip_address(ip), ip_addresses=[ip_address(ip)], port=port,
        hostname="buizenradio.local.", type="_retroradio._tcp.local.",
        name="buizenradio._retroradio._tcp.local.",
        properties=props if props is not None else {"id": "c44f335426e1", "name": "buizenradio", "api": "1"},
    )


async def test_zeroconf_discovery_creates_entry(hass: HomeAssistant):
    result = await hass.config_entries.flow.async_init(
        DOMAIN, context={"source": config_entries.SOURCE_ZEROCONF}, data=zc())
    assert result["type"] is FlowResultType.FORM
    assert result["step_id"] == "zeroconf_confirm"
    result = await hass.config_entries.flow.async_configure(result["flow_id"], {})
    # setup after creating needs the radio: answered by the mock in the next tests
    assert result["type"] is FlowResultType.CREATE_ENTRY
    assert result["title"] == "buizenradio"
    assert result["data"] == {CONF_HOST: "192.168.1.243", CONF_PORT: 80}
    assert result["result"].unique_id == "c44f335426e1"


async def test_rediscovery_updates_ip(hass: HomeAssistant):
    entry = MockConfigEntry(domain=DOMAIN, unique_id="c44f335426e1",
                            data={CONF_HOST: "192.168.1.243", CONF_PORT: 80})
    entry.add_to_hass(hass)
    result = await hass.config_entries.flow.async_init(
        DOMAIN, context={"source": config_entries.SOURCE_ZEROCONF}, data=zc(ip="192.168.1.77"))
    assert result["type"] is FlowResultType.ABORT
    assert result["reason"] == "already_configured"
    assert entry.data[CONF_HOST] == "192.168.1.77"


async def test_zeroconf_without_id_aborts(hass: HomeAssistant):
    result = await hass.config_entries.flow.async_init(
        DOMAIN, context={"source": config_entries.SOURCE_ZEROCONF}, data=zc(props={}))
    assert result["type"] is FlowResultType.ABORT
    assert result["reason"] == "no_id"


async def test_manual_flow(hass: HomeAssistant, aioclient_mock):
    aioclient_mock.get("http://10.0.0.9:80/api/status", exc=TimeoutError())
    result = await hass.config_entries.flow.async_init(
        DOMAIN, context={"source": config_entries.SOURCE_USER})
    result = await hass.config_entries.flow.async_configure(
        result["flow_id"], {CONF_HOST: "10.0.0.9", CONF_PORT: 80})
    assert result["errors"] == {"base": "cannot_connect"}

    aioclient_mock.clear_requests()
    aioclient_mock._mocks.clear()
    aioclient_mock.get("http://10.0.0.9:80/api/status", json=STATUS)
    result = await hass.config_entries.flow.async_configure(
        result["flow_id"], {CONF_HOST: "10.0.0.9", CONF_PORT: 80})
    assert result["type"] is FlowResultType.CREATE_ENTRY
    assert result["result"].unique_id == "c44f335426e1"


async def test_media_player(hass: HomeAssistant, aioclient_mock):
    base = "http://192.168.1.243:80"
    aioclient_mock.get(f"{base}/api/status", json=STATUS)
    entry = MockConfigEntry(domain=DOMAIN, unique_id="c44f335426e1", title="buizenradio",
                            data={CONF_HOST: "192.168.1.243", CONF_PORT: 80})
    entry.add_to_hass(hass)
    assert await hass.config_entries.async_setup(entry.entry_id)
    await hass.async_block_till_done()

    state = hass.states.get("media_player.buizenradio")
    assert state is not None, hass.states.async_entity_ids()
    assert state.state == "playing"
    assert state.attributes["source"] == "NPO Radio 2"
    assert state.attributes["source_list"] == ["KINK", "NPO Radio 2", "Tukker FM"]
    assert state.attributes["volume_level"] == 0.6
    assert state.attributes["media_title"] == "NPO Radio 2"

    # select a station -> POST /api/cmd?action=station&value=2, state from the reply
    reply = dict(STATUS, station=2)
    aioclient_mock.post(f"{base}/api/cmd", json=reply)
    await hass.services.async_call("media_player", "select_source",
        {"entity_id": "media_player.buizenradio", "source": "Tukker FM"}, blocking=True)
    call = aioclient_mock.mock_calls[-1]
    assert call[0] == "POST" and dict(call[1].query) == {"action": "station", "value": "2"}
    assert hass.states.get("media_player.buizenradio").attributes["source"] == "Tukker FM"

    await hass.services.async_call("media_player", "volume_set",
        {"entity_id": "media_player.buizenradio", "volume_level": 0.35}, blocking=True)
    assert dict(aioclient_mock.mock_calls[-1][1].query) == {"action": "volume", "value": "35"}

    await hass.services.async_call("media_player", "media_pause",
        {"entity_id": "media_player.buizenradio"}, blocking=True)
    assert dict(aioclient_mock.mock_calls[-1][1].query) == {"action": "stop"}

    # Spotify playing on the radio -> state "on"
    aioclient_mock.clear_requests(); aioclient_mock._mocks.clear()
    aioclient_mock.get(f"{base}/api/status", json=dict(STATUS, state="external", external="playing"))
    await entry.runtime_data.async_refresh()
    await hass.async_block_till_done()
    state = hass.states.get("media_player.buizenradio")
    assert state.state == "on"
    assert state.attributes["app_name"] == "Spotify / Bluetooth / AirPlay"

    # radio offline -> unavailable
    aioclient_mock.clear_requests(); aioclient_mock._mocks.clear()
    aioclient_mock.get(f"{base}/api/status", exc=TimeoutError())
    await entry.runtime_data.async_refresh()
    await hass.async_block_till_done()
    assert hass.states.get("media_player.buizenradio").state == "unavailable"

    assert await hass.config_entries.async_unload(entry.entry_id)
