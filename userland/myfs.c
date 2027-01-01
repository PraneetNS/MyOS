/*
 * myfs - make, check and look at MyFS file systems. Some of it also works on a mounted one, in MyOS only.
 * The same source is built for MyOS (build.sh) and for the build machine (tools/build_myfs_tool.sh).
 * Called as mkfs.myfs or fsck.myfs, it does only that.
 */
#include <errno.h>
#include <fcntl.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>
#include <sys/ioctl.h>
#include "../src/myfs/myfs_core.h"
#include "../src/myfs/myfs_ioctl.h"

#define PATH_SIZE 4096

void* mf_malloc(size_t size) { return malloc(size); }
void mf_free(void* p) { free(p); }
void mf_log(const char* format, ...) {
    va_list args;
    va_start(args, format);
    vprintf(format, args);
    va_end(args);
}

static int disk_io(int fd, uint64_t block, uint32_t count, char* in, const char* out) {
    size_t left = (size_t)count * MF_BLOCK;
    off_t at = (off_t)(block * MF_BLOCK);
    while (left > 0) {
        ssize_t n = in ? pread(fd, in, left, at) : pwrite(fd, out, left, at);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) return -EIO;
        if (in) in += n; else out += n;
        at += n;
        left -= (size_t)n;
    }
    return 0;
}

static int disk_read(void* ctx, uint64_t block, uint32_t count, void* buf) { return disk_io(*(int*)ctx, block, count, buf, 0); }
static int disk_write(void* ctx, uint64_t block, uint32_t count, const void* buf) { return disk_io(*(int*)ctx, block, count, 0, buf); }
static int disk_flush(void* ctx) { return fsync(*(int*)ctx) == 0 ? 0 : -EIO; }
static mf_time_t disk_now(void* ctx) {
    (void)ctx;
    mf_time_t t = { time(NULL), 0, 0 };
    return t;
}

static int open_disk(const char* path, int write, int* fd, mf_dev_t* dev) {
    struct stat st;
    *fd = open(path, write ? O_RDWR : O_RDONLY);
    if (*fd < 0 || fstat(*fd, &st) != 0) {
        fprintf(stderr, "myfs: %s: %s\n", path, strerror(errno));
        return 1;
    }
    off_t size = st.st_size > 0 ? st.st_size : lseek(*fd, 0, SEEK_END);
    mf_dev_t d = { fd, (uint64_t)size / MF_BLOCK, disk_read, disk_write, disk_flush, disk_now };
    *dev = d;
    return 0;
}

static int complain(const char* path, int rc) {
    fprintf(stderr, "myfs: %s: %s\n", path, rc == -EINVAL ? "no MyFS file system" : rc == -EOPNOTSUPP ? "made by a newer version" : strerror(-rc));
    return 1;
}

static int is_mounted(const char* path) {
    char line[256];
    const size_t n = strlen(path);
    FILE* f = fopen("/proc/mounts", "r");
    int found = 0;
    while (f && fgets(line, sizeof(line), f)) if (strncmp(line, path, n) == 0 && line[n] == ' ') found = 1;
    if (f) fclose(f);
    return found;
}

static int random_bytes(void* out, size_t n) {
    int fd = open("/dev/urandom", O_RDONLY);
    int ok = fd >= 0 && read(fd, out, n) == (ssize_t)n;
    if (fd >= 0) close(fd);
    return ok;
}

