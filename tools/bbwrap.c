/* Installed under the name of each BusyBox command, because FAT has no symbolic links */
#include <unistd.h>

int main(int argc, char **argv) {
    (void)argc;
    execv("/bin/busybox", argv); /* BusyBox picks the command from argv[0] */
    static const char msg[] = "cannot start /bin/busybox\n";
    write(2, msg, sizeof(msg) - 1);
    return 127;
}
