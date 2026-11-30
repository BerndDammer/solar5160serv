#include "cpu8088.h"
#include "cpu8088mem.h"

#include <stdint.h>
#include <stdbool.h>

#define CPU8088_FLAG_MASK \
    (CPU8088_FLAG_CF | CPU8088_FLAG_PF | CPU8088_FLAG_AF | \
     CPU8088_FLAG_ZF | CPU8088_FLAG_SF | CPU8088_FLAG_TF | \
     CPU8088_FLAG_IF | CPU8088_FLAG_DF | CPU8088_FLAG_OF)

#define CPU8088_FLAG_FIXED \
    (1u << 1)  /* Bit 1 is always set on the 8088 */

typedef struct {
    cpu8088_t *cpu;

    bool has_seg_override;
    uint16_t seg_override;

    bool rep;
    bool repne;

    uint16_t instruction_start;
} cpu_ctx_t;

typedef struct {
    uint8_t mod;
    uint8_t reg;
    uint8_t rm;
    uint16_t offset;
    uint16_t segment;
} modrm_t;

/* ------------------------------------------------------------------ */
/* Register helpers                                                    */
/* ------------------------------------------------------------------ */

static uint16_t *reg16_ptr(cpu8088_t *cpu, uint8_t reg)
{
    switch (reg) {
    case 0: return &cpu->ax;
    case 1: return &cpu->cx;
    case 2: return &cpu->dx;
    case 3: return &cpu->bx;
    case 4: return &cpu->sp;
    case 5: return &cpu->bp;
    case 6: return &cpu->si;
    case 7: return &cpu->di;
    default: return &cpu->ax;
    }
}

static uint16_t get_reg16(cpu8088_t *cpu, uint8_t reg)
{
    return *reg16_ptr(cpu, reg);
}

static void set_reg16(cpu8088_t *cpu, uint8_t reg, uint16_t value)
{
    *reg16_ptr(cpu, reg) = value;
}

static uint8_t get_reg8(cpu8088_t *cpu, uint8_t reg)
{
    if (reg < 4u) {
        return (uint8_t)get_reg16(cpu, reg);
    }

    return (uint8_t)(get_reg16(cpu, (uint8_t)(reg - 4u)) >> 8);
}

static void set_reg8(cpu8088_t *cpu, uint8_t reg, uint8_t value)
{
    uint16_t old;
    uint16_t new_value;

    if (reg < 4u) {
        old = get_reg16(cpu, reg);
        new_value = (uint16_t)((old & 0xFF00u) | value);
    } else {
        old = get_reg16(cpu, (uint8_t)(reg - 4u));
        new_value = (uint16_t)((old & 0x00FFu) | ((uint16_t)value << 8));
    }

    if (reg < 4u) {
        set_reg16(cpu, reg, new_value);
    } else {
        set_reg16(cpu, (uint8_t)(reg - 4u), new_value);
    }
}

static uint16_t get_segment(cpu_ctx_t *ctx, uint16_t default_segment)
{
    if (ctx->has_seg_override) {
        return ctx->seg_override;
    }

    return default_segment;
}

/* ------------------------------------------------------------------ */
/* Memory, stack and instruction fetch                                 */
/* ------------------------------------------------------------------ */

uint32_t cpu8088_seg_phys(uint16_t seg, uint16_t offset)
{
    return (((uint32_t)seg << 4) + (uint32_t)offset) & 0xFFFFFu;
}

static uint8_t fetch8(cpu_ctx_t *ctx)
{
    cpu8088_t *cpu = ctx->cpu;
    uint8_t value;

    value = cpu8088_mem_read8(cpu8088_seg_phys(cpu->cs, cpu->ip));
    cpu->ip = (uint16_t)(cpu->ip + 1u);

    return value;
}

static uint16_t fetch16(cpu_ctx_t *ctx)
{
    uint16_t low = fetch8(ctx);
    uint16_t high = fetch8(ctx);

    return (uint16_t)(low | ((uint16_t)high << 8));
}

static uint8_t mem_read8(cpu_ctx_t *ctx, uint16_t segment, uint16_t offset)
{
    return cpu8088_mem_read8(cpu8088_seg_phys(segment, offset));
}

static uint16_t mem_read16(cpu_ctx_t *ctx, uint16_t segment, uint16_t offset)
{
    return cpu8088_mem_read16(cpu8088_seg_phys(segment, offset));
}

static void mem_write8(cpu_ctx_t *ctx, uint16_t segment, uint16_t offset,
                       uint8_t value)
{
    cpu8088_mem_write8(cpu8088_seg_phys(segment, offset), value);
}

static void mem_write16(cpu_ctx_t *ctx, uint16_t segment, uint16_t offset,
                        uint16_t value)
{
    cpu8088_mem_write16(cpu8088_seg_phys(segment, offset), value);
}

static void push16(cpu_ctx_t *ctx, uint16_t value)
{
    cpu8088_t *cpu = ctx->cpu;

    cpu->sp = (uint16_t)(cpu->sp - 2u);
    mem_write16(ctx, cpu->ss, cpu->sp, value);
}

static uint16_t pop16(cpu_ctx_t *ctx)
{
    cpu8088_t *cpu = ctx->cpu;
    uint16_t value;

    value = mem_read16(ctx, cpu->ss, cpu->sp);
    cpu->sp = (uint16_t)(cpu->sp + 2u);

    return value;
}

/* ------------------------------------------------------------------ */
/* Flags                                                               */
/* ------------------------------------------------------------------ */

static bool parity_even(uint8_t value)
{
    uint8_t count = 0u;

    while (value != 0u) {
        count = (uint8_t)(count + (value & 1u));
        value >>= 1;
    }

    return (count & 1u) == 0u;
}

static void set_szp(cpu_ctx_t *ctx, uint32_t result, unsigned width)
{
    cpu8088_t *cpu = ctx->cpu;
    uint32_t mask = (width == 8u) ? 0xFFu : 0xFFFFu;
    uint32_t sign = (width == 8u) ? 0x80u : 0x8000u;

    result &= mask;

    cpu->flags &= ~(CPU8088_FLAG_ZF | CPU8088_FLAG_SF | CPU8088_FLAG_PF);

    if (result == 0u) {
        cpu->flags |= CPU8088_FLAG_ZF;
    }

    if ((result & sign) != 0u) {
        cpu->flags |= CPU8088_FLAG_SF;
    }

    if (parity_even((uint8_t)(result & 0xFFu))) {
        cpu->flags |= CPU8088_FLAG_PF;
    }
}

static uint16_t alu_add(cpu_ctx_t *ctx, uint16_t a, uint16_t b,
                        unsigned carry_in, unsigned width)
{
    cpu8088_t *cpu = ctx->cpu;
    uint32_t mask = (width == 8u) ? 0xFFu : 0xFFFFu;
    uint32_t sign = (width == 8u) ? 0x80u : 0x8000u;
    uint32_t result;

    result = (uint32_t)a + (uint32_t)b + (uint32_t)carry_in;

    cpu->flags &= ~(CPU8088_FLAG_CF | CPU8088_FLAG_OF | CPU8088_FLAG_AF);

    if ((result & ~mask) != 0u) {
        cpu->flags |= CPU8088_FLAG_CF;
    }

    if (((~((uint32_t)a ^ (uint32_t)b)) &
         ((uint32_t)a ^ result) & sign) != 0u) {
        cpu->flags |= CPU8088_FLAG_OF;
    }

    if ((((uint32_t)a ^ (uint32_t)b ^ result) & 0x10u) != 0u) {
        cpu->flags |= CPU8088_FLAG_AF;
    }

    set_szp(ctx, result, width);

    return (uint16_t)(result & mask);
}

