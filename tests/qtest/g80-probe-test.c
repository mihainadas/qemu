/*
 * QTest for the NVIDIA G80 probe device
 *
 * Copyright (c) 2026 Retro Hardware Lab contributors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "qemu/units.h"
#include "hw/pci/pci.h"
#include "hw/pci/pcie.h"
#include "hw/pci/pci_regs.h"
#include "libqos/libqos-pc.h"
#include "libqos/pci.h"
#include "libqtest.h"

#define G80_VENDOR_ID              0x10de
#define G80_DEVICE_ID              0x0191
#define G80_REVISION               0xa2
#define G80_SUBSYSTEM_VENDOR_ID    0x1043
#define G80_SUBSYSTEM_ID           0x8233
#define G80_BOOT0                  0x050100a2
#define G80_ENABLE_RESET           0x00101131

#define G80_BAR0_SIZE              (16 * MiB)
#define G80_BAR1_SIZE              (256 * MiB)
#define G80_BAR3_SIZE              (32 * MiB)
#define G80_BAR5_SIZE              0x80

#define G80_PMC_BOOT0              0x000000
#define G80_PMC_INTR_HOST          0x000100
#define G80_PMC_INTR_ENABLE_HOST   0x000140
#define G80_PMC_INTR_LINE_HOST     0x000160
#define G80_PMC_ENABLE             0x000200

#define G80_BAR5_MASTER            0x00
#define G80_BAR5_ENABLE            0x04
#define G80_BAR5_BAR0_ADDRESS      0x08
#define G80_BAR5_BAR0_DATA         0x0c
#define G80_BAR5_BAR1_ADDRESS      0x10
#define G80_BAR5_BAR1_DATA         0x14
#define G80_BAR5_BAR3_ADDRESS      0x18
#define G80_BAR5_BAR3_DATA         0x1c

/* Root-port slot 1 INTA maps through Q35 PIRQF to IOAPIC GSI 21. */
#define G80_TEST_IOAPIC_GSI        21
#define G80_TEST_MSI_SINK          0x00100000
#define G80_TEST_MSI_DATA          0x8050

typedef struct G80TestState {
    QOSState *qs;
    QPCIDevice *root_port;
    QPCIDevice *g80;
    QPCIBar bar0;
    QPCIBar bar1;
    QPCIBar bar3;
    QPCIBar bar5;
} G80TestState;

static void g80_test_bridge_windows(G80TestState *s)
{
    uint64_t memory_base = MIN(s->bar0.addr, s->bar3.addr);
    uint64_t memory_limit = MAX(s->bar0.addr + G80_BAR0_SIZE,
                                s->bar3.addr + G80_BAR3_SIZE) - 1;
    uint64_t prefetch_limit = s->bar1.addr + G80_BAR1_SIZE - 1;

    qpci_config_writew(s->root_port, PCI_MEMORY_BASE,
                       (memory_base >> 16) & 0xfff0);
    qpci_config_writew(s->root_port, PCI_MEMORY_LIMIT,
                       (memory_limit >> 16) & 0xfff0);
    qpci_config_writew(s->root_port, PCI_PREF_MEMORY_BASE,
                       (s->bar1.addr >> 16) & 0xfff0);
    qpci_config_writew(s->root_port, PCI_PREF_MEMORY_LIMIT,
                       (prefetch_limit >> 16) & 0xfff0);
    qpci_config_writel(s->root_port, PCI_PREF_BASE_UPPER32,
                       s->bar1.addr >> 32);
    qpci_config_writel(s->root_port, PCI_PREF_LIMIT_UPPER32,
                       prefetch_limit >> 32);
    qpci_config_writeb(s->root_port, PCI_IO_BASE,
                       (s->bar5.addr >> 8) & 0xf0);
    qpci_config_writeb(s->root_port, PCI_IO_LIMIT,
                       ((s->bar5.addr + G80_BAR5_SIZE - 1) >> 8) & 0xf0);
    qpci_device_enable(s->root_port);
}

static void g80_test_restore_bars(G80TestState *s)
{
    qpci_config_writel(s->g80, PCI_BASE_ADDRESS_0, s->bar0.addr);
    qpci_config_writel(s->g80, PCI_BASE_ADDRESS_1, s->bar1.addr);
    qpci_config_writel(s->g80, PCI_BASE_ADDRESS_2, s->bar1.addr >> 32);
    qpci_config_writel(s->g80, PCI_BASE_ADDRESS_3, s->bar3.addr);
    qpci_config_writel(s->g80, PCI_BASE_ADDRESS_4, s->bar3.addr >> 32);
    qpci_config_writel(s->g80, PCI_BASE_ADDRESS_5,
                       s->bar5.addr | PCI_BASE_ADDRESS_SPACE_IO);
    g80_test_bridge_windows(s);
    qpci_device_enable(s->g80);
}

