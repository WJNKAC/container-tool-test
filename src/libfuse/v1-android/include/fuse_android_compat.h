/*
 * Android/Bionic compatibility for libfuse (used by the v1 passthrough patch).
 *
 * Bionic does not implement pthread cancellation or aligned_alloc, and the
 * passthrough v1 backport needs the daemon to build on Android (Termux).
 */

#ifndef FUSE_ANDROID_COMPAT_H
#define FUSE_ANDROID_COMPAT_H

#include <pthread.h>
#include <stdlib.h>

#if defined(__ANDROID__)

#ifndef PTHREAD_CANCEL_ENABLE
#define PTHREAD_CANCEL_ENABLE 0
#define PTHREAD_CANCEL_DISABLE 1
#endif

static inline int fuse_android_pthread_cancel(pthread_t t)
{
	(void)t;
	return 0;
}

static inline int fuse_android_pthread_setcancelstate(int s, int *old)
{
	(void)s;
	if (old)
		*old = PTHREAD_CANCEL_ENABLE;
	return 0;
}

static inline void *fuse_android_aligned_alloc(size_t alignment, size_t size)
{
	void *ptr = NULL;

	if (size == 0)
		return NULL;
	if (alignment < sizeof(void *))
		alignment = sizeof(void *);
	if (posix_memalign(&ptr, alignment, size) != 0)
		return NULL;
	return ptr;
}

#define pthread_cancel fuse_android_pthread_cancel
#define pthread_setcancelstate fuse_android_pthread_setcancelstate
#define aligned_alloc fuse_android_aligned_alloc

#endif /* __ANDROID__ */

#endif /* FUSE_ANDROID_COMPAT_H */