static uint16_t alu_sub(cpu_ctx_t *ctx, uint16_t a, uint16_t b,
                        unsigned borrow_in, unsigned width)
{
    cpu8088_t *cpu = ctx->cpu;
    uint32_t mask = (width == 8u) ? 0xFFu : 0xFFFFu;
    uint32_t sign = (width == 8u) ? 0x80u : 0x8000u;
    uint32_t result;
    uint32_t subtrahend;

    subtrahend = (uint32_t)b + (uint32_t)borrow_in;
    result = ((uint32_t)a - subtrahend) & mask;

    cpu->flags &= ~(CPU8088_FLAG_CF | CPU8088_FLAG_OF | CPU8088_FLAG_AF);

    if ((uint32_t)a < subtrahend) {
        cpu->flags |= CPU8088_FLAG_CF;
    }

    if ((((uint32_t)a ^ (uint32_t)b) &
         ((uint32_t)a ^ result) & sign) != 0u) {
        cpu->flags |= CPU8088_FLAG_OF;
    }

    if ((((uint32_t)a ^ (uint32_t)b ^ result) & 0x10u) != 0u) {
        cpu->flags |= CPU8088_FLAG_AF;
    }

    set_szp(ctx, result, width);

    return (uint16_t)result;
}

static uint16_t alu_logic(cpu_ctx_t *ctx, uint32_t result, unsigned width)
{
    cpu8088_t *cpu = ctx->cpu;

    cpu->flags &= ~(CPU8088_FLAG_CF | CPU8088_FLAG_OF | CPU8088_FLAG_AF);
    set_szp(ctx, result, width);

    return (uint16_t)(result & ((width == 8u) ? 0xFFu : 0xFFFFu));
}

static uint16_t alu_operation(cpu_ctx_t *ctx, uint8_t operation,
                              uint16_t a, uint16_t b, unsigned width)
{
    cpu8088_t *cpu = ctx->cpu;
    unsigned carry = (cpu->flags & CPU8088_FLAG_CF) ? 1u : 0u;

    switch (operation) {
    case 0u:
        return alu_add(ctx, a, b, 0u, width);

    case 1u:
        return alu_logic(ctx, (uint32_t)a | (uint32_t)b, width);

    case 2u:
        return alu_add(ctx, a, b, carry, width);

    case 3u:
        return alu_sub(ctx, a, b, carry, width);

    case 4u:
        return alu_logic(ctx, (uint32_t)a & (uint32_t)b, width);

    case 5u:
        return alu_sub(ctx, a, b, 0u, width);

    case 6u:
        return alu_logic(ctx, (uint32_t)a ^ (uint32_t)b, width);

    case 7u:
    default:
        /* CMP: update flags but do not write the result. */
        (void)alu_sub(ctx, a, b, 0u, width);
        return a;
    }
}

/* ------------------------------------------------------------------ */
/* ModRM / effective address                                           */
/* ------------------------------------------------------------------ */

static void decode_modrm(cpu_ctx_t *ctx, uint8_t encoded, modrm_t *decoded)
{
    cpu8088_t *cpu = ctx->cpu;
    uint16_t base = 0u;
    uint16_t segment;

    decoded->mod = (uint8_t)(encoded >> 6);
    decoded->reg = (uint8_t)((encoded >> 3) & 7u);
    decoded->rm = (uint8_t)(encoded & 7u);

    if (decoded->mod == 3u) {
        decoded->offset = 0u;
        decoded->segment = 0u;
        return;
    }

    segment = cpu->ds;

    switch (decoded->rm) {
    case 0u:
        base = (uint16_t)(cpu->bx + cpu->si);
        break;

    case 1u:
        base = (uint16_t)(cpu->bx + cpu->di);
        break;

    case 2u:
        base = (uint16_t)(cpu->bp + cpu->si);
        segment = cpu->ss;
        break;

    case 3u:
        base = (uint16_t)(cpu->bp + cpu->di);
        segment = cpu->ss;
        break;

    case 4u:
        base = cpu->si;
        break;

    case 5u:
        base = cpu->di;
        break;

    case 6u:
        if (decoded->mod == 0u) {
            base = fetch16(ctx);
        } else {
            base = cpu->bp;
            segment = cpu->ss;
        }
        break;

    case 7u:
    default:
        base = cpu->bx;
        break;
    }

    if (decoded->mod == 1u) {
        base = (uint16_t)(base + (uint16_t)(int8_t)fetch8(ctx));
    } else if (decoded->mod == 2u) {
        base = (uint16_t)(base + fetch16(ctx));
    }

    decoded->offset = base;
    decoded->segment = get_segment(ctx, segment);
}

static uint8_t read_rm8(cpu_ctx_t *ctx, const modrm_t *modrm)
{
    if (modrm->mod == 3u) {
        return get_reg8(ctx->cpu, modrm->rm);
    }

    return mem_read8(ctx, modrm->segment, modrm->offset);
}

static uint16_t read_rm16(cpu_ctx_t *ctx, const modrm_t *modrm)
{
    if (modrm->mod == 3u) {
        return get_reg16(ctx->cpu, modrm->rm);
    }

    return mem_read16(ctx, modrm->segment, modrm->offset);
}

static void write_rm8(cpu_ctx_t *ctx, const modrm_t *modrm, uint8_t value)
{
    if (modrm->mod == 3u) {
        set_reg8(ctx->cpu, modrm->rm, value);
        return;
    }

    mem_write8(ctx, modrm->segment, modrm->offset, value);
}

static void write_rm16(cpu_ctx_t *ctx, const modrm_t *modrm, uint16_t value)
{
    if (modrm->mod == 3u) {
        set_reg16(ctx->cpu, modrm->rm, value);
        return;
    }

    mem_write16(ctx, modrm->segment, modrm->offset, value);
}

/* ------------------------------------------------------------------ */
/* Interrupts and control transfer                                     */
/* ------------------------------------------------------------------ */

static void interrupt(cpu_ctx_t *ctx, uint8_t vector)
{
    cpu8088_t *cpu = ctx->cpu;
    uint16_t offset;
    uint16_t segment;

    push16(ctx, cpu->flags);
    push16(ctx, cpu->cs);
    push16(ctx, cpu->ip);

    cpu->flags &= ~(CPU8088_FLAG_IF | CPU8088_FLAG_TF);

    offset = mem_read16(ctx, 0u, (uint16_t)((uint16_t)vector * 2u));
    segment = mem_read16(ctx, 0u, (uint16_t)(((uint16_t)vector * 2u) + 1u));

    cpu->ip = offset;
    cpu->cs = segment;
}

static void jump_relative8(cpu_ctx_t *ctx, bool condition)
{
    int8_t displacement;

    displacement = (int8_t)fetch8(ctx);

    if (condition) {
        ctx->cpu->ip = (uint16_t)(ctx->cpu->ip + (uint16_t)displacement);
    }
}

static void jump_relative16(cpu_ctx_t *ctx, bool condition)
{
    int16_t displacement;

    displacement = (int16_t)fetch16(ctx);

    if (condition) {
        ctx->cpu->ip = (uint16_t)(ctx->cpu->ip + (uint16_t)displacement);
    }
}

/* ------------------------------------------------------------------ */
/* Shifts and rotates                                                  */
/* ------------------------------------------------------------------ */

