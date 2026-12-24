// SPDX-License-Identifier: GPL-2.0-only

#include <linux/delay.h>
#include <linux/gpio.h>
#include <linux/gpio/consumer.h>
#include <linux/gpio/driver.h>
#include <linux/i2c.h>
#include <linux/interrupt.h>
#include <linux/irq.h>
#include <linux/ktime.h>
#include <linux/miscdevice.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/of.h>
#include <linux/of_gpio.h>
#include <linux/pinctrl/consumer.h>
#include <linux/pinctrl/pinconf-generic.h>
#include <linux/pinctrl/pinconf.h>
#include <linux/pinctrl/pinctrl.h>
#include <linux/poll.h>
#include <linux/slab.h>
#include <linux/uaccess.h>
#include <linux/workqueue.h>

#define AW_DRV_VERSION		"V0.12.0"
#define AW_MAX_GPIO		24
#define AW_MAX_PORT		3

/* Registers; "+ port" = one byte per 8 pins, "+ pin/4" = 2 bits per pin. */
#define AW_REG_OUTPUT		0x04	/* + port */
#define AW_REG_CONFIG		0x0c	/* + port, 1 = input */
#define AW_REG_DRIVE		0x40	/* + pin/4, drive strength */
#define AW_REG_IRQ_MASK		0x48	/* + port, 1 = enabled (driver's mask copy) */
#define AW_REG_PULL_EN		0x4c	/* + port */
#define AW_REG_PULL_SEL		0x50	/* + port, 1 = pull-up */
#define AW_REG_IRQ_EN_N		0x54	/* + port, 0 = enabled */
#define AW_REG_IRQ_STATUS	0x58	/* + port */
#define AW_REG_IRQ_TYPE		0x60	/* + pin/4: 0 level, 1 rising, 2 falling, 3 both */
#define AW_REG_IRQ_TRIG		0x68	/* + port, armed trigger bits */
#define AW_REG_INPUT		0x6c	/* + port */
#define AW_REG_DRIVE_MODE	0x70	/* + port, 1 = open-drain */
#define AW_REG_CHIPID		0xfb

#define AW_CHIPID_QNR		0x04
#define AW_CHIPID_FOR		0x05

#define AW_ID_HAS_IRQ		BIT(8)	/* i2c_device_id.driver_data: ngpio | flags */
#define AW_RETRY_WRAP		0xf0
#define AW_POLL_DELAY		8	/* jiffies */

#define REG_R			BIT(0)
#define REG_W			BIT(1)

/* OPLUS boot-mode helper from oplus_bsp_bootmode.ko. */
extern int get_boot_mode(void);
#define MSM_BOOT_MODE_FACTORY	3
#define MSM_BOOT_MODE_RF	4
#define MSM_BOOT_MODE_WLAN	5

struct aw951xx_platform_data {
	int gpio_base;
	int _pad;
	int irq_base;
	int _pad2[7];
	const char *const *names;
};

struct aw951xx {
	int reset_gpio;
	int sync_gpio;
	struct gpio_desc *sync_desc;
	struct mutex synclock;		/* serialises waits on the sync line */
	struct i2c_client *client;
	struct gpio_chip gc;
	struct workqueue_struct *wq;
	struct delayed_work poll_work;
	wait_queue_head_t wait_queue;
	unsigned long driver_data;
	struct mutex lock;		/* register cache + transfers */
	struct class io_class;
	struct pinctrl_dev *pctldev;
	struct pinctrl_desc pctldesc;
	struct pinctrl *pinctrl;
	struct pinctrl_state *sync_state, *test_state;
	struct mutex irq_lock;

	u8 irq_mask[AW_MAX_PORT];
	u8 irq_trig_high[AW_MAX_PORT];
	u8 irq_trig_low[AW_MAX_PORT];
	u8 irq_trig_edge[AW_MAX_PORT];
	u8 irq_type[AW_MAX_GPIO];
	bool changed;			/* output latch changed since last poll */

	/* register cache, restored after a hardware reset */
	u8 dir[AW_MAX_PORT];
	u8 val[AW_MAX_PORT];
	u8 drive[AW_MAX_PORT * 2];
	u8 drive_mode[AW_MAX_PORT];
	u8 pull_en[AW_MAX_PORT];
	u8 pull[AW_MAX_PORT];
	u8 touched[AW_MAX_PORT];	/* ports whose cache userspace/kernel set */

	s64 probe_ms;
	u32 i2c_retry_cnt;
	u32 reset_retry_cnt;
};

static const u8 aw951xx_reg_access[0xff] = {
	[0x00 ... 0x02] = REG_R,
	[0x04 ... 0x06] = REG_R | REG_W, [0x08 ... 0x0a] = REG_R | REG_W,
	[0x0c ... 0x0e] = REG_R | REG_W, [0x40 ... 0x45] = REG_R | REG_W,
	[0x48 ... 0x4a] = REG_R | REG_W, [0x4c ... 0x4e] = REG_R | REG_W,
	[0x50 ... 0x52] = REG_R | REG_W, [0x54 ... 0x56] = REG_R | REG_W,
	[0x58 ... 0x5a] = REG_R,	  [0x5c] = REG_R | REG_W,
	[0x60 ... 0x65] = REG_R | REG_W, [0x68 ... 0x6a] = REG_W,
	[0x6c ... 0x6e] = REG_R,	  [0x70 ... 0x72] = REG_R | REG_W,
	[0x74 ... 0x76] = REG_R | REG_W, [0xf7 ... 0xf9] = REG_R | REG_W,
	[0xfb ... 0xfc] = REG_R | REG_W, [0xfe] = REG_R | REG_W,
};

static struct aw951xx *g_ex_gpio;
static DEFINE_MUTEX(aw951xx_read_op_mutex);
static unsigned int debug_enabled;
static u8 testaddr;

static inline int aw_nport(struct aw951xx *c)
{
	return DIV_ROUND_UP(c->gc.ngpio, 8);
}

static s64 now_ms(void)
{
	return ktime_to_ms(ktime_get_real());
}

/* Wait until the shared-bus sync line is released (low). */
static void aw951xx_get_sync_gpio(struct aw951xx *c)
{
	int v;

	mutex_lock(&c->synclock);
	while ((v = gpiod_get_raw_value_cansleep(c->sync_desc)) == 1)
		usleep_range(1000, 1100);
	if (v < 0) {
		dev_err(&c->client->dev, "%s: Failed to get value error: %d\n", __func__, v);
		usleep_range(1000, 1100);
	}
	mutex_unlock(&c->synclock);
}

