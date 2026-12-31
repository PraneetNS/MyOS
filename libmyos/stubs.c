#include "syscall.h"
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/time.h>
#include <sys/times.h>
#include <errno.h>
#include <unistd.h>
#include <string.h>
#include <fcntl.h>

struct kernel_stat {
    unsigned int k_dev;
    unsigned int k_ino;
    unsigned int k_mode;
    unsigned int k_nlink;
    unsigned int k_size;
    unsigned int k_blksize;
    unsigned int k_blocks;
    unsigned int k_atime;
    unsigned int k_mtime;
    unsigned int k_ctime;
};

static void translate_linux_stat64(const struct linux_stat64* ls, struct stat* st) {
    memset(st, 0, sizeof(*st));
    st->st_dev = (dev_t) ls->st_dev;
    st->st_ino = (ino_t) ls->st_ino;
    st->st_mode = (mode_t) ls->st_mode;
    st->st_nlink = (nlink_t) ls->st_nlink;
    st->st_uid = (uid_t) ls->st_uid;
    st->st_gid = (gid_t) ls->st_gid;
    st->st_rdev = (dev_t) ls->st_rdev;
    st->st_size = (off_t) ls->st_size;
    st->st_blksize = (blksize_t) ls->st_blksize;
    st->st_blocks = (blkcnt_t) ls->st_blocks;
    st->st_atim.tv_sec = ls->st_atim.tv_sec;
    st->st_atim.tv_nsec = ls->st_atim.tv_nsec;
    st->st_mtim.tv_sec = ls->st_mtim.tv_sec;
    st->st_mtim.tv_nsec = ls->st_mtim.tv_nsec;
    st->st_ctim.tv_sec = ls->st_ctim.tv_sec;
    st->st_ctim.tv_nsec = ls->st_ctim.tv_nsec;
}

void _exit(int status) {
    __syscall1(SYS_EXIT, status);
    while (1) {
        __asm__ __volatile__ ("hlt");
    }
}

/* Kernel open flag constants (must match src/vfs.h) */
#define KERN_O_RDONLY    0x0000
#define KERN_O_WRONLY    0x0001
#define KERN_O_RDWR      0x0002
#define KERN_O_CREAT     0x0040
#define KERN_O_EXCL      0x0080
#define KERN_O_TRUNC     0x0200
#define KERN_O_APPEND    0x0400
#define KERN_O_NONBLOCK  0x4000
#define KERN_O_CLOEXEC   0x80000

/* Compile-time verification that Newlib headers define expected flag values */
_Static_assert(_FAPPEND    == 0x0008,  "Newlib _FAPPEND must be 0x0008");
_Static_assert(_FCREAT     == 0x0200,  "Newlib _FCREAT must be 0x0200");
_Static_assert(_FTRUNC     == 0x0400,  "Newlib _FTRUNC must be 0x0400");
_Static_assert(_FEXCL      == 0x0800,  "Newlib _FEXCL must be 0x0800");
_Static_assert(_FNONBLOCK  == 0x4000,  "Newlib _FNONBLOCK must be 0x4000");
_Static_assert(_FNOINHERIT == 0x40000, "Newlib _FNOINHERIT must be 0x40000");

_Static_assert(O_APPEND   == _FAPPEND,    "Newlib O_APPEND alias mismatch");
_Static_assert(O_CREAT    == _FCREAT,     "Newlib O_CREAT alias mismatch");
_Static_assert(O_TRUNC    == _FTRUNC,     "Newlib O_TRUNC alias mismatch");
_Static_assert(O_EXCL     == _FEXCL,      "Newlib O_EXCL alias mismatch");
_Static_assert(O_NONBLOCK == _FNONBLOCK,  "Newlib O_NONBLOCK alias mismatch");
_Static_assert(O_CLOEXEC  == _FNOINHERIT, "Newlib O_CLOEXEC alias mismatch");

