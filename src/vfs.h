#ifndef VFS_H
#define VFS_H

#include <stdint.h>
#include "errno.h"
#include "config.h"

typedef enum {
    VNODE_FILE = 1,
    VNODE_DIR,
    VNODE_CONSOLE,
    VNODE_PIPE
} vnode_type_t;

typedef enum {
    OPEN_FILE_NONE = 0,
    OPEN_FILE_VNODE,
    OPEN_FILE_CONSOLE,
    OPEN_FILE_PIPE,
    OPEN_FILE_SOCKET,
    OPEN_FILE_EPOLL,
    OPEN_FILE_EVENTFD,
    OPEN_FILE_TIMERFD,
    OPEN_FILE_SIGNALFD
} open_file_type_t;

/* Open flags */
#define O_ACCMODE   0x0003
#define O_RDONLY    0x0000
#define O_WRONLY    0x0001
#define O_RDWR      0x0002
#define O_CREAT     0x0040
#define O_EXCL      0x0080
#define O_TRUNC     0x0200
#define O_APPEND    0x0400
#define O_NONBLOCK  0x4000
#define O_NONBLOCK_LINUX 0x0800
#define O_DIRECTORY 0x10000
#define O_NOFOLLOW  0x20000
#define O_CLOEXEC   0x80000

#define FD_CLOEXEC  1

#define F_DUPFD         0
#define F_GETFD         1
#define F_SETFD         2
#define F_GETFL         3
#define F_SETFL         4
#define F_GETLK         5
#define F_SETLK         6
#define F_SETLKW        7
#define F_OFD_GETLK     36
#define F_OFD_SETLK     37
#define F_OFD_SETLKW    38
#define F_DUPFD_CLOEXEC 1030

#define F_RDLCK         0
#define F_WRLCK         1
#define F_UNLCK         2

struct linux_flock {
    int16_t l_type;
    int16_t l_whence;
    int64_t l_start;
    int64_t l_len;
    int32_t l_pid;
};

#define AT_FDCWD            (-100)
#define AT_SYMLINK_NOFOLLOW 0x100
#define AT_REMOVEDIR        0x200
#define AT_SYMLINK_FOLLOW   0x400
#define AT_EMPTY_PATH       0x1000

/* Seek constants */
#define SEEK_SET    0
#define SEEK_CUR    1
#define SEEK_END    2

/* File modes */
#define S_IFMT      0xF000
#define S_IFSOCK    0xC000
#define S_IFLNK     0xA000
#define S_IFREG     0x8000
#define S_IFBLK     0x6000
#define S_IFDIR     0x4000
#define S_IFCHR     0x2000
#define S_IFIFO     0x1000

#define S_ISSOCK(m) (((m) & S_IFMT) == S_IFSOCK)
#define S_ISLNK(m)  (((m) & S_IFMT) == S_IFLNK)
#define S_ISREG(m)  (((m) & S_IFMT) == S_IFREG)
#define S_ISBLK(m)  (((m) & S_IFMT) == S_IFBLK)
#define S_ISDIR(m)  (((m) & S_IFMT) == S_IFDIR)
#define S_ISCHR(m)  (((m) & S_IFMT) == S_IFCHR)
#define S_ISFIFO(m) (((m) & S_IFMT) == S_IFIFO)

struct stat {
    uint32_t st_dev;
    uint32_t st_mode;
    uint64_t st_ino;
    uint64_t st_size;
    uint64_t st_blocks;     /* of 512 bytes */
    uint32_t st_nlink;
    uint32_t st_blksize;
    uint32_t st_uid;
    uint32_t st_gid;
    uint32_t st_atime;
    uint32_t st_mtime;
    uint32_t st_ctime;
    uint32_t st_atime_nsec;
    uint32_t st_mtime_nsec;
    uint32_t st_ctime_nsec;
};

struct timeval {
    int64_t tv_sec;
    int64_t tv_usec;
};

#ifndef _STRUCT_TIMESPEC
#define _STRUCT_TIMESPEC
struct timespec {
    int64_t tv_sec;
    int64_t tv_nsec;
};
#endif