static int make(const char* path, int force) {
    int fd;
    mf_dev_t dev;
    mf_mkfs_t how;
    memset(&how, 0, sizeof(how));
    if (open_disk(path, 1, &fd, &dev)) return 1;
    unsigned char first[MF_BLOCK];
    mf_fs_t* old = 0;
    if (!force) {
        int used = mf_mount(&dev, MF_MOUNT_RO, &old) == 0;
        if (used) mf_unmount(old);
        if (dev.blocks && disk_read(&fd, 0, 1, first) == 0)
            for (size_t i = 0; i < sizeof(first); i++) used |= first[i] != 0;
        if (used) {
            fprintf(stderr, "myfs: %s is not empty. Everything on it would be lost; use -f if you want that.\n", path);
            return 1;
        }
    }
    if (!random_bytes(how.uuid, 16) || !random_bytes(how.hash_key, 16)) {
        fprintf(stderr, "myfs: no random numbers\n");
        return 1;
    }
    /* An old boot sector would make others take the disk for something else */
    memset(first, 0, sizeof(first));
    int rc = dev.blocks < MF_MIN_BLOCKS ? -ENOSPC : disk_write(&fd, 0, 1, first);
    if (rc == 0) rc = mf_mkfs(&dev, &how);
    if (close(fd) != 0 && rc == 0) rc = -EIO;
    if (rc == -ENOSPC) fprintf(stderr, "myfs: %s is too small, it needs %u MB\n", path, MF_MIN_BLOCKS * MF_BLOCK >> 20);
    else if (rc != 0) complain(path, rc);
    else printf("MyFS on %s: %llu MB\n", path, (unsigned long long)(dev.blocks * MF_BLOCK >> 20));
    return rc != 0;
}

static int check(const char* path, int data, int repair) {
    int fd;
    mf_dev_t dev;
    mf_fs_t* fs;
    if (open_disk(path, repair, &fd, &dev)) return 8;
    int rc = mf_mount(&dev, MF_MOUNT_RO, &fs);
    if (rc != 0) return complain(path, rc), 8;
    rc = mf_check(fs, data);
    if (rc > 0 && repair) {
        printf("%s: %d problems\n", path, rc);
        const int fixed = mf_repair(fs);
        mf_unmount(fs);
        if (fixed < 0) return complain(path, fixed), 4;
        rc = mf_mount(&dev, MF_MOUNT_RO, &fs);
        if (rc != 0) return complain(path, rc), 8;
        rc = mf_check(fs, data);
        mf_unmount(fs);
        if (close(fd) != 0) rc = -EIO;
        if (rc < 0) return complain(path, rc), 8;
        if (rc == 0) printf("%s: repaired\n", path);
        else printf("%s: %d repairs, %d problems are left\n", path, fixed, rc);
        return rc ? 4 : 1;
    }
    mf_unmount(fs);
    close(fd);
    if (rc < 0) return complain(path, rc), 8;
    if (rc > 0) printf("%s: %d problems. Nothing was changed.\n", path, rc);
    else printf("%s: no problems\n", path);
    return rc ? 4 : 0;
}

static int info(const char* path) {
    int fd;
    mf_dev_t dev;
    mf_fs_t* fs;
    if (open_disk(path, 0, &fd, &dev)) return 1;
    int rc = mf_mount(&dev, MF_MOUNT_RO, &fs);
    if (rc != 0) return complain(path, rc);
    printf("size %llu MB, free %llu MB, commit %llu\n", (unsigned long long)(fs->super.blocks * MF_BLOCK >> 20),
           (unsigned long long)(fs->super.free * MF_BLOCK >> 20), (unsigned long long)fs->old[0].gen);
    mf_subvol_item_t item;
    uint64_t id = 0;
    while ((rc = mf_sub_next(fs, id, &id, &item)) == 0)
        printf("%llu %.*s: %llu KB, new %llu KB%s\n", (unsigned long long)id, item.name_len, item.name,
               (unsigned long long)item.used * 4, (unsigned long long)item.fresh * 4, item.flags & MF_SUB_READONLY ? ", read-only" : "");
    mf_unmount(fs);
    close(fd);
    return rc == -ENOENT ? 0 : complain(path, rc);
}

static uint32_t crc32_add(uint32_t c, const unsigned char* p, size_t n) {
    for (c = ~c; n--; p++) {
        c ^= *p;
        for (int k = 0; k < 8; k++) c = c & 1 ? (c >> 1) ^ 0xEDB88320U : c >> 1;
    }
    return ~c;
}