static uint16_t shift_rotate(cpu_ctx_t *ctx, uint8_t operation,
                             uint16_t value, unsigned count, unsigned width)
{
    cpu8088_t *cpu = ctx->cpu;
    uint32_t mask = (width == 8u) ? 0xFFu : 0xFFFFu;
    uint32_t sign = (width == 8u) ? 0x80u : 0x8000u;
    uint32_t wide = (uint32_t)value;
    uint32_t result;
    unsigned i;

    count &= 31u;

    if (count == 0u) {
        return value;
    }

    switch (operation) {
    case 0u: /* ROL */
        result = wide;
        for (i = 0u; i < count; i++) {
            uint32_t carry = (result >> ((width == 8u) ? 7u : 15u)) & 1u;
            result = ((result << 1) | carry) & mask;
        }

        cpu->flags &= ~CPU8088_FLAG_CF;
        if ((result & 1u) != 0u) {
            cpu->flags |= CPU8088_FLAG_CF;
        }

        if (count == 1u) {
            cpu->flags &= ~CPU8088_FLAG_OF;
            if (((result >> ((width == 8u) ? 7u : 15u)) & 1u) !=
                ((result >> ((width == 8u) ? 6u : 14u)) & 1u)) {
                cpu->flags |= CPU8088_FLAG_OF;
            }
        }
        break;

    case 1u: /* ROR */
        result = wide;
        for (i = 0u; i < count; i++) {
            uint32_t carry = result & 1u;
            result = ((result >> 1) | (carry << ((width == 8u) ? 7u : 15u))) &
                     mask;
        }

        cpu->flags &= ~CPU8088_FLAG_CF;
        if ((result & sign) != 0u) {
            cpu->flags |= CPU8088_FLAG_CF;
        }

        if (count == 1u) {
            cpu->flags &= ~CPU8088_FLAG_OF;
            if (((result >> ((width == 8u) ? 7u : 15u)) & 1u) !=
                ((result >> ((width == 8u) ? 6u : 14u)) & 1u)) {
                cpu->flags |= CPU8088_FLAG_OF;
            }
        }
        break;

    case 2u: /* RCL */
    case 3u: /* RCR */
        result = wide;
        for (i = 0u; i < count; i++) {
            uint32_t carry = (cpu->flags & CPU8088_FLAG_CF) ? 1u : 0u;

            if (operation == 2u) {
                uint32_t msb = (result >> ((width == 8u) ? 7u : 15u)) & 1u;
                result = ((result << 1) | carry) & mask;
                cpu->flags &= ~CPU8088_FLAG_CF;
                if (msb != 0u) {
                    cpu->flags |= CPU8088_FLAG_CF;
                }
            } else {
                uint32_t lsb = result & 1u;
                result = (result >> 1) | (carry << ((width == 8u) ? 7u : 15u));
                result &= mask;
                cpu->flags &= ~CPU8088_FLAG_CF;
                if (lsb != 0u) {
                    cpu->flags |= CPU8088_FLAG_CF;
                }
            }
        }
        break;

    case 4u: /* SHL */
    case 6u: /* undocumented SAL alias */
        cpu->flags &= ~(CPU8088_FLAG_CF | CPU8088_FLAG_OF);
        result = wide;

        for (i = 0u; i < count; i++) {
            if ((result & sign) != 0u) {
                cpu->flags |= CPU8088_FLAG_CF;
            }

            result = (result << 1) & mask;
        }

        set_szp(ctx, result, width);
        break;

    case 5u: /* SHR */
        cpu->flags &= ~(CPU8088_FLAG_CF | CPU8088_FLAG_OF);
        result = wide;

        if (count == 1u && (wide & sign) != 0u) {
            cpu->flags |= CPU8088_FLAG_OF;
        }

        for (i = 0u; i < count; i++) {
            if ((result & 1u) != 0u) {
                cpu->flags |= CPU8088_FLAG_CF;
            }

            result >>= 1;
        }

        set_szp(ctx, result, width);
        break;

    case 7u: /* SAR */
    default:
        result = wide;

        for (i = 0u; i < count; i++) {
            cpu->flags &= ~CPU8088_FLAG_CF;
            if ((result & 1u) != 0u) {
                cpu->flags |= CPU8088_FLAG_CF;
            }

            result = (result >> 1) | (wide & sign);
        }

        set_szp(ctx, result, width);
        break;
    }

    return (uint16_t)(result & mask);
}

/* ------------------------------------------------------------------ */
/* String operations                                                   */
/* ------------------------------------------------------------------ */

static uint16_t string_delta(cpu_ctx_t *ctx, unsigned width)
{
    uint16_t delta = (width == 8u) ? 1u : 2u;

    if ((ctx->cpu->flags & CPU8088_FLAG_DF) != 0u) {
        return (uint16_t)(0u - delta);
    }

    return delta;
}

static bool string_continue(cpu_ctx_t *ctx, bool compares)
{
    cpu8088_t *cpu = ctx->cpu;

    if (cpu->cx == 0u) {
        return false;
    }

    if (!compares) {
        return true;
    }

    if (ctx->repne) {
        return (cpu->flags & CPU8088_FLAG_ZF) == 0u;
    }

    return (cpu->flags & CPU8088_FLAG_ZF) != 0u;
}

static void string_operation(cpu_ctx_t *ctx, uint8_t opcode)
{
    cpu8088_t *cpu = ctx->cpu;
    unsigned width = ((opcode & 1u) != 0u) ? 16u : 8u;
    uint16_t delta = string_delta(ctx, width);
    uint16_t source_segment = get_segment(ctx, cpu->ds);
    bool compares = false;
    bool repeatable = true;

    switch (opcode) {
    case 0xA4u: /* MOVSB */
    case 0xA5u: /* MOVSW */
        if (width == 8u) {
            mem_write8(ctx, cpu->es, cpu->di,
                       mem_read8(ctx, source_segment, cpu->si));
        } else {
            mem_write16(ctx, cpu->es, cpu->di,
                        mem_read16(ctx, source_segment, cpu->si));
        }

        cpu->si = (uint16_t)(cpu->si + delta);
        cpu->di = (uint16_t)(cpu->di + delta);
        break;

    case 0xA6u: /* CMPSB */
    case 0xA7u: /* CMPSW */
        compares = true;

        if (width == 8u) {
            (void)alu_sub(ctx,
                          mem_read8(ctx, source_segment, cpu->si),
                          mem_read8(ctx, cpu->es, cpu->di),
                          0u, 8u);
        } else {
            (void)alu_sub(ctx,
                          mem_read16(ctx, source_segment, cpu->si),
                          mem_read16(ctx, cpu->es, cpu->di),
                          0u, 16u);
        }

        cpu->si = (uint16_t)(cpu->si + delta);
        cpu->di = (uint16_t)(cpu->di + delta);
        break;

    case 0xAAu: /* STOSB */
    case 0xABu: /* STOSW */
        if (width == 8u) {
            mem_write8(ctx, cpu->es, cpu->di, get_reg8(cpu, 0u));
        } else {
            mem_write16(ctx, cpu->es, cpu->di, cpu->ax);
        }

        cpu->di = (uint16_t)(cpu->di + delta);
        break;

    case 0xACu: /* LODSB */
    case 0xADu: /* LODSW */
        if (width == 8u) {
            set_reg8(cpu, 0u, mem_read8(ctx, source_segment, cpu->si));
        } else {
            cpu->ax = mem_read16(ctx, source_segment, cpu->si);
        }

        cpu->si = (uint16_t)(cpu->si + delta);
        break;

    case 0xAEu: /* SCASB */
    case 0xAFu: /* SCASW */
    default:
        compares = true;

        if (width == 8u) {
            (void)alu_sub(ctx, get_reg8(cpu, 0u),
                          mem_read8(ctx, cpu->es, cpu->di), 0u, 8u);
        } else {
            (void)alu_sub(ctx, cpu->ax,
                          mem_read16(ctx, cpu->es, cpu->di), 0u, 16u);
        }

        cpu->di = (uint16_t)(cpu->di + delta);
        break;
    }

    if (ctx->rep && repeatable) {
        cpu->cx = (uint16_t)(cpu->cx - 1u);

        if (string_continue(ctx, compares)) {
            cpu->ip = ctx->instruction_start;
        }
    }
}

/* ------------------------------------------------------------------ */
/* Instruction groups                                                  */
/* ------------------------------------------------------------------ */