static int translate_open_flags(int flags) {
    int kflags = 0;
    int acc = flags & 3; /* O_RDONLY, O_WRONLY, O_RDWR */
    kflags |= acc;

    /* Newlib -> Kernel flags */
    if (flags & _FCREAT)     kflags |= KERN_O_CREAT;
    if (flags & _FEXCL)      kflags |= KERN_O_EXCL;
    if (flags & _FTRUNC)     kflags |= KERN_O_TRUNC;
    if (flags & _FAPPEND)    kflags |= KERN_O_APPEND;
    if (flags & _FNONBLOCK)  kflags |= KERN_O_NONBLOCK;
    if (flags & _FNOINHERIT) kflags |= KERN_O_CLOEXEC;

    return kflags;
}

int _open(const char *file, int flags, int mode) {
    int kflags = translate_open_flags(flags);
    int ret = __syscall3(SYS_OPEN, (long)file, kflags, mode);
    return __check_syscall_err(ret);
}

int _close(int fd) {
    int ret = __syscall1(SYS_CLOSE, fd);
    return __check_syscall_err(ret);
}

_READ_WRITE_RETURN_TYPE _read(int fd, void *buf, size_t count) {
    int ret = __syscall3(SYS_READ, fd, (long)buf, count);
    return __check_syscall_err(ret);
}

_READ_WRITE_RETURN_TYPE _write(int fd, const void *buf, size_t count) {
    int ret = __syscall3(SYS_WRITE, fd, (long)buf, count);
    return __check_syscall_err(ret);
}

off_t _lseek(int fd, off_t offset, int whence) {
    long ret = __syscall3(SYS_LSEEK, fd, offset, whence); /* positions have 64 bits */
    if (ret >= 0) return ret;
    errno = (int)-ret;
    return -1;
}

int _fstat(int fd, struct stat *st) {
    struct linux_stat64 ls;
    int ret = __syscall2(SYS_FSTAT, fd, (long)&ls);
    if (ret < 0) {
        errno = -ret;
        return -1;
    }
    translate_linux_stat64(&ls, st);
    return 0;
}

int _stat(const char *file, struct stat *st) {
    struct linux_stat64 ls;
    int ret = __syscall2(SYS_STAT, (long)file, (long)&ls);
    if (ret < 0) {
        errno = -ret;
        return -1;
    }
    translate_linux_stat64(&ls, st);
    return 0;
}

int _isatty(int fd) {
    /* Use ioctl TCGETS (0x5401) to check whether fd is a terminal */
    uint8_t termios_buf[128];
    int ret = __syscall3(SYS_IOCTL, fd, 0x5401, (long)termios_buf);
    if (ret == 0) return 1;
    errno = ENOTTY;
    return 0;
}

static void* s_current_brk = 0;

void *_sbrk(ptrdiff_t incr) {
    if (!s_current_brk) {
        long cur = __syscall1(SYS_BRK, 0);
        if (cur < 0) {
            errno = ENOMEM;
            return (void*)-1;
        }
        s_current_brk = (void*)cur;
    }
    if (incr == 0) return s_current_brk;

    void* target = (void*)((uintptr_t)s_current_brk + incr);
    long res = __syscall1(SYS_BRK, (long)target);
    if ((uintptr_t)res < (uintptr_t)target) {
        errno = ENOMEM;
        return (void*)-1;
    }
    void* old = s_current_brk;
    s_current_brk = (void*)res;
    return old;
}

int _kill(pid_t pid, int sig) {
    int ret = __syscall2(SYS_KILL, pid, sig);
    return __check_syscall_err(ret);
}

pid_t _getpid(void) {
    return (pid_t) __syscall0(SYS_GETPID);
}

int _link(const char *oldname, const char *newname) {
    (void) oldname;
    (void) newname;
    errno = ENOSYS;
    return -1;
}

int _unlink(const char *file) {
    int ret = __syscall1(SYS_UNLINK, (long)file);
    return __check_syscall_err(ret);
}

