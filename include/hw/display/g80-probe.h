/*
 * NVIDIA G80 probe core
 *
 * Copyright (c) 2026 Retro Hardware Lab contributors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#ifndef HW_DISPLAY_G80_PROBE_H
#define HW_DISPLAY_G80_PROBE_H

#include "exec/hwaddr.h"

#define G80_PROBE_BAR0_SIZE       (16 * 1024 * 1024)
#define G80_PROBE_BAR1_SIZE       (256 * 1024 * 1024)
#define G80_PROBE_BAR3_SIZE       (32 * 1024 * 1024)
#define G80_PROBE_BAR5_SIZE       0x80

typedef enum G80ProbeRegion {
    G80_PROBE_REGION_BAR0 = 0,
    G80_PROBE_REGION_BAR1 = 1,
    G80_PROBE_REGION_BAR3 = 3,
    G80_PROBE_REGION_BAR5 = 5,
} G80ProbeRegion;

typedef void G80ProbeIrqChanged(void *opaque, bool level);

typedef struct G80ProbeCore {
    uint32_t boot0;
    uint32_t enable_reset;

    uint32_t intr_status;
    uint32_t intr_enable;
    uint32_t enable;
    bool irq_level;

    bool io_master_enable;
    bool io_data_enable;
    uint32_t io_address[3];
    uint32_t io_data[3];

    GHashTable *bar1;
    GHashTable *bar3;

    uint64_t unknown_reads;
    uint64_t unknown_writes;

    G80ProbeIrqChanged *irq_changed;
    void *irq_opaque;
} G80ProbeCore;

void g80_probe_core_init(G80ProbeCore *core, uint32_t boot0,
                         uint32_t enable_reset,
                         G80ProbeIrqChanged *irq_changed, void *irq_opaque);
void g80_probe_core_reset(G80ProbeCore *core);
void g80_probe_core_cleanup(G80ProbeCore *core);

uint64_t g80_probe_core_read(G80ProbeCore *core, G80ProbeRegion region,
                             hwaddr offset, unsigned size, bool *known);
void g80_probe_core_write(G80ProbeCore *core, G80ProbeRegion region,
                          hwaddr offset, uint64_t value, unsigned size,
                          bool *known);

#endif