static void aw951xx_hw_reset(struct aw951xx *c)
{
	struct gpio_desc *d = gpio_to_desc(c->reset_gpio);

	aw951xx_get_sync_gpio(c);
	if (gpiod_direction_output_raw(d, 1)) {
		dev_err(&c->client->dev, "%s: unable to set direction of gpio\n", __func__);
		return;
	}
	/* high -> low -> high, 10-20 us each */
	aw951xx_get_sync_gpio(c);
	gpiod_set_raw_value(d, 1);
	usleep_range(10, 20);
	aw951xx_get_sync_gpio(c);
	gpiod_set_raw_value(d, 0);
	usleep_range(10, 20);
	aw951xx_get_sync_gpio(c);
	gpiod_set_raw_value(d, 1);
	usleep_range(10, 20);
}

enum aw_xfer { AW_READ, AW_WRITE, AW_READ_BLOCK, AW_WRITE_BLOCK };

static int aw_xfer_once(struct aw951xx *c, enum aw_xfer op, u8 reg, u8 *buf, u8 len)
{
	switch (op) {
	case AW_READ:
		return i2c_smbus_read_i2c_block_data(c->client, reg, 1, buf);
	case AW_WRITE:
		return i2c_smbus_write_byte_data(c->client, reg, *buf);
	case AW_READ_BLOCK:
		return i2c_smbus_read_i2c_block_data(c->client, reg, len, buf);
	default:
		return i2c_smbus_write_i2c_block_data(c->client, reg, len, buf);
	}
}

/*
 * Every transfer: wait for the sync line, try, retry once after 1 ms, then
 * hard-reset the chip and do the same again. debug_enabled forces failures
 * (fault injection, as in the original).
 */
static int aw_xfer(struct aw951xx *c, enum aw_xfer op, u8 reg, u8 *buf, u8 len, const char *fn)
{
	struct device *dev = &c->client->dev;
	int round, attempt, ret = -1;

	for (round = 0; round < 2; round++) {
		for (attempt = 0; attempt < 2; attempt++) {
			if (attempt)
				usleep_range(1000, 1100);
			aw951xx_get_sync_gpio(c);
			ret = aw_xfer_once(c, op, reg, buf, len);
			if (debug_enabled) {
				dev_err(dev, "%s:retry ret=%d\n", fn, ret);
				ret = -1;
			} else if (ret >= 0) {
				return 0;
			}
			dev_err(dev, "i2c_%s cnt=%d error=%d, i2c_retry_cnt =%d\n",
				(op == AW_READ || op == AW_READ_BLOCK) ? "read" : "write",
				attempt, ret, c->i2c_retry_cnt);
			if (c->i2c_retry_cnt++ >= AW_RETRY_WRAP) {
				dev_err(dev, "i2c_retry_cnt out of range =%d\n", c->i2c_retry_cnt);
				c->i2c_retry_cnt = 0;
				c->reset_retry_cnt = 0;
			}
		}
		if (round)
			break;
		c->reset_retry_cnt++;
		dev_err(dev, "%s:reset_retry_cnt =%d\n", fn, c->reset_retry_cnt);
		aw951xx_hw_reset(c);
	}
	return ret;
}

static int aw951xx_i2c_read(struct aw951xx *c, u8 reg, u8 *v)
{
	return aw_xfer(c, AW_READ, reg, v, 1, __func__);
}

static int aw951xx_i2c_write(struct aw951xx *c, u8 reg, u8 v)
{
	return aw_xfer(c, AW_WRITE, reg, &v, 1, __func__);
}

static int aw951xx_i2c_read_block(struct aw951xx *c, u8 reg, u8 *buf, u8 len)
{
	return aw_xfer(c, AW_READ_BLOCK, reg, buf, len, __func__);
}

static int aw951xx_i2c_write_block(struct aw951xx *c, u8 reg, u8 *buf, u8 len)
{
	return aw_xfer(c, AW_WRITE_BLOCK, reg, buf, len, __func__);
}



static int __maybe_unused aw951xx_restore_gpio_cfg(struct aw951xx *c)
{
	int p, ret = 0;

	for (p = 0; p < aw_nport(c); p++) {
		if (!c->touched[p])
			continue;
		ret |= aw951xx_i2c_write(c, AW_REG_PULL_EN + p, c->pull_en[p]);
		ret |= aw951xx_i2c_write(c, AW_REG_PULL_SEL + p, c->pull[p]);
		ret |= aw951xx_i2c_write(c, AW_REG_DRIVE_MODE + p, c->drive_mode[p]);
		ret |= aw951xx_i2c_write_block(c, AW_REG_DRIVE + 2 * p, &c->drive[2 * p], 2);
		ret |= aw951xx_i2c_write(c, AW_REG_OUTPUT + p, c->val[p]);
		ret |= aw951xx_i2c_write(c, AW_REG_CONFIG + p, c->dir[p]);
	}
	return ret;
}

static int aw951xx_get_gpio_cfg(struct aw951xx *c)
{
	struct device *dev = &c->client->dev;
	int n = aw_nport(c), ret = 0;

	ret |= aw951xx_i2c_read_block(c, AW_REG_PULL_EN, c->pull_en, n);
	ret |= aw951xx_i2c_read_block(c, AW_REG_PULL_SEL, c->pull, n);
	ret |= aw951xx_i2c_read_block(c, AW_REG_DRIVE_MODE, c->drive_mode, n);
	ret |= aw951xx_i2c_read_block(c, AW_REG_DRIVE, c->drive, 2 * n);
	ret |= aw951xx_i2c_read_block(c, AW_REG_OUTPUT, c->val, n);
	ret |= aw951xx_i2c_read_block(c, AW_REG_CONFIG, c->dir, n);
	dev_info(dev, "gpio_pull_en: %*ph\n", n, c->pull_en);
	dev_info(dev, "gpio_pull: %*ph\n", n, c->pull);
	dev_info(dev, "gpio_drive_mode: %*ph\n", n, c->drive_mode);
	dev_info(dev, "gpio_drive: %*ph\n", 2 * n, c->drive);
	dev_info(dev, "gpio_val: %*ph\n", n, c->val);
	dev_info(dev, "gpio_dir: %*ph\n", n, c->dir);
	return ret;
}

