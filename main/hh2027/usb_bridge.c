#include "usb_bridge.h"
#include <string.h>
#include "ch643.h"
#include "esp_log.h"
#include "esp_timer.h"

#ifdef HAVE_TINYUSB_BRIDGE
#include "tinyusb.h"
#include "tinyusb_default_config.h"
#include "usbd.h"
#include "vendor_device.h"

static char const TAG[] = "usb_bridge";

#define USB_EP_OUT 2
#define USB_EP_IN  1
#define USB_EP_SIZE 64
#define USB_VENDOR_CODE 0x01
#define MS_OS_20_INDEX 7
#define WEBUSB_GET_URL 2

#define HOST_QUEUE_CAP 8
typedef struct {
    uint8_t data[USB_EP_SIZE];
    uint16_t len;
} host_packet_t;

static host_packet_t s_queue[HOST_QUEUE_CAP];
static unsigned s_head, s_tail, s_count;
static SemaphoreHandle_t s_mutex;
static volatile bool s_active;

// Host-side WCH ISP state (1a86:55e0). The guest is parked while this runs;
// commands are answered directly, writing ch643_flash() (persisted by the
// main loop). Protocol: hackerhotel2027-firmware docs/FIRMWARE_UPDATE.md +
// webui/wchisp.js.
#define ISP_EP_IN  2
#define ISP_EP_OUT 2
#define ISP_TIMEOUT_US (4600LL * 1000LL)
#define ISP_CHIP_ID 0x10u
static const uint8_t s_isp_uid[8] = {0x3a, 0x7b, 0x12, 0xe4, 0x55, 0xc9, 0x21, 0x9d};
static volatile bool s_isp_mode;
static volatile bool s_isp_exit_pending;
static int64_t      s_isp_deadline;
static uint8_t      s_isp_key[8];
static bool         s_isp_key_valid;
static uint8_t      s_isp_page[256];
static uint32_t     s_isp_page_base;
static unsigned     s_isp_page_count;
static bool         s_isp_verify_failed;

static bool queue_push(const uint8_t* data, uint16_t len) {
    if (!s_mutex || xSemaphoreTake(s_mutex, pdMS_TO_TICKS(10)) != pdTRUE) return false;
    bool ok = false;
    if (s_count < HOST_QUEUE_CAP) {
        memcpy(s_queue[s_tail].data, data, len);
        s_queue[s_tail].len = len;
        s_tail = (s_tail + 1) % HOST_QUEUE_CAP;
        s_count++;
        ok = true;
    }
    xSemaphoreGive(s_mutex);
    return ok;
}

static bool queue_pop(host_packet_t* out) {
    if (!s_mutex || xSemaphoreTake(s_mutex, 0) != pdTRUE) return false;
    bool ok = false;
    if (s_count > 0) {
        *out = s_queue[s_head];
        s_head = (s_head + 1) % HOST_QUEUE_CAP;
        s_count--;
        ok = true;
    }
    xSemaphoreGive(s_mutex);
    return ok;
}

// Device descriptor, matching the badge's usb_descriptors.h (firmware
// cd0b900): USB 2.1, VID 0x1209, PID 0xd643, bcdDevice 0x0200.
static tusb_desc_device_t const s_device = {
    .bLength            = sizeof(tusb_desc_device_t),
    .bDescriptorType    = TUSB_DESC_DEVICE,
    .bcdUSB             = 0x0210,
    .bDeviceClass       = 0,
    .bDeviceSubClass    = 0,
    .bDeviceProtocol    = 0,
    .bMaxPacketSize0    = USB_EP_SIZE,
    .idVendor           = 0x1209,
    .idProduct          = 0xd643,
    .bcdDevice          = 0x0200,
    .iManufacturer      = 1,
    .iProduct           = 2,
    .iSerialNumber      = 3,
    .bNumConfigurations = 1,
};

// Configuration descriptor, byte-for-byte the badge's: one vendor
// interface, bulk IN EP1 and bulk OUT EP2, 64 bytes, bus-powered.
static const uint8_t s_cfg_desc[] = {
    9, 0x02, 0x20, 0x00, 1, 1, 0, 0x80, 0x32,
    9, 0x04, 0, 0, 2, 0xff, 0xff, 0xff, 0,
    7, 0x05, 0x81, 0x02, 0x40, 0x00, 1,
    7, 0x05, 0x02, 0x02, 0x40, 0x00, 1,
};

