// SPDX-License-Identifier: GPL-2.0

#include <linux/delay.h>
#include <linux/device.h>
#include <linux/fs.h>
#include <linux/gpio.h>
#include <linux/gpio/consumer.h>
#include <linux/interrupt.h>
#include <linux/list.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/of.h>
#include <linux/of_gpio.h>
#include <linux/pinctrl/consumer.h>
#include <linux/pm_wakeup.h>
#include <linux/regulator/consumer.h>
#include <linux/slab.h>
#include <linux/spi/spi.h>
#include <linux/uaccess.h>

#define TAG "[icc_mcu_driver] "
#define icc_info(fmt, ...)  pr_info(TAG "[%s] " fmt, __func__, ##__VA_ARGS__)
#define icc_err(fmt, ...)   pr_notice(TAG "[%s] " fmt, __func__, ##__VA_ARGS__)

#define ICC_DEV_NAME		"iccmcu_dev"
#define ICC_CLASS_NAME		"iccmcudev"
#define ICC_WAKE_JIFFIES	125

#define ICC_MAGIC		'z'
/* spidev-style config, magic 'z' instead of 'k' */
#define ICC_IOC_RD_MODE		_IOR(ICC_MAGIC, 1, __u8)
#define ICC_IOC_WR_MODE		_IOW(ICC_MAGIC, 1, __u8)
#define ICC_IOC_RD_LSB_FIRST	_IOR(ICC_MAGIC, 2, __u8)
#define ICC_IOC_WR_LSB_FIRST	_IOW(ICC_MAGIC, 2, __u8)
#define ICC_IOC_RD_BITS		_IOR(ICC_MAGIC, 3, __u8)
#define ICC_IOC_WR_BITS		_IOW(ICC_MAGIC, 3, __u8)
#define ICC_IOC_RD_MAX_SPEED	_IOR(ICC_MAGIC, 4, __u32)
#define ICC_IOC_WR_MAX_SPEED	_IOW(ICC_MAGIC, 4, __u32)
#define ICC_IOC_RESET_CONF	_IO(ICC_MAGIC, 5)
#define ICC_IOC_ENABLE_IRQ	_IO(ICC_MAGIC, 6)
#define ICC_IOC_DISABLE_IRQ	_IO(ICC_MAGIC, 7)
/* MCU lines */
#define ICC_IOC_RESET_PULSE	_IO(ICC_MAGIC, 0x14)
#define ICC_IOC_SET_RESET	_IOW(ICC_MAGIC, 0x14, int)
#define ICC_IOC_GET_RESET	_IOR(ICC_MAGIC, 0x14, int)
#define ICC_IOC_GET_ICC_IRQ	_IOR(ICC_MAGIC, 0x15, int)
#define ICC_IOC_SET_BYPASS	_IOW(ICC_MAGIC, 0x16, int)
#define ICC_IOC_GET_BYPASS	_IOR(ICC_MAGIC, 0x16, int)
#define ICC_IOC_SET_POWER	_IOW(ICC_MAGIC, 0x17, int)
#define ICC_IOC_GET_POWER	_IOR(ICC_MAGIC, 0x17, int)
#define ICC_IOC_ENABLE		_IO(ICC_MAGIC, 0x18)
#define ICC_IOC_DISABLE		_IO(ICC_MAGIC, 0x19)
#define ICC_IOC_GET_SPI_IRQ	_IOR(ICC_MAGIC, 0x1a, int)

enum { ICC_PWR_GPIO = 1, ICC_PWR_LDO = 2 };
enum { ICC_PLAT_SLEEP = 0, ICC_PLAT_SHUTDOWN = 1, ICC_PLAT_MAX = 2 };

struct icc_data {
	dev_t devt;
	spinlock_t spi_lock;
	struct spi_device *spi;
	struct list_head device_entry;
	struct mutex buf_lock;
	unsigned int users;
	u8 *tx_buffer;
	u8 *rx_buffer;
	u32 speed_hz;

	int spi_irq_gpio;
	int icc_irq_gpio;
	int rst_gpio;
	int bypass_gpio;
	int pwr_en_gpio;
	int ext_pwr_gpio;
	int power_type;
	int reset_r_pu_ao;
	int platform;
	int spi_irq;
	int icc_irq;
	struct fasync_struct *fasync;

	struct pinctrl *gpio_pinctrl, *spi_pinctrl;
	struct pinctrl_state *gpio_default, *gpio_active;
	struct pinctrl_state *spi_default, *spi_sleep, *spi_shutdown;
	struct regulator *vdd;
};

static LIST_HEAD(device_list);
static DEFINE_MUTEX(device_list_lock);
static int icc_major;
static struct class *icc_spi_class;
static struct wakeup_source *icc_wakelock;

