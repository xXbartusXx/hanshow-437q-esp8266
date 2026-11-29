#include "drivers.h"
#include "drivers/8258/spi_i.h"

/* Read-only replacement for the SDK flash driver. Never links program or erase. */
_attribute_ram_code_ void flash_read_page(unsigned long address, unsigned long size, unsigned char *data) {
    const unsigned char interrupt_state = irq_disable();
    mspi_high();
    sleep_us(1);
    mspi_low();
    mspi_write(0x03);
    mspi_wait();
    for (int shift = 16; shift >= 0; shift -= 8) {
        mspi_write((unsigned char)(address >> shift));
        mspi_wait();
    }
    mspi_write(0);
    mspi_wait();
    mspi_ctrl_write(0x0a);
    mspi_wait();
    while (size--) {
        *data++ = mspi_get();
        mspi_wait();
    }
    mspi_high();
    irq_restore(interrupt_state);
}
