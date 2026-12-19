#ifndef SOS2_SHELL_H
#define SOS2_SHELL_H

#include <stdbool.h>
#include <sos2.h>

#define SHELL_HOME "/data/shell"
#define SHELL_CONFIG "/data/settings/shell.json"

void agent(const char *id);
void list_files(const char *path);
void show_space(const char *path);
void copy_file(const char *from, const char *to);
void move_file(const char *from, const char *to, const char *cwd);
bool stage_file(const char *path, char temporary[USER_PATH_MAX + 1], const void *data, size_t size);
bool save_text(const char *path, const char *text, size_t size);
const char *edit_file(const char *path);
/* restart, try, keep, log and loader (system.c): false when words
 * are none of them. */
bool system_command(int n, char *words[]);

#endif