static const char* s_strings[] = {
    (char[]){0x09, 0x04},  // 0: English
    "Badge.Team",           // 1: manufacturer
    "Hackerhotel 2027 starfish",  // 2: product
    "12345678",            // 3: serial
};

// Boot-ROM identity: 1a86:55e0, one vendor interface, bulk EP2 both ways,
// 64 bytes. No WebUSB/BOS, no serial (the ROM has none).
static tusb_desc_device_t const s_isp_device = {
    .bLength            = sizeof(tusb_desc_device_t),
    .bDescriptorType    = TUSB_DESC_DEVICE,
    .bcdUSB             = 0x0200,
    .bDeviceClass       = 0,
    .bDeviceSubClass    = 0,
    .bDeviceProtocol    = 0,
    .bMaxPacketSize0    = USB_EP_SIZE,
    .idVendor           = 0x1a86,
    .idProduct          = 0x55e0,
    .bcdDevice          = 0x0200,
    .iManufacturer      = 1,
    .iProduct           = 2,
    .iSerialNumber      = 0,
    .bNumConfigurations = 1,
};
static const uint8_t s_isp_cfg_desc[] = {
    9, 0x02, 0x20, 0x00, 1, 1, 0, 0x80, 0x32,
    9, 0x04, 0, 0, 2, 0xff, 0xff, 0xff, 0,
    7, 0x05, 0x82, 0x02, 0x40, 0x00, 1,
    7, 0x05, 0x02, 0x02, 0x40, 0x00, 1,
};
static const char* s_isp_strings[] = {
    (char[]){0x09, 0x04},
    "WCH",
    "CH643 ISP",
};

#define MS_OS_20_SET_LEN 162
static const struct __attribute__((packed)) {
    uint8_t header[10];
    uint8_t compatible_id[20];
    uint8_t property[8];
    uint16_t name[21];
    uint8_t data_length[2];
    uint16_t data[40];
} s_ms_os_20 = {
    {10, 0, 0, 0, 0x00, 0x00, 0x03, 0x06, MS_OS_20_SET_LEN, 0},
    {20, 0, 3, 0, 'W', 'I', 'N', 'U', 'S', 'B', 0, 0, 0, 0, 0, 0, 0, 0, 0, 0},
    {132, 0, 4, 0, 7, 0, 42, 0},
    u"DeviceInterfaceGUIDs",
    {80, 0},
    u"{C1C2396A-3C9D-466E-A29E-5396F1254DE5}\0",
};
_Static_assert(sizeof(s_ms_os_20) == MS_OS_20_SET_LEN, "MS OS 2.0 set length");

#define WEBUSB_URL "badge.team/hackerhotel2027-tool/"
static const tusb_desc_webusb_url_t s_url = {
    .bLength         = 3 + sizeof(WEBUSB_URL) - 1,
    .bDescriptorType = 3,
    .bScheme         = 1,
    .url             = WEBUSB_URL,
};

#define BOS_TOTAL_LEN (TUD_BOS_DESC_LEN + TUD_BOS_WEBUSB_DESC_LEN + TUD_BOS_MICROSOFT_OS_DESC_LEN)
static const uint8_t s_bos[] = {
    TUD_BOS_DESCRIPTOR(BOS_TOTAL_LEN, 2),
    TUD_BOS_WEBUSB_DESCRIPTOR(USB_VENDOR_CODE, 1),
    TUD_BOS_MS_OS_20_DESCRIPTOR(MS_OS_20_SET_LEN, USB_VENDOR_CODE),
};

uint8_t const* tud_descriptor_bos_cb(void) { return s_bos; }

bool tud_vendor_control_xfer_cb(uint8_t rhport, uint8_t stage, tusb_control_request_t const* request) {
    if (s_isp_mode) return false;  // boot ROM: no WebUSB / MS OS 2.0
    if (stage != CONTROL_STAGE_SETUP) return true;
    if (request->bmRequestType_bit.type != TUSB_REQ_TYPE_VENDOR || request->bRequest != USB_VENDOR_CODE) return false;
    if (request->wIndex == WEBUSB_GET_URL)
        return tud_control_xfer(rhport, request, (void*)(uintptr_t)&s_url, s_url.bLength);
    if (request->wIndex == MS_OS_20_INDEX)
        return tud_control_xfer(rhport, request, (void*)(uintptr_t)&s_ms_os_20, sizeof(s_ms_os_20));
    return false;
}

