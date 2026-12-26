// Host test for the CH643 USBFS model in ch643.c. Includes ch643.c directly
// so the static mmio_read/mmio_write and machine state are reachable.
//   cc -std=gnu11 -O2 -Wall -Wextra -I main/hh2027 tools/host/usbfs_test.c main/hh2027/rv32.c -o /tmp/usbfs_test
#include <stdio.h>
#include <string.h>

#include "../hh2027/ch643.c"

static int failures;

#define CHECK(cond, msg) do { \
    if (!(cond)) { printf("FAIL: %s\n", msg); failures++; } \
    else printf("ok: %s\n", msg); \
} while (0)

static bool irq45_pending(void) {
    return (m.pfic.ipr[CH643_IRQ_USBFS >> 5] & (1u << (CH643_IRQ_USBFS & 31))) != 0;
}

int main(void) {
    ch643_power_on();
    // INT_EN: TRANSFER enabled; UEP2 DMA -> RAM 0x20001000, UEP1 DMA -> 0x20001100.
    mmio_write(USBFS_BASE + USBFS_INT_EN_OFF, 1, USBFS_UIE_TRANSFER);
    mmio_write(USBFS_BASE + 0x10 + 2 * 4, 4, 0x20001000u);
    mmio_write(USBFS_BASE + 0x10 + 1 * 4, 4, 0x20001100u);

    // Bulk OUT to EP2.
    CHECK(ch643_usbfs_host_out(2, (const uint8_t*)"HELLO", 5), "host_out EP2 accepted");
    CHECK(memcmp(ch643_ram() + 0x1000, "HELLO", 5) == 0, "EP2 buffer holds HELLO");
    CHECK(mmio_read(USBFS_BASE + USBFS_RX_LEN_OFF, 2) == 5, "RX_LEN == 5");
    CHECK((mmio_read(USBFS_BASE + USBFS_INT_FG_OFF, 2) & 0xFFu) == USBFS_UIF_TRANSFER,
          "INT_FG TRANSFER set");
    CHECK(((mmio_read(USBFS_BASE + USBFS_INT_ST_OFF, 2) >> 8) & 0xFu) == 2u,
          "INT_ST ep == 2");
    CHECK(((mmio_read(USBFS_BASE + USBFS_INT_ST_OFF, 2) & (1u << 14)) != 0),
          "INT_ST TOG_OK set");
    CHECK(irq45_pending(), "IRQ 45 pended on TRANSFER");

    // Write-to-clear: low byte clears intfg.
    mmio_write(USBFS_BASE + USBFS_INT_FG_OFF, 2, USBFS_UIF_TRANSFER);
    CHECK((mmio_read(USBFS_BASE + USBFS_INT_FG_OFF, 2) & 0xFFu) == 0, "INT_FG cleared by write");

    // IRQ gating: INT_EN off -> no pend.
    m.pfic.ipr[CH643_IRQ_USBFS >> 5] &= ~(1u << (CH643_IRQ_USBFS & 31));
    mmio_write(USBFS_BASE + USBFS_INT_EN_OFF, 1, 0);
    CHECK(ch643_usbfs_host_out(2, (const uint8_t*)"AB", 2), "host_out with INT_EN off still copies");
    CHECK(!irq45_pending(), "no IRQ 45 when INT_EN off");
    mmio_write(USBFS_BASE + USBFS_INT_EN_OFF, 1, USBFS_UIE_TRANSFER);

    // EP1 drain: put data, TLEN=3, then CTRL_H=ACK.
    memcpy(ch643_ram() + 0x1100, "XYZ", 3);
    mmio_write(USBFS_BASE + 0x20 + 1 * 4, 2, 3);
    mmio_write(USBFS_BASE + 0x22 + 1 * 4, 1, USBFS_UEP_T_RES_ACK);
    uint8_t out[64];
    CHECK(ch643_usbfs_take_tx(1, out, sizeof out) == 3, "take_tx EP1 returns length 3");
    CHECK(memcmp(out, "XYZ", 3) == 0, "take_tx EP1 data is XYZ");
    CHECK(ch643_usbfs_take_tx(1, out, sizeof out) == 0, "take_tx EP1 empty after take");
    CHECK((mmio_read(USBFS_BASE + USBFS_INT_FG_OFF, 2) & 0xFFu) == USBFS_UIF_TRANSFER,
          "INT_FG TRANSFER set on drain");
    CHECK(((mmio_read(USBFS_BASE + USBFS_INT_ST_OFF, 2) >> 12) & 0x3u) == USBFS_TOKEN_IN,
          "INT_ST token IN on drain");

    // Bus reset.
    m.pfic.ipr[CH643_IRQ_USBFS >> 5] &= ~(1u << (CH643_IRQ_USBFS & 31));
    mmio_write(USBFS_BASE + USBFS_INT_EN_OFF, 1, USBFS_UIE_BUS_RST);
    ch643_usbfs_bus_reset();
    CHECK((mmio_read(USBFS_BASE + USBFS_INT_FG_OFF, 2) & USBFS_UIF_BUS_RST) != 0,
          "INT_FG BUS_RST set");
    CHECK(irq45_pending(), "IRQ 45 pended on bus reset");

    if (failures) { printf("%d failures\n", failures); return 1; }
    printf("all usbfs tests passed\n");
    return 0;
}