static void kick_poll(struct aw951xx *c)
{
	mutex_lock(&aw951xx_read_op_mutex);
	cancel_delayed_work(&c->poll_work);
	queue_delayed_work(c->wq, &c->poll_work, AW_POLL_DELAY);
	mutex_unlock(&aw951xx_read_op_mutex);
}

static void aw951xx_poll_wait_work(struct work_struct *w)
{
	struct aw951xx *c = container_of(to_delayed_work(w), struct aw951xx, poll_work);

	wake_up_interruptible(&c->wait_queue);
}

/* Caller holds c->lock. */
static int set_output_locked(struct aw951xx *c, unsigned int off, int value)
{
	unsigned int p = off / 8;
	u8 bit = BIT(off % 8), old = c->val[p];
	int ret;

	c->touched[p] |= bit;
	c->val[p] = value ? old | bit : old & ~bit;
	if (c->val[p] != old)
		c->changed = true;
	ret = aw951xx_i2c_write(c, AW_REG_OUTPUT + p, c->val[p]);
	kick_poll(c);
	return ret;
}

static int set_dir_locked(struct aw951xx *c, unsigned int off, bool input)
{
	unsigned int p = off / 8;
	u8 bit = BIT(off % 8);

	c->touched[p] |= bit;
	if (input)
		c->dir[p] |= bit;
	else
		c->dir[p] &= ~bit;
	return aw951xx_i2c_write(c, AW_REG_CONFIG + p, c->dir[p]);
}

static int aw951xx_gpio_direction_input(struct gpio_chip *gc, unsigned int off)
{
	struct aw951xx *c = gpiochip_get_data(gc);
	int ret;

	mutex_lock(&c->lock);
	ret = set_dir_locked(c, off, true);
	mutex_unlock(&c->lock);
	return ret;
}

static int aw951xx_gpio_direction_output(struct gpio_chip *gc, unsigned int off, int value)
{
	struct aw951xx *c = gpiochip_get_data(gc);
	int ret;

	mutex_lock(&c->lock);
	ret = set_output_locked(c, off, value);
	if (!ret)
		ret = set_dir_locked(c, off, false);
	mutex_unlock(&c->lock);
	return ret;
}

static int read_bit(struct aw951xx *c, u8 reg, unsigned int off)
{
	u8 v = 0;
	int ret;

	mutex_lock(&c->lock);
	ret = aw951xx_i2c_read(c, reg + off / 8, &v);
	mutex_unlock(&c->lock);
	return ret ?: (v >> (off % 8)) & 1;
}

static int aw951xx_gpio_get_value(struct gpio_chip *gc, unsigned int off)
{
	return read_bit(gpiochip_get_data(gc), AW_REG_INPUT, off);
}

/* CONFIG bit 1 = input, which is GPIO_LINE_DIRECTION_IN (1). */
static int aw951xx_gpio_get_direction(struct gpio_chip *gc, unsigned int off)
{
	return read_bit(gpiochip_get_data(gc), AW_REG_CONFIG, off);
}

static int aw951xx_gpio_set_value(struct gpio_chip *gc, unsigned int off, int value)
{
	struct aw951xx *c = gpiochip_get_data(gc);
	int ret;

	mutex_lock(&c->lock);
	ret = set_output_locked(c, off, value);
	mutex_unlock(&c->lock);

	return ret < 0 ? ret : 0;
}

static int aw951xx_gpio_of_xlate(struct gpio_chip *gc, const struct of_phandle_args *spec, u32 *flags)
{
	if (flags)
		*flags = spec->args[1];
	return spec->args[0];
}

/* ---- irqchip (nested, threaded: the parent line is serviced over I2C) ---- */

static void aw951xx_irq_mask(struct irq_data *d)
{
	struct gpio_chip *gc = irq_data_get_irq_chip_data(d);
	struct aw951xx *c = gpiochip_get_data(gc);
	irq_hw_number_t hw = irqd_to_hwirq(d);

	c->irq_mask[hw / 8] &= ~BIT(hw % 8);
	gpiochip_disable_irq(gc, hw);
}

static void aw951xx_irq_unmask(struct irq_data *d)
{
	struct gpio_chip *gc = irq_data_get_irq_chip_data(d);
	struct aw951xx *c = gpiochip_get_data(gc);
	irq_hw_number_t hw = irqd_to_hwirq(d);

	gpiochip_enable_irq(gc, hw);
	c->irq_mask[hw / 8] |= BIT(hw % 8);
}

static int aw951xx_irq_set_type(struct irq_data *d, unsigned int type)
{
	struct aw951xx *c = gpiochip_get_data(irq_data_get_irq_chip_data(d));
	irq_hw_number_t hw = irqd_to_hwirq(d);
	unsigned int p = hw / 8;
	u8 bit = BIT(hw % 8);

	c->irq_trig_high[p] &= ~bit;
	c->irq_trig_low[p] &= ~bit;
	c->irq_trig_edge[p] &= ~bit;
	switch (type) {
	case IRQ_TYPE_LEVEL_HIGH:
		c->irq_trig_high[p] |= bit;
		c->irq_type[hw] = 0;
		break;
	case IRQ_TYPE_LEVEL_LOW:
		c->irq_trig_low[p] |= bit;
		c->irq_type[hw] = 0;
		break;
	case IRQ_TYPE_EDGE_RISING:
	case IRQ_TYPE_EDGE_FALLING:
	case IRQ_TYPE_EDGE_BOTH:
		c->irq_trig_edge[p] |= bit;
		c->irq_type[hw] = type;	/* 1 rising, 2 falling, 3 both */
		break;
	default:
		dev_err(&c->client->dev, "irq %d: unsupported type %d\n", d->irq, type);
		c->irq_type[hw] = 0;
		break;
	}
	return 0;
}

static int aw951xx_irq_set_wake(struct irq_data *d, unsigned int on)
{
	struct aw951xx *c = gpiochip_get_data(irq_data_get_irq_chip_data(d));

	return irq_set_irq_wake(c->client->irq, on);
}

static void aw951xx_irq_bus_lock(struct irq_data *d)
{
	struct aw951xx *c = gpiochip_get_data(irq_data_get_irq_chip_data(d));

	mutex_lock(&c->irq_lock);
}

