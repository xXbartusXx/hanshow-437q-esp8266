#pragma once

#include <stddef.h>
#include <stdint.h>

namespace sws {

enum class Result : uint8_t {
    Ok, BadRequest, NotActive, LineLow, RequestNotSeen, NoReply,
    MissingRisingEdge, MissingFallingEdge, BadStop, DividerMismatch,
    HaltMismatch, BadChip, ResetLine, BadRange, WifiOn,
    FlashBusy, FlashProtection, ReadbackMismatch, PanelFailed,
};

void init();
uint8_t lineTest();
void traceLines(uint8_t (&samples)[10]);
uint8_t resetTarget();
Result attach(uint8_t width, uint8_t baudIndex, uint8_t clockMHz, uint8_t *identity);
Result readFlash(uint32_t address, uint16_t length, uint8_t *data);
Result testRamExecution(uint8_t *data);
Result testPanel(uint8_t *data, bool drawWhite);
Result checkInstallTarget();
Result writeAppSector(uint32_t address, const uint8_t *sector);
constexpr uint16_t maxBlock = 256;
constexpr uint16_t sectorSize = 4096;

}
