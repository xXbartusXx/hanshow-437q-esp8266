/* One-shot temperature test or white refresh. Runs from SRAM with no flash I/O. */
#include <stdint.h>

#ifdef PANEL_BLE
#include "drivers.h"
#include "label_panel.h"
#endif

#define R8(offset) (*(volatile uint8_t *)(0x800000u + (offset)))
#define R32(offset) (*(volatile uint32_t *)(0x800000u + (offset)))
#ifndef BIT
#define BIT(n) (1u << (n))
#endif

enum {
    panel_power = BIT(5), panel_data = BIT(6), data_command = BIT(7),
    panel_cs = BIT(2), panel_reset = BIT(4), panel_clock = BIT(7), panel_busy = BIT(1),
};

#ifdef PANEL_BLE
static uint8_t status[8];
static volatile uint8_t *const result = status;
static uint8_t wave_header[392];
static uint8_t wave_record[556];
#else
static volatile uint8_t *const result = (volatile uint8_t *)0x840f00;
static const uint8_t *const waveform_bank = (const uint8_t *)0x844000;
#endif
static volatile uint32_t *const timer0 = (volatile uint32_t *)0x800630;
static unsigned timer_mhz;

static void service(void) {
#ifdef PANEL_BLE
    label_ble_service();
#endif
}

static void delay_us(uint32_t us) {
    uint32_t start = *timer0;
    uint32_t attempts = us * 64 + 64;
    while ((uint32_t)(*timer0 - start) < us * timer_mhz && --attempts) {}
}

static int start_timer(void) {
    const uint8_t clock = R8(0x66);
    switch (clock & 0x7f) {
        case 0x06: timer_mhz = 24; break;
        case 0x42: timer_mhz = 24; break;
        case 0x43: timer_mhz = 16; break;
        case 0x60: timer_mhz = 32; break;
        default: result[1] = clock; return 0;
    }
    R8(0x620) &= ~7u;
    R32(0x624) = 0xffffffffu;
    *timer0 = 0;
    R8(0x620) |= BIT(0);
    const uint32_t start = *timer0;
    delay_us(10);
    result[1] = clock;
    result[2] = R8(0x620);
    return start != *timer0;
}

static int analog_wait(void) {
    for (unsigned i = 0; i < 1024; ++i) {
        if (!(R8(0xba) & BIT(0))) return 1;
    }
    return 0;
}

static int enable_data_input(void) {
    R8(0xb8) = 0xbd;
    R8(0xba) = BIT(6);
    if (!analog_wait()) return 0;
    const uint8_t previous = R8(0xb9);
    R8(0xba) = 0;
    R8(0xb9) = previous | panel_data;
    R8(0xba) = BIT(6) | BIT(5);
    const int ok = analog_wait();
    R8(0xba) = 0;
    return ok;
}

static void spi_begin(int data) {
    if (data) R8(0x58b) |= data_command;
    else R8(0x58b) &= ~data_command;
    R8(0x59b) &= ~panel_cs;
}

static void send_byte(uint8_t value) {
    for (uint8_t bit = 0x80; bit; bit >>= 1) {
        if (value & bit) R8(0x58b) |= panel_data;
        else R8(0x58b) &= ~panel_data;
        delay_us(1);
        R8(0x59b) |= panel_clock;
        delay_us(1);
        R8(0x59b) &= ~panel_clock;
    }
}

static void spi_end(void) {
    R8(0x59b) |= panel_cs;
}

static void transfer(uint8_t value, int data) {
    spi_begin(data);
    send_byte(value);
    spi_end();
}

static void write_data(const uint8_t *values, unsigned size) {
    spi_begin(1);
    for (unsigned i = 0; i < size; ++i) send_byte(values[i]);
    spi_end();
}

static void command_data(uint8_t command, uint8_t value) {
    transfer(command, 0);
    transfer(value, 1);
}

static uint8_t read_byte(void) {
    uint8_t byte = 0;
    for (unsigned i = 0; i < 8; ++i) {
        delay_us(1);
        R8(0x59b) |= panel_clock;
        delay_us(1);
        byte = (byte << 1) | !!(R8(0x588) & panel_data);
        R8(0x59b) &= ~panel_clock;
    }
    return byte;
}

