/*
 * myos-install - put MyOS on a disk of its own: partition table, boot loader, and a MyFS with all files.
 *
 * It runs in MyOS, where it copies the running system to another disk, and on the build machine, where it makes disk
 * images (tools/build_myfs_disk.sh). The new disk starts through BIOS and through UEFI.
 *
 *   sector 0     boot.img of GRUB, and the protective MBR
 *   1..33        GPT
 *   partition 1  1 MB, core.img of GRUB (BIOS only)
 *   partition 2  64 MB FAT32: EFI/BOOT/BOOTX64.EFI, boot/myos.bin, boot/grub/grub.cfg
 *   partition 3  the rest: MyFS
 *
 * Everything is written to the disk directly, without mounting, and the partition table comes last: a disk on which
 * this was interrupted has no partitions, instead of half a system.
 */
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>
#include "../src/myfs/myfs_core.h"

#define SECTOR      512U
#define BIOS_START  2048U
#define BIOS_SIZE   2048U
#define ESP_START   4096U
#define ESP_SIZE    131072U
#define ROOT_START  (ESP_START + ESP_SIZE)
#define GPT_ENTRIES 128U
#define GPT_SECTORS 32U
#define MIN_MB      128U
#define PATH_SIZE   4096
#define BUF_SIZE    (512U * 1024U)

static int s_disk;
static uint64_t s_sectors;
static uint8_t* s_buf;
static uint64_t s_files, s_bytes;

void* mf_malloc(size_t size) { return malloc(size); }
void mf_free(void* p) { free(p); }
void mf_log(const char* format, ...) {
    va_list args;
    va_start(args, format);
    vprintf(format, args);
    va_end(args);
}

static void __attribute__((format(printf, 1, 2), noreturn)) die(const char* format, ...) {
    va_list args;
    va_start(args, format);
    fprintf(stderr, "myos-install: ");
    vfprintf(stderr, format, args);
    fprintf(stderr, "\n");
    va_end(args);
    exit(1);
}

/* ---- the disk ------------------------------------------------------------ */

static int transfer(uint64_t at, void* in, const void* out, size_t len) {
    while (len > 0) {
        ssize_t n = in ? pread(s_disk, in, len, (off_t)at) : pwrite(s_disk, out, len, (off_t)at);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) return -EIO;
        if (in) in = (char*)in + n;
        else out = (const char*)out + n;
        at += (uint64_t)n;
        len -= (size_t)n;
    }
    return 0;
}

static void put(uint64_t sector, const void* data, size_t len) {
    if (transfer(sector * SECTOR, 0, data, len) != 0) die("writing to the disk failed: %s", strerror(errno));
}

static int fs_read(void* c, uint64_t b, uint32_t n, void* buf) { (void)c; return transfer(ROOT_START * 512ULL + b * MF_BLOCK, buf, 0, (size_t)n * MF_BLOCK); }
static int fs_write(void* c, uint64_t b, uint32_t n, const void* buf) { (void)c; return transfer(ROOT_START * 512ULL + b * MF_BLOCK, 0, buf, (size_t)n * MF_BLOCK); }
static int fs_flush(void* c) { (void)c; return fsync(s_disk) == 0 ? 0 : -EIO; }
static mf_time_t fs_now(void* c) {
    (void)c;
    mf_time_t t = { time(NULL), 0, 0 };
    return t;
}

static void random_bytes(void* out, size_t n) {
    int fd = open("/dev/urandom", O_RDONLY);
    if (fd < 0 || read(fd, out, n) != (ssize_t)n) die("no random numbers");
    close(fd);
}

static int is_there(const char* dir, const char* name) {
    char path[PATH_SIZE];
    snprintf(path, sizeof(path), "%s/%s", dir, name);
    return access(path, R_OK) == 0;
}

