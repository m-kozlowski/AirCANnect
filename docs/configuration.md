# Configuration Reference

Persistent AirCANnect configuration keys.

Boolean values accept `on`/`off`, `yes`/`no`, `true`/`false`, `1`/`0`, and
`enabled`/`disabled`.

## Device

| Key | Values | Default | Description |
| --- | --- | --- | --- |
| `onboard` | boolean | `off` on a fresh device | Mark the first-run wizard complete. Set it off or open `/wizard` to run setup again. |
| `host` | Hostname, 1-63 alnum/hyphen chars, not starting or ending with hyphen | `aircannect` | Device hostname and SoftAP SSID prefix. |
| `ui_language` | `auto`, or a language tag | `auto` | WebUI language. Auto follows each browser's preferences; an explicit language applies to all browsers. Independent of the ResMed language. The Config tab and `config help ui_language` list the available languages. |
| `edf_cap` | boolean | on when the build has SD storage | Enable ResMed-style EDF capture on SD card. |

## AS11 Connection

| Key | Values | Default | Description |
| --- | --- | --- | --- |
| `as11_transport` | `can`, `ble` (as supported by the board) | CAN when present, otherwise Bluetooth | Connection to the ResMed device. Selection is explicit; there is no automatic failover. |
| `as11_ble_addr` | Bluetooth address, or empty | empty | AS11 address learned during Bluetooth pairing. |
| `as11_ble_id` | ASCII string, max 64 chars, or empty | empty | Client ID issued during Bluetooth pairing. |
| `as11_ble_key` | 64 hexadecimal characters, or empty | empty | Secret master key issued during Bluetooth pairing. |
| `as11_ota_key` | 64 hexadecimal characters, or empty | empty | Device-specific OTA authentication key. |
| `psu_90w` | boolean, CAN builds only | `off` | Emulate 90 W AC power-supply identification over CAN. |

## Wi-Fi Profiles

| Key | Values | Default | Description |
| --- | --- | --- | --- |
| `ssid_0` ... `ssid_3` | SSID string, or empty | empty | Wi-Fi profile SSID slots 0 through 3. Provisioned SSID slots replace the stored profile list; `ssid_0=` with no other SSIDs clears Wi-Fi profiles. |
| `pass_0` ... `pass_3` | Password string, or empty | empty | Wi-Fi profile password slots 0 through 3. Empty or missing password marks that profile open. |

## Wi-Fi Behavior

| Key | Values | Default | Description |
| --- | --- | --- | --- |
| `wifi_ctry` | `01`, or two-letter ISO country code | `01` | Wi-Fi regulatory country. `01` is the worldwide-safe setting. |
| `softap_mode` | `auto`, `forced` | `auto` | `auto` uses SoftAP as fallback/recovery. `forced` keeps SoftAP running alongside STA. |

AirCANnect roams automatically when more than one profile is stored.

## Network Services

| Key | Values | Default | Description |
| --- | --- | --- | --- |
| `tcp_en` | boolean | `on` | Enable the raw AS11 TCP bridge. |
| `tcp_port` | TCP port `1` to `65535` | `39011` | Raw AS11 TCP bridge port. |
| `telnet_en` | boolean | `on` | Enable the telnet management console. |
| `telnet_port` | TCP port `1` to `65535` | `23` | Telnet management console port. |

## Access

Empty `http_user` and `http_pass` mean open access for HTTP and telnet.

| Key | Values | Default | Description |
| --- | --- | --- | --- |
| `http_user` | ASCII string, max 64 chars, or empty | `admin` | Web UI/API username. |
| `http_pass` | ASCII string, max 64 chars, or empty | `aircannect` | Web UI/API password. |
| `auth_wl` | Empty, `*`, IPv4 addresses, CIDR ranges, or IPv4 start-end ranges separated by commas | empty | IP/range whitelist that bypasses HTTP and telnet auth. |

## Updates

