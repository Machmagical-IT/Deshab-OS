#ifndef LAYOUT_H
#define LAYOUT_H

/* Physical memory map shared by the 32-bit kernel.
   Keep the boot-time copies in boot/stage2*.asm, boot/uefi*.asm and
   boot/uefi_tramp.asm in sync.  The flat kernel image may grow to 4 MiB. */
#define KERNEL_IMAGE_BASE    0x00100000u
#define KERNEL_IMAGE_END     0x00500000u   /* 4 MiB image window            */
#define KERNEL_BSS_START     0x00500000u
#define KERNEL_BSS_LIMIT     0x00600000u   /* 1 MiB reserved for .bss       */
#define KERNEL_PGDIR_PHYS    0x00600000u
#define KERNEL_PTAB_PHYS     0x00601000u   /* 8 page tables (32 KiB)        */
#define KERNEL_BSP_STACK_TOP 0x00620000u
#define KERNEL_VQ_ARENA      0x00630000u   /* virtio-blk queue + bounce     */
#define KERNEL_VQ_IO         0x00634000u
#define KERNEL_VSCSI_ARENA   0x00640000u   /* virtio-scsi 64 KiB arena      */
#define KERNEL_VSCSI_REQ     0x00643000u
#define KERNEL_VSCSI_RESP    0x00643100u
#define KERNEL_VSCSI_DATA    0x00644000u
#define KERNEL_UEFI_PT       0x00680000u   /* UEFI trampoline page tables   */
#define KERNEL_AP_STACK_TOP  0x00700000u   /* 8 AP slots x 8 KiB downwards */
#define KERNEL_HEAP1_BASE    0x00700000u
#define KERNEL_HEAP1_END     0x01F00000u   /* 24 MiB arena1                 */

#endif