static unsigned int bufsiz = 2048;
module_param(bufsiz, uint, 0444);
MODULE_PARM_DESC(bufsiz, "data bytes in biggest supported SPI message");

/* ---- SPI I/O ---- */

static struct spi_device *icc_get_spi(struct icc_data *d)
{
	struct spi_device *spi;

	spin_lock_irq(&d->spi_lock);
	spi = d->spi ? spi_dev_get(d->spi) : NULL;
	spin_unlock_irq(&d->spi_lock);
	return spi;
}

static ssize_t icc_sync(struct icc_data *d, struct spi_transfer *t)
{
	struct spi_message m;
	struct spi_device *spi;
	int ret;

	spi = icc_get_spi(d);
	if (!spi)
		return -ESHUTDOWN;
	t->speed_hz = spi->max_speed_hz;
	spi_message_init_with_transfers(&m, t, 1);
	ret = spi_sync(spi, &m);
	spi_dev_put(spi);
	return ret ?: m.actual_length;
}






static ssize_t icc_spi_read(struct file *f, char __user *buf, size_t count, loff_t *pos)
{
	struct icc_data *d = f->private_data;
	struct spi_transfer t = {};
	ssize_t ret;

	if (count > bufsiz)
		return -EMSGSIZE;
	memset(d->tx_buffer, 0, min_t(size_t, 4, bufsiz));
	memset(d->rx_buffer, 0, min_t(size_t, 4, bufsiz));

	mutex_lock(&d->buf_lock);
	t.tx_buf = d->tx_buffer;
	t.rx_buf = d->rx_buffer;
	t.len = count;
	ret = icc_sync(d, &t);
	if (ret > 0) {
		unsigned long missing = copy_to_user(buf, d->rx_buffer, ret);

		ret = missing == ret ? -EFAULT : ret - missing;
	}
	mutex_unlock(&d->buf_lock);
	return ret;
}

static ssize_t icc_spi_write(struct file *f, const char __user *buf, size_t count, loff_t *pos)
{
	struct icc_data *d = f->private_data;
	struct spi_transfer t = {};
	ssize_t ret;

	if (count > bufsiz)
		return -EMSGSIZE;
	memset(d->tx_buffer, 0, min_t(size_t, 4, bufsiz));

	mutex_lock(&d->buf_lock);
	if (copy_from_user(d->tx_buffer, buf, count)) {
		ret = -EFAULT;
	} else {
		t.tx_buf = d->tx_buffer;
		t.len = count;
		ret = icc_sync(d, &t);
	}
	mutex_unlock(&d->buf_lock);
	return ret;
}

static void icc_spi_setup_conf(struct icc_data *d)
{
	d->spi->mode = SPI_MODE_0;
	d->spi->bits_per_word = 8;
	if (spi_setup(d->spi))
		icc_info("%s, failed to setup spi conf\n", __func__);
}

/* ---- MCU lines ---- */

static int gpio_get(int gpio)
{
	return gpiod_get_raw_value(gpio_to_desc(gpio));
}

static void gpio_set(int gpio, int v)
{
	gpiod_set_raw_value(gpio_to_desc(gpio), v);
}

/* Drive @gpio to @v only if it isn't already there. */
static void icc_common_set_gpio_value(int gpio, int v)
{
	if (gpio < 0) {
		icc_err("%s: set gpio failed, gpio = %d\n", __func__, gpio);
		return;
	}
	if (gpio_get(gpio) != v) {
		gpio_set(gpio, v);
		icc_info("set gpio = %d, val=%d\n", gpio, v);
	}
}

static void icc_set_reset_gpio_value(struct icc_data *d, int v)
{
	if (d->reset_r_pu_ao == 1) {
		icc_info("reset_r_pu_ao=1,skip set reset gpio\n");
		return;
	}
	if (d->rst_gpio < 0) {
		icc_err("%s: set reset gpio failed\n", __func__);
		return;
	}
	if (gpio_get(d->rst_gpio) != v) {
		gpio_set(d->rst_gpio, v);
		icc_info("%s: set reset gpio val=%d\n", __func__, v);
	}
}

static int icc_select(struct pinctrl *p, struct pinctrl_state *s)
{
	return p ? pinctrl_select_state(p, s) : -1;
}

static int icc_enable(struct icc_data *d)
{
	int ret;

	ret = icc_select(d->gpio_pinctrl, d->gpio_active);
	if (ret < 0)
		icc_err("%s select icc_gpio_active fail, retval:%d\n", __func__, ret);
	icc_common_set_gpio_value(d->ext_pwr_gpio, 1);
	if (d->bypass_gpio < 0)
		icc_err("%s: set bypass gpio failed\n", __func__);
	else if (gpio_get(d->bypass_gpio))
		gpio_set(d->bypass_gpio, 0);
	icc_set_reset_gpio_value(d, 1);
	if (d->platform == ICC_PLAT_SLEEP && icc_select(d->spi_pinctrl, d->spi_default) < 0)
		icc_err("%s: select spi pinctrl active failed\n", __func__);
	return 0;
}

