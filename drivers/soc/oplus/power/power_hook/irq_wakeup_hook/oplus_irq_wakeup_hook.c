#include <linux/seq_file.h>
#include <linux/string.h>
#include <linux/err.h>
#include <linux/proc_fs.h>
#include <linux/kprobes.h>
#include <linux/version.h>
#include <linux/irq.h>
#include <linux/msi.h>
#include <linux/module.h>
#include <linux/interrupt.h>
#include <linux/kernel_stat.h>
#include <linux/irqdomain.h>
#include <linux/wakeup_reason.h>
#include <linux/suspend.h>
#include <trace/events/irq.h>
#include "../kernel/irq/internals.h"

#include "../utils/oplus_power_hook_utils.h"

#define OPLUS_IRQ_HOOK_ON     "oplus_irq_hook_on"

static struct proc_dir_entry *oplus_lpm               = NULL;
static struct proc_dir_entry *oplus_irq_hook_on_proc  = NULL;

static bool irq_hook_on = true;

#ifdef CONFIG_SUSPEND
static bool oplus_idle_should_enter_s2idle(void)
{
	static enum s2idle_states *orig_s2idle_state;

	if(pm_suspend_target_state == PM_SUSPEND_TO_IDLE) {
		if(!orig_s2idle_state) {
			orig_s2idle_state = \
				(enum s2idle_states *)generic_kallsyms_lookup_name("s2idle_state");
			if(!orig_s2idle_state) {
				pr_info("[irq_wakeup_hook] s2idle_state symbol get failed\n");
				return false;
			}
		}
		return unlikely(*orig_s2idle_state == S2IDLE_STATE_ENTER);
	} else
		return false;
}
#else
static bool oplus_idle_should_enter_s2idle(void) { return false; }
#endif


/*
 * The flow handlers used to be probed at fixed instruction offsets, which only
 * match one build of one kernel. irq_handler_entry runs right before the action
 * of the interrupt and needs no breakpoints in the interrupt path.
 */
static void irq_handler_entry_probe(void *unused, int irq, struct irqaction *action)
{
	struct irq_data *data;
	struct irq_desc *desc;

	if(!oplus_idle_should_enter_s2idle())
		return;

	data = irq_get_irq_data(irq);
	if(!data)
		return;

	desc = irq_data_to_desc(data);
	if(desc->no_suspend_depth && !irqd_is_wakeup_set(data))
		log_abnormal_wakeup_reason("NO_SUSPEND IRQ %u %s", irq,
				(action && action->name) ? action->name : "(unnamed)");
}

static struct tracepoints_table irq_tracepoints_table[] = {
	{.name = "irq_handler_entry", .func = irq_handler_entry_probe }
};


static ssize_t oplus_irq_hook_write(struct file *file,
		const char __user *buff, size_t len, loff_t *data)
{

	char buf[10] = {0};
	unsigned int val = 0;

	if (len > sizeof(buf))
		return -EFAULT;

	if (copy_from_user((char *)buf, buff, len))
		return -EFAULT;

	if (kstrtouint(buf, sizeof(buf), &val))
		return -EINVAL;

	irq_hook_on = !!(val);
	if(irq_hook_on)
		find_and_register_tracepoint_probe(irq_tracepoints_table,
						   ARRAY_SIZE(irq_tracepoints_table));
	else
		unregister_tracepoint_probe(irq_tracepoints_table,
					    ARRAY_SIZE(irq_tracepoints_table));

	return len;
}

static int oplus_irq_hook_show(struct seq_file *seq, void *v)
{
	seq_printf(seq, "%d\n", irq_hook_on);

	return 0;
}

static int oplus_irq_hook_open(struct inode *inode, struct file *file)
{
	int ret = 0;

	ret = single_open(file, oplus_irq_hook_show, NULL);

	return 0;
}

#if (LINUX_VERSION_CODE >= KERNEL_VERSION(5, 10, 0))
static const struct proc_ops oplus_irq_hook_fops = {
	.proc_open		= oplus_irq_hook_open,
	.proc_write		= oplus_irq_hook_write,
	.proc_read		= seq_read,
	.proc_lseek 		= default_llseek,
	.proc_release		= seq_release,
};
#else
static const struct file_operations oplus_irq_hook_fops = {
	.open			= oplus_irq_hook_open,
	.write			= oplus_irq_hook_write,
	.read			= seq_read,
	.proc_lseek 		= seq_lseek,
	.proc_release		= seq_release,
};
#endif

int irq_wakeup_hook_init(void)
{
	find_and_register_tracepoint_probe(irq_tracepoints_table,
					   ARRAY_SIZE(irq_tracepoints_table));

	pr_info("[irq_wakeup_hook] module init successfully!\n");

	oplus_lpm = get_oplus_lpm_dir();
	if(!oplus_lpm) {
		pr_info("[irq_wakeup_hook] not found /proc/oplus_lpm proc path\n");
		goto out;
	}

	oplus_irq_hook_on_proc = proc_create(OPLUS_IRQ_HOOK_ON, 0664, \
					oplus_lpm, &oplus_irq_hook_fops);
	if(!oplus_irq_hook_on_proc)
		pr_info("[irq_wakeup_hook] failed to create proc node oplus_irq_hook_on\n");

out:
	return 0;
}

void irq_wakeup_hook_exit(void)
{
	unregister_tracepoint_probe(irq_tracepoints_table,
				    ARRAY_SIZE(irq_tracepoints_table));
}
