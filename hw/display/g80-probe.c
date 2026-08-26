/*
 * NVIDIA GeForce 8800 GTX (G80) PCIe probe device
 *
 * This device is an instrumentation scaffold for driver-init research. It is
 * not a renderer and it does not claim complete G80 hardware behavior.
 *
 * Copyright (c) 2026 Retro Hardware Lab contributors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "qemu/module.h"
#include "hw/display/g80-probe.h"
#include "hw/pci/msi.h"
#include "hw/pci/pci.h"
#include "hw/pci/pci_bus.h"
#include "hw/pci/pcie.h"
#include "hw/core/qdev-properties.h"
#include "migration/vmstate.h"
#include "qapi/error.h"
#include "qom/object.h"
#include "trace.h"

#define TYPE_G80_PROBE "g80-probe"
OBJECT_DECLARE_SIMPLE_TYPE(G80ProbeState, G80_PROBE)

#define G80_VENDOR_ID              0x10de
#define G80_DEVICE_ID_8800_GTX     0x0191
#define G80_REVISION_A2            0xa2

#define G80_PM_CAP_OFFSET          0x60
#define G80_MSI_CAP_OFFSET         0x68
#define G80_PCIE_CAP_OFFSET        0x78

typedef struct G80ProbeBar {
    MemoryRegion memory;
    G80ProbeRegion region;
    G80ProbeState *owner;
} G80ProbeBar;

struct G80ProbeState {
    PCIDevice parent_obj;

    G80ProbeBar bar0;
    G80ProbeBar bar1;
    G80ProbeBar bar3;
    G80ProbeBar bar5;
    G80ProbeCore core;

    uint16_t subsystem_vendor_id;
    uint16_t subsystem_id;
    uint32_t probe_boot0;
    uint32_t probe_enable_reset;

    bool core_initialized;
    bool pm_initialized;
    bool msi_initialized;
    bool pcie_initialized;
};

static void g80_probe_set_irq(void *opaque, bool level)
{
    G80ProbeState *s = opaque;
    PCIDevice *pdev = PCI_DEVICE(s);
    bool use_msi = msi_enabled(pdev);

    trace_g80_probe_irq(level, use_msi);
    if (level && use_msi) {
        msi_notify(pdev, 0);
    } else {
        pci_set_irq(pdev, level);
    }
}

static uint64_t g80_probe_bar_read(void *opaque, hwaddr offset, unsigned size)
{
    G80ProbeBar *bar = opaque;
    G80ProbeCore *core = &bar->owner->core;
    bool known;
    uint64_t value;

    value = g80_probe_core_read(core, bar->region, offset, size, &known);
    if (bar->region == G80_PROBE_REGION_BAR1 ||
        bar->region == G80_PROBE_REGION_BAR3) {
        trace_g80_probe_aperture(bar->region, offset, size, false);
    } else {
        trace_g80_probe_register_read(bar->region, offset, size, value, known);
    }
    return value;
}

static void g80_probe_bar_write(void *opaque, hwaddr offset, uint64_t value,
                                unsigned size)
{
    G80ProbeBar *bar = opaque;
    G80ProbeCore *core = &bar->owner->core;
    bool known;

    g80_probe_core_write(core, bar->region, offset, value, size, &known);
    if (bar->region == G80_PROBE_REGION_BAR1 ||
        bar->region == G80_PROBE_REGION_BAR3) {
        trace_g80_probe_aperture(bar->region, offset, size, true);
    } else {
        trace_g80_probe_register_write(bar->region, offset, size, value, known);
    }
}

static const MemoryRegionOps g80_probe_bar_ops = {
    .read = g80_probe_bar_read,
    .write = g80_probe_bar_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = {
        .min_access_size = 1,
        .max_access_size = 8,
        .unaligned = true,
    },
    .impl = {
        .min_access_size = 1,
        .max_access_size = 8,
        .unaligned = true,
    },
};

static void g80_probe_init_bar(G80ProbeState *s, G80ProbeBar *bar,
                               G80ProbeRegion region, const char *name,
                               uint64_t size, int number, uint8_t type)
{
    bar->owner = s;
    bar->region = region;
    memory_region_init_io(&bar->memory, OBJECT(s), &g80_probe_bar_ops, bar,
                          name, size);
    pci_register_bar(PCI_DEVICE(s), number, type, &bar->memory);
}

static void g80_probe_write_config(PCIDevice *pdev, uint32_t address,
                                   uint32_t value, int length)
{
    G80ProbeState *s = G80_PROBE(pdev);
    bool old_msi = msi_enabled(pdev);
    bool new_msi;

    pci_default_write_config(pdev, address, value, length);

    new_msi = msi_enabled(pdev);
    if (!s->core_initialized || old_msi == new_msi) {
        return;
    }

    if (new_msi) {
        pci_set_irq(pdev, 0);
        if (s->core.irq_level) {
            trace_g80_probe_irq(true, true);
            msi_notify(pdev, 0);
        }
    } else {
        pci_set_irq(pdev, s->core.irq_level);
    }
}

static void g80_probe_realize(PCIDevice *pdev, Error **errp)
{
    G80ProbeState *s = G80_PROBE(pdev);
    int ret;

    if (!pci_bus_is_express(pci_get_bus(pdev))) {
        error_setg(errp, TYPE_G80_PROBE " requires a PCI Express bus");
        return;
    }
    if (s->subsystem_vendor_id == UINT16_MAX ||
        s->subsystem_id == UINT16_MAX) {
        error_setg(errp, "subsystem-vendor-id and subsystem-id must both be "
                   "set from the selected physical board profile");
        return;
    }

    pci_set_word(pdev->config + PCI_SUBSYSTEM_VENDOR_ID,
                 s->subsystem_vendor_id);
    pci_set_word(pdev->config + PCI_SUBSYSTEM_ID, s->subsystem_id);
    pci_config_set_interrupt_pin(pdev->config, 1);

    ret = pci_pm_init(pdev, G80_PM_CAP_OFFSET, errp);
    if (ret < 0) {
        return;
    }
    s->pm_initialized = true;
    pci_set_word(pdev->config + G80_PM_CAP_OFFSET + PCI_PM_PMC,
                 PCI_PM_CAP_VER_1_1);
    /* Advertise D0 and D3hot. D1 and D2 remain unsupported. */
    pci_set_word(pdev->wmask + G80_PM_CAP_OFFSET + PCI_PM_CTRL,
                 PCI_PM_CTRL_STATE_MASK);

    ret = msi_init(pdev, G80_MSI_CAP_OFFSET, 1, true, false, errp);
    if (ret < 0) {
        goto fail;
    }
    s->msi_initialized = true;

    ret = pcie_endpoint_cap_v1_init(pdev, G80_PCIE_CAP_OFFSET);
    if (ret < 0) {
        error_setg(errp, "failed to create the G80 PCIe capability");
        goto fail;
    }
    s->pcie_initialized = true;
    pcie_cap_fill_link_ep_usp(pdev, QEMU_PCI_EXP_LNK_X16,
                              QEMU_PCI_EXP_LNK_2_5GT, false);

    g80_probe_init_bar(s, &s->bar0, G80_PROBE_REGION_BAR0,
                       "g80-probe-bar0", G80_PROBE_BAR0_SIZE, 0,
                       PCI_BASE_ADDRESS_SPACE_MEMORY);
    g80_probe_init_bar(s, &s->bar1, G80_PROBE_REGION_BAR1,
                       "g80-probe-bar1", G80_PROBE_BAR1_SIZE, 1,
                       PCI_BASE_ADDRESS_SPACE_MEMORY |
                       PCI_BASE_ADDRESS_MEM_TYPE_64 |
                       PCI_BASE_ADDRESS_MEM_PREFETCH);
    g80_probe_init_bar(s, &s->bar3, G80_PROBE_REGION_BAR3,
                       "g80-probe-bar3", G80_PROBE_BAR3_SIZE, 3,
                       PCI_BASE_ADDRESS_SPACE_MEMORY |
                       PCI_BASE_ADDRESS_MEM_TYPE_64);
    g80_probe_init_bar(s, &s->bar5, G80_PROBE_REGION_BAR5,
                       "g80-probe-bar5", G80_PROBE_BAR5_SIZE, 5,
                       PCI_BASE_ADDRESS_SPACE_IO);

    g80_probe_core_init(&s->core, s->probe_boot0, s->probe_enable_reset,
                        g80_probe_set_irq, s);
    s->core_initialized = true;
    return;

