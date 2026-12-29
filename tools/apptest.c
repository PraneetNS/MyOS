/* A plain Linux program (musl-gcc -static) that tries to leave its MyOS app sandbox */
#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdio.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

static void report(const char *what, int ok) {
    printf("%s: %s\n", what, ok ? "ALLOWED" : "blocked");
}

int main(void) {
    char cwd[128] = "?";
    getcwd(cwd, sizeof(cwd));
    printf("APPTEST in %s\n", cwd);
    int fd = open("mine.txt", O_WRONLY | O_CREAT, 0644);
    report("own folder", fd >= 0 && write(fd, "x", 1) == 1);
    report("read /etc", open("/etc/init.conf", O_RDONLY) >= 0);
    report("read other home files", open("/home/demo.lua", O_RDONLY) >= 0);
    report("change its manifest", open("/home/apps/app-test.app", O_WRONLY) >= 0);
    report("trust itself", open("/etc/myos/trusted-apps", O_WRONLY | O_CREAT, 0644) >= 0);
    report("climb out", open("../../demo.lua", O_RDONLY) >= 0);
    struct sockaddr_in a = { .sin_family = AF_INET, .sin_port = htons(80) };
    inet_pton(AF_INET, "10.0.2.2", &a.sin_addr);
    int s = socket(AF_INET, SOCK_STREAM, 0);
    /* A refused connection would still mean that the network was reachable */
    report("network", s >= 0 && (connect(s, (struct sockaddr *)&a, sizeof(a)) == 0 || errno == ECONNREFUSED));
    report("kill init", kill(1, 0) == 0);
    puts("APPTEST done");
    return 0;
}