static uint8_t* load(const char* dir, const char* name, size_t* size) {
    char path[PATH_SIZE];
    struct stat st;
    snprintf(path, sizeof(path), "%s/%s", dir, name);
    int fd = open(path, O_RDONLY);
    if (fd < 0 || fstat(fd, &st) != 0 || st.st_size == 0) die("%s is missing. It belongs to the boot files.", path);
    /* With zeros up to a whole sector */
    uint8_t* data = calloc(1, (size_t)st.st_size + SECTOR);
    for (size_t at = 0; data && at < (size_t)st.st_size;) {
        ssize_t n = read(fd, data + at, (size_t)st.st_size - at);
        if (n <= 0) die("%s: %s", path, n ? strerror(errno) : "too short");
        at += (size_t)n;
    }
    if (!data) die("not enough memory");
    close(fd);
    *size = (size_t)st.st_size;
    return data;
}

/* ---- partition table ----------------------------------------------------- */

static void set16(uint8_t* p, uint32_t v) { p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8); }
static void set32(uint8_t* p, uint32_t v) { set16(p, v); set16(p + 2, v >> 16); }
static void set64(uint8_t* p, uint64_t v) { set32(p, (uint32_t)v); set32(p + 4, (uint32_t)(v >> 32)); }

static uint32_t crc32(const uint8_t* p, size_t n) {
    uint32_t c = ~0U;
    while (n--) {
        c ^= *p++;
        for (int k = 0; k < 8; k++) c = c & 1 ? (c >> 1) ^ 0xEDB88320U : c >> 1;
    }
    return ~c;
}

static void entry(uint8_t* e, const uint8_t type[16], uint64_t first, uint64_t last, const char* name) {
    memcpy(e, type, 16);
    random_bytes(e + 16, 16);
    e[23] = (e[23] & 0x0F) | 0x40; /* a random UUID says that it is one */
    e[24] = (e[24] & 0x3F) | 0x80;
    set64(e + 32, first);
    set64(e + 40, last);
    for (int i = 0; name[i]; i++) e[56 + 2 * i] = (uint8_t)name[i];
}

static void write_table(const uint8_t* boot, uint64_t root_sectors) {
    static const uint8_t bios[16] = { 'H', 'a', 'h', '!', 'I', 'd', 'o', 'n', 't', 'N', 'e', 'e', 'd', 'E', 'F', 'I' };
    static const uint8_t esp[16] = { 0x28, 0x73, 0x2A, 0xC1, 0x1F, 0xF8, 0xD2, 0x11, 0xBA, 0x4B, 0x00, 0xA0, 0xC9, 0x3E, 0xC9, 0x3B };
    /* 4D794653-524F-4F54-8D79-4F5300000001: root of a MyOS */
    static const uint8_t root[16] = { 0x53, 0x46, 0x79, 0x4D, 0x4F, 0x52, 0x54, 0x4F, 0x8D, 0x79, 0x4F, 0x53, 0x00, 0x00, 0x00, 0x01 };
    static uint8_t table[GPT_SECTORS * SECTOR], head[SECTOR], mbr[SECTOR];
    uint8_t id[16];
    entry(table, bios, BIOS_START, BIOS_START + BIOS_SIZE - 1, "MyOS loader");
    entry(table + 128, esp, ESP_START, ESP_START + ESP_SIZE - 1, "MyOS boot");
    entry(table + 256, root, ROOT_START, ROOT_START + root_sectors - 1, "MyOS");
    random_bytes(id, 16);
    id[7] = (id[7] & 0x0F) | 0x40;
    id[8] = (id[8] & 0x3F) | 0x80;
    for (int copy = 1; copy >= 0; copy--) { /* the one at the end first */
        memset(head, 0, sizeof(head));
        memcpy(head, "EFI PART", 8);
        set32(head + 8, 0x00010000);
        set32(head + 12, 92);
        set64(head + 24, copy ? s_sectors - 1 : 1);
        set64(head + 32, copy ? 1 : s_sectors - 1);
        set64(head + 40, 2 + GPT_SECTORS);
        set64(head + 48, s_sectors - 2 - GPT_SECTORS);
        memcpy(head + 56, id, 16);
        set64(head + 72, copy ? s_sectors - 1 - GPT_SECTORS : 2);
        set32(head + 80, GPT_ENTRIES);
        set32(head + 84, 128);
        set32(head + 88, crc32(table, sizeof(table)));
        set32(head + 16, crc32(head, 92));
        put(copy ? s_sectors - 1 - GPT_SECTORS : 2, table, sizeof(table));
        put(copy ? s_sectors - 1 : 1, head, sizeof(head));
    }
    memcpy(mbr, boot, 440);
    set64(mbr + 0x5C, BIOS_START);      /* where core.img is */
    mbr[0x66] = mbr[0x67] = 0x90;       /* always a hard disk: for a BIOS that gives a wrong drive number */
    uint8_t* p = mbr + 446;
    p[2] = 2;
    p[4] = 0xEE;
    p[5] = p[6] = p[7] = 0xFF;
    set32(p + 8, 1);
    set32(p + 12, s_sectors - 1 > 0xFFFFFFFFULL ? 0xFFFFFFFFU : (uint32_t)(s_sectors - 1));
    mbr[510] = 0x55;
    mbr[511] = 0xAA;
    put(0, mbr, sizeof(mbr));
}

