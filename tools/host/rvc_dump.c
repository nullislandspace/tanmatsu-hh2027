// Dumps what rv32.c's RV32C expander makes of every 16-bit encoding, as a
// flat stream of 32-bit instructions. tools/host/rvc_check.sh disassembles
// that stream and compares it against binutils' own reading of the same
// halfwords. Run with: make rvc-check
#include "rv32.c"
#include <stdio.h>

int main(void) {
    FILE* f = fopen("work/rvc_expanded.bin", "wb");
    if (!f) return 1;
    for (unsigned h = 0; h < 65536; h++) {
        uint32_t e = rv32_expand_c(h);
        if (e == C_ILLEGAL) e = 0;  // objdump reports these as data
        uint8_t b[4] = {(uint8_t)e, (uint8_t)(e >> 8), (uint8_t)(e >> 16), (uint8_t)(e >> 24)};
        fwrite(b, 1, 4, f);
    }
    fclose(f);
    return 0;
}
