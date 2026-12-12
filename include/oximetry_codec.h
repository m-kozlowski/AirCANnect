#pragma once

#include <stddef.h>
#include <stdint.h>

namespace aircannect {

static constexpr uint16_t PLX_SFLOAT_NAN = 0x07ff;
static constexpr uint16_t PLX_SFLOAT_NRES = 0x0800;
static constexpr uint16_t PLX_SFLOAT_POS_INF = 0x07fe;
static constexpr uint16_t PLX_SFLOAT_NEG_INF = 0x0802;
static constexpr uint16_t PLX_SFLOAT_RESERVED = 0x0801;

struct NoninDf19Reading {
    uint8_t spo2 = 0;
    uint16_t pulse_bpm = 0;
    float pi_percent = -1;
    bool valid = false;
    bool has_oxygen() const { return spo2 <= 100; }
    bool has_pulse() const { return pulse_bpm <= 321; }
};

constexpr float decode_viatom_pi(uint8_t raw) {
    return raw == 0xff ? -1.0f : raw / 10.0f;
}

uint16_t encode_sfloat_int_value(int16_t value);
int16_t decode_sfloat_int_value(uint16_t raw, bool &valid, int16_t maximum = 300);
float decode_plx_pi(const uint8_t *packet, size_t size, bool spot_check);
bool decode_nonin_df19(const uint8_t *packet,
                       size_t len,
                       NoninDf19Reading &reading);
uint8_t crc8_ccitt(const uint8_t *data,
                   size_t len,
                   uint8_t crc = 0x00);

}  // namespace aircannect
