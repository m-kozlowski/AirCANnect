<!-- pages:home:start -->
# AirCANnect

ESP32 bridge for ResMed AirSense 11 / AirCurve 11 / AirMini CPAP.
Gets every night's therapy and oximetry data into OSCAR and SleepHQ
automatically.

Using an AirSense 10? See [AirBridge](https://github.com/m-kozlowski/airbridge).

![AirCANnect dashboard](docs/screenshots/aircannect-dashboard.png)
<!-- pages:home:end -->

<!-- pages:home:start -->
## Two ways to connect

- **Bluetooth, no wiring** - AirSense 11 and AirCurve 11 pair over Bluetooth. On a
  board with a built-in microSD slot, install the firmware over USB and pair in
  the setup wizard.
- **CAN** - an ESP32-S3 board with a CAN transceiver, wired in-line with the
  power cable. Required for AirMini and for Patched Bootloader firmware tools.
  Keep the AirMini app closed while AirCANnect is recording.

See [hardware](docs/hardware.md) for supported boards.

## What it does

- **Web UI**
  - live pressure, flow, leak, and SpO2 charts
  - night reports with event flags, zoom, and per-session statistics
  - summaries and trends over a chosen period of nights
  - read and change all therapy settings
  - back up and restore therapy settings and AirCANnect configuration on SD
- **Recording and sync**
  - record therapy and oximetry to ResMed-style EDF files on SD card
  - automatically copy each night to a shared folder (SMB) on your PC, Mac, or
    NAS, ready to import into OSCAR
  - automatically upload each night to SleepHQ
  - browse and download the recorded files in the Web UI
- **Oximetry**
  - Bluetooth oximeters: O2Ring, O2Ring-S, SHQO2Pro, Checkme O2, Checkme O2 Max,
    Nonin 3150, POD-1W, S5W, ACCARE WS20A, standard PLX/HR sensors
  - other sources over [UDP](docs/udp_oximetry.md)
  - SpO2 and pulse reach OSCAR, SleepHQ, and night reports together with the
    therapy data, time-synchronized
  - download overnight recordings from O2Ring and Checkme O2 family oximeters,
    with their timestamps corrected to match the therapy data
- **Local display and controls**
  - optional status and therapy display with motion wake and automatic rotation
  - assign device actions to local buttons and button combinations
- **Scheduled actions**
  - run device actions at set times or intervals, e.g. humidifier warm-up
- **Alerts**
  - configurable high-leak warnings, with sound on boards with a speaker
- **Time sync**
  - recordings use NTP-corrected time even when the AirSense clock drifts
  - optional: set the AirSense clock from NTP while therapy is idle
- **Raw TCP bridge**
  - control the AirSense over Wi-Fi with [airbreak-plus](https://github.com/m-kozlowski/airbreak-plus) tools
- **Multi-profile Wi-Fi**
  - remember up to four networks and roam between access points, falling back to its own access point
- **WireGuard VPN**
  - reach a home SMB share and SleepHQ while travelling, connecting
    automatically away from home Wi-Fi
- **ResMed OTA**
  - install AirSense 11 / AirCurve 11 / AirMini firmware from the Web UI or CLI,
    from raw or `.abc` images
  - with a patched bootloader over CAN: dump the installed firmware and read
    the OTA key

## First setup

1. Choose a board in [hardware](docs/hardware.md). For CAN, wire it as shown there.
2. Open the [AirCANnect USB installer](https://aircannect.empeka.pl/install/),
   select your board profile, and install the firmware.
3. Join the `aircannect_XXXXXX` Wi-Fi network (password `aircannect`), open
   `http://192.168.4.1/`, log in as `admin` / `aircannect`, and follow the
   setup wizard.

See the [quickstart](docs/quickstart.md) for manual installation, SD provisioning, and Bluetooth pairing.
<!-- pages:home:end -->

## Related tools

[airbreak-plus](https://github.com/m-kozlowski/airbreak-plus/tree/master/python/)
provides Python tools that can connect to the AirSense through AirCANnect:

- `python/as11_config.py -d tcp:aircannect get _PNA` - read settings, call RPC
  methods, and follow streams or events.
- `python/as11_flash.py flash -d tcp:aircannect -f resmed-firmware.bin` - upload
  ResMed firmware through AirCANnect.

Both tools also support direct CAN and Bluetooth connections without AirCANnect.

## Documentation

- [Quickstart](docs/quickstart.md)
- [Hardware and wiring](docs/hardware.md)
- [Configuration keys](docs/configuration.md)
- [ResMed firmware installation](docs/resmed_ota.md)
- [UDP oximetry input](docs/udp_oximetry.md)

## Screenshots

| Live charts | EDF |
|---|---|
| ![Live](docs/screenshots/charts.png) | ![EDF](docs/screenshots/edf_tab.png) |

| Reports | Oximetry |
|---|---|
| ![Reports](docs/screenshots/report_charts.png) | ![Oximetry](docs/screenshots/oximetry.png) |

| Clinical settings | ResMed OTA |
|---|---|
| ![Clinical](docs/screenshots/clinical.png) | ![OTA](docs/screenshots/ota.png) |

## License

AGPL v3. See [LICENSE](LICENSE).
