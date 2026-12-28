#ifndef SOS2_SYS_SYSMACROS_H
#define SOS2_SYS_SYSMACROS_H
/* A device's number (st_rdev): the system gives none. */
#define major(device) 0
#define minor(device) 0
#define makedev(major, minor) 0
#endif
