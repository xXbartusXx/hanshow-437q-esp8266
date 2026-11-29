#include <stdint.h>
#include "tl_common.h"
#include "drivers.h"
#include "stack/ble/ble.h"
#include "label_panel.h"
#include "tag_address.h"

enum { IDLE, RECEIVING, QUEUED, DRAWING, SHOWN, ERROR };
enum { BEGIN = 1, CHUNK, COMMIT, FILL };
enum { TAG_INVALID = 1, PACKET_INVALID, TRANSFER_TIMEOUT };
enum { NAME_HANDLE = 3, RX_HANDLE = 6, STATUS_HANDLE = 8 };

static uint8_t frame[LABEL_FRAME_BYTES];
static uint8_t report[8] = {1};  /* Version, state, error, received LE16, transaction LE16, reserved. */
static uint8_t rx_value;
static uint8_t panel_supported;
static uint16_t fill;
static uint16_t transaction;
static uint32_t expected_crc;
static uint32_t received_crc;
static uint32_t last_write;
static uint32_t queue_tick;
static uint8_t restart_advertising;

_attribute_data_retention_ uint8_t blt_rxfifo_b[64 * 8];
_attribute_data_retention_ uint8_t blt_txfifo_b[40 * 16];
_attribute_data_retention_ my_fifo_t blt_rxfifo = {64, 8, 0, 0, blt_rxfifo_b};
_attribute_data_retention_ my_fifo_t blt_txfifo = {40, 16, 0, 0, blt_txfifo_b};

static uint8_t label_address[] = LABEL_BLE_RANDOM_ADDRESS;
static const uint8_t label_name[] = "Hanshow-437";
#define SERVICE_ID 0x5e,0x91,0x5c,0xaa,0x74,0x7b,0x63,0x9d,0x96,0x4c,0x11,0x75,0x00,0x37,0x04,0x48
#define RX_ID      0x5e,0x91,0x5c,0xaa,0x74,0x7b,0x63,0x9d,0x96,0x4c,0x11,0x75,0x01,0x37,0x04,0x48
#define STATUS_ID  0x5e,0x91,0x5c,0xaa,0x74,0x7b,0x63,0x9d,0x96,0x4c,0x11,0x75,0x02,0x37,0x04,0x48

static const uint8_t advert[] = {2, 0x01, 0x06, 17, 0x07, SERVICE_ID};
static const uint8_t scan_reply[] = {12, 0x09, 'H','a','n','s','h','o','w','-','4','3','7'};
static const uint8_t service_uuid[] = {SERVICE_ID};
static const uint8_t rx_uuid[] = {RX_ID};
static const uint8_t status_uuid[] = {STATUS_ID};
static const uint8_t rx_declaration[] = {CHAR_PROP_WRITE, RX_HANDLE, 0, RX_ID};
static const uint8_t status_declaration[] = {CHAR_PROP_READ, STATUS_HANDLE, 0, STATUS_ID};

static uint16_t le16(const uint8_t *p) {
    return p[0] | (uint16_t)p[1] << 8;
}

static void set_status(uint8_t state, uint8_t error) {
    report[1] = state;
    report[2] = error;
    report[3] = (uint8_t)fill;
    report[4] = fill >> 8;
    report[5] = (uint8_t)transaction;
    report[6] = transaction >> 8;
}

static uint32_t crc32_add(uint32_t crc, uint8_t value) {
    crc ^= value;
    for (unsigned bit = 0; bit < 8; ++bit) {
        crc = (crc >> 1) ^ ((crc & 1) ? 0xedb88320u : 0);
    }
    return crc;
}

static void append_byte(uint8_t byte) {
    frame[fill++] = byte;
    received_crc = crc32_add(received_crc, byte);
}

static void update_received(void) {
    last_write = clock_time();
    set_status(RECEIVING, 0);
}

static int receive_packet(void *arg) {
    const rf_packet_att_write_t *packet = (const rf_packet_att_write_t *)arg;
    if (packet->l2capLen < 4 || packet->l2capLen > 23 || !panel_supported ||
        report[1] == DRAWING || report[1] == QUEUED) return 0;
    const unsigned length = packet->l2capLen - 3;
    const uint8_t *p = &packet->value;
    if (p[0] == BEGIN && length == 7) {
        transaction = le16(p + 1);
        expected_crc = le16(p + 3) | (uint32_t)le16(p + 5) << 16;
        received_crc = 0xffffffffu;
        fill = 0;
        update_received();
    } else if (report[1] == RECEIVING && p[0] == CHUNK && length > 3 &&
               le16(p + 1) == fill && length - 3 <= (unsigned)LABEL_FRAME_BYTES - fill) {
        for (unsigned i = 3; i < length; ++i) append_byte(p[i]);
        update_received();
    } else if (report[1] == RECEIVING && p[0] == FILL && length == 6 && le16(p + 1) == fill &&
               le16(p + 3) > 0 && le16(p + 3) <= 256 && le16(p + 3) <= LABEL_FRAME_BYTES - fill) {
        const unsigned count = le16(p + 3);
        for (unsigned i = 0; i < count; ++i) append_byte(p[5]);
        update_received();
    } else if (report[1] == RECEIVING && p[0] == COMMIT && length == 3 &&
               le16(p + 1) == transaction && fill == LABEL_FRAME_BYTES &&
               (received_crc ^ 0xffffffffu) == expected_crc) {
        set_status(QUEUED, 0);
    } else {
        set_status(ERROR, PACKET_INVALID);
    }
    return 0;
}

