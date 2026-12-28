#ifndef SOS2_SYSLOG_H
#define SOS2_SYSLOG_H
/* There is no system log: messages are discarded. */
#define LOG_EMERG   0
#define LOG_ALERT   1
#define LOG_CRIT    2
#define LOG_ERR     3
#define LOG_WARNING 4
#define LOG_NOTICE  5
#define LOG_INFO    6
#define LOG_DEBUG   7
#define LOG_USER    (1 << 3)
#define LOG_PID     0x01
#define LOG_NDELAY  0x08
#ifdef __cplusplus
extern "C" {
#endif
void openlog(const char *ident, int option, int facility);
void syslog(int priority, const char *format, ...) __attribute__((format(printf, 2, 3)));
#ifdef __cplusplus
}
#endif
#endif