static void aw951xx_irq_bus_sync_unlock(struct irq_data *d)
{
	struct gpio_chip *gc = irq_data_get_irq_chip_data(d);
	struct aw951xx *c = gpiochip_get_data(gc);
	irq_hw_number_t hw = irqd_to_hwirq(d);
	unsigned int shift = (hw % 4) * 2, p, n = aw_nport(c);
	u8 v = 0, inv[AW_MAX_PORT], dir[AW_MAX_PORT] = {};

	/* irq type field for this pin */
	aw951xx_i2c_read(c, AW_REG_IRQ_TYPE + hw / 4, &v);
	v = (v & ~(3 << shift)) | ((c->irq_type[hw] & 3) << shift);
	aw951xx_i2c_write(c, AW_REG_IRQ_TYPE + hw / 4, v);

	aw951xx_i2c_write_block(c, AW_REG_IRQ_MASK, c->irq_mask, n);
	for (p = 0; p < n; p++)
		inv[p] = ~c->irq_mask[p];
	aw951xx_i2c_write_block(c, AW_REG_IRQ_EN_N, inv, n);

	/* any pin with a trigger configured must be an input */
	aw951xx_i2c_read_block(c, AW_REG_CONFIG, dir, n);
	for (p = 0; p < n; p++) {
		unsigned long pend = (c->irq_trig_high[p] | c->irq_trig_low[p] |
				      c->irq_trig_edge[p]) & ~dir[p];
		unsigned int b;

		for_each_set_bit(b, &pend, 8)
			aw951xx_gpio_direction_input(gc, p * 8 + b);
	}
	mutex_unlock(&c->irq_lock);
}

static irqreturn_t aw951xx_irq_handler(int irq, void *data)
{
	struct aw951xx *c = data;
	u8 status[AW_MAX_PORT] = {}, in[AW_MAX_PORT] = {}, trig[AW_MAX_PORT];
	unsigned long pending[AW_MAX_PORT];
	unsigned int p, b, n = aw_nport(c), handled = 0;

	mutex_lock(&c->lock);
	if (aw951xx_i2c_read_block(c, AW_REG_IRQ_STATUS, status, n)) {
		mutex_unlock(&c->lock);
		return IRQ_NONE;
	}
	aw951xx_i2c_read_block(c, AW_REG_INPUT, in, n);
	for (p = 0; p < n; p++)
		trig[p] = c->irq_trig_high[p] | c->irq_trig_low[p] | c->irq_trig_edge[p];
	if (aw951xx_i2c_write_block(c, AW_REG_IRQ_TRIG, trig, n)) {
		mutex_unlock(&c->lock);
		return IRQ_NONE;
	}
	/* level-high needs the pin high, level-low needs it low, edges always */
	for (p = 0; p < n; p++)
		pending[p] = ((c->irq_trig_low[p] & ~in[p]) | c->irq_trig_edge[p] |
			      (c->irq_trig_high[p] & in[p])) & status[p];
	mutex_unlock(&c->lock);

	for (p = 0; p < n; p++)
		for_each_set_bit(b, &pending[p], 8) {
			handle_nested_irq(irq_find_mapping(c->gc.irq.domain, p * 8 + b));
			handled++;
		}
	return IRQ_RETVAL(handled);
}

static const struct irq_chip aw951xx_irq_chip = {
	.name = "aw951xx",
	.irq_mask = aw951xx_irq_mask,
	.irq_unmask = aw951xx_irq_unmask,
	.irq_set_type = aw951xx_irq_set_type,
	.irq_set_wake = aw951xx_irq_set_wake,
	.irq_bus_lock = aw951xx_irq_bus_lock,
	.irq_bus_sync_unlock = aw951xx_irq_bus_sync_unlock,
	.flags = IRQCHIP_IMMUTABLE,
	GPIOCHIP_IRQ_RESOURCE_HELPERS,
};

static int aw951xx_irq_setup(struct aw951xx *c, int irq_base)
{
	struct device *dev = &c->client->dev;
	struct gpio_irq_chip *girq = &c->gc.irq;
	int ret;

	if (irq_base == -1 || !c->client->irq || !(c->driver_data & AW_ID_HAS_IRQ))
		return 0;

	mutex_init(&c->irq_lock);
	ret = devm_request_threaded_irq(dev, c->client->irq, NULL, aw951xx_irq_handler,
					IRQF_ONESHOT | IRQF_TRIGGER_FALLING | IRQF_SHARED,
					dev_name(dev), c);
	if (ret) {
		dev_err(dev, "failed to request irq %d\n", c->client->irq);
		return ret;
	}
	gpio_irq_chip_set_chip(girq, &aw951xx_irq_chip);
	girq->parent_handler = NULL;
	girq->num_parents = 0;
	girq->parents = NULL;
	girq->default_type = IRQ_TYPE_NONE;
	girq->handler = handle_simple_irq;
	girq->threaded = true;
	girq->first = irq_base;
	return 0;
}

/* ---- pinctrl / pinconf ---- */

static const struct pinctrl_pin_desc aw95124_pins[AW_MAX_GPIO] = {
	PINCTRL_PIN(0, "gpio0"),   PINCTRL_PIN(1, "gpio1"),   PINCTRL_PIN(2, "gpio2"),
	PINCTRL_PIN(3, "gpio3"),   PINCTRL_PIN(4, "gpio4"),   PINCTRL_PIN(5, "gpio5"),
	PINCTRL_PIN(6, "gpio6"),   PINCTRL_PIN(7, "gpio7"),   PINCTRL_PIN(8, "gpio8"),
	PINCTRL_PIN(9, "gpio9"),   PINCTRL_PIN(10, "gpio10"), PINCTRL_PIN(11, "gpio11"),
	PINCTRL_PIN(12, "gpio12"), PINCTRL_PIN(13, "gpio13"), PINCTRL_PIN(14, "gpio14"),
	PINCTRL_PIN(15, "gpio15"), PINCTRL_PIN(16, "gpio16"), PINCTRL_PIN(17, "gpio17"),
	PINCTRL_PIN(18, "gpio18"), PINCTRL_PIN(19, "gpio19"), PINCTRL_PIN(20, "gpio20"),
	PINCTRL_PIN(21, "gpio21"), PINCTRL_PIN(22, "gpio22"), PINCTRL_PIN(23, "gpio23"),
};