static void group1(cpu_ctx_t *ctx, uint8_t opcode)
{
    cpu8088_t *cpu = ctx->cpu;
    modrm_t modrm;
    unsigned width = ((opcode & 1u) != 0u) ? 16u : 8u;
    uint8_t operation;
    uint16_t operand;
    uint16_t immediate;

    decode_modrm(ctx, fetch8(ctx), &modrm);
    operation = modrm.reg;

    if (width == 8u) {
        operand = read_rm8(ctx, &modrm);

        if (opcode == 0x81u) {
            immediate = fetch16(ctx);
        } else {
            immediate = fetch8(ctx);
        }

        operand = alu_operation(ctx, operation, operand, immediate, 8u);

        if (operation != 7u) {
            write_rm8(ctx, &modrm, (uint8_t)operand);
        }
    } else {
        operand = read_rm16(ctx, &modrm);

        if (opcode == 0x81u) {
            immediate = fetch16(ctx);
        } else if (opcode == 0x83u) {
            immediate = (uint16_t)(int16_t)(int8_t)fetch8(ctx);
        } else {
            immediate = fetch16(ctx);
        }

        operand = alu_operation(ctx, operation, operand, immediate, 16u);

        if (operation != 7u) {
            write_rm16(ctx, &modrm, operand);
        }
    }
}

static void group3(cpu_ctx_t *ctx, uint8_t opcode)
{
    cpu8088_t *cpu = ctx->cpu;
    modrm_t modrm;
    unsigned width = ((opcode & 1u) != 0u) ? 16u : 8u;
    uint16_t operand;
    uint16_t immediate;
    uint32_t product;
    uint32_t dividend;
    uint32_t divisor;
    uint32_t quotient;
    uint32_t remainder;

    decode_modrm(ctx, fetch8(ctx), &modrm);

    if (width == 8u) {
        operand = read_rm8(ctx, &modrm);
    } else {
        operand = read_rm16(ctx, &modrm);
    }

    switch (modrm.reg) {
    case 0u: /* TEST */
    case 1u:
        if (width == 8u) {
            immediate = fetch8(ctx);
            (void)alu_logic(ctx, (uint32_t)operand & immediate, 8u);
        } else {
            immediate = fetch16(ctx);
            (void)alu_logic(ctx, (uint32_t)operand & immediate, 16u);
        }
        break;

    case 2u: /* NOT */
        if (width == 8u) {
            write_rm8(ctx, &modrm, (uint8_t)(~operand));
        } else {
            write_rm16(ctx, &modrm, (uint16_t)(~operand));
        }
        break;

    case 3u: /* NEG */
        if (width == 8u) {
            uint8_t result = (uint8_t)alu_sub(ctx, 0u, operand, 0u, 8u);
            write_rm8(ctx, &modrm, result);
        } else {
            uint16_t result = alu_sub(ctx, 0u, operand, 0u, 16u);
            write_rm16(ctx, &modrm, result);
        }
        break;

    case 4u: /* MUL */
        cpu->flags &= ~(CPU8088_FLAG_CF | CPU8088_FLAG_OF);

        if (width == 8u) {
            product = (uint32_t)get_reg8(cpu, 0u) * (uint32_t)operand;
            cpu->ax = (uint16_t)product;

            if ((product & 0xFF00u) != 0u) {
                cpu->flags |= CPU8088_FLAG_CF | CPU8088_FLAG_OF;
            }
        } else {
            product = (uint32_t)cpu->ax * (uint32_t)operand;
            cpu->ax = (uint16_t)(product & 0xFFFFu);
            cpu->dx = (uint16_t)(product >> 16);

            if (cpu->dx != 0u) {
                cpu->flags |= CPU8088_FLAG_CF | CPU8088_FLAG_OF;
            }
        }
        break;

    case 5u: /* IMUL */
        cpu->flags &= ~(CPU8088_FLAG_CF | CPU8088_FLAG_OF);

        if (width == 8u) {
            product = (uint32_t)((int32_t)(int8_t)get_reg8(cpu, 0u) *
                                 (int32_t)(int8_t)operand);
            cpu->ax = (uint16_t)product;

            if ((product > 0x7Fu) || ((product & 0xFF80u) == 0xFF80u)) {
                if (product > 0x7Fu) {
                    cpu->flags |= CPU8088_FLAG_CF | CPU8088_FLAG_OF;
                }
            }
        } else {
            product = (uint32_t)((int32_t)(int16_t)cpu->ax *
                                 (int32_t)(int16_t)operand);
            cpu->ax = (uint16_t)(product & 0xFFFFu);
            cpu->dx = (uint16_t)(product >> 16);

            if ((product > 0x7FFFu) &&
                (product < 0xFFFF8000u)) {
                cpu->flags |= CPU8088_FLAG_CF | CPU8088_FLAG_OF;
            }
        }
        break;

    case 6u: /* DIV */
        if (operand == 0u) {
            interrupt(ctx, 0u);
            break;
        }

        if (width == 8u) {
            dividend = cpu->ax;
            quotient = dividend / operand;
            remainder = dividend % operand;

            if (quotient > 0xFFu) {
                interrupt(ctx, 0u);
                break;
            }

            set_reg8(cpu, 0u, (uint8_t)quotient);
            set_reg8(cpu, 4u, (uint8_t)remainder);
        } else {
            dividend = ((uint32_t)cpu->dx << 16) | cpu->ax;
            quotient = dividend / operand;
            remainder = dividend % operand;

            if (quotient > 0xFFFFu) {
                interrupt(ctx, 0u);
                break;
            }

            cpu->ax = (uint16_t)quotient;
            cpu->dx = (uint16_t)remainder;
        }
        break;

    case 7u: /* IDIV */
    default:
        if (operand == 0u) {
            interrupt(ctx, 0u);
            break;
        }

        if (width == 8u) {
            dividend = (uint32_t)(int16_t)cpu->ax;
            divisor = (uint32_t)(int16_t)(int8_t)operand;
            quotient = (uint32_t)(int32_t)dividend / (int32_t)divisor;
            remainder = (uint32_t)(int32_t)dividend % (int32_t)divisor;

            if ((quotient > 0x7Fu) || (quotient < 0xFFFFFF80u)) {
                interrupt(ctx, 0u);
                break;
            }

            set_reg8(cpu, 0u, (uint8_t)quotient);
            set_reg8(cpu, 4u, (uint8_t)remainder);
        } else {
            dividend = ((uint32_t)cpu->dx << 16) | cpu->ax;
            divisor = (uint32_t)(int32_t)(int16_t)operand;
            quotient = (uint32_t)((int32_t)dividend / (int32_t)divisor);
            remainder = (uint32_t)((int32_t)dividend % (int32_t)divisor);

            if ((quotient > 0x7FFFu) || (quotient < 0xFFFF8000u)) {
                interrupt(ctx, 0u);
                break;
            }

            cpu->ax = (uint16_t)quotient;
            cpu->dx = (uint16_t)remainder;
        }
        break;
    }
}

static void group4(cpu_ctx_t *ctx, uint8_t opcode)
{
    cpu8088_t *cpu = ctx->cpu;
    modrm_t modrm;
    uint16_t value;

    decode_modrm(ctx, fetch8(ctx), &modrm);

    switch (modrm.reg) {
    case 0u: /* INC RM8 */
        value = read_rm8(ctx, &modrm);
        value = alu_add(ctx, value, 1u, 0u, 8u);
        write_rm8(ctx, &modrm, (uint8_t)value);
        break;

    case 1u: /* DEC RM8 */
        value = read_rm8(ctx, &modrm);
        value = alu_sub(ctx, value, 1u, 0u, 8u);
        write_rm8(ctx, &modrm, (uint8_t)value);
        break;

    default:
        /* Invalid on 8088; treat as NOP. */
        break;
    }
}