/* One line per name: path, mode, links, and size and CRC-32 of the contents (or the target of a link) */
static int list(mf_fs_t* fs, mf_sub_t* s, uint64_t dir, char* path, size_t len) {
    static unsigned char buf[65536];
    mf_dirent_t e;
    mf_inode_t i;
    int rc;
    for (uint64_t pos = 0; (rc = mf_readdir(fs, s, dir, pos, &e)) == 1; pos = e.next) {
        if (len + 1 + e.len >= PATH_SIZE) return -ENAMETOOLONG;
        path[len] = '/';
        memcpy(path + len + 1, e.name, (size_t)e.len + 1);
        if ((rc = mf_getattr(fs, s, e.ino, &i)) != 0) return rc;
        printf("T %s %o %u ", path, (unsigned)i.mode, (unsigned)i.links);
        if (e.type == MF_DT_DIR) {
            printf("dir\n");
            if ((rc = list(fs, s, e.ino, path, len + 1 + e.len)) != 0) return rc;
        } else if (e.type == MF_DT_LINK) {
            if ((rc = mf_readlink(fs, s, e.ino, (char*)buf, sizeof(buf))) < 0) return rc;
            printf("link %.*s\n", rc, (char*)buf);
        } else {
            uint32_t c = 0;
            int64_t n = 0;
            for (uint64_t at = 0; at < i.size; at += (uint64_t)n) {
                n = mf_read(fs, s, e.ino, at, buf, sizeof(buf));
                if (n <= 0) return n ? (int)n : -EIO;
                c = crc32_add(c, buf, (size_t)n);
            }
            printf("%llu %08x\n", (unsigned long long)i.size, (unsigned)c);
        }
    }
    return rc;
}

static int tree(const char* path, const char* name) {
    int fd;
    mf_dev_t dev;
    mf_fs_t* fs;
    mf_sub_t* s;
    uint64_t id;
    if (open_disk(path, 0, &fd, &dev)) return 1;
    int rc = mf_mount(&dev, MF_MOUNT_RO, &fs);
    if (rc != 0) return complain(path, rc);
    char* at = malloc(PATH_SIZE);
    rc = at ? mf_sub_find(fs, name, &id) : -ENOMEM;
    if (rc == 0) rc = mf_sub_get(fs, id, &s);
    if (rc == 0) rc = list(fs, s, MF_ROOT_INO, at, 0);
    free(at);
    mf_unmount(fs);
    close(fd);
    return rc == 0 ? 0 : complain(path, rc);
}

/* A file of this machine into the top folder of a disk that is not mounted */
static int put(const char* path, const char* from, const char* name) {
    static unsigned char buf[65536];
    int fd;
    mf_dev_t dev;
    mf_fs_t* fs;
    mf_sub_t* s;
    uint64_t ino, at = 0;
    const int in = open(from, O_RDONLY);
    if (in < 0) return complain(from, -errno);
    if (open_disk(path, 1, &fd, &dev)) return 1;
    int rc = mf_mount(&dev, 0, &fs);
    if (rc != 0) return complain(path, rc);
    rc = mf_sub_get(fs, 1, &s);
    if (rc == 0) rc = mf_create(fs, s, MF_ROOT_INO, name, 0100755, 0, 0, 0, &ino);
    while (rc == 0) {
        const ssize_t n = read(in, buf, sizeof(buf));
        if (n == 0) break;
        const int64_t done = n < 0 ? -errno : mf_write(fs, s, ino, at, buf, (uint32_t)n);
        if (done != n) rc = done < 0 ? (int)done : -ENOSPC;
        at += (uint64_t)n;
    }
    if (rc == 0) rc = mf_commit(fs);
    if (rc == 0) rc = disk_flush(&fd);
    mf_unmount(fs);
    close(fd);
    close(in);
    return rc == 0 ? 0 : complain(path, rc);
}