static int aw951xx_pinctrl_get_groups_count(struct pinctrl_dev *pctldev) { return 0; }
static const char *aw951xx_pinctrl_get_group_name(struct pinctrl_dev *pctldev, unsigned int g) { return NULL; }
static int aw951xx_pinctrl_get_group_pins(struct pinctrl_dev *pctldev, unsigned int g,
					  const unsigned int **pins, unsigned int *num)
{
	return -ENOTSUPP;
}

static const struct pinctrl_ops aw951xx_pinctrl_ops = {
	.get_groups_count = aw951xx_pinctrl_get_groups_count,
	.get_group_name = aw951xx_pinctrl_get_group_name,
	.get_group_pins = aw951xx_pinctrl_get_group_pins,
	.dt_node_to_map = pinconf_generic_dt_node_to_map_pin,
	.dt_free_map = pinconf_generic_dt_free_map,
};

static int aw951xx_pinconf_get(struct pinctrl_dev *pctldev, unsigned int pin, unsigned long *config)
{
	struct aw951xx *c = pinctrl_dev_get_drvdata(pctldev);
	enum pin_config_param param = pinconf_to_config_param(*config);
	u8 v = 0, bit = BIT(pin % 8);
	u32 arg;
	int ret;

	switch (param) {
	case PIN_CONFIG_BIAS_DISABLE:
		ret = aw951xx_i2c_read(c, AW_REG_PULL_EN + pin / 8, &v);
		arg = !(v & bit);
		break;
	case PIN_CONFIG_BIAS_PULL_UP:
	case PIN_CONFIG_BIAS_PULL_DOWN:
		ret = aw951xx_i2c_read(c, AW_REG_PULL_SEL + pin / 8, &v);
		arg = (param == PIN_CONFIG_BIAS_PULL_UP) == !!(v & bit);
		break;
	case PIN_CONFIG_DRIVE_OPEN_DRAIN:
	case PIN_CONFIG_DRIVE_PUSH_PULL:
		ret = aw951xx_i2c_read(c, AW_REG_DRIVE_MODE + pin / 8, &v);
		arg = (param == PIN_CONFIG_DRIVE_OPEN_DRAIN) == !!(v & bit);
		break;
	case PIN_CONFIG_DRIVE_STRENGTH:
		/* binary reads 2 bits from bit 0 regardless of pin%4: kept as-is */
		ret = aw951xx_i2c_read(c, AW_REG_DRIVE + pin / 4, &v);
		arg = v & 3;
		break;
	case PIN_CONFIG_INPUT_ENABLE:
		ret = aw951xx_i2c_read(c, AW_REG_CONFIG + pin / 8, &v);
		arg = !!(v & bit);
		break;
	case PIN_CONFIG_LEVEL:
		ret = aw951xx_i2c_read(c, AW_REG_OUTPUT + pin / 8, &v);
		arg = !!(v & bit);
		break;
	default:
		return -ENOTSUPP;
	}
	if (ret)
		return ret;
	*config = pinconf_to_config_packed(param, arg);
	return 0;
}

static int aw951xx_pinconf_set(struct pinctrl_dev *pctldev, unsigned int pin,
			       unsigned long *configs, unsigned int num)
{
	struct aw951xx *c = pinctrl_dev_get_drvdata(pctldev);
	unsigned int p = pin / 8, i;
	u8 bit = BIT(pin % 8);
	int ret = 0;

	if (pin >= AW_MAX_GPIO)
		return -EINVAL;

	mutex_lock(&c->lock);
	for (i = 0; i < num && !ret; i++) {
		enum pin_config_param param = pinconf_to_config_param(configs[i]);
		u32 arg = pinconf_to_config_argument(configs[i]);

		c->touched[p] |= bit;
		switch (param) {
		case PIN_CONFIG_BIAS_PULL_UP:
		case PIN_CONFIG_BIAS_PULL_DOWN:
			if (param == PIN_CONFIG_BIAS_PULL_UP)
				c->pull[p] |= bit;
			else
				c->pull[p] &= ~bit;
			ret = aw951xx_i2c_write(c, AW_REG_PULL_SEL + p, c->pull[p]);
			if (ret)
				break;
			fallthrough;
		case PIN_CONFIG_BIAS_DISABLE:
			if (param == PIN_CONFIG_BIAS_DISABLE)
				c->pull_en[p] &= ~bit;
			else
				c->pull_en[p] |= bit;
			ret = aw951xx_i2c_write(c, AW_REG_PULL_EN + p, c->pull_en[p]);
			break;
		case PIN_CONFIG_DRIVE_OPEN_DRAIN:
		case PIN_CONFIG_DRIVE_PUSH_PULL:
			if (param == PIN_CONFIG_DRIVE_OPEN_DRAIN)
				c->drive_mode[p] |= bit;
			else
				c->drive_mode[p] &= ~bit;
			ret = aw951xx_i2c_write(c, AW_REG_DRIVE_MODE + p, c->drive_mode[p]);
			break;
		case PIN_CONFIG_DRIVE_STRENGTH: {
			unsigned int shift = (pin % 4) * 2;

			if (arg > 3) {
				ret = -ENOTSUPP;
				break;
			}
			c->drive[pin / 4] = (c->drive[pin / 4] & ~(3 << shift)) | (arg << shift);
			ret = aw951xx_i2c_write(c, AW_REG_DRIVE + pin / 4, c->drive[pin / 4]);
			break;
		}
		case PIN_CONFIG_LEVEL:
			ret = set_output_locked(c, pin, arg);
			if (!ret)
				ret = set_dir_locked(c, pin, false);
			break;
		case PIN_CONFIG_INPUT_ENABLE:
			ret = set_dir_locked(c, pin, true);
			break;
		default:
			ret = -ENOTSUPP;
			break;
		}
	}
	mutex_unlock(&c->lock);
	return ret;
}

static const struct pinconf_ops aw951xx_pinconf_ops = {
	.pin_config_get = aw951xx_pinconf_get,
	.pin_config_set = aw951xx_pinconf_set,
	.is_generic = true,
};

/* ---- class attributes (/sys/class/ex_gpio/) ---- */

#define to_chip(cls) container_of((struct class *)(cls), struct aw951xx, io_class)

static ssize_t chipid_show(const struct class *cls, const struct class_attribute *a, char *buf)
{
	u8 v = 0;
	int ret = aw951xx_i2c_read(to_chip(cls), AW_REG_CHIPID, &v);

	return ret ? sysfs_emit(buf, "read chipid fail=%d\n", ret) :
		     sysfs_emit(buf, "read chipid=0x%02X\n", v);
}