static int icc_disable(struct icc_data *d)
{
	int ret;

	ret = icc_select(d->gpio_pinctrl, d->gpio_default);
	if (ret < 0)
		icc_err("%s select icc_gpio_default fail, retval:%d\n", __func__, ret);
	icc_common_set_gpio_value(d->ext_pwr_gpio, 0);
	if (d->bypass_gpio < 0)
		icc_err("%s: set bypass gpio failed\n", __func__);
	else
		gpio_set(d->bypass_gpio, 1);
	icc_set_reset_gpio_value(d, 0);
	if (d->platform == ICC_PLAT_SHUTDOWN) {
		if (icc_select(d->spi_pinctrl, d->spi_shutdown) < 0)
			icc_err("%s: select spi pinctrl shutdown failed\n", __func__);
	} else if (d->platform == ICC_PLAT_SLEEP) {
		if (icc_select(d->spi_pinctrl, d->spi_sleep) < 0)
			icc_err("%s: select spi pinctrl sleep failed\n", __func__);
	} else {
		icc_err("%s: invaild power type %d\n", __func__, d->platform);
	}
	return 0;
}

static int icc_get_power(struct icc_data *d)
{
	if (d->power_type == ICC_PWR_LDO)
		return d->vdd && regulator_is_enabled(d->vdd) > 0;
	if (d->power_type == ICC_PWR_GPIO)
		return gpio_get(d->pwr_en_gpio);
	icc_info("%s: unkonw type\n", __func__);
	return -1;
}

static int icc_set_power(struct icc_data *d, int on)
{
	int en, ret = 0;

	if (d->power_type == ICC_PWR_GPIO) {
		gpio_set(d->pwr_en_gpio, on);
		return 0;
	}
	if (d->power_type != ICC_PWR_LDO) {
		icc_info("%s: unkonw type\n", __func__);
		return -1;
	}
	if (!d->vdd)
		return -1;
	en = regulator_is_enabled(d->vdd);
	icc_info(" regulator_is_enabled=%d\n", en);
	if (en < 0) {
		icc_err("regulator_is_enabled failed, result=%d, switch = %d\n", en, on);
		return -1;
	}
	if (!en && on)
		ret = regulator_enable(d->vdd);
	else if (en && !on)
		ret = regulator_disable(d->vdd);
	if (ret) {
		icc_err("%s: regulator failed, rc=%d, switch = %d\n", __func__, ret, on);
		return -1;
	}
	return 0;
}

/* ---- ioctl ---- */

static long icc_put_int(unsigned long arg, int v)
{
	return copy_to_user((int __user *)arg, &v, sizeof(v)) ? -1 : 0;
}

static long icc_spi_conf_ioctl(struct icc_data *d, unsigned int cmd, unsigned long arg)
{
	struct spi_device *spi;
	u32 save, v32;
	u8 v8;
	long ret = 0;

	spi = icc_get_spi(d);
	if (!spi)
		return -ESHUTDOWN;
	mutex_lock(&d->buf_lock);
	switch (cmd) {
	case ICC_IOC_RD_MODE:
		ret = put_user((u8)spi->mode, (u8 __user *)arg);
		break;
	case ICC_IOC_RD_LSB_FIRST:
		ret = put_user((spi->mode & SPI_LSB_FIRST) ? 1 : 0, (u8 __user *)arg);
		break;
	case ICC_IOC_RD_BITS:
		ret = put_user(spi->bits_per_word, (u8 __user *)arg);
		break;
	case ICC_IOC_RD_MAX_SPEED:
		ret = put_user(spi->max_speed_hz, (u32 __user *)arg);
		break;
	case ICC_IOC_WR_MODE:
		ret = get_user(v8, (u8 __user *)arg);
		if (ret)
			break;
		save = spi->mode;
		spi->mode = v8;
		ret = spi_setup(spi);
		if (ret < 0)
			spi->mode = save & 0xff;
		else
			icc_info("spi mode %02x\n", v8);
		break;
	case ICC_IOC_WR_LSB_FIRST:
		ret = get_user(v8, (u8 __user *)arg);
		if (ret)
			break;
		save = spi->mode;
		spi->mode = (save & ~0xfu) | (save & 7) | (v8 ? SPI_LSB_FIRST : 0);
		ret = spi_setup(spi);
		if (ret < 0)
			spi->mode = save & 0xff;
		else
			icc_info("%csb first\n", v8 ? 'l' : 'm');
		break;
	case ICC_IOC_WR_BITS:
		ret = get_user(v8, (u8 __user *)arg);
		if (ret)
			break;
		save = spi->bits_per_word;
		spi->bits_per_word = v8;
		ret = spi_setup(spi);
		if (ret < 0)
			spi->bits_per_word = save;
		else
			icc_info("%d bits per word\n", v8);
		break;
	case ICC_IOC_WR_MAX_SPEED:
		ret = get_user(v32, (u32 __user *)arg);
		if (ret)
			break;
		save = spi->max_speed_hz;
		spi->max_speed_hz = v32;
		ret = spi_setup(spi);
		if (ret < 0)
			spi->max_speed_hz = save;
		else
			icc_info("%d Hz (max)\n", v32);
		break;
	case ICC_IOC_RESET_CONF:
		icc_spi_setup_conf(d);
		ret = -1;	/* binary returns -1 here even on success */
		break;
	case ICC_IOC_ENABLE_IRQ:
		enable_irq(d->icc_irq);
		icc_info("ICC IRQ has been enabled.\n");
		enable_irq(d->spi_irq);
		icc_info("SPI IRQ has been enabled.\n");
		ret = -1;	/* ditto */
		break;
	case ICC_IOC_DISABLE_IRQ:
		disable_irq(d->icc_irq);
		icc_info("ICC IRQ has been disabled.\n");
		disable_irq(d->spi_irq);
		icc_info("SPI IRQ has been disabled.\n");
		ret = -1;	/* ditto */
		break;
	default:
		icc_info("unkonw type\n");
		ret = -1;
		break;
	}
	mutex_unlock(&d->buf_lock);
	spi_dev_put(spi);
	return ret;
}

