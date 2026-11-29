#pragma once

#include <stdint.h>

enum { LABEL_FRAME_BYTES = 480 * 176 / 4 };

int label_panel_identify(void);
uint8_t label_panel_show(const uint8_t *frame);
void label_ble_service(void);
