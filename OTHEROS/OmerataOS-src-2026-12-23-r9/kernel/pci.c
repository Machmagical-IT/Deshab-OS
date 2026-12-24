#include "kstd.h"
#include "pci.h"

uint32_t pci_cfg_read32(uint8_t bus, uint8_t slot, uint8_t func, uint8_t off)
{
    uint32_t addr = 0x80000000u | ((uint32_t)bus << 16) |
                    ((uint32_t)slot << 11) | ((uint32_t)func << 8) | (off & 0xFCu);
    outl(0xCF8, addr);
    return inl(0xCFC);
}

void pci_cfg_write32(uint8_t bus, uint8_t slot, uint8_t func, uint8_t off, uint32_t v)
{
    uint32_t addr = 0x80000000u | ((uint32_t)bus << 16) |
                    ((uint32_t)slot << 11) | ((uint32_t)func << 8) | (off & 0xFCu);
    outl(0xCF8, addr);
    outl(0xCFC, v);
}

/* Bus 0 is enough for the QEMU/q35 machines this ABI targets.  A bridge
   behind bus 0 is still reported as a bridge; nested buses are optional. */
static int scan_one(uint8_t slot, uint8_t func, os_pciinfo_t *o)
{
    uint32_t id = pci_cfg_read32(0, slot, func, 0x00);
    uint16_t vendor = (uint16_t)(id & 0xFFFFu);
    if (vendor == 0xFFFFu) return 0;

    uint32_t cls = pci_cfg_read32(0, slot, func, 0x08);
    uint32_t hdr = pci_cfg_read32(0, slot, func, 0x0C);
    uint32_t bar = pci_cfg_read32(0, slot, func, 0x10);
    uint32_t irq = pci_cfg_read32(0, slot, func, 0x3C);

    if (o) {
        memset(o, 0, sizeof(*o));
        o->bus = 0; o->slot = slot; o->func = func;
        o->vendor = vendor;
        o->device = (uint32_t)(id >> 16);
        o->revision = cls & 0xFFu;
        o->prog_if = (cls >> 8) & 0xFFu;
        o->subclass = (cls >> 16) & 0xFFu;
        o->class_code = (cls >> 24) & 0xFFu;
        o->bar0 = bar;
        o->irq = irq & 0xFFu;
    }
    (void)hdr;
    return 1;
}

int pci_device_count(void)
{
    int n = 0;
    for (int slot = 0; slot < 32; slot++) {
        uint32_t id = pci_cfg_read32(0, (uint8_t)slot, 0, 0x00);
        if ((id & 0xFFFFu) == 0xFFFFu) continue;
        n++;
        uint32_t hdr = pci_cfg_read32(0, (uint8_t)slot, 0, 0x0C);
        if (hdr & 0x00800000u) {
            for (int fn = 1; fn < 8; fn++) {
                uint32_t fid = pci_cfg_read32(0, (uint8_t)slot, (uint8_t)fn, 0x00);
                if ((fid & 0xFFFFu) != 0xFFFFu) n++;
            }
        }
    }
    return n;
}

int pci_device_info(int index, os_pciinfo_t *out)
{
    int n = 0;
    if (index < 0 || !out) return -1;
    for (int slot = 0; slot < 32; slot++) {
        uint32_t id = pci_cfg_read32(0, (uint8_t)slot, 0, 0x00);
        if ((id & 0xFFFFu) == 0xFFFFu) continue;
        if (n++ == index) return scan_one((uint8_t)slot, 0, out) ? 0 : -1;
        uint32_t hdr = pci_cfg_read32(0, (uint8_t)slot, 0, 0x0C);
        if (hdr & 0x00800000u) {
            for (int fn = 1; fn < 8; fn++) {
                uint32_t fid = pci_cfg_read32(0, (uint8_t)slot, (uint8_t)fn, 0x00);
                if ((fid & 0xFFFFu) == 0xFFFFu) continue;
                if (n++ == index) return scan_one((uint8_t)slot, (uint8_t)fn, out) ? 0 : -1;
            }
        }
    }
    return -1;
}

int pci_find(uint16_t vendor, uint16_t device, uint8_t *bus, uint8_t *slot, uint8_t *func)
{
    for (int s = 0; s < 32; s++) {
        uint32_t id = pci_cfg_read32(0, (uint8_t)s, 0, 0x00);
        if ((id & 0xFFFFu) != 0xFFFFu && (uint16_t)(id & 0xFFFFu) == vendor &&
            (uint16_t)(id >> 16) == device) {
            if (bus) *bus = 0; if (slot) *slot = (uint8_t)s; if (func) *func = 0;
            return 0;
        }
        uint32_t hdr = pci_cfg_read32(0, (uint8_t)s, 0, 0x0C);
        if (!(hdr & 0x00800000u)) continue;
        for (int f = 1; f < 8; f++) {
            uint32_t fid = pci_cfg_read32(0, (uint8_t)s, (uint8_t)f, 0x00);
            if ((uint16_t)(fid & 0xFFFFu) == vendor && (uint16_t)(fid >> 16) == device) {
                if (bus) *bus = 0; if (slot) *slot = (uint8_t)s; if (func) *func = (uint8_t)f;
                return 0;
            }
        }
    }
    return -1;
}