struct timezone {
    int tz_minuteswest;
    int tz_dsttime;
};

#define UTIME_NOW       0x3FFFFFFF
#define UTIME_OMIT      0x3FFFFFFE
#define XATTR_CREATE    1
#define XATTR_REPLACE   2
#define XATTR_NAME_MAX  255
#define XATTR_SIZE_MAX  65536
#define XATTR_LIST_MAX  65536

#define CLOCK_REALTIME  0
#define CLOCK_MONOTONIC 1

#ifndef NAME_MAX
#define NAME_MAX 255
#endif

#ifndef PATH_MAX
#define PATH_MAX CONFIG_PATH_MAX
#endif

struct dirent {
    uint64_t d_ino;
    uint64_t d_next; /* set by drivers whose positions are not counted up: see readdir in filesystem.h */
    char d_name[NAME_MAX + 1];
    uint32_t d_type; /* 1 = file, 2 = dir */
    uint64_t d_size;
    uint32_t d_link; /* symbolic link: 0 = not known, 1 = yes, 2 = no */
};

typedef struct vnode vnode_t;
typedef struct vma vma_t;
struct process;

#define POLLIN      0x0001
#define POLLPRI     0x0002
#define POLLOUT     0x0004
#define POLLERR     0x0008
#define POLLHUP     0x0010
#define POLLNVAL    0x0020

struct pollfd {
    int   fd;
    short events;
    short revents;
};

/*
 * For drivers that count positions in 32 bits: the first line of an operation. It declares
 * `name`; positions of 4 GB and more return `beyond` (0 for reading: the end, -EFBIG for writing).
 */
#define FS_POS32(name, pos, beyond) \
    if ((pos) > 0xFFFFFFFFULL) return (beyond); \
    uint32_t name = (uint32_t)(pos)

struct fs_ops {
    int (*lookup)(struct vnode* dir, const char* name, struct vnode** out);
    int (*read)(struct vnode* node, uint64_t offset, uint8_t* buf, uint32_t count);
    int (*write)(struct vnode* node, uint64_t offset, const uint8_t* buf, uint32_t count);
    int (*create)(struct vnode* dir, const char* name, struct vnode** out);
    int (*mkdir)(struct vnode* dir, const char* name, struct vnode** out);
    int (*unlink)(struct vnode* dir, const char* name);
    int (*rmdir)(struct vnode* dir, const char* name);
    int (*rename)(struct vnode* old_dir, const char* old_name, struct vnode* new_dir, const char* new_name);
    int (*readdir)(struct vnode* dir, uint64_t index, struct dirent* entry);
    int (*truncate)(struct vnode* node, uint64_t length);
    int (*stat)(struct vnode* node, struct stat* st);
    int (*mmap)(struct vnode* node, struct vma* vma);
    int (*ioctl)(struct vnode* node, unsigned long req, void* argp);
    short (*poll)(struct vnode* node, short events, void** chan_out);
    int (*cleanup)(struct vnode* node);
    int (*symlink)(struct vnode* dir, const char* name, const char* target); /* optional; else a MYOSLNK file */
    int (*link)(struct vnode* dir, const char* name, struct vnode* node);    /* optional hard link */
    int (*chmod)(struct vnode* node, uint32_t mode);                         /* optional */
    /* Optional. An id of 0xFFFFFFFF stays as it is; so does a time whose tv_nsec is UTIME_OMIT, and UTIME_NOW is the
     * time of the call. Attributes: size 0 asks for the length; flags are XATTR_CREATE and XATTR_REPLACE; a value of
     * NULL removes; listxattr gives all names, each with its 0. */
    int (*chown)(struct vnode* node, uint32_t uid, uint32_t gid);
    int (*utimens)(struct vnode* node, const struct timespec times[2]);
    int (*getxattr)(struct vnode* node, const char* name, void* value, uint32_t size);
    int (*setxattr)(struct vnode* node, const char* name, const void* value, uint32_t size, int flags);
    int (*listxattr)(struct vnode* node, char* names, uint32_t size);
    /* Blocks of st_blksize: all, free, and free for programs */
    int (*statfs)(struct vnode* node, uint64_t blocks[3]);
    /* Optional: map the page of a file that all programs share. With `write` the program is about to change it;
     * without, the page must be mapped so that the first write comes here again. -EFAULT: behind the end. */
    int (*map_shared)(struct vnode* node, uint64_t offset, struct process* proc, uint64_t va, uint64_t pte_flags, int write);
};

