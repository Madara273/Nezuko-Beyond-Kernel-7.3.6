// SPDX-License-Identifier: GPL-2.0-only

#include <linux/module.h>
#include <linux/kernel.h>
#include <linux/slab.h>
#include <linux/fs.h>
#include <linux/delay.h>
#include <linux/device.h>
#include <linux/platform_device.h>
#include <linux/of.h>
#include <linux/of_gpio.h>
#include <linux/gpio.h>
#include <linux/gpio/consumer.h>
#include <linux/interrupt.h>
#include <linux/pinctrl/consumer.h>
#include <linux/regulator/consumer.h>
#include <linux/pm_wakeup.h>
#include <linux/uaccess.h>

#define MOD_TAG		"702-satellite"
#define CHRDEV_NAME	"satellite702"

#define sat_info(line, fmt, ...) \
	pr_info("[line:%d][module:%s][%s] " fmt, line, MOD_TAG, __func__, ##__VA_ARGS__)
#define sat_notice(line, fmt, ...) \
	pr_notice("[line:%d][module:%s][%s] " fmt, line, MOD_TAG, __func__, ##__VA_ARGS__)

struct satellite_ldo_state {
	u32 ldo_type;		/* enum satellite_ldo */
	u8 state;		/* 1 on, 0 off, 0xff no regulator */
};

#define SAT_IOC_MAGIC			'y'
#define OPLUS_POWER_ON			_IOWR(SAT_IOC_MAGIC, 0x00, int)
#define OPLUS_POWER_OFF			_IOWR(SAT_IOC_MAGIC, 0x01, int)
#define OPLUS_CLK_ENABLE		_IOWR(SAT_IOC_MAGIC, 0x02, int)
#define OPLUS_CLK_DISABLE		_IOWR(SAT_IOC_MAGIC, 0x03, int)
#define OPLUS_AP2CP_GPIO_SET_VALUE	_IOWR(SAT_IOC_MAGIC, 0x04, int)
#define OPLUS_CP2AP_GPIO_GET_VALUE	_IOWR(SAT_IOC_MAGIC, 0x05, int)
#define OPLUS_GPIO_RST_SET_VALUE	_IOWR(SAT_IOC_MAGIC, 0x06, int)
#define OPLUS_BOOT_MODE_SET_VALUE	_IOWR(SAT_IOC_MAGIC, 0x07, int)
#define OPLUS_PA_GPIO_SET_VALUE		_IOWR(SAT_IOC_MAGIC, 0x08, int)
#define OPLUS_STATE_GET			_IOWR(SAT_IOC_MAGIC, 0x09, struct satellite_ldo_state)
#define OPLUS_POWER_STATE_CHECK		_IOWR(SAT_IOC_MAGIC, 0x0a, int)
#define OPLUS_POWER_ON_INIT		_IOWR(SAT_IOC_MAGIC, 0x0b, int)
#define OPLUS_POWER_OFF_BY_USER		_IOWR(SAT_IOC_MAGIC, 0x0c, int)

enum satellite_ldo {
	LDO_DVDD_0P8,		/* TT_SOC_VDD_IO,  L3D */
	LDO_DVDD_0P6,		/* TT_RFIC_VDD_IO, L2C */
	LDO_NUM,
};

enum { GPIO_RST, GPIO_AP2CP, GPIO_CP2AP, GPIO_BOOT_SEL, GPIO_PA, GPIO_NUM };

struct satellite_gpio_info {
	const char *dt_name;
	const char *label;
	int gpio;
	int value;	/* last value read back by a GET ioctl */
};

static struct satellite_gpio_info satellite_gpio_info_table[GPIO_NUM] = {
	[GPIO_RST]      = { "oplus,oplus-satellite-rst",      "702_satellite_rst",      -1 },
	[GPIO_AP2CP]    = { "oplus,oplus-satellite-wakeup",   "702_satellite_wakeup",   -1 },
	[GPIO_CP2AP]    = { "oplus,oplus-satellite-sleep",    "702_satellite_sleep",    -1 },
	[GPIO_BOOT_SEL] = { "oplus,oplus-satellite-boot-sel", "702_satellite_boot_sel", -1 },
	[GPIO_PA]       = { "oplus,oplus-satellite-pa",       "702_satellite_pa",       -1 },
};

struct satellite_platform_data {
	struct platform_device *pdev;
	struct pinctrl *pinctrl;
	struct pinctrl_state *clk_disable;	/* alt_sleep_clk_disable */
	struct pinctrl_state *clk_default;	/* alt_sleep_clk_default */
	struct regulator *ldo[LDO_NUM];
	struct satellite_gpio_info *gpios;
	int irq;
	struct wakeup_source *ws;
};

static struct satellite_platform_data *s_satellite_pdata;
static bool s_probe_finished;
static int s_satellite_major;
static struct class *s_satellite_class;
static struct fasync_struct *satellite_key_fasync;

static const char * const ldo_name[] = { "dvdd_0p8", "dvdd_0p6" };

static int sat_gpio(int idx)
{
	return s_satellite_pdata->gpios[idx].gpio;
}

/* ---- power rails -------------------------------------------------------- */

static struct regulator *sat_ldo(int ldo)
{
	return s_satellite_pdata ? s_satellite_pdata->ldo[ldo] : NULL;
}

static int handle_ldo(int ldo, bool on, const char *fn)
{
	struct regulator *r = sat_ldo(ldo);
	int ret;

	if (!r) {
		pr_err("%s: s_satellite_pdata null for %s \n", fn, fn);
		return -1;
	}
	if (!!regulator_is_enabled(r) == on)
		return 0;
	ret = on ? regulator_enable(r) : regulator_disable(r);
	if (ret < 0)
		pr_err("%s: regulator_%s(%s) failed. rc=%d\n", fn,
		       on ? "enable" : "disable", ldo_name[ldo], ret);
	return ret;
}

static int handle_dvdd_0p8(bool on) { return handle_ldo(LDO_DVDD_0P8, on, __func__); }
static int handle_dvdd_0p6(bool on) { return handle_ldo(LDO_DVDD_0P6, on, __func__); }

static int satellite_power_on(int id)
{
	int ret;

	switch (id) {
	case LDO_DVDD_0P8:
		sat_info(0x172, "Power on TT_SOC_VDD_IO,L3D,0p8\n");
		ret = handle_dvdd_0p8(true);
		if (ret < 0)
			sat_info(0x175, "Power on TT_SOC_VDD_IO,L3D,0p8,fail\n");
		return ret;
	case LDO_DVDD_0P6:
		sat_info(0x179, "Power on TT_RFIC_VDD_IO,L2C,0p6\n");
		ret = handle_dvdd_0p6(true);
		if (ret < 0)
			sat_info(0x17c, "Power on TT_RFIC_VDD_IO,L2C,0p6,fail\n");
		return ret;
	}
	return 0;
}

static int satellite_power_off(int id)
{
	int ret;

	switch (id) {
	case LDO_DVDD_0P8:
		sat_info(0x197, "Power off TT_SOC_VDD_IO,L3D,0p8\n");
		ret = handle_dvdd_0p8(false);
		if (ret < 0)
			sat_info(0x19a, "Power off TT_SOC_VDD_IO,L3D,0p8,fail\n");
		return ret;
	case LDO_DVDD_0P6:
		sat_info(0x19e, "Power off TT_RFIC_VDD_IO,L2C,0p6\n");
		ret = handle_dvdd_0p6(false);
		if (ret < 0)
			sat_info(0x1a1, "Power off TT_RFIC_VDD_IO,L2C,0p6,fail\n");
		return ret;
	}
	return 0;
}

/* 1 enabled, 0 disabled, -1 no regulator */
static int satellite_get_ldo_states(int ldo)
{
	if (ldo < 0 || ldo >= LDO_NUM)
		return 0;
	if (!sat_ldo(ldo)) {
		pr_err("%s: satellite_get_ldo_status null for %s \n", __func__,
		       ldo_name[ldo]);
		return -1;
	}
	return regulator_is_enabled(sat_ldo(ldo)) > 0;
}

/* bit0 0p8, bit1 0p6 (a missing rail sets its own and higher low bits, as
 * the original's byte arithmetic did), bits4-7 PA */
static u32 oplus_satellite_power_get(void)
{
	if (!s_satellite_pdata) {
		pr_err("%s: oplus_satellite_power_get s_satellite_pdata null\n", __func__);
		return 0;
	}
	return (satellite_get_ldo_states(LDO_DVDD_0P8) & 0xff) |
	       ((satellite_get_ldo_states(LDO_DVDD_0P6) << 1) & 0xff) |
	       ((gpio_get_value(sat_gpio(GPIO_PA)) & 0xf) << 4);
}

static int satellite_power_on_init(void)
{
	int id, ret;

	if (!s_satellite_pdata) {
		pr_err("%s: satellite_power_on_init s_satellite_pdata null\n", __func__);
		return -EINVAL;
	}
	for (id = LDO_DVDD_0P8; id < LDO_NUM; id++) {
		ret = satellite_power_on(id);
		if (ret) {
			sat_info(0x1c5, "Power on fail,power id:%d\n", id);
			return ret;
		}
	}
	usleep_range(3000, 3100);
	gpio_direction_output(sat_gpio(GPIO_PA), 1);
	return 0;
}

/* ---- pins --------------------------------------------------------------- */

/* state 1 = alt_sleep_clk_default (clock on), 0 = alt_sleep_clk_disable */
static int satellite_switch_pinctl_state(int state)
{
	struct pinctrl_state *ps;
	int ret;

	sat_info(0xe0, "enter satellite_switch_pinctl_state\n");
	if (!s_satellite_pdata) {
		pr_err("%s: s_satellite_pdata is null for state %d\n", __func__, state);
		return -EINVAL;
	}
	ps = state ? s_satellite_pdata->clk_default : s_satellite_pdata->clk_disable;
	if (IS_ERR_OR_NULL(ps))
		return 0;
	ret = pinctrl_select_state(s_satellite_pdata->pinctrl, ps);
	if (ret)
		pr_err("%s failed to select state %s return %d\n", __func__,
		       state ? "alt_sleep_clk_default" : "alt_sleep_clk_disable", ret);
	return ret;
}

static int satellite_power_off_by_user(void)
{
	int id, ret;

	if (!s_satellite_pdata) {
		pr_err("%s: satellite_power_off_by_user s_satellite_pdata null\n", __func__);
		return -EAGAIN;
	}
	gpio_direction_output(sat_gpio(GPIO_RST), 0);
	gpio_direction_output(sat_gpio(GPIO_AP2CP), 0);
	gpio_direction_output(sat_gpio(GPIO_BOOT_SEL), 0);
	if (satellite_switch_pinctl_state(0))
		pr_err("%s: Unable to switch to PIN_STATE_702_CLKDEFAULT \n", __func__);
	gpio_direction_output(sat_gpio(GPIO_PA), 0);
	for (id = LDO_NUM - 1; id >= 0; id--) {
		ret = satellite_power_off(id);
		if (ret) {
			sat_info(0x1e7, "Power off fail,power id:%d\n", id);
			return ret;
		}
	}
	return 0;
}

/* ---- char device -------------------------------------------------------- */

static int satellite_set_gpio_ioctl(int idx, int __user *uarg, int line,
				    const char *name)
{
	int value;

	if (get_user(value, uarg)) {
		pr_info("[line:%d][module:%s][%s] %s copy_from_user value fail",
			line + 2, MOD_TAG, "satellite_ioctl", name);
		return -EFAULT;
	}
	pr_info("[line:%d][module:%s][%s] %s value:%d\n", line + 6, MOD_TAG,
		"satellite_ioctl", name, value);
	gpio_direction_output(sat_gpio(idx), value);
	return 0;
}

static long satellite_ioctl(struct file *f, unsigned int cmd, unsigned long arg)
{
	void __user *uarg = (void __user *)arg;
	int value, ret;

	sat_info(0x2f6, "enter satellite_ioctl\n");
	if (!s_satellite_pdata || !s_probe_finished) {
		pr_err("%s: SATELLITE Probing Pending.Try Again\n", __func__);
		return -EAGAIN;
	}
	sat_info(0x2fc, "satellite_ioctl cmd = %d\n", abs((int)(cmd - OPLUS_POWER_ON)));

	switch (cmd) {
	case OPLUS_POWER_ON:
	case OPLUS_POWER_OFF:
		if (cmd == OPLUS_POWER_ON)
			sat_info(0x32b, "Enter Powen on ebable\n");
		else
			sat_info(0x337, "Enter Powen on disable\n");
		if (get_user(value, (int __user *)uarg)) {
			sat_info(cmd == OPLUS_POWER_ON ? 0x32d : 0x339,
				 "OPLUS_AP2CP_GPIO_SET_VALUE copy_from_user value fail");
			return -EFAULT;
		}
		pr_err("%s: SATELLITE_CMD_PWR_CTRL value: %d\n", __func__, value);
		return cmd == OPLUS_POWER_ON ? satellite_power_on(value)
					     : satellite_power_off(value);
	case OPLUS_AP2CP_GPIO_SET_VALUE:
		sat_info(0x300, "Enter OPLUS_AP2CP_GPIO_SET_VALUE\n");
		return satellite_set_gpio_ioctl(GPIO_AP2CP, uarg, 0x300,
						"OPLUS_AP2CP_GPIO_SET_VALUE");
	case OPLUS_GPIO_RST_SET_VALUE:
		sat_info(0x315, "Enter OPLUS_GPIO_RST_SET_VALUE\n");
		return satellite_set_gpio_ioctl(GPIO_RST, uarg, 0x315,
						"OPLUS_GPIO_RST_SET_VALUE");
	case OPLUS_BOOT_MODE_SET_VALUE:
		sat_info(800, "Enter OPLUS_BOOT_MODE_SET_VALUE\n");
		return satellite_set_gpio_ioctl(GPIO_BOOT_SEL, uarg, 800,
						"OPLUS_BOOT_MODE_SET_VALUE");
	case OPLUS_PA_GPIO_SET_VALUE:
		sat_info(0x343, "Enter OPLUS_PA_GPIO_SET_VALUE\n");
		return satellite_set_gpio_ioctl(GPIO_PA, uarg, 0x343,
						"OPLUS_PA_GPIO_SET_VALUE");
	case OPLUS_CP2AP_GPIO_GET_VALUE:
		sat_info(0x30b, "Enter OPLUS_CP2AP_GPIO_GET_VALUE\n");
		value = gpio_get_value(sat_gpio(GPIO_CP2AP));
		sat_info(0x30d, "OPLUS_CP2AP_GPIO_GET_VALUE gpio_status:%d\n", value);
		s_satellite_pdata->gpios[GPIO_CP2AP].value = value;
		return put_user(value, (int __user *)uarg) ? -EFAULT : 0;
	case OPLUS_CLK_ENABLE:
		sat_info(0x34e, "OPLUS_CLK_ENABLE\n");
		if (satellite_switch_pinctl_state(1)) {
			pr_err("%s: Unable to switch to PIN_STATE_702_CLKACTIVE \n", __func__);
			return -EFAULT;
		}
		return 0;
	case OPLUS_CLK_DISABLE:
		sat_info(0x356, "OPLUS_CLK_DISABLE\n");
		if (satellite_switch_pinctl_state(0)) {
			pr_err("%s: Unable to switch to PIN_STATE_702_CLKDEFAULT \n", __func__);
			return -EFAULT;
		}
		return 0;
	case OPLUS_STATE_GET: {
		struct satellite_ldo_state st = {};

		sat_info(0x35e, "Enter OPLUS_STATE_GET\n");
		if (copy_from_user(&st, uarg, sizeof(st))) {
			sat_info(0x360, "OPLUS_CLK_DISABLE copy_from_user value fail");
			return -EFAULT;
		}
		sat_info(0x364, "OPLUS_STATE_GET ldo_state.ldo_type:%d\n", st.ldo_type);
		st.state = satellite_get_ldo_states(st.ldo_type);
		sat_info(0x366, "OPLUS_STATE_GET ldo_state.state:%d\n", st.state);
		return copy_to_user(uarg, &st, sizeof(st)) ? -EFAULT : 0;
	}
	case OPLUS_POWER_STATE_CHECK:
		sat_info(0x36d, "Enter OPLUS_POWER_STATE_CHECK");
		value = oplus_satellite_power_get();
		if (put_user(value, (int __user *)uarg))
			sat_info(0x370, "Power state copy to user failed\n");
		return 0;
	case OPLUS_POWER_ON_INIT:
		if (satellite_power_on_init())
			sat_info(0x376, "Power on init failed\n");
		return 0;
	case OPLUS_POWER_OFF_BY_USER:
		ret = satellite_power_off_by_user();
		if (ret)
			sat_info(0x37c, "Power off by user failed\n");
		return 0;
	}
	sat_info(0x380, "Wrong cmd index\n");
	return 0;
}

static ssize_t satellite_read(struct file *f, char __user *buf, size_t len,
			      loff_t *off)
{
	return 0;
}

/* write "N": power on rail N */
static ssize_t satellite_write(struct file *f, const char __user *buf,
			       size_t len, loff_t *off)
{
	char kbuf[64] = {};

	if (len > sizeof(kbuf)) {
		pr_err("%s: write len too long\n", __func__);
		return -1;
	}
	sat_info(0x394, "value=%d\n", 0);
	if (copy_from_user(kbuf, buf, len))
		memset(kbuf, 0, sizeof(kbuf));
	sat_info(0x397, "value00=%d\n", kbuf[0] - '0');
	satellite_power_on(kbuf[0] - '0');
	*off += len;
	return len;
}

static int satellite_open(struct inode *inode, struct file *f)
{
	sat_info(0x3a4, "satellite_open\n");
	return 0;
}

static int satellite_fasync(int fd, struct file *f, int on)
{
	sat_info(0x3b1, "satellite_fasync\n");
	return fasync_helper(fd, f, on, &satellite_key_fasync);
}

static int satellite_release(struct inode *inode, struct file *f)
{
	sat_info(0x3b7, "satellite_release\n");
	satellite_fasync(-1, f, 0);
	return 0;
}

static const struct file_operations satellite_dev_fops_702 = {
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

	if (pd->ws)
		pm_wakeup_ws_event(pd->ws, 1000, true);
	sat_info(0x2cc, "satellite_irq_thread irq:%d", pd->irq);
	if (satellite_key_fasync) {
		kill_fasync(&satellite_key_fasync, SIGIO, POLL_IN);
		sat_info(0x2cf, "kill SIGUSR2\n");
	}
	return IRQ_HANDLED;
}

static int satellite_setup_irq(struct satellite_platform_data *pd)
{
	int irq, ret;

	sat_info(0x2d9, "enter satellite_setup_irq\n");
	if (!pd) {
		pr_err("%s: satellite_platform_data is null\n", __func__);
		return -EINVAL;
	}
	sat_info(0x2de, "enter satellite_setup_irq gpio=%d\n", pd->gpios[GPIO_CP2AP].gpio);
	irq = gpio_to_irq(pd->gpios[GPIO_CP2AP].gpio);
	ret = request_threaded_irq(irq, NULL, satellite_irq_thread,
				   IRQF_TRIGGER_FALLING | IRQF_ONESHOT | IRQF_NO_SUSPEND,
				   "satellite_702", pd);
	if (ret) {
		pr_err("%s: satellite_setup_irq irq:%d,rc:%d", __func__, irq, ret);
		return ret;
	}
	sat_info(0x2e7, "satellite_setup_irq irq:%d,rc:%d", irq, 0);
	irq_set_irq_wake(irq, 1);
	pd->irq = irq;
	return 0;
}

static void satellite_resource_free(struct satellite_platform_data *pd)
{
	int i;

	for (i = 0; i < GPIO_NUM; i++) {
		if (pd->gpios[i].gpio < 0)
			continue;
		gpio_free(pd->gpios[i].gpio);
		sat_info(0x436, "satellite gpio free: %d\n", pd->gpios[i].gpio);
		pd->gpios[i].gpio = -1;
	}
}

static int satellite_gpio_populate_dt_pinfo(struct platform_device *pdev,
					    struct satellite_platform_data *pd)
{
	struct satellite_gpio_info *g;
	int i, ret;

	for (i = 0; i < GPIO_NUM; i++) {
		g = &pd->gpios[i];
		g->gpio = of_get_named_gpio(pdev->dev.of_node, g->dt_name, 0);
		if (g->gpio == -EPROBE_DEFER) {
			sat_info(0x26d, "satellite_gpio_populate_dt_pinfo get %s failed, reinit later\n",
				 g->dt_name);
			g->gpio = -1;
			satellite_resource_free(pd);
			return -EPROBE_DEFER;
		}
		sat_info(0x270, "satellite_gpio_populate_dt_pinfo gpio desc:%s gpio id:%d\n",
			 g->dt_name, g->gpio);
		if (g->gpio < 0) {
			sat_info(0x27e, "gpio %d is invalid!\n", i);
			continue;
		}
		ret = gpio_request(g->gpio, g->label ?: "");
		if (ret) {
			sat_notice(0x278, "failed to request gpio %d  status %d\n",
				   g->gpio, ret);
			g->gpio = -1;
			continue;
		}
		sat_info(0x281, "gpio_request: %d\n", g->gpio);
	}
	sat_info(0x28e, "leave satellite_gpio_populate_dt_pinfo\n");
	return 0;
}

static int satellite_power_vreg_init(struct platform_device *pdev,
				     struct satellite_platform_data *pd)
{
	static const struct { int ldo; const char *supply; int line; } v[] = {
		{ LDO_DVDD_0P8, "satellite,dvdd_0p8", 0x244 },
		{ LDO_DVDD_0P6, "satellite,dvdd_0p6", 0x24d },
	};
	int i;

	sat_info(0x23b, "enter satellite_power_vreg_init\n");
	for (i = 0; i < ARRAY_SIZE(v); i++) {
		struct regulator *r = devm_regulator_get(&pdev->dev, v[i].supply);

		if (IS_ERR(r)) {
			pr_err("%s: failed to get %s error:%d\n", __func__,
			       ldo_name[v[i].ldo], (int)PTR_ERR(r));
			pd->ldo[v[i].ldo] = NULL;
			pr_err("after satellite_power_vreg_init satellite_power_vreg_get");
			return PTR_ERR(r);
		}
		pd->ldo[v[i].ldo] = r;
		sat_info(v[i].line, "after %s\n", ldo_name[v[i].ldo]);
	}
	pr_err("after satellite_power_vreg00_get");
	pr_err("satellite_power_populate_dt_pinfo");
	return 0;
}

static int satellite_pinctrl_init(struct platform_device *pdev,
				  struct satellite_platform_data *pd)
{
	const char *name;
	int ret;

	pd->pinctrl = devm_pinctrl_get(&pdev->dev);
	if (IS_ERR_OR_NULL(pd->pinctrl)) {
		pr_warn("%s: devm_pinctrl_get failed\n", __func__);
		return -1;
	}
	name = "alt_sleep_clk_disable";
	pd->clk_disable = pinctrl_lookup_state(pd->pinctrl, name);
	if (IS_ERR(pd->clk_disable)) {
		ret = PTR_ERR(pd->clk_disable);
		goto not_found;
	}
	name = "alt_sleep_clk_default";
	pd->clk_default = pinctrl_lookup_state(pd->pinctrl, name);
	if (IS_ERR(pd->clk_default)) {
		ret = PTR_ERR(pd->clk_default);
		goto not_found;
	}
	ret = pinctrl_select_state(pd->pinctrl, pd->clk_disable);
	if (ret)
		pr_err("%s failed to select state %s return %d\n", __func__,
		       "alt_sleep_clk_disable", ret);
	return ret;

not_found:
	pr_err("%s Can't find pin state %s %d\n", __func__, name, ret);
	return ret;
}

static int satellite_probe(struct platform_device *pdev)
{
	struct satellite_platform_data *pd;
	struct device *dev;
	int ret;

	sat_info(0x3ca, "enter satellite_probe!!!\n");
	s_satellite_major = register_chrdev(0, CHRDEV_NAME, &satellite_dev_fops_702);
	if (s_satellite_major < 0) {
		pr_err("%s: failed to allocate char dev\n", __func__);
		return -1;
	}
	s_satellite_class = class_create("satellite-702-dev");
	if (IS_ERR(s_satellite_class)) {
		pr_err("%s: coudn't create class\n", __func__);
		ret = -1;
		goto err_chrdev;
	}
	dev = device_create(s_satellite_class, NULL, MKDEV(s_satellite_major, 0),
			    NULL, "702_satellite");
	if (IS_ERR(dev)) {
		pr_err("%s: failed to create device\n", __func__);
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
		pr_err("%s: Failed to get platform data\n", __func__);
		ret = -1;
		goto err_free;
	}
	pd->ws = wakeup_source_register(&pdev->dev, "satellite-wakeup-notify");
	sat_info(0x3ef, "enter satellite_wakeup_notify!!!\n");
	if (!pd->ws) {
		pr_err("%s, Failed to wakeup_source_register satellite_wakeup_notify\n",
		       __func__);
		ret = -1;
		goto err_free;
	}
	pd->gpios = satellite_gpio_info_table;
	s_satellite_pdata = pd;
	ret = satellite_gpio_populate_dt_pinfo(pdev, pd);
	if (ret)
		goto err_ws;

	ret = satellite_power_vreg_init(pdev, pd);
	if (ret < 0) {
		pr_err("%s, Failed to populate device tree info\n", __func__);
		goto err_gpio;
	}
	ret = satellite_pinctrl_init(pdev, pd);
	if (ret < 0) {
		pr_err("%s, Failed to satellite_pinctrl_init\n", __func__);
		goto err_gpio;
	}
	ret = satellite_setup_irq(pd);
	if (ret < 0) {
		pr_err("%s, Failed to satellite_setup_irq\n", __func__);
		goto err_gpio;
	}
	platform_set_drvdata(pdev, pd);
	s_probe_finished = true;
	return 0;

err_gpio:
	satellite_resource_free(pd);
err_ws:
	wakeup_source_unregister(pd->ws);
	s_satellite_pdata = NULL;
err_free:
	kfree(pd);
err_dev:
	device_destroy(s_satellite_class, MKDEV(s_satellite_major, 0));
err_class:
	class_destroy(s_satellite_class);
err_chrdev:
	unregister_chrdev(s_satellite_major, CHRDEV_NAME);
	s_satellite_class = NULL;
	return ret;
}

static void satellite_remove(struct platform_device *pdev)
{
	struct satellite_platform_data *pd = s_satellite_pdata;

	s_probe_finished = false;
	if (!pd)
		return;
	wakeup_source_unregister(pd->ws);
	satellite_power_off_by_user();
	free_irq(pd->irq, pd);
	satellite_resource_free(pd);
	kfree(pd);
	s_satellite_pdata = NULL;
}

static const struct of_device_id satellite_match_table[] = {
	{ .compatible = "oplus,702_satellite" },
	{}
};
MODULE_DEVICE_TABLE(of, satellite_match_table);

static struct platform_driver satellite_power_driver_702 = {
	.probe	= satellite_probe,
	.remove	= satellite_remove,
	.driver	= {
		.name		= "oplus_satellite_702",
		.owner		= THIS_MODULE,
		.of_match_table	= satellite_match_table,
	},
};

static int __init satellite_init(void)
{
	int ret;

	s_probe_finished = false;
	sat_info(0x45f, "enter satellite_init\n");
	ret = platform_driver_register(&satellite_power_driver_702);
	if (ret)
		pr_err("%s: failed to register platform driver\n", __func__);
	else
		sat_info(0x466, "enter satellite_init end\n");
	return ret;
}

static void __exit satellite_exit(void)
{
	platform_driver_unregister(&satellite_power_driver_702);
	if (s_satellite_class) {
		device_destroy(s_satellite_class, MKDEV(s_satellite_major, 0));
		class_destroy(s_satellite_class);
		unregister_chrdev(s_satellite_major, CHRDEV_NAME);
	}
}

module_init(satellite_init);
module_exit(satellite_exit);
MODULE_LICENSE("GPL v2");
MODULE_DESCRIPTION("Oplus satellite power control driver");