/* ---- the boot partition: FAT32 with one sector per cluster, each file in one piece ---- */

#define FAT_RESERVED 32U
#define FAT_SECTORS  1016U  /* of 128 clusters each */

static uint32_t s_fat[FAT_SECTORS * 128];
static uint32_t s_next = 2;

static uint32_t clusters(const void* data, size_t len) {
    const uint32_t first = s_next, n = (uint32_t)((len + SECTOR - 1) / SECTOR);
    if (first + n > ESP_SIZE - FAT_RESERVED - 2 * FAT_SECTORS) die("the boot files are too large");
    for (uint32_t i = 0; i < n; i++) s_fat[first + i] = i + 1 < n ? first + i + 1 : 0x0FFFFFFF;
    s_next += n;
    put(ESP_START + FAT_RESERVED + 2 * FAT_SECTORS + first - 2, data, (size_t)n * SECTOR);
    return first;
}

typedef struct { uint8_t data[SECTOR]; int used; } folder_t;

static void fat_name(folder_t* d, const char* name83, uint8_t kind, uint32_t cluster, uint32_t size) {
    uint8_t* e = d->data + 32 * d->used++;
    memcpy(e, name83, 11);
    e[11] = kind;
    set16(e + 16, 0x5821); set16(e + 18, 0x5821); set16(e + 24, 0x5821); /* 2024-01-01 */
    set16(e + 20, cluster >> 16);
    set16(e + 26, cluster & 0xFFFF);
    set32(e + 28, size);
}

static folder_t* new_folder(void) {
    folder_t* d = calloc(1, sizeof(*d));
    if (!d) die("not enough memory");
    return d;
}

/* "." and ".." come first, so their numbers are filled in when the places are known */
static uint32_t close_folder(folder_t* d, uint32_t up) {
    set16(d->data + 20, s_next >> 16);
    set16(d->data + 26, s_next & 0xFFFF);
    set16(d->data + 32 + 20, up >> 16);
    set16(d->data + 32 + 26, up & 0xFFFF);
    return clusters(d->data, SECTOR);
}

static folder_t* new_subfolder(void) {
    folder_t* d = new_folder();
    fat_name(d, ".          ", 0x10, 0, 0);
    fat_name(d, "..         ", 0x10, 0, 0);
    return d;
}

