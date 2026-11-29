#include <Arduino.h>
#include <ESP8266WiFi.h>
#include "sws.h"

namespace {

// Requests: A5 5A, opcode, little-endian uint32, uint16, CRC16.
// Responses: 5A A5, opcode, status, little-endian uint16 length, payload, CRC16.
constexpr uint8_t requestMagic[] = {0xa5, 0x5a};
constexpr uint8_t responseMagic[] = {0x5a, 0xa5};
constexpr uint8_t ping = 1;
constexpr uint8_t attach = 2;
constexpr uint8_t readFlash = 3;
constexpr uint8_t resetTarget = 4;
constexpr uint8_t lineTest = 5;
constexpr uint8_t ramTest = 6;
constexpr uint8_t panelTest = 7;
constexpr uint8_t whiteTest = 8;
constexpr uint8_t bulkRead = 9;
constexpr uint8_t traceLines = 10;
constexpr uint8_t authorizeWrite = 16;
constexpr uint8_t writeSector = 17;
constexpr uint32_t installKey = 0x34333742;
constexpr uint16_t bulkSize = 4 * sws::maxBlock;
uint8_t request[11];
uint8_t used;
uint32_t lastByteAt;
uint32_t lastRequestAt;
uint32_t capacity;
bool writing;

uint16_t crc16(const uint8_t *data, size_t size, uint16_t crc = 0xffff) {
    for (size_t i = 0; i < size; ++i) {
        crc ^= static_cast<uint16_t>(data[i]) << 8;
        for (uint8_t bit = 0; bit < 8; ++bit) {
            crc = (crc << 1) ^ ((crc & 0x8000) ? 0x1021 : 0);
        }
    }
    return crc;
}

uint16_t little16(const uint8_t *data) {
    return static_cast<uint16_t>(data[1]) << 8 | data[0];
}

void respond(uint8_t opcode, sws::Result status, const uint8_t *payload, uint16_t size) {
    const uint8_t header[] = {opcode, static_cast<uint8_t>(status),
                              static_cast<uint8_t>(size), static_cast<uint8_t>(size >> 8)};
    const uint16_t crc = crc16(payload, size, crc16(header, sizeof(header)));
    const uint8_t trailer[] = {static_cast<uint8_t>(crc), static_cast<uint8_t>(crc >> 8)};
    Serial.write(responseMagic, sizeof(responseMagic));
    Serial.write(header, sizeof(header));
    if (size) {
        Serial.write(payload, size);
    }
    Serial.write(trailer, sizeof(trailer));
}

void handleRequest() {
    const uint8_t opcode = request[2];
    const uint32_t argument = little16(request + 3) |
                              static_cast<uint32_t>(little16(request + 5)) << 16;
    const uint16_t length = little16(request + 7);
    sws::Result result = sws::Result::BadRequest;
    uint8_t data[bulkSize] = {};
    uint16_t size = 0;
    if (opcode == ping) {
        const uint8_t version[] = {'E', 'S', 'W', 'S', 1, ESP.getCpuFreqMHz(), WiFi.getMode()};
        respond(opcode, sws::Result::Ok, version, sizeof(version));
        return;
    }
    if (WiFi.getMode() != WIFI_OFF) {
        respond(opcode, sws::Result::WifiOn, nullptr, 0);
        return;
    }
    switch (opcode) {
        case attach:
            capacity = 0;
            writing = false;
            result = sws::attach(argument & 0xff, (argument >> 8) & 0xff, (argument >> 16) & 0xff, data);
            size = 10;
            if (result == sws::Result::Ok) {
                capacity = 1UL << data[5];
            } else if (data[9] >= 3) {
                sws::resetTarget();
            }
            break;
        case readFlash:
        case bulkRead:
            if (!capacity) {
                result = sws::Result::NotActive;
            } else if (!length || length > (opcode == bulkRead ? bulkSize : sws::maxBlock) ||
                       argument >= capacity || length > capacity - argument) {
                result = sws::Result::BadRange;
            } else {
                result = sws::Result::Ok;
                for (uint16_t offset = 0; offset < length && result == sws::Result::Ok; offset += sws::maxBlock) {
                    result = sws::readFlash(argument + offset, min<uint16_t>(length - offset, sws::maxBlock), data + offset);
                }
                size = result == sws::Result::Ok ? length : 0;
            }
            break;
        case resetTarget:
            capacity = 0;
            writing = false;
            data[0] = sws::resetTarget();
            size = 1;
            result = (data[0] & 6) == 6 ? sws::Result::Ok : sws::Result::ResetLine;
            break;
        case lineTest:
            data[0] = sws::lineTest();
            size = 1;
            result = sws::Result::Ok;
            break;
        case traceLines: {
            if (capacity || length || argument) break;
            uint8_t samples[10];
            sws::traceLines(samples);
            memcpy(data, samples, sizeof(samples));
            size = sizeof(samples);
            result = sws::Result::Ok;
            break;
        }
        case ramTest:
            if (capacity != 0x80000) {
                result = sws::Result::NotActive;
                break;
            }
            result = sws::testRamExecution(data);
            capacity = 0;
            data[3] = sws::resetTarget();
            size = 4;
            if (result == sws::Result::Ok && (data[3] & 6) != 6) {
                result = sws::Result::ResetLine;
            }
            break;
        case panelTest:
        case whiteTest:
            if (capacity != 0x80000) {
                result = sws::Result::NotActive;
                break;
            }
            result = sws::testPanel(data, opcode == whiteTest);
            capacity = 0;
            data[9] = sws::resetTarget();
            size = 10;
            if (result == sws::Result::Ok && (data[9] & 6) != 6) {
                result = sws::Result::ResetLine;
            }
            break;
        case authorizeWrite:
            result = sws::Result::NotActive;
            if (capacity == 0x80000 && argument == installKey && length == 0) {
                result = sws::checkInstallTarget();
                writing = (result == sws::Result::Ok);
            }
            break;
        case writeSector: {
            // The header CRC protects the address and length. The trailing CRC covers the sector.
            static uint8_t payload[sws::sectorSize + 2];
            if (length != sws::sectorSize) break;
            const size_t count = Serial.readBytes(payload, sizeof(payload));
            if (count != sizeof(payload) || crc16(payload, sws::sectorSize) != little16(payload + sws::sectorSize)) break;
            if (!writing || capacity != 0x80000) {
                result = sws::Result::NotActive;
                break;
            }
            result = sws::writeAppSector(argument, payload);
            break;
        }
        default:
            break;
    }
    lastRequestAt = millis();
    respond(opcode, result, data, size);
}

}

void setup() {
    WiFi.persistent(false);
    WiFi.mode(WIFI_OFF);
    sws::init();
    Serial.begin(460800);
    Serial.setTimeout(800);
}

void loop() {
    if (used && millis() - lastByteAt > 100) {
        used = 0;
    }
    if (capacity && !writing && millis() - lastRequestAt > 6000) {
        capacity = 0;
        sws::resetTarget();
    }
    while (Serial.available()) {
        const uint8_t byte = Serial.read();
        lastByteAt = millis();
        if (used < 2 && byte != requestMagic[used]) {
            used = byte == requestMagic[0] ? 1 : 0;
            continue;
        }
        request[used++] = byte;
        if (used == sizeof(request)) {
            used = 0;
            if (little16(request + 9) == crc16(request + 2, 7)) {
                handleRequest();
            }
        }
    }
}