fail:
    if (s->pcie_initialized) {
        pcie_cap_v1_exit(pdev);
        s->pcie_initialized = false;
    }
    if (s->msi_initialized) {
        msi_uninit(pdev);
        s->msi_initialized = false;
    }
    if (s->pm_initialized) {
        pci_del_capability(pdev, PCI_CAP_ID_PM, PCI_PM_SIZEOF);
        pdev->cap_present &= ~QEMU_PCI_CAP_PM;
        s->pm_initialized = false;
    }
}

static void g80_probe_exit(PCIDevice *pdev)
{
    G80ProbeState *s = G80_PROBE(pdev);

    if (s->core_initialized) {
        trace_g80_probe_unknown_summary(s->core.unknown_reads,
                                        s->core.unknown_writes);
        g80_probe_core_cleanup(&s->core);
        s->core_initialized = false;
    }
    if (s->pcie_initialized) {
        pcie_cap_v1_exit(pdev);
        s->pcie_initialized = false;
    }
    if (s->msi_initialized) {
        msi_uninit(pdev);
        s->msi_initialized = false;
    }
}

static void g80_probe_reset_hold(Object *obj, ResetType type)
{
    G80ProbeState *s = G80_PROBE(obj);

    if (s->core_initialized) {
        g80_probe_core_reset(&s->core);
    }
    pci_set_irq(PCI_DEVICE(s), 0);
}

