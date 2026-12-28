/* startdesktop - run the window manager and the desktop shell, and restart the shell if it stops */
#include <stdio.h>
#include <stdbool.h>
#include <signal.h>
#include <unistd.h>
#include <sys/stat.h>
#include <sys/wait.h>

static volatile sig_atomic_t s_stop;

static void on_stop(int sig) {
    (void)sig;
    s_stop = 1;
}

static pid_t start(const char* path, const char* arg) {
    pid_t pid = fork();
    if (pid == 0) {
        execl(path, path, arg, (char*)NULL);
        perror(path);
        _exit(127);
    }
    return pid;
}

int main(void) {
    signal(SIGINT, on_stop);
    signal(SIGTERM, on_stop);
    unlink("/run/display.sock"); /* left over when a window manager was killed */
    pid_t wm = start("/bin/wm.elf", NULL), shell = -1;
    start("/bin/netctl", "up"); /* ends by itself */
    struct stat st;
    for (int i = 0; i < 100 && stat("/run/display.sock", &st) != 0; i++) usleep(50000);

    while (wm > 0 && !s_stop) {
        if (shell <= 0) shell = start("/bin/desktop.elf", NULL);
        int status;
        pid_t done = waitpid(-1, &status, WNOHANG);
        if (done == wm) wm = -1;
        else if (done == shell) shell = -1;
        if (done <= 0 || done != wm) usleep(500000);
    }
    if (shell > 0) kill(shell, SIGTERM);
    if (wm > 0) kill(wm, SIGTERM);
    while (wait(NULL) > 0) { }
    return 0;
}
