# UDP Oximetry

Feed SpO2 and heart rate from external sources over UDP. This allows
integrating oximeters that AirCANnect doesn't support natively - write a small
script or app that reads your device and sends readings over the network.

## Packet format

7-byte UDP packet:

```text
[0x55] [0xAB] [flags] [spo2_lo] [spo2_hi] [hr_lo] [hr_hi]
```

| Byte | Value |
|------|-------|
| 0-1 | Magic: `0x55 0xAB` |
| 2 | Flags: `0x00` |
| 3-4 | SpO2 as 16-bit little-endian SFLOAT (e.g. 95 = `0x5F 0x00`) |
| 5-6 | Heart rate as 16-bit little-endian SFLOAT (e.g. 72 = `0x48 0x00`) |

To signal no finger / invalid reading, send `0xFF 0x07` for both fields.

The encoding is compatible with the Bluetooth PLX standard (SFLOAT), so SpO2
and pulse fields from a PLX measurement can be copied without conversion.

Packets with the wrong size or bad magic are silently dropped. Out-of-range
values count as no reading, the same as `0xFF 0x07`.

## Port

AirCANnect listens on UDP port `8025`. Change it with
[`oxi_udp`](configuration.md#oximetry).

## Source arbitration

Only one source feeds at a time.

UDP takes ownership on the first valid packet. A Bluetooth oximeter takes ownership
when it starts notifying. The other source is ignored until the active source
goes silent.