void tud_vendor_rx_cb(uint8_t itf, uint8_t const* buffer, uint16_t bufsize) {
    if (itf != 0) return;
    if (bufsize > 0) {
        queue_push(buffer, bufsize);
        tud_vendor_read_flush();
        return;
    }
    // Buffered mode: drain the FIFO, one EP-sized chunk at a time.
    uint8_t chunk[USB_EP_SIZE];
    while (tud_vendor_available() > 0) {
        uint32_t n = tud_vendor_read(chunk, sizeof chunk);
        if (n > 0) queue_push(chunk, (uint16_t)n);
    }
}

static bool install_descriptors(bool isp) {
    tinyusb_config_t cfg = TINYUSB_CONFIG_FULL_SPEED(NULL, NULL);
    cfg.descriptor.device            = isp ? &s_isp_device : &s_device;
    cfg.descriptor.string            = isp ? s_isp_strings : s_strings;
    cfg.descriptor.string_count      = isp ? sizeof(s_isp_strings) / sizeof(s_isp_strings[0])
                                          : sizeof(s_strings) / sizeof(s_strings[0]);
    cfg.descriptor.full_speed_config = isp ? s_isp_cfg_desc : s_cfg_desc;
    return tinyusb_driver_install(&cfg) == ESP_OK;
}

static void isp_reset_state(void) {
    s_isp_key_valid    = false;
    s_isp_page_count    = 0;
    s_isp_page_base     = 0;
    s_isp_verify_failed = false;
    s_isp_exit_pending   = false;
    s_isp_deadline       = esp_timer_get_time() + ISP_TIMEOUT_US;
}

static void isp_send(const uint8_t* data, unsigned len) {
    unsigned off = 0;
    while (off < len) {
        uint32_t n = tud_vendor_write(data + off, len - off);
        if (n == 0) break;  // TX FIFO full: retry next frame (reply lost, host retries)
        off += n;
    }
    tud_vendor_write_flush();
}

// Reply header: [cmd, 0x00, len16 LE, data...]; len is data length.
static void isp_reply(uint8_t cmd, const uint8_t* data, unsigned len) {
    uint8_t buf[32];
    buf[0] = cmd; buf[1] = 0; buf[2] = (uint8_t)len; buf[3] = (uint8_t)(len >> 8);
    memcpy(buf + 4, data, len);
    isp_send(buf, 4 + len);
}
static void isp_reply_status(uint8_t cmd, uint8_t status) {
    uint8_t data[2] = { status, 0 };
    isp_reply(cmd, data, 2);
}

static unsigned isp_uid_sum(void) {
    unsigned s = 0;
    for (unsigned i = 0; i < 8; i++) s = (s + s_isp_uid[i]) & 0xff;
    return s;
}

// wchisp.js deriveKey: seed >= 30 bytes, uidSum, chipId.
static void isp_derive_key(const uint8_t* seed, unsigned len) {
    unsigned n = len / 7, m = len / 5, uid = isp_uid_sum();
    s_isp_key[0] = uid ^ seed[4 * n];
    s_isp_key[1] = uid ^ seed[m];
    s_isp_key[2] = uid ^ seed[n];
    s_isp_key[3] = uid ^ seed[6 * n];
    s_isp_key[4] = uid ^ seed[3 * n];
    s_isp_key[5] = uid ^ seed[3 * m];
    s_isp_key[6] = uid ^ seed[5 * n];
    s_isp_key[7] = (uint8_t)(s_isp_key[0] + ISP_CHIP_ID);
    s_isp_key_valid = true;
}

static void isp_flush_page(void) {
    if (s_isp_page_count == 0) return;
    for (unsigned i = s_isp_page_count; i < 256; i++) s_isp_page[i] = 0xFF;
    memcpy(ch643_flash() + s_isp_page_base, s_isp_page, 256);
    s_isp_page_count = 0;
}

