// A small RV32IMAC + Zicsr interpreter: the CH643's own core, running the
// badge firmware exactly as it was linked (see badge.c).
//
// Guest memory is three flat windows (the two flash mirrors and RAM);
// anything else is a peripheral and goes through ops->mmio_read/write. The
// interpreter owns the core's cycle counter, which is what the chip's SysTick
// counts, so the machine's clock and the instruction stream cannot drift
// apart. `cycles_per_insn` is the one knob that says how fast the emulated
// core runs relative to the interpreter's own speed (see badge.c).
#pragma once
#include <stdbool.h>
#include <stdint.h>

typedef struct rv32 rv32_t;

typedef struct {
    uint32_t addr;  // guest address of host[0]
    uint8_t* host;
    uint32_t size;
} rv32_window;

typedef struct {
    uint32_t (*mmio_read)(uint32_t addr, unsigned size);
    void (*mmio_write)(uint32_t addr, unsigned size, uint32_t value);
    // Asked whenever cpu->cycles reaches cpu->next_irq_cycle. Returns the
    // cause to take now (0x80000000 | irq), or 0 for none, and moves
    // cpu->next_irq_cycle to when it wants to be asked again.
    uint32_t (*irq_poll)(rv32_t* cpu);
    // An exception happened (illegal instruction, access fault, ...).
    void (*exception)(rv32_t* cpu, uint32_t cause, uint32_t value);
    // Asked at a WFI. True means "there is already something to do", so the
    // WFI is a nop; false parks the core until the machine wakes it.
    bool (*wfi_wakes)(rv32_t* cpu);
} rv32_ops;

typedef enum {
    RV32_RUN,
    RV32_HALT,
    RV32_FAULT
} rv32_stop;

struct rv32 {
    uint32_t x[32];
    uint32_t pc;
    uint32_t mstatus, mtvec, mepc, mcause, mtval, mscratch, intsyscr;
    // HPE hardware stack: one frame per trap, 16 saved registers each.
    uint32_t hpe_saved[8][16];
    bool     hpe_is_interrupt[8];
    unsigned hpe_depth;

    rv32_window     windows[4];
    const rv32_ops* ops;

    uint64_t cycles;  // core cycles since reset: what SysTick counts
    uint64_t insns;
    uint64_t next_irq_cycle;  // when to ask ops->irq_poll
    uint32_t cycles_per_insn;

    bool        halted;  // wfi: resume when the machine has something to do
    bool        faulted;
    uint32_t    fault_cause, fault_value;
    const char* fault_text;
};

// Run until the cpu halts, faults, or `insns` instructions have run.
rv32_stop rv32_run(rv32_t* cpu, uint64_t insns);
// Take an interrupt or exception: cause has bit 31 set for an interrupt.
void      rv32_trap(rv32_t* cpu, uint32_t cause, uint32_t value);
