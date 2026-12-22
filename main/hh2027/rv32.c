// RV32IMAC + Zicsr, opcode by opcode. See rv32.h for the machine model this
// interpreter is written for.
#include "rv32.h"
#include <string.h>

// --- field helpers ---------------------------------------------------------

static inline uint32_t sext(uint32_t v, unsigned bits) {
    uint32_t m = 1u << (bits - 1);
    return (v ^ m) - m;
}
static inline uint32_t bits(unsigned v, unsigned hi, unsigned lo) {
    return (v >> lo) & ((1u << (hi - lo + 1)) - 1);
}
static inline uint32_t bit(unsigned v, unsigned i) {
    return (v >> i) & 1u;
}

// Immediates, read straight out of an instruction. Only the cases that need
// one compute it: the run loop used to decode all four for every instruction.
static inline int32_t imm_i_of(uint32_t insn) {
    return (int32_t)insn >> 20;
}
static inline int32_t imm_s_of(uint32_t insn) {  // S-type: imm[11:5] is insn[31:25], bit 31 is the sign
    return sext(bits(insn, 31, 25) << 5 | bits(insn, 11, 7), 12);
}
static inline int32_t imm_b_of(uint32_t insn) {
    return sext(bit(insn, 31) << 12 | bits(insn, 30, 25) << 5 | bits(insn, 11, 8) << 1 | bit(insn, 7) << 11, 13);
}
static inline int32_t imm_j_of(uint32_t insn) {
    return sext(bit(insn, 31) << 20 | bits(insn, 30, 21) << 1 | bit(insn, 20) << 11 | bits(insn, 19, 12) << 12, 21);
}

// --- guest memory ----------------------------------------------------------

// Guest memory is a flat map of windows. map_at answers with the host pointer
// for a range, or 0 when the address is not emulated memory at all.
static inline uint8_t* map_at(const rv32_window* map, uint32_t addr, unsigned len) {
    for (unsigned i = 0; i < 4; i++) {
        const rv32_window* w = &map[i];
        if (!w->host) continue;
        if (addr >= w->addr && addr - w->addr + len <= w->size) return w->host + (addr - w->addr);
    }
    return 0;
}

// A windowed access is one load or one store, not a byte at a time: the P4 does
// unaligned accesses itself, and the guest's are all over the place. size is 1,
// 2 or 4; windowed loads sign-extend, callers mask where they must not.
static inline bool map_load(const rv32_window* map, uint32_t addr, unsigned size, uint32_t* out) {
    uint8_t* p = map_at(map, addr, size);
    if (!p) return false;
    switch (size) {
        case 1:
            *out = (uint32_t)(int32_t)(int8_t)p[0];
            break;
        case 2: {
            uint16_t half;
            memcpy(&half, p, sizeof half);
            *out = (uint32_t)(int32_t)(int16_t)half;
            break;
        }
        case 4:
            memcpy(out, p, sizeof(uint32_t));
            break;
        default:
            return false;
    }
    return true;
}

static inline bool map_store(const rv32_window* map, uint32_t addr, unsigned size, uint32_t value) {
    uint8_t* p = map_at(map, addr, size);
    if (!p) return false;
    switch (size) {
        case 1:
            p[0] = (uint8_t)value;
            break;
        case 2: {
            uint16_t half = (uint16_t)value;
            memcpy(p, &half, sizeof half);
            break;
        }
        case 4:
            memcpy(p, &value, sizeof value);
            break;
        default:
            return false;
    }
    return true;
}

// Emulated memory, or a peripheral: every access the interpreter makes goes
// through one of these two, with the map and the peripheral table in hand. The
// run loop has its own copy of both; mem_load is what the paths outside the
// loop (the trap vector fetch) use, straight off the cpu.
static inline bool access_load(const rv32_window* map, const rv32_ops* ops, uint32_t addr, unsigned size,
                               uint32_t* out) {
    if (map_load(map, addr, size, out)) return true;
    if (ops->mmio_read) {
        *out = sext(ops->mmio_read(addr, size), size * 8);
        return true;
    }
    return false;
}

static bool mem_load(rv32_t* cpu, uint32_t addr, unsigned size, uint32_t* out) {
    return access_load(cpu->windows, cpu->ops, addr, size, out);
}

