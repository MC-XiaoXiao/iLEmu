/* SPDX-License-Identifier: GPL-3.0-or-later */
#ifndef ILEMU_READ_SHADOW_H
#define ILEMU_READ_SHADOW_H

#include "arm/condition.h"

#include <stdbool.h>
#include <stdint.h>

#define READ_SHADOW_PAGE_SIZE 4096U
#define READ_SHADOW_LOW_LIMIT 0x10000U

struct ReadShadowLoad {
    uint32_t address;
    uint32_t writeback_value;
    unsigned destination;
    unsigned writeback_register;
    unsigned width;
    unsigned instruction_size;
};

/* No side effects: only the caller can authorize a read from a validated
 * shadow page. The optional writeback is to a separate general register. */
static inline bool shadow_decode_arm(uint32_t instruction, const uint32_t regs[16],
    uint32_t cpsr, struct ReadShadowLoad *load)
{
    // A1 LDR/LDRB immediate post-indexing uses the original base for
    // the read. P=0,W=1 is a different transfer (LDRT/LDRBT).
    const bool post_index = (instruction & 0x0f300000U) == 0x04100000U;
    const bool writeback = post_index || (instruction & 0x0f700000U) == 0x05700000U;
    if ((!writeback && (instruction & 0x0d300000U) != 0x05100000U) ||
        !ilemu_arm_condition_passed(instruction >> 28U, cpsr))
        return false;
    const unsigned destination = (instruction >> 12U) & 15U;
    const unsigned base_register = (instruction >> 16U) & 15U;
    if (destination >= 13 ||
        (writeback && (base_register >= 13 || base_register == destination)))
        return false;
    const uint32_t base = base_register == 15 ? regs[15] + 8U : regs[base_register];
    uint32_t offset = instruction & 0xfffU;
    if (instruction & (1U << 25U)) {
        const unsigned index = instruction & 15U;
        if (index == 15 || (instruction & 0x70U) != 0)
            return false;
        offset = regs[index] << ((instruction >> 7U) & 31U);
    }
    const uint32_t adjusted = (instruction & (1U << 23U)) ? base + offset : base - offset;
    const struct ReadShadowLoad decoded = {
        .address = post_index ? base : adjusted,
        .writeback_value = adjusted,
        .destination = destination,
        .writeback_register = writeback ? base_register : 15U,
        .width = (instruction & (1U << 22U)) ? 1U : 4U,
        .instruction_size = 4,
    };
    *load = decoded;
    return true;
}

static inline bool shadow_wide_load(uint16_t first)
{
    // Unsigned LDRB, LDRH and LDR. Signed loads and memory hints stay
    // on the ordinary fault path.
    return (first & 0xff10U) == 0xf810U && (first & 0x60U) != 0x60U;
}

static inline bool shadow_decode_thumb(uint32_t opcode, const uint32_t regs[16],
    uint32_t cpsr, struct ReadShadowLoad *load)
{
    if ((cpsr & 0x0600fc00U) != 0)
        return false; // Preserve the architectural IT state on fallback.

    const uint16_t instruction = (uint16_t)opcode;
    if (shadow_wide_load(instruction)) {
        const uint16_t second = (uint16_t)(opcode >> 16U);
        const unsigned rn = instruction & 15U;
        const unsigned rt = second >> 12U;
        if (rt >= 13U || rn == 15U)
            return false;
        const uint32_t base = regs[rn];
        uint32_t offset;
        if (instruction & 0x80U) {
            offset = second & 0xfffU;
        } else if ((second & 0xfc0U) == 0 && (second & 15U) < 13U) {
            offset = regs[second & 15U] << ((second >> 4U) & 3U);
        } else {
            return false;
        }
        const struct ReadShadowLoad decoded = {
            .address = base + offset,
            .writeback_value = 0,
            .destination = rt,
            .writeback_register = 15U,
            .width = 1U << ((instruction >> 5U) & 3U),
            .instruction_size = 4,
        };
        *load = decoded;
        return true;
    }
    uint32_t address;
    unsigned width = 4;
    unsigned destination = instruction & 7U;
    const uint32_t base = regs[(instruction >> 3U) & 7U];
    if ((instruction & 0xfe00U) == 0x5800U ||
        (instruction & 0xfe00U) == 0x5a00U ||
        (instruction & 0xfe00U) == 0x5c00U) {
        width = (instruction & 0x0400U) ? 1U : (instruction & 0x0200U) ? 2U : 4U;
        address = base + regs[(instruction >> 6U) & 7U];
    } else if ((instruction & 0xf800U) == 0x6800U ||
               (instruction & 0xf800U) == 0x7800U ||
               (instruction & 0xf800U) == 0x8800U) {
        width = (instruction & 0x8000U) ? 2U : (instruction & 0x1000U) ? 1U : 4U;
        address = base + ((instruction >> 6U) & 31U) * width;
    } else if ((instruction & 0xf800U) == 0x9800U) {
        destination = (instruction >> 8U) & 7U;
        address = regs[13] + (instruction & 255U) * 4U;
    } else if ((instruction & 0xf800U) == 0x4800U) {
        destination = (instruction >> 8U) & 7U;
        address = ((regs[15] + 4U) & ~3U) + (instruction & 255U) * 4U;
    } else
        return false;
    const struct ReadShadowLoad decoded = {
        .address = address,
        .writeback_value = 0,
        .destination = destination,
        .writeback_register = 15U,
        .width = width,
        .instruction_size = 2,
    };
    *load = decoded;
    return true;
}

static inline bool shadow_decode(uint32_t instruction, const uint32_t regs[16],
    uint32_t cpsr, uint32_t fault_address, struct ReadShadowLoad *out)
{
    const bool thumb = (cpsr & 0x20U) != 0;
    if (regs[15] < READ_SHADOW_LOW_LIMIT || (regs[15] & (thumb ? 1U : 3U)) != 0 ||
        fault_address >= READ_SHADOW_LOW_LIMIT ||
        (cpsr & (0x01000000U | 0x200U | 0x1fU)) != 0x10U)
        return false;
    struct ReadShadowLoad load;
    const bool supported = thumb
        ? shadow_decode_thumb(instruction, regs, cpsr, &load)
        : shadow_decode_arm(instruction, regs, cpsr, &load);
    if (!supported || load.address != fault_address ||
        (load.address & (load.width - 1U)) != 0 ||
        (load.address & (READ_SHADOW_PAGE_SIZE - 1U)) + load.width > READ_SHADOW_PAGE_SIZE)
        return false;
    *out = load;
    return true;
}

/* The caller supplies only the current, canonical, authorization-checked
 * read-only image for this exact denied low page. */
static inline void shadow_complete(uint32_t regs[16], const struct ReadShadowLoad *load,
    const unsigned char page[READ_SHADOW_PAGE_SIZE])
{
    const unsigned offset = load->address & (READ_SHADOW_PAGE_SIZE - 1U);
    uint32_t value = page[offset];
    if (load->width >= 2)
        value |= (uint32_t)page[offset + 1] << 8U;
    if (load->width == 4) {
        value |= (uint32_t)page[offset + 2] << 16U;
        value |= (uint32_t)page[offset + 3] << 24U;
    }
    // The load must finish before changing either guest register. An
    // unmatched or unavailable shadow still returns the original fault.
    if (load->writeback_register != 15U)
        regs[load->writeback_register] = load->writeback_value;
    regs[load->destination] = value;
    regs[15] += load->instruction_size;
}

#endif