static long icc_ioctl(struct file *f, unsigned int cmd, unsigned long arg)
{
	struct icc_data *d = f->private_data;
	int v;

	if (_IOC_TYPE(cmd) != ICC_MAGIC)
		return -ENOTTY;

	switch (cmd) {
	case ICC_IOC_RESET_PULSE:
		gpio_set(d->rst_gpio, 0);
		msleep(10);
		gpio_set(d->rst_gpio, 1);
		return 0;
	case ICC_IOC_SET_RESET:
		if (copy_from_user(&v, (int __user *)arg, sizeof(v)))
			return -1;
		gpio_set(d->rst_gpio, v);
		return 0;
	case ICC_IOC_GET_RESET:
		return icc_put_int(arg, gpio_get(d->rst_gpio));
	case ICC_IOC_GET_ICC_IRQ:
		return icc_put_int(arg, gpio_get(d->icc_irq_gpio));
	case ICC_IOC_GET_SPI_IRQ:
		return icc_put_int(arg, gpio_get(d->spi_irq_gpio));
	case ICC_IOC_SET_BYPASS: {
		long ret = 0;

		if (copy_from_user(&v, (int __user *)arg, sizeof(v)))
			ret = -1;
		else
			gpio_set(d->bypass_gpio, v);
		icc_info("ICC_SPI_IOC_SET_BYPASS_MODE value:%d\n", gpio_get(d->bypass_gpio));
		return ret;
	}
	case ICC_IOC_GET_BYPASS:
		return icc_put_int(arg, gpio_get(d->bypass_gpio));
	case ICC_IOC_SET_POWER:
		if (copy_from_user(&v, (int __user *)arg, sizeof(v)))
			return -1;
		return icc_set_power(d, v);
	case ICC_IOC_GET_POWER:
		return icc_put_int(arg, icc_get_power(d));
	case ICC_IOC_ENABLE:
		return d ? icc_enable(d) : -ENODEV;
	case ICC_IOC_DISABLE:
		return d ? icc_disable(d) : -ENODEV;
	default:
		return icc_spi_conf_ioctl(d, cmd, arg);
	}
}

/* ---- open/release/fasync ---- */

static int icc_open(struct inode *inode, struct file *f)
{
	struct icc_data *d;
	int ret = -ENXIO;

	mutex_lock(&device_list_lock);
	list_for_each_entry(d, &device_list, device_entry) {
		if (d->devt != inode->i_rdev)
			continue;
		ret = -ENOMEM;
		if (!d->tx_buffer) {
			d->tx_buffer = kmalloc(bufsiz, GFP_KERNEL);
			if (!d->tx_buffer)
				break;
		}
		if (!d->rx_buffer) {
			d->rx_buffer = kmalloc(bufsiz, GFP_KERNEL);
			if (!d->rx_buffer) {
				kfree(d->tx_buffer);
				d->tx_buffer = NULL;
				break;
			}
		}
		d->users++;
		f->private_data = d;
		stream_open(inode, f);
		ret = 0;
		break;
	}
	mutex_unlock(&device_list_lock);
	return ret;
}