static const uint16_t primary = GATT_UUID_PRIMARY_SERVICE;
static const uint16_t characteristic = GATT_UUID_CHARACTER;
static const uint16_t gap = SERVICE_UUID_GENERIC_ACCESS;
static const uint16_t device_name = GATT_UUID_DEVICE_NAME;
static const uint8_t name_decl[] = {CHAR_PROP_READ, NAME_HANDLE, 0, 0x00, 0x2a};

static const attribute_t attributes[] = {
    {8, 0, 0, 0, 0, 0, 0, 0},
    {3, ATT_PERMISSIONS_READ, 2, 2, (u8 *)&primary, (u8 *)&gap, 0, 0},
    {0, ATT_PERMISSIONS_READ, 2, sizeof(name_decl), (u8 *)&characteristic, (u8 *)name_decl, 0, 0},
    {0, ATT_PERMISSIONS_READ, 2, sizeof(label_name) - 1, (u8 *)&device_name, (u8 *)label_name, 0, 0},
    {5, ATT_PERMISSIONS_READ, 2, 16, (u8 *)&primary, (u8 *)service_uuid, 0, 0},
    {0, ATT_PERMISSIONS_READ, 2, sizeof(rx_declaration), (u8 *)&characteristic, (u8 *)rx_declaration, 0, 0},
    {0, ATT_PERMISSIONS_WRITE, 16, 1, (u8 *)rx_uuid, &rx_value, receive_packet, 0},
    {0, ATT_PERMISSIONS_READ, 2, sizeof(status_declaration), (u8 *)&characteristic, (u8 *)status_declaration, 0, 0},
    {0, ATT_PERMISSIONS_READ, 16, sizeof(report), (u8 *)status_uuid, report, 0, 0},
};

static void set_rf_power(uint8_t event, uint8_t *data, int length) {
    (void)event;
    (void)data;
    (void)length;
    rf_set_power_level_index(RF_POWER_P3p01dBm);
}

static void on_connect(uint8_t event, uint8_t *data, int length) {
    (void)event;
    (void)data;
    (void)length;
    bls_l2cap_requestConnParamUpdate(12, 18, 0, 600);
}

static void on_disconnect(uint8_t event, uint8_t *data, int length) {
    (void)event;
    (void)data;
    (void)length;
    if (report[1] == RECEIVING) set_status(ERROR, TRANSFER_TIMEOUT);
    restart_advertising = 1;
}

static void advertise(void) {
    bls_ll_setAdvParam(1520, 1600, ADV_TYPE_CONNECTABLE_UNDIRECTED,
                       OWN_ADDRESS_RANDOM, 0, 0, BLT_ENABLE_ADV_ALL, ADV_FP_NONE);
    bls_ll_setAdvEnable(1);
}

static void init_ble(void) {
    blc_ll_initBasicMCU();
    blc_ll_initStandby_module(label_address);
    blc_ll_initAdvertising_module(label_address);
    blc_ll_initConnection_module();
    blc_ll_initSlaveRole_module();
    blc_ll_initPowerManagement_module();
    blc_gap_peripheral_init();
    bls_att_setAttributeTable((u8 *)attributes);
    blc_l2cap_register_handler(blc_l2cap_packet_receive);
    blc_smp_setSecurityLevel(No_Security);
    blc_ll_setRandomAddr(label_address);
    bls_ll_setAdvData((u8 *)advert, sizeof(advert));
    bls_ll_setScanRspData((u8 *)scan_reply, sizeof(scan_reply));
    bls_app_registerEventCallback(BLT_EV_FLAG_CONNECT, on_connect);
    bls_app_registerEventCallback(BLT_EV_FLAG_TERMINATE, on_disconnect);
    bls_app_registerEventCallback(BLT_EV_FLAG_SUSPEND_EXIT, set_rf_power);
    bls_pm_setSuspendMask(SUSPEND_DISABLE);
    set_rf_power(0, 0, 0);
    advertise();
}

void label_ble_service(void) {
    blt_sdk_main_loop();
    if (restart_advertising) {
        restart_advertising = 0;
        advertise();
    }
}

/* The SDK event loop calls this hook even when the GATT table has no OTA service. */
void __wrap_bls_ota_procTimeout(void) {}

/* This application retains the image in RAM and has no persistent storage. */
void __wrap_flash_erase_sector(unsigned long address) {
    (void)address;
}

void __wrap_flash_write_page(unsigned long address, unsigned long length, unsigned char *data) {
    (void)address;
    (void)length;
    (void)data;
}

_attribute_ram_code_ void irq_handler(void) {
    irq_blt_sdk_handler();
}

_attribute_ram_code_ int main(void) {
    blc_pm_select_internal_32k_crystal();
    cpu_wakeup_init();
    rf_drv_init(RF_MODE_BLE_1M);
    gpio_init(1);
    clock_init(SYS_CLK_24M_Crystal);
    blc_app_loadCustomizedParameters();
    random_generator_init();
    panel_supported = label_panel_identify();
    if (!panel_supported) set_status(ERROR, TAG_INVALID);
    init_ble();
    queue_tick = clock_time();
    irq_enable();
    while (1) {
        label_ble_service();
        if (report[1] == RECEIVING && clock_time_exceed(last_write, 15000000)) {
            set_status(ERROR, TRANSFER_TIMEOUT);
        }
        if (!clock_time_exceed(queue_tick, 1000000)) continue;
        queue_tick = clock_time();
        if (report[1] != QUEUED) continue;
        set_status(DRAWING, 0);
        const uint8_t outcome = label_panel_show(frame);
        set_status(outcome == 0xa7 ? SHOWN : ERROR, outcome == 0xa7 ? 0 : outcome);
    }
}
