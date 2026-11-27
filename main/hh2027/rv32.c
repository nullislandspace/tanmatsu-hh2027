// RV32IMAC + Zicsr, opcode by opcode. See rv32.h for the machine model this
// interpreter is written for.
#include "rv32.h"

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

// --- guest memory ----------------------------------------------------------

static inline uint8_t* window_at(rv32_t* cpu, uint32_t addr, unsigned len) {
    for (unsigned i = 0; i < 4; i++) {
        const rv32_window* w = &cpu->windows[i];
        if (!w->host) continue;
        if (addr >= w->addr && addr - w->addr + len <= w->size) return w->host + (addr - w->addr);
    }
    return 0;
}

static bool mem_load(rv32_t* cpu, uint32_t addr, unsigned size, uint32_t* out) {
    uint8_t* p = window_at(cpu, addr, size);
    if (p) {
        uint32_t v = 0;
        for (unsigned i = 0; i < size; i++) v |= (uint32_t)p[i] << (8 * i);
        *out = sext(v, size * 8);  // loads sign-extend; callers mask where not
        return true;
    }
    if (cpu->ops->mmio_read) {
        *out = sext(cpu->ops->mmio_read(addr, size), size * 8);
        return true;
    }
    return false;
}

static bool mem_store(rv32_t* cpu, uint32_t addr, unsigned size, uint32_t value) {
    uint8_t* p = window_at(cpu, addr, size);
    if (p) {
        for (unsigned i = 0; i < size; i++) p[i] = (uint8_t)(value >> (8 * i));
        return true;
    }
    if (cpu->ops->mmio_write) {
        cpu->ops->mmio_write(addr, size, value);
        return true;
    }
    return false;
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
        default:
            break;  // unimplemented CSRs read as 0 and drop writes
    }
}

