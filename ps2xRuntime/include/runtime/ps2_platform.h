#ifndef PS2_PLATFORM_H
#define PS2_PLATFORM_H
// POSIX helpers that glibc has and Android's Bionic lacks (execinfo before API 33, pthread_setaffinity_np).
#include <pthread.h>
#include <sched.h>
#include <unistd.h>
#if defined(__ANDROID__)
#include <sys/syscall.h>
#if __ANDROID_API__ >= 33
#include <execinfo.h>
#else
static inline int backtrace(void **, int) { return 0; }
static inline void backtrace_symbols_fd(void *const *, int, int) {}
#endif
// only ever called on pthread_self(): the calling thread
static inline int pthread_setaffinity_np(pthread_t, size_t size, const cpu_set_t *set)
{
    return sched_setaffinity(static_cast<pid_t>(syscall(SYS_gettid)), size, set);
}
#else
#include <execinfo.h>
#endif
#endif
