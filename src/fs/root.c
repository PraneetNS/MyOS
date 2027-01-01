/*
 * Which disk has the root file system? A FAT disk is found by blkdev.c and read by fat16.c. This is for MyFS,
 * which is mounted like any other file system.
 *
 *   root=UUID=<32 hex digits>   the MyFS with this identity, on whatever disk. The installer writes this.
 *   root=/dev/<name>            this disk or partition
 *   nothing                     FAT comes first, then the first disk with MyFS
 *   rootflags=<options>         as for mount -o, for example subvol=work or rollback
 */
#include "../block.h"
#include "../filesystem.h"
#include "../kheap.h"
#include "../serial.h"
#include "../myfs/myfs_format.h"
#include <string.h>

extern const char* kernel_get_cmdline(void);

static int option(const char* name, char* out, size_t cap) {
    const char* c = kernel_get_cmdline();
    const size_t len = strlen(name);
    for (size_t i = 0; c[i]; i++) {
        if ((i > 0 && c[i - 1] != ' ') || strncmp(c + i, name, len) != 0) continue;
        size_t n = 0;
        for (c += i + len; c[n] > ' ' && n + 1 < cap; n++) out[n] = c[n];
        out[n] = '\0';
        return n > 0;
    }
    return 0;
}

static int hex(char c) {
    return c >= '0' && c <= '9' ? c - '0' : c >= 'a' && c <= 'f' ? c - 'a' + 10 : c >= 'A' && c <= 'F' ? c - 'A' + 10 : -1;
}

/* Is it MyFS, and the one with this identity, if one is asked for? */
static int is_myfs(block_device_t* d, const char* uuid) {
    int found = 0;
    mf_super_t* s = kmalloc(sizeof(*s));
    for (uint32_t i = 0; s && i < MF_SLOTS && !found; i++) {
        if (block_read(d, (uint64_t)(MF_FIRST_SUPER + i) * MF_BLOCK, s, sizeof(*s)) != 0 || s->magic != MF_SUPER_MAGIC) continue;
        found = 1;
        for (int k = 0; uuid && k < 32 && found; k++)
            found = hex(uuid[k]) == (k % 2 ? s->uuid[k / 2] & 15 : s->uuid[k / 2] >> 4);
    }
    kfree(s);
    return found;
}

int root_mount_myfs(int any) {
    char want[48], flags[64] = "";
    block_device_t* d = 0;
    const int asked = option("root=", want, sizeof(want));
    if (!asked && !any) return -ENOENT;
    const char* uuid = asked && strncmp(want, "UUID=", 5) == 0 ? want + 5 : 0;
    if (asked && !uuid) {
        d = block_find(strncmp(want, "/dev/", 5) == 0 ? want + 5 : want);
        if (!d || !is_myfs(d, 0)) return -ENOENT; /* blkdev.c looks for FAT there */
    } else {
        for (int i = 0; (d = block_at(i)) != 0 && !is_myfs(d, uuid); i++) { }
    }
    if (!d) {
        if (uuid) kprintf("[err] No disk has the root file system %s\n", uuid);
        return -ENOENT;
    }
    block_take_boot_disk(d);
    option("rootflags=", flags, sizeof(flags));
    int rc = filesystem_mount_root(d, "myfs", flags);
    if (rc != 0) kprintf("[err] MyFS on %s cannot be the root file system (%d). To take the state before the last one: rootflags=rollback\n", d->name, rc);
    return rc;
}
