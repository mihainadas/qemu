/*
 * NVIDIA G80 probe core
 *
 * This is deliberately a probe model, not a GPU renderer. It implements only
 * externally documented top-level registers and BAR5 indirect access. Unknown
 * registers read as zero and are counted so traces can guide the next slice.
 *
 * Copyright (c) 2026 Retro Hardware Lab contributors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "hw/display/g80-probe.h"

#define G80_PMC_BOOT0              0x000000
#define G80_PMC_ENDIAN             0x000004
#define G80_PMC_INTR_HOST          0x000100
#define G80_PMC_INTR_ENABLE_HOST   0x000140
#define G80_PMC_INTR_LINE_HOST     0x000160
#define G80_PMC_ENABLE             0x000200

#define G80_PMC_INTR_SOFTWARE      (1U << 31)
#define G80_PMC_INTR_ENABLE_HW     (1U << 0)
#define G80_PMC_INTR_ENABLE_SW     (1U << 1)

#define G80_BAR5_SIGNATURE         0x2469fdb9
#define G80_BAR5_MASTER            0x00
#define G80_BAR5_ENABLE            0x04
#define G80_BAR5_BAR0_ADDRESS      0x08
#define G80_BAR5_BAR0_DATA         0x0c
#define G80_BAR5_BAR1_ADDRESS      0x10
#define G80_BAR5_BAR1_DATA         0x14
#define G80_BAR5_BAR3_ADDRESS      0x18
#define G80_BAR5_BAR3_DATA         0x1c

#define G80_PROBE_PAGE_SHIFT       12
#define G80_PROBE_PAGE_SIZE        (1 << G80_PROBE_PAGE_SHIFT)

static hwaddr g80_probe_region_size(G80ProbeRegion region)
{
    switch (region) {
    case G80_PROBE_REGION_BAR0:
        return G80_PROBE_BAR0_SIZE;
    case G80_PROBE_REGION_BAR1:
        return G80_PROBE_BAR1_SIZE;
    case G80_PROBE_REGION_BAR3:
        return G80_PROBE_BAR3_SIZE;
    case G80_PROBE_REGION_BAR5:
        return G80_PROBE_BAR5_SIZE;
    default:
        g_assert_not_reached();
    }
}

static bool g80_probe_access_valid(G80ProbeRegion region, hwaddr offset,
                                   unsigned size)
{
    hwaddr region_size = g80_probe_region_size(region);

    if (size != 1 && size != 2 && size != 4 && size != 8) {
        return false;
    }
    return offset < region_size && size <= region_size - offset;
}

static uint64_t g80_probe_core_read_internal(G80ProbeCore *core,
                                              G80ProbeRegion region,
                                              hwaddr offset, unsigned size,
                                              bool *known,
                                              bool count_unknown);
static void g80_probe_core_write_internal(G80ProbeCore *core,
                                          G80ProbeRegion region,
                                          hwaddr offset, uint64_t value,
                                          unsigned size, bool *known,
                                          bool count_unknown);

static void g80_probe_update_irq(G80ProbeCore *core)
{
    bool level = (core->intr_status & G80_PMC_INTR_SOFTWARE) &&
                 (core->intr_enable & G80_PMC_INTR_ENABLE_SW);

    if (level == core->irq_level) {
        return;
    }

    core->irq_level = level;
    if (core->irq_changed) {
        core->irq_changed(core->irq_opaque, level);
    }
}

static uint64_t g80_probe_aperture_read(GHashTable *table, hwaddr offset,
                                        unsigned size)
{
    uint64_t value = 0;
    unsigned i;

    for (i = 0; i < size; i++) {
        hwaddr address = offset + i;
        gpointer key = GSIZE_TO_POINTER((address >> G80_PROBE_PAGE_SHIFT) + 1);
        uint8_t *page = g_hash_table_lookup(table, key);

        if (page) {
            value |= (uint64_t)page[address & (G80_PROBE_PAGE_SIZE - 1)]
                     << (i * 8);
        }
    }

    return value;
}

static void g80_probe_aperture_write(GHashTable *table, hwaddr offset,
                                     uint64_t value, unsigned size)
{
    unsigned i;

    for (i = 0; i < size; i++) {
        hwaddr address = offset + i;
        gpointer key = GSIZE_TO_POINTER((address >> G80_PROBE_PAGE_SHIFT) + 1);
        uint8_t *page = g_hash_table_lookup(table, key);

        if (!page) {
            page = g_malloc0(G80_PROBE_PAGE_SIZE);
            g_hash_table_insert(table, key, page);
        }
        page[address & (G80_PROBE_PAGE_SIZE - 1)] = value >> (i * 8);
    }
}

static unsigned g80_probe_bar5_index(hwaddr offset)
{
    return (offset - G80_BAR5_BAR0_ADDRESS) / 8;
}

static G80ProbeRegion g80_probe_bar5_region(unsigned index)
{
    static const G80ProbeRegion regions[] = {
        G80_PROBE_REGION_BAR0,
        G80_PROBE_REGION_BAR1,
        G80_PROBE_REGION_BAR3,
    };

    assert(index < ARRAY_SIZE(regions));
    return regions[index];
}

static uint64_t g80_probe_bar5_read(G80ProbeCore *core, hwaddr offset,
                                    unsigned size, bool *known)
{
    unsigned index;

    if (size != 4 || offset > G80_BAR5_BAR3_DATA || (offset & 3)) {
        *known = false;
        return 0;
    }

    *known = true;
    if (offset == G80_BAR5_MASTER) {
        return G80_BAR5_SIGNATURE;
    }

    if (!core->io_master_enable) {
        return UINT32_MAX;
    }

    if (offset == G80_BAR5_ENABLE) {
        return core->io_data_enable;
    }

    index = g80_probe_bar5_index(offset);
    if (!(offset & 4)) {
        return core->io_address[index];
    }

    if (!core->io_data_enable) {
        return core->io_data[index];
    }

    return g80_probe_core_read_internal(core, g80_probe_bar5_region(index),
                                        core->io_address[index], 4, known,
                                        false);
}

static void g80_probe_bar5_write(G80ProbeCore *core, hwaddr offset,
                                 uint64_t value, unsigned size, bool *known)
{
    unsigned index;

    if (size != 4 || offset > G80_BAR5_BAR3_DATA || (offset & 3)) {
        *known = false;
        return;
    }

    *known = true;
    if (offset == G80_BAR5_MASTER) {
        core->io_master_enable = value & 1;
        return;
    }

    if (!core->io_master_enable) {
        return;
    }

    if (offset == G80_BAR5_ENABLE) {
        core->io_data_enable = value & 1;
        return;
    }

    index = g80_probe_bar5_index(offset);
    if (!(offset & 4)) {
        value &= ~3U;
        if (index != 1) {
            /*
             * envytools documents that BAR5 masks BAR0 and BAR3 indirect
             * addresses to 24 bits, even though direct BAR3 is 32 MiB:
             * https://envytools.readthedocs.io/en/latest/hw/bus/bars.html
             */
            value &= 0x00ffffff;
        }
        core->io_address[index] = value;
        return;
    }

    if (!core->io_data_enable) {
        core->io_data[index] = value;
        return;
    }

    g80_probe_core_write_internal(core, g80_probe_bar5_region(index),
                                  core->io_address[index], value, 4, known,
                                  false);
}