static void group5(cpu_ctx_t *ctx, uint8_t opcode)
{
    cpu8088_t *cpu = ctx->cpu;
    modrm_t modrm;
    uint16_t value;
    uint16_t offset;
    uint16_t segment;

    decode_modrm(ctx, fetch8(ctx), &modrm);

    switch (modrm.reg) {
    case 0u: /* INC RM16 */
        value = read_rm16(ctx, &modrm);
        value = alu_add(ctx, value, 1u, 0u, 16u);
        write_rm16(ctx, &modrm, value);
        break;

    case 1u: /* DEC RM16 */
        value = read_rm16(ctx, &modrm);
        value = alu_sub(ctx, value, 1u, 0u, 16u);
        write_rm16(ctx, &modrm, value);
        break;

    case 2u: /* CALL RM16 */
        value = read_rm16(ctx, &modrm);
        push16(ctx, cpu->ip);
        cpu->ip = value;
        break;

    case 3u: /* CALL FAR M */
        if (modrm.mod == 3u) {
            break;
        }

        offset = mem_read16(ctx, modrm.segment, modrm.offset);
        segment = mem_read16(ctx, modrm.segment,
                             (uint16_t)(modrm.offset + 2u));

        push16(ctx, cpu->cs);
        push16(ctx, cpu->ip);

        cpu->ip = offset;
        cpu->cs = segment;
        break;

    case 4u: /* JMP RM16 */
        cpu->ip = read_rm16(ctx, &modrm);
        break;

    case 5u: /* JMP FAR M */
        if (modrm.mod == 3u) {
            break;
        }

        cpu->ip = mem_read16(ctx, modrm.segment, modrm.offset);
        cpu->cs = mem_read16(ctx, modrm.segment,
                             (uint16_t)(modrm.offset + 2u));
        break;

    case 6u: /* PUSH RM16 */
        push16(ctx, read_rm16(ctx, &modrm));
        break;

    default:
        break;
    }
}

/* ------------------------------------------------------------------ */
/* Main decoder                                                        */
/* ------------------------------------------------------------------ */

