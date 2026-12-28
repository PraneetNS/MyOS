#include "libc.h"

/* 0, or 1 when the input could not be read to its end */
static int cat_fd(int fd) {
    char buf[256];
    int n;
    while ((n = read(fd, buf, sizeof(buf))) != 0) {
        if (n < 0) {
            if (n == -4 /* -EINTR */) continue;
            const char* err = "cat: read error\n";
            write(2, err, strlen(err));
            return 1;
        }
        write(1, buf, (unsigned int) n);
    }
    return 0;
}

int main(int argc, char** argv) {
    if (argc < 2) {
        return cat_fd(0);
    }
    int failed = 0;

    for (int i = 1; i < argc; i++) {
        int fd = open(argv[i], O_RDONLY, 0);
        if (fd < 0) {
            const char* err1 = "cat: ";
            const char* err2 = ": No such file or directory\n";
            write(1, err1, strlen(err1));
            write(1, argv[i], strlen(argv[i]));
            write(1, err2, strlen(err2));
            failed = 1;
            continue;
        }
        failed |= cat_fd(fd);
        close(fd);
    }
    return failed;
}