void g80_probe_core_init(G80ProbeCore *core, uint32_t boot0,
                         uint32_t enable_reset,
                         G80ProbeIrqChanged *irq_changed, void *irq_opaque)
{
    memset(core, 0, sizeof(*core));
    core->boot0 = boot0;
    core->enable_reset = enable_reset;
    core->irq_changed = irq_changed;
    core->irq_opaque = irq_opaque;
    core->bar1 = g_hash_table_new_full(g_direct_hash, g_direct_equal,
                                      NULL, g_free);
    core->bar3 = g_hash_table_new_full(g_direct_hash, g_direct_equal,
                                      NULL, g_free);
    g80_probe_core_reset(core);
}

void g80_probe_core_reset(G80ProbeCore *core)
{
    /*
     * Sparse aperture contents and lifetime unknown-access counters are probe
     * observations, so system reset deliberately retains them. This is not a
     * claim about physical VRAM retention.
     */
    core->intr_status = 0;
    core->intr_enable = 0;
    core->enable = core->enable_reset;
    core->io_master_enable = false;
    core->io_data_enable = false;
    memset(core->io_address, 0, sizeof(core->io_address));
    memset(core->io_data, 0, sizeof(core->io_data));
    g80_probe_update_irq(core);
}

void g80_probe_core_cleanup(G80ProbeCore *core)
{
    g_clear_pointer(&core->bar1, g_hash_table_unref);
    g_clear_pointer(&core->bar3, g_hash_table_unref);
}

