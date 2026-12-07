/* Filer's parts. */
#ifndef FILES_H
#define FILES_H
#include <sos2.h> /* USER_PATH_MAX */
/* The editor (edit.c) on a file, until it is closed: NULL, or why the file
 * was not opened. */
const char *edit_file(const char *path);
#endif