static void g80_test_setup(G80TestState *s)
{
    uint64_t size;

    s->qs = qtest_pc_boot(
        "-machine q35 -nodefaults "
        "-device pcie-root-port,id=rp1,bus=pcie.0,addr=1,chassis=1,"
        "x-speed=2_5,x-width=16 "
        "-device g80-probe,bus=rp1,subsystem-vendor-id=0x1043,"
        "subsystem-id=0x8233,probe-boot0=0x050100a2,"
        "probe-enable-reset=0x00101131");

    g_assert_cmpint(qpci_secondary_buses_init(s->qs->pcibus), ==, 1);
    s->root_port = qpci_device_find(s->qs->pcibus, QPCI_DEVFN(1, 0));
    s->g80 = qpci_device_find(s->qs->pcibus, QPCI_DEVFN(32, 0));
    g_assert_nonnull(s->root_port);
    g_assert_nonnull(s->g80);

    /* Map the largest BAR first so the 32-bit qtest aperture is sufficient. */
    s->bar1 = qpci_iomap(s->g80, 1, &size);
    g_assert_cmpuint(size, ==, G80_BAR1_SIZE);
    s->bar3 = qpci_iomap(s->g80, 3, &size);
    g_assert_cmpuint(size, ==, G80_BAR3_SIZE);
    s->bar0 = qpci_iomap(s->g80, 0, &size);
    g_assert_cmpuint(size, ==, G80_BAR0_SIZE);
    s->bar5 = qpci_iomap(s->g80, 5, &size);
    g_assert_cmpuint(size, ==, G80_BAR5_SIZE);

    g80_test_bridge_windows(s);
    qpci_device_enable(s->g80);
}

static void g80_test_cleanup(G80TestState *s)
{
    g_free(s->g80);
    g_free(s->root_port);
    qtest_shutdown(s->qs);
}

static void g80_test_direct_root_realize(void)
{
    QTestState *qts;

    qts = qtest_init(
        "-machine q35 -nodefaults "
        "-device g80-probe,bus=pcie.0,addr=4,"
        "subsystem-vendor-id=0x1043,subsystem-id=0x8233");
    qtest_quit(qts);
}