static void init_pins(void) {
    R8(0x58b) |= panel_power | panel_data | data_command;
    R8(0x59b) = (R8(0x59b) | panel_cs | panel_reset) & ~panel_clock;
    R8(0x58e) |= panel_power | panel_data | data_command;
    R8(0x59e) |= panel_cs | panel_reset | panel_clock;
    R8(0x586) |= panel_busy;
    R8(0x581) |= panel_busy;
    R8(0x582) |= panel_busy;
    R8(0x58a) &= ~(panel_power | panel_data | data_command);
    R8(0x59a) &= ~(panel_cs | panel_reset | panel_clock);
}

static void reset_panel(void) {
    R8(0x58a) &= ~panel_data;
    R8(0x58b) &= ~panel_power;
    delay_us(1000);
    R8(0x59b) |= panel_reset;
    delay_us(2000);
    R8(0x59b) &= ~panel_reset;
    delay_us(2000);
    R8(0x59b) |= panel_reset;
    delay_us(20000);
    R8(0x59b) &= ~panel_reset;
    delay_us(2000);
    R8(0x59b) |= panel_reset;
    delay_us(2000);
}

static int wait_ready(unsigned limit_ms, unsigned minimum_ms, int require_busy) {
    uint8_t saw_busy = 0;
    for (unsigned i = 0; i < limit_ms * 10; ++i) {
        const uint8_t ready = !!(R8(0x580) & panel_busy);
        if (!ready) saw_busy = 1;
        if (ready && i >= minimum_ms * 10 && (!require_busy || saw_busy)) return 1;
        delay_us(100);
        if (i % 16 == 0) service();
    }
    return 0;
}

static int read_temperature(void) {
    result[1] = !!(R8(0x580) & panel_busy);
    command_data(0x41, 0);
    transfer(0x40, 0);
    const int ready = wait_ready(120, 0, 1);
    result[2] = result[3] = ready;
    if (!ready) return 0;
    R8(0x58a) |= panel_data;
    spi_begin(1);
    result[4] = read_byte();
    result[5] = read_byte();
    spi_end();
    R8(0x58a) &= ~panel_data;
    return 1;
}

static uint16_t le16(const uint8_t *p) {
    return p[0] | (uint16_t)p[1] << 8;
}

static const uint8_t *select_waveform(int temperature, unsigned phase) {
#ifdef PANEL_BLE
    const uint8_t *const header = wave_header;
#else
    const uint8_t *const header = waveform_bank;
#endif
    for (unsigned i = 0; i < 20; ++i) {
        const uint8_t *const desc = header + 0x5c + 20 * i;
        if (temperature <= (int16_t)le16(desc + 2) || temperature > (int16_t)le16(desc + 4)) continue;
        const uint8_t *const length = desc + (phase ? 14 : 7);
        const uint8_t *const offset = desc + (phase ? 16 : 9);
        const uint32_t address = le16(offset) | (uint32_t)le16(offset + 2) << 16;
        if (le16(length) != 556 || address < 0x78188 || address > 0x7b000 - 556) return 0;
#ifdef PANEL_BLE
        flash_read_page(address, sizeof(wave_record), wave_record);
        const uint8_t *const wave = wave_record;
#else
        const uint8_t *const wave = waveform_bank + address - 0x78000;
#endif
        if (le16(wave + 535) != 19 || wave[537] != 0x06 || wave[538] != 7 ||
            wave[546] != 0x60 || wave[547] != 2 || wave[550] != 0x65 || wave[551] != 4) return 0;
        return wave;
    }
    return 0;
}

static void command_block(uint8_t command, const uint8_t *data, unsigned size) {
    transfer(command, 0);
    write_data(data, size);
}

static void init_white(unsigned phase, const uint8_t *wave) {
    static const uint8_t panel_setting[] = {7, 0xa8};
    static const uint8_t geometry[] = {0x00, 0xb0, 0x01, 0xe0};
    static const uint8_t power_off_setting[] = {0x10, 0x54, 0x44};
    command_data(0x4d, 0x78);
    command_data(0xae, 0xaf);
    command_data(0xbd, 0x80);
    command_data(0xb0, 0x13);
    command_data(0xad, 0x17);
    command_data(0xb6, 0x0f);
    command_data(0xba, 0x2a);
    command_block(0, panel_setting, sizeof(panel_setting));
    transfer(1, 0);
    transfer(7, 1);
    write_data(wave, 5);
    command_block(3, power_off_setting, sizeof(power_off_setting));
    command_block(6, wave + 539, 7);
    command_data(0x30, wave[6]);
    command_data(0x50, phase ? 0x97 : 0x37);
    command_data(0xf0, 0x7d);
    command_block(0x60, wave + 548, 2);
    command_block(0x61, geometry, sizeof(geometry));
    command_block(0x65, wave + 552, 4);
    command_data(0x82, wave[5] ^ 0x80);
    command_data(0xe3, 0x22);
    command_data(0xe7, 0x1c);
    command_data(0xe9, 1);
    command_block(0x20, wave, 535);
}