int _rename(const char *oldpath, const char *newpath) {
    int ret = __syscall2(SYS_RENAME, (long)oldpath, (long)newpath);
    return __check_syscall_err(ret);
}

pid_t _fork(void) {
    int ret = __syscall0(SYS_FORK);
    return __check_syscall_err(ret);
}

int _execve(const char *name, char *const argv[], char *const envp[]) {
    int ret = __syscall3(SYS_EXEC, (long)name, (long)argv, (long)envp);
    return __check_syscall_err(ret);
}

pid_t _wait(int *status) {
    int ret = __syscall3(SYS_WAITPID, -1, (long)status, 0);
    return __check_syscall_err(ret);
}

clock_t _times(struct tms *buf) {
    int ticks = __syscall0(SYS_TICKS);
    if (buf) {
        buf->tms_utime = ticks;
        buf->tms_stime = 0;
        buf->tms_cutime = 0;
        buf->tms_cstime = 0;
    }
    return (clock_t) ticks;
}

int _gettimeofday(struct timeval *tv, void *tz) {
    struct {
        uint32_t tv_sec;
        uint32_t tv_usec;
    } ktv;
    int ret = __syscall2(SYS_GETTIMEOFDAY, (long)&ktv, (long)tz);
    if (ret < 0) {
        return __check_syscall_err(ret);
    }
    if (tv) {
        tv->tv_sec = (time_t)ktv.tv_sec;
        tv->tv_usec = (suseconds_t)ktv.tv_usec;
    }
    return 0;
}

time_t time(time_t *tloc) {
    struct timeval tv;
    if (_gettimeofday(&tv, NULL) < 0) return (time_t)-1;
    if (tloc) *tloc = tv.tv_sec;
    return tv.tv_sec;
}

/* POSIX aliases for standard calls */
int open(const char *file, int flags, ...) {
    mode_t mode = 0;
    return _open(file, flags, mode);
}

int close(int fd) { return _close(fd); }
_READ_WRITE_RETURN_TYPE read(int fd, void *buf, size_t count) { return _read(fd, buf, count); }
_READ_WRITE_RETURN_TYPE write(int fd, const void *buf, size_t count) { return _write(fd, buf, count); }
off_t lseek(int fd, off_t offset, int whence) { return _lseek(fd, offset, whence); }
ssize_t pread(int fd, void *buf, size_t count, off_t offset) {
    int ret = __syscall4(SYS_PREAD64, fd, (long)buf, (long)count, offset);
    if (ret >= 0) return ret;
    errno = -ret;
    return -1;
}
ssize_t pwrite(int fd, const void *buf, size_t count, off_t offset) {
    int ret = __syscall4(SYS_PWRITE64, fd, (long)buf, (long)count, offset);
    if (ret >= 0) return ret;
    errno = -ret;
    return -1;
}
int fstat(int fd, struct stat *st) { return _fstat(fd, st); }
int stat(const char *file, struct stat *st) { return _stat(file, st); }
int isatty(int fd) { return _isatty(fd); }
void *sbrk(ptrdiff_t incr) { return _sbrk(incr); }
int kill(pid_t pid, int sig) { return _kill(pid, sig); }
pid_t getpid(void) { return _getpid(); }
int link(const char *oldname, const char *newname) { return _link(oldname, newname); }
int unlink(const char *file) { return _unlink(file); }
int rename(const char *oldpath, const char *newpath) { return _rename(oldpath, newpath); }
int fsync(int fd) {
    int ret = __syscall1(SYS_FSYNC, fd);
    if (ret >= 0) return 0;
    errno = -ret;
    return -1;
}
pid_t fork(void) { return _fork(); }
int execve(const char *name, char *const argv[], char *const envp[]) { return _execve(name, argv, envp); }
pid_t wait(int *status) { return _wait(status); }
clock_t times(struct tms *buf) { return _times(buf); }
int gettimeofday(struct timeval *tv, void *tz) { return _gettimeofday(tv, tz); }
