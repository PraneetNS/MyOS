# Drivers and file systems

> **Verified against:** v0.10.0-103-gd0d5244 (d0d5244)

Everything here was written for MyOS and tested in QEMU. **None of it has run on a real computer yet.**

## Hardware

| Kind | Supported | Limits |
|:---|:---|:---|
| Disks | virtio-blk, ATA, SATA (AHCI, also CD drives), NVMe, SD cards (SDHCI), USB sticks | AHCI, NVMe and SD poll instead of using interrupts. No AHCI hot plug, eMMC or USB UAS. ATA sees the first 512 MB. NVMe with 4 KB blocks works for data, not as the root disk. SD is slow, about 3 MB/s in QEMU |
| USB | xHCI, hubs, keyboard, mouse, tablet, storage, hot plug | One level of hubs, no USB 3 hubs, first LUN only |
| Network | virtio-net, Intel e1000 and e1000e (82540EM, 82545EM, 82574L), Realtek RTL8139, AMD PCnet | One card is used at a time. When its cable is pulled, another card takes over |
| Sound | AC97, through `/dev/dsp`; `play file.wav`, `beep` | Playback only. Tested with device 8086:2415 |
| Platform | ACPI power off and reset, virtio-rng, PS/2 keyboard and mouse, framebuffer | No AML methods, so no battery or sleep |

`cat /proc/partitions` lists all disks and partitions (MBR, logical and GPT).

**Root disk:** virtio first, then ATA, then a FAT volume with the label `MYOS` on any other disk, then a whole disk with FAT. `root=/dev/nvme0n1` on the kernel command line decides it by hand.

## File systems

| Type | Access | Notes |
|:---|:---|:---|
| FAT16, FAT32 | read, write | The root file system |
| MyFS | read, write | Copy-on-write with checksums and snapshots, see [myfs.md](myfs.md). Also for the system disk: `myos-install /dev/nvme0n1`. `myfs mkfs /dev/sdb` makes one |
| ext2 | read, write | A clean ext3 disk can also be mounted for writing with `-t ext2` |
| ext3, ext4 | read | The journal is not replayed; the disk is shown as it is |
| exFAT | read, write | |
| ISO 9660 | read | Rock Ridge, Joliet, files in several extents |
| SquashFS 4 | read | gzip only |
| overlay | read, write | One lower folder. Deleted files are `.wh.NAME` files in the upper one |
| Minix 1 to 3, cramfs, romfs | read | |
| tmpfs, procfs, devfs | | `/run`, `/dev/shm`, `/proc`, `/dev` |

Disks can be larger than 4 GB, files cannot: every driver so far counts positions in a file with 32 bits and answers `EFBIG` beyond. The VFS has 64 bits.

```
mount /dev/sda1 /mnt                    # finds the type by itself
mount /home/backup.img /mnt             # an image file
mount -t overlay overlay -o lowerdir=/usr,upperdir=/home/up /mnt
umount /mnt
cat /proc/filesystems
```

Agents cannot mount. A disk can be pulled out while it is mounted: programs get I/O errors, and `umount` still works.

## Write your own

Put a file in `src/drivers/` or `src/fs/`; the Makefile finds it, and one macro registers it.

- **Driver**: `DRIVER_INIT(my_probe)` runs at boot. Disk drivers use `DRIVER_INIT_EARLY`, so that they can hold the root file system.
- **Disk**: fill in a `block_device_t` ([src/block.h](../src/block.h)) and register it. Partitions, `/dev` and caching come with it.
- **Network card**: fill in a `netdev_t`, call `netdev_register()`, and give received frames to `netdev_rx()` ([src/net/netdev.h](../src/net/netdev.h)).
- **File system**: `FILESYSTEM(my_filesystem)`. The rules are in [src/filesystem.h](../src/filesystem.h); [src/fs/romfs.c](../src/fs/romfs.c) is a short example to copy.

Treat everything a disk or device says as hostile: check each offset, length and loop.

## Tests

Each `tools/hwtest_*.py` runs by itself, and session 33 runs them all. The file system drivers are also compiled for the host with address checking, and run against random operations, damaged images and simulated power cuts.
