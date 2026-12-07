# Retro Radio for Home Assistant

Custom integration for the squeezelite-esp32 radio with the standalone radio add-on.
Radios on your network are **discovered automatically**: no IP address to fill in,
and a changed IP address is picked up by itself.

You get one `media_player` per radio:

| in Home Assistant | on the radio |
|---|---|
| play | start the last station |
| pause / stop | stop (a live stream cannot pause) |
| next / previous | next / previous station |
| source | the station list, including your own stream |
| volume | the radio's volume (0–100) |
| state `playing` | the radio plays a station |
| state `on` | Spotify, Bluetooth or AirPlay is playing |
| state `idle` | stopped |
| unavailable | radio unplugged or offline |

## Requirements

- Radio firmware with the add-on version that announces itself over mDNS
  (`_retroradio._tcp`). The boot log shows
  `radio_web: announced as <name> (_retroradio._tcp, port 80)`.
- Home Assistant 2025.1 or newer, on the same network (VLAN) as the radio. mDNS does
  not cross VLANs or routers. With Home Assistant in Docker, use host networking.

## Installation

**Without HACS:** copy the folder `custom_components/retro_radio` to
`<config>/custom_components/retro_radio` (Samba share, File editor or SSH add-on) and
restart Home Assistant.

**With HACS:** put this folder in a GitHub repository, add it in HACS as a custom
repository of type *Integration*, install, and restart.

## Setup

After the restart the radio appears under **Settings → Devices & services** as
*Discovered*. Click **Add**, confirm, done.

Not discovered (different VLAN, mDNS blocked)? Choose **Add integration → Retro Radio**
and enter the IP address and port of the control page (80, or 8080 if the control page
is still on its default port).

The device page links to the radio's setup UI.

## Development

Tests run against a real Home Assistant core:

```sh
pip install pytest-homeassistant-custom-component
pytest
```