static uint8_t make_plane_byte(uint8_t pixels, unsigned phase) {
    static const uint8_t codes[] = {5, 4, 13, 9};
    uint8_t output = 0;
    for (unsigned i = 0; i < 4; ++i) {
        const uint8_t code = codes[pixels >> 6];
        output = (output << 2) | ((code >> (phase ? 0 : 2)) & 3);
        pixels <<= 2;
    }
    return output;
}

static int draw_frame(unsigned phase, const uint8_t *wave, const uint8_t *frame) {
    init_white(phase, wave);
    if (!wait_ready(2000, 1, 0)) return 0;
    transfer(0x10, 0);
    spi_begin(1);
    for (unsigned i = 0; i < 176u * 480 / 4; ++i) {
        send_byte(make_plane_byte(frame ? frame[i] : 0, phase));
        if (i % 64 == 0) service();
    }
    spi_end();
    transfer(4, 0);
    if (!wait_ready(2000, 1, 0)) return 0;
    command_data(0x12, 0);
    if (!wait_ready(40000, 10, 1)) return 0;
    static const uint8_t shutdown[] = {0x27, 0xa9};
    command_block(0, shutdown, sizeof(shutdown));
    command_data(2, 0);
    if (!wait_ready(400, 1, 0)) return 0;
    delay_us(1000);
    command_data(7, 0xa5);
    return 1;
}

static void run_panel(int draw, const uint8_t *frame) {
    result[0] = 0x11;
    if (!start_timer()) {
        result[0] = 0xe1;
        return;
    }
    if (!enable_data_input()) {
        result[0] = 0xe3;
        return;
    }

    init_pins();
    unsigned passes = draw ? 2 : 1;
    uint8_t outcome = 0xa7;
    for (unsigned phase = 0; phase < passes; ++phase) {
        reset_panel();
        result[0] = 0x12;
        if (!read_temperature()) {
            outcome = 0xe2;
            break;
        }
        if (!draw) break;
        const int temperature = (int8_t)result[4];
        if (temperature < 15 || temperature > 30) {
            outcome = 0xe4;
            break;
        }
        const uint8_t *wave = select_waveform(100 * temperature, phase);
        if (!wave) {
            outcome = 0xe5;
            break;
        }
        result[0] = 0x20 + phase;
        if (!draw_frame(phase, wave, frame)) {
            outcome = 0xe6;
            break;
        }
        R8(0x58b) |= panel_power;
        result[7] = phase + 1;
        delay_us(10000);
    }
    R8(0x58b) |= panel_power;
    result[0] = outcome;
}

#ifdef PANEL_BLE
int label_panel_identify(void) {
    static const uint8_t geometry[] = {0xb0, 0, 0xe0, 1, 0xb5, 1};
    uint8_t record[48];
    uint8_t data[128];
    flash_read_page(0x7e000, sizeof(record), record);
    if (record[0] != 0x6d || record[1] != 0xa8 || record[46] != 2 || record[47] != 0x2b) return 0;
    for (unsigned i = 0; i < sizeof(geometry); ++i) {
        if (record[0x12 + i] != geometry[i]) return 0;
    }
    uint16_t crc = 0x1d0f;
    for (unsigned off = 0; off < 0x3000; off += sizeof(data)) {
        flash_read_page(0x78000 + off, sizeof(data), data);
        if (!off && le16(data) != 0x06ad) return 0;
        for (unsigned i = off ? 0 : 2; i < sizeof(data); ++i) {
            crc ^= (uint16_t)data[i] << 8;
            for (unsigned bit = 0; bit < 8; ++bit) {
                crc = (crc << 1) ^ ((crc & 0x8000) ? 0x1021 : 0);
            }
        }
    }
    if (crc != 0x06ad) return 0;
    flash_read_page(0x78000, sizeof(wave_header), wave_header);
    return 1;
}

uint8_t label_panel_show(const uint8_t *frame) {
    run_panel(1, frame);
    return status[0];
}
#else
void probe_main(void) {
    run_panel(result[6] == 0x57, 0);
}
#endif