static void isp_handle_packet(const uint8_t* pkt, uint16_t len) {
    if (len < 3) return;
    uint8_t  cmd      = pkt[0];
    unsigned plen     = pkt[1] | ((unsigned)pkt[2] << 8);
    if (3 + plen > len) { isp_reply_status(cmd, 0xfe); return; }
    const uint8_t* payload = pkt + 3;
    switch (cmd) {
        case 0xa1: {  // IDENTIFY
            uint8_t data[2];
            if (plen >= 18 && memcmp(payload + 2, "MCU ISP & WCH.CN", 16) == 0) {
                data[0] = ISP_CHIP_ID; data[1] = 0x24;
            } else {
                data[0] = 0xf1; data[1] = 0;  // BAD_ID_STRING
            }
            isp_reply(cmd, data, 2);
            return;
        }
        case 0xa7: {  // READ_CONFIG: 26 data bytes, reply 30 total
            uint8_t data[26];
            memset(data, 0, sizeof data);
            // Reply bytes 4..29 = data[0..25]: RDPR at reply[6] = data[2],
            // version at reply[19..21] = data[15..17], UID at reply[22..29].
            data[2] = 0xa5; data[3] = 0x5a;  // RDPR, complement
            data[4] = 0x00; data[5] = 0xff;  // USER, complement
            data[6] = 0x00; data[7] = 0xff;  // DATA0, complement
            data[8] = 0x00; data[9] = 0xff;  // DATA1, complement
            data[10] = 0xff; data[11] = 0xff; data[12] = 0xff; data[13] = 0xff;  // WRPR
            data[15] = 2; data[16] = 6; data[17] = 0;  // bootloader version 2.60
            memcpy(data + 18, s_isp_uid, 8);
            isp_reply(cmd, data, 26);
            return;
        }
        case 0xa3: {  // ISP_KEY
            if (plen < 30 || plen > 61) { isp_reply_status(cmd, 0xfe); return; }
            isp_derive_key(payload, plen);
            uint8_t sum = 0;
            for (unsigned i = 0; i < 8; i++) sum = (uint8_t)(sum + s_isp_key[i]);
            isp_reply_status(cmd, sum);
            return;
        }
        case 0xa4: {  // ERASE: sectors from address 0, clamp 8..62
            if (plen < 1) { isp_reply_status(cmd, 0xfe); return; }
            unsigned sectors = payload[0];
            if (sectors < 8) sectors = 8;
            if (sectors > 62) sectors = 62;
            memset(ch643_flash(), 0xFF, sectors * 1024);
            s_isp_page_count = 0;
            s_isp_verify_failed = false;
            isp_reply_status(cmd, 0);
            return;
        }
        case 0xa5: {  // PROGRAM: address LE + pad + data XOR key[i&7]
            if (plen < 5 || !s_isp_key_valid) { isp_reply_status(cmd, 0xfe); return; }
            uint32_t addr = payload[0] | ((uint32_t)payload[1] << 8) |
                           ((uint32_t)payload[2] << 16) | ((uint32_t)payload[3] << 24);
            unsigned dlen = plen - 5;
            if (dlen > 56) { isp_reply_status(cmd, 0xfe); return; }
            if (s_isp_page_count == 0) s_isp_page_base = addr & ~0xffu;
            if (s_isp_page_count + dlen > 256) { isp_flush_page(); s_isp_page_base = addr & ~0xffu; }
            for (unsigned i = 0; i < dlen; i++)
                s_isp_page[s_isp_page_count++] = (uint8_t)(payload[5 + i] ^ s_isp_key[i & 7]);
            if (s_isp_page_count == 256) isp_flush_page();
            else if (dlen < 56) isp_flush_page();  // short/empty packet flushes padded
            isp_reply_status(cmd, 0);
            return;
        }
        case 0xa6: {  // VERIFY: multiples of 8, mismatch 0xf5 then 0xfe
            if (plen < 5 || !s_isp_key_valid) { isp_reply_status(cmd, 0xfe); return; }
            uint32_t addr = payload[0] | ((uint32_t)payload[1] << 8) |
                           ((uint32_t)payload[2] << 16) | ((uint32_t)payload[3] << 24);
            unsigned dlen = plen - 5;
            if (addr % 8 || dlen % 8 || dlen > 56 || s_isp_verify_failed) {
                isp_reply_status(cmd, 0xfe); return;
            }
            for (unsigned i = 0; i < dlen; i++) {
                if (ch643_flash()[addr + i] != (uint8_t)(payload[5 + i] ^ s_isp_key[i & 7])) {
                    s_isp_verify_failed = true;
                    isp_reply_status(cmd, 0xf5);
                    return;
                }
            }
            isp_reply_status(cmd, 0);
            return;
        }
        case 0xa2: {  // ISP_END: reason 1 resets into user flash
            if (plen >= 1 && payload[0] == 1) {
                isp_reply_status(cmd, 0);
                s_isp_exit_pending = true;
            } else isp_reply_status(cmd, 0xfe);
            return;
        }
        default:
            isp_reply_status(cmd, 0xfe);
            return;
    }
}