// --- RV32C expander --------------------------------------------------------
//
// Every field mapping here was fitted against binutils: assemble each
// compressed form, read the 32-bit encoding it relaxes to, and compare.
// tools/host/rvc_check.sh re-runs that comparison over all 65536 encodings.

#define C_ILLEGAL 0u

static uint32_t enc_r(uint32_t f7, uint32_t rs2, uint32_t rs1, uint32_t f3, uint32_t rd, uint32_t op) {
    return (f7 << 25) | (rs2 << 20) | (rs1 << 15) | (f3 << 12) | (rd << 7) | op;
}
static uint32_t enc_i(uint32_t imm, uint32_t rs1, uint32_t f3, uint32_t rd, uint32_t op) {
    return ((imm & 0xfffu) << 20) | (rs1 << 15) | (f3 << 12) | (rd << 7) | op;
}
static uint32_t enc_s(uint32_t imm, uint32_t rs2, uint32_t rs1, uint32_t f3, uint32_t op) {
    return (bits(imm, 11, 5) << 25) | (rs2 << 20) | (rs1 << 15) | (f3 << 12) | (bits(imm, 4, 0) << 7) | op;
}
static uint32_t enc_b(uint32_t imm, uint32_t rs2, uint32_t rs1, uint32_t f3) {
    return (bit(imm, 12) << 31) | (bits(imm, 10, 5) << 25) | (rs2 << 20) | (rs1 << 15) | (f3 << 12) |
           (bits(imm, 4, 1) << 8) | (bit(imm, 11) << 7) | 0x63u;
}
static uint32_t enc_j(uint32_t imm, uint32_t rd) {
    return (bit(imm, 20) << 31) | (bits(imm, 19, 12) << 12) | (bit(imm, 11) << 20) | (bits(imm, 10, 1) << 21) |
           (rd << 7) | 0x6fu;
}

// The jump offset (C.J, C.JAL): 12 bits, bit 0 always clear.
static uint32_t c_jump_imm(uint32_t c) {
    return bit(c, 3) << 1 | bit(c, 4) << 2 | bit(c, 5) << 3 | bit(c, 11) << 4 | bit(c, 2) << 5 | bit(c, 7) << 6 |
           bit(c, 6) << 7 | bit(c, 9) << 8 | bit(c, 10) << 9 | bit(c, 8) << 10 | bit(c, 12) << 11;
}
// The branch offset (C.BEQZ, C.BNEZ): 8 bits, bit 0 always clear.
static uint32_t c_branch_imm(uint32_t c) {
    return bit(c, 3) << 1 | bit(c, 4) << 2 | bit(c, 10) << 3 | bit(c, 11) << 4 | bit(c, 2) << 5 | bit(c, 5) << 6 |
           bit(c, 6) << 7 | bit(c, 12) << 8;
}
// A 6-bit signed immediate: nzimm[5] = c[12], nzimm[4:0] = c[6:2].
static uint32_t c_sext6(uint32_t c) {
    return sext(bits(c, 12, 12) << 5 | bits(c, 6, 2), 6);
}
// The shift amount: shamt[4:0] = c[6:2], shamt[5] = c[12].
static uint32_t c_shamt(uint32_t c) {
    return bit(c, 12) << 5 | bits(c, 6, 2);
}