static ssize_t reg_show(const struct class *cls, const struct class_attribute *a, char *buf)
{
	struct aw951xx *c = to_chip(cls);
	int len = 0, r;
	u8 v;

	for (r = 0; r < 0xff; r++) {
		if (!(aw951xx_reg_access[r] & REG_R))
			continue;
		if (aw951xx_i2c_read(c, r, &v)) {
			dev_err(&c->client->dev, "error: read register fail\n");
			return -EINVAL;
		}
		len += sysfs_emit_at(buf, len, "reg[0x%02X]=0x%02X\n", r, v);
	}
	return len;
}

static ssize_t reg_store(const struct class *cls, const struct class_attribute *a,
			 const char *buf, size_t count)
{
	struct aw951xx *c = to_chip(cls);
	unsigned int reg, val;

	if (sscanf(buf, "%x %x", &reg, &val) != 2)
		return count;
	if (reg >= 0xff || val > 0xff)
		return -EINVAL;
	if (!(aw951xx_reg_access[reg] & REG_W)) {
		dev_err(&c->client->dev, "no permission to write 0x%02X register\n", reg);
		return -EINVAL;
	}
	if (aw951xx_i2c_write(c, reg, val)) {
		dev_err(&c->client->dev, "error: write register fail\n");
		return -EINVAL;
	}
	testaddr = reg;
	return count;
}

static ssize_t get_gpio_status_show(const struct class *cls, const struct class_attribute *a,
				    char *buf)
{
	struct aw951xx *c = to_chip(cls);
	int len = 0;

	if (aw951xx_get_gpio_cfg(c))
		dev_err(&c->client->dev, "Failed to get GPIO cfg\n");
	len += sysfs_emit_at(buf, len, "gpio_pull_en: 0x%02X, 0x%02X, 0x%02X\n",
			     c->pull_en[0], c->pull_en[1], c->pull_en[2]);
	len += sysfs_emit_at(buf, len, "gpio_pull: 0x%02X, 0x%02X, 0x%02X\n",
			     c->pull[0], c->pull[1], c->pull[2]);
	len += sysfs_emit_at(buf, len, "gpio_drive_mode: 0x%02X, 0x%02X, 0x%02X\n",
			     c->drive_mode[0], c->drive_mode[1], c->drive_mode[2]);
	len += sysfs_emit_at(buf, len, "gpio_drive: 0x%02X, 0x%02X, 0x%02X, 0x%02X, 0x%02X, 0x%02X\n",
			     c->drive[0], c->drive[1], c->drive[2], c->drive[3], c->drive[4], c->drive[5]);
	len += sysfs_emit_at(buf, len, "gpio_val: 0x%02X, 0x%02X, 0x%02X\n",
			     c->val[0], c->val[1], c->val[2]);
	len += sysfs_emit_at(buf, len, "gpio_dir: 0x%02X, 0x%02X, 0x%02X\n",
			     c->dir[0], c->dir[1], c->dir[2]);
	return len;
}

/* Writing a positive number selects the "awgpio_test" pinctrl state. */
static ssize_t get_gpio_status_store(const struct class *cls, const struct class_attribute *a,
				     const char *buf, size_t count)
{
	struct aw951xx *c = to_chip(cls);
	struct device *dev = &c->client->dev;
	unsigned int v;

	if (kstrtouint(buf, 0, &v))
		return -EINVAL;
	if (!v)
		return count;
	c->pinctrl = devm_pinctrl_get(dev);
	if (IS_ERR_OR_NULL(c->pinctrl))
		dev_info(dev, "get pinctrl fail\n");
	c->test_state = pinctrl_lookup_state(c->pinctrl, "awgpio_test");
	if (IS_ERR_OR_NULL(c->test_state))
		dev_info(dev, "Failed to get gpio_chip_int pinctrl handle\n");
	if (pinctrl_select_state(c->pinctrl, c->test_state))
		dev_info(dev, "Failed to select gpio_chip_int pinctrl\n");
	dev_info(dev, "pinctrl test end\n");
	return count;
}

static ssize_t monitor_info_show(const struct class *cls, const struct class_attribute *a, char *buf)
{
	struct aw951xx *c = to_chip(cls);

	return sysfs_emit(buf, "aw timestamp=%lld i2c_cnt=%d reset_cnt=%d\n",
			  c->probe_ms, c->i2c_retry_cnt, c->reset_retry_cnt);
}

static ssize_t r_reg_show(const struct class *cls, const struct class_attribute *a, char *buf)
{
	struct aw951xx *c = to_chip(cls);
	u8 v = 0;

	if (aw951xx_i2c_read(c, testaddr, &v)) {
		dev_err(&c->client->dev, "read register fail\n");
		return -EINVAL;
	}
	return sysfs_emit(buf, "reg[0x%02X]=0x%02X\n", testaddr, v);
}

static ssize_t r_reg_store(const struct class *cls, const struct class_attribute *a,
			   const char *buf, size_t count)
{
	unsigned int v;
	int ret = kstrtouint(buf, 0, &v);

	if (ret < 0)
		return ret;
	testaddr = v;
	return (v & 0xff) == 0xff ? -EINVAL : count;
}

static ssize_t exgpio_debug_show(const struct class *cls, const struct class_attribute *a, char *buf)
{
	return sysfs_emit(buf, "debug_enabled=%d\n", debug_enabled);
}

static ssize_t exgpio_debug_store(const struct class *cls, const struct class_attribute *a,
				  const char *buf, size_t count)
{
	int ret = kstrtouint(buf, 0, &debug_enabled);

	return ret < 0 ? ret : count;
}

static CLASS_ATTR_RO(chipid);
static CLASS_ATTR_RW(reg);
static CLASS_ATTR_RW(get_gpio_status);
static CLASS_ATTR_RO(monitor_info);
static CLASS_ATTR_RW(r_reg);
static CLASS_ATTR_RW(exgpio_debug);

static struct attribute *io_class_attrs[] = {
	&class_attr_chipid.attr, &class_attr_reg.attr, &class_attr_get_gpio_status.attr,
	&class_attr_monitor_info.attr, &class_attr_r_reg.attr, &class_attr_exgpio_debug.attr,
	NULL,
};
ATTRIBUTE_GROUPS(io_class);