static void g80_test_identity_and_bars(void)
{
    G80TestState s = { };
    uint8_t pm, msi, pcie;
    uint16_t flags;
    uint32_t bar, link;

    g80_test_setup(&s);

    g_assert_cmphex(qpci_config_readw(s.g80, PCI_VENDOR_ID), ==,
                    G80_VENDOR_ID);
    g_assert_cmphex(qpci_config_readw(s.g80, PCI_DEVICE_ID), ==,
                    G80_DEVICE_ID);
    g_assert_cmphex(qpci_config_readb(s.g80, PCI_REVISION_ID), ==,
                    G80_REVISION);
    g_assert_cmphex(qpci_config_readw(s.g80, PCI_CLASS_DEVICE), ==,
                    PCI_CLASS_DISPLAY_VGA);
    g_assert_cmphex(qpci_config_readw(s.g80, PCI_SUBSYSTEM_VENDOR_ID), ==,
                    G80_SUBSYSTEM_VENDOR_ID);
    g_assert_cmphex(qpci_config_readw(s.g80, PCI_SUBSYSTEM_ID), ==,
                    G80_SUBSYSTEM_ID);
    g_assert_cmphex(qpci_config_readb(s.g80, PCI_INTERRUPT_PIN), ==, 1);

    pm = qpci_find_capability(s.g80, PCI_CAP_ID_PM, 0);
    msi = qpci_find_capability(s.g80, PCI_CAP_ID_MSI, 0);
    pcie = qpci_find_capability(s.g80, PCI_CAP_ID_EXP, 0);
    g_assert_cmphex(pm, ==, 0x60);
    g_assert_cmphex(msi, ==, 0x68);
    g_assert_cmphex(pcie, ==, 0x78);
    g_assert_cmphex(qpci_config_readw(s.g80, pm + PCI_PM_PMC) &
                    PCI_PM_CAP_VER_MASK, ==, PCI_PM_CAP_VER_1_1);
    g_assert_cmphex(qpci_io_readl(s.g80, s.bar0, G80_PMC_BOOT0), ==,
                    G80_BOOT0);
    qpci_config_writew(s.g80, pm + PCI_PM_CTRL, 3);
    g_assert_cmphex(qpci_config_readw(s.g80, pm + PCI_PM_CTRL) &
                    PCI_PM_CTRL_STATE_MASK, ==, 3);
    /* The qtest memory transport returns zero for an unmapped MMIO read. */
    g_assert_cmphex(qpci_io_readl(s.g80, s.bar0, G80_PMC_BOOT0), ==,
                    0);
    qpci_config_writew(s.g80, pm + PCI_PM_CTRL, 0);
    g_assert_cmphex(qpci_config_readw(s.g80, pm + PCI_PM_CTRL) &
                    PCI_PM_CTRL_STATE_MASK, ==, 0);
    g_assert_cmphex(qpci_io_readl(s.g80, s.bar0, G80_PMC_BOOT0), ==,
                    G80_BOOT0);

    flags = qpci_config_readw(s.g80, msi + PCI_MSI_FLAGS);
    g_assert_true(flags & PCI_MSI_FLAGS_64BIT);
    g_assert_false(flags & PCI_MSI_FLAGS_MASKBIT);
    g_assert_cmphex(flags & PCI_MSI_FLAGS_QMASK, ==, 0);

    flags = qpci_config_readw(s.g80, pcie + PCI_EXP_FLAGS);
    g_assert_cmphex(flags & PCI_EXP_FLAGS_VERS, ==, PCI_EXP_FLAGS_VER1);
    g_assert_cmphex(flags & PCI_EXP_FLAGS_TYPE, ==,
                    PCI_EXP_TYPE_ENDPOINT << 4);
    link = qpci_config_readl(s.g80, pcie + PCI_EXP_LNKCAP);
    g_assert_cmphex(link & PCI_EXP_LNKCAP_SLS, ==,
                    QEMU_PCI_EXP_LNK_2_5GT);
    g_assert_cmphex(link & PCI_EXP_LNKCAP_MLW, ==,
                    QEMU_PCI_EXP_LNK_X16 << PCI_EXP_LNKSTA_NLW_SHIFT);

    bar = qpci_config_readl(s.g80, PCI_BASE_ADDRESS_0);
    g_assert_cmphex(bar & (PCI_BASE_ADDRESS_MEM_TYPE_MASK |
                          PCI_BASE_ADDRESS_MEM_PREFETCH |
                          PCI_BASE_ADDRESS_SPACE_IO), ==, 0);
    bar = qpci_config_readl(s.g80, PCI_BASE_ADDRESS_1);
    g_assert_cmphex(bar & (PCI_BASE_ADDRESS_MEM_TYPE_MASK |
                          PCI_BASE_ADDRESS_MEM_PREFETCH), ==,
                    PCI_BASE_ADDRESS_MEM_TYPE_64 |
                    PCI_BASE_ADDRESS_MEM_PREFETCH);
    g_assert_cmphex(qpci_config_readl(s.g80, PCI_BASE_ADDRESS_2), ==,
                    s.bar1.addr >> 32);
    bar = qpci_config_readl(s.g80, PCI_BASE_ADDRESS_3);
    g_assert_cmphex(bar & (PCI_BASE_ADDRESS_MEM_TYPE_MASK |
                          PCI_BASE_ADDRESS_MEM_PREFETCH), ==,
                    PCI_BASE_ADDRESS_MEM_TYPE_64);
    g_assert_cmphex(qpci_config_readl(s.g80, PCI_BASE_ADDRESS_4), ==,
                    s.bar3.addr >> 32);
    bar = qpci_config_readl(s.g80, PCI_BASE_ADDRESS_5);
    g_assert_cmphex(bar & PCI_BASE_ADDRESS_SPACE_IO, ==,
                    PCI_BASE_ADDRESS_SPACE_IO);

    g80_test_cleanup(&s);
}

