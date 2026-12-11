#include "onebit.h"

#include <string.h>

/*
 * The only arithmetic hardware is a 1-bit full adder/subtractor.  Every
 * 8-bit and 16-bit operation below is a serial loop over it.
 */
static uint8_t alu_add(uint8_t x, uint8_t y, uint8_t *carry) {
    uint8_t sum = x ^ y ^ *carry;
    *carry = (x & y) | (x & *carry) | (y & *carry);
    return sum;
}

static uint8_t alu_sub(uint8_t x, uint8_t y, uint8_t *borrow) {
    uint8_t diff = x ^ y ^ *borrow;
    *borrow = (uint8_t)((~x & (y | *borrow)) | (y & *borrow));
    return diff;
}

uint8_t onebit_mem_get(const OneBit *machine, uint16_t address) {
    return (uint8_t)((machine->mem[address >> 3] >> (address & 7)) & 1u);
}

void onebit_mem_set(OneBit *machine, uint16_t address, uint8_t value) {
    uint8_t mask = (uint8_t)(1u << (address & 7));
    uint8_t *byte = &machine->mem[address >> 3];
    if (value & 1u) *byte |= mask;
    else *byte = (uint8_t)(*byte & ~mask);
}

static uint8_t acc_get(const OneBit *m, int bit) {
    return onebit_mem_get(m, (uint16_t)(OB_ACC + bit));
}

static void acc_set(OneBit *m, int bit, uint8_t value) {
    onebit_mem_set(m, (uint16_t)(OB_ACC + bit), value);
}

static uint16_t pointer_get(const OneBit *m) {
    uint16_t value = 0;
    for (int i = 0; i < 16; i++)
        value |= (uint16_t)(onebit_mem_get(m, (uint16_t)(OB_PTR + i)) << i);
    return value;
}

static uint32_t fetch(OneBit *m) {
    uint32_t value = 0;
    for (int i = 0; i < OB_INSTRUCTION_BITS; i++) {
        value = (value << 1) | onebit_mem_get(m, m->pc++);
        m->bit_cycles++;
    }
    return value;
}

static void op_load_imm(OneBit *m, uint16_t immediate) {
    uint8_t zero = 1;
    for (int i = 0; i < 8; i++) {
        uint8_t bit = (uint8_t)((immediate >> i) & 1u);
        acc_set(m, i, bit);
        zero &= (uint8_t)!bit;
        m->bit_cycles++;
    }
    m->z = zero;
    m->c = 0;
}

static void op_load(OneBit *m, uint16_t address) {
    uint8_t zero = 1;
    for (int i = 0; i < 8; i++) {
        uint8_t bit = onebit_mem_get(m, (uint16_t)(address + i));
        acc_set(m, i, bit);
        zero &= (uint8_t)!bit;
        m->bit_cycles++;
    }
    m->z = zero;
    m->c = 0;
}

static void op_store(OneBit *m, uint16_t address) {
    uint8_t zero = 1;
    for (int i = 0; i < 8; i++) {
        uint8_t bit = acc_get(m, i);
        onebit_mem_set(m, (uint16_t)(address + i), bit);
        zero &= (uint8_t)!bit;
        m->bit_cycles++;
    }
    m->z = zero;
}

static void op_add(OneBit *m, uint16_t address) {
    uint8_t carry = 0, zero = 1;
    for (int i = 0; i < 8; i++) {
        uint8_t sum = alu_add(acc_get(m, i), onebit_mem_get(m, (uint16_t)(address + i)), &carry);
        acc_set(m, i, sum);
        zero &= (uint8_t)!sum;
        m->bit_cycles++;
    }
    m->c = carry;
    m->z = zero;
}

static void op_subtract(OneBit *m, uint16_t address, bool store) {
    uint8_t borrow = 0, zero = 1;
    for (int i = 0; i < 8; i++) {
        uint8_t diff = alu_sub(acc_get(m, i), onebit_mem_get(m, (uint16_t)(address + i)), &borrow);
        if (store) acc_set(m, i, diff);
        zero &= (uint8_t)!diff;
        m->bit_cycles++;
    }
    m->c = (uint8_t)!borrow;
    m->z = zero;
}

static void op_logic(OneBit *m, uint16_t address, unsigned opcode) {
    uint8_t zero = 1;
    for (int i = 0; i < 8; i++) {
        uint8_t x = acc_get(m, i), y = onebit_mem_get(m, (uint16_t)(address + i)), bit;
        if (opcode == OB_AND) bit = x & y;
        else if (opcode == OB_OR) bit = x | y;
        else bit = x ^ y;
        acc_set(m, i, bit);
        zero &= (uint8_t)!bit;
        m->bit_cycles++;
    }
    m->z = zero;
    m->c = 0;
}

static void op_not(OneBit *m) {
    uint8_t zero = 1;
    for (int i = 0; i < 8; i++) {
        uint8_t bit = (uint8_t)!acc_get(m, i);
        acc_set(m, i, bit);
        zero &= (uint8_t)!bit;
        m->bit_cycles++;
    }
    m->z = zero;
}