static uint64_t g80_probe_core_read_internal(G80ProbeCore *core,
                                              G80ProbeRegion region,
                                              hwaddr offset, unsigned size,
                                              bool *known,
                                              bool count_unknown)
{
    uint64_t value = 0;

    if (!g80_probe_access_valid(region, offset, size)) {
        *known = false;
        if (count_unknown) {
            core->unknown_reads++;
        }
        return 0;
    }

    *known = true;
    switch (region) {
    case G80_PROBE_REGION_BAR0:
        if (size != 4 || (offset & 3)) {
            *known = false;
            break;
        }
        switch (offset) {
        case G80_PMC_BOOT0:
            value = core->boot0;
            break;
        case G80_PMC_ENDIAN:
            value = 0;
            break;
        case G80_PMC_INTR_HOST:
            value = core->intr_status;
            break;
        case G80_PMC_INTR_ENABLE_HOST:
            value = core->intr_enable;
            break;
        case G80_PMC_INTR_LINE_HOST:
            value = !core->irq_level;
            break;
        case G80_PMC_ENABLE:
            value = core->enable;
            break;
        default:
            *known = false;
            break;
        }
        break;
    case G80_PROBE_REGION_BAR1:
        value = g80_probe_aperture_read(core->bar1, offset, size);
        break;
    case G80_PROBE_REGION_BAR3:
        value = g80_probe_aperture_read(core->bar3, offset, size);
        break;
    case G80_PROBE_REGION_BAR5:
        value = g80_probe_bar5_read(core, offset, size, known);
        break;
    default:
        g_assert_not_reached();
    }

    if (!*known && count_unknown) {
        core->unknown_reads++;
    }
    return value;
}

uint64_t g80_probe_core_read(G80ProbeCore *core, G80ProbeRegion region,
                             hwaddr offset, unsigned size, bool *known)
{
    return g80_probe_core_read_internal(core, region, offset, size, known,
                                        true);
}

static void g80_probe_core_write_internal(G80ProbeCore *core,
                                          G80ProbeRegion region,
                                          hwaddr offset, uint64_t value,
                                          unsigned size, bool *known,
                                          bool count_unknown)
{
    if (!g80_probe_access_valid(region, offset, size)) {
        *known = false;
        if (count_unknown) {
            core->unknown_writes++;
        }
        return;
    }

    *known = true;
    switch (region) {
    case G80_PROBE_REGION_BAR0:
        if (size != 4 || (offset & 3)) {
            *known = false;
            break;
        }
        switch (offset) {
        case G80_PMC_ENDIAN:
            /* Probe remains little-endian. The documented flip is deferred. */
            break;
        case G80_PMC_INTR_HOST:
            core->intr_status = value & G80_PMC_INTR_SOFTWARE;
            g80_probe_update_irq(core);
            break;
        case G80_PMC_INTR_ENABLE_HOST:
            core->intr_enable = value & (G80_PMC_INTR_ENABLE_HW |
                                         G80_PMC_INTR_ENABLE_SW);
            g80_probe_update_irq(core);
            break;
        case G80_PMC_ENABLE:
            /* Engine side effects are intentionally outside this probe. */
            core->enable = value;
            break;
        default:
            *known = false;
            break;
        }
        break;
    case G80_PROBE_REGION_BAR1:
        g80_probe_aperture_write(core->bar1, offset, value, size);
        break;
    case G80_PROBE_REGION_BAR3:
        g80_probe_aperture_write(core->bar3, offset, value, size);
        break;
    case G80_PROBE_REGION_BAR5:
        g80_probe_bar5_write(core, offset, value, size, known);
        break;
    default:
        g_assert_not_reached();
    }

    if (!*known && count_unknown) {
        core->unknown_writes++;
    }
}

void g80_probe_core_write(G80ProbeCore *core, G80ProbeRegion region,
                          hwaddr offset, uint64_t value, unsigned size,
                          bool *known)
{
    g80_probe_core_write_internal(core, region, offset, value, size, known,
                                  true);
}