static int icc_irq_fasync(int fd, struct file *f, int on)
{
	struct icc_data *d = f->private_data;

	return fasync_helper(fd, f, on, &d->fasync);
}

static int icc_release(struct inode *inode, struct file *f)
{
	struct icc_data *d;

	mutex_lock(&device_list_lock);
	d = f->private_data;
	if (--d->users == 0) {
		fasync_helper(-1, f, 0, &d->fasync);
		kfree(d->tx_buffer);
		d->tx_buffer = NULL;
		kfree(d->rx_buffer);
		d->rx_buffer = NULL;
	}
	f->private_data = NULL;
	mutex_unlock(&device_list_lock);
	return 0;
}

static const struct file_operations fp_operation = {
	.owner = THIS_MODULE,
	.write = icc_spi_write,
	.read = icc_spi_read,
	.unlocked_ioctl = icc_ioctl,
	.compat_ioctl = compat_ptr_ioctl,
	.open = icc_open,
	.release = icc_release,
	.fasync = icc_irq_fasync,
};

/* ---- interrupts ---- */

static irqreturn_t icc_spi_irq_thread(int irq, void *data)
{
	struct icc_data *d = data;

	pm_wakeup_ws_event(icc_wakelock, jiffies_to_msecs(ICC_WAKE_JIFFIES), false);
	if (d->fasync)
		kill_fasync(&d->fasync, SIGIO, POLL_IN);
	return IRQ_HANDLED;
}

static irqreturn_t icc_runtime_irq_thread(int irq, void *data)
{
	struct icc_data *d = data;

	pm_wakeup_ws_event(icc_wakelock, jiffies_to_msecs(ICC_WAKE_JIFFIES), false);
	if (d->fasync)
		kill_fasync(&d->fasync, SIGIO, POLL_OUT);
	return IRQ_HANDLED;
}

/* ---- probe ---- */

static int icc_setup_irq_gpio(int gpio, const char *name)
{
	int ret;

	if (!name) {
		icc_err("%s: irq name is null, failed!\n", __func__);
		return -1;
	}
	if (gpio < 0)
		return -1;
	ret = gpio_request(gpio, name);
	if (ret) {
		icc_err("%s: irq_gpio %d request failed %d\n", __func__, gpio, ret);
		return ret;
	}
	ret = gpiod_direction_input(gpio_to_desc(gpio));
	if (ret) {
		icc_err("%s: irq_gpio %d input err %d\n", __func__, gpio, ret);
		gpio_free(gpio);
	}
	return ret;
}

/* Optional output line: request + drive @init; a failed direction set frees it. */
static int icc_setup_out_gpio(int *gpio, const char *name, int init)
{
	int ret;

	if (*gpio < 0)
		return 0;
	ret = gpio_request(*gpio, name);
	if (ret) {
		icc_err("%s: %s %d failed %d\n", __func__, name, *gpio, ret);
		return ret;
	}
	ret = gpiod_direction_output_raw(gpio_to_desc(*gpio), init);
	if (ret) {
		icc_info("%s: %s %d, %d\n", __func__, name, *gpio, ret);
		gpio_free(*gpio);
		*gpio = -1;
	}
	return 0;
}

static void icc_free_gpio(struct icc_data *d)
{
	int *g[] = { &d->spi_irq_gpio, &d->icc_irq_gpio, &d->rst_gpio,
		     &d->bypass_gpio, &d->ext_pwr_gpio };
	int i;

	for (i = 0; i < ARRAY_SIZE(g); i++) {
		if (*g[i] >= 0) {
			gpio_free(*g[i]);
			*g[i] = -1;
		}
	}
	if (d->power_type == ICC_PWR_GPIO && d->pwr_en_gpio >= 0) {
		gpio_free(d->pwr_en_gpio);
		d->pwr_en_gpio = -1;
	}
	if (d->gpio_pinctrl) {
		devm_pinctrl_put(d->gpio_pinctrl);
		d->gpio_pinctrl = NULL;
	}
}

