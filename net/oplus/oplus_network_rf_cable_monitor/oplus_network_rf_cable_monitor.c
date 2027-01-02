// SPDX-License-Identifier: GPL-2.0-only

#include <linux/module.h>
#include <linux/platform_device.h>
#include <linux/of_gpio.h>
#include <linux/gpio.h>
#include <linux/interrupt.h>
#include <linux/pinctrl/consumer.h>
#include <linux/proc_fs.h>
#include <linux/uaccess.h>
#include <linux/delay.h>
#include <linux/soc/qcom/smem.h>

extern int get_boot_mode(void);
#define RF_PINS 4
#define RF_SMEM_ID 136
struct rf_monitor {
 struct device *dev;
 int gpio[2][RF_PINS];
 unsigned int count[2];
 u8 state[2][RF_PINS];
 u32 *smem;
 struct proc_dir_entry *proc;
};
static void rf_update(struct rf_monitor *rf, unsigned int group)
{
 u32 value;
 unsigned int i;
 for (i = 0; i < RF_PINS; i++)
  rf->state[group][i] = gpio_is_valid(rf->gpio[group][i]) ?
   gpio_get_value(rf->gpio[group][i]) : 0xff;
 memcpy(&value, rf->state[group], sizeof(value));
 WRITE_ONCE(rf->smem[group], value);
}
static irqreturn_t cable_interrupt(int irq, void *data)
{
 struct rf_monitor *rf = data;
 if (!rf || !rf->smem)
  return IRQ_HANDLED;
 usleep_range(10000, 20000);
 rf_update(rf, 0);
 rf_update(rf, 1);
 return IRQ_HANDLED;
}
static ssize_t rf_read(struct file *file, char __user *buf, size_t count,
                       loff_t *pos, unsigned int group)
{
 struct rf_monitor *rf = pde_data(file_inode(file));
 char text[128];
 u8 state[RF_PINS];
 u32 value;
 int len;
 if (!rf || !rf->smem)
  return -EFAULT;
 rf_update(rf, group);
 value = READ_ONCE(rf->smem[group]);
 memcpy(state, &value, sizeof(state));
 len = scnprintf(text, sizeof(text), "%u,%u,%u,%u\n",
                 state[0], state[1], state[2], state[3]);
 return simple_read_from_buffer(buf, count, pos, text, len);
}
static ssize_t cable_read_proc(struct file *file, char __user *buf,
                               size_t count, loff_t *pos)
{
 return rf_read(file, buf, count, pos, 0);
}
static ssize_t pds_read_proc(struct file *file, char __user *buf,
                             size_t count, loff_t *pos)
{
 return rf_read(file, buf, count, pos, 1);
}
static const struct proc_ops cable_proc_fops_cable = {
 .proc_read = cable_read_proc, .proc_lseek = default_llseek,
};
static const struct proc_ops cable_proc_fops_pds = {
 .proc_read = pds_read_proc, .proc_lseek = default_llseek,
};
static int op_rf_cable_probe(struct platform_device *pdev)
{
 struct device *dev = &pdev->dev;
 struct rf_monitor *rf;
 struct pinctrl *pins;
 struct pinctrl_state *state;
 static const char * const state_name[] = { "rf_cable_active", "rf_pds_active" };
 static const char * const group_name[] = { "cable", "pds" };
 size_t size;
 unsigned int group, i;
 int ret, mode;
 char name[32];
 rf = devm_kzalloc(dev, sizeof(*rf), GFP_KERNEL);
 if (!rf)
  return -ENOMEM;
 rf->dev = dev;
 of_property_read_u32(dev->of_node, "rf_cable_support_num", &rf->count[0]);
 of_property_read_u32(dev->of_node, "rf_pds__support_num", &rf->count[1]);
 rf->count[0] = min_t(unsigned int, rf->count[0], RF_PINS);
 rf->count[1] = min_t(unsigned int, rf->count[1], RF_PINS);
 ret = qcom_smem_alloc(0, RF_SMEM_ID, 32);
 if (ret && ret != -EEXIST)
  return ret;
 rf->smem = qcom_smem_get(0, RF_SMEM_ID, &size);
 if (IS_ERR(rf->smem))
  return PTR_ERR(rf->smem);
 if (!rf->smem || size < 8)
  return -EINVAL;
 mode = get_boot_mode();
 if (mode == 4 || mode == 5) {
  u8 factory[RF_PINS] = { 0xff, 0xff, 0, 0 };
  for (i = 0; i < rf->count[0]; i++)
   factory[i] = 1;
  memcpy(&rf->smem[0], factory, sizeof(factory));
  return 0;
 }
 platform_set_drvdata(pdev, rf);
 for (group = 0; group < 2; group++)
  for (i = 0; i < RF_PINS; i++) {
   snprintf(name, sizeof(name), "rf,%s%u-gpio", group_name[group], i);
   rf->gpio[group][i] = i < rf->count[group] ?
     of_get_named_gpio(dev->of_node, name, 0) : -ENOENT;
  }
 pins = devm_pinctrl_get(dev);
 if (!IS_ERR(pins))
  for (group = 0; group < 2; group++) {
   state = pinctrl_lookup_state(pins, state_name[group]);
   if (!IS_ERR(state)) {
    ret = pinctrl_select_state(pins, state);
    if (ret)
     return ret;
   }
  }
 usleep_range(5000, 6000);
 for (group = 0; group < 2; group++) {
  for (i = 0; i < rf->count[group]; i++) {
   int irq;
   if (!gpio_is_valid(rf->gpio[group][i]))
    continue;
   ret = gpio_direction_input(rf->gpio[group][i]);
   if (ret)
    return ret;
   irq = gpio_to_irq(rf->gpio[group][i]);
   if (irq < 0)
    return irq;
   ret = devm_request_threaded_irq(dev, irq, NULL, cable_interrupt,
       IRQF_TRIGGER_RISING | IRQF_TRIGGER_FALLING | IRQF_ONESHOT | IRQF_NO_SUSPEND,
       group ? "rf_pds_irq" : "rf_cable_irq", rf);
   if (ret)
    return ret;
  }
  rf_update(rf, group);
 }
 rf->proc = proc_mkdir("oplus_rf", NULL);
 if (!rf->proc)
  return -ENOMEM;
 if ((rf->count[0] && !proc_create_data("rf_cable", 0444, rf->proc,
                                     &cable_proc_fops_cable, rf)) ||
     (rf->count[1] && !proc_create_data("rf_pds", 0444, rf->proc,
                                     &cable_proc_fops_pds, rf))) {
  proc_remove(rf->proc);
  rf->proc = NULL;
  return -ENOMEM;
 }
 return 0;
}
static void op_rf_cable_remove(struct platform_device *pdev)
{
 struct rf_monitor *rf = platform_get_drvdata(pdev);
 if (rf)
  proc_remove(rf->proc);
}
static const struct of_device_id rf_of_match[] = {
 { .compatible = "oplus,rf_cable" }, { }
};
MODULE_DEVICE_TABLE(of, rf_of_match);
static struct platform_driver op_rf_cable_driver = {
 .probe = op_rf_cable_probe,
 .remove = op_rf_cable_remove,
 .driver = { .name = "rf_cable", .of_match_table = rf_of_match },
};
module_platform_driver(op_rf_cable_driver);
MODULE_DESCRIPTION("OPLUS RF cable monitor");
MODULE_LICENSE("GPL v2");
