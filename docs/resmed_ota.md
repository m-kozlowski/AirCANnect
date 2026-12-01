# ResMed Firmware Installation

AirCANnect can install compatible AirSense 11, AirCurve 11, and AirMini firmware
from the OTA tab or management console. This page covers the choices exposed by
AirCANnect. The container format and device protocol are documented in
[airbreak-plus](https://github.com/m-kozlowski/airbreak-plus/blob/master/docs/as11/ota_protocol.md).

Firmware installation can make the therapy device unbootable. Use an image
intended for the exact device family and firmware line, keep power stable, and
do not interrupt an active erase or programming operation. Bootloader and full
flash targets require particular care.

## Installation methods

| Method | AS11 connection | Requirement | Notes |
| --- | --- | --- | --- |
| Native RPC | CAN or BLE | Running stock or Airbreak application | The image is uploaded and verified by the running firmware before apply. |
| Patched Bootloader | CAN only | A bootloader with the Airbreak service extension | Faster direct flash access. It cannot operate through the AS11 BLE connection. |

Update preselects **Patched Bootloader** on CAN when the connected AirSense
lists `fgbl-service` in `AirbreakInfo.patches.ok`. Otherwise the default is
**Native RPC**. You can change the selection; this does not start an install.

AirMini supports Native RPC over CAN only. Patched Bootloader and
**Dump firmware** are not available for AirMini.

### Stock firmware, Airbreak, and the OTA key

Native RPC uses the selected CAN or BLE application connection for upload and
verification. Applying the verified image depends on the connection:

| Method | Stock firmware availability | OTA key |
| --- | --- | --- |
| `ApplyUpgrade` | CAN only | Not required |
| `ApplyAuthenticatedUpgrade` | CAN and BLE | Required |

Before uploading to the device, AirCANnect probes `ApplyUpgrade` without an
image hash. If unavailable, it probes `ApplyAuthenticatedUpgrade` and checks
that an OTA key is configured. Airbreak can also make `ApplyUpgrade` available
over BLE, allowing installation without an OTA key. After upload and
verification, AirCANnect invokes only the selected apply method. An apply
timeout does not cause another installation attempt.

The OTA key is a device-specific 32-byte secret stored as 64 hexadecimal
characters in `as11_ota_key`. See
[Retrieving the local OTA key](https://github.com/m-kozlowski/airbreak-plus/blob/master/docs/as11/ota_protocol.md#retrieving-the-local-ota-key).

Without an available apply method or the required OTA key, managed Native RPC
installation stops before transferring the image to the device. The probe
checks permissions and key format, not whether the key belongs to this device;
authentication is verified by the device when applying the image.

## Firmware targets

The default target is **CONF + APPL**, which updates the model definition and
main application together.

| UI name | Code | Contents |
| --- | --- | --- |
| CONF + APPL | `APCX` | Model definition and main application. Default. |
| APPL | `APPL` | Main application only. |
| CONF | `CONF` | Device model definition and available feature set. |
| Bootloader | `FGBL` | Bootloader and lower updater region. A bad image can prevent normal boot and recovery. |
| Full flash | `FGCB` | Bootloader, model definition, and application. Highest-risk target. |


## Firmware repository

The repository stores reusable images under:

```text
/aircannect/resmed-firmware
```

Use **Add** to upload raw `.bin`/`.img` images or ready `.abc` containers. The
repository recognizes supported image layouts and makes entries available for
installation. Clicking an entry downloads it; rename and delete actions manage
the stored file. Recognized bootloader-only images are moved into
`bootloaders/<bootloader-version>/`: stock bootloaders become `stock.bin`, and
bootloaders with the Airbreak service extension become `patched.bin` for
service-mode recovery. Stock identification uses the boot ID and a known CRC16;
unrecognized images stay at their uploaded path. Uploading a raw 2 MiB Air11
full image also extracts its recognized bootloader into that directory while
keeping the full image unchanged. If the matching `stock.bin` or `patched.bin`
already exists, it is left unchanged. To replace it, upload the bootloader-only
image.

The **Install another image** control uploads and installs one file without
requiring it to be added to the repository first.

## Dumping current firmware

**Dump firmware** reads the complete internal firmware through Patched
Bootloader service mode and saves it in the repository. This requires physical
CAN and a compatible patched bootloader. The resulting name has the form:

```text
dump-<family>-<firmware-version>_vid<NN>.bin
```

If service mode is unavailable, AirCANnect can offer to install a matching
patched bootloader through Native RPC and retry. Recovery bootloaders are kept
under `bootloaders/<bootloader-version>/patched.bin`; the directory is selected
from the bootloader identifier, not from the main application version. This
fallback is performed only after explicit confirmation.

The service protocol itself is documented in
[airbreak-plus](https://github.com/m-kozlowski/airbreak-plus/blob/master/docs/as11/bootloader_service_protocol.md).

## Reading the OTA key

**Read OTA key** in the **Patched Bootloader** section reads the connected
Air11's key over CAN and restarts the device. It requires a compatible patched
bootloader, with the same confirmed installation fallback as **Dump firmware**.

The result dialog shows the key and lets you copy it or save it as
`as11_ota_key`. Reading alone does not change the configuration. Saving replaces
an existing key; closing the dialog leaves it unchanged.

## Typical installation

1. Stop therapy and keep the device on stable power.
2. Select **Native RPC** unless a patched bootloader is already installed.
3. Leave **CONF + APPL** selected for a normal firmware update.
4. Choose an image from the repository or upload another image.
5. Confirm the selected target and wait for verification, programming, and
   reboot to finish.

The management console exposes the same operations. Run `help resmed-ota` for
the current command forms and target names.
