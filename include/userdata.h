#ifndef SOS2_USERDATA_H
#define SOS2_USERDATA_H

/* littlefs root attribute written by mkfs --userdata. Only an explicitly
 * provisioned volume may grow to fill its partition or disk. */
#define USERDATA_LAYOUT_ATTR 1
#define USERDATA_LAYOUT "SOS2UD02"
#define USERDATA_LAYOUT_BYTES 8
#define SYSTEM_PROGRAM_DIRS "browser", "shell", "update"
#define USERDATA_FILE_MAX 2147483647
#define USERDATA_MAX_MIB 2097151u /* within the storage drivers' 32-bit sector range */

#endif
