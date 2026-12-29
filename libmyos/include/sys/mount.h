#ifndef _SYS_MOUNT_H
#define _SYS_MOUNT_H

#define MS_RDONLY 1

#ifdef __cplusplus
extern "C" {
#endif
/* source is /dev/<disk> or an image file. type may be NULL to detect it. */
int mount(const char* source, const char* target, const char* type, unsigned long flags, const void* data);
int umount(const char* target);
#ifdef __cplusplus
}
#endif

#endif
