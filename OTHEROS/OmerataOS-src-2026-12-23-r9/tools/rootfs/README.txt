OmerataOS 1.0
==============

This text is being read from a real ext4 filesystem by a driver
written from scratch inside the Omerata kernel.

Disk layout
-----------
LBA 0        stage1 bootloader (512-byte MBR)
LBA 1-32     stage2 bootloader (real mode -> protected mode)
LBA 64-831   flat kernel image (C kernel, linked at 0x10000)
LBA 1024     ext4 filesystem (4 KiB blocks, extents, no journal)

Try these commands:
  ls /            list the root directory
  ls /etc         list configuration files
  cat /etc/welcome.txt
  mount           show the ext4 superblock
  df              block usage
  uname           kernel and boot information
