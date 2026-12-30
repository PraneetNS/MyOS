#ifndef MYFS_OS_H
#define MYFS_OS_H
/* Memory functions and error numbers for the core, in the kernel and on the build machine */
#include <string.h>
#if defined(MYFS_HOST)
#include <errno.h>
#else
#include "../errno.h"
#endif
#ifndef ENODATA
#define ENODATA 61
#endif
#ifndef EDQUOT
#define EDQUOT 122
#endif
#endif