static const Property g80_probe_properties[] = {
    DEFINE_PROP_UINT16("subsystem-vendor-id", G80ProbeState,
                       subsystem_vendor_id, UINT16_MAX),
    DEFINE_PROP_UINT16("subsystem-id", G80ProbeState, subsystem_id,
                       UINT16_MAX),
    DEFINE_PROP_UINT32("probe-boot0", G80ProbeState, probe_boot0, 0),
    DEFINE_PROP_UINT32("probe-enable-reset", G80ProbeState,
                       probe_enable_reset, 0),
};

static const VMStateDescription g80_probe_vmstate = {
    .name = TYPE_G80_PROBE,
    .unmigratable = 1,
};

static void g80_probe_class_init(ObjectClass *klass, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(klass);
    PCIDeviceClass *pc = PCI_DEVICE_CLASS(klass);
    ResettableClass *rc = RESETTABLE_CLASS(klass);

    pc->realize = g80_probe_realize;
    pc->exit = g80_probe_exit;
    pc->config_write = g80_probe_write_config;
    pc->vendor_id = G80_VENDOR_ID;
    pc->device_id = G80_DEVICE_ID_8800_GTX;
    pc->revision = G80_REVISION_A2;
    pc->class_id = PCI_CLASS_DISPLAY_VGA;

    dc->desc = "NVIDIA GeForce 8800 GTX (G80) probe";
    device_class_set_props(dc, g80_probe_properties);
    dc->vmsd = &g80_probe_vmstate;
    dc->hotpluggable = false;
    set_bit(DEVICE_CATEGORY_DISPLAY, dc->categories);
    rc->phases.hold = g80_probe_reset_hold;

    /*
     * No VBIOS is bundled. PCIDevice's standard romfile, romsize, and rombar
     * properties remain available for a user-supplied, legally obtained ROM.
     */
}

static const TypeInfo g80_probe_info = {
    .name = TYPE_G80_PROBE,
    .parent = TYPE_PCI_DEVICE,
    .instance_size = sizeof(G80ProbeState),
    .class_init = g80_probe_class_init,
    .interfaces = (const InterfaceInfo[]) {
        { INTERFACE_PCIE_DEVICE },
        { },
    },
};

static void g80_probe_register_types(void)
{
    type_register_static(&g80_probe_info);
}

type_init(g80_probe_register_types)
