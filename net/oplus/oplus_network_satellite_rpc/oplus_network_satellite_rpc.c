// SPDX-License-Identifier: GPL-2.0-only

#include <linux/module.h>
#include <linux/kernel.h>
#include <linux/slab.h>
#include <linux/fs.h>
#include <linux/device.h>
#include <linux/platform_device.h>
#include <linux/of.h>
#include <linux/of_gpio.h>
#include <linux/gpio.h>
#include <linux/gpio/consumer.h>
#include <linux/interrupt.h>
#include <linux/regulator/consumer.h>
#include <linux/pm_wakeup.h>
#include <linux/uaccess.h>

#define MOD_TAG		"R801-satellite"
#define CHRDEV_NAME	"satelliterpc"

#define sat_info(line, fmt, ...) \
	pr_info("[line:%d][module:%s][%s] " fmt, line, MOD_TAG, __func__, ##__VA_ARGS__)
#define sat_notice(line, fmt, ...) \
	pr_notice("[line:%d][module:%s][%s] " fmt, line, MOD_TAG, __func__, ##__VA_ARGS__)

#define SAT_IOC_MAGIC	'y'
#define SAT_IOC(nr)	_IOWR(SAT_IOC_MAGIC, nr, int)
enum {
	OPLUS_CTL_SATELLITE_VOLTAGE_ENABLE	= SAT_IOC(0x00),
	OPLUS_CTL_SATELLITE_VOLTAGE_DISABLE	= SAT_IOC(0x01),
	OPLUS_CTL_SATELLITE_SET_RSTN		= SAT_IOC(0x02),
	OPLUS_CTL_SATELLITE_GET_RSTN		= SAT_IOC(0x03),
	OPLUS_CTL_SATELLITE_AP2CP		= SAT_IOC(0x04),
	OPLUS_CTL_SATELLITE_GET_AP2CP		= SAT_IOC(0x05),
	OPLUS_CTL_SATELLITE_BOOT_MODE		= SAT_IOC(0x06),
	OPLUS_CTL_SATELLITE_SIM_SWITCH_SEL1	= SAT_IOC(0x07),
	OPLUS_CTL_SATELLITE_LDO_STATE		= SAT_IOC(0x08),
	OPLUS_CTL_SATELLITE_ANT_ON_OFF		= SAT_IOC(0x09),
	OPLUS_CTL_SATELLITE_PA_PWR_ON		= SAT_IOC(0x0a),
	OPLUS_CTL_SATELLITE_LOAD_VOLTAGE_ENABLE	= SAT_IOC(0x0b),
	OPLUS_CTL_SATELLITE_GET_BOOT_MODE	= SAT_IOC(0x0c),
	OPLUS_CTL_SATELLITE_VOLTAGE_LOAD_DISBLE	= SAT_IOC(0x0d),
	OPLUS_CTL_SATELLITE_SW_TT_SELECT_SET	= SAT_IOC(0x0e),
	OPLUS_CTL_SATELLITE_SW_TT_SELECT_GET	= SAT_IOC(0x0f),
	OPLUS_CTL_SATELLITE_ANT2_ON_OFF		= SAT_IOC(0x10),
	OPLUS_CTL_SATELLITE_ANT3_ON_OFF		= SAT_IOC(0x11),
	OPLUS_CTL_SATELLITE_ANT3_M_ON_OFF	= SAT_IOC(0x12),
	OPLUS_CTL_SATELLITE_GET_CP2AP		= SAT_IOC(0x13),
};

enum {
	GPIO_RST, GPIO_AP2CP, GPIO_CP2AP, GPIO_ANT, GPIO_ANT2, GPIO_ANT3,
	GPIO_ANT3_M, GPIO_PA, GPIO_BOOT, GPIO_SIM, GPIO_VCCA, GPIO_NUM
};

struct satellite_gpio_info {
	const char *dt_name;
	const char *label;
	int gpio;
	int value;	/* last value read back by a GET ioctl */
};

static struct satellite_gpio_info satellite_gpio_info_table[GPIO_NUM] = {
	[GPIO_RST]    = { "oplus,oplus-satellite-rst",    "R801_satellite_rst",             -1 },
	[GPIO_AP2CP]  = { "oplus,oplus-satellite-wakeup", "R801_satellite_wakeup",          -1 },
	[GPIO_CP2AP]  = { "oplus,oplus-satellite-sleep",  "R801_satellite_sleep",           -1 },
	[GPIO_ANT]    = { "oplus,oplus-satellite-ant",    "R801_satellite_ant",             -1 },
	[GPIO_ANT2]   = { "oplus,oplus-satellite-ant2",   "R801_satellite_ant2",            -1, 1 },
	[GPIO_ANT3]   = { "oplus,oplus-satellite-ant3",   "R801_satellite_ant3",            -1, 1 },
	[GPIO_ANT3_M] = { "oplus,oplus-satellite-ant3-m", "R801_satellite_ant3_m",          -1, 1 },
	[GPIO_PA]     = { "oplus,oplus-satellite-pa",     "R801_satellite_pa_pwr_on",       -1 },
	[GPIO_BOOT]   = { "oplus,oplus-satellite-boot",   "R801_satellite_boot_mode_en",    -1 },
	[GPIO_SIM]    = { "oplus,oplus-satellite-sim",    "R801_satellite_sim_switch_sel1", -1 },
	[GPIO_VCCA]   = { "oplus,oplus-satellite-vcca",   "24018_R801_satellite_vcca",      -1 },
};

struct satellite_platform_data {
	struct platform_device *pdev;
	struct regulator *vdd;		/* satellite,rpc_vdd */
	struct regulator *dvdd;		/* satellite,rpc_dvdd */
	struct regulator *vcca;		/* satellite,rpc_vcca  (24002 only) */
	struct regulator *rfvdd;	/* satellite,rpc_rfvdd (24002 only) */
	int irq;
	struct wakeup_source *ws;
	struct satellite_gpio_info *gpios;
};

static struct satellite_platform_data *satellite_pdata;
static bool probe_finished;
static int satellite_major;
static struct class *satellite_class;
static struct fasync_struct *satellite_key_fasync;

static int sat_gpio(int idx)
{
	return satellite_pdata->gpios[idx].gpio;
}

/* ---- power -------------------------------------------------------------- */

static void rail_enable(struct regulator *r, const char *name, const char *fn)
{
	int ret;

	if (!r || regulator_is_enabled(r))
		return;
	ret = regulator_enable(r);
	if (ret)
		pr_err("%s: regulator_enable %s failed. rc=%d\n", fn, name, ret);
}

static void rail_disable(struct regulator *r, const char *name, const char *fn)
{
	int ret;

	if (!r || regulator_is_enabled(r) <= 0)
		return;
	ret = regulator_disable(r);
	if (ret)
		pr_err("%s: regulator_disable %s failed. rc=%d\n", fn, name, ret);
}

/* drive a handshake line low if it is currently high */
static void handshake_low(int idx, const char *label, const char *state_name,
			  int line_on, int line_bad, const char *fn)
{
	int v;

	if (sat_gpio(idx) < 0) {
		pr_info("[line:%d][module:%s][%s] poweroff %s gpio_is_valid\n",
			line_bad, MOD_TAG, fn, label);
		return;
	}
	v = gpio_get_value(sat_gpio(idx));
	pr_info("[line:%d][module:%s][%s] %s=%d\n", line_on, MOD_TAG, fn,
		state_name, v);
	if (v)
		gpio_set_value(sat_gpio(idx), 0);
}

static void vcca_gpio(int on, int line_ok, int line_bad, const char *fn)
{
	if (sat_gpio(GPIO_VCCA) < 0) {
		pr_info("[line:%d][module:%s][%s] enter vcca gpio not gpio_is_valid\n",
			line_bad, MOD_TAG, fn);
		return;
	}
	gpio_direction_output(sat_gpio(GPIO_VCCA), on);
	pr_info("[line:%d][module:%s][%s] enter vcca gpio %s end\n", line_ok,
		MOD_TAG, fn, on ? "enable" : "disable");
}

static void satellite_power_on(void)
{
	struct satellite_platform_data *pd = satellite_pdata;

	sat_info(0x1e5, "enter satellite_power_on\n");
	if (!pd) {
		pr_err("%s: satellite_power_on fail0.Try Again\n", __func__);
		return;
	}
	handshake_low(GPIO_AP2CP, "wakeup", "wakeup_gpio", 0x1ee, 499, __func__);
	handshake_low(GPIO_CP2AP, "sleep", "sleep_gpio", 0x1f8, 0x1fd, __func__);
	if (pd->vdd) {
		rail_enable(pd->vdd, "vdd", __func__);
		sat_info(0x208, "enter vdd enable end\n");
	}
	if (pd->dvdd) {
		rail_enable(pd->dvdd, "dvdd", __func__);
		sat_info(0x213, "enter dvdd enable end\n");
	}
	if (pd->vcca) {
		rail_enable(pd->vcca, "vcca", __func__);
		sat_info(0x21e, "enter vcca enable end\n");
	}
	if (pd->rfvdd) {
		rail_enable(pd->rfvdd, "rfvdd", __func__);
		sat_info(0x229, "enter rfvdd enable end\n");
	}
	vcca_gpio(1, 0x22e, 0x230, __func__);
}

static void satellite_power_off(void)
{
	struct satellite_platform_data *pd = satellite_pdata;

	sat_info(0x15c, "enter satellite_power_off\n");
	if (!pd) {
		pr_err("%s: satellite_power_off fail.Try Again\n", __func__);
		return;
	}
	if (pd->vdd) {
		rail_disable(pd->vdd, "vdd", __func__);
		sat_info(0x16b, "enter regulator_disable vdd end\n");
	}
	if (pd->dvdd) {
		rail_disable(pd->dvdd, "dvdd", __func__);
		sat_info(0x176, "enter regulator_disable dvdd end\n");
	}
	if (pd->vcca) {
		rail_disable(pd->vcca, "vcca", __func__);
		sat_info(0x181, "enter regulator_disable vcca end\n");
	}
	if (pd->rfvdd) {
		rail_disable(pd->rfvdd, "rfvdd", __func__);
		sat_info(0x18c, "enter regulator_disable rfvdd end\n");
	}
	vcca_gpio(0, 400, 0x192, __func__);
	handshake_low(GPIO_AP2CP, "wakeup", "wakeup_status", 0x197, 0x19c, __func__);
	handshake_low(GPIO_CP2AP, "sleep", "sleep_status", 0x1a1, 0x1a6, __func__);
}

/* download mode: vdd, dvdd, vcca only, no handshake lines */
static void satellite_download_power_on(void)
{
	struct satellite_platform_data *pd = satellite_pdata;

	sat_info(0x23a, "enter satellite_download_power_on\n");
	if (!pd) {
		pr_err("%s: satellite_download_power_on fail0.Try Again\n", __func__);
		return;
	}
	rail_enable(pd->vdd, "vdd", __func__);
	rail_enable(pd->dvdd, "dvdd", __func__);
	rail_enable(pd->vcca, "vcca", __func__);
	vcca_gpio(1, 0x261, 0x263, __func__);
}

static void satellite_download_power_off(void)
{
	struct satellite_platform_data *pd = satellite_pdata;

	sat_info(0x1b0, "enter satellite_download_power_off\n");
	if (!pd) {
		pr_err("%s: satellite_download_power_off fail.Try Again\n", __func__);
		return;
	}
	rail_disable(pd->vdd, "vdd", __func__);
	rail_disable(pd->dvdd, "dvdd", __func__);
	rail_disable(pd->vcca, "vcca", __func__);
	vcca_gpio(0, 0x1d7, 0x1d9, __func__);
}

/* bit0 vdd, bit1 dvdd, bit2 vcca, bit3 rfvdd, bit4 AP2CP or CP2AP high */
static int satellite_get_ldo_states(void)
{
	struct satellite_platform_data *pd = satellite_pdata;
	int st = 0;

	if (!pd) {
		pr_err("%s: satellite_get_ldo_states fail0.Try Again\n", __func__);
		return -1;
	}
	if (pd->vdd && regulator_is_enabled(pd->vdd) > 0)
		st |= 1;
	if (pd->dvdd && regulator_is_enabled(pd->dvdd) > 0)
		st |= 2;
	if (pd->vcca && regulator_is_enabled(pd->vcca) > 0)
		st |= 4;
	if (pd->rfvdd && regulator_is_enabled(pd->rfvdd) > 0)
		st |= 8;
	if (sat_gpio(GPIO_AP2CP) >= 0 && sat_gpio(GPIO_CP2AP) >= 0 &&
	    (gpio_get_value(sat_gpio(GPIO_AP2CP)) || gpio_get_value(sat_gpio(GPIO_CP2AP))))
		st |= 0x10;
	return st;
}

/* ---- char device -------------------------------------------------------- */



static long sat_set_gpio(int idx, int __user *uarg, int line, const char *name,
			 const char *value_name, int value_line)
{
	int value;

	if (get_user(value, uarg)) {
		pr_info("[line:%d][module:%s][%s] %s copy_from_user value fail",
			line + 2, MOD_TAG, "satellite_ioctl", name);
		return -EFAULT;
	}
	pr_info("[line:%d][module:%s][%s] %s value:%d\n", value_line, MOD_TAG,
		"satellite_ioctl", value_name, value);
	gpio_direction_output(sat_gpio(idx), value);
	return 0;
}

static long sat_get_gpio(int idx, int __user *uarg, int line, const char *name,
			 bool store)
{
	int v = gpio_get_value(sat_gpio(idx));

	pr_info("[line:%d][module:%s][%s] %s gpio_status:%d\n", line, MOD_TAG,
		"satellite_ioctl", name, v);
	if (store)
		satellite_pdata->gpios[idx].value = v;
	return put_user(v, uarg) ? -EFAULT : 0;
}

#define SET(idx, line, name) \
	sat_info(line, "Enter " name "\n"); \
	return sat_set_gpio(idx, uarg, line, name, name, (line) + 6)
#define GET(idx, line, name, store) \
	sat_info(line, "Enter " name "\n"); \
	return sat_get_gpio(idx, uarg, (line) + 2, name, store)

static long satellite_ioctl(struct file *f, unsigned int cmd, unsigned long arg)
{
	int __user *uarg = (int __user *)arg;

	sat_info(0x2c4, "enter satellite_ioctl\n");
	if (!satellite_pdata || !probe_finished) {
		pr_err("%s: SATELLITE Probing Pending.Try Again\n", __func__);
		return -EAGAIN;
	}
	sat_info(0x2ca, "satellite_ioctl cmd = %d\n", cmd);

	switch (cmd) {
	case OPLUS_CTL_SATELLITE_VOLTAGE_ENABLE:
		sat_info(0x2ce, "Enter OPLUS_CTL_SATELLITE_VOLTAGE_ENABLE\n");
		satellite_power_on();
		return 0;
	case OPLUS_CTL_SATELLITE_VOLTAGE_DISABLE:
		sat_info(0x2d3, "Enter OPLUS_CTL_SATELLITE_VOLTAGE_DISABLE\n");
		satellite_power_off();
		return 0;
	case OPLUS_CTL_SATELLITE_LOAD_VOLTAGE_ENABLE:
		sat_info(0x2d8, "Enter OPLUS_CTL_SATELLITE_LOAD_VOLTAGE_ENABLE\n");
		satellite_download_power_on();
		return 0;
	case OPLUS_CTL_SATELLITE_VOLTAGE_LOAD_DISBLE:
		sat_info(0x2dd, "Enter OPLUS_CTL_SATELLITE_VOLTAGE_LOAD_DISBLE\n");
		satellite_download_power_off();
		return 0;
	case OPLUS_CTL_SATELLITE_AP2CP:
		sat_info(0x2e2, "Enter OPLUS_CTL_SATELLITE_AP2CP\n");
		return sat_set_gpio(GPIO_AP2CP, uarg, 0x2e2, "OPLUS_CTL_SATELLITE_AP2CP",
				    "OPLUS_AP2CP_GPIO_SET_VALUE", 0x2e8);
	case OPLUS_CTL_SATELLITE_GET_AP2CP:
		GET(GPIO_AP2CP, 0x2ed, "OPLUS_CTL_SATELLITE_GET_AP2CP", true);
	case OPLUS_CTL_SATELLITE_GET_CP2AP:
		GET(GPIO_CP2AP, 0x2f7, "OPLUS_CTL_SATELLITE_GET_CP2AP", true);
	case OPLUS_CTL_SATELLITE_SET_RSTN:
		SET(GPIO_RST, 0x301, "OPLUS_CTL_SATELLITE_SET_RSTN");
	case OPLUS_CTL_SATELLITE_GET_RSTN:
		GET(GPIO_RST, 0x30c, "OPLUS_CTL_SATELLITE_GET_RSTN", false);
	case OPLUS_CTL_SATELLITE_BOOT_MODE:
		SET(GPIO_BOOT, 0x315, "OPLUS_CTL_SATELLITE_BOOT_MODE");
	case OPLUS_CTL_SATELLITE_GET_BOOT_MODE:
		GET(GPIO_BOOT, 800, "OPLUS_CTL_SATELLITE_GET_BOOT_MODE", false);
	case OPLUS_CTL_SATELLITE_SIM_SWITCH_SEL1:
		SET(GPIO_SIM, 0x329, "OPLUS_CTL_SATELLITE_SIM_SWITCH_SEL1");
	case OPLUS_CTL_SATELLITE_LDO_STATE: {
		int st = satellite_get_ldo_states();

		sat_info(0x336, "OPLUS_CTL_SATELLITE_LDO_STATE gpio_status:%d\n", st);
		return put_user(st, uarg) ? -EFAULT : 0;
	}
	case OPLUS_CTL_SATELLITE_ANT_ON_OFF:
		SET(GPIO_ANT, 0x33d, "OPLUS_CTL_SATELLITE_ANT_ON_OFF");
	case OPLUS_CTL_SATELLITE_ANT2_ON_OFF:
		SET(GPIO_ANT2, 0x348, "OPLUS_CTL_SATELLITE_ANT2_ON_OFF");
	case OPLUS_CTL_SATELLITE_ANT3_ON_OFF:
		SET(GPIO_ANT3, 0x353, "OPLUS_CTL_SATELLITE_ANT3_ON_OFF");
	case OPLUS_CTL_SATELLITE_ANT3_M_ON_OFF:
		SET(GPIO_ANT3_M, 0x35e, "OPLUS_CTL_SATELLITE_ANT3_M_ON_OFF");
	case OPLUS_CTL_SATELLITE_PA_PWR_ON:
		SET(GPIO_PA, 0x369, "OPLUS_CTL_SATELLITE_PA_PWR_ON");
	case OPLUS_CTL_SATELLITE_SW_TT_SELECT_SET:
		/* the original routes the TT select onto the AP2CP line */
		sat_info(0x374, "Enter OPLUS_CTL_SATELLITE_SW_TT_SELECT_SET\n");
		return sat_set_gpio(GPIO_AP2CP, uarg, 0x374,
				    "OPLUS_CTL_SATELLITE_SW_TT_SELECT_SET",
				    "OPLUS_AP2CP_GPIO_SET_VALUE", 0x37a);
	case OPLUS_CTL_SATELLITE_SW_TT_SELECT_GET:
		GET(GPIO_AP2CP, 0x37f, "OPLUS_CTL_SATELLITE_SW_TT_SELECT_GET", false);
	}
	sat_info(0x388, "Wrong cmd index\n");
	return 0;
}

static ssize_t satellite_read(struct file *f, char __user *buf, size_t len,
			      loff_t *off)
{
	return 0;
}

static ssize_t satellite_write(struct file *f, const char __user *buf,
			       size_t len, loff_t *off)
{
	sat_info(0x29f, "write R801_satellite always return 0\n");
	return 0;
}

static int satellite_open(struct inode *inode, struct file *f)
{
	sat_info(0x2a5, "open R801_satellite always return 0\n");
	return 0;
}

static int satellite_fasync(int fd, struct file *f, int on)
{
	sat_info(0x2b2, "satellite_fasync\n");
	return fasync_helper(fd, f, on, &satellite_key_fasync);
}

static int satellite_release(struct inode *inode, struct file *f)
{
	sat_info(0x2b8, "satellite_release\n");
	satellite_fasync(-1, f, 0);
	return 0;
}

static const struct file_operations satelliterpc_dev_fops = {
	.owner		= THIS_MODULE,
	.read		= satellite_read,
	.write		= satellite_write,
	.unlocked_ioctl	= satellite_ioctl,
	.compat_ioctl	= satellite_ioctl,
	.open		= satellite_open,
	.release	= satellite_release,
	.fasync		= satellite_fasync,
};

/* ---- probe -------------------------------------------------------------- */

static irqreturn_t satellite_irq_thread(int irq, void *data)
{
	struct satellite_platform_data *pd = data;

	if (pd->ws) {
		sat_info(0x12f, "satellite_wakeup_notify\n");
		pm_wakeup_ws_event(pd->ws, 1000, true);
	}
	sat_info(0x132, "satellite_irq_thread satellite irq:%d", pd->irq);
	if (satellite_key_fasync) {
		kill_fasync(&satellite_key_fasync, SIGIO, POLL_IN);
		sat_info(0x136, "kill SIGUSR2\n");
	}
	return IRQ_HANDLED;
}

static int satellite_setup_irq(struct satellite_platform_data *pd)
{
	int irq, ret;

	sat_info(0x140, "enter satellite_setup_irq\n");
	if (!pd) {
		pr_err("%s: satellite_platform_data is null\n", __func__);
		return -EINVAL;
	}
	sat_info(0x145, "enter satellite_setup_irq gpio=%d\n", pd->gpios[GPIO_CP2AP].gpio);
	irq = gpio_to_irq(pd->gpios[GPIO_CP2AP].gpio);
	ret = request_threaded_irq(irq, NULL, satellite_irq_thread,
				   IRQF_TRIGGER_RISING | IRQF_ONESHOT | IRQF_NO_SUSPEND,
				   "satellite_rpc", pd);
	if (ret) {
		pr_err("%s: satellite_setup_irq irq:%d,rc:%d", __func__, irq, ret);
		return ret;
	}
	sat_info(0x14f, "satellite_setup_irq irq:%d,rc:%d", irq, 0);
	irq_set_irq_wake(irq, 1);
	pd->irq = irq;
	return 0;
}

static void satellite_gpio_free_all(struct satellite_platform_data *pd)
{
	int i;

	for (i = 0; i < GPIO_NUM; i++) {
		if (pd->gpios[i].gpio >= 0)
			gpio_free(pd->gpios[i].gpio);
		pd->gpios[i].gpio = -1;
	}
}

static int satellite_soc_init(struct platform_device *pdev)
{
	struct satellite_gpio_info *g;
	int i, ret;

	satellite_pdata->gpios = satellite_gpio_info_table;
	for (i = 0; i < GPIO_NUM; i++) {
		g = &satellite_pdata->gpios[i];
		g->gpio = of_get_named_gpio(pdev->dev.of_node, g->dt_name, 0);
		if (g->gpio == -EPROBE_DEFER) {
			sat_info(0x104, "satellite_soc_init get %s failed, reinit later\n",
				 g->dt_name);
			g->gpio = -1;
			return -EPROBE_DEFER;
		}
		sat_info(0x109, "satellite_soc_init gpio desc:%s gpio id:%d\n",
			 g->dt_name, g->gpio);
		if (g->gpio < 0) {
			sat_info(0x117, "gpio %d is invalid!\n", i);
			continue;
		}
		ret = gpio_request(g->gpio, g->label ?: "");
		if (ret) {
			sat_notice(0x111, "failed to request gpio %d\n", g->gpio);
			g->gpio = -1;
			continue;
		}
		sat_info(0x11a, "gpio_request: %d\n", g->gpio);
	}
	sat_info(0x127, "leave satellite_soc_init\n");
	return 0;
}


static void ant_default(int idx, int value, const char *name, int line,
			const char *fn)
{
	if (sat_gpio(idx) < 0) {
		pr_info("[line:%d][module:%s][%s] %s gpio %d is invalid!\n", line,
			MOD_TAG, fn, name, idx);
		return;
	}
	gpio_direction_output(sat_gpio(idx), value);
}

static int sat_get_reg(struct device *dev, struct regulator **r, const char *id)
{
	*r = devm_regulator_get(dev, id);
	if (IS_ERR(*r)) {
		int err = PTR_ERR(*r);

		*r = NULL;
		return err;
	}
	return 0;
}

struct satellite_board {
	const char *name;	/* probe function name, for logs */
	int line_enter, line_ws, line_dvdd, line_ok;
	bool has_rf_rails;	/* 24002: rpc_vcca + rpc_rfvdd */
	int line_ant[4];	/* 0 = antenna not touched at probe */
};

static int satellite_rpc_probe(struct platform_device *pdev,
			       const struct satellite_board *b)
{
	struct satellite_platform_data *pd;
	struct device *dev;
	int ret;

	pr_info("[line:%d][module:%s][%s] enter %s\n", b->line_enter, MOD_TAG,
		b->name, b->name);
	satellite_major = register_chrdev(0, CHRDEV_NAME, &satelliterpc_dev_fops);
	if (satellite_major < 0) {
		pr_err("%s: failed to allocate char dev\n", b->name);
		return -1;
	}
	satellite_class = class_create("satelliterpc-dev");
	if (IS_ERR(satellite_class)) {
		pr_err("%s: coudn't create class\n", b->name);
		ret = -1;
		goto err_chrdev;
	}
	dev = device_create(satellite_class, NULL, MKDEV(satellite_major, 0),
			    NULL, "R801_satellite");
	if (IS_ERR(dev)) {
		pr_err("%s: failed to create device\n", b->name);
		ret = -1;
		goto err_class;
	}

	pd = kzalloc(sizeof(*pd), GFP_KERNEL);
	if (!pd) {
		ret = -ENOMEM;
		goto err_dev;
	}
	pd->pdev = pdev;
	if (!pdev->dev.of_node) {
		pr_err("%s: Failed to get platform data\n", b->name);
		ret = -1;
		goto err_free;
	}
	pd->ws = wakeup_source_register(&pdev->dev, "satellite-wakeup-notify");
	pr_info("[line:%d][module:%s][%s] enter satellite_wakeup_notify!!!\n",
		b->line_ws, MOD_TAG, b->name);
	if (!pd->ws) {
		pr_err("%s, Failed to wakeup_source_register satellite_wakeup_notify\n",
		       b->name);
		ret = -1;
		goto err_free;
	}
	satellite_pdata = pd;
	ret = satellite_soc_init(pdev);
	if (ret)
		goto err_gpio;
	ret = satellite_setup_irq(pd);
	if (ret < 0) {
		pr_err("%s, Failed to satellite_setup_irq\n", b->name);
		goto err_gpio;
	}
	platform_set_drvdata(pdev, pd);

	ret = sat_get_reg(&pdev->dev, &pd->vdd, "satellite,rpc_vdd");
	if (!ret)
		ret = sat_get_reg(&pdev->dev, &pd->dvdd, "satellite,rpc_dvdd");
	if (ret)
		goto err_irq;
	pr_info("[line:%d][module:%s][%s] enter satellite_rpc_24002_probe dvdd poweroff\n",
		b->line_dvdd, MOD_TAG, b->name);
	ret = regulator_disable(pd->dvdd);
	if (ret)
		pr_err("%s: satellite_rpc_24002_probe dvdd poweroff. rc=%d\n",
		       b->name, ret);
	if (b->has_rf_rails) {
		ret = sat_get_reg(&pdev->dev, &pd->vcca, "satellite,rpc_vcca");
		if (!ret)
			ret = sat_get_reg(&pdev->dev, &pd->rfvdd, "satellite,rpc_rfvdd");
		if (ret)
			goto err_irq;
	}

	ant_default(GPIO_ANT, 0, "ant", b->line_ant[0], b->name);
	ant_default(GPIO_ANT2, 1, "ant2", b->line_ant[1], b->name);
	if (b->line_ant[2]) {
		ant_default(GPIO_ANT3, 1, "ant3", b->line_ant[2], b->name);
		ant_default(GPIO_ANT3_M, 0, "ant3_m", b->line_ant[3], b->name);
	}
	pr_info("[line:%d][module:%s][%s] satellite_rpc_24002_probe successful!!!\n",
		b->line_ok, MOD_TAG, b->name);
	probe_finished = true;
	return 0;

err_irq:
	free_irq(pd->irq, pd);
err_gpio:
	satellite_gpio_free_all(pd);
	wakeup_source_unregister(pd->ws);
	satellite_pdata = NULL;
err_free:
	kfree(pd);
err_dev:
	device_destroy(satellite_class, MKDEV(satellite_major, 0));
err_class:
	class_destroy(satellite_class);
err_chrdev:
	unregister_chrdev(satellite_major, CHRDEV_NAME);
	satellite_class = NULL;
	return ret;
}

static void satellite_rpc_remove(void)
{
	struct satellite_platform_data *pd = satellite_pdata;

	probe_finished = false;
	if (!pd)
		return;
	free_irq(pd->irq, pd);
	satellite_gpio_free_all(pd);
	wakeup_source_unregister(pd->ws);
	kfree(pd);
	satellite_pdata = NULL;
}

static const struct satellite_board board_24002 = {
	.name = "satellite_rpc_24002_probe",
	.line_enter = 0x3a2, .line_ws = 0x3c6, .line_dvdd = 0x3f0, .line_ok = 0x414,
	.has_rf_rails = true,
	.line_ant = { 0x40b, 0x411 },
};

static const struct satellite_board board_24018 = {
	.name = "satellite_rpc_24018_probe",
	.line_enter = 0x42e, .line_ws = 0x451, .line_dvdd = 0x47c, .line_ok = 0x4a0,
	.line_ant = { 0x48b, 0x491, 0x497, 0x49d },
};

static int satellite_rpc_24002_probe(struct platform_device *pdev)
{
	return satellite_rpc_probe(pdev, &board_24002);
}

static int satellite_rpc_24018_probe(struct platform_device *pdev)
{
	return satellite_rpc_probe(pdev, &board_24018);
}

static void satellite_rpc_24002_remove(struct platform_device *pdev)
{
	satellite_rpc_remove();
}

static void satellite_rpc_24018_remove(struct platform_device *pdev)
{
	satellite_rpc_remove();
}

static const struct of_device_id satellite_24002_match_table[] = {
	{ .compatible = "oplus,24002_R801_satellite" },
	{}
};
MODULE_DEVICE_TABLE(of, satellite_24002_match_table);

static const struct of_device_id satellite_24018_match_table[] = {
	{ .compatible = "oplus,24018_R801_satellite" },
	{}
};
MODULE_DEVICE_TABLE(of, satellite_24018_match_table);

static struct platform_driver satellite_24002_soc_driver = {
	.probe	= satellite_rpc_24002_probe,
	.remove	= satellite_rpc_24002_remove,
	.driver	= {
		.name		= "oplus_rpc_satellite_24002",
		.owner		= THIS_MODULE,
		.of_match_table	= satellite_24002_match_table,
	},
};

static struct platform_driver satellite_24018_soc_driver = {
	.probe	= satellite_rpc_24018_probe,
	.remove	= satellite_rpc_24018_remove,
	.driver	= {
		.name		= "oplus_rpc_satellite_24018",
		.owner		= THIS_MODULE,
		.of_match_table	= satellite_24018_match_table,
	},
};

static int __init satellite_rpc_init(void)
{
	int ret;

	probe_finished = false;
	sat_info(0x518, "enter satellite_rpc_init\n");
	ret = platform_driver_register(&satellite_24002_soc_driver);
	if (ret) {
		pr_err("%s: failed to register 24002 platform driver\n", __func__);
		return ret;
	}
	ret = platform_driver_register(&satellite_24018_soc_driver);
	if (ret) {
		pr_err("%s: failed to register 24018 platform driver\n", __func__);
		platform_driver_unregister(&satellite_24002_soc_driver);
		return ret;
	}
	sat_info(0x525, "satellite_rpc_init end\n");
	return 0;
}

static void __exit satellite_rpc_exit(void)
{
	platform_driver_unregister(&satellite_24002_soc_driver);
	platform_driver_unregister(&satellite_24018_soc_driver);
	if (satellite_class) {
		device_destroy(satellite_class, MKDEV(satellite_major, 0));
		class_destroy(satellite_class);
		unregister_chrdev(satellite_major, CHRDEV_NAME);
	}
}

module_init(satellite_rpc_init);
module_exit(satellite_rpc_exit);
MODULE_LICENSE("GPL v2");
MODULE_DESCRIPTION("Oplus satellite driver base on the RPC R801 soc");