/* what: 0 snapshot (cannot be changed), 1 clone, 2 delete */
static int subvolume(const char* path, int what, const char* from, const char* name) {
    int fd;
    mf_dev_t dev;
    mf_fs_t* fs;
    uint64_t id, made;
    if (open_disk(path, 1, &fd, &dev)) return 1;
    int rc = mf_mount(&dev, 0, &fs);
    if (rc != 0) return complain(path, rc);
    rc = mf_sub_find(fs, from, &id);
    if (rc != 0) fprintf(stderr, "myfs: no subvolume %s\n", from);
    else if (what == 2) {
        rc = mf_sub_delete(fs, id);
        while (rc == 0 && (rc = mf_sub_reap(fs, 256)) == 1) rc = 0;
    } else {
        rc = mf_snapshot(fs, id, name, what == 0 ? MF_SUB_READONLY : 0, &made);
    }
    if (rc == 0) rc = mf_commit(fs);
    if (rc == 0) rc = disk_flush(&fd);
    mf_unmount(fs);
    close(fd);
    return rc == 0 ? 0 : complain(path, rc);
}

/* ---- a mounted file system, named by any folder on it ---- */

static int folder_call(int fd, const char* path, unsigned long what, void* arg) {
    const int rc = ioctl(fd, what, arg);
    if (rc < 0) fprintf(stderr, "myfs: %s: %s\n", path, errno == ENOTTY ? "is not on a mounted MyFS" : errno == EOPNOTSUPP ? "the disk does not support it" : strerror(errno));
    return rc;
}

static int in_folder(const char* path, const char* cmd, const char* from, const char* name) {
    int rc = -1;
    const int fd = open(path, O_RDONLY);
    if (fd < 0) {
        fprintf(stderr, "myfs: %s: %s\n", path, strerror(errno));
        return 1;
    }
    if (strcmp(cmd, "info") == 0) {
        myfs_info_arg_t a;
        memset(&a, 0, sizeof(a));
        rc = folder_call(fd, path, MYFS_IOC_INFO, &a);
        if (rc == 0) printf("size %llu MB, free %llu MB, commit %llu, damaged blocks found %llu\n", (unsigned long long)(a.blocks >> 8),
                            (unsigned long long)(a.free >> 8), (unsigned long long)a.commit, (unsigned long long)a.errors);
        if (rc == 0) do {
            printf("%llu %s: %llu KB, new %llu KB%s\n", (unsigned long long)a.id, a.name, (unsigned long long)a.used * 4,
                   (unsigned long long)a.fresh * 4, a.flags & MF_SUB_READONLY ? ", read-only" : "");
        } while (ioctl(fd, MYFS_IOC_INFO, &a) == 0);
    } else if (strcmp(cmd, "scrub") == 0) {
        myfs_scrub_arg_t a;
        memset(&a, 0, sizeof(a));
        while ((rc = folder_call(fd, path, MYFS_IOC_SCRUB, &a)) == 1) {}
        if (rc == 0) printf("%s: %llu blocks read, %llu damaged\n", path, (unsigned long long)a.blocks, (unsigned long long)a.bad);
        if (rc == 0 && a.bad) rc = 1;
    } else if (strcmp(cmd, "trim") == 0) {
        myfs_trim_arg_t a = { 0, 0 };
        while ((rc = folder_call(fd, path, MYFS_IOC_TRIM, &a)) == 1) {}
        if (rc == 0) printf("%s: %llu MB are given back to the disk\n", path, (unsigned long long)(a.blocks >> 8));
    } else {
        myfs_snapshot_arg_t a;
        memset(&a, 0, sizeof(a));
        if (strlen(name) >= sizeof(a.name) || (from && strlen(from) >= sizeof(a.from))) {
            fprintf(stderr, "myfs: the name is too long\n");
        } else {
            strcpy(a.name, name);
            if (from) strcpy(a.from, from);
            a.flags = strcmp(cmd, "snapshot") == 0;
            rc = folder_call(fd, path, from ? MYFS_IOC_SNAPSHOT : MYFS_IOC_DELETE, &a);
        }
    }
    close(fd);
    return rc != 0;
}