static void g80_test_probe_registers(void)
{
    G80TestState s = { };

    g80_test_setup(&s);

    g_assert_cmphex(qpci_io_readl(s.g80, s.bar0, G80_PMC_BOOT0), ==,
                    G80_BOOT0);
    g_assert_cmphex(qpci_io_readl(s.g80, s.bar0, G80_PMC_ENABLE), ==,
                    G80_ENABLE_RESET);
    qpci_io_writel(s.g80, s.bar0, G80_PMC_ENABLE, 0x12345678);
    g_assert_cmphex(qpci_io_readl(s.g80, s.bar0, G80_PMC_ENABLE), ==,
                    0x12345678);

    g_assert_cmphex(qpci_io_readl(s.g80, s.bar5, G80_BAR5_MASTER), ==,
                    0x2469fdb9);
    g_assert_cmphex(qpci_io_readl(s.g80, s.bar5, G80_BAR5_ENABLE), ==,
                    UINT32_MAX);
    qpci_io_writel(s.g80, s.bar5, G80_BAR5_MASTER, 1);
    qpci_io_writel(s.g80, s.bar5, G80_BAR5_ENABLE, 1);
    qpci_io_writel(s.g80, s.bar5, G80_BAR5_BAR0_ADDRESS, G80_PMC_BOOT0);
    g_assert_cmphex(qpci_io_readl(s.g80, s.bar5, G80_BAR5_BAR0_DATA), ==,
                    G80_BOOT0);

    qpci_io_writel(s.g80, s.bar1, 0x100, 0xa5a55a5a);
    g_assert_cmphex(qpci_io_readl(s.g80, s.bar1, 0x100), ==, 0xa5a55a5a);

    qpci_io_writel(s.g80, s.bar3, 0x00800100, 0x11223344);
    qpci_io_writel(s.g80, s.bar3, 0x01800100, 0xaabbccdd);
    qpci_io_writel(s.g80, s.bar5, G80_BAR5_BAR3_ADDRESS, 0x01800100);
    g_assert_cmphex(qpci_io_readl(s.g80, s.bar5, G80_BAR5_BAR3_ADDRESS), ==,
                    0x00800100);
    g_assert_cmphex(qpci_io_readl(s.g80, s.bar5, G80_BAR5_BAR3_DATA), ==,
                    0x11223344);

    qpci_io_writel(s.g80, s.bar5, G80_BAR5_BAR1_ADDRESS, 0xfffffffc);
    qpci_io_writel(s.g80, s.bar5, G80_BAR5_BAR1_DATA, 0xdeadbeef);
    g_assert_cmphex(qpci_io_readl(s.g80, s.bar5, G80_BAR5_BAR1_DATA), ==, 0);

    qtest_system_reset(s.qs->qts);
    g_assert_cmpint(qpci_secondary_buses_init(s.qs->pcibus), ==, 1);
    g80_test_restore_bars(&s);
    g_assert_cmphex(qpci_io_readl(s.g80, s.bar1, 0x100), ==, 0xa5a55a5a);
    g_assert_cmphex(qpci_io_readl(s.g80, s.bar3, 0x00800100), ==,
                    0x11223344);
    g_assert_cmphex(qpci_io_readl(s.g80, s.bar3, 0x01800100), ==,
                    0xaabbccdd);
    qpci_io_writel(s.g80, s.bar5, G80_BAR5_MASTER, 1);
    qpci_io_writel(s.g80, s.bar5, G80_BAR5_ENABLE, 1);
    qpci_io_writel(s.g80, s.bar5, G80_BAR5_BAR0_ADDRESS, G80_PMC_ENABLE);
    g_assert_cmphex(qpci_io_readl(s.g80, s.bar5, G80_BAR5_BAR0_DATA), ==,
                    G80_ENABLE_RESET);

    g80_test_cleanup(&s);
}

