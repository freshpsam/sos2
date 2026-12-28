#ifndef SOS2_SHELL_APP_H
#define SOS2_SHELL_APP_H
#include <stdbool.h>
#include <sos2.h>
#include <sos2/app_files.h>

/* The SDK runtime owns the bottom of the app image. Leave enough space for
 * its BSS and stay within a direct ARM branch of its functions. */
#define APP_PAYLOAD (USER_IMAGE_BASE + 0x01000000u)
#define APP_MANIFEST_MAX 32768u

/* A normal build prints to the terminal. Test runs collect the same
 * diagnostics along with the program's output and termination status. */
struct build_log {
    size_t used;
    bool tested;
    bool confined; /* C may include only the project's files and the SDK's */
    struct agent_screenshot *screen; /* optional final frame, owned by the agent */
    struct source_line *lines;
    unsigned line_count, line_capacity;
    char text[8192 + USER_RUN_OUTPUT_MAX + 2048];
};
unsigned char *screenshot_prepare(struct build_log *log, unsigned *width, unsigned *height,
                                  size_t *bytes);
void screenshot_finish(struct build_log *log, unsigned width, unsigned height, unsigned frames);
void build_print(struct build_log *log, const char *text);
/* Replace every byte outside a valid UTF-8 character with a question mark.
 * Returns whether the text was valid to begin with. */
bool repair_utf8(char *text, size_t size);
bool create_app(const char *id);
bool app_manifest_parse(const char *text, struct app_launcher *launcher);
bool read_project(const char *id, struct app_launcher *launcher, struct build_log *log);
enum build_mode { INSTALL_ONLY, TEST_ONLY, TEST_AND_INSTALL };
bool build_app(const char *id, enum build_mode mode, const char *input, struct build_log *log);
bool test_app(const char *id, const char *image, const uint8_t digest[32],
              const char *input, struct build_log *log);
void delete_app(const char *id);
int link_c(const char *source, const char *output, struct build_log *log);
void describe_pc(struct build_log *log, user_ptr pc);
#endif
