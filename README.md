# Standalone webradio add-on for squeezelite-esp32

Plays internet radio without any LMS / Music Assistant server. Spotify Connect,
Bluetooth and AirPlay keep working as before; whichever source starts last wins.
A small web page (port 8080) controls volume, stations and play/stop.

## How it works

A small slimproto server (the protocol LMS speaks) runs inside the ESP32 on
`127.0.0.1:3483`. Squeezelite connects to it as if it were a normal LMS, and the
add-on tells it which stream to play. Squeezelite's own HTTP client, buffers and
MP3/AAC decoders do the actual playback, so no new audio code is involved.

- **Redirects.** Followed on every (re)connect, starting from the original URL. The
  add-on never caches a Streamtheworld edge server.
- **Reconnects.** A stream is restarted after a disconnect, stream end, decoder
  error, output underrun, non-200 response, no audio within 25 s, or 15 s without
  new data. Retries back off 2, 4, 8, 16, then every 30 s, and never give up.
- **Watchdog.** If squeezelite stops answering the 5 s heartbeat for 60 s, the ESP
  reboots.
- **Resume.** Last station and volume are stored in NVS; the radio resumes playing
  after power-up.
- **Works without Home Assistant.** Schedule, nightly restart and clock run on the
  radio itself (see *Schedule and settings*).

## Installation

Tested against `sle118/squeezelite-esp32` branch `master-v4.3` with ESP-IDF v4.3.5.

```sh
git clone --recursive -b master-v4.3 https://github.com/sle118/squeezelite-esp32.git
cd squeezelite-esp32
cp -r /path/to/addon/components/radio components/
for p in /path/to/addon/patches/000*.patch; do git apply "$p"; done
# build as usual, e.g. with their docker image:
docker run --rm -v $PWD:/project -w /project -it sle118/squeezelite-esp32-idfv435
#   (inside) cp build-scripts/I2S-4MFlash-sdkconfig.defaults sdkconfig
#   (inside) idf.py build -DDEPTH=16 -DBUILD_NUMBER=500-16
```

Flash `build/squeezelite.bin` to the OTA slot. The easiest way is to use the
normal web installer first, then upload your binary through the web UI's
firmware update.

The patch changes four files:

- **`squeezelite/CMakeLists.txt`**: adds `radio` to `PRIV_REQUIRES`.
- **`squeezelite/decode_external.c`**:
  - starts the radio from `register_external()`;
  - lets Spotify, Bluetooth and AirPlay take the player from the radio when they start
    playing. Upstream refuses them while the "LMS" is playing. For Spotify this includes
    the moment the app selects the device, so it no longer answers "busy";
  - tracks whether that source is playing or paused, and hands the player back to the
    radio when play is pressed while it is paused;
  - takes the player back cleanly when a phone resumes Bluetooth after the radio took over.
- **`services/audio_controls.c` and `.h`**: a small action filter, so a play/pause press
  can be redirected to the radio while Spotify, Bluetooth or AirPlay is paused.

### Optional: WPA3 WiFi

`patches/0002-wifi-wpa3-pmf.patch` lets the ESP32 join WPA3 and WPA2/WPA3 mixed networks.
It makes the WiFi connection advertise Protected Management Frames (802.11w) and accept
both WPA3 password methods. Upstream leaves PMF off, and WPA3 access points refuse or
drop a station without it. Apply it the same way:

```sh
git apply --verbose /path/to/squeezelite-radio-addon/patches/0002-wifi-wpa3-pmf.patch
```

### Optional: controls on port 80, setup UI on 8080

`patches/0003-setup-ui-port.patch` adds an NVS key `http_port` for the squeezelite-esp32
setup UI. Apply it, rebuild, then set in the NVS editor:

| key | value |
|---|---|
| `http_port` | `8080` |
| `radio_http_port` | `80` |

After a reboot, `http://<radio>/` is the radio page and `http://<radio>:8080/` is the
setup UI. The radio page has a "Device settings" link to it, and any unknown URL on port
80 redirects there.

On the setup hotspot (first-time WiFi setup), all port-80 requests are redirected to the
setup UI, so the captive portal keeps working. Spotify follows the move automatically.
The recovery firmware also serves the setup UI on `http_port`, so a firmware upload from
the setup page keeps working when the board reboots into recovery halfway. Because the
radio page does not run in recovery, a small redirector on port 80 sends every request to
the setup UI there, so the captive portal also works after a full erase, when the board
first starts in recovery.