typedef struct vnode {
    vnode_type_t type;
    uint64_t size;
    void* fs_data;
    const struct fs_ops* ops;
    int refcount;
    struct vnode* parent;
} vnode_t;

typedef struct open_file {
    open_file_type_t type;
    vnode_t* vnode;
    void* pipe;               /* pipe_t* when type == OPEN_FILE_PIPE */
    void* sock;               /* socket_t* when type == OPEN_FILE_SOCKET */
    void* priv;               /* epoll/eventfd/timerfd/signalfd object pointer */
    uint64_t offset;
    int flags;
    int refcount;
    int owner_agent_id;       /* Agent charged for this open_file (0 if unconfined) */
    char path[256];           /* Canonical path for dirfd / procfs / mmap CAP_EXEC */
} open_file_t;

int vfs_get_active_open_files(void);
int vfs_get_active_vnodes(void);

void vfs_init(void);
int vfs_mount(const char* path, vnode_t* root_vnode);
int vfs_mount_type(const char* dev, const char* path, const char* fstype, vnode_t* root_vnode);
/* Take a mount out of the tree. -EBUSY while files are open below it or it is a working directory. */
int vfs_detach_mount(const char* path);
void vfs_set_mount_flags(const char* path, int read_only);
int vfs_mount_is_read_only(int idx);
int vfs_get_mount_info(int idx, char* dev_out, char* path_out, char* fstype_out);
vnode_t* vfs_get_root(void);
int vfs_truncate(vnode_t* vn, uint64_t length);

/* Vnode allocator and reference counting */
vnode_t* vnode_alloc(vnode_type_t type, const struct fs_ops* ops, void* fs_data);
void vnode_ref(vnode_t* vn);
void vnode_unref(vnode_t* vn);
void vfs_for_each_vnode(void (*cb)(vnode_t*, void*), void* arg);

/* Open file management */
open_file_t* open_file_alloc(open_file_type_t type, vnode_t* vn, int flags);
void open_file_ref(open_file_t* of);
void open_file_unref(open_file_t* of);

/* Path resolution */
int vfs_is_symlink(vnode_t* vn, char* target_out, int max_len);
int vfs_resolve_path_ex(const char* path, const char* cwd, vnode_t** out, int follow_last, char* canon_out, int canon_max);
int vfs_resolve_path(const char* path, const char* cwd, vnode_t** out);
int vfs_resolve_parent_ex(const char* path, const char* cwd, vnode_t** dir_out, char* name_out, int name_max, char* parent_canon_out, int parent_canon_max);
int vfs_resolve_parent(const char* path, const char* cwd, vnode_t** dir_out, char* name_out, int name_max);

/* Console open files for fds 0, 1, 2 */
open_file_t* vfs_get_console_stdin(void);
open_file_t* vfs_get_console_stdout(void);
open_file_t* vfs_get_console_stderr(void);

/* Standard VFS operations on open_file */
int vfs_read(open_file_t* of, void* buf, uint32_t count);
int vfs_write(open_file_t* of, const void* buf, uint32_t count);
int vfs_close(open_file_t* of);
int64_t vfs_lseek(open_file_t* of, int64_t offset, int whence);
int vfs_readdir(open_file_t* of, struct dirent* entry);
/* One entry of a folder at *pos, and *pos moved to the next. 1, 0 at the end, or -errno. */
int vfs_readdir_at(vnode_t* dir, uint64_t* pos, struct dirent* entry);
int vfs_stat(vnode_t* vn, struct stat* st);
void vfs_path_canonical(const char* path, const char* cwd, char* out, int max);
short vfs_poll(open_file_t* of, short events, void** chan_out);
int vfs_get_current_flags(void);

#endif