static void op_shift(OneBit *m, bool left) {
    uint8_t edge = left ? acc_get(m, 7) : acc_get(m, 0);
    uint8_t zero = 1;
    if (left) {
        for (int i = 0; i < 8; i++) {
            uint8_t bit = i == 7 ? 0 : acc_get(m, i + 1);
            acc_set(m, i, bit);
            zero &= (uint8_t)!bit;
            m->bit_cycles++;
        }
    } else {
        for (int i = 7; i >= 0; i--) {
            uint8_t bit = i == 0 ? 0 : acc_get(m, i - 1);
            acc_set(m, i, bit);
            zero &= (uint8_t)!bit;
            m->bit_cycles++;
        }
    }
    m->c = edge;
    m->z = zero;
}

static void op_input(OneBit *m) {
    uint8_t zero = 1;
    for (int i = 0; i < 8; i++) {
        uint8_t bit = (uint8_t)((m->input >> i) & 1u);
        acc_set(m, i, bit);
        zero &= (uint8_t)!bit;
        m->bit_cycles++;
    }
    m->a = (uint8_t)(m->input != 0);
    m->z = zero;
}

static void op_output(OneBit *m) {
    m->output = 0;
    for (int i = 0; i < 8; i++) {
        uint8_t bit = acc_get(m, i);
        if (bit) m->output = (uint8_t)(m->output | (1u << i));
        onebit_mem_set(m, (uint16_t)(OB_OUT_BASE + i), bit);
        m->bit_cycles++;
    }
}

static void op_store_pointer(OneBit *m) {
    uint16_t pointer = pointer_get(m);
    for (int i = 0; i < 8; i++) {
        onebit_mem_set(m, (uint16_t)(pointer + i), acc_get(m, i));
        m->bit_cycles++;
    }
}

static void op_load_pointer(OneBit *m) {
    uint16_t pointer = pointer_get(m);
    uint8_t zero = 1;
    for (int i = 0; i < 8; i++) {
        uint8_t bit = onebit_mem_get(m, (uint16_t)(pointer + i));
        acc_set(m, i, bit);
        zero &= (uint8_t)!bit;
        m->bit_cycles++;
    }
    m->z = zero;
}

static void op_bump_pointer(OneBit *m, bool increment) {
    uint8_t carry = 1;
    for (int i = 0; i < 16; i++) {
        uint8_t x = onebit_mem_get(m, (uint16_t)(OB_PTR + i));
        uint8_t bit;
        if (increment) {
            uint8_t y = 0;
            bit = alu_add(x, y, &carry);
        } else {
            uint8_t borrow = carry;
            bit = alu_sub(x, 0, &borrow);
            carry = borrow;
        }
        onebit_mem_set(m, (uint16_t)(OB_PTR + i), bit);
        m->bit_cycles++;
    }
}

void onebit_reset(OneBit *machine) {
    memset(machine, 0, sizeof(*machine));
}

bool onebit_load(OneBit *machine, const char *bits) {
    size_t address = 0;
    for (const char *p = bits; *p; p++) {
        if (*p != '0' && *p != '1') continue;
        if (address >= OB_MEM_BITS) return false;
        onebit_mem_set(machine, (uint16_t)address, (uint8_t)(*p - '0'));
        address++;
    }
    return address != 0;
}

bool onebit_step(OneBit *machine) {
    if (machine->halted) return false;
    uint32_t instruction = fetch(machine);
    unsigned opcode = (unsigned)(instruction >> (OB_INSTRUCTION_BITS - OB_OPCODE_BITS));
    uint16_t argument = (uint16_t)((instruction >> 3) & 0xFFFF);
    switch (opcode) {
    case OB_LDAI: op_load_imm(machine, argument); break;
    case OB_LDA:  op_load(machine, argument); break;
    case OB_STA:  op_store(machine, argument); break;
    case OB_ADD:  op_add(machine, argument); break;
    case OB_SUB:  op_subtract(machine, argument, true); break;
    case OB_CMP:  op_subtract(machine, argument, false); break;
    case OB_AND:
    case OB_OR:
    case OB_XOR:  op_logic(machine, argument, opcode); break;
    case OB_NOT:  op_not(machine); break;
    case OB_SHL:  op_shift(machine, true); break;
    case OB_SHR:  op_shift(machine, false); break;
    case OB_IN:   op_input(machine); break;
    case OB_OUT:  op_output(machine); break;
    case OB_STP:  op_store_pointer(machine); break;
    case OB_LDP:  op_load_pointer(machine); break;
    case OB_INCP: op_bump_pointer(machine, true); break;
    case OB_DECP: op_bump_pointer(machine, false); break;
    case OB_JMP:  machine->pc = argument; break;
    case OB_JZ:   if (machine->z) machine->pc = argument; break;
    case OB_JNC:  if (!machine->c) machine->pc = argument; break;
    case OB_JA:   if (machine->a) machine->pc = argument; break;
    case OB_HALT: machine->halted = true; break;
    default: break;
    }
    return true;
}

const char *onebit_opcode_name(unsigned opcode) {
    static const char *const names[OB_OPCODE_COUNT] = {
        "NOP", "LDAI", "LDA", "STA", "ADD", "SUB", "AND", "OR", "XOR", "SHL", "SHR",
        "JMP", "JZ", "JNC", "IN", "OUT", "HALT", "NOT", "CMP", "STP", "LDP", "INCP",
        "DECP", "JA",
    };
    return opcode < OB_OPCODE_COUNT ? names[opcode] : "?";
}