static int icc_parse_dt_config(struct icc_data *d)
{
	struct device_node *np = d->spi->dev.of_node;
	u32 v;

	d->spi_irq_gpio = of_get_named_gpio(np, "spi-irq-gpio", 0);
	if (!of_property_read_u32(np, "spi-max-frequency", &v)) {
		d->speed_hz = v;
		icc_info("%s: spi-max-frequency configured %d\n", __func__, v);
	}

	d->power_type = 0;
	d->pwr_en_gpio = -1;
	if (!of_property_read_u32(np, "icc-vcc-power-type", &v)) {
		d->power_type = v;
		icc_info("%s: icc_power_type %d\n", __func__, v);
	}
	if (d->power_type == ICC_PWR_LDO) {
		d->vdd = devm_regulator_get(&d->spi->dev, "vdd");
		if (IS_ERR(d->vdd)) {
			icc_err("%s: LDO power get failed: %ld\n", __func__, PTR_ERR(d->vdd));
			d->vdd = NULL;
		}
	} else if (d->power_type == ICC_PWR_GPIO) {
		d->pwr_en_gpio = of_get_named_gpio(np, "icc,pwr-en-gpio", 0);
	} else {
		icc_info("%s: unkonw type\n", __func__);
	}

	if (of_property_read_u32(np, "platform", &v)) {
		d->platform = ICC_PLAT_MAX;
		icc_info("%s: platform property not found,set default value=%d\n", __func__, d->platform);
	} else {
		d->platform = v;
		icc_info("%s: platform type %d\n", __func__, v);
	}

	d->icc_irq_gpio = of_get_named_gpio(np, "icc,irq-gpio", 0);
	d->rst_gpio = of_get_named_gpio(np, "icc,rst-gpio", 0);
	if (of_property_read_u32(np, "reset-r-pu-always-on", &v)) {
		d->reset_r_pu_ao = 1;
		icc_info("%s: reset-r-pu-always-on property not found,set default value=1\n", __func__);
	} else {
		d->reset_r_pu_ao = v;
		icc_info("%s: reset-r-pu-always-on %d\n", __func__, v);
	}
	d->ext_pwr_gpio = of_get_named_gpio(np, "icc,ext-pwr-gpio", 0);
	d->bypass_gpio = of_get_named_gpio(np, "icc,bypass-gpio", 0);
	if (d->bypass_gpio == -EPROBE_DEFER) {
		icc_err("EPROBE_DEFER error!\n");
		return -EPROBE_DEFER;
	}
	return 0;
}

static int icc_spi_pinctrl_init(struct icc_data *d)
{
	struct device *ctrl = d->spi->controller->dev.parent;

	if (d->platform == ICC_PLAT_MAX) {
		icc_info("%s: platform type is PLATFORM_MAX,skip init spi pinctrl\n", __func__);
		return 0;
	}
	d->spi_pinctrl = devm_pinctrl_get(ctrl);
	if (IS_ERR_OR_NULL(d->spi_pinctrl)) {
		icc_err("spidev->spi_pinctrl is null\n");
		goto fail;
	}
	d->spi_default = pinctrl_lookup_state(d->spi_pinctrl, "default");
	if (IS_ERR_OR_NULL(d->spi_default)) {
		icc_err("Failed to get %s\n", "default");
		goto put;
	}
	d->spi_sleep = pinctrl_lookup_state(d->spi_pinctrl, "sleep");
	if (IS_ERR_OR_NULL(d->spi_sleep)) {
		icc_err("Failed to get %s\n", "sleep");
		goto put;
	}
	if (d->platform == ICC_PLAT_SHUTDOWN) {
		icc_info("%s: icc_spi_shutdown,skip init spi pinctrl\n", __func__);
		d->spi_shutdown = pinctrl_lookup_state(d->spi_pinctrl, "shutdown");
		if (IS_ERR_OR_NULL(d->spi_shutdown)) {
			icc_err("Failed to get shutdown %s\n", "shutdown");
			goto put;
		}
	}
	if (pinctrl_select_state(d->spi_pinctrl, d->spi_default) >= 0)
		return 0;
	icc_err("%s select pinctrl default fail\n", __func__);
put:
	devm_pinctrl_put(d->spi_pinctrl);
fail:
	d->spi_pinctrl = NULL;
	return -1;
}

static int icc_gpio_pinctrl_init(struct icc_data *d)
{
	int ret;

	d->gpio_pinctrl = devm_pinctrl_get(&d->spi->dev);
	if (IS_ERR_OR_NULL(d->gpio_pinctrl)) {
		icc_err("spidev->pinctrl is null\n");
		goto fail;
	}
	d->gpio_default = pinctrl_lookup_state(d->gpio_pinctrl, "default");
	if (IS_ERR_OR_NULL(d->gpio_default)) {
		icc_err("Failed to get icc_good_pin_default\n");
		goto put;
	}
	d->gpio_active = pinctrl_lookup_state(d->gpio_pinctrl, "active");
	if (IS_ERR_OR_NULL(d->gpio_active)) {
		icc_err("Failed to get icc_good_pin_active\n");
		goto put;
	}
	ret = pinctrl_select_state(d->gpio_pinctrl, d->gpio_default);
	if (ret >= 0)
		return 0;
	icc_err("%s select pinctrl default fail, retval:%d\n", __func__, ret);
put:
	devm_pinctrl_put(d->gpio_pinctrl);
fail:
	d->gpio_pinctrl = NULL;
	return -1;
}

