#include "libc.h"

int main(int argc, char** argv) {
    if (argc < 2) {
        const char* usage = "usage: rm <file...>\n";
        write(1, usage, strlen(usage));
        return 1;
    }

    int force = 0;
    int first_arg = 1;
    while (first_arg < argc && argv[first_arg][0] == '-' && argv[first_arg][1] != '\0') {
        if (strcmp(argv[first_arg], "--") == 0) {
            first_arg++;
            break;
        }
        for (int k = 1; argv[first_arg][k]; k++) {
            if (argv[first_arg][k] == 'f') force = 1;
        }
        first_arg++;
    }
    if (first_arg >= argc) {
        return force ? 0 : 1;
    }

    int status = 0;
    for (int i = first_arg; i < argc; i++) {
        int ret = unlink(argv[i]);
        if (ret != 0 && !force) {
            const char* err1 = "rm: cannot remove '";
            const char* err2 = "': No such file or directory\n";
            write(1, err1, strlen(err1));
            write(1, argv[i], strlen(argv[i]));
            write(1, err2, strlen(err2));
            status = 1;
        }
    }
    return status;
}
