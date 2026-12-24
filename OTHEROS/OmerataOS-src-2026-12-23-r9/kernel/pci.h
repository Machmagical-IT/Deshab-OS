#ifndef PCI_H
#define PCI_H
#include "kstd.h"
#include "appapi.h"

uint32_t pci_cfg_read32(uint8_t bus, uint8_t slot, uint8_t func, uint8_t off);
void     pci_cfg_write32(uint8_t bus, uint8_t slot, uint8_t func, uint8_t off, uint32_t v);
int      pci_device_count(void);
int      pci_device_info(int index, os_pciinfo_t *out);
int      pci_find(uint16_t vendor, uint16_t device, uint8_t *bus, uint8_t *slot, uint8_t *func);

#endif
