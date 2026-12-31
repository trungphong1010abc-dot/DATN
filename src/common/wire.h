#pragma once

#include <Arduino.h>
#include <stdio.h>
#include <string.h>

namespace wire {
constexpr unsigned long baud = 115200;
constexpr size_t capacity = 240;

inline uint16_t crc(const char *text) {
    uint16_t value = 0xFFFF;
    while (*text) {
        value ^= static_cast<uint16_t>(static_cast<uint8_t>(*text++)) << 8;
        for (unsigned bit = 0; bit < 8; ++bit) {
            value = (value & 0x8000) ? (value << 1) ^ 0x1021 : value << 1;
        }
    }
    return value;
}

class Line {
public:
    char text[capacity] = {};

    bool push(char c) {
        if (c == '\r') return false;
        if (c == '\n') {
            text[length] = '\0';
            const bool complete = length > 0 && !overflow;
            length = 0;
            overflow = false;
            return complete;
        }
        if (length < sizeof(text) - 1) text[length++] = c;
        else overflow = true;
        return false;
    }

    bool check() {
        char *separator = strrchr(text, '*');
        if (!separator || strlen(separator + 1) != 4) return false;
        uint16_t received = 0;
        for (const char *p = separator + 1; *p; ++p) {
            const char c = *p;
            if (c >= '0' && c <= '9') received = (received << 4) | (c - '0');
            else if (c >= 'A' && c <= 'F') received = (received << 4) | (c - 'A' + 10);
            else return false;
        }
        *separator = '\0';
        return crc(text) == received;
    }

private:
    size_t length = 0;
    bool overflow = false;
};

inline void send(HardwareSerial &serial, uint32_t direction, const char *payload) {
    char suffix[8];
    snprintf(suffix, sizeof(suffix), "*%04X\n", static_cast<unsigned>(crc(payload)));
    digitalWrite(direction, HIGH);
    delayMicroseconds(2);
    serial.print(payload);
    serial.print(suffix);
    serial.flush();
    digitalWrite(direction, LOW);
}

constexpr char csvHeader[] =
    "seq,node_ms,level,current_high,light_high,iraw_mA,irms_mA,"
    "pa0_min,pa0_max,pa1_min,pa1_max,pa1_base_mV,delta_mV,pa1_last,"
    "clip_mask,gain_permille,current_limit_mA,light_limit_mV,vref_mV,bias_mV";
} // namespace wire
