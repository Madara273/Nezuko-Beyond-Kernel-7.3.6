/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Helpers that Linux 7.3 no longer has and the vendor drivers still
 * call. Included before every vendor source file by scripts/Makefile.lib.
 */
#ifndef _LINUX_NEZUKO_COMPAT_H
#define _LINUX_NEZUKO_COMPAT_H

#ifndef __ASSEMBLY__
#include <linux/cpufreq.h>
#include <linux/device.h>
#include <linux/hex.h>
#include <linux/hrtimer.h>
#include <linux/hrtimer_bases.h>
#include <linux/idr.h>
#include <linux/irqdomain.h>
#include <linux/of.h>
#include <linux/pm_wakeup.h>
#include <linux/string.h>
#include <linux/timer.h>

void gpio_free(unsigned int gpio);
static inline void nezuko_gpio_free(void *gpio)
{
	gpio_free((long)gpio);
}

/* [start, end) range, end == 0 means no limit */
static inline int ida_simple_get(struct ida *ida, unsigned int start,
				 unsigned int end, gfp_t gfp)
{
	return ida_alloc_range(ida, start, end ? end - 1 : INT_MAX, gfp);
}

static inline struct irq_domain *
irq_domain_add_linear(struct device_node *np, unsigned int size,
		      const struct irq_domain_ops *ops, void *host_data)
{
	return irq_domain_create_linear(of_fwnode_handle(np), size, ops, host_data);
}

static inline struct irq_domain *
irq_domain_add_tree(struct device_node *np, const struct irq_domain_ops *ops,
		    void *host_data)
{
	return irq_domain_create_tree(of_fwnode_handle(np), ops, host_data);
}

static inline struct irq_domain *
irq_domain_add_simple(struct device_node *np, unsigned int size,
		      unsigned int first_irq, const struct irq_domain_ops *ops,
		      void *host_data)
{
	return irq_domain_create_simple(of_fwnode_handle(np), size, first_irq,
					ops, host_data);
}

/* Copy up to n bytes and pad with zeroes; no terminator when src fills dst. */
static inline char *nezuko_strncpy(char *dst, const char *src, size_t n)
{
	size_t len = strnlen(src, n);

	memcpy(dst, src, len);
	memset(dst + len, 0, n - len);
	return dst;
}

/* A copy of the current policy of a CPU */
static inline int cpufreq_get_policy(struct cpufreq_policy *policy, unsigned int cpu)
{
	struct cpufreq_policy *cur;

	if (!policy)
		return -EINVAL;

	cur = cpufreq_cpu_get(cpu);
	if (!cur)
		return -EINVAL;

	memcpy(policy, cur, sizeof(*policy));
	cpufreq_cpu_put(cur);
	return 0;
}

/* Start an alarm relative to now */
#define alarm_start_relative(alarm, start)	\
	((void)alarm_start_timer(alarm, start, true))

/* Request a GPIO without touching its direction */
#define devm_gpio_request(dev, gpio, label)			\
({									\
	int __gpio = (gpio);						\
	int __ret = gpio_request(__gpio, label);			\
									\
	if (!__ret)							\
		__ret = devm_add_action_or_reset(dev, nezuko_gpio_free,	\
						 (void *)(long)__gpio);	\
	__ret;								\
})

/* Private SDR transfers of an I3C device */
#define i3c_device_do_priv_xfers(dev, xfers, nxfers)	\
	i3c_device_do_xfers(dev, xfers, nxfers, I3C_SDR)

/* Pages handed out by vmalloc() */
#define vmalloc_nr_pages()	global_node_page_state(NR_VMALLOC)

/* The core no longer keeps unused clocks on until all consumers are ready */
#define CLK_DONT_HOLD_STATE	0

/* The first number of a GPIO chip that does not ask for a fixed one */
#define GPIO_DYNAMIC_BASE	512

#undef strncpy
#define strncpy(dst, src, n) nezuko_strncpy(dst, src, n)
#endif /* __ASSEMBLY__ */
/* the GPIO table entry that the GPIO core dropped */
struct gpio {
	unsigned int gpio;
	unsigned long flags;
	const char *label;
};

#endif /* _LINUX_NEZUKO_COMPAT_H */
