# MyFS: design

> **Verified against:** v0.12.0-4-g2c33223 (2c33223)

MyFS can be the system disk. `myos-install` puts it there, see [Installing](#installing). The system image of a release is still FAT32.

The file system for the system disk. FAT stays for the boot partition and for sticks.

**What it must do:** survive a power cut at any moment without repair, notice every damaged block, take a snapshot of any size at once, and carry what stages B and C need: owners, permissions, labels, quotas and clones.

**What it will not do:** RAID, compression, deduplication, sending snapshots to another machine. The format leaves room for them.

## Decisions

| Question | Decision | Why, and what it costs |
|:---|:---|:---|
| Copy-on-write tree or log | Tree | A log needs a cleaner that competes with programs for the disk, and snapshots make cleaning hard. The tree costs more metadata writes per small change |
| Journal | None | A commit is one write of one block. Without a journal nothing is written twice |
| Snapshots | Shared tree nodes with reference counts | O(1), and clones are writable. The alternative, birth times and dead lists as in ZFS, makes clones a special case. The cost is that the first change below a shared node must count up its children |
| Reference counts | A table with a fixed shape, 4 bytes per block | It can be found without a search, and updating it cannot need an unbounded amount of further updates. It costs 0.1 % of the disk |
| Checksum | crc32c, 4 bytes per 4 KB | It finds every change of up to 3 bits and every burst of up to 32 bits in a block, and misses 1 in 4 billion others. The CPU has an instruction for it. It is no protection against somebody who changes the disk on purpose; that needs the encryption of stage B with authentication |
| Where checksums are | In the parent, next to the pointer | A block that checks itself does not notice when the disk ignored a write and returns the old block, or wrote it to the wrong place |
| Data | Always copy-on-write | Overwriting in place would lose the checksum guarantee and break snapshots. Large files that are changed in the middle get fragmented; see [Fragmentation](#fragmentation) |
| Space for deleting | A reserve | Deleting needs space for new tree nodes. Without a reserve, a full disk could not be emptied |
| `fsync` | A commit of everything | Simple and safe. It costs two flushes and the changed path of the tree, and a program that calls it often also waits for others' data. A log only for `fsync` could be added later as a feature |

## On the disk

Everything is little-endian. A block is 4096 bytes, and its number has 64 bits.

```
0        64 KB: free for boot code
64 KB    superblock slots A0 A1 A2 A3   (4 blocks)
...      blocks for trees and data
end      superblock slots B0 B1 B2 B3   (the last 4 blocks)
```

### Superblock

One block: magic, format version, feature flags, UUID, size, **generation**, the pointers to the root tree and to the reference table, free space, and its own crc32c.

Commit number G writes slot `G mod 4` in group A, then the same in group B. Mounting reads all eight and takes the highest generation that is valid. Two groups, because a bad spot on the disk must not cost the newest state.

Feature flags come in three groups. An older driver may ignore an unknown *compatible* flag, may only read when it meets an unknown *read-only* flag, and must refuse an unknown *incompatible* one.

### Pointer

`{ block: 48 bits, generation: 48 bits, crc32c: 32 bits }`, 16 bytes. With 32 bits, the generation would run out after 50 days of 1,000 commits per second. Each node and each data block is reached only through a pointer or an extent that has its checksum. The superblock therefore vouches for the whole tree.

### Tree node

One block with a header: magic, UUID, its own block number, generation, owner, level, number of items, and the end of the free space. A key has 16 bytes: `{ object: 8, type: 1, offset: 7 }`, compared in that order. Inner nodes hold up to 126 keys with pointers. Leaves hold items of any size up to 1990 bytes, so that two always fit. Every number is checked before use.

### Root tree

One item per subvolume: pointer to its tree, parent, generation, flags (read-only), used blocks, two quotas and its next inode number. A snapshot is a new item with a copy of the pointer.

### Subvolume tree

| Type | Offset in the key | Contents |
|:---|:---|:---|
| Inode | 0 | mode, uid, gid, links, size (64 bits), four times in nanoseconds, flags, generation |
| Name | hash of the name | one or more `{ inode, type, name }` of a folder; more than one if hashes collide |
| Target | 0 | of a symbolic link |
| Attribute | hash of the name | `{ name, value }`, up to 1900 bytes: access lists, flow labels |
| Small file | 0 | contents up to 1900 bytes, right in the leaf |
| Extent | position in the file | `{ first block, generation, count up to 128, count × crc32c }`. A gap between extents is a hole |
| Orphan | inode | deleted but still open; removed at the next mount |

The hash of a name is its position in a listing. It does not change when other names come or go, so `rm -r` and long listings do not skip or repeat anything.

### Reference table

One 32-bit count per block, 1020 in a block with a checksum in the pointer above it. The shape depends only on the size of the disk, with 255 pointers in each block above: two levels up to 1 GB, three up to 253 GB, four up to the limit of 16 TB. Free means 0. It is copy-on-write like everything else.

Writing a block of this table moves it, which changes counts, possibly in further blocks of the table. Each block of the table moves at most once per commit, so this ends.

## Changes

All changes since the last commit form one **transaction** in memory.

- Changing a node: if it was made in this transaction, change it. If not, copy it to a new block. If the old one had a count above 1, count up all its children first. Then count the old one down.
- When a count reaches 0, count down everything the block points to.
- Each operation (create, rename, and so on) is wholly in one transaction. That is why `rename` is atomic, also when it replaces a file.

### Commit

1. Wait until no operation is half done. Choose places for the unwritten data, side by side where possible, and write it.
2. Write all new nodes from the leaves up, so that each pointer has the final checksum. Write the changed blocks of the reference table.
3. **Flush** the disk.
4. Write the superblock to group A. **Flush.** Only now `fsync` returns. Write it to group B, which the next flush covers.

A commit happens on `fsync` and `sync`, after 5 seconds, and when too much unwritten data has gathered.

### Why a crash cannot damage it

*Claim: after a power cut at any moment, mounting gives exactly the state of the last commit that returned, or of the one that was running.*

- A commit writes only to blocks whose count is 0 now and was 0 in the two last committed states. Their tables are still on the disk, and the search for space reads all three. So neither the newest nor the second newest state is ever overwritten, also right after a restart, and there is no list of freed blocks that could be lost.
- Before the flush in step 3, no superblock points to the new blocks. Whichever of them arrived, and in whatever order, the old superblock is the newest valid one.
- After that flush, all blocks of the new state are on the disk.
- The superblock is one block. If only a part of it arrived, its checksum is wrong and the previous one counts. If all of it arrived, the new state is complete.
- If the newest state turns out to be unreadable, the second newest is still whole, for the reason in the first point. `mount -o rollback` uses it. This is never done silently.

This needs a disk that does what a flush promises. Checksums in the parent notice when it does not.

### What a program can rely on

| After | On the disk |
|:---|:---|
| `fsync(file)` returned | the file, its size, and its name. Also everything that was done before it |
| `fsync(folder)`, `sync` returned | the same |
| `rename` over a file, no `fsync` | the old or the new file, never a mixture and never nothing. The new one has the contents it had when it was renamed |
| nothing of these | the state of a moment within the last 5 seconds, or longer when the disk is slow. Changes appear in the order in which they were made |

This is stronger than POSIX demands. It is a consequence of commits that take everything.

## Memory

**One page cache** (`src/fs/pagecache.c`) for `read`, `write` and shared mappings, with 4 KB pages found by file and position. `MAP_SHARED` with writing works, because everybody sees the same page. The block cache of the kernel (`bcache`) is not used by MyFS; FAT keeps it.

- `write` changes pages only. Before **every** commit all unwritten pages go to the core, so a commit never has a part of what was done until then. The core runs commits of its own when many nodes are changed; it calls the driver for this first.
- A page of a shared mapping is writable only while it is unwritten. Writing it takes the right away, and the next change faults and marks it again. The contents are copied with interrupts off before they are written, so the checksum fits what reaches the disk.
- Private mappings, programs among them, get copies. Processes that run the same program share these as on FAT.

- Unwritten data may take at most a tenth of the RAM, between 1 and 64 MB. Then `write` waits for the disk.
- Clean pages are given back when memory gets scarce, the longest unused first. Programs lose mapped pages too, and get them back from the disk when they touch them, so a mapping can be larger than the memory. A page stays while a program waits (futex) for a word in it.
- An agent pays for the pages that it has mapped, because those are the ones that it can claim. The first one that maps a page pays for it, until nobody maps it any more. Pages that were only read or written cost it nothing.
- Reading ahead starts at the beginning of a file or after two reads in a row, and grows to 512 KB. Blocks side by side are written in one request, as large as the disk takes.

## Full disk and quotas

- `write` reserves its space, metadata included, before it accepts data. `ENOSPC` therefore comes from `write`, not later when nobody listens.
- 1 % of the disk, between 1 and 64 MB, is kept for deleting, truncating and committing.
- Freed space comes back only after the next commit but one, see above. When space runs out, MyFS commits twice before it reports `ENOSPC`.
- A subvolume has two optional quotas: for all blocks it refers to, and for **new** blocks since it was made. The second one is for clones that agents work on: a clone of 10 GB that may change 100 MB. Both are counters, so checking is O(1). Shared blocks count fully in each subvolume; the exact exclusive size is not kept, because it would need a search.

## Damage

- A wrong checksum gives `EIO` for that read, a line in the log and in `/proc/fs/myfs`, and nothing else. It never stops the kernel. If a tree node is damaged while changes are pending, the file system becomes read-only.
- **Scrub** (`myfs scrub /`) reads every used block of the last commit from the disk and checks it, while the system runs: 2 MB at a time, then others get their turn. Blocks that snapshots share are read once for each. Only what an intact node points to can be checked, so after a damaged node has been replaced, run it again.
- **`fsck.myfs`** checks the structure: order of keys, link counts, extents that overlap, and that the reference table is what the trees say. It repairs what can be computed again: the reference table, link counts, orphans. It cannot bring back a damaged data block; it says which file it belongs to. It changes nothing without `-y`. If a tree node itself is lost, it writes nothing at all, because it cannot know what was below. The program is `myfs check`, or `fsck.myfs` as another name of the same file.

## Installing

`myos-install /dev/nvme0n1` copies the running system to another disk, which then starts through BIOS and UEFI. This is also the way from a FAT system disk to MyFS. On the build machine `tools/build_myfs_disk.sh OUTPUT` makes a disk image with the same program.

| Part | Contents |
|:---|:---|
| Sector 0, and a partition of 1 MB | GRUB for BIOS |
| 64 MB, FAT32 | GRUB for UEFI, the kernel, the menu |
| The rest | MyFS |

- All of the disk is overwritten, after a question. The partition table is written last, so an interrupted installation leaves an empty disk and not half a system. Disks in use are refused, and agents may not do it.
- The kernel finds its root by its identity (`root=UUID=...`), not by the name of the disk. `root=/dev/...` works too. `rootflags=` takes the options of `mount -o`; the last entry of the menu uses it to start with the state before the last commit.
- Files of a FAT disk have no permissions. What is a program by its contents becomes executable.
- A new kernel has to be installed again for now: nothing updates the one in the boot partition yet. There is no recovery partition. Both are part of stage C.

On a mounted file system, `myfs info`, `snapshot`, `clone`, `delete`, `scrub` and `trim` take a folder in place of the disk. `trim` tells the disk which blocks are free in every state that is on it; only the NVMe driver supports that so far.

## Fragmentation

Data gets its place at commit time, so a file that is written in one go lies in one piece. The search for space starts behind the last place and looks for a run that is long enough. Changing a large file in the middle tears it apart. Copying the file puts it together again; snapshots then no longer share it. A command for this does not exist yet.

## Speed

`tools/bench/fs_compare.py` starts MyOS from FAT32 and from MyFS, on virtio disks with the same files and 512 MB of RAM. Measured on a laptop on 2027-01-01; median of 3 with KVM, one round without.

| | FAT32 | MyFS | FAT32, emulated CPU | MyFS, emulated CPU |
|:---|---:|---:|---:|---:|
| Write 128 MB, synced | 144 MB/s | 137 MB/s | 111 MB/s | **63 MB/s** |
| Read 128 MB from the disk | 355 MB/s | 547 MB/s | 248 MB/s | **146 MB/s** |
| Read it again from memory | 323 MB/s | 9,708 MB/s | 242 MB/s | 2,076 MB/s |
| 8,000 random writes of 4 KB, synced | 1,435 ms | 321 ms | 1,698 ms | 776 ms |
| 8,000 random reads of 4 KB | 839 ms | 6 ms | 1,153 ms | 33 ms |
| 200 appends of 100 bytes, each with `fsync` | 378 ms | **1,481 ms** | 338 ms | **1,654 ms** |
| Create 2,000 files of 2 KB, synced | 725 ms | 114 ms | 5,531 ms | 356 ms |
| `stat` them | 87 ms | 4 ms | 1,642 ms | 50 ms |
| Read them | 87 ms | 6 ms | 1,638 ms | 59 ms |
| Delete them, synced | 58 ms | 17 ms | 887 ms | 115 ms |

Bold: MyFS is slower.

- **`fsync`** is about 4 times slower: each one is a commit, with two flushes of the disk. FAT makes one, and promises less.
- **Large transfers on an emulated processor** are 1.7 times slower. Every byte gets a checksum and is copied once more, into the page cache.
- The comparisons from memory say more about the page cache than about the format: on FAT, large reads go around its cache.

## Limits

| | |
|:---|:---|
| Disk | 16 TB (tested up to what QEMU gives us) |
| File | 16 TB, holes included |
| Name, link target | 255 bytes, 1900 bytes |
| Hard links | 2³² per file, not across subvolumes |
| Attribute | 1900 bytes each |
| Snapshots | 2³² |

## What has to change first

The kernel's own interfaces are too narrow. `struct vnode`, `fs_ops`, `struct stat` and `open_file_t` in `src/vfs.h` have **32-bit** sizes, offsets and inode numbers, folders are read by an index instead of a cookie, and there are no owners. All file systems use them. So the first step does not touch MyFS at all:

Done: 1 to 4. The old one in point 5 is still there, for a start without any disk, but no longer called MyFS. Agents may change attributes that begin with `user.`, and no owners. Owners and modes are stored, and nothing checks them yet: that is stage B.

1. Sizes, offsets and inode numbers with 64 bits in the VFS, the system calls and every driver. FAT, ext and the others keep their own limits and return `EFBIG`.
2. `readdir` with a 64-bit cookie.
3. `stat` with uid, gid, device and nanoseconds; new operations for owner, mode, times and attributes.
4. A discard operation for block devices.
5. The old read-only "MyFS" in `src/fs.c`, a fallback from the first weeks, goes away. It has the same name, and the kernel only tries it when there is no FAT disk.

## Code

The core (trees, table, commit) is plain C without kernel calls, so that the same files run in the kernel, in `mkfs.myfs`, `fsck.myfs` and `myfs` on the host and inside MyOS, and in the tests.

| Part | Files |
|:---|:---|
| Format, shared by all | `src/myfs/myfs_format.h` |
| Nodes and trees, table, commit, files and folders, check, scrub | `myfs_tree.c`, `myfs_space.c`, `myfs_commit.c`, `myfs_file.c`, `myfs_check.c`, `myfs_scrub.c` in the same folder |
| Tests on the build machine | `tools/myfstest.cpp`, `tools/hwtest_myfs.py` |
| Kernel driver, page cache, finding the root | `src/fs/myfs.c`, `src/fs/pagecache.c`, `src/fs/root.c` |
| Installer | `userland/myos-install.c`, `tools/build_boot.sh`, `tools/build_myfs_disk.sh` |
| Program to make, check, list, snapshot; in MyOS and on the build machine | `userland/myfs.c`, `tools/build_myfs_tool.sh` |
| Tests in MyOS, killed virtual machines among them | `tools/hwtest_myfs_vm.py` |
| Starting from MyFS, installing, power cuts on the system disk | `tools/hwtest_install.py` |

## Tests

The numbers are the least that has to pass.

| Test | How |
|:---|:---|
| **Power cut, host** | A layer below the core records each write and flush. For at least 8 workloads, build at least 2,000 states: every prefix, and between two flushes any subset and order of the blocks, also half-written ones. Each state must mount, pass `fsck.myfs`, and contain what the workload was promised |
| **Power cut, virtual machine** | Kill QEMU 200 times at random moments during the workloads |
| **Model** | 500,000 random operations, snapshots and clones among them, compared with a model in memory, also with `MYOS_STRESS=1` |
| **Repair** | Damage the reference table, counts, and numbers in inodes; repair must bring back exactly the same files, also when the power goes in the middle of it. A lost tree node must be reported and nothing written |
| **Bit rot** | Flip bits in every kind of block. Scrub finds all; nothing panics; `fsck` repairs or names the file |
| **Space** | Full disk, quotas, a file over 4 GB, filling and deleting over and over |
| **Speed** | Against FAT32, with and without KVM, slower results included: `tools/bench/fs_compare.py` |
| **Mutants** | In the core: no checksum check, no flush before the superblock, overwriting in place, blocks given out again too early, discarding what an older state needs. In the kernel: a change through a mapping that is missed, unwritten pages given back, a commit without the unwritten pages, writing through a mapping of a file that is open for reading, mapped pages that no agent pays for, a page that goes although a program waits for a word in it. Each must be caught by a test of its own |

## Open questions

- **Speed of the search for space** on a large, almost full disk: it reads the table from the start each time. It needs a note in memory of which parts are full.
- **No memory in the middle of a change** makes the file system read-only today. The driver needs a small reserve for this.

- **Encryption** (stage B) needs a place for keys and, against tampering, a 16-byte tag per block instead of the crc32c. A feature flag and 64 reserved bytes in the superblock are there for it.
- **Boot loader**: GRUB cannot read MyFS. The kernel and its boot entries live on the FAT boot partition, and stage C keeps two kernels there.