void rv32_trap(rv32_t* cpu, uint32_t cause, uint32_t value) {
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
    for (uint64_t n = 0; n < insns; n++) {
        if (cpu->halted) return RV32_HALT;

        // Interrupts land on instruction boundaries: the instruction at cpu->pc
        // has not run yet, so mepc = cpu->pc makes mret resume exactly at it.
        // Checking this after advancing cpu->pc would silently eat one
        // instruction per interrupt, which corrupted a CRC mid-loop.
        if (cpu->cycles >= cpu->next_irq_cycle) {
            uint32_t cause = cpu->ops->irq_poll ? cpu->ops->irq_poll(cpu) : 0;
            if (cause) {
                rv32_trap(cpu, cause, 0);
                continue;
            }
        }

        uint32_t pc = cpu->pc;
        uint32_t insn, half;
        unsigned ilen = 2;
        if (!mem_load(cpu, pc, 2, &half)) {
            fail(cpu, pc, 1, pc);
            continue;
        }
        if ((half & 3u) == 3u) {
            // A 32-bit instruction may sit at pc % 4 == 2 when the one before
            // it was compressed - binutils does exactly that in this firmware
            // (0x2678 c.lui then 0x267a addi), and the core fetches it fine.
            if (!mem_load(cpu, pc, 4, &insn)) {
                fail(cpu, pc, 1, pc);
                continue;
            }
            ilen = 4;
        } else {
            insn = rv32_expand_c(half & 0xffffu);
            if (insn == C_ILLEGAL) {
                fail(cpu, pc, 2, half);
                continue;
            }
        }

        cpu->pc = pc + ilen;
        cpu->insns++;
        cpu->cycles += cpu->cycles_per_insn;

        uint32_t rd = bits(insn, 11, 7), rs1 = bits(insn, 19, 15), rs2 = bits(insn, 24, 20), f3 = bits(insn, 14, 12),
                 f7 = bits(insn, 31, 25), zimm = bits(insn, 31, 20), shamt = bits(insn, 24, 20);
        int32_t  imm_i = (int32_t)insn >> 20;
        // S-type: imm[11:5] is insn[31:25] - bit 31 is the sign bit, so it has
        // to be part of the field, not just insn[30:25].
        int32_t  imm_s = sext(bits(insn, 31, 25) << 5 | bits(insn, 11, 7), 12);
        int32_t  imm_b =
            sext(bit(insn, 31) << 12 | bits(insn, 30, 25) << 5 | bits(insn, 11, 8) << 1 | bit(insn, 7) << 11, 13);
        int32_t imm_j =
            sext(bit(insn, 31) << 20 | bits(insn, 30, 21) << 1 | bit(insn, 20) << 11 | bits(insn, 19, 12) << 12, 21);
        // LUI/AUIPC take the 20-bit upper immediate, which is the instruction
        // with its low 12 bits cleared - sign extension comes for free.
        uint32_t imm_u = insn & 0xfffff000u;
        uint32_t a, b, v;

        switch (insn & 0x7fu) {
            case 0x37:
                if (rd) cpu->x[rd] = imm_u;
                continue;  // LUI
            case 0x17:
                if (rd) cpu->x[rd] = pc + imm_u;
                continue;  // AUIPC

            case 0x13:  // OP-IMM
                a = cpu->x[rs1];
                switch (f3) {
                    case 0:
                        if (rd) cpu->x[rd] = a + (uint32_t)imm_i;
                        break;
                    case 1:
                        if (f7) {
                            fail(cpu, pc, 2, insn);
                            break;
                        }
                        if (rd) cpu->x[rd] = a << (shamt & 0x1f);
                        break;
                    case 2:
                        if (rd) cpu->x[rd] = (uint32_t)((int32_t)a < imm_i);
                        break;
                    case 3:
                        if (rd) cpu->x[rd] = a < (uint32_t)imm_i;
                        break;
                    case 4:
                        if (rd) cpu->x[rd] = a ^ (uint32_t)imm_i;
                        break;
                    case 5:
                        if (f7 != 0 && f7 != 0x20) {
                            fail(cpu, pc, 2, insn);
                            break;
                        }
                        if (rd) cpu->x[rd] = f7 ? (uint32_t)((int32_t)a >> (shamt & 0x1f)) : (a >> (shamt & 0x1f));
                        break;
                    case 6:
                        if (rd) cpu->x[rd] = a | (uint32_t)imm_i;
                        break;
                    default:
                        if (rd) cpu->x[rd] = a & (uint32_t)imm_i;
                        break;
                }
                continue;

            case 0x03: {  // LOAD
                uint32_t addr = cpu->x[rs1] + (uint32_t)imm_i;
                unsigned size = load_size[f3];
                if (!size) {
                    fail(cpu, pc, 2, insn);
                    continue;
                }
                if (!mem_load(cpu, addr, size, &v)) {
                    fail(cpu, pc, 5, addr);
                    continue;
                }
                if (f3 >= 4) v &= size == 4 ? 0xffffffffu : (1u << (8 * size)) - 1;  // lbu/lhu/lwu
                if (rd) cpu->x[rd] = v;
                continue;
            }

            case 0x23: {  // STORE
                uint32_t addr = cpu->x[rs1] + (uint32_t)imm_s;
                if (f3 > 2) {
                    fail(cpu, pc, 2, insn);
                    continue;
                }
                if (!mem_store(cpu, addr, 1u << f3, cpu->x[rs2])) fail(cpu, pc, 7, addr);
                continue;
            }

            case 0x63: {  // BRANCH
                if (f3 == 2 || f3 == 3) {
                    fail(cpu, pc, 2, insn);
                    continue;
                }
                a = cpu->x[rs1];
                b = cpu->x[rs2];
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
                if (take) cpu->pc = pc + (uint32_t)imm_b;
                continue;
            }

            case 0x6f:  // JAL
                if (rd) cpu->x[rd] = pc + ilen;
                cpu->pc = pc + (uint32_t)imm_j;
                continue;

            case 0x67:  // JALR
                if (f3) {
                    fail(cpu, pc, 2, insn);
                    continue;
                }
                a = cpu->x[rs1];
                if (rd) cpu->x[rd] = (pc + ilen) & ~1u;
                cpu->pc = (a + (uint32_t)imm_i) & ~1u;
                continue;

            case 0x33: {  // OP-REG
                a = cpu->x[rs1];
                b = cpu->x[rs2];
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
                    if (rd) cpu->x[rd] = v;
                    continue;
                }
                if (f7 != 0 && f7 != 0x20) {
                    fail(cpu, pc, 2, insn);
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
                if (rd) cpu->x[rd] = v;
                continue;
            }

            case 0x0f:
                continue;  // FENCE / FENCE.I: nothing to order

            case 0x73: {  // SYSTEM
                if (f3 == 0) {
                    // These four are named by imm[31:20], which is zimm: ECALL
                    // 0x000, EBREAK 0x001, WFI 0x102, MRET 0x302.
                    if (zimm == 0x000) {  // ECALL: the firmware has no ecall path
                        fail(cpu, pc, 11, 0);
                    } else if (zimm == 0x001) {  // EBREAK
                        fail(cpu, pc, 1, 0);
                    } else if (zimm == 0x102) {  // WFI
                        if (cpu->ops->wfi_wakes && cpu->ops->wfi_wakes(cpu)) continue;
                        cpu->pc     = pc;  // resume at the WFI itself
                        cpu->halted = true;
                        return RV32_HALT;
                    } else if (zimm == 0x302) {  // MRET
                        cpu->pc      = cpu->mepc;
                        uint32_t m   = cpu->mstatus;
                        cpu->mstatus = (m & ~(HH_MSTATUS_MIE | HH_MSTATUS_MPIE | HH_MSTATUS_MPP)) |
                                       ((m & HH_MSTATUS_MPIE) >> 4) | HH_MSTATUS_MPIE | HH_MSTATUS_MPP;
                    } else {
                        fail(cpu, pc, 2, insn);
                    }
                    continue;
                }
                // f3 1..3 and 5..7 are the CSR reads and writes; f3 4 is the
                // one hole in the encoding. FENCE.I is not here at all, it is
                // opcode 0x0f.
                if (f3 == 4) {
                    fail(cpu, pc, 2, insn);
                    continue;
                }
                uint32_t old = csr_read(cpu, zimm), src = (f3 >= 5) ? zimm : cpu->x[rs1];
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
                if (rd) cpu->x[rd] = old;
                continue;
            }

            default:
                fail(cpu, pc, 2, insn);
                continue;
        }
    }
    return cpu->halted ? RV32_HALT : RV32_RUN;
}