static void write_boot_partition(const char* files, const char* config) {
    uint8_t s[SECTOR] = { 0xEB, 0x58, 0x90 };
    size_t kernel_size, efi_size;
    uint8_t* kernel = load(files, "myos.bin", &kernel_size);
    uint8_t* efi = is_there(files, "bootx64.efi") ? load(files, "bootx64.efi", &efi_size) : 0;
    folder_t *root = new_folder(), *a = new_subfolder(), *b = new_subfolder(), *c = new_subfolder(), *g = new_subfolder();
    s_fat[0] = 0x0FFFFFF8;
    s_fat[1] = 0x0FFFFFFF;
    /* The root folder is cluster 2; the two levels below it are written after their contents */
    s_fat[2] = 0x0FFFFFFF;
    s_next = 3;
    uint8_t* text = calloc(1, strlen(config) + SECTOR);
    if (!text) die("not enough memory");
    memcpy(text, config, strlen(config));
    fat_name(g, "GRUB    CFG", 0x20, clusters(text, strlen(config)), (uint32_t)strlen(config));
    if (efi) fat_name(b, "BOOTX64 EFI", 0x20, clusters(efi, efi_size), (uint32_t)efi_size);
    else printf("Without bootx64.efi: this disk will start through BIOS, not through UEFI.\n");
    fat_name(c, "MYOS    BIN", 0x20, clusters(kernel, kernel_size), (uint32_t)kernel_size);
    /* A folder and the one in it point to each other: the outer one gets the place after the inner one */
    const uint32_t boot_dir = s_next + 1, efi_dir = s_next + 3;
    fat_name(c, "GRUB       ", 0x10, close_folder(g, boot_dir), 0);
    fat_name(root, "MYOSBOOT   ", 0x08, 0, 0);
    fat_name(root, "BOOT       ", 0x10, close_folder(c, 0), 0);
    fat_name(a, "BOOT       ", 0x10, close_folder(b, efi_dir), 0);
    fat_name(root, "EFI        ", 0x10, close_folder(a, 0), 0);
    put(ESP_START + FAT_RESERVED + 2 * FAT_SECTORS, root->data, SECTOR);

    memcpy(s + 3, "MYOS    ", 8);
    set16(s + 11, SECTOR);
    s[13] = 1;
    set16(s + 14, FAT_RESERVED);
    s[16] = 2;
    s[21] = 0xF8;
    set16(s + 24, 63);
    set16(s + 26, 255);
    set32(s + 28, ESP_START);
    set32(s + 32, ESP_SIZE);
    set32(s + 36, FAT_SECTORS);
    set32(s + 44, 2);
    set16(s + 48, 1);
    set16(s + 50, 6);
    s[64] = 0x80;
    s[66] = 0x29;
    random_bytes(s + 67, 4);
    memcpy(s + 71, "MYOSBOOT   FAT32   ", 19);
    s[510] = 0x55;
    s[511] = 0xAA;
    put(ESP_START, s, SECTOR);
    put(ESP_START + 6, s, SECTOR);
    memset(s, 0, SECTOR);
    set32(s, 0x41615252);
    set32(s + 484, 0x61417272);
    set32(s + 488, ESP_SIZE - FAT_RESERVED - 2 * FAT_SECTORS - (s_next - 2));
    set32(s + 492, s_next);
    set32(s + 508, 0xAA550000);
    put(ESP_START + 1, s, SECTOR);
    put(ESP_START + 7, s, SECTOR);
    put(ESP_START + FAT_RESERVED, s_fat, sizeof(s_fat)); /* numbers are little-endian here as there */
    put(ESP_START + FAT_RESERVED + FAT_SECTORS, s_fat, sizeof(s_fat));
    free(root); free(a); free(b); free(c); free(g); free(text); free(kernel); free(efi);
}

static void write_loader(const char* files) {
    size_t size;
    uint8_t* core = load(files, "core.img", &size);
    if (size > BIOS_SIZE * SECTOR || size < 2 * SECTOR) die("core.img has a wrong size");
    set64(core + 0x1F4, BIOS_START + 1); /* its first sector loads the rest, and has to know where that is */
    set16(core + 0x1FC, (uint32_t)((size + SECTOR - 1) / SECTOR - 1));
    put(BIOS_START, core, (size + SECTOR - 1) / SECTOR * SECTOR);
    free(core);
}

/* ---- files --------------------------------------------------------------- */

static char s_skip[32][128];
static int s_skips;