static int icc_setup_mcu_pwr_en(struct icc_data *d)
{
	int ret;

	if (d->power_type == ICC_PWR_LDO) {
		if (!d->vdd)
			return 0;
		icc_info("regulator_is_enabled =%d\n", regulator_is_enabled(d->vdd));
		if (!regulator_is_enabled(d->vdd)) {
			ret = regulator_enable(d->vdd);
			if (ret)
				icc_err("%s: failed!\n", __func__);
		}
		return 0;
	}
	if (d->power_type == ICC_PWR_GPIO)
		return icc_setup_out_gpio(&d->pwr_en_gpio, "icc_mcu_pwren", 1);
	icc_info("%s: unkonw type\n", __func__);
	return 0;
}

static int icc_driver_probe(struct spi_device *spi)
{
	struct icc_data *d;
	struct device *dev;
	int ret;

	icc_err("%s enter\n", __func__);
	d = kzalloc(sizeof(*d), GFP_KERNEL);
	if (!d)
		return -ENOMEM;
	d->spi = spi;
	ret = icc_parse_dt_config(d);
	if (ret)
		goto free;

	spin_lock_init(&d->spi_lock);
	mutex_init(&d->buf_lock);
	INIT_LIST_HEAD(&d->device_entry);

	mutex_lock(&device_list_lock);
	d->devt = MKDEV(icc_major, 0);
	dev = device_create(icc_spi_class, &spi->dev, d->devt, d, ICC_DEV_NAME);
	ret = PTR_ERR_OR_ZERO(dev);
	if (!ret)
		list_add(&d->device_entry, &device_list);
	mutex_unlock(&device_list_lock);
	if (ret)
		goto free;
	spi_set_drvdata(spi, d);

	ret = -1;
	if (icc_spi_pinctrl_init(d)) {
		icc_err("icc_spi_pinctrl_init fail\n");
		goto unlist;
	}
	if (icc_gpio_pinctrl_init(d)) {
		icc_err("icc_gpio_pinctrl_init fail\n");
		goto put_spi_pinctrl;
	}

	ret = icc_setup_irq_gpio(d->spi_irq_gpio, "spi_irq_gpio");
	if (ret)
		goto gpio_fail;
	ret = icc_setup_irq_gpio(d->icc_irq_gpio, "icc_irq_gpio");
	if (ret)
		goto free_spi_irq_gpio;
	ret = icc_setup_out_gpio(&d->rst_gpio, "icc_mcu_reset", 1);
	if (ret)
		goto free_icc_irq_gpio;
	ret = icc_setup_out_gpio(&d->bypass_gpio, "icc_mcu_bypass", 0);
	if (ret)
		goto free_rst;
	ret = icc_setup_out_gpio(&d->ext_pwr_gpio, "icc_mcu_ext_pwer", 1);
	if (ret)
		goto free_bypass;
	msleep(1);
	ret = icc_setup_mcu_pwr_en(d);
	if (ret)
		goto free_ext;

	icc_wakelock = wakeup_source_register(NULL, "icc_wakelock");

	d->spi_irq = gpiod_to_irq(gpio_to_desc(d->spi_irq_gpio));
	ret = request_threaded_irq(d->spi_irq, NULL, icc_spi_irq_thread,
				   IRQF_ONESHOT | IRQF_NO_SUSPEND | IRQF_TRIGGER_FALLING,
				   "icc_spi_irq", d);
	if (ret) {
		icc_err("%s: irq:%d,rc:%d\n", "icc_setup_spi_irq", d->spi_irq, ret);
		d->spi_irq = 0;
		goto free_all_gpio;
	}
	icc_info("%s: irq:%d,rc:%d\n", "icc_setup_spi_irq", d->spi_irq, ret);
	irq_set_irq_wake(d->spi_irq, 1);

	d->icc_irq = gpiod_to_irq(gpio_to_desc(d->icc_irq_gpio));
	ret = request_threaded_irq(d->icc_irq, NULL, icc_runtime_irq_thread,
				   IRQF_ONESHOT | IRQF_NO_SUSPEND | IRQF_TRIGGER_FALLING,
				   "icc_irq", d);
	if (ret) {
		icc_err("%s: irq:%d,rc:%d\n", "icc_setup_icc_irq", d->icc_irq, ret);
		d->icc_irq = 0;
		disable_irq(d->spi_irq);
		irq_set_irq_wake(d->spi_irq, 0);
		free_irq(d->spi_irq, d);
		d->spi_irq = 0;
		goto free_all_gpio;
	}
	icc_info("%s: irq:%d,rc:%d\n", "icc_setup_icc_irq", d->icc_irq, ret);
	irq_set_irq_wake(d->icc_irq, 1);
	return 0;

free_all_gpio:
	wakeup_source_unregister(icc_wakelock);
	icc_wakelock = NULL;
	icc_free_gpio(d);
	goto put_spi_pinctrl;
free_ext:
	gpio_free(d->ext_pwr_gpio);
	d->ext_pwr_gpio = -1;
free_bypass:
	gpio_free(d->bypass_gpio);
	d->bypass_gpio = -1;
free_rst:
	gpio_free(d->rst_gpio);
	d->rst_gpio = -1;
free_icc_irq_gpio:
	gpio_free(d->icc_irq_gpio);
	d->icc_irq_gpio = -1;
free_spi_irq_gpio:
	gpio_free(d->spi_irq_gpio);
	d->spi_irq_gpio = -1;
gpio_fail:
	icc_err("%s: spi dev init fail\n", __func__);
	if (d->gpio_pinctrl)
		devm_pinctrl_put(d->gpio_pinctrl);
put_spi_pinctrl:
	if (d->spi_pinctrl)
		devm_pinctrl_put(d->spi_pinctrl);
unlist:
	spi_set_drvdata(spi, NULL);
	mutex_lock(&device_list_lock);
	list_del(&d->device_entry);
	device_destroy(icc_spi_class, d->devt);
	mutex_unlock(&device_list_lock);
free:
	kfree(d);
	icc_err("%s: failed! %d\n", __func__, ret);
	return ret;
}

