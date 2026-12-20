#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <string.h>
#include <unistd.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <netinet/in.h>
#include <arpa/inet.h>
#include <agent.h>
#include <flow.h>

#define CHECK(condition) do { \
    if (!(condition)) { printf("FLOW_FAIL line=%d %s errno=%d\n", __LINE__, #condition, errno); exit(1); } \
} while (0)

static void expect_labels(int fd, flow_labels_t expected) {
    flow_labels_t actual = 0;
    CHECK(flow_query(fd, &actual) == 0);
    if (actual != expected) {
        printf("FLOW_FAIL labels fd=%d expected=%08x actual=%08x\n", fd, expected, actual);
        exit(1);
    }
}

static void wait_ok(pid_t child) {
    int status = 0;
    CHECK(waitpid(child, &status, 0) == child);
    CHECK(WIFEXITED(status) && WEXITSTATUS(status) == 0);
}

static void test_ipc(int use_socket) {
    int fds[2];
    CHECK((use_socket ? socketpair(AF_UNIX, SOCK_STREAM, 0, fds) : pipe(fds)) == 0);
    pid_t producer = fork();
    CHECK(producer >= 0);
    if (producer == 0) {
        close(fds[0]);
        CHECK(flow_add(FLOW_SECRET) == 0);
        CHECK(write(fds[1], "x", 1) == 1);
        _exit(0);
    }
    close(fds[1]);
    wait_ok(producer);
    expect_labels(-1, 0);
    expect_labels(fds[0], FLOW_SECRET);
    char ch;
    CHECK(read(fds[0], &ch, 1) == 1 && ch == 'x');
    expect_labels(-1, FLOW_SECRET);
    close(fds[0]);
}

static void test_pipe(void) { test_ipc(0); }
static void test_socket(void) { test_ipc(1); }

static void test_tmpfs_mode(int use_mmap) {
    const char* path = "/dev/shm/flowtest";
    unlink(path);
    int fd = open(path, O_CREAT | O_EXCL | O_RDWR, 0600);
    CHECK(fd >= 0);
    pid_t producer = fork();
    CHECK(producer >= 0);
    if (producer == 0) {
        CHECK(flow_add(FLOW_UNTRUSTED_FILE) == 0);
        CHECK(write(fd, "x", 1) == 1);
        _exit(0);
    }
    wait_ok(producer);
    close(fd);
    fd = open(path, O_RDONLY);
    CHECK(fd >= 0);
    expect_labels(-1, 0);
    expect_labels(fd, FLOW_UNTRUSTED_FILE);
    if (use_mmap) {
        char* page = mmap(NULL, 4096, PROT_READ, MAP_PRIVATE, fd, 0);
        CHECK(page != MAP_FAILED);
        expect_labels(-1, FLOW_UNTRUSTED_FILE);
        CHECK(page[0] == 'x');
        CHECK(munmap(page, 4096) == 0);
    } else {
        char ch;
        CHECK(read(fd, &ch, 1) == 1 && ch == 'x');
    }
    expect_labels(-1, FLOW_UNTRUSTED_FILE);
    close(fd);
    CHECK(unlink(path) == 0);
}

static void test_tmpfs(void) { test_tmpfs_mode(0); }
static void test_mmap(void) {
    pid_t child = fork();
    CHECK(child >= 0);
    if (child == 0) {
        int fd = open("/home/untrusted/flow-map", O_CREAT | O_EXCL | O_RDWR, 0600);
        CHECK(fd >= 0);
        CHECK(write(fd, "m", 1) == 1);
        expect_labels(-1, 0);
        char* page = mmap(NULL, 4096, PROT_READ, MAP_PRIVATE, fd, 0);
        CHECK(page != MAP_FAILED);
        expect_labels(-1, FLOW_UNTRUSTED_FILE);
        CHECK(page[0] == 'm');
        CHECK(munmap(page, 4096) == 0);
        close(fd);
        _exit(0);
    }
    wait_ok(child);
    test_tmpfs_mode(1);
}

static const char* persisted_path = "/home/flow-persist";
static const char* source_path = "/home/untrusted/flow-source";

static void test_fat_write(void) {
    int fd = open(persisted_path, O_CREAT | O_EXCL | O_RDWR, 0600);
    CHECK(fd >= 0);
    expect_labels(fd, 0);
    CHECK(flow_add(FLOW_PII) == 0);
    CHECK(write(fd, "x", 1) == 1);
    expect_labels(fd, FLOW_PII);
    sync();
    close(fd);
}

static void test_fat_read(void) {
    int fd = open(source_path, O_CREAT | O_EXCL | O_RDWR, 0600);
    CHECK(fd >= 0);
    CHECK(write(fd, "r", 1) == 1);
    close(fd);
    fd = open(source_path, O_RDONLY);
    CHECK(fd >= 0);
    expect_labels(fd, FLOW_UNTRUSTED_FILE);
    expect_labels(-1, 0);
    char value;
    CHECK(read(fd, &value, 1) == 1 && value == 'r');
    expect_labels(-1, FLOW_UNTRUSTED_FILE);
    close(fd);
}

static void test_fat_rename(void) {
    const char* old_path = "/home/untrusted/flow-rename";
    const char* new_path = "/home/flow-renamed";
    int fd = open(old_path, O_CREAT | O_EXCL | O_RDWR, 0600);
    CHECK(fd >= 0);
    CHECK(write(fd, "m", 1) == 1);
    expect_labels(fd, FLOW_UNTRUSTED_FILE);
    CHECK(rename(old_path, new_path) == 0);
    expect_labels(fd, FLOW_UNTRUSTED_FILE);
    close(fd);
    fd = open(new_path, O_RDONLY);
    CHECK(fd >= 0);
    expect_labels(fd, FLOW_UNTRUSTED_FILE);
    close(fd);
}

static void test_fork_exec(void) {
    CHECK(flow_add(FLOW_PII) == 0);
    CHECK(flow_add(FLOW_MODEL_OUTPUT) == 0);
    CHECK(flow_add(0) == 0);
    expect_labels(-1, FLOW_PII | FLOW_MODEL_OUTPUT);
    pid_t child = fork();
    CHECK(child >= 0);
    if (child == 0) {
        expect_labels(-1, FLOW_PII | FLOW_MODEL_OUTPUT);
        execl("/bin/flowtest.elf", "flowtest", "exec-child", (char*)NULL);
        _exit(99);
    }
    wait_ok(child);
}

static void test_loopback(void) {
    int receiver = socket(AF_INET, SOCK_DGRAM, 0);
    CHECK(receiver >= 0);
    struct sockaddr_in addr = {0};
    addr.sin_family = AF_INET;
    addr.sin_port = htons(12346);
    addr.sin_addr.s_addr = htonl(0x7f000001);
    CHECK(bind(receiver, (struct sockaddr*)&addr, sizeof(addr)) == 0);
    int sender = socket(AF_INET, SOCK_DGRAM, 0);
    CHECK(sender >= 0);
    CHECK(sendto(sender, "a", 1, 0, (struct sockaddr*)&addr, sizeof(addr)) == 1);
    char ch;
    CHECK(recv(receiver, &ch, 1, 0) == 1 && ch == 'a');
    expect_labels(receiver, 0);
    expect_labels(-1, 0);
    pid_t child = fork();
    CHECK(child >= 0);
    if (child == 0) {
        CHECK(flow_add(FLOW_PII) == 0);
        CHECK(sendto(sender, "b", 1, 0, (struct sockaddr*)&addr, sizeof(addr)) == 1);
        _exit(0);
    }
    wait_ok(child);
    expect_labels(-1, 0);
    expect_labels(receiver, FLOW_PII);
    CHECK(recv(receiver, &ch, 1, 0) == 1 && ch == 'b');
    expect_labels(-1, FLOW_PII);
    close(sender);
    close(receiver);
}

static void check_network_label(flow_labels_t label, int deny_connect, int deny_sendto) {
    agent_caps_t caps = {0};
    agent_budget_t budget = {0};
    caps.mask = CAP_NET_RAW_INET;
    int id = agent_create("flow-network", &caps, &budget);
    CHECK(id > 0);
    pid_t child = fork();
    CHECK(child >= 0);
    if (child == 0) {
        CHECK(agent_attach(id) == 0);
        int fd = socket(AF_INET, SOCK_DGRAM, 0);
        CHECK(fd >= 0);
        CHECK(flow_add(label) == 0);
        struct sockaddr_in addr = {0};
        addr.sin_family = AF_INET;
        addr.sin_port = htons(12345);
        addr.sin_addr.s_addr = htonl(0x7f000001);
        if (deny_connect) {
            CHECK(connect(fd, (struct sockaddr*)&addr, sizeof(addr)) == -1 && errno == EACCES);
        } else
            CHECK(connect(fd, (struct sockaddr*)&addr, sizeof(addr)) == 0);
        if (deny_sendto) {
            CHECK(sendto(fd, "x", 1, 0, (struct sockaddr*)&addr, sizeof(addr)) == -1 && errno == EACCES);
        } else
            CHECK(sendto(fd, "x", 1, 0, (struct sockaddr*)&addr, sizeof(addr)) == 1);
        if (deny_connect && deny_sendto)
            CHECK(write(fd, "x", 1) == -1 && errno == EACCES);
        close(fd);
        _exit(0);
    }
    wait_ok(child);
    CHECK(agent_kill(id) == 0);
}

static void test_network(void) { check_network_label(FLOW_SECRET, 1, 1); }

static int exec_agent(void) {
    agent_caps_t caps = {0};
    agent_budget_t budget = {0};
    caps.mask = CAP_EXEC | CAP_FS_READ;
    caps.num_exec = 2;
    strcpy(caps.exec[0].prefix, "/bin");
    strcpy(caps.exec[1].prefix, "/home/untrusted");
    caps.num_fs_read = 1;
    strcpy(caps.fs_read[0].prefix, "/home/untrusted");
    int id = agent_create("flow-exec", &caps, &budget);
    CHECK(id > 0);
    return id;
}

static void wait_exit(pid_t child, int expected) {
    int status;
    CHECK(waitpid(child, &status, 0) == child);
    CHECK(WIFEXITED(status) && WEXITSTATUS(status) == expected);
}

static void test_exec_sink(void) {
    const char* labeled_exe = "/home/untrusted/flow-exec.elf";
    int src = open("/bin/true", O_RDONLY);
    int dest = open(labeled_exe, O_CREAT | O_EXCL | O_WRONLY, 0700);
    CHECK(src >= 0 && dest >= 0);
    char buf[4096];
    int count;
    while ((count = read(src, buf, sizeof(buf))) > 0)
        CHECK(write(dest, buf, count) == count);
    CHECK(count == 0);
    close(src);
    close(dest);
    int id = exec_agent();
    for (int variant = 0; variant < 3; ++variant) {
        pid_t child = fork();
        CHECK(child >= 0);
        if (child == 0) {
            CHECK(agent_attach(id) == 0);
            if (variant == 1) CHECK(flow_add(FLOW_UNTRUSTED_FILE) == 0);
            execl(variant == 2 ? labeled_exe : "/bin/true", "true", (char*)NULL);
            CHECK(variant != 0 && errno == EACCES);
            expect_labels(-1, FLOW_UNTRUSTED_FILE);
            _exit(77);
        }
        wait_exit(child, variant == 0 ? 0 : 77);
    }
    CHECK(agent_kill(id) == 0);
}

static void test_exec_mmap(void) {
    const char* path = "/home/untrusted/flow-exec-map";
    int fd = open(path, O_CREAT | O_EXCL | O_RDWR, 0600);
    CHECK(fd >= 0);
    CHECK(write(fd, "x", 1) == 1);
    close(fd);
    int id = exec_agent();
    pid_t child = fork();
    CHECK(child >= 0);
    if (child == 0) {
        CHECK(agent_attach(id) == 0);
        fd = open(path, O_RDONLY);
        CHECK(fd >= 0);
        expect_labels(-1, 0);
        void* page = mmap(NULL, 4096, PROT_READ | PROT_EXEC, MAP_PRIVATE, fd, 0);
        CHECK(page == MAP_FAILED && errno == EACCES);
        close(fd);
        _exit(0);
    }
    wait_ok(child);
    CHECK(agent_kill(id) == 0);
}

static void test_exec_mprotect(void) {
    int id = exec_agent();
    pid_t child = fork();
    CHECK(child >= 0);
    if (child == 0) {
        CHECK(agent_attach(id) == 0);
        void* page = mmap(NULL, 4096, PROT_READ | PROT_WRITE,
                          MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        CHECK(page != MAP_FAILED);
        CHECK(flow_add(FLOW_UNTRUSTED_FILE) == 0);
        CHECK(mprotect(page, 4096, PROT_READ | PROT_EXEC) == -1 && errno == EACCES);
        CHECK(munmap(page, 4096) == 0);
        _exit(0);
    }
    wait_ok(child);
    CHECK(agent_kill(id) == 0);
}

static int run(const char* name, void (*test)(void)) {
    pid_t child = fork();
    CHECK(child >= 0);
    if (child == 0) { test(); _exit(0); }
    int status = 0;
    CHECK(waitpid(child, &status, 0) == child);
    int failed = !WIFEXITED(status) || WEXITSTATUS(status) != 0;
    printf("FLOW_ROW_%s %s\n", failed ? "FAIL" : "PASS", name);
    fflush(stdout);
    return failed;
}

int main(int argc, char** argv) {
    if (argc == 2 && !strcmp(argv[1], "policy-syscall")) {
        check_network_label(1U << 10, 0, 1);
        puts("FLOW_CUSTOM_POLICY_SYSCALL_PASS");
        return 0;
    }
    if (argc == 2 && (!strcmp(argv[1], "policy-deny") || !strcmp(argv[1], "policy-allow"))) {
        int denied = !strcmp(argv[1], "policy-deny");
        check_network_label(1U << 9, denied, denied);
        printf("FLOW_CUSTOM_POLICY_%s_PASS\n", denied ? "DENY" : "ALLOW");
        return 0;
    }
    if (argc == 2 && !strcmp(argv[1], "persist-check")) {
        expect_labels(-1, 0);
        int fd = open(persisted_path, O_RDONLY);
        CHECK(fd >= 0);
        expect_labels(fd, FLOW_PII);
        char value;
        CHECK(read(fd, &value, 1) == 1 && value == 'x');
        expect_labels(-1, FLOW_PII);
        close(fd);
        puts("FLOW_FILE_REBOOT_PASS");
        return 0;
    }
    if (argc == 2 && !strcmp(argv[1], "exec-child")) {
        expect_labels(-1, FLOW_PII | FLOW_MODEL_OUTPUT);
        return 0;
    }
    expect_labels(-1, 0);
    int failures = 0;
    failures += run("pipe", test_pipe);
    failures += run("unix-socket", test_socket);
    failures += run("tmpfs-reopen-read", test_tmpfs);
    failures += run("tmpfs-mmap", test_mmap);
    failures += run("fork-exec-monotonic", test_fork_exec);
    failures += run("loopback-provenance", test_loopback);
    failures += run("secret-network-sink", test_network);
    failures += run("fat-write", test_fat_write);
    failures += run("fat-read", test_fat_read);
    failures += run("fat-rename", test_fat_rename);
    failures += run("exec-taint", test_exec_sink);
    failures += run("exec-mmap", test_exec_mmap);
    failures += run("exec-mprotect", test_exec_mprotect);
    if (failures == 0) printf("FLOW_ALL_PASSED\n");
    return failures != 0;
}
