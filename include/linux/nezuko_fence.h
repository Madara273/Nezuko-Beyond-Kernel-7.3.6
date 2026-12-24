/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * dma-fence helpers for the vendor drivers: fence->ops is RCU protected and
 * becomes NULL once a fence without a release or wait operation is signaled.
 */
#ifndef _LINUX_NEZUKO_FENCE_H
#define _LINUX_NEZUKO_FENCE_H

#include <linux/dma-fence.h>
#include <linux/dma-fence-array.h>

static inline const char *nezuko_fence_driver_name(struct dma_fence *fence)
{
	guard(rcu)();
	return (const char __force *)dma_fence_driver_name(fence);
}

static inline const char *nezuko_fence_timeline_name(struct dma_fence *fence)
{
	guard(rcu)();
	return (const char __force *)dma_fence_timeline_name(fence);
}

static inline bool nezuko_fence_signaled(struct dma_fence *fence)
{
	const struct dma_fence_ops *ops;

	if (dma_fence_test_signaled_flag(fence))
		return true;

	guard(rcu)();
	ops = rcu_dereference(fence->ops);
	return ops && ops->signaled && ops->signaled(fence);
}

/* The array has no users yet, so the number of awaited fences may change. */
static inline struct dma_fence_array *
nezuko_fence_array_create(int num_fences, struct dma_fence **fences,
			  u64 context, unsigned int seqno, bool signal_on_any)
{
	struct dma_fence_array *array;

	array = dma_fence_array_create(num_fences, fences, context, seqno);
	if (array && signal_on_any)
		atomic_set(&array->num_pending, 1);

	return array;
}

/* 0 if this call signaled the fence, -EINVAL if it was signaled before. */
static inline int nezuko_fence_signal(struct dma_fence *fence)
{
	return dma_fence_check_and_signal(fence) ? -EINVAL : 0;
}

static inline int nezuko_fence_signal_locked(struct dma_fence *fence)
{
	return dma_fence_check_and_signal_locked(fence) ? -EINVAL : 0;
}

#endif /* _LINUX_NEZUKO_FENCE_H */