/* Places in the running system that are not files of it */
static void find_mounts(void) {
    char line[512], path[256];
    FILE* f = fopen("/proc/mounts", "r");
    while (f && fgets(line, sizeof(line), f))
        if (sscanf(line, "%*s %255s", path) == 1 && strcmp(path, "/") != 0 && s_skips < 30 && strlen(path) < 128) strcpy(s_skip[s_skips++], path);
    if (f) fclose(f);
    strcpy(s_skip[s_skips++], "/tmp");
}

static int is_program(int fd) {
    char c[4] = "";
    const int yes = pread(fd, c, 4, 0) >= 2 && (memcmp(c, "\177ELF", 4) == 0 || memcmp(c, "#!", 2) == 0);
    return yes;
}

static void check(int rc, const char* path) {
    if (rc < 0) die("%s: %s", path, rc == -ENOSPC ? "the disk is too small" : strerror(-rc));
}

static void copy_attributes(mf_fs_t* fs, mf_sub_t* s, uint64_t ino, const struct stat* st, uint32_t mode, const char* path) {
    mf_inode_t i;
    memset(&i, 0, sizeof(i));
    i.mode = mode;
    i.uid = st->st_uid;
    i.gid = st->st_gid;
    i.mtime.sec = i.atime.sec = st->st_mtime;
    check(mf_setattr(fs, s, ino, &i, MF_SET_MODE | MF_SET_UID | MF_SET_GID | MF_SET_MTIME | MF_SET_ATIME), path);
}

/* path: of the source, its first `base` characters are not part of the name in the new system */
static void copy_folder(mf_fs_t* fs, mf_sub_t* s, uint64_t dir, char* path, size_t len, size_t base, int image) {
    for (int i = 0; i < s_skips && !image; i++) if (strcmp(path + base, s_skip[i]) == 0) return;
    DIR* d = opendir(len ? path : "/");
    if (!d) die("%s: %s", path, strerror(errno));
    for (struct dirent* e; (e = readdir(d)) != 0;) {
        struct stat st;
        uint64_t ino, there;
        uint8_t type;
        const size_t n = strlen(e->d_name);
        if (strcmp(e->d_name, ".") == 0 || strcmp(e->d_name, "..") == 0) continue;
        if (len + n + 2 > PATH_SIZE) die("%s: the path is too long", path);
        path[len] = '/';
        memcpy(path + len + 1, e->d_name, n + 1);
        if (lstat(path, &st) != 0) die("%s: %s", path, strerror(errno));
        if (mf_lookup(fs, s, dir, e->d_name, &there, &type) == 0) continue; /* FAT does not tell apart a and A */
        if (image) st.st_uid = st.st_gid = 0;
        if (S_ISDIR(st.st_mode)) {
            check(mf_create(fs, s, dir, e->d_name, st.st_mode, st.st_uid, st.st_gid, 0, &ino), path);
            copy_folder(fs, s, ino, path, len + 1 + n, base, image);
            path[len + 1 + n] = '\0';
            copy_attributes(fs, s, ino, &st, st.st_mode, path);
        } else if (S_ISLNK(st.st_mode)) {
            char target[2048];
            const ssize_t k = readlink(path, target, sizeof(target) - 1);
            if (k < 0) die("%s: %s", path, strerror(errno));
            target[k] = '\0';
            check(mf_create(fs, s, dir, e->d_name, S_IFLNK | 0777, st.st_uid, st.st_gid, target, &ino), path);
        } else if (S_ISREG(st.st_mode)) {
            int fd = open(path, O_RDONLY);
            if (fd < 0) die("%s: %s", path, strerror(errno));
            check(mf_create(fs, s, dir, e->d_name, S_IFREG | 0644, st.st_uid, st.st_gid, 0, &ino), path);
            uint64_t at = 0;
            for (ssize_t k; (k = read(fd, s_buf, BUF_SIZE)) != 0; at += (uint64_t)k) {
                if (k < 0) die("%s: %s", path, strerror(errno));
                const int64_t done = mf_write(fs, s, ino, at, s_buf, (uint32_t)k);
                if (done != k) check(done < 0 ? (int)done : -ENOSPC, path);
            }
            copy_attributes(fs, s, ino, &st, is_program(fd) ? 0755 : st.st_mode, path);
            close(fd);
            s_files++;
            s_bytes += at;
            if (s_files % 500 == 0) {
                printf("  %llu files, %llu MB\n", (unsigned long long)s_files, (unsigned long long)(s_bytes >> 20));
                fflush(stdout);
            }
        }
    }
    path[len] = '\0';
    closedir(d);
}

