#ifndef SOS2_PTHREAD_H
#define SOS2_PTHREAD_H
#include_next <pthread.h>
#ifdef __cplusplus
extern "C" {
#endif
int pthread_getattr_np(pthread_t, pthread_attr_t *);
#ifdef __cplusplus
}
#endif
#endif