The recovery partition is never written by an OTA update: uploads only replace the main
firmware (ota_0). To update recovery, flash `recovery.bin` at 0x10000 over USB.

### Optional: Spotify credentials in NVS instead of the firmware

`patches/0004-spotify-credentials-nvs.patch` lets squeezelite-esp32 read the Spotify app
credentials from NVS. The NVS values take precedence over `client_info.h`:

| key | value |
|---|---|
| `spotify_client_id` | the Client ID of your Spotify developer app |
| `spotify_client_secret` | its Client secret |

With the patch you can leave `client_info.h` at its placeholder, so the firmware binary
contains no secret and can be shared. At boot the log shows
`using Spotify client id from NVS`. If neither NVS nor `client_info.h` provides
credentials, it logs an error saying so.

Note that NVS values are visible to anyone on your network who can open the setup UI
(NVS editor, configuration export). That is safer than a published binary, but not
truly secret.

### Built-in board defaults (patch 0005)

`components/radio/radio_defaults.h` holds this board's settings. They are registered at
every boot, but only for keys that do not exist yet: an erased board starts ready to
play, and anything you change later in the web UI or NVS editor is never overwritten.
Edit the file before building for a different board.

`patches/0005-board-defaults.patch` calls it from `main/esp_app_main.c`, before
squeezelite-esp32's own defaults.

## Device configuration (web UI → NVS editor / Audio settings)

Built-in defaults for the Deurbel-ESP32 rev 2.0 board (`radio_defaults.h`):

| key | value | why |
|---|---|---|
| `dac_config` | `model=I2S,bck=19,ws=21,do=18` | MAX98357A + PCM5100A |
| `set_GPIO` | `2=amp:1` | amplifier on (SD) only while playing |
| `rotary_config` | `A=22,B=23,SW=5` | the knob, no extra options (no `volume`, `longpress` or `knobonly`) |
| `lms_ctrls_raw` | `y` | **required**: knob events go to the radio as button codes |
| `autoexec1` | `squeezelite -o I2S -b 500:2000 -C 30 -W -s 127.0.0.1 -n Radio` | point squeezelite at the built-in server |
| `http_port` / `radio_http_port` | `8080` / `80` | radio page on port 80, setup UI on 8080 |
| `radio_reboot`, `radio_schedule`, `radio_tz`, `radio_ntp` | see below | schedule and clock |

Service names, with `xxxx` = the last 4 hex digits of the WiFi MAC address:

| key | default | shown in |
|---|---|---|
| `host_name` | `retro-radio-xxxx` | network: `http://retro-radio-xxxx.local`, router, Home Assistant |
| `bt_name` | `retro-radio-xxxx` | Bluetooth list on the phone |
| `airplay_name` | `retro-radio-xxxx` | AirPlay |
| `cspot_config` | `{"deviceName":"retro-radio-xxxx","bitrate":160}` | Spotify device list |
| `ap_ssid` | `retro-radio-xxxx` | setup hotspot |

All names use hyphens: underscores are not allowed in network host names, and
`.local` names and DHCP would fail with them.

Not built in: WiFi and `spotify_client_id` / `spotify_client_secret`.

Optional radio settings, all strings:

| key | default | meaning |
|---|---|---|
| `radio_stations` | built-in KINK, NPO Radio 2, Tukker FM | `Name\|http://url\|fmt;Name\|http://url\|fmt` (fmt `m`/`a`/`o`/`?`) |
| `radio_prebuffer` | `128` | KB buffered before playback starts (16–255) |
| `radio_out_thresh` | `10` | extra decoded audio before output starts, in 1/10 s |
| `radio_autoplay` | `y` | start the last station on power-up |
| `radio_vol_step` | `4` | volume change per detent (0–100 scale) |
| `radio_knob` | `volume` | `volume`: turn = volume, press = play/stop, double press = next station. `tune`: turn = station |
| `radio_dblclick` | `400` | double-press window in ms (150–1000) |
| `radio_http_port` | `8080` | port of the control page, `0` disables it |
| `radio_custom` | *(empty)* | the own stream from the web page, `Name\|http://url`; the page writes it |
| `radio_enable` | `y` | `n` disables the add-on entirely |
| `radio_schedule` | *(empty)* | schedule rules, written by the settings page (format below) |
| `radio_reboot` | `y` | restart at 04:00 when nothing is playing |
| `radio_tz` | `CET-1CEST,M3.5.0,M10.5.0/3` | time zone (POSIX), Europe/Amsterdam |
| `radio_ntp` | `pool.ntp.org` | time server |
| `pollmx` | `60` | seconds between attempts to find a lost WiFi network at most (squeezelite's own default is 600; a stored 600 is moved to 60) |
| `bt_idle_drop` | `5` | minutes a Bluetooth phone may stay connected without playing before it is disconnected, `0` = never |
| `bt_reconnect_block` | `2` | minutes a disconnected phone may not reconnect by itself, `0` = no block |

The add-on writes `radio_station` and `radio_volume` itself, and only when the value
changed: the station 5 s after a change, the volume 30 s after the last change. So
turning the knob writes once, when you're done.

## Schedule and settings

Open `http://<radio>/settings`, or the *Schedule* link at the bottom of the radio page.
Everything runs on the radio; Home Assistant is not needed.

- **Device time.** Synchronised over NTP once the radio has internet. Until then the
  page says so, and the schedule and nightly restart wait.
- **Schedule.** Up to 8 rules. Each has weekday buttons, a start time, an optional
  stop time and a station ("Last played station" or a fixed one).
  - Without a stop time the radio keeps playing.
  - A stop time earlier than the start time means the next morning: 23:30–00:30 on
    Monday stops on Tuesday at 00:30.
  - A running Spotify, Bluetooth or AirPlay stream is never interrupted by a start.
  - A stop only stops the radio, not Spotify or Bluetooth.
  - The knob and the radio page keep working normally in between.
- **Restart at 04:00 when nothing is playing.** Checked by default. If something is
  playing it tries again every minute until 04:59, and it never restarts twice in one
  night. Pending settings are saved first. After this restart the radio comes back up
  stopped, even with `radio_autoplay` on. After a power cut or any other restart it starts
  playing as `radio_autoplay` says.
- **Advanced: time zone** in POSIX format. The default is Europe/Amsterdam with daylight
  saving time.

In the NVS editor `radio_schedule` looks like
`1111100,07:00,09:00,-1;0000011,09:30,,2`: one rule per `;`, with the days Monday to
Sunday as 1/0, then the start, the stop (empty = none) and the station (index in the
station list, `-1` = last played).

API: `GET /api/settings` and `POST /api/settings` (form body
`schedule=...&reboot=0|1&tz=...`).

## Controls

Default single-knob layout (`radio_knob = volume`):

| input | radio mode | while Spotify / BT / AirPlay owns the player |
|---|---|---|
| turn | volume | volume |
| single press | play / stop (reacts after the 400 ms double-press window) | playing: pause. Paused: back to the radio |
| double press | next station, wraps around, also starts playback when stopped | playing: pause. Paused: back to the radio |
| preset buttons 0–9 (`actrls_config`) | select station directly | – |

Turned all the way down, the radio stops by itself after 30 seconds instead of streaming
silence. Every start (knob, web page, schedule, Home Assistant) raises a volume below 4
to 4, so a press after that always gives sound. Both values can be changed at build time
with `-DMIN_START_VOLUME=…` and `-DZERO_VOLUME_STOP_MS=…`. Spotify and Bluetooth are not
affected: their volume is set on the phone.

## Switching between radio, Spotify and Bluetooth

| situation | what happens |
|---|---|
| radio plays, you start Spotify, Bluetooth or AirPlay on a phone | the radio stops, the phone takes over |
| Spotify, Bluetooth or AirPlay is **playing**, you press the knob | pause, as usual |
| Spotify, Bluetooth or AirPlay is **paused or stopped**, you press the knob | the last radio station starts; Spotify disconnects from the radio |
| you press "Play radio" or a station on the web page | the radio starts, even if a phone is playing |

The radio ignores knob presses for 1.5 s after taking over, so the release of that press,
or an accidental double press, doesn't stop it again.

### When WiFi drops

The network manager tries to reconnect by itself, now at least every minute (`pollmx`).
Some routers still leave the ESP32 hanging after a router restart or a channel change,
so the radio also keeps watch: if WiFi worked since the last start and has been gone for
5 minutes, the radio restarts. A radio that was playing starts playing again afterwards,
one that was stopped stays stopped. It does not restart while a phone plays over
Bluetooth, while someone is connected to its setup hotspot, or when it never had WiFi
since starting (for example at a new address, waiting to be set up).

### Bluetooth as a shared speaker

Only one phone can be connected over Bluetooth, and phones like to stay connected or
reconnect on their own. `patches/0006-bt-shared-speaker.patch` handles that:

- A phone that is connected but has not played for `bt_idle_drop` minutes (5) is
  disconnected, and the radio is visible to other phones again.
- When the knob takes the player back from a paused phone (press while paused), that phone
  is disconnected too, instead of only being paused.
- A phone that was disconnected this way can't reconnect by itself for
  `bt_reconnect_block` minutes (2), so a phone in a bag doesn't grab the speaker again
  straight away. Other phones can connect immediately.
- A phone that switches Bluetooth off frees the radio at once (that was already so).

For a speaker at home, set `bt_reconnect_block` to `0` if you switch back and forth a lot.

## Web page

Open `http://<device name>.local:8080` (for example `http://squeezelite-5426e1.local:8080`)
or `http://<ip>:8080` on a phone or laptop. It shows:

- the current station and its status;
- a play/stop button;
- a volume slider;
- a button for each station;
- an "Own stream" field where you can paste any http stream URL with a name. "Save &
  play" stores it and tunes in straight away. It then appears as the last station, also
  on the knob (double press), and survives reboots. "Remove" deletes it again.
  Above it is a station search: type a name and press Search or Enter, and tapping a
  result saves and plays it as the own stream. The search runs in the phone's browser
  against the free [radio-browser.info](https://www.radio-browser.info) directory, so
  it costs the radio nothing. It lists at most 10 stations, most popular first, and
  skips HLS streams and formats squeezelite can't play. If nothing turns up, fill in the
  name and URL below it yourself.

It refreshes every 2 seconds, so knob changes show up there too. Volume changes are
saved just like with the knob.

While Spotify or Bluetooth is playing, the page says so; that volume is controlled on
the phone. The page runs as its own small web server, so the squeezelite-esp32 setup UI
and Spotify on port 80 are unaffected.

For automation there is a simple API:

```
GET  /api/status      (also returns id and name)
POST /api/cmd?action=play|stop|toggle|next|prev
POST /api/cmd?action=station&value=1
POST /api/cmd?action=volume&value=45
POST /api/custom      (form body: name=...&url=..., empty url removes it)
```

The own stream goes through the same redirect handling and reconnect logic as the
built-in stations. Its format is detected from the server's Content-Type, so MP3 and AAC
both work.

## About buffering

A live stream arrives in real time, so the only protection against WiFi hiccups is
the audio buffered before playback starts, plus the server's initial burst. The
128 KB default gives about 5 s of protection at 192 kbps and about 8 s at 128 kbps.
Raising `radio_prebuffer` adds protection but makes station switching slower by
the same amount.

## Limitations

- **HTTP only.** squeezelite-esp32 is built without TLS. `https://` station URLs
  are retried as `http://` on port 80, which works for Streamtheworld and NPO Icecast.
- **No ICY metadata.** The add-on requests streams without metadata, so there are
  no track titles, but also no risk of corrupting the audio.
- **Tuning knob in Spotify mode.** While Spotify or Bluetooth plays, the tuning
  knob acts as a volume knob. That is upstream behaviour.

## Building on Windows

The least painful route is Docker Desktop with the WSL2 backend, using the project's
own build image. That image contains exactly the ESP-IDF 4.3.5 toolchain the
project needs, so nothing has to be installed natively.

1. Install Docker Desktop (it enables WSL2), and a WSL distro such as Ubuntu from the
   Microsoft Store.
2. In the Ubuntu shell, clone into the Linux filesystem (`~/`), not `/mnt/c`. Builds
   on `/mnt/c` are many times slower and can hit line-ending problems.
   ```sh
   cd ~
   git clone --recursive -b master-v4.3 https://github.com/sle118/squeezelite-esp32.git
   cd squeezelite-esp32
   cp -r /mnt/c/Users/<you>/Downloads/squeezelite-radio-addon/components/radio components/
   git apply /mnt/c/Users/<you>/Downloads/squeezelite-radio-addon/patches/0001-squeezelite-radio-hooks.patch
   docker run --rm -it -v $PWD:/project -w /project sle118/squeezelite-esp32-idfv435 \
     bash -c "cp build-scripts/I2S-4MFlash-sdkconfig.defaults sdkconfig && \
              idf.py build -DDEPTH=16 -DBUILD_NUMBER=500-16"
   ```
   The first run pulls the image, a few GB. After that a rebuild takes a few minutes.
3. Flash without USB passthrough into WSL. Getting a COM port into WSL needs
   `usbipd`; you can avoid that entirely:
   - First flash the official I2S-4MFlash release with the squeezelite-esp32 web
     installer in Chrome/Edge. That puts the bootloader, partitions and recovery in
     place.
   - Configure WiFi and the NVS keys above.
   - Upload your own `build/squeezelite.bin` through the web UI's firmware update. It
     is reachable from Windows at `\\wsl$\Ubuntu\home\<you>\squeezelite-esp32\build`.
     After the first time, every update is just a new upload over WiFi.

A native Windows ESP-IDF install also works, but getting an old v4.3 toolchain with
matching Python packages running is where most of the time goes. Docker skips that.

## Firmware updates from your own GitHub releases

The setup UI (port 8080 → Firmware) has a "Check for updates" button that lists GitHub
releases. Set `RADIO_RELEASE_REPO` in `components/radio/radio_defaults.h` to your repo,
for example `"bram/squeezelite-esp32-radio"`, and the firmware registers the NVS key
`rel_api` so the button lists your releases instead of squeezelite-esp32's. Boards that
already run older firmware get the key on their first boot with the new build. You can also
set `rel_api` by hand in the NVS editor:
`https://api.github.com/repos/<user>/squeezelite-esp32-radio/releases`.

`scripts/publish-release.sh <version>` publishes a build with the GitHub CLI (`gh`):
- release title `retro-radio-<version>-16#v4.3.5#ESP32#main` (the UI splits it on `#`);
- `retro-radio-<version>.bin`, the OTA image (the UI uses the release's `.bin` asset);
- `retro-radio-<version>-full-flash.zip`, all images plus the esptool command for USB.

The repo must be public: the browser and the radio fetch releases without logging in.
Selecting a release in the list and pressing Flash updates the main firmware only; the
recovery partition is never written by an update.

## Building on GitHub

`.github/workflows/build.yml` builds the firmware on GitHub with the same Docker image:
it takes squeezelite-esp32 at the commit in `UPSTREAM_REF`, adds `components/radio`,
applies the patches and builds. It also sets `RADIO_RELEASE_REPO` to the repository
itself, so you don't have to edit `radio_defaults.h`.

- **Every push to `main`** (and "Run workflow" on the Actions tab): a build you can
  download from that run under Artifacts.
The version you give a build (or `0.0.<run number>` for an ordinary push) is the firmware
version: it is shown at the bottom of the radio page, in the footer of the setup page
(`fw: …`), and as the software version of the device in Home Assistant.

- **A release, from the website:** Actions → Build firmware → Run workflow, fill in a
  version such as `1.0.3` (and notes if you like) and press Run workflow. It builds and
  publishes the release for "Check for updates". Leave the version empty to only build.
- **A release, from git:** push a tag, `git tag v1.0.3 && git push origin v1.0.3`.
  A release drafted by hand on github.com (Releases → Draft a new release, new tag `v…`)
  works too: the build attaches the images to it and corrects the title.

A build takes roughly 10–15 minutes. When you move `UPSTREAM_REF` to a newer
squeezelite-esp32 commit, the patches must still apply; the run stops with an error if
one doesn't.

## Home Assistant

The radio announces itself over mDNS as `_retroradio._tcp` (TXT records `id` = WiFi
MAC, `name` = `host_name`, `api`). The custom integration in `ha-retro-radio/` uses
that: Home Assistant discovers the radio by itself and follows IP changes. See
`ha-retro-radio/README.md`.

`homeassistant/retro_radio.yaml` is the older YAML package with a fixed IP address,
for setups where mDNS does not reach Home Assistant.

## Logs

Connect to the serial console or telnet and look for the `radio` tag:

```
radio: hop 0: http://playerservices.streamtheworld.com:80/api/livestream-redirect/KINK.mp3 -> 302
radio: hop 1: http://2xxxx.live.streamtheworld.com:80/KINK.mp3 -> 200
radio: streaming KINK from x.x.x.x:80 (m), prebuffer 128 KB
radio: playing KINK (3.1 s after request)
radio: KINK: stream buf 310/500 KB, output buf 170/2000 KB, 5120 KB received   (every 30 s)
```