static uint32_t rv32_expand_c(uint32_t c) {
    unsigned q  = c & 3u;
    unsigned f3 = bits(c, 15, 13);

    if (q == 0) {
        if (f3 == 0) {  // C.ADDI4SPN
            if (bits(c, 12, 5) == 0) return C_ILLEGAL;
            uint32_t imm = bit(c, 6) << 2 | bit(c, 5) << 3 | bit(c, 11) << 4 | bit(c, 12) << 5 | bit(c, 7) << 6 |
                           bit(c, 8) << 7 | bit(c, 9) << 8 | bit(c, 10) << 9;
            return enc_i(imm, 2, 0, 8 + bits(c, 4, 2), 0x13u);
        }
        if (f3 == 2 || f3 == 6) {  // C.LW / C.SW
            uint32_t imm = bit(c, 5) << 6 | bit(c, 12) << 5 | bit(c, 11) << 4 | bit(c, 10) << 3 | bit(c, 6) << 2;
            uint32_t rs1 = 8 + bits(c, 9, 7), r = 8 + bits(c, 4, 2);
            return f3 == 2 ? enc_i(imm, rs1, 2, r, 0x03u) : enc_s(imm, r, rs1, 2, 0x23u);
        }
        return C_ILLEGAL;  // C.FLD/C.FLW/C.FSD/C.FSW: no FP on the CH643
    }

    if (q == 1) {
        uint32_t rd = bits(c, 11, 7);
        switch (f3) {
            case 0:  // C.ADDI
                return enc_i(c_sext6(c), rd, 0, rd, 0x13u);
            case 1:  // C.JAL: c[12:2] are all immediate bits, so nothing is reserved
                return enc_j(sext(c_jump_imm(c), 12), 1);
            case 2:  // C.LI: nzimm[5] is just the sign bit here
                return enc_i(c_sext6(c), 0, 0, rd, 0x13u);
            case 3: {  // C.ADDI16SP when rd is the stack pointer, else C.LUI
                if (rd == 2) {
                    uint32_t imm = bit(c, 6) << 4 | bit(c, 2) << 5 | bit(c, 5) << 6 | bit(c, 3) << 7 | bit(c, 4) << 8 |
                                   bit(c, 12) << 9;
                    return enc_i(sext(imm, 10), 2, 0, 2, 0x13u);
                }
                uint32_t imm = c_sext6(c);
                if (imm == 0) return C_ILLEGAL;  // c.lui rd,0 has no encoding
                return ((imm & 0xfffffu) << 12) | (rd << 7) | 0x37u;
            }
            case 4: {
                uint32_t rd3 = 8 + bits(c, 9, 7), rs2 = 8 + bits(c, 4, 2);
                unsigned hi = bits(c, 11, 10);
                if (hi == 0) {  // C.SRLI
                    uint32_t sh = c_shamt(c);
                    if (sh == 0 || sh > 31) return C_ILLEGAL;  // c.srli64 / shamt[5]
                    return enc_i(c_shamt(c), rd3, 5, rd3, 0x13u);
                }
                if (hi == 1) {  // C.SRAI
                    uint32_t sh = c_shamt(c);
                    if (sh == 0 || sh > 31) return C_ILLEGAL;  // c.srai64 / shamt[5]
                    return enc_r(0x20, c_shamt(c), rd3, 5, rd3, 0x13u);
                }
                if (hi == 2) return enc_i(c_sext6(c), rd3, 7, rd3, 0x13u);  // C.ANDI
                if (bit(c, 12)) return C_ILLEGAL;                           // C.ADDW/C.SUBW: RV64 only
                unsigned              sel   = bits(c, 6, 5);                // C.SUB / C.XOR / C.OR / C.AND
                static const uint32_t f7[4] = {0x20u, 0u, 0u, 0u};
                static const uint32_t f3[4] = {0u, 4u, 6u, 7u};
                return enc_r(f7[sel], rs2, rd3, f3[sel], rd3, 0x33u);
            }
            case 5:  // C.J
                return enc_j(sext(c_jump_imm(c), 12), 0);
            case 6:  // C.BEQZ
                return enc_b(sext(c_branch_imm(c), 9), 0, 8 + bits(c, 9, 7), 0);
            case 7:  // C.BNEZ
                return enc_b(sext(c_branch_imm(c), 9), 0, 8 + bits(c, 9, 7), 1);
        }
        return C_ILLEGAL;
    }

    if (q == 2) {
        // Here c[12] belongs to the immediate or shift amount, so the group is
        // chosen by funct3 and c[12] is read as part of the field.
        uint32_t rd = bits(c, 11, 7);
        switch (f3) {
            case 0: {  // C.SLLI
                uint32_t sh = c_shamt(c);
                if (sh == 0 || sh > 31) return C_ILLEGAL;  // c.slli64 / shamt[5]
                return enc_i(sh, rd, 1, rd, 0x13u);
            }
            case 2: {  // C.LWSP
                if (rd == 0) return C_ILLEGAL;
                uint32_t imm = bit(c, 3) << 7 | bit(c, 2) << 6 | bit(c, 12) << 5 | bit(c, 6) << 4 | bit(c, 5) << 3 |
                               bit(c, 4) << 2;
                return enc_i(imm, 2, 2, rd, 0x03u);
            }
            case 4: {
                uint32_t rs2 = bits(c, 6, 2);  // c[6:2]: a full register, not x8-x15
                if (!bit(c, 12)) {             // C.JR / C.MV
                    if (rs2 == 0) {
                        if (rd == 0) return C_ILLEGAL;
                        return enc_i(0, rd, 0, 0, 0x67u);
                    }
                    return enc_r(0, rs2, 0, 0, rd, 0x33u);  // C.MV = add rd, x0, rs2
                }
                if (rs2 == 0) {  // C.EBREAK / C.JALR
                    if (rd == 0) return 0x00100073u;
                    return enc_i(0, rd, 0, 1, 0x67u);
                }
                return enc_r(0, rs2, rd, 0, rd, 0x33u);  // C.ADD
            }
            case 6: {  // C.SWSP: the stored register is c[6:2], not c[11:7]
                uint32_t imm = bit(c, 8) << 7 | bit(c, 7) << 6 | bit(c, 12) << 5 | bit(c, 11) << 4 | bit(c, 10) << 3 |
                               bit(c, 9) << 2;
                return enc_s(imm, bits(c, 6, 2), 2, 2, 0x23u);
            }
        }
        return C_ILLEGAL;  // the FP forms
    }

    return C_ILLEGAL;  // quadrant 3 is FP and Zcb, neither of which the CH643 has
}