bool usb_bridge_start(void) {
    if (s_active) return true;
    s_head = s_tail = s_count = 0;
    if (!s_mutex) s_mutex = xSemaphoreCreateMutex();
    if (!s_mutex) {
        ESP_LOGE(TAG, "no mutex for host queue");
        return false;
    }
    if (!install_descriptors(false)) {
        ESP_LOGE(TAG, "tinyusb_driver_install failed");
        return false;
    }
    s_isp_mode = false;
    s_active = true;
    return true;
}

void usb_bridge_stop(void) {
    if (!s_active) return;
    s_active = false;
    s_isp_mode = false;
    s_isp_exit_pending = false;
    tinyusb_driver_uninstall();
}

bool usb_bridge_active(void) { return s_active; }

bool usb_bridge_enter_isp(void) {
    if (!s_active || s_isp_mode) return s_isp_mode;
    tinyusb_driver_uninstall();
    if (!install_descriptors(true)) {
        ESP_LOGE(TAG, "ISP descriptor install failed");
        install_descriptors(false);  // fall back to badge identity
        return false;
    }
    s_head = s_tail = s_count = 0;  // drop stale badge packets
    isp_reset_state();
    s_isp_mode = true;
    ESP_LOGI(TAG, "ISP mode: 1a86:55e0");
    return true;
}

bool usb_bridge_isp_mode(void) { return s_isp_mode; }
bool usb_bridge_isp_exit_pending(void) { return s_isp_exit_pending; }

bool usb_bridge_exit_isp(void) {
    if (!s_isp_mode) return false;
    tinyusb_driver_uninstall();
    if (!install_descriptors(false)) {
        ESP_LOGE(TAG, "badge descriptor reinstall failed");
        return false;
    }
    s_isp_mode = false;
    s_isp_exit_pending = false;
    s_head = s_tail = s_count = 0;
    ESP_LOGI(TAG, "back to badge 1209:d643");
    return true;
}

void usb_bridge_pump(void) {
    if (!s_active) return;
    if (s_isp_mode) {
        if (esp_timer_get_time() >= s_isp_deadline) s_isp_exit_pending = true;  // ~4.6 s no-host
        host_packet_t pkt;
        while (queue_pop(&pkt)) {
            s_isp_deadline = esp_timer_get_time() + ISP_TIMEOUT_US;
            isp_handle_packet(pkt.data, pkt.len);
        }
        return;
    }
    host_packet_t pkt;
    while (queue_pop(&pkt))
        ch643_usbfs_host_out(USB_EP_OUT, pkt.data, pkt.len);
    uint8_t buf[USB_EP_SIZE];
    unsigned len;
    while ((len = ch643_usbfs_take_tx(USB_EP_IN, buf, sizeof buf)) > 0) {
        unsigned off = 0;
        while (off < len) {
            uint32_t n = tud_vendor_write(buf + off, len - off);
            if (n == 0) break;  // TX FIFO full: retry next frame
            off += n;
        }
        tud_vendor_write_flush();
    }
}

#else
bool usb_bridge_start(void) { return false; }
void usb_bridge_stop(void) {}
bool usb_bridge_active(void) { return false; }
void usb_bridge_pump(void) {}
bool usb_bridge_enter_isp(void) { return false; }
bool usb_bridge_isp_mode(void) { return false; }
bool usb_bridge_isp_exit_pending(void) { return false; }
bool usb_bridge_exit_isp(void) { return false; }
#endif