static uint64_t folder(mf_fs_t* fs, mf_sub_t* s, uint64_t dir, const char* name, uint32_t mode) {
    uint64_t ino;
    uint8_t type;
    if (mf_lookup(fs, s, dir, name, &ino, &type) == 0) return ino;
    check(mf_create(fs, s, dir, name, S_IFDIR | mode, 0, 0, 0, &ino), name);
    return ino;
}

static void write_root(const char* from, int image, uint64_t blocks, uint8_t uuid[16]) {
    const mf_dev_t dev = { 0, blocks, fs_read, fs_write, fs_flush, fs_now, 0 };
    mf_mkfs_t how;
    mf_fs_t* fs;
    mf_sub_t* s;
    char* path = calloc(1, PATH_SIZE);
    memset(&how, 0, sizeof(how));
    random_bytes(how.uuid, 16);
    random_bytes(how.hash_key, 16);
    memcpy(uuid, how.uuid, 16);
    int rc = mf_mkfs(&dev, &how);
    if (rc == 0) rc = mf_mount(&dev, 0, &fs);
    if (rc == 0) rc = mf_sub_find(fs, "root", &(uint64_t){ 0 });
    if (rc == 0) rc = mf_sub_get(fs, 1, &s);
    if (rc != 0 || !path) die("the file system cannot be made: %s", strerror(-rc));
    fs->clean_max = fs->dirty_max = 2048;
    size_t len = strlen(from);
    while (len > 0 && from[len - 1] == '/') len--;
    memcpy(path, from, len);
    if (len == 0 && !image) find_mounts();
    copy_folder(fs, s, MF_ROOT_INO, path, len, len, image);
    /* What the system mounts something on, and what it needs */
    static const char* const need[] = { "dev", "proc", "run", "tmp", "home", "etc", "var" };
    for (size_t i = 0; i < sizeof(need) / sizeof(*need); i++) folder(fs, s, MF_ROOT_INO, need[i], i == 3 ? 01777 : 0755);
    /* No two systems may start with the same random numbers */
    uint8_t seed[32];
    uint64_t lib = folder(fs, s, folder(fs, s, MF_ROOT_INO, "var", 0755), "lib", 0755), ino;
    uint8_t type;
    random_bytes(seed, sizeof(seed));
    if (mf_lookup(fs, s, lib, "random-seed", &ino, &type) != 0) check(mf_create(fs, s, lib, "random-seed", S_IFREG | 0600, 0, 0, 0, &ino), "random-seed");
    check((int)mf_write(fs, s, ino, 0, seed, sizeof(seed)), "random-seed");
    check(mf_commit(fs), "the file system");
    mf_unmount(fs);
    free(path);
}

/* ---- */

static int is_mounted(const char* disk) {
    char line[512];
    const size_t n = strlen(disk);
    FILE* f = fopen("/proc/mounts", "r");
    int found = 0;
    while (f && fgets(line, sizeof(line), f)) if (strncmp(line, disk, n) == 0 && strchr(" p0123456789", line[n])) found = 1;
    if (f) fclose(f);
    return found;
}

static int usage(void) {
    fprintf(stderr, "Usage: myos-install [-y] [--text] [--from FOLDER] [--boot FOLDER] DISK\n"
                    "Puts this MyOS on DISK, for example /dev/nvme0n1, so that it starts from there. All of DISK is overwritten.\n"
                    "  -y      do not ask\n"
                    "  --text  start with the command line instead of the desktop\n"
                    "  --from  take the files from here (default: the running system)\n"
                    "  --boot  kernel and boot loader (default: /boot)\n");
    return 2;
}

