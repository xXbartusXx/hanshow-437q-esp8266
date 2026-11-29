#include "sws.h"

#include <Arduino.h>
#include <interrupts.h>

#include "panel_probe_payload.h"

namespace sws {
namespace {

constexpr uint8_t sendPin = 13;
constexpr uint8_t sensePin = 12;
constexpr uint8_t resetPin = 5;
constexpr uint32_t sendMask = 1U << sendPin;
constexpr uint32_t senseMask = 1U << sensePin;
constexpr uint32_t resetMask = 1U << resetPin;
constexpr uint32_t cyclesPerUs = F_CPU / 1000000U;
constexpr uint32_t baudRates[] = {921600, 460800, 1500000, 2000000};

constexpr uint32_t spiData = 0x0c;
constexpr uint32_t spiControl = 0x0d;
constexpr uint32_t swireDivider = 0xb2;
constexpr uint32_t swireFifo = 0xb3;
constexpr uint32_t stopCpu = 0x602;

uint32_t uartBitCycles;
uint8_t addressBytes;

inline __attribute__((always_inline)) uint32_t cycles() {
    uint32_t value;
    asm volatile("rsr %0, ccount" : "=a"(value));
    return value;
}

inline __attribute__((always_inline)) void waitUntil(uint32_t deadline) {
    while (static_cast<int32_t>(cycles() - deadline) < 0) {}
}

inline __attribute__((always_inline)) bool lineHigh() {
    return (GPI & senseMask) != 0;
}

// The reference PIO emits 8N1 symbols 0xfe and 0x80. In either case a
// complete SWS cell is ten UART bit periods, with two or eight low.
IRAM_ATTR void sendCell(bool one, uint32_t &next) {
    waitUntil(next);
    GPOC = sendMask;
    waitUntil(next + uartBitCycles * (one ? 8 : 2));
    GPOS = sendMask;
    next += uartBitCycles * 10;
}

IRAM_ATTR void sendWord(bool command, uint8_t data, uint32_t &next) {
    sendCell(command, next);
    for (uint8_t mask = 0x80; mask; mask >>= 1) {
        sendCell((data & mask) != 0, next);
    }
    sendCell(false, next);
}

IRAM_ATTR void sendEnd() {
    esp8266::InterruptLock lock;
    uint32_t next = cycles() + cyclesPerUs;
    sendWord(true, 0xff, next);
    waitUntil(next);
}

IRAM_ATTR void sendFrame(uint32_t address, bool read, const uint8_t *data, uint8_t size) {
    esp8266::InterruptLock lock;
    uint32_t next = cycles() + cyclesPerUs;
    sendWord(true, 0x5a, next);
    if (addressBytes == 3) {
        sendWord(false, address >> 16, next);
    }
    sendWord(false, address >> 8, next);
    sendWord(false, address, next);
    sendWord(false, read ? 0x80 : 0x00, next);
    for (uint8_t i = 0; i < size; ++i) {
        sendWord(false, data[i], next);
    }
    if (!read) {
        sendWord(true, 0xff, next);
    }
    waitUntil(next);
}

inline __attribute__((always_inline)) bool waitEdge(bool high, uint32_t &time) {
    const uint32_t deadline = cycles() + 80 * cyclesPerUs;
    while (lineHigh() != high) {
        if (static_cast<int32_t>(cycles() - deadline) >= 0) {
            return false;
        }
    }
    time = cycles();
    return true;
}

IRAM_ATTR __attribute__((noinline)) Result receiveByte(uint8_t &data) {
    esp8266::InterruptLock lock;
    if (!lineHigh()) {
        return Result::LineLow;
    }
    GPOC = sendMask;
    const uint32_t releasedAt = cycles() + 2 * uartBitCycles;
    waitUntil(releasedAt);
    const bool sawRequest = !lineHigh();
    GPOS = sendMask;
    if (!sawRequest) {
        return Result::RequestNotSeen;
    }
    uint32_t falling, rising;
    if (!waitEdge(true, rising)) {
        return Result::MissingRisingEdge;
    }
    if (!waitEdge(false, falling)) {
        return Result::NoReply;
    }

    uint8_t decoded = 0;
    uint32_t lastCell = 0;
    for (uint8_t i = 0; i < 8; ++i) {
        if (!waitEdge(true, rising)) {
            return Result::MissingRisingEdge;
        }
        uint32_t nextFalling;
        if (!waitEdge(false, nextFalling)) {
            return Result::MissingFallingEdge;
        }
        const uint32_t low = rising - falling;
        const uint32_t high = nextFalling - rising;
        decoded = (decoded << 1) | (low > high);
        lastCell = low + high;
        falling = nextFalling;
    }
    if (!waitEdge(true, rising)) {
        return Result::MissingRisingEdge;
    }
    const uint32_t stopLow = rising - falling;
    if (stopLow > lastCell / 2) {
        return Result::BadStop;
    }
    waitUntil(rising + stopLow * 5);
    if (!lineHigh()) {
        return Result::BadStop;
    }
    data = decoded;
    return Result::Ok;
}

void writeRegister(uint32_t address, uint8_t value) {
    sendFrame(address, false, &value, 1);
}

Result readRegister(uint32_t address, uint8_t *data, uint16_t size) {
    sendFrame(address, true, nullptr, 0);
    Result result = Result::Ok;
    for (uint16_t i = 0; i < size && result == Result::Ok; ++i) {
        result = receiveByte(data[i]);
    }
    sendEnd();
    return result;
}

Result spiRead(const uint8_t *command, uint8_t size, uint8_t *data, uint16_t length) {
    writeRegister(swireFifo, 0x80);
    writeRegister(spiControl, 0);
    sendFrame(spiData, false, command, size);
    Result result = Result::Ok;
    if (length) {
        writeRegister(spiControl, 0x0a);
        result = readRegister(spiData, data, length);
    }
    writeRegister(spiControl, 1);
    writeRegister(swireFifo, 0);
    return result;
}

Result confirmHalted825x() {
    uint8_t chip[3];
    Result result = readRegister(0x7d, chip, sizeof(chip));
    if (result != Result::Ok || chip[0] != 2 || chip[1] != 0x62 || chip[2] != 0x55) {
        return result == Result::Ok ? Result::BadChip : result;
    }
    uint8_t halted;
    result = readRegister(stopCpu, &halted, 1);
    return result == Result::Ok && halted != 5 ? Result::HaltMismatch : result;
}

Result loadRam(uint32_t origin, const uint8_t *code, uint16_t length) {
    constexpr uint8_t chunkBytes = 32;
    uint8_t readback[chunkBytes];
    for (uint16_t offset = 0; offset < length; offset += chunkBytes) {
        const uint8_t size = min<uint16_t>(length - offset, chunkBytes);
        sendFrame(origin + offset, false, code + offset, size);
        const Result result = readRegister(origin + offset, readback, size);
        if (result != Result::Ok || memcmp(readback, code + offset, size)) {
            return result == Result::Ok ? Result::BadRange : result;
        }
        yield();
    }
    return Result::Ok;
}

Result checkFactoryRecord() {
    constexpr uint8_t expectedGeometry[] = {0xb0, 0x00, 0xe0, 0x01, 0xb5, 0x01};
    uint8_t record[48];
    const Result result = readFlash(0x7e000, sizeof(record), record);
    if (result != Result::Ok) return result;
    if (record[0] != 0x6d || record[1] != 0xa8 || record[46] != 2 || record[47] != 0x2b ||
        memcmp(record + 0x12, expectedGeometry, sizeof(expectedGeometry))) return Result::BadChip;
    return Result::Ok;
}

Result readStatus(uint8_t &value) {
    const uint8_t command[] = {0x05, 0};
    return spiRead(command, sizeof(command), &value, 1);
}

Result readProtection(uint16_t &value) {
    const uint8_t highCommand[] = {0x35, 0};
    uint8_t low, high;
    Result result = readStatus(low);
    if (result != Result::Ok) return result;
    result = spiRead(highCommand, sizeof(highCommand), &high, 1);
    if (result == Result::Ok) value = low | (static_cast<uint16_t>(high) << 8);
    return result;
}

Result ready(uint32_t timeout) {
    const uint32_t started = millis();
    do {
        uint8_t status;
        const Result result = readStatus(status);
        if (result != Result::Ok || !(status & 1)) return result;
        delay(1);
    } while (millis() - started < timeout);
    return Result::FlashBusy;
}

Result programCommand(const uint8_t *command, uint8_t size, uint8_t before = 0, uint8_t after = 0) {
    const uint8_t enable[] = {0x06};
    spiRead(enable, sizeof(enable), nullptr, 0);
    uint8_t status;
    const Result result = readStatus(status);
    if (result != Result::Ok) return result;
    if (status != (before | 2)) return Result::FlashProtection;
    spiRead(command, size, nullptr, 0);
    const Result writeResult = ready(2000);
    if (writeResult != Result::Ok) return writeResult;
    const Result statusResult = readStatus(status);
    if (statusResult != Result::Ok) return statusResult;
    return status == after ? Result::Ok : Result::FlashProtection;
}

Result setProtection(uint16_t before, uint16_t after) {
    constexpr uint16_t original = 0x002c;
    constexpr uint16_t unprotected = original & ~0x407c;
    if (!((before == original && after == unprotected) ||
          (before == unprotected && after == original))) return Result::FlashProtection;
    const uint8_t command[] = {0x01, static_cast<uint8_t>(after), static_cast<uint8_t>(after >> 8)};
    const Result result = programCommand(command, sizeof(command), before, after);
    if (result != Result::Ok) return result;
    uint16_t actual;
    const Result readResult = readProtection(actual);
    if (readResult != Result::Ok) return readResult;
    return actual == after ? Result::Ok : Result::FlashProtection;
}

}

void init() {
    // Only low is ever latched on NRST. Output disable releases open drain.
    pinMode(resetPin, INPUT_PULLUP);
    GPOC = resetMask;
    pinMode(sensePin, INPUT_PULLUP);
    GPOS = sendMask;
    pinMode(sendPin, OUTPUT);
}

uint8_t lineTest() {
    const bool idle = lineHigh();
    GPOC = sendMask;
    delayMicroseconds(8);
    const bool low = !lineHigh();
    GPOS = sendMask;
    delayMicroseconds(8);
    return (idle ? 1 : 0) | (low ? 2 : 0) | (lineHigh() ? 4 : 0) |
           ((GPI & resetMask) ? 8 : 0);
}

void traceLines(uint8_t (&samples)[10]) {
    const auto readPins = []() -> uint8_t {
        const uint32_t levels = GPI;
        return ((levels & sendMask) ? 1 : 0) | ((levels & senseMask) ? 2 : 0) |
               ((levels & resetMask) ? 4 : 0);
    };
    samples[0] = readPins();
    GPOC = sendMask;
    delayMicroseconds(8);
    samples[1] = readPins();
    delayMicroseconds(92);
    samples[2] = readPins();
    GPOS = sendMask;
    delayMicroseconds(100);
    samples[3] = readPins();
    pinMode(sensePin, INPUT);
    delayMicroseconds(100);
    samples[4] = readPins();
    GPOC = sendMask;
    delayMicroseconds(100);
    samples[5] = readPins();
    GPOS = sendMask;
    pinMode(sensePin, INPUT_PULLUP);
    delayMicroseconds(100);
    samples[6] = readPins();
    pinMode(resetPin, OUTPUT_OPEN_DRAIN);
    delay(20);
    samples[7] = readPins();
    GPOC = sendMask;
    delayMicroseconds(100);
    samples[8] = readPins();
    GPOS = sendMask;
    pinMode(resetPin, INPUT_PULLUP);
    delay(300);
    samples[9] = readPins();
}

static uint8_t pulseReset(uint8_t *heldLines = nullptr) {
    const bool initiallyHigh = GPI & resetMask;
    pinMode(resetPin, OUTPUT_OPEN_DRAIN);
    delay(50);
    const bool fell = !(GPI & resetMask);
    if (heldLines) *heldLines = fell ? lineTest() : 0;
    pinMode(resetPin, INPUT_PULLUP);
    const uint32_t deadline = millis() + 300;
    while (!(GPI & resetMask) && static_cast<int32_t>(millis() - deadline) < 0) {
        delay(1);
    }
    return (initiallyHigh ? 1 : 0) | (fell ? 2 : 0) | ((GPI & resetMask) ? 4 : 0);
}

uint8_t resetTarget() {
    return pulseReset();
}

Result attach(uint8_t width, uint8_t baudIndex, uint8_t clockMHz, uint8_t *identity) {
    // identity: chip[3], JEDEC[3], status[2], divider, diagnostic stage.
    if ((width != 2 && width != 3) || baudIndex >= sizeof(baudRates) / sizeof(baudRates[0])) {
        return Result::BadRequest;
    }
    const uint32_t baud = baudRates[baudIndex];
    const uint32_t divider = (clockMHz * 2000000U + baud / 2) / baud;
    if (!divider || divider > 127) {
        return Result::BadRequest;
    }
    addressBytes = width;
    uartBitCycles = (F_CPU + baud / 2) / baud;
    identity[8] = divider;
    identity[9] = 1;
    uint8_t heldLines = 0;
    const bool idleLinesValid = (lineTest() & 7) == 7;
    identity[9] = 2;
    const uint8_t reset = pulseReset(idleLinesValid ? nullptr : &heldLines);
    if ((reset & 6) != 6) {
        identity[0] = reset;
        return Result::ResetLine;
    }
    if (!idleLinesValid && (heldLines & 7) != 7) {
        identity[9] = 1;
        return Result::LineLow;
    }
    writeRegister(0x6f, 0x20);
    const uint32_t started = millis();
    do {
        writeRegister(stopCpu, 0x05);
        yield();
    } while (millis() - started < 180);

    identity[9] = 3;
    sendEnd();
    writeRegister(stopCpu, 0x05);
    writeRegister(swireDivider, divider);
    uint8_t value;
    Result result = readRegister(swireDivider, &value, 1);
    if (result != Result::Ok) {
        return result;
    }
    if (value != divider) {
        identity[0] = value;
        return Result::DividerMismatch;
    }
    identity[9] = 4;
    result = readRegister(stopCpu, &value, 1);
    if (result != Result::Ok || value != 5) {
        return result == Result::Ok ? Result::HaltMismatch : result;
    }

    identity[9] = 5;
    result = readRegister(0x7d, identity, 3);
    if (result != Result::Ok) {
        return result;
    }
    uint8_t repeated[3];
    result = readRegister(0x7d, repeated, sizeof(repeated));
    if (result != Result::Ok) {
        return result;
    }
    if (memcmp(identity, repeated, 3) ||
        ((identity[0] == 0 || identity[0] == 0xff) &&
         identity[0] == identity[1] && identity[0] == identity[2])) {
        return Result::BadChip;
    }

    identity[9] = 6;
    const uint8_t wake[] = {0xab};
    spiRead(wake, sizeof(wake), nullptr, 0);
    delay(1);
    const uint8_t jedec[] = {0x9f, 0};
    result = spiRead(jedec, sizeof(jedec), identity + 3, 3);
    if (result != Result::Ok) {
        return result;
    }
    result = spiRead(jedec, sizeof(jedec), repeated, sizeof(repeated));
    if (result != Result::Ok) {
        return result;
    }
    if (memcmp(identity + 3, repeated, 3) || repeated[0] == 0 || repeated[0] == 0xff ||
        repeated[2] < 0x10 || repeated[2] > 0x18) {
        return Result::BadChip;
    }

    identity[9] = 7;
    const uint8_t statusLow[] = {0x05, 0};
    const uint8_t statusHigh[] = {0x35, 0};
    result = spiRead(statusLow, sizeof(statusLow), identity + 6, 1);
    if (result != Result::Ok) {
        return result;
    }
    return spiRead(statusHigh, sizeof(statusHigh), identity + 7, 1);
}

Result readFlash(uint32_t address, uint16_t length, uint8_t *data) {
    const uint8_t command[] = {0x03, static_cast<uint8_t>(address >> 16),
                             static_cast<uint8_t>(address >> 8), static_cast<uint8_t>(address), 0};
    return spiRead(command, sizeof(command), data, length);
}

Result testRamExecution(uint8_t *data) {
    // TC32: load SRAM address, store one byte, branch to self. No peripheral I/O.
    // The SWS view of 0x00840100 in the CPU address space is 0x040100.
    constexpr uint32_t mailbox = 0x040100;
    const uint8_t code[] = {0x01, 0x0b, 0xa7, 0xa0, 0x18, 0x40, 0xfe, 0x87,
                            0x00, 0x01, 0x84, 0x00};
    data[0] = 1;
    Result result = confirmHalted825x();
    if (result != Result::Ok) {
        return result;
    }
    data[0] = 2;
    result = loadRam(0x040000, code, sizeof(code));
    if (result != Result::Ok) {
        return result;
    }
    data[0] = 3;
    writeRegister(mailbox, 0x35);
    result = readRegister(mailbox, &data[1], 1);
    if (result != Result::Ok || data[1] != 0x35) {
        return result == Result::Ok ? Result::BadRange : result;
    }
    data[0] = 4;
    // pvvx ComSwireWriter825x CPU boot from SRAM.
    writeRegister(stopCpu, 0x88);
    delayMicroseconds(500);
    result = readRegister(mailbox, &data[2], 1);
    if (result != Result::Ok) {
        return result;
    }
    return data[2] == 0xa7 ? Result::Ok : Result::BadRange;
}

Result testPanel(uint8_t *data, bool drawWhite) {
    constexpr uint32_t mailbox = 0x040f00;
    data[0] = 1;
    Result result = confirmHalted825x();
    if (result != Result::Ok) {
        return result;
    }
    result = checkFactoryRecord();
    if (result != Result::Ok) return result;
    data[0] = 2;
    result = loadRam(0x040000, panelProbeProgram, sizeof(panelProbeProgram));
    if (result != Result::Ok) {
        return result;
    }
    if (drawWhite) {
        data[0] = 4;
        static uint8_t waveform[0x3000];
        for (uint16_t offset = 0; offset < sizeof(waveform); offset += maxBlock) {
            result = readFlash(0x78000 + offset, maxBlock, waveform + offset);
            if (result != Result::Ok) {
                return result;
            }
            yield();
        }
        uint16_t crc = 0x1d0f;
        for (size_t i = 2; i < sizeof(waveform); ++i) {
            crc ^= static_cast<uint16_t>(waveform[i]) << 8;
            for (uint8_t bit = 0; bit < 8; ++bit) {
                crc = (crc << 1) ^ ((crc & 0x8000) ? 0x1021 : 0);
            }
        }
        if (crc != 0x06ad || waveform[0] != 0xad || waveform[1] != 0x06) {
            return Result::BadChip;
        }
        result = loadRam(0x044000, waveform, sizeof(waveform));
        if (result != Result::Ok) {
            return result;
        }
    }
    const uint8_t setup[8] = {0, 0, 0, 0, 0, 0, static_cast<uint8_t>(drawWhite ? 0x57 : 0), 0};
    sendFrame(mailbox, false, setup, sizeof(setup));
    result = readRegister(mailbox, data + 1, sizeof(setup));
    if (result != Result::Ok || memcmp(setup, data + 1, sizeof(setup))) {
        return result == Result::Ok ? Result::BadRange : result;
    }
    data[0] = 3;
    writeRegister(stopCpu, 0x88);
    const uint32_t started = millis();
    const uint32_t timeout = drawWhite ? 97000 : 320;
    do {
        delay(drawWhite ? 200 : 40);
        result = readRegister(mailbox, data + 1, sizeof(setup));
        if (result == Result::Ok && (data[1] == 0xa7 || data[1] >= 0xe0)) {
            return Result::Ok;
        }
    } while (millis() - started < timeout);
    return result == Result::Ok ? Result::NoReply : result;
}

Result checkInstallTarget() {
    Result result = confirmHalted825x();
    if (result != Result::Ok) return result;
    result = checkFactoryRecord();
    if (result != Result::Ok) return result;
    const uint8_t flashIdCommand[] = {0x9f, 0};
    const uint8_t expectedId[] = {0xeb, 0x60, 0x13};
    uint8_t id[3];
    result = spiRead(flashIdCommand, sizeof(flashIdCommand), id, sizeof(id));
    if (result != Result::Ok) return result;
    if (memcmp(id, expectedId, sizeof(id))) return Result::BadChip;
    uint16_t status;
    result = readProtection(status);
    if (result != Result::Ok) return result;
    return status == 0x002c ? Result::Ok : Result::FlashProtection;
}

static Result programSector(uint32_t address, const uint8_t *sector) {
    const uint8_t erase[] = {0x20, static_cast<uint8_t>(address >> 16), static_cast<uint8_t>(address >> 8), 0};
    Result result = programCommand(erase, sizeof(erase));
    if (result != Result::Ok) return result;
    uint8_t received[maxBlock];
    result = readFlash(address, sizeof(received), received);
    if (result != Result::Ok) return result;
    for (const uint8_t value : received) {
        if (value != 0xff) return Result::ReadbackMismatch;
    }
    constexpr uint8_t pageChunk = 64;
    for (uint16_t offset = 0; offset < sectorSize; offset += pageChunk) {
        const uint8_t *data = sector + offset;
        bool blank = true;
        for (uint8_t i = 0; i < pageChunk; ++i) blank &= data[i] == 0xff;
        if (blank) continue;
        const uint32_t destination = address + offset;
        uint8_t write[4 + pageChunk] = {0x02, static_cast<uint8_t>(destination >> 16),
                                     static_cast<uint8_t>(destination >> 8), static_cast<uint8_t>(destination)};
        memcpy(write + 4, data, pageChunk);
        result = programCommand(write, sizeof(write));
        if (result != Result::Ok) return result;
        yield();
    }
    for (uint16_t offset = 0; offset < sectorSize; offset += sizeof(received)) {
        result = readFlash(address + offset, sizeof(received), received);
        if (result != Result::Ok || memcmp(received, sector + offset, sizeof(received))) {
            return result == Result::Ok ? Result::ReadbackMismatch : result;
        }
        yield();
    }
    return Result::Ok;
}

Result writeAppSector(uint32_t address, const uint8_t *sector) {
    if (address % sectorSize || address >= 0x20000) return Result::BadRange;
    const Result checked = checkInstallTarget();
    if (checked != Result::Ok) return checked;
    Result result = setProtection(0x002c, 0);
    if (result == Result::Ok) result = programSector(address, sector);

    const Result readyResult = ready(2000);
    if (readyResult != Result::Ok) return readyResult;
    uint16_t status;
    const Result readResult = readProtection(status);
    if (readResult != Result::Ok) return readResult;
    if (status == 0x002c) return result;
    if (status != 0 && status != 2) return Result::FlashProtection;
    const Result restored = setProtection(0, 0x002c);
    return restored == Result::Ok ? result : restored;
}

}