/* ---- /dev/ex_gpio ---- */

static int ex_gpio_open(struct inode *inode, struct file *f)
{
	if (!try_module_get(THIS_MODULE))
		return -ENODEV;
	f->private_data = g_ex_gpio;
	return 0;
}

static int ex_gpio_release(struct inode *inode, struct file *f)
{
	f->private_data = NULL;
	module_put(THIS_MODULE);
	return 0;
}


static ssize_t ex_gpio_read(struct file *f, char __user *ubuf, size_t count, loff_t *pos)
{
	struct aw951xx *c = f->private_data;
	ssize_t n;
	int ret;

	if (!c)
		return -EINVAL;
	if (*pos >= 10)
		return 0;
	count = min_t(size_t, count, 10 - *pos);

	mutex_lock(&c->lock);
	n = aw_nport(c);
	ret = copy_to_user(ubuf, c->val, n);
	mutex_unlock(&c->lock);
	if (ret) {
		dev_err(&c->client->dev, "%s: copy to user fail\n", __func__);
		return -EFAULT;
	}
	return count;
}

/* Any write just forces a change notification. */
static ssize_t ex_gpio_write(struct file *f, const char __user *ubuf, size_t count, loff_t *pos)
{
	struct aw951xx *c = f->private_data;

	c->changed = true;
	kick_poll(c);
	return count;
}

static __poll_t ex_gpio_poll(struct file *f, poll_table *wait)
{
	struct aw951xx *c = f->private_data;
	__poll_t mask = 0;

	poll_wait(f, &c->wait_queue, wait);
	mutex_lock(&c->lock);
	if (c->changed) {
		c->changed = false;
		mask = EPOLLIN | EPOLLRDNORM;
	}
	mutex_unlock(&c->lock);
	return mask;
}

static const struct file_operations ex_gpio_fops = {
	.owner = THIS_MODULE,
	.open = ex_gpio_open,
	.release = ex_gpio_release,
	.read = ex_gpio_read,
	.write = ex_gpio_write,
	.poll = ex_gpio_poll,
};

static struct miscdevice ex_gpio_misc = {
	.minor = MISC_DYNAMIC_MINOR,
	.name = "ex_gpio",
	.fops = &ex_gpio_fops,
};

/* ---- probe ---- */

static int aw951xx_check_chipid(struct aw951xx *c)
{
	struct device *dev = &c->client->dev;
	int tries, ret;
	u8 id;

	for (tries = 0; tries < 2; tries++) {
		id = 0;
		ret = aw951xx_i2c_read(c, AW_REG_CHIPID, &id);
		if (ret)
			return ret;
		if (id == AW_CHIPID_QNR || id == AW_CHIPID_FOR) {
			dev_info(dev, id == AW_CHIPID_QNR ? "AW95124QNR OK\n" : "AW95124FOR OK\n");
			return 0;
		}
		dev_err(dev, "error: chipid= 0x%02X\n", id);
		usleep_range(1000, 1100);
	}
	dev_info(dev, "chipid check error\n");
	return -EINVAL;
}

/* Applies the DT "gpio_ex_info" register/value pairs. */
static int aw951xx_gpio_init(struct aw951xx *c)
{
	struct device *dev = &c->client->dev;
	const u8 *seq;
	int len, i, ret;

	seq = of_get_property(dev->of_node, "gpio_ex_info", &len);
	if (!seq)
		return -ENODATA;
	for (i = 0; i + 1 < len; i += 2) {
		ret = aw951xx_i2c_write(c, seq[i], seq[i + 1]);
		if (ret)
			return ret;
		dev_info(dev, "i = %d, reg:0x%02X, data:0x%02X", i, seq[i], seq[i + 1]);
	}
	return 0;
}

static int aw951xx_get_reset_pin(struct aw951xx *c)
{
	struct device *dev = &c->client->dev;

	c->reset_gpio = of_get_named_gpio(dev->of_node, "reset-gpio", 0);
	if (c->reset_gpio < 0) {
		dev_err(dev, "%s: dts don't provide reset-gpio\n", __func__);
		return -EINVAL;
	}
	if (gpio_request(c->reset_gpio, "aw951xx-reset")) {
		dev_err(dev, "%s: unable to request gpio [%d]\n", __func__, c->reset_gpio);
		c->reset_gpio = -1;
		return -EBUSY;
	}
	return 0;
}

/* The sync line is best-effort in the original: failures are only logged. */
static void aw951xx_get_sync_pin(struct aw951xx *c)
{
	struct device *dev = &c->client->dev;

	c->pinctrl = devm_pinctrl_get(dev);
	if (IS_ERR_OR_NULL(c->pinctrl))
		dev_info(dev, "get pinctrl fail\n");
	c->sync_state = pinctrl_lookup_state(c->pinctrl, "gpio_i2c_sync");
	if (IS_ERR_OR_NULL(c->sync_state))
		dev_info(dev, "Failed to get gpio_i2c_sync pinctrl handle\n");
	if (pinctrl_select_state(c->pinctrl, c->sync_state))
		dev_info(dev, "Failed to select gpio_i2c_sync pinctrl\n");

	c->sync_gpio = of_get_named_gpio(dev->of_node, "aw_i2c_sync_gpio", 0);
	if (c->sync_gpio < 0)
		dev_err(dev, "%s: dts don't provide aw_i2c_sync_gpio\n", __func__);
	if (gpio_request(c->sync_gpio, "aw951xx_gpio_sync"))
		dev_err(dev, "%s: unable to request gpio [%d]\n", __func__, c->sync_gpio);
	c->sync_desc = gpio_to_desc(c->sync_gpio);
	if (!c->sync_desc)
		dev_err(dev, "%s: Failed to get SYNC GPIO %d\n", __func__, c->sync_gpio);
}

static int aw951xx_pinctrl_setup(struct aw951xx *c)
{
	struct device *dev = &c->client->dev;

	c->pctldesc.name = dev_name(dev);
	c->pctldesc.pins = aw95124_pins;
	c->pctldesc.npins = c->gc.ngpio;
	c->pctldesc.pctlops = &aw951xx_pinctrl_ops;
	c->pctldesc.confops = &aw951xx_pinconf_ops;
	c->pctldesc.owner = THIS_MODULE;
	c->pctldev = devm_pinctrl_register(dev, &c->pctldesc, c);
	if (IS_ERR(c->pctldev)) {
		dev_err(dev, "Couldn't register pinctrl driver\n");
		return PTR_ERR(c->pctldev);
	}
	return 0;
}

