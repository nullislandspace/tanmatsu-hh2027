#include "usb_bridge.h"
#include <string.h>
#include "ch643.h"
#include "esp_log.h"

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

bool usb_bridge_start(void) {
    if (s_active) return true;
    s_head = s_tail = s_count = 0;
    if (!s_mutex) s_mutex = xSemaphoreCreateMutex();
    if (!s_mutex) {
        ESP_LOGE(TAG, "no mutex for host queue");
        return false;
    }
    tinyusb_config_t cfg = TINYUSB_CONFIG_FULL_SPEED(NULL, NULL);
    cfg.descriptor.device            = &s_device;
    cfg.descriptor.string            = s_strings;
    cfg.descriptor.string_count      = sizeof(s_strings) / sizeof(s_strings[0]);
    cfg.descriptor.full_speed_config = s_cfg_desc;
    if (tinyusb_driver_install(&cfg) != ESP_OK) {
        ESP_LOGE(TAG, "tinyusb_driver_install failed");
        return false;
    }
    s_active = true;
    return true;
}

void usb_bridge_stop(void) {
    if (!s_active) return;
    s_active = false;
    tinyusb_driver_uninstall();
}

bool usb_bridge_active(void) { return s_active; }

void usb_bridge_pump(void) {
    if (!s_active) return;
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
#endif
