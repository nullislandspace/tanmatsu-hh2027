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
    CHECK((mmio_read(USBFS_BASE + USBFS_INT_ST_OFF, 1) & 0xFu) == 2u,
          "INT_ST ep == 2");
    CHECK((mmio_read(USBFS_BASE + USBFS_INT_ST_OFF, 1) & (1u << 6)) != 0,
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
    CHECK(((mmio_read(USBFS_BASE + USBFS_INT_ST_OFF, 1) >> 4) & 0x3u) == USBFS_TOKEN_IN,
          "INT_ST token IN on drain");

    // Bus reset.
    m.pfic.ipr[CH643_IRQ_USBFS >> 5] &= ~(1u << (CH643_IRQ_USBFS & 31));
    mmio_write(USBFS_BASE + USBFS_INT_EN_OFF, 1, USBFS_UIE_BUS_RST);
    ch643_usbfs_bus_reset();
    CHECK((mmio_read(USBFS_BASE + USBFS_INT_FG_OFF, 2) & USBFS_UIF_BUS_RST) != 0,
          "INT_FG BUS_RST set");
    CHECK(irq45_pending(), "IRQ 45 pended on bus reset");

    // 3.2: FSUSBSetup sequence leaves expected derived state.
    mmio_write(USBFS_BASE + USBFS_BASE_CTRL_OFF, 1, USBFS_RESET_SIE | USBFS_CLR_ALL);
    mmio_write(USBFS_BASE + USBFS_BASE_CTRL_OFF, 1, 0);
    CHECK(!m.usbfs.dev_pu_en && !m.usbfs.int_busy && !m.usbfs.dma_en,
          "BASE_CTRL reset clears derived state");
    CHECK(!m.usbfs.port_en && !m.usbfs.pd_dis, "reset clears UDEV_CTRL derived state");
    // USBFS_InternalFinishSetup: EP1 TX, EP2 RX, EP DMA pointers.
    mmio_write(USBFS_BASE + 12, 1, 0x40);  // UEP4_1_MOD = RB_UEP1_TX_EN
    mmio_write(USBFS_BASE + 13, 1, 0x08);  // UEP2_3_MOD = RB_UEP2_RX_EN
    mmio_write(USBFS_BASE + 0x10 + 0 * 4, 4, 0x20001000u);
    mmio_write(USBFS_BASE + 0x10 + 1 * 4, 4, 0x20001100u);
    mmio_write(USBFS_BASE + 0x10 + 2 * 4, 4, 0x20001200u);
    mmio_write(USBFS_BASE + 0x10 + 3 * 4, 4, 0x20001300u);
    mmio_write(USBFS_BASE + USBFS_INT_EN_OFF, 1,
               USBFS_UIE_SUSPEND | USBFS_UIE_TRANSFER | USBFS_UIE_BUS_RST);
    mmio_write(USBFS_BASE + USBFS_BASE_CTRL_OFF, 1,
               USBFS_DEV_PU_EN | USBFS_INT_BUSY | USBFS_DMA_EN);
    mmio_write(USBFS_BASE + USBFS_UDEV_CTRL_OFF, 1, USBFS_PD_DIS | USBFS_PORT_EN);
    CHECK(m.usbfs.dev_pu_en && m.usbfs.int_busy && m.usbfs.dma_en,
          "BASE_CTRL PU_EN/INT_BUSY/DMA_EN tracked");
    CHECK(m.usbfs.port_en && m.usbfs.pd_dis, "UDEV_CTRL PORT_EN/PD_DIS tracked");
    CHECK(m.usbfs.ep_tx_en[1] && !m.usbfs.ep_rx_en[1], "EP1 TX_EN tracked");
    CHECK(m.usbfs.ep_rx_en[2] && !m.usbfs.ep_tx_en[2], "EP2 RX_EN tracked");
    CHECK(usbfs_ep_buf(2) == ch643_ram() + 0x1200, "UEP2_DMA resolves to guest RAM");
    CHECK(mmio_read(USBFS_BASE + USBFS_BASE_CTRL_OFF, 1) ==
          (USBFS_DEV_PU_EN | USBFS_INT_BUSY | USBFS_DMA_EN), "BASE_CTRL read-back");
    // Reset again: derived EP state cleared.
    mmio_write(USBFS_BASE + USBFS_BASE_CTRL_OFF, 1, USBFS_RESET_SIE | USBFS_CLR_ALL);
    CHECK(!m.usbfs.ep_tx_en[1] && !m.usbfs.ep_rx_en[2], "reset clears EP enables");

    // 3.4: DMA1 channel 7 is the single model (CFGR EN copies, CNTR clears).
    memcpy(ch643_ram() + 0x1000, "ABCD", 4);
    mmio_write(DMA1_BASE + 0x80 + 0x00, 4, 0);            // CFGR
    mmio_write(DMA1_BASE + 0x80 + 0x0c, 4, 0x20001000u); // MADDR (source)
    mmio_write(DMA1_BASE + 0x80 + 0x08, 4, 0x20001100u); // PADDR (dest)
    mmio_write(DMA1_BASE + 0x80 + 0x04, 4, 1);           // CNTR = 1 word
    mmio_write(DMA1_BASE + 0x80 + 0x00, 4, 1);           // CFGR EN
    CHECK(memcmp(ch643_ram() + 0x1100, "ABCD", 4) == 0, "DMA7 copies memory to memory");
    CHECK(mmio_read(DMA1_BASE + 0x80 + 0x04, 4) == 0, "DMA7 CNTR cleared after copy");

    if (failures) { printf("%d failures\n", failures); return 1; }
    printf("all usbfs tests passed\n");
    return 0;
}