static int usage(void) {
    fprintf(stderr, "Usage: myfs mkfs [-f] DISK                 make a file system; -f: also if the disk is not empty\n"
                    "       myfs check [-n|-y] DISK             look for damage; -n: not in the contents of files; -y: repair\n"
                    "       myfs info DISK                      size, free space, subvolumes\n"
                    "       myfs tree DISK [NAME]               all files with their checksums\n"
                    "       myfs put DISK FILE NAME             copy a file into its top folder\n"
                    "       myfs snapshot|clone DISK FROM NAME  a copy that cannot, or can, be changed\n"
                    "       myfs delete DISK NAME               delete a snapshot or clone\n"
                    "       myfs scrub FOLDER                   read everything and compare the checksums, while it is in use\n"
                    "       myfs trim FOLDER                    tell an SSD which blocks are free\n"
                    "DISK is a disk like /dev/sda1 or an image file, and must not be mounted. For info, snapshot, clone and\n"
                    "delete it can also be a folder on a mounted MyFS.\n"
                    "Mount a snapshot with: mount -t myfs -o subvol=NAME DISK FOLDER\n");
    return 2;
}

int main(int argc, char** argv) {
    const char* self = strrchr(argv[0], '/');
    self = self ? self + 1 : argv[0];
    const char* cmd = strncmp(self, "mkfs", 4) == 0 ? "mkfs" : strncmp(self, "fsck", 4) == 0 ? "check" : 0;
    int at = 1, flag = 0;
    if (!cmd) {
        if (argc < 3) return usage();
        cmd = argv[at++];
    }
    if (at < argc && (strcmp(argv[at], "-f") == 0 || strcmp(argv[at], "-n") == 0 || strcmp(argv[at], "-y") == 0)) flag = argv[at++][1];
    const int left = argc - at;
    if (left < 1 || argv[at][0] == '-') return usage();
    const char* disk = argv[at];
    struct stat st;
    if (!flag && stat(disk, &st) == 0 && S_ISDIR(st.st_mode)) {
        if (left == 1 && (!strcmp(cmd, "info") || !strcmp(cmd, "scrub") || !strcmp(cmd, "trim"))) return in_folder(disk, cmd, 0, 0);
        if (left == 3 && (!strcmp(cmd, "snapshot") || !strcmp(cmd, "clone"))) return in_folder(disk, cmd, argv[at + 1], argv[at + 2]);
        if (left == 2 && !strcmp(cmd, "delete")) return in_folder(disk, cmd, 0, argv[at + 1]);
    }
    if (is_mounted(disk)) {
        fprintf(stderr, "myfs: %s is mounted\n", disk);
        return 1;
    }
    if (strcmp(cmd, "mkfs") == 0 && left == 1 && (flag == 0 || flag == 'f')) return make(disk, flag == 'f');
    if (strcmp(cmd, "check") == 0 && left == 1 && flag != 'f') return check(disk, flag != 'n', flag == 'y');
    if (flag) return usage();
    if (strcmp(cmd, "info") == 0 && left == 1) return info(disk);
    if (strcmp(cmd, "tree") == 0 && left <= 2) return tree(disk, left == 2 ? argv[at + 1] : "root");
    if (strcmp(cmd, "put") == 0 && left == 3) return put(disk, argv[at + 1], argv[at + 2]);
    if (strcmp(cmd, "snapshot") == 0 && left == 3) return subvolume(disk, 0, argv[at + 1], argv[at + 2]);
    if (strcmp(cmd, "clone") == 0 && left == 3) return subvolume(disk, 1, argv[at + 1], argv[at + 2]);
    if (strcmp(cmd, "delete") == 0 && left == 2) return subvolume(disk, 2, argv[at + 1], 0);
    return usage();
}