// --- CSRs ------------------------------------------------------------------

#define HH_MSTATUS_MIE  0x00000008u
#define HH_MSTATUS_MPIE 0x00000080u
#define HH_MSTATUS_MPP  0x00001800u

static uint32_t csr_read(rv32_t* cpu, unsigned addr) {
    switch (addr) {
        case 0x300:
            return cpu->mstatus;
        case 0x301:
            return cpu->mstatus & 0x1808u;  // mas: MIE + MPP only
        case 0x305:
            return cpu->mtvec;
        case 0x340:
            return cpu->mscratch;
        case 0x341:
            return cpu->mepc;
        case 0x342:
            return cpu->mcause;
        case 0x343:
            return cpu->mtval;
        case 0x804:
            return cpu->intsyscr;  // INTSYSCR: bit 0 enables HPE
        default:
            return 0;
    }
}

static void csr_write(rv32_t* cpu, unsigned addr, uint32_t value) {
    switch (addr) {
        case 0x300:
            cpu->mstatus = value;
            break;
        case 0x305:
            cpu->mtvec = value;
            break;
        case 0x340:
            cpu->mscratch = value;
            break;
        case 0x341:
            cpu->mepc = value;
            break;
        case 0x342:
            cpu->mcause = value;
            break;
        case 0x343:
            cpu->mtval = value;
            break;
        case 0x804:
            cpu->intsyscr = value;
            break;
        default:
            break;  // unimplemented CSRs read as 0 and drop writes
    }
}

// HPE (QingKe V4 hardware prologue/epilogue): on an interrupt the core
// saves ra, t0-t2, a0-a7 and t3-t6 in a hardware register stack, and mret
// restores them. The firmware's IRQ_HANDLER bodies are naked "call body;
// mret" and clobber exactly those registers, so without this every
// interrupt destroys the interrupted code's registers. Exceptions push a
// marker frame only, so an exception's mret cannot pop an interrupt frame.
static const unsigned hpe_regs[16] = {1, 5, 6, 7, 10, 11, 12, 13, 14, 15, 16, 17, 28, 29, 30, 31};

static void hpe_push(rv32_t* cpu, bool is_interrupt) {
    if (!(cpu->intsyscr & 1u) || cpu->hpe_depth >= 8) return;
    unsigned d = cpu->hpe_depth++;
    cpu->hpe_is_interrupt[d] = is_interrupt;
    if (is_interrupt)
        for (unsigned i = 0; i < 16; i++) cpu->hpe_saved[d][i] = cpu->x[hpe_regs[i]];
}

static void hpe_pop(rv32_t* cpu) {
    if (cpu->hpe_depth == 0) return;
    unsigned d = --cpu->hpe_depth;
    if (cpu->hpe_is_interrupt[d])
        for (unsigned i = 0; i < 16; i++) cpu->x[hpe_regs[i]] = cpu->hpe_saved[d][i];
}

