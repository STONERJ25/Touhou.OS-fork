/*
 * PCI bus: enumeration through the legacy 0xCF8/0xCFC mechanism (enough for every device we drive), BAR decoding,
 * capability lookup, MSI and MSI-X, and DMA-safe buffer allocation.
 *
 * Drivers keep their threads. A device with MSI-X or MSI interrupts (SMP phase E, docs/SMP.md): its handler wakes the driver's thread, which
 * waits with a 100 ms safety net (IrqWait, irq.h) instead of sleeping a millisecond at a time. A device without either, and every device
 * with "irq=poll" or "msi=off" on the command line, is polled from a kernel thread as before: PCI INTx would need the firmware's AML routing.
 */
#ifndef K_PCI_H
#define K_PCI_H

#include "types.h"

typedef struct PciBar {
    u64  base;                  /* physical address (memory BARs) or port (I/O BARs); 0 = unimplemented */
    u64  size;
    bool io;
    bool mem64;
    bool prefetch;
    void *virt;                 /* set by pci_map_bar */
} PciBar;

typedef struct PciDev {
    u8  bus, dev, fn;
    u16 vendor, device;
    u8  class_code, subclass, progif, revision;
    u8  header_type;
    u8  irq_line, irq_pin;
    PciBar bar[6];
    void *driver_data;
    const char *driver;         /* name of the driver that claimed the device, or NULL */
    struct PciDev *next;
    /* interrupts (pci_irq_enable): the kind in use, its capability, the vector, the mapped MSI-X table */
    u8  irq_kind;               /* PCI_IRQ_NONE, PCI_IRQ_MSI, PCI_IRQ_MSIX */
    u8  irq_cap;
    int irq_vector;
    volatile u32 *msix_table;
} PciDev;

#define PCI_IRQ_NONE 0
#define PCI_IRQ_MSI  1
#define PCI_IRQ_MSIX 2

#define PCI_CMD_IO        0x1
#define PCI_CMD_MEM       0x2
#define PCI_CMD_MASTER    0x4
#define PCI_CMD_INTX_OFF  0x400

#define PCI_CAP_PM    0x01
#define PCI_CAP_MSI   0x05
#define PCI_CAP_PCIE  0x10
#define PCI_CAP_MSIX  0x11
#define PCI_CAP_VENDOR 0x09     /* virtio capabilities live here */

void    pci_init(void);                             /* enumerate every bus; safe to call once, after the VFS exists */
int     pci_selftest(void);                         /* "selftest": BAR size arithmetic and the D3hot -> D0 wake-up; returns the failures */
size_t  pci_describe(char *buf, size_t cap);        /* text for /proc/pci */
PciDev *pci_first(void);
PciDev *pci_next(PciDev *d);
PciDev *pci_find_class(u8 class_code, u8 subclass, int progif, PciDev *after);   /* progif < 0: any */
PciDev *pci_find_id(u16 vendor, u16 device, PciDev *after);                     /* device 0xFFFF: any */

u32  pci_read32(const PciDev *d, u16 off);
u16  pci_read16(const PciDev *d, u16 off);
u8   pci_read8(const PciDev *d, u16 off);
void pci_write32(const PciDev *d, u16 off, u32 v);
void pci_write16(const PciDev *d, u16 off, u16 v);
void pci_write8(const PciDev *d, u16 off, u8 v);

int   pci_set_d0(PciDev *d);                         /* wakes a function that sleeps in D1-D3hot (10 ms recovery); returns the old state, 0 if awake */
void  pci_enable(PciDev *d, u16 command_bits);       /* wakes the function (pci_set_d0), then ORs PCI_CMD_* bits into the command register; INTx stays off */
bool  pci_display_bar(paddr_t addr, u64 len, paddr_t *base, u64 *size, bool *prefetch);   /* the memory BAR of a display adapter holding [addr, addr+len) */
u8    pci_find_cap(const PciDev *d, u8 cap_id);      /* config-space offset of the capability, or 0 */
void *pci_map_bar(PciDev *d, int bar);               /* uncached mapping of a memory BAR (cached in d->bar[bar].virt) */

/* ---- MSI and MSI-X (SMP phase E) ---- */
/* One interrupt vector for the function, by MSI-X (preferred: maskable per vector) or MSI, to CPU 0, edge triggered; INTx off. fn runs in interrupt
 * context (irq.h). Returns PCI_IRQ_MSIX or PCI_IRQ_MSI, or PCI_IRQ_NONE when the driver must go on polling: no capability, "irq=poll" or "msi=off",
 * no vector left, or "msix=off" (MSI only) / "<driver>.irq=poll" (that driver only: the name without its number, "nvme0" -> "nvme", or up to a
 * colon, "e1000:eth0" -> "e1000"). The name is also the row's name in /proc/interrupts. */
int   pci_irq_enable(PciDev *d, const char *name, void (*fn)(void *ctx), void *ctx);
#define PCI_IRQ_ALLOW_MSI  (1u << PCI_IRQ_MSI)
#define PCI_IRQ_ALLOW_MSIX (1u << PCI_IRQ_MSIX)
int   pci_irq_enable_as(PciDev *d, const char *name, void (*fn)(void *ctx), void *ctx, unsigned allow);   /* the same, with the kinds a driver can use */
void  pci_irq_disable(PciDev *d);                    /* the message off, the vector freed: back to polling */
void  pci_irq_mask(PciDev *d, bool masked);          /* MSI-X: the entry's mask bit; MSI: the per-vector mask when the capability has one */
const char *pci_irq_name(const PciDev *d);           /* "MSI-X", "MSI" or "polled" */

/* ---- DMA ---- */
/* Zeroed, physically contiguous, page-aligned memory reachable through the direct map. *phys receives the bus address
 * (this machine has no IOMMU translation enabled by us, so bus address == physical address). */
void *dma_alloc(size_t size, paddr_t *phys);
void  dma_free(void *virt, size_t size);
/* Physical address of any kernel pointer that lives in the direct map or in the kernel image (never a stack buffer). */
paddr_t virt_to_phys(const void *v);

#endif
