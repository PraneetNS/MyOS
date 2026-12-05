/* forktest.c -- proves SYS_FORK works with real Unix fork() semantics:
   ONE call to sys_fork() returns TWICE -- once in the parent (with the
   child's pid) and once in the child (with 0) -- because process_fork()
   duplicated this process's entire address space AND its exact CPU
   state at the moment of the call. Both copies resume at the exact
   same instruction, right after sys_fork() returns, with only the
   return value differing. */

#include "libc.h"

int main(int argc, char** argv) {
    (void) argc; (void) argv;
    char line[160];
    int n = snprintf(line, sizeof(line), "[forktest] pid %u: about to fork()...\n", (unsigned int) sys_getpid());
    if (n > 0) sys_write(1, line, (size_t) n);

    int result = sys_fork();

    if (result == 0) {
        /* This code runs in the CHILD -- a completely separate process,
           with its own copy of every page, that happens to have started
           life mid-way through this same function. */
        n = snprintf(line, sizeof(line), "[forktest] I am the CHILD, pid %u. My parent saw my pid as its return value.\n",
                     (unsigned int) sys_getpid());
        if (n > 0) sys_write(1, line, (size_t) n);
    } else if (result > 0) {
        /* This code runs in the ORIGINAL (parent) process. */
        n = snprintf(line, sizeof(line), "[forktest] I am the PARENT, pid %u. fork() gave me child pid %u.\n",
                     (unsigned int) sys_getpid(), (unsigned int) result);
        if (n > 0) sys_write(1, line, (size_t) n);
        int st = 0;
        waitpid(result, &st, 0);
    } else {
        const char* err = "[forktest] fork() failed!\n";
        sys_write(1, err, strlen(err));
    }

    n = snprintf(line, sizeof(line), "[forktest] pid %u exiting.\n", (unsigned int) sys_getpid());
    if (n > 0) sys_write(1, line, (size_t) n);
    sys_exit();

    for (;;) { }
}