void rv32_trap(rv32_t* cpu, uint32_t cause, uint32_t value) {
    hpe_push(cpu, cause & 0x80000000u);
    cpu->mepc   = cpu->pc;
    cpu->mcause = cause;
    cpu->mtval  = value;
    uint32_t m  = cpu->mstatus;
    cpu->mstatus =
        (m & ~(HH_MSTATUS_MIE | HH_MSTATUS_MPIE | HH_MSTATUS_MPP)) | ((m & HH_MSTATUS_MIE) << 4) | HH_MSTATUS_MPP;
    uint32_t t    = cpu->mtvec;
    uint32_t base = t & ~3u;
    uint32_t slot = base + 4u * (cause & 0x3fu);
    if ((t & 3u) == 3u) {
        // Mode 3 is the CH32/CH643 hardware vector table: the core reads the
        // handler's address out of the .init InterruptVector table (which is
        // full of .words, not jumps) and starts there. Entry 0 is the reset
        // vector, which the core fetches as an instruction instead.
        uint32_t handler = base;
        if (mem_load(cpu, slot, 4, &handler))
            cpu->pc = handler;
        else
            cpu->pc = base;
    } else if ((t & 3u) == 1u) {
        cpu->pc = slot;  // standard vectored mode: the slot is code
    } else {
        cpu->pc = base;  // direct mode, also where exceptions land elsewhere
    }
}

// An exception reports the address of the instruction that faulted, so the
// firmware's handler can print it and an mret would retry that same
// instruction. cpu->pc has already moved past it, so put it back.
static void fail(rv32_t* cpu, uint32_t faulting_pc, uint32_t cause, uint32_t value) {
    if (cpu->ops->exception) cpu->ops->exception(cpu, cause, value);
    cpu->faulted     = true;
    cpu->fault_cause = cause;
    cpu->fault_value = value;
    cpu->pc          = faulting_pc;
    rv32_trap(cpu, cause, value);
}

// --- the interpreter -------------------------------------------------------

// Indexed by funct3: 0 lb, 1 lh, 2 lw, 3 reserved, 4 lbu, 5 lhu, 6 lwu.
static const unsigned load_size[8] = {1, 2, 4, 0, 1, 2, 4, 0};

