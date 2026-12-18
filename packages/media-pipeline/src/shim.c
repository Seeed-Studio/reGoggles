/*
 * shim.c — link stub for log_printf.
 *
 * The staged libcedarxstream.a references log_printf (a sample-tree
 * debug.h inline, no library provides it in this SDK state). No-op stub
 * for the bench link; logging through it is dropped intentionally.
 */
#define _GNU_SOURCE
#include <stdarg.h>
#include <pthread.h>
#include <sys/mman.h>

int log_printf(const char *fmt, ...)
{
	(void)fmt;
	return 0;
}

/*
 * The vendor encoder component's deinit joins its thread with a result
 * pointer into memory it has already released: musl stores the result
 * through it and the process dies inside the teardown, which then leaves
 * the cameras to the kernel's release path instead of an orderly stop.
 * Join here and store the result only where it is still mapped.
 */
int pthread_join(pthread_t t, void **res)
{
	void *r;
	int rc = pthread_timedjoin_np(t, res ? &r : NULL, 0);

	if (rc == 0 && res &&
	    msync((void *)((unsigned long)res & ~0xfffUL), 0x1000, MS_ASYNC) == 0)
		*res = r;
	return rc;
}