static uint32_t execute(cpu_ctx_t *ctx, uint8_t opcode)
{
    cpu8088_t *cpu = ctx->cpu;
    modrm_t modrm;
    uint16_t value;
    uint16_t address;
    unsigned width;
    uint8_t operation;
    uint8_t count;

    switch (opcode) {
    /* ADD / OR / ADC / SBB / AND / SUB / XOR / CMP */
    case 0x00u: case 0x01u: case 0x02u: case 0x03u:
    case 0x04u: case 0x05u:
    case 0x08u: case 0x09u: case 0x0Au: case 0x0Bu:
    case 0x0Cu: case 0x0Du:
    case 0x10u: case 0x11u: case 0x12u: case 0x13u:
    case 0x14u: case 0x15u:
    case 0x18u: case 0x19u: case 0x1Au: case 0x1Bu:
    case 0x1Cu: case 0x1Du:
    case 0x20u: case 0x21u: case 0x22u: case 0x23u:
    case 0x24u: case 0x25u:
    case 0x28u: case 0x29u: case 0x2Au: case 0x2Bu:
    case 0x2Cu: case 0x2Du:
    case 0x30u: case 0x31u: case 0x32u: case 0x33u:
    case 0x34u: case 0x35u:
    case 0x38u: case 0x39u: case 0x3Au: case 0x3Bu:
    case 0x3Cu: case 0x3Du: {
        uint8_t form = (uint8_t)((opcode >> 3) & 7u);
        uint8_t alu_op = (uint8_t)(opcode & 7u);
        width = ((opcode & 1u) != 0u) ? 16u : 8u;

        if (form <= 3u) {
            decode_modrm(ctx, fetch8(ctx), &modrm);

            if (width == 8u) {
                uint8_t destination;
                uint8_t source;

                if (form == 0u) {
                    destination = read_rm8(ctx, &modrm);
                    source = get_reg8(cpu, modrm.reg);
                } else {
                    destination = get_reg8(cpu, modrm.reg);
                    source = read_rm8(ctx, &modrm);
                }

                value = alu_operation(ctx, alu_op, destination, source, 8u);

                if ((alu_op != 7u) && (form == 0u)) {
                    write_rm8(ctx, &modrm, (uint8_t)value);
                } else if ((alu_op != 7u) && (form == 2u)) {
                    set_reg8(cpu, modrm.reg, (uint8_t)value);
                }
            } else {
                uint16_t destination;
                uint16_t source;

                if (form == 0u) {
                    destination = read_rm16(ctx, &modrm);
                    source = get_reg16(cpu, modrm.reg);
                } else {
                    destination = get_reg16(cpu, modrm.reg);
                    source = read_rm16(ctx, &modrm);
                }

                value = alu_operation(ctx, alu_op, destination, source, 16u);

                if ((alu_op != 7u) && (form == 0u)) {
                    write_rm16(ctx, &modrm, value);
                } else if ((alu_op != 7u) && (form == 2u)) {
                    set_reg16(cpu, modrm.reg, value);
                }
            }
        } else {
            if (width == 8u) {
                value = alu_operation(ctx, alu_op, get_reg8(cpu, 0u),
                                      fetch8(ctx), 8u);
                set_reg8(cpu, 0u, (uint8_t)value);
            } else {
                value = alu_operation(ctx, alu_op, cpu->ax,
                                      fetch16(ctx), 16u);
                cpu->ax = value;
            }
        }
        break;
    }

    /* Segment push/pop */
    case 0x06u: push16(ctx, cpu->es); break;
    case 0x07u: cpu->es = pop16(ctx); break;
    case 0x0Eu: push16(ctx, cpu->cs); break;
    case 0x0Fu: cpu->cs = pop16(ctx); break;
    case 0x16u: push16(ctx, cpu->ss); break;
    case 0x17u: cpu->ss = pop16(ctx); break;
    case 0x1Eu: push16(ctx, cpu->ds); break;
    case 0x1Fu: cpu->ds = pop16(ctx); break;

    /* BCD adjust instructions */
    case 0x27u: { /* DAA */
        uint8_t al = get_reg8(cpu, 0u);
        uint8_t old_al = al;
        uint8_t old_cf = (cpu->flags & CPU8088_FLAG_CF) ? 1u : 0u;

        cpu->flags &= ~CPU8088_FLAG_CF;

        if (((al & 0x0Fu) > 9u) || ((cpu->flags & CPU8088_FLAG_AF) != 0u)) {
            al = (uint8_t)(al + 6u);
            cpu->flags |= CPU8088_FLAG_AF;

            if ((old_al > 0xF9u) || (old_cf != 0u)) {
                cpu->flags |= CPU8088_FLAG_CF;
            }
        }

        if ((old_al > 0x99u) || (old_cf != 0u)) {
            al = (uint8_t)(al + 0x60u);
            cpu->flags |= CPU8088_FLAG_CF;
        }

        set_reg8(cpu, 0u, al);
        set_szp(ctx, al, 8u);
        break;
    }

    case 0x2Fu: { /* DAS */
        uint8_t al = get_reg8(cpu, 0u);
        uint8_t old_al = al;
        uint8_t old_cf = (cpu->flags & CPU8088_FLAG_CF) ? 1u : 0u;

        cpu->flags &= ~CPU8088_FLAG_CF;

        if (((al & 0x0Fu) > 9u) || ((cpu->flags & CPU8088_FLAG_AF) != 0u)) {
            al = (uint8_t)(al - 6u);
            cpu->flags |= CPU8088_FLAG_AF;

            if ((old_al < 6u) || (old_cf != 0u)) {
                cpu->flags |= CPU8088_FLAG_CF;
            }
        }

        if ((old_al > 0x99u) || (old_cf != 0u)) {
            al = (uint8_t)(al - 0x60u);
            cpu->flags |= CPU8088_FLAG_CF;
        }

        set_reg8(cpu, 0u, al);
        set_szp(ctx, al, 8u);
        break;
    }

    case 0x37u: { /* AAA */
        if (((get_reg8(cpu, 0u) & 0x0Fu) > 9u) ||
            ((cpu->flags & CPU8088_FLAG_AF) != 0u)) {
            cpu->ax = (uint16_t)(cpu->ax + 0x106u);
            cpu->flags |= CPU8088_FLAG_AF | CPU8088_FLAG_CF;
        } else {
            cpu->flags &= ~CPU8088_FLAG_AF;
        }

        cpu->ax = (uint16_t)(cpu->ax & 0xFF0Fu);
        break;
    }

    case 0x3Fu: { /* AAS */
        if (((get_reg8(cpu, 0u) & 0x0Fu) > 9u) ||
            ((cpu->flags & CPU8088_FLAG_AF) != 0u)) {
            cpu->ax = (uint16_t)(cpu->ax - 6u);
            set_reg8(cpu, 4u, (uint8_t)(get_reg8(cpu, 4u) - 1u));
            cpu->flags |= CPU8088_FLAG_AF | CPU8088_FLAG_CF;
        } else {
            cpu->flags &= ~CPU8088_FLAG_AF;
        }

        cpu->ax = (uint16_t)(cpu->ax & 0xFF0Fu);
        break;
    }

    /* INC/DEC/PUSH/POP register */
    case 0x40u: case 0x41u: case 0x42u: case 0x43u:
    case 0x44u: case 0x45u: case 0x46u: case 0x47u:
        value = get_reg16(cpu, (uint8_t)(opcode & 7u));
        value = alu_add(ctx, value, 1u, 0u, 16u);
        set_reg16(cpu, (uint8_t)(opcode & 7u), value);
        break;

    case 0x48u: case 0x49u: case 0x4Au: case 0x4Bu:
    case 0x4Cu: case 0x4Du: case 0x4Eu: case 0x4Fu:
        value = get_reg16(cpu, (uint8_t)(opcode & 7u));
        value = alu_sub(ctx, value, 1u, 0u, 16u);
        set_reg16(cpu, (uint8_t)(opcode & 7u), value);
        break;

    case 0x50u: case 0x51u: case 0x52u: case 0x53u:
    case 0x54u: case 0x55u: case 0x56u: case 0x57u:
        push16(ctx, get_reg16(cpu, (uint8_t)(opcode & 7u)));
        break;

    case 0x58u: case 0x59u: case 0x5Au: case 0x5Bu:
    case 0x5Cu: case 0x5Du: case 0x5Eu: case 0x5Fu:
        set_reg16(cpu, (uint8_t)(opcode & 7u), pop16(ctx));
        break;

    /* Conditional jumps */
    case 0x70u: jump_relative8(ctx, (cpu->flags & CPU8088_FLAG_OF) != 0u); break;
    case 0x71u: jump_relative8(ctx, (cpu->flags & CPU8088_FLAG_OF) == 0u); break;
    case 0x72u: jump_relative8(ctx, (cpu->flags & CPU8088_FLAG_CF) != 0u); break;
    case 0x73u: jump_relative8(ctx, (cpu->flags & CPU8088_FLAG_CF) == 0u); break;
    case 0x74u: jump_relative8(ctx, (cpu->flags & CPU8088_FLAG_ZF) != 0u); break;
    case 0x75u: jump_relative8(ctx, (cpu->flags & CPU8088_FLAG_ZF) == 0u); break;
    case 0x76u: jump_relative8(ctx,
        ((cpu->flags & CPU8088_FLAG_CF) != 0u) ||
        ((cpu->flags & CPU8088_FLAG_ZF) != 0u)); break;
    case 0x77u: jump_relative8(ctx,
        ((cpu->flags & CPU8088_FLAG_CF) == 0u) &&
        ((cpu->flags & CPU8088_FLAG_ZF) == 0u)); break;
    case 0x78u: jump_relative8(ctx, (cpu->flags & CPU8088_FLAG_SF) != 0u); break;
    case 0x79u: jump_relative8(ctx, (cpu->flags & CPU8088_FLAG_SF) == 0u); break;
    case 0x7Au: jump_relative8(ctx, (cpu->flags & CPU8088_FLAG_PF) != 0u); break;
    case 0x7Bu: jump_relative8(ctx, (cpu->flags & CPU8088_FLAG_PF) == 0u); break;
    case 0x7Cu: jump_relative8(ctx,
        ((cpu->flags & CPU8088_FLAG_SF) != 0u) !=
        ((cpu->flags & CPU8088_FLAG_OF) != 0u)); break;
    case 0x7Du: jump_relative8(ctx,
        ((cpu->flags & CPU8088_FLAG_SF) != 0u) ==
        ((cpu->flags & CPU8088_FLAG_OF) != 0u)); break;
    case 0x7Eu: jump_relative8(ctx,
        ((cpu->flags & CPU8088_FLAG_ZF) != 0u) ||
        (((cpu->flags & CPU8088_FLAG_SF) != 0u) !=
         ((cpu->flags & CPU8088_FLAG_OF) != 0u))); break;
    case 0x7Fu: jump_relative8(ctx,
        ((cpu->flags & CPU8088_FLAG_ZF) == 0u) &&
        (((cpu->flags & CPU8088_FLAG_SF) != 0u) ==
         ((cpu->flags & CPU8088_FLAG_OF) != 0u))); break;

    /* ALU immediate group */
    case 0x80u: case 0x81u: case 0x82u: case 0x83u:
        group1(ctx, opcode);
        break;

    /* TEST / XCHG */
    case 0x84u:
        decode_modrm(ctx, fetch8(ctx), &modrm);
        (void)alu_logic(ctx,
                        (uint32_t)get_reg8(cpu, modrm.reg) &
                        (uint32_t)read_rm8(ctx, &modrm),
                        8u);
        break;

    case 0x85u:
        decode_modrm(ctx, fetch8(ctx), &modrm);
        (void)alu_logic(ctx,
                        (uint32_t)get_reg16(cpu, modrm.reg) &
                        (uint32_t)read_rm16(ctx, &modrm),
                        16u);
        break;

    case 0x86u:
        decode_modrm(ctx, fetch8(ctx), &modrm);
        value = read_rm8(ctx, &modrm);
        write_rm8(ctx, &modrm, get_reg8(cpu, modrm.reg));
        set_reg8(cpu, modrm.reg, (uint8_t)value);
        break;

    case 0x87u:
        decode_modrm(ctx, fetch8(ctx), &modrm);
        value = read_rm16(ctx, &modrm);
        write_rm16(ctx, &modrm, get_reg16(cpu, modrm.reg));
        set_reg16(cpu, modrm.reg, value);
        break;

    /* MOV */
    case 0x88u:
        decode_modrm(ctx, fetch8(ctx), &modrm);
        write_rm8(ctx, &modrm, get_reg8(cpu, modrm.reg));
        break;

    case 0x89u:
        decode_modrm(ctx, fetch8(ctx), &modrm);
        write_rm16(ctx, &modrm, get_reg16(cpu, modrm.reg));
        break;

    case 0x8Au:
        decode_modrm(ctx, fetch8(ctx), &modrm);
        set_reg8(cpu, modrm.reg, read_rm8(ctx, &modrm));
        break;

    case 0x8Bu:
        decode_modrm(ctx, fetch8(ctx), &modrm);
        set_reg16(cpu, modrm.reg, read_rm16(ctx, &modrm));
        break;

    case 0x8Cu:
        decode_modrm(ctx, fetch8(ctx), &modrm);
        switch (modrm.reg) {
        case 0u: value = cpu->es; break;
        case 1u: value = cpu->cs; break;
        case 2u: value = cpu->ss; break;
        default: value = cpu->ds; break;
        }
        write_rm16(ctx, &modrm, value);
        break;

    case 0x8Du: /* LEA */
        decode_modrm(ctx, fetch8(ctx), &modrm);
        set_reg16(cpu, modrm.reg, modrm.offset);
        break;

    case 0x8Eu:
        decode_modrm(ctx, fetch8(ctx), &modrm);
        value = read_rm16(ctx, &modrm);

        switch (modrm.reg) {
        case 0u: cpu->es = value; break;
        case 1u: cpu->cs = value; break;
        case 2u: cpu->ss = value; break;
        default: cpu->ds = value; break;
        }
        break;

    case 0x8Fu: /* POP RM16 */
        decode_modrm(ctx, fetch8(ctx), &modrm);
        write_rm16(ctx, &modrm, pop16(ctx));
        break;

    /* XCHG AX, r16 / NOP */
    case 0x90u:
        break;

    case 0x91u: case 0x92u: case 0x93u:
    case 0x94u: case 0x95u: case 0x96u: case 0x97u:
        value = get_reg16(cpu, (uint8_t)(opcode & 7u));
        set_reg16(cpu, (uint8_t)(opcode & 7u), cpu->ax);
        cpu->ax = value;
        break;

    /* Sign extension */
    case 0x98u: /* CBW */
        cpu->ax = (uint16_t)(int16_t)(int8_t)get_reg8(cpu, 0u);
        break;

    case 0x99u: /* CWD */
        if ((cpu->ax & 0x8000u) != 0u) {
            cpu->dx = 0xFFFFu;
        } else {
            cpu->dx = 0u;
        }
        break;

    case 0x9Au: { /* CALL FAR */
        uint16_t offset = fetch16(ctx);
        uint16_t segment = fetch16(ctx);

        push16(ctx, cpu->cs);
        push16(ctx, cpu->ip);

        cpu->ip = offset;
        cpu->cs = segment;
        break;
    }

    case 0x9Bu: /* WAIT */
        break;

    case 0x9Cu: /* PUSHF */
        push16(ctx, (uint16_t)(cpu->flags | CPU8088_FLAG_FIXED));
        break;

    case 0x9Du: /* POPF */
        cpu->flags = (uint16_t)((pop16(ctx) & CPU8088_FLAG_MASK) |
                                CPU8088_FLAG_FIXED);
        break;

    case 0x9Eu: { /* SAHF */
        uint8_t ah = get_reg8(cpu, 4u);

        cpu->flags = (uint16_t)((cpu->flags & 0xFF00u) |
                                (ah & 0xD5u) | CPU8088_FLAG_FIXED);
        break;
    }

    case 0x9Fu: /* LAHF */
        set_reg8(cpu, 4u, (uint8_t)(cpu->flags & 0xD5u));
        break;

    /* MOV accumulator and direct memory operand */
    case 0xA0u:
        address = fetch16(ctx);
        set_reg8(cpu, 0u, mem_read8(ctx, get_segment(ctx, cpu->ds), address));
        break;

    case 0xA1u:
        address = fetch16(ctx);
        cpu->ax = mem_read16(ctx, get_segment(ctx, cpu->ds), address);
        break;

    case 0xA2u:
        address = fetch16(ctx);
        mem_write8(ctx, get_segment(ctx, cpu->ds), address,
                   get_reg8(cpu, 0u));
        break;

    case 0xA3u:
        address = fetch16(ctx);
        mem_write16(ctx, get_segment(ctx, cpu->ds), address, cpu->ax);
        break;

    /* String operations */
    case 0xA4u: case 0xA5u:
    case 0xA6u: case 0xA7u:
    case 0xAAu: case 0xABu:
    case 0xACu: case 0xADu:
    case 0xAEu: case 0xAFu:
        string_operation(ctx, opcode);
        break;

    /* TEST accumulator with immediate */
    case 0xA8u:
        (void)alu_logic(ctx,
                        (uint32_t)get_reg8(cpu, 0u) & (uint32_t)fetch8(ctx),
                        8u);
        break;

    case 0xA9u:
        (void)alu_logic(ctx, (uint32_t)cpu->ax & (uint32_t)fetch16(ctx), 16u);
        break;

    /* MOV register, immediate */
    case 0xB0u: case 0xB1u: case 0xB2u: case 0xB3u:
    case 0xB4u: case 0xB5u: case 0xB6u: case 0xB7u:
        set_reg8(cpu, (uint8_t)(opcode & 7u), fetch8(ctx));
        break;

    case 0xB8u: case 0xB9u: case 0xBAu: case 0xBBu:
    case 0xBCu: case 0xBDu: case 0xBEu: case 0xBFu:
        set_reg16(cpu, (uint8_t)(opcode & 7u), fetch16(ctx));
        break;

    /* Return */
    case 0xC2u:
        value = fetch16(ctx);
        cpu->ip = pop16(ctx);
        cpu->sp = (uint16_t)(cpu->sp + value);
        break;

    case 0xC3u:
        cpu->ip = pop16(ctx);
        break;

    /* LES / LDS */
    case 0xC4u:
        decode_modrm(ctx, fetch8(ctx), &modrm);
        set_reg16(cpu, modrm.reg,
                  mem_read16(ctx, modrm.segment, modrm.offset));
        cpu->es = mem_read16(ctx, modrm.segment,
                             (uint16_t)(modrm.offset + 2u));
        break;

    case 0xC5u:
        decode_modrm(ctx, fetch8(ctx), &modrm);
        set_reg16(cpu, modrm.reg,
                  mem_read16(ctx, modrm.segment, modrm.offset));
        cpu->ds = mem_read16(ctx, modrm.segment,
                             (uint16_t)(modrm.offset + 2u));
        break;

    /* MOV immediate to RM */
    case 0xC6u:
        decode_modrm(ctx, fetch8(ctx), &modrm);
        write_rm8(ctx, &modrm, fetch8(ctx));
        break;

    case 0xC7u:
        decode_modrm(ctx, fetch8(ctx), &modrm);
        write_rm16(ctx, &modrm, fetch16(ctx));
        break;

    /* Interrupts */
    case 0xCCu:
        interrupt(ctx, 3u);
        break;

    case 0xCDu:
        interrupt(ctx, fetch8(ctx));
        break;

    case 0xCEu:
        if ((cpu->flags & CPU8088_FLAG_OF) != 0u) {
            interrupt(ctx, 4u);
        }
        break;

    case 0xCFu: /* IRET */
        cpu->ip = pop16(ctx);
        cpu->cs = pop16(ctx);
        cpu->flags = (uint16_t)((pop16(ctx) & CPU8088_FLAG_MASK) |
                                CPU8088_FLAG_FIXED);
        break;

    /* Shift / rotate group */
    case 0xD0u: case 0xD1u: case 0xD2u: case 0xD3u:
        decode_modrm(ctx, fetch8(ctx), &modrm);
        width = ((opcode & 1u) != 0u) ? 16u : 8u;
        operation = modrm.reg;

        if ((opcode == 0xD0u) || (opcode == 0xD1u)) {
            count = 1u;
        } else {
            count = get_reg8(cpu, 1u); /* CL */
        }

        if (width == 8u) {
            value = shift_rotate(ctx, operation, read_rm8(ctx, &modrm),
                                 count, 8u);
            write_rm8(ctx, &modrm, (uint8_t)value);
        } else {
            value = shift_rotate(ctx, operation, read_rm16(ctx, &modrm),
                                 count, 16u);
            write_rm16(ctx, &modrm, value);
        }
        break;

    case 0xD4u: { /* AAM */
        uint8_t base = fetch8(ctx);

        if (base == 0u) {
            interrupt(ctx, 0u);
            break;
        }

        set_reg8(cpu, 0u, (uint8_t)(get_reg8(cpu, 0u) % base));
        set_reg8(cpu, 4u, (uint8_t)(get_reg8(cpu, 0u) / base));
        set_szp(ctx, get_reg8(cpu, 0u), 8u);
        break;
    }

    case 0xD5u: { /* AAD */
        uint8_t base = fetch8(ctx);
        uint8_t al = get_reg8(cpu, 0u);
        uint8_t ah = get_reg8(cpu, 4u);

        al = (uint8_t)((al + ((uint16_t)ah * base)) & 0xFFu);
        set_reg8(cpu, 4u, 0u);
        set_reg8(cpu, 0u, al);
        set_szp(ctx, al, 8u);
        break;
    }

    case 0xD7u: /* XLAT */
        set_reg8(cpu, 0u,
                 mem_read8(ctx, get_segment(ctx, cpu->ds),
                           (uint16_t)(cpu->bx + get_reg8(cpu, 0u))));
        break;

    /* LOOP instructions */
    case 0xE0u: /* LOOPNZ */
        cpu->cx = (uint16_t)(cpu->cx - 1u);
        jump_relative8(ctx, (cpu->cx != 0u) &&
                           ((cpu->flags & CPU8088_FLAG_ZF) == 0u));
        break;

    case 0xE1u: /* LOOPZ */
        cpu->cx = (uint16_t)(cpu->cx - 1u);
        jump_relative8(ctx, (cpu->cx != 0u) &&
                           ((cpu->flags & CPU8088_FLAG_ZF) != 0u));
        break;

    case 0xE2u: /* LOOP */
        cpu->cx = (uint16_t)(cpu->cx - 1u);
        jump_relative8(ctx, cpu->cx != 0u);
        break;

    case 0xE3u: /* JCXZ */
        jump_relative8(ctx, cpu->cx == 0u);
        break;

    /* Port I/O */
    case 0xE4u:
        set_reg8(cpu, 0u, cpu8088_io_read8(fetch8(ctx)));
        break;

    case 0xE5u:
        cpu->ax = cpu8088_io_read16(fetch8(ctx));
        break;

    case 0xE6u:
        cpu8088_io_write8(fetch8(ctx), get_reg8(cpu, 0u));
        break;

    case 0xE7u:
        cpu8088_io_write16(fetch8(ctx), cpu->ax);
        break;

    /* CALL / JMP */
    case 0xE8u:
        value = fetch16(ctx);
        push16(ctx, cpu->ip);
        cpu->ip = (uint16_t)(cpu->ip + value);
        break;

    case 0xE9u:
        value = fetch16(ctx);
        cpu->ip = (uint16_t)(cpu->ip + value);
        break;

    case 0xEAu: {
        uint16_t offset = fetch16(ctx);
        uint16_t segment = fetch16(ctx);

        cpu->ip = offset;
        cpu->cs = segment;
        break;
    }

    case 0xEBu:
        jump_relative8(ctx, true);
        break;

    /* Port I/O via DX */
    case 0xECu:
        set_reg8(cpu, 0u, cpu8088_io_read8(cpu->dx));
        break;

    case 0xEDu:
        cpu->ax = cpu8088_io_read16(cpu->dx);
        break;

    case 0xEEu:
        cpu8088_io_write8(cpu->dx, get_reg8(cpu, 0u));
        break;

    case 0xEFu:
        cpu8088_io_write16(cpu->dx, cpu->ax);
        break;

    /* Flags and HALT */
    case 0xF4u:
        cpu->halted = true;
        break;

    case 0xF5u:
        cpu->flags ^= CPU8088_FLAG_CF;
        break;

    case 0xF8u:
        cpu->flags &= ~CPU8088_FLAG_CF;
        break;

    case 0xF9u:
        cpu->flags |= CPU8088_FLAG_CF;
        break;

    case 0xFAu:
        cpu->flags &= ~CPU8088_FLAG_IF;
        break;

    case 0xFBu:
        cpu->flags |= CPU8088_FLAG_IF;
        break;

    case 0xFCu:
        cpu->flags &= ~CPU8088_FLAG_DF;
        break;

    case 0xFDu:
        cpu->flags |= CPU8088_FLAG_DF;
        break;

    case 0xFEu:
        group4(ctx, opcode);
        break;

    case 0xFFu:
        group5(ctx, opcode);
        break;

    /* MUL / IMUL / DIV / IDIV / NOT / NEG / TEST */
    case 0xF6u: case 0xF7u:
        group3(ctx, opcode);
        break;

    default:
        /* Invalid opcode: raise interrupt 6. */
        interrupt(ctx, 6u);
        break;
    }

    /* Conservative cycle estimate; refine per-opcode if timing matters. */
    return 10u;
}