rv32_stop rv32_run(rv32_t* cpu, uint64_t insns) {
    // The loop keeps the machine in locals: the register file, pc, the memory
    // map, the cycle counter and the instruction count all live in host
    // registers and are written back to the cpu only when something outside the
    // loop has to see them or change them (a peripheral callback, a trap, a
    // halt). `ip` is the address of the instruction being executed and `pc` the
    // address of the next one, which is what a fault has to report.
    if (cpu->halted) return RV32_HALT;

    uint32_t* const x   = cpu->x;
    // The windows are set up by the machine, never by an instruction, so a
    // private copy of them is exact.
    const rv32_ops* ops = cpu->ops;
    rv32_window     map[4];
    memcpy(map, cpu->windows, sizeof map);

    uint32_t       pc       = cpu->pc;
    uint64_t       cycles   = cpu->cycles;
    uint64_t       nin      = 0;  // instructions run since the last write-back
    uint64_t       next_irq = cpu->next_irq_cycle;
    const uint32_t cpi      = cpu->cycles_per_insn;

    // clang-format off
// FLUSH and REFRESH are comma expressions, not statement blocks: a peripheral
// access has to publish the locals *before* the callback runs, and the machine
// reads cpu->cycles (SysTick's counter, the row-scan and TIM2 schedules) and
// cpu->pc from inside that callback. Left in registers they would read stale.
#define FLUSH()                                                        \
    (cpu->pc = pc, cpu->cycles = cycles, cpu->insns += nin, nin = 0,  \
     cpu->next_irq_cycle = next_irq, (void)0)
#define REFRESH()                                                      \
    (pc = cpu->pc, cycles = cpu->cycles, next_irq = cpu->next_irq_cycle, \
     memcpy(map, cpu->windows, sizeof map), (void)0)
// A windowed access needs no callback; a peripheral one does, so it is charged
// through FLUSH/REFRESH around the read or write.
#define PERIPH_LOAD(addr, size, out)                                                    \
    (FLUSH(), ops->mmio_read ? (*out = sext(ops->mmio_read((addr), (size)), (size) * 8), \
                                cycles = cpu->cycles, next_irq = cpu->next_irq_cycle, true) \
                             : false)
#define G_LOAD(addr, size, out) (map_load(map, (addr), (size), (out)) || PERIPH_LOAD((addr), (size), (out)))
#define G_STORE(addr, size, value)                                                      \
    (map_store(map, (addr), (size), (value)) ||                                         \
     (FLUSH(), ops->mmio_write ? (ops->mmio_write((addr), (size), (value)),            \
                                  cycles = cpu->cycles, next_irq = cpu->next_irq_cycle, true) \
                               : false))
#define TRAP_AT(ip, cause, value)     \
    (FLUSH(), fail(cpu, (ip), (cause), (value)), REFRESH(), (void)0)
    // clang-format on

    for (uint64_t n = 0; n < insns; n++) {
        uint32_t ip = pc;

        // Interrupts land on instruction boundaries: the instruction at pc has
        // not run yet, so mepc = pc makes mret resume exactly at it. Checking
        // this after advancing pc would silently eat one instruction per
        // interrupt, which corrupted a CRC mid-loop.
        if (cycles >= next_irq) {
            FLUSH();
            uint32_t cause = ops->irq_poll ? ops->irq_poll(cpu) : 0;
            if (cause) {
                rv32_trap(cpu, cause, 0);
                REFRESH();
                continue;
            }
            // Nothing to take, so the instruction at pc runs after all: irq_poll
            // only moved the deadline, which is the one thing to pick up here.
            // Ending this iteration instead would burn part of the slice's
            // instruction budget on polling and let the row scan drift against
            // the core's own clock.
            next_irq = cpu->next_irq_cycle;
        }

        // Fetch. The common case is one 4-byte read out of a window, which
        // covers a full instruction and, for a compressed one, the halfword
        // that has to be looked at anyway.
        uint32_t insn, half, ilen;
        uint8_t* f = map_at(map, ip, 4);
        if (f) {
            uint32_t word;
            memcpy(&word, f, sizeof word);
            half = word & 0xffffu;
            if ((half & 3u) == 3u) {
                insn = word;
                ilen = 4;
            } else {
                insn = rv32_expand_c(half);
                if (insn == C_ILLEGAL) {
                    TRAP_AT(ip, 2, half);
                    continue;
                }
                ilen = 2;
            }
        } else {
            // Not flat emulated memory, or an instruction that would run off
            // the end of a window: halfword at a time, peripherals included.
            if (!G_LOAD(ip, 2, &half)) {
                TRAP_AT(ip, 1, ip);
                continue;
            }
            if ((half & 3u) == 3u) {
                // A 32-bit instruction may sit at pc % 4 == 2 when the one
                // before it was compressed - binutils does exactly that in this
                // firmware (0x2678 c.lui then 0x267a addi), and the core
                // fetches it fine.
                if (!G_LOAD(ip, 4, &insn)) {
                    TRAP_AT(ip, 1, ip);
                    continue;
                }
                ilen = 4;
            } else {
                insn = rv32_expand_c(half & 0xffffu);
                if (insn == C_ILLEGAL) {
                    TRAP_AT(ip, 2, half);
                    continue;
                }
                ilen = 2;
            }
        }

        pc = ip + ilen;
        nin++;
        cycles += cpi;

        // rs2 doubles as the shift amount: both are insn[24:20]. The other
        // fields and the remaining immediates are read by the cases that have
        // one, not here.
        uint32_t rd = bits(insn, 11, 7), rs1 = bits(insn, 19, 15), rs2 = bits(insn, 24, 20), f3 = bits(insn, 14, 12);
        int32_t  imm_i = imm_i_of(insn);  // OP-IMM, LOAD, JALR
        uint32_t a, b, v;

        switch (insn & 0x7fu) {
            case 0x37:
                // LUI: the upper immediate is the instruction with its low 12
                // bits cleared, so sign extension comes for free.
                if (rd) x[rd] = insn & 0xfffff000u;
                continue;  // LUI
            case 0x17:
                if (rd) x[rd] = ip + (insn & 0xfffff000u);
                continue;  // AUIPC

            case 0x13:  // OP-IMM
                a = x[rs1];
                switch (f3) {
                    case 0:
                        if (rd) x[rd] = a + (uint32_t)imm_i;
                        break;
                    case 1:
                        // SLLI: insn[31:25] has to be zero apart from a shamt[5]
                        // that this core does not have.
                        if (bits(insn, 31, 25)) {
                            TRAP_AT(ip, 2, insn);
                            break;
                        }
                        if (rd) x[rd] = a << (rs2 & 0x1f);
                        break;
                    case 2:
                        if (rd) x[rd] = (uint32_t)((int32_t)a < imm_i);
                        break;
                    case 3:
                        if (rd) x[rd] = a < (uint32_t)imm_i;
                        break;
                    case 4:
                        if (rd) x[rd] = a ^ (uint32_t)imm_i;
                        break;
                    case 5:
                        uint32_t f7 = bits(insn, 31, 25);  // 0 = srl, 0x20 = sra
                        if (f7 != 0 && f7 != 0x20) {
                            TRAP_AT(ip, 2, insn);
                            break;
                        }
                        if (rd) x[rd] = f7 ? (uint32_t)((int32_t)a >> (rs2 & 0x1f)) : (a >> (rs2 & 0x1f));
                        break;
                    case 6:
                        if (rd) x[rd] = a | (uint32_t)imm_i;
                        break;
                    default:
                        if (rd) x[rd] = a & (uint32_t)imm_i;
                        break;
                }
                continue;

            case 0x03: {  // LOAD
                uint32_t addr = x[rs1] + (uint32_t)imm_i;
                unsigned size = load_size[f3];
                if (!size) {
                    TRAP_AT(ip, 2, insn);
                    continue;
                }
                if (!G_LOAD(addr, size, &v)) {
                    TRAP_AT(ip, 5, addr);
                    continue;
                }
                if (f3 >= 4) v &= size == 4 ? 0xffffffffu : (1u << (8 * size)) - 1;  // lbu/lhu/lwu
                if (rd) x[rd] = v;
                continue;
            }

            case 0x23: {  // STORE
                uint32_t addr = x[rs1] + (uint32_t)imm_s_of(insn);
                if (f3 > 2) {
                    TRAP_AT(ip, 2, insn);
                    continue;
                }
                if (!G_STORE(addr, 1u << f3, x[rs2])) TRAP_AT(ip, 7, addr);
                continue;
            }

            case 0x63: {  // BRANCH
                if (f3 == 2 || f3 == 3) {
                    TRAP_AT(ip, 2, insn);
                    continue;
                }
                a = x[rs1];
                b = x[rs2];
                bool take;
                switch (f3) {
                    case 0:
                        take = a == b;
                        break;
                    case 1:
                        take = a != b;
                        break;
                    case 4:
                        take = (int32_t)a < (int32_t)b;
                        break;
                    case 5:
                        take = (int32_t)a >= (int32_t)b;
                        break;
                    case 6:
                        take = a < b;
                        break;
                    default:
                        take = a >= b;
                        break;
                }
                if (take) pc = ip + (uint32_t)imm_b_of(insn);
                continue;
            }

            case 0x6f:  // JAL
                if (rd) x[rd] = ip + ilen;
                pc = ip + (uint32_t)imm_j_of(insn);
                continue;

            case 0x67:  // JALR
                if (f3) {
                    TRAP_AT(ip, 2, insn);
                    continue;
                }
                a = x[rs1];
                if (rd) x[rd] = (ip + ilen) & ~1u;
                pc = (a + (uint32_t)imm_i) & ~1u;
                continue;

            case 0x33: {  // OP-REG
                a           = x[rs1];
                b           = x[rs2];
                uint32_t f7 = bits(insn, 31, 25);
                if (f7 == 1) {  // MUL/DIV/REM
                    if (b) {
                        switch (f3) {
                            case 0:
                                v = a * b;
                                break;
                            case 1:
                                v = (uint32_t)(((int64_t)(int32_t)a * (int64_t)(int32_t)b) >> 32);
                                break;
                            case 2:
                                v = (uint32_t)(((int64_t)(int32_t)a * (int64_t)b) >> 32);
                                break;
                            case 3:
                                v = (uint32_t)(((int64_t)a * (int64_t)b) >> 32);
                                break;
                            case 4:
                                v = (uint32_t)((int32_t)a / (int32_t)b);
                                break;
                            case 5:
                                v = a / b;
                                break;
                            case 6:
                                v = (uint32_t)((int32_t)a % (int32_t)b);
                                break;
                            default:
                                v = a % b;
                                break;
                        }
                    } else {
                        v = (f3 == 4 || f3 == 6) ? a : 0xffffffffu;
                    }
                    if (rd) x[rd] = v;
                    continue;
                }
                if (f7 != 0 && f7 != 0x20) {
                    TRAP_AT(ip, 2, insn);
                    continue;
                }
                switch (f3) {
                    case 0:
                        v = (f7 & 0x20) ? a - b : a + b;
                        break;
                    case 1:
                        v = a << (b & 0x1f);
                        break;
                    case 2:
                        v = (uint32_t)((int32_t)a < (int32_t)b);
                        break;
                    case 3:
                        v = a < b;
                        break;
                    case 4:
                        v = a ^ b;
                        break;
                    case 5:
                        v = (f7 & 0x20) ? (uint32_t)((int32_t)a >> (b & 0x1f)) : (a >> (b & 0x1f));
                        break;
                    case 6:
                        v = a | b;
                        break;
                    default:
                        v = a & b;
                        break;
                }
                if (rd) x[rd] = v;
                continue;
            }

            case 0x0f:
                continue;  // FENCE / FENCE.I: nothing to order

            case 0x73: {  // SYSTEM
                uint32_t zimm = bits(insn, 31, 20);
                if (f3 == 0) {
                    // These four are named by imm[31:20], which is zimm: ECALL
                    // 0x000, EBREAK 0x001, WFI 0x102, MRET 0x302.
                    if (zimm == 0x000) {  // ECALL: the firmware has no ecall path
                        TRAP_AT(ip, 11, 0);
                    } else if (zimm == 0x001) {  // EBREAK
                        TRAP_AT(ip, 1, 0);
                    } else if (zimm == 0x102) {  // WFI
                        if (ops->wfi_wakes && ops->wfi_wakes(cpu)) {
                            REFRESH();
                            continue;
                        }
                        pc = ip;  // resume at the WFI itself
                        FLUSH();
                        cpu->halted = true;
                        return RV32_HALT;
                    } else if (zimm == 0x302) {  // MRET
                        pc           = cpu->mepc;
                        uint32_t m   = cpu->mstatus;
                        cpu->mstatus = (m & ~(HH_MSTATUS_MIE | HH_MSTATUS_MPIE | HH_MSTATUS_MPP)) |
                                       ((m & HH_MSTATUS_MPIE) >> 4) | HH_MSTATUS_MPIE | HH_MSTATUS_MPP;
                        hpe_pop(cpu);
                    } else {
                        TRAP_AT(ip, 2, insn);
                    }
                    continue;
                }
                // f3 1..3 and 5..7 are the CSR reads and writes; f3 4 is the
                // one hole in the encoding. FENCE.I is not here at all, it is
                // opcode 0x0f.
                if (f3 == 4) {
                    TRAP_AT(ip, 2, insn);
                    continue;
                }
                uint32_t old = csr_read(cpu, zimm), src = (f3 >= 5) ? zimm : x[rs1];
                bool     wr = true;
                if (f3 == 2 && rs1 == 0) wr = false;  // CSRRS x0: read-only
                if (f3 == 3 && rs1 == 0) wr = false;  // CSRRC x0
                if (f3 == 6 && zimm == 0) wr = false;
                if (f3 == 7 && zimm == 0) wr = false;
                if (wr) {
                    if (f3 == 1 || f3 == 5)
                        csr_write(cpu, zimm, src);
                    else if (f3 == 2 || f3 == 6)
                        csr_write(cpu, zimm, old | src);
                    else
                        csr_write(cpu, zimm, old & ~src);
                }
                if (rd) x[rd] = old;
                continue;
            }

            default:
                TRAP_AT(ip, 2, insn);
                continue;
        }
    }
    FLUSH();
    return cpu->halted ? RV32_HALT : RV32_RUN;
}

#undef FLUSH
#undef REFRESH
#undef TRAP_AT
