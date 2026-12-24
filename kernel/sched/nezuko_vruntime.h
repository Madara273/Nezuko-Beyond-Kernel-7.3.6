/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef _KERNEL_SCHED_NEZUKO_VRUNTIME_H
#define _KERNEL_SCHED_NEZUKO_VRUNTIME_H

/*
 * The virtual time of the fair queue for the vendor schedulers.
 *
 * All fair tasks of a CPU wait in one queue, rq->cfs, whatever cgroup they
 * are in; the queues of the groups only follow the load. The functions below
 * read that queue the way avg_vruntime() and vruntime_eligible() in fair.c
 * do, but they never move its zero point.
 *
 * Include it after kernel/sched/sched.h and hold the lock of the runqueue.
 */
static inline struct cfs_rq *nezuko_task_queue(struct sched_entity *se)
{
	return &task_rq(container_of(se, struct task_struct, se))->cfs;
}

/* @sum: \Sum (v_i - zero_vruntime) * w_i, @weight: \Sum w_i */
static inline void nezuko_queue_sum(struct cfs_rq *cfs_rq, bool with_curr,
				    s64 *sum, long *weight)
{
	struct sched_entity *curr = cfs_rq->curr;

	*sum = cfs_rq->sum_w_vruntime;
	*weight = cfs_rq->sum_weight;

	if (with_curr && curr && curr->on_rq) {
		unsigned long w = curr->h_load.weight;

		if (cfs_rq->sum_shift)
			w = max(2UL, w >> cfs_rq->sum_shift);
		*sum += (s64)(curr->vruntime - cfs_rq->zero_vruntime) * w;
		*weight += w;
	}
}

/* The average without the running task */
static inline u64 nezuko_avg_vruntime_others(struct cfs_rq *cfs_rq)
{
	s64 sum;
	long weight;

	nezuko_queue_sum(cfs_rq, false, &sum, &weight);
	if (weight) {
		/* sign flips effective floor / ceil */
		if (sum < 0)
			sum -= weight - 1;
		sum = div64_long(sum, weight);
	}

	return cfs_rq->zero_vruntime + sum;
}

static inline bool nezuko_vruntime_eligible(struct cfs_rq *cfs_rq, u64 vruntime)
{
	s64 sum, key = (s64)(vruntime - cfs_rq->zero_vruntime);
	long weight;

	nezuko_queue_sum(cfs_rq, true, &sum, &weight);
	/* a product that does not fit is far away from the average */
	if (check_mul_overflow(key, weight, &key))
		return (s64)(vruntime - cfs_rq->zero_vruntime) <= 0;

	return sum >= key;
}

#endif /* _KERNEL_SCHED_NEZUKO_VRUNTIME_H */