static bool aw_is_ftm(void)
{
	int m = get_boot_mode();

	return m == MSM_BOOT_MODE_FACTORY || m == MSM_BOOT_MODE_RF || m == MSM_BOOT_MODE_WLAN;
}

/*
 * In factory/RF/WLAN boot modes every step is attempted and failures are
 * only logged, so the expander stays reachable for test tools; otherwise
 * the first failure aborts probe. This mirrors the two probe paths in the
 * binary.
 */
static int aw951xx_probe(struct i2c_client *client)
{
	const struct i2c_device_id *id = i2c_client_get_device_id(client);
	struct aw951xx_platform_data *pdata = dev_get_platdata(&client->dev);
	struct device *dev = &client->dev;
	bool ftm;
	struct aw951xx *c;
	bool class_ok = false;
	int irq_base = 0, ret;

#define STEP(expr, msg) do { ret = (expr); if (ret) { dev_err(dev, msg); if (!ftm) goto fail; } } while (0)

	if (!id) {
		dev_err(dev, "Failed to get device ID\n");
		return -ENOMEM;
	}
	pr_info("%s: %s\n", __func__, AW_DRV_VERSION);

	c = devm_kzalloc(dev, sizeof(*c), GFP_KERNEL);
	if (!c)
		return -ENOMEM;

	c->gc.base = -1;
	if (pdata) {
		irq_base = pdata->irq_base;
		c->gc.base = pdata->gpio_base;
		c->gc.names = pdata->names;
	}
	c->client = client;
	c->driver_data = id->driver_data;
	i2c_set_clientdata(client, c);
	mutex_init(&c->lock);
	mutex_init(&c->synclock);
	init_waitqueue_head(&c->wait_queue);
	c->wq = alloc_workqueue("aw951xx_monitor", WQ_HIGHPRI | WQ_UNBOUND | WQ_MEM_RECLAIM, 1);
	if (!c->wq)
		return -ENOMEM;
	INIT_DELAYED_WORK(&c->poll_work, aw951xx_poll_wait_work);

	ret = aw951xx_get_reset_pin(c);
	if (ret) {
		dev_err(dev, "Failed get aw reset_pin\n");
		goto fail;
	}
	aw951xx_get_sync_pin(c);

	ftm = aw_is_ftm();
	dev_info(dev, "aw951xx_probe enter %sftm\n", ftm ? "" : "not ");

	STEP(aw951xx_check_chipid(c), "Failed to check chip ID\n");
	STEP(aw951xx_gpio_init(c), "Failed to initialize GPIO\n");

	c->gc.label = dev_name(dev);
	c->gc.parent = dev;
	c->gc.owner = THIS_MODULE;
	c->gc.ngpio = c->driver_data & 0xff;
	c->gc.can_sleep = true;
	c->gc.of_gpio_n_cells = 2;
	c->gc.of_xlate = aw951xx_gpio_of_xlate;
	c->gc.request = gpiochip_generic_request;
	c->gc.free = gpiochip_generic_free;
	c->gc.get_direction = aw951xx_gpio_get_direction;
	c->gc.direction_input = aw951xx_gpio_direction_input;
	c->gc.direction_output = aw951xx_gpio_direction_output;
	c->gc.get = aw951xx_gpio_get_value;
	c->gc.set = aw951xx_gpio_set_value;

	STEP(aw951xx_irq_setup(c, irq_base), "Failed to setup IRQ\n");
	STEP(devm_gpiochip_add_data(dev, &c->gc, c), "Failed to add GPIO chip\n");
	STEP(aw951xx_pinctrl_setup(c), "Failed to setup pinctrl\n");

	c->io_class.name = "ex_gpio";
	c->io_class.class_groups = io_class_groups;
	ret = class_register(&c->io_class);
	class_ok = ret >= 0;
	if (ret < 0) {
		dev_err(dev, "registering ex_gpio failed\n");
		if (!ftm)
			goto fail;
	}
	STEP(aw951xx_get_gpio_cfg(c), "aw951xx_get_gpio_cfg failed\n");

	c->changed = true;
	g_ex_gpio = c;
	STEP(misc_register(&ex_gpio_misc), "misc_register failed\n");

	c->probe_ms = now_ms();
	dev_info(dev, "aw probe success of timestamp: %lld\n", c->probe_ms);
	return 0;
#undef STEP

fail:
	if (class_ok)
		class_unregister(&c->io_class);
	destroy_workqueue(c->wq);
	if (c->reset_gpio >= 0)
		gpio_free(c->reset_gpio);
	dev_info(dev, "%s:probe error\n", __func__);
	return ret;
}

static void aw951xx_remove(struct i2c_client *client)
{
	struct aw951xx *c = i2c_get_clientdata(client);

	if (c) {
		misc_deregister(&ex_gpio_misc);
		class_unregister(&c->io_class);
		cancel_delayed_work_sync(&c->poll_work);
		destroy_workqueue(c->wq);
		gpio_free(c->reset_gpio);
		if (c->sync_gpio >= 0)
			gpio_free(c->sync_gpio);
		pr_info("%s Class unregistered\n", __func__);
	}
}

static const struct i2c_device_id aw951xx_id[] = {
	{ "aw95116", 16 | AW_ID_HAS_IRQ },
	{ "aw95124", 24 | AW_ID_HAS_IRQ },
	{ }
};
MODULE_DEVICE_TABLE(i2c, aw951xx_id);

static const struct of_device_id aw951xx_of_match[] = {
	{ .compatible = "awinic,aw95116" },
	{ .compatible = "awinic,aw95124" },
	{ }
};
MODULE_DEVICE_TABLE(of, aw951xx_of_match);

static struct i2c_driver aw951xx_driver = {
	.driver = {
		.name = "aw951xx",
		.of_match_table = aw951xx_of_match,
	},
	.probe = aw951xx_probe,
	.remove = aw951xx_remove,
	.id_table = aw951xx_id,
};
module_i2c_driver(aw951xx_driver);

MODULE_DESCRIPTION("GPIO expander driver for AW951XX");
MODULE_LICENSE("GPL v2");
MODULE_SOFTDEP("pre: oplus_bsp_bootmode");