/* ------------------------------------------------------------------ */
/* Public API                                                          */
/* ------------------------------------------------------------------ */

void cpu8088_reset(cpu8088_t *cpu)
{
    if (cpu == 0) {
        return;
    }

    cpu->ax = 0u;
    cpu->bx = 0u;
    cpu->cx = 0u;
    cpu->dx = 0u;

    cpu->sp = 0u;
    cpu->bp = 0u;
    cpu->si = 0u;
    cpu->di = 0u;

    cpu->cs = 0xFFFFu;
    cpu->ds = 0u;
    cpu->ss = 0u;
    cpu->es = 0u;

    cpu->ip = 0u;
    cpu->flags = CPU8088_FLAG_FIXED;

    cpu->halted = false;
    cpu->nmi_pending = false;
    cpu->intr_pending = false;
    cpu->intr_vector = 0u;
    cpu->cycles = 0u;
}

uint32_t cpu8088_step(cpu8088_t *cpu)
{
    cpu_ctx_t ctx;
    uint8_t opcode;
    uint32_t cycles;

    if (cpu == 0) {
        return 0u;
    }

    if (cpu->halted) {
        if (cpu->nmi_pending ||
            (cpu->intr_pending && ((cpu->flags & CPU8088_FLAG_IF) != 0u))) {
            cpu->halted = false;
        } else {
            return 1u;
        }
    }

    ctx.cpu = cpu;
    ctx.has_seg_override = false;
    ctx.seg_override = 0u;
    ctx.rep = false;
    ctx.repne = false;
    ctx.instruction_start = cpu->ip;

    /* Prefixes */
    for (;;) {
        opcode = cpu8088_mem_read8(cpu8088_seg_phys(cpu->cs, cpu->ip));

        if (opcode == 0x26u) {
            ctx.has_seg_override = true;
            ctx.seg_override = cpu->es;
        } else if (opcode == 0x2Eu) {
            ctx.has_seg_override = true;
            ctx.seg_override = cpu->cs;
        } else if (opcode == 0x36u) {
            ctx.has_seg_override = true;
            ctx.seg_override = cpu->ss;
        } else if (opcode == 0x3Eu) {
            ctx.has_seg_override = true;
            ctx.seg_override = cpu->ds;
        } else if (opcode == 0xF0u) {
            /* LOCK: no bus-lock modelling in this core. */
        } else if (opcode == 0xF2u) {
            ctx.rep = true;
            ctx.repne = true;
        } else if (opcode == 0xF3u) {
            ctx.rep = true;
            ctx.repne = false;
        } else {
            break;
        }

        cpu->ip = (uint16_t)(cpu->ip + 1u);
    }

    cpu->ip = (uint16_t)(cpu->ip + 1u);

    if (cpu->nmi_pending) {
        cpu->nmi_pending = false;
        interrupt(&ctx, 2u);
        cpu->cycles += 50u;
        return 50u;
    }

    if (cpu->intr_pending &&
        ((cpu->flags & CPU8088_FLAG_IF) != 0u)) {
        cpu->intr_pending = false;
        interrupt(&ctx, cpu->intr_vector);
        cpu->cycles += 50u;
        return 50u;
    }

    cycles = execute(&ctx, opcode);
    cpu->cycles += cycles;

    return cycles;
}

uint32_t cpu8088_run(cpu8088_t *cpu, uint32_t max_cycles)
{
    uint32_t executed = 0u;

    if (cpu == 0) {
        return 0u;
    }

    while (executed < max_cycles) {
        uint32_t cycles = cpu8088_step(cpu);

        if (cycles == 0u) {
            break;
        }

        executed += cycles;
    }

    return executed;
}

void cpu8088_intr(cpu8088_t *cpu, uint8_t vector)
{
    if (cpu == 0) {
        return;
    }

    cpu->intr_pending = true;
    cpu->intr_vector = vector;
}

void cpu8088_nmi(cpu8088_t *cpu)
{
    if (cpu == 0) {
        return;
    }

    cpu->nmi_pending = true;
}