int main(int argc, char** argv) {
    const char *from = "/", *files = "/boot", *disk = 0;
    int yes = 0, text = 0, image = 0;
    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "-y") == 0) yes = 1;
        else if (strcmp(argv[i], "--text") == 0) text = 1;
        else if (strcmp(argv[i], "--from") == 0 && i + 1 < argc) from = argv[++i], image = 1;
        else if (strcmp(argv[i], "--boot") == 0 && i + 1 < argc) files = argv[++i];
        else if (argv[i][0] == '-' || disk) return usage();
        else disk = argv[i];
    }
    if (!disk) return usage();
    if (is_mounted(disk)) die("%s is in use", disk);
    s_disk = open(disk, O_RDWR);
    if (s_disk < 0) die("%s: %s", disk, strerror(errno));
    const off_t size = lseek(s_disk, 0, SEEK_END);
    s_sectors = size > 0 ? (uint64_t)size / SECTOR : 0;
    if (s_sectors < MIN_MB * 2048ULL) die("%s is too small: at least %u MB", disk, MIN_MB);
    s_buf = malloc(BUF_SIZE);
    if (!s_buf) die("not enough memory");
    if (!yes) {
        char answer[16] = "";
        printf("Everything on %s (%llu MB) will be lost. Type yes to go on: ", disk, (unsigned long long)(s_sectors / 2048));
        fflush(stdout);
        if (!fgets(answer, sizeof(answer), stdin) || strncmp(answer, "yes", 3) != 0) die("nothing was changed");
    }

    size_t n;
    uint8_t* boot = load(files, "boot.img", &n);
    free(load(files, "core.img", &n)); /* before anything is overwritten */
    free(load(files, "myos.bin", &n));
    const uint64_t blocks = (s_sectors - 2 - GPT_SECTORS - ROOT_START + 1) / (MF_BLOCK / SECTOR);
    uint8_t uuid[16];
    char id[33], config[1024];
    /* The old partition table goes first, both copies */
    memset(s_buf, 0, (2 + GPT_SECTORS) * SECTOR);
    put(0, s_buf, (2 + GPT_SECTORS) * SECTOR);
    put(s_sectors - 1 - GPT_SECTORS, s_buf, (1 + GPT_SECTORS) * SECTOR);

    printf("Copying the files...\n");
    fflush(stdout);
    write_root(from, image, blocks, uuid);
    for (int i = 0; i < 16; i++) snprintf(id + 2 * i, 3, "%02x", uuid[i]);
    snprintf(config, sizeof(config),
             "set timeout=2\nset default=%d\ninsmod all_video\nset gfxpayload=1024x768x32\n"
             "menuentry \"MyOS\" {\n  multiboot2 /boot/myos.bin mode=desktop root=UUID=%s\n  boot\n}\n"
             "menuentry \"MyOS (command line)\" {\n  multiboot2 /boot/myos.bin mode=text root=UUID=%s\n  boot\n}\n"
             "menuentry \"MyOS, files as before the last commit\" {\n  multiboot2 /boot/myos.bin mode=text root=UUID=%s rootflags=rollback\n  boot\n}\n",
             text, id, id, id);
    printf("Writing the boot loader...\n");
    fflush(stdout);
    write_loader(files);
    write_boot_partition(files, config);
    if (fsync(s_disk) != 0) die("writing to the disk failed: %s", strerror(errno));
    write_table(boot, blocks * (MF_BLOCK / SECTOR));
    if (fsync(s_disk) != 0 || close(s_disk) != 0) die("writing to the disk failed: %s", strerror(errno));
    free(boot);
    printf("MyOS is installed on %s: %llu files, %llu MB. Restart the computer and start from this disk.\n", disk,
           (unsigned long long)s_files, (unsigned long long)(s_bytes >> 20));
    return 0;
}
