/* umount - detach a file system */
#include <stdio.h>
#include <string.h>
#include <errno.h>
#include <sys/mount.h>

int main(int argc, char** argv) {
    if (argc != 2) {
        fprintf(stderr, "Usage: umount <directory>\n");
        return 2;
    }
    if (umount(argv[1]) != 0) {
        fprintf(stderr, "umount: %s: %s\n", argv[1], errno == EINVAL ? "not a mounted file system" : strerror(errno));
        return 1;
    }
    return 0;
}