| Key | Values | Default | Description |
| --- | --- | --- | --- |
| `update_url` | HTTP(S) URL, or empty | [Stable manifest](https://aircannect.empeka.pl/ota/aircannect-release.json) | Release manifest checked for compatible AirCANnect firmware. Empty disables update checks. |

AirCANnect checks shortly after connecting to the network and then every six
hours, while the device is idle. Choose **Update channel** on the Update page
to switch between stable and development builds. For provisioning, set
`update_url` to `https://aircannect.empeka.pl/ota/dev/aircannect-release.json`.
Switch back to the stable channel to receive the next newer stable version.

## Time

| Key | Values | Default | Description |
| --- | --- | --- | --- |
| `tz` | POSIX timezone string, max 64 chars | `UTC` | Local timezone used for UI/CLI display. |
| `resmed_time` | boolean | `off` | When NTP is synced and therapy is idle, push ESP time to the ResMed device. |

## Buttons

Button bindings are available on builds with local buttons. The Web UI shows
every physical button plus default or user-added button combinations.
`config keybindings` shows their defaults, overrides, and effective actions;
individual overrides can be changed with
`config keybindings BUTTON[+BUTTON] GESTURE ACTION`.

| Key | Values | Default | Description |
| --- | --- | --- | --- |
| `keybindings` | Hardware-specific binding set | Hardware profile | Assign local button gestures to available actions. Missing overrides retain the hardware defaults. |

## Scheduled Actions

| Key | Values | Default | Description |
| --- | --- | --- | --- |
| `schedule_1` ... `schedule_4` | `STATE HH:MM DAYS ACTION`, `STATE every DURATION ACTION`, or empty | empty | One rule per slot. `on` enables the rule; `off` keeps it disabled. Any button action can be scheduled. |

Times use the local timezone (`tz`). Use `*` for every day or a comma-separated
list of days or ranges, e.g. `on 22:30 mon-fri warmup_start`. Missed times
are skipped; a repeated hour does not run the same rule twice.

Intervals use whole positive seconds (`s`), minutes (`m`), or hours (`h`),
e.g. `on every 15s display_next_page`. The first interval starts at boot or
when the rule is enabled or changed. No clock synchronization is required.

## Display

These keys are available on builds with a local display.

| Key | Values | Default | Description |
| --- | --- | --- | --- |
| `display_orient` | `default`, `0`, `90`, `180`, `270` | `default` | Initial and fixed display orientation. |
| `display_autorot` | boolean | on when a motion sensor is present | Rotate the display with the device. Motion wake remains available when this is off. |
| `display_timeout` | seconds `0` to `65535` | `0` | Backlight inactivity timeout; `0` disables automatic blanking. Local button gestures and detected movement restart the timer. |

## Oximetry

| Key | Values | Default | Description |
| --- | --- | --- | --- |
| `oxi_en` | boolean | `on` | Enable oximetry input and recording. |
| `oxi_udp` | UDP port `1` to `65535` | `8025` | UDP source port for [AirBridge-compatible packets](udp_oximetry.md). |
| `oxi_adv` | `auto`, `manual` | `auto` | `auto` advertises to AirSense while a source is available. `manual` uses explicit `oxi advertise start` / `stop`. |

Known Bluetooth oximeters are stored separately and managed from the Web UI or
`oxi sensor` console commands, not from `config.txt`.

## Alerts

| Key | Values | Default | Description |
| --- | --- | --- | --- |
| `alert_leak_en` | boolean | `off` | Alert when leak remains above the configured threshold during therapy. |
| `alert_leak_lpm` | `1` to `120` L/min | `24` | High leak threshold. |
| `alert_leak_sec` | `0` to `3600` seconds | `30` | Time above the high leak threshold before the alert is raised. |
| `alert_sound_en` | boolean | `on` | Play active alerts through the local speaker. Available only on builds with audio output. |
| `alert_sound_vol` | `0` to `100` percent | `88` | Local speaker volume for audible alerts. Available only on builds with audio output. |

## SMB Sync

| Key | Values | Default | Description |
| --- | --- | --- | --- |
| `smb_ep` | `//host/share/path` | empty | Destination SMB share/path. |
| `smb_user` | SMB username | empty | SMB username. |
| `smb_pass` | SMB password | empty | SMB password. |

## VPN (WireGuard)

| Key | Values | Default | Description |
| --- | --- | --- | --- |
| `wg_mode` | `off`, `away`, `always` | `off` | `away` brings the tunnel up on any Wi-Fi network not listed in `wg_home`. |
| `wg_home` | Comma-separated SSIDs | empty | Home networks where `away` leaves the tunnel down. |
| `wg_addr` | IPv4 address, optional `/32` | empty | `[Interface] Address`. |
| `wg_key` | 44-character base64 key | empty | `[Interface] PrivateKey`. |
| `wg_peer` | 44-character base64 key | empty | `[Peer] PublicKey`. |
| `wg_psk` | 44-character base64 key, or empty | empty | `[Peer] PresharedKey`. |
| `wg_ep` | `host[:port]` | empty | `[Peer] Endpoint`. The port defaults to `51820`. |
| `wg_ka` | `0` to `65535` seconds | `25` | Persistent keepalive. `0` disables it. |
| `wg_allowed` | Up to 7 comma-separated IPv4 CIDRs | `0.0.0.0/0` | `[Peer] AllowedIPs`: destinations routed through the tunnel and source addresses accepted from the peer. |
| `wg_dns` | IPv4 address, or empty | empty | `[Interface] DNS`, used while the peer is connected. Empty keeps the Wi-Fi network's DNS. |

The Web UI's VPN section can import a wg-quick `.conf` file. It fills these
fields in the browser for review. Only the first
IPv4 `DNS` server is kept; IPv6 addresses and routes, `MTU`, and hook commands
are ignored. The WiFi page's profile list can also mark a network as home.

The tunnel waits for NTP time before its first handshake. Once the peer
answers, destinations in `wg_allowed` use the tunnel; other destinations use
Wi-Fi. The local network stays reachable, even with `0.0.0.0/0`. If the peer stops answering, the device falls back
to the Wi-Fi gateway and retries with backoff.

## SleepHQ Sync

| Key | Values | Default | Description |
| --- | --- | --- | --- |
| `shq_id` | SleepHQ OAuth client ID | empty | OAuth client ID. |
| `shq_secret` | SleepHQ OAuth client secret | empty | OAuth client secret. |
| `shq_team` | Numeric SleepHQ team ID | empty | Optional team ID. |
| `shq_device` | Numeric SleepHQ device ID, or empty | empty | Optional SleepHQ device type override. |
| `shq_mask` | Numeric SleepHQ mask ID, or empty | empty | Default mask for new post-therapy imports only. |
| `shq_oxi` | Empty, `auto`, `udp`, or an oximeter source ID | `auto` | Oximetry to upload separately from CPAP. Empty disables it. |
| `shq_oxi_format` | `csv`, `bin` | `csv` | CSV uses corrected time. BIN keeps the oximeter's clock and statistics. In BIN mode, oximeters with recording downloads enabled send only BIN; other sources use CSV if no BIN is available. |

## Logging

| Key | Values | Default | Description |
| --- | --- | --- | --- |
| `syslog_en` | boolean | `off` | Enable UDP syslog forwarding. |
| `syslog_host` | Empty, or IPv4 address | empty | Syslog destination host. |
| `syslog_port` | UDP port `1` to `65535` | `514` | Syslog destination port. |
| `file_log_en` | boolean | on when the build has SD storage | Enable persistent SD-card log files when storage is available. |
| `log_general` | `ERROR`, `WARN`, `INFO`, `DEBUG` | `INFO` | General log category level. |
| `log_can` | `ERROR`, `WARN`, `INFO`, `DEBUG` | `INFO` | CAN log category level. |
| `log_ble` | `ERROR`, `WARN`, `INFO`, `DEBUG` | `INFO` | AS11 Bluetooth connection log category level. |
| `log_rpc` | `ERROR`, `WARN`, `INFO`, `DEBUG` | `INFO` | RPC log category level. |
| `log_tcp` | `ERROR`, `WARN`, `INFO`, `DEBUG` | `INFO` | TCP bridge log category level. |
| `log_cli` | `ERROR`, `WARN`, `INFO`, `DEBUG` | `INFO` | CLI log category level. |
| `log_wifi` | `ERROR`, `WARN`, `INFO`, `DEBUG` | `INFO` | Wi-Fi log category level. |
| `log_stream` | `ERROR`, `WARN`, `INFO`, `DEBUG` | `INFO` | Live stream log category level. |
| `log_ota` | `ERROR`, `WARN`, `INFO`, `DEBUG` | `INFO` | OTA log category level. |
| `log_oxi` | `ERROR`, `WARN`, `INFO`, `DEBUG` | `INFO` | Oximetry log category level. |
| `log_storage` | `ERROR`, `WARN`, `INFO`, `DEBUG` | `INFO` | Storage log category level. |
| `log_export` | `ERROR`, `WARN`, `INFO`, `DEBUG` | `INFO` | Export coordination, SMB, and SleepHQ log category level. |
| `log_report` | `ERROR`, `WARN`, `INFO`, `DEBUG` | `INFO` | Report log category level. |
| `log_edf` | `ERROR`, `WARN`, `INFO`, `DEBUG` | `INFO` | EDF capture/report log category level. |
| `log_config` | `ERROR`, `WARN`, `INFO`, `DEBUG` | `INFO` | Configuration log category level. |

In the management console, `log level LEVEL` sets every category and
`log level CATEGORY LEVEL` sets one.