static void g80_test_irq_transitions(void)
{
    G80TestState s = { };
    uint8_t msi;
    uint16_t flags;

    g80_test_setup(&s);
    msi = qpci_find_capability(s.g80, PCI_CAP_ID_MSI, 0);
    flags = qpci_config_readw(s.g80, msi + PCI_MSI_FLAGS);

    qpci_io_writel(s.g80, s.bar0, G80_PMC_INTR_HOST, 0x80000000);
    g_assert_cmphex(qpci_io_readl(s.g80, s.bar0, G80_PMC_INTR_HOST), ==,
                    0x80000000);
    g_assert_cmphex(qpci_io_readl(s.g80, s.bar0, G80_PMC_INTR_LINE_HOST),
                    ==, 1);
    g_assert_false(qpci_config_readw(s.g80, PCI_STATUS) &
                   PCI_STATUS_INTERRUPT);
    g_assert_false(qtest_get_irq(s.qs->qts, G80_TEST_IOAPIC_GSI));

    qpci_io_writel(s.g80, s.bar0, G80_PMC_INTR_ENABLE_HOST, 2);
    g_assert_cmphex(qpci_io_readl(s.g80, s.bar0, G80_PMC_INTR_LINE_HOST),
                    ==, 0);
    g_assert_true(qpci_config_readw(s.g80, PCI_STATUS) &
                  PCI_STATUS_INTERRUPT);
    g_assert_true(qtest_get_irq(s.qs->qts, G80_TEST_IOAPIC_GSI));

    qpci_io_writel(s.g80, s.bar0, G80_PMC_INTR_HOST, 0);
    g_assert_false(qpci_config_readw(s.g80, PCI_STATUS) &
                   PCI_STATUS_INTERRUPT);
    g_assert_false(qtest_get_irq(s.qs->qts, G80_TEST_IOAPIC_GSI));
    qpci_io_writel(s.g80, s.bar0, G80_PMC_INTR_HOST, 0x80000000);
    g_assert_true(qtest_get_irq(s.qs->qts, G80_TEST_IOAPIC_GSI));

    qtest_writel(s.qs->qts, G80_TEST_MSI_SINK, 0);
    qpci_config_writel(s.g80, msi + PCI_MSI_ADDRESS_LO,
                       G80_TEST_MSI_SINK);
    qpci_config_writel(s.g80, msi + PCI_MSI_ADDRESS_HI, 0);
    qpci_config_writew(s.g80, msi + PCI_MSI_DATA_64, G80_TEST_MSI_DATA);

    qpci_config_writew(s.g80, msi + PCI_MSI_FLAGS,
                       flags | PCI_MSI_FLAGS_ENABLE);
    g_assert_true(qpci_config_readw(s.g80, msi + PCI_MSI_FLAGS) &
                  PCI_MSI_FLAGS_ENABLE);
    g_assert_false(qpci_config_readw(s.g80, PCI_STATUS) &
                   PCI_STATUS_INTERRUPT);
    g_assert_false(qtest_get_irq(s.qs->qts, G80_TEST_IOAPIC_GSI));
    g_assert_cmphex(qtest_readl(s.qs->qts, G80_TEST_MSI_SINK), ==,
                    G80_TEST_MSI_DATA);
    g_assert_cmphex(qpci_io_readl(s.g80, s.bar0, G80_PMC_INTR_HOST), ==,
                    0x80000000);

    qpci_config_writew(s.g80, msi + PCI_MSI_FLAGS, flags);
    g_assert_false(qpci_config_readw(s.g80, msi + PCI_MSI_FLAGS) &
                   PCI_MSI_FLAGS_ENABLE);
    g_assert_true(qpci_config_readw(s.g80, PCI_STATUS) &
                  PCI_STATUS_INTERRUPT);
    g_assert_true(qtest_get_irq(s.qs->qts, G80_TEST_IOAPIC_GSI));

    qtest_system_reset(s.qs->qts);
    g_assert_cmpint(qpci_secondary_buses_init(s.qs->pcibus), ==, 1);
    g80_test_restore_bars(&s);
    g_assert_cmphex(qpci_io_readl(s.g80, s.bar0, G80_PMC_INTR_HOST), ==, 0);
    g_assert_cmphex(qpci_io_readl(s.g80, s.bar0, G80_PMC_INTR_ENABLE_HOST),
                    ==, 0);
    g_assert_cmphex(qpci_io_readl(s.g80, s.bar0, G80_PMC_INTR_LINE_HOST),
                    ==, 1);
    g_assert_false(qpci_config_readw(s.g80, PCI_STATUS) &
                   PCI_STATUS_INTERRUPT);
    g_assert_false(qtest_get_irq(s.qs->qts, G80_TEST_IOAPIC_GSI));
    g_assert_false(qpci_config_readw(s.g80, msi + PCI_MSI_FLAGS) &
                   PCI_MSI_FLAGS_ENABLE);

    g80_test_cleanup(&s);
}

int main(int argc, char **argv)
{
    g_test_init(&argc, &argv, NULL);
    qtest_add_func("/g80-probe/direct-root-realize",
                   g80_test_direct_root_realize);
    qtest_add_func("/g80-probe/identity-and-bars",
                   g80_test_identity_and_bars);
    qtest_add_func("/g80-probe/registers", g80_test_probe_registers);
    qtest_add_func("/g80-probe/irq-transitions", g80_test_irq_transitions);
    return g_test_run();
}
