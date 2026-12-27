/* mount - attach a disk, partition or image file to a directory */
#include <stdio.h>
#include <string.h>
#include <errno.h>
#include <sys/mount.h>

static int show(const char* path) {
    char line[256];
    FILE* f = fopen(path, "r");
    if (!f) return 1;
    while (fgets(line, sizeof(line), f)) fputs(line, stdout);
    fclose(f);
    return 0;
}

int main(int argc, char** argv) {
    const char *type = NULL, *options = NULL, *args[2];
    unsigned long flags = 0;
    int n = 0;
    if (argc == 1) return show("/proc/mounts");
    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "-t") == 0 && i + 1 < argc) type = argv[++i];
        else if (strcmp(argv[i], "-o") == 0 && i + 1 < argc) options = argv[++i];
        else if (strcmp(argv[i], "-r") == 0) flags |= MS_RDONLY;
        else if (argv[i][0] != '-' && n < 2) args[n++] = argv[i];
        else n = 3;
    }
    if (n != 2) {
        fprintf(stderr, "Usage: mount [-t type] [-r] [-o options] <disk or image file> <directory>\n"
                        "       mount            list mounts\n"
                        "Disks are in /proc/partitions, types in /proc/filesystems.\n");
        return 2;
    }
    if (options && (strcmp(options, "ro") == 0 || strncmp(options, "ro,", 3) == 0)) flags |= MS_RDONLY;
    if (mount(args[0], args[1], type, flags, options) != 0) {
        fprintf(stderr, "mount: %s on %s: %s\n", args[0], args[1],
                errno == EINVAL ? "unknown or damaged file system" : errno == ENODEV ? "no such disk or file system type" : strerror(errno));
        return 1;
    }
    return 0;
}