static void icc_driver_remove(struct spi_device *spi)
{
	struct icc_data *d = spi_get_drvdata(spi);

	if (!d) {
		icc_err("%s: input null\n", __func__);
		return;
	}
	/* binary does this under spi_lock; free_irq can sleep, so not here */
	disable_irq(d->spi_irq);
	irq_set_irq_wake(d->spi_irq, 0);
	disable_irq(d->icc_irq);
	irq_set_irq_wake(d->icc_irq, 0);
	free_irq(d->spi_irq, d);
	free_irq(d->icc_irq, d);
	icc_free_gpio(d);

	spin_lock_irq(&d->spi_lock);
	d->spi = NULL;
	spin_unlock_irq(&d->spi_lock);
	spi_set_drvdata(spi, NULL);

	mutex_lock(&device_list_lock);
	list_del(&d->device_entry);
	device_destroy(icc_spi_class, d->devt);
	if (!d->users)
		kfree(d);
	mutex_unlock(&device_list_lock);

	wakeup_source_unregister(icc_wakelock);
	icc_wakelock = NULL;
}

static const struct of_device_id icc_match_table[] = {
	{ .compatible = "oplus,icc_mcu_dev" },
	{ }
};
MODULE_DEVICE_TABLE(of, icc_match_table);

static const struct spi_device_id icc_spi_id[] = {
	{ "iccmcudev" },
	{ }
};
MODULE_DEVICE_TABLE(spi, icc_spi_id);

static struct spi_driver spidev_spi_driver = {
	.driver = {
		.name = ICC_DEV_NAME,
		.of_match_table = icc_match_table,
	},
	.probe = icc_driver_probe,
	.remove = icc_driver_remove,
	.id_table = icc_spi_id,
};

static int __init icc_driver_init(void)
{
	int ret;

	icc_info("%s, enter\n", __func__);
	icc_major = register_chrdev(0, ICC_DEV_NAME, &fp_operation);
	if (icc_major < 0) {
		icc_err("%s, register_chrdev err(%d)\n", __func__, icc_major);
		return icc_major;
	}
	icc_spi_class = class_create(ICC_CLASS_NAME);
	if (IS_ERR(icc_spi_class)) {
		icc_info("%s, create cls err\n", __func__);
		unregister_chrdev(icc_major, ICC_DEV_NAME);
		return PTR_ERR(icc_spi_class);
	}
	ret = spi_register_driver(&spidev_spi_driver);
	if (ret < 0) {
		icc_info("%s, reg driver err(%d)\n", __func__, ret);
		class_destroy(icc_spi_class);
		unregister_chrdev(icc_major, ICC_DEV_NAME);
	}
	icc_info("%s, exit\n", __func__);
	return ret;
}

static void __exit icc_driver_exit(void)
{
	spi_unregister_driver(&spidev_spi_driver);
	class_destroy(icc_spi_class);
	unregister_chrdev(icc_major, ICC_DEV_NAME);
	icc_info("%s, exit\n", __func__);
}

module_init(icc_driver_init);
module_exit(icc_driver_exit);

MODULE_AUTHOR("network group");
MODULE_DESCRIPTION("icc mcu");
MODULE_LICENSE("GPL");
MODULE_ALIAS("icc:" ICC_CLASS_NAME);
