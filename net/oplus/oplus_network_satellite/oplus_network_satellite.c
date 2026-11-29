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
#include <linux/pinctrl/consumer.h>
#include <linux/regulator/consumer.h>
#include <linux/pm_wakeup.h>
#include <linux/uaccess.h>

#define MOD_TAG		"701-satellite"
#define CHRDEV_NAME	"satellite"

#define sat_info(line, fmt, ...) \
	pr_info("[line:%d][module:%s][%s] " fmt, line, MOD_TAG, __func__, ##__VA_ARGS__)
#define sat_notice(line, fmt, ...) \
	pr_notice("[line:%d][module:%s][%s] " fmt, line, MOD_TAG, __func__, ##__VA_ARGS__)

/* ioctls: _IOWR('y', nr, int), STATE_GET is _IOWR('y', 8, struct ldo_state) */
#define SAT_IOC_MAGIC			'y'
#define OPLUS_POWER_ON			_IOWR(SAT_IOC_MAGIC, 0x00, int)
#define OPLUS_POWER_OFF			_IOWR(SAT_IOC_MAGIC, 0x01, int)
#define OPLUS_CLK_ENABLE		_IOWR(SAT_IOC_MAGIC, 0x04, int)
#define OPLUS_CLK_DISABLE		_IOWR(SAT_IOC_MAGIC, 0x05, int)
#define OPLUS_GPIO_RST_SET_VALUE	_IOWR(SAT_IOC_MAGIC, 0x06, int)
#define OPLUS_AP2CP_GPIO_SET_VALUE	_IOWR(SAT_IOC_MAGIC, 0x07, int)
#define OPLUS_STATE_GET			_IOWR(SAT_IOC_MAGIC, 0x08, struct satellite_ldo_state)
#define OPLUS_CP2AP_GPIO_GET_VALUE	_IOWR(SAT_IOC_MAGIC, 0x09, int)
#define OPLUS_POWER_STATE_CHECK		_IOWR(SAT_IOC_MAGIC, 0x0a, int)
#define OPLUS_POWER_OFF_BY_USER		_IOWR(SAT_IOC_MAGIC, 0x0b, int)
#define OPLUS_PA_GPIO_SET_VALUE		_IOWR(SAT_IOC_MAGIC, 0x10, int)
#define OPLUS_RF_GPIO_SET_VALUE		_IOWR(SAT_IOC_MAGIC, 0x11, int)
#define OPLUS_RF_GPIO_GET_VALUE		_IOWR(SAT_IOC_MAGIC, 0x12, int)

struct satellite_ldo_state {
	u32 ldo_type;		/* enum satellite_ldo */
	u8 state;		/* 1 on, 0 off, 0xff no regulator */
};

enum satellite_ldo {
	LDO_DVDD_0P75,		/* TT_SOC_VDD,   L2G */
	LDO_DVDD_0P8,		/* TT_SOC_IOVDD, L3D */
	LDO_DVDD_0P6,		/* TT_RFIC_VCC,  L2C */
	LDO_AVDD_0P9,		/* TT_RFIC_AVCC, L8B */
};

enum { GPIO_RST, GPIO_AP2CP, GPIO_CP2AP, GPIO_PA, GPIO_RF, GPIO_GPS, GPIO_NUM };

struct satellite_gpio_info {
	const char *dt_name;
	const char *label;
	int gpio;
	int value;	/* last value read back by a GET ioctl */
};

static struct satellite_gpio_info satellite_gpio_info_table[GPIO_NUM] = {
	[GPIO_RST]   = { "oplus,oplus-satellite-rst",    "701_satellite_rst",    -1 },
	[GPIO_AP2CP] = { "oplus,oplus-satellite-wakeup", "701_satellite_wakeup", -1 },
	[GPIO_CP2AP] = { "oplus,oplus-satellite-sleep",  "701_satellite_sleep",  -1 },
	[GPIO_PA]    = { "oplus,oplus-satellite-pa",     "701_satellite_pa",     -1, 1 },
	[GPIO_RF]    = { "oplus,oplus-satellite-rf",     "701_satellite_rf",     -1 },
	[GPIO_GPS]   = { "oplus,oplus-satellite-gps",    "701_satellite_gps",    -1 },
};

struct satellite_platform_data {
	struct platform_device *pdev;
	struct pinctrl *pinctrl;
	struct pinctrl_state *clk_disable;	/* alt_sleep_clk_disable */
	struct pinctrl_state *clk_default;	/* alt_sleep_clk_default */
	struct regulator *ldo[4];		/* indexed by enum satellite_ldo */
	struct satellite_gpio_info *gpios;
	int irq;
	struct wakeup_source *ws;
};

static struct satellite_platform_data *s_satellite_pdata;
static bool s_probe_finished;
static int s_satellite_major;
static struct class *s_satellite_class;
static struct fasync_struct *satellite_key_fasync;

static const char * const ldo_name[] = { "dvdd_0p75", "dvdd_0p8", "dvdd_0p6", "avdd_0p9" };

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
		if (ldo == LDO_DVDD_0P75)
			pr_err("%s: s_satellite_pdata null for %s \n", fn, ldo_name[ldo]);
		else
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

static int handle_dvdd_0p75(bool on) { return handle_ldo(LDO_DVDD_0P75, on, __func__); }
static int handle_dvdd_0p8(bool on)  { return handle_ldo(LDO_DVDD_0P8, on, __func__); }
static int handle_dvdd_0p6(bool on)  { return handle_ldo(LDO_DVDD_0P6, on, __func__); }
static int handle_avdd_0p9(bool on)  { return handle_ldo(LDO_AVDD_0P9, on, __func__); }

static int satellite_power_on(int id)
{
	int ret;

	switch (id) {
	case LDO_DVDD_0P75:
		sat_info(0x170, "Power on TT_SOC_VDD,L2G,0p75\n");
		ret = handle_dvdd_0p75(true);
		if (ret < 0)
			sat_info(0x173, "Power on TT_SOC_VDD,L2G,0p75,fail\n");
		return ret;
	case LDO_DVDD_0P8:
		sat_info(0x177, "Power on TT_SOC_IOVDD,L3D,0p8\n");
		ret = handle_dvdd_0p8(true);
		if (ret < 0)
			sat_info(0x17a, "Power on TT_SOC_IOVDD,L3D,0p8,fail\n");
		return ret;
	case LDO_DVDD_0P6:
		sat_info(0x17e, "Power on TT_RFIC_VCC,L2C,0p6\n");
		ret = handle_dvdd_0p6(true);
		if (ret < 0)
			sat_info(0x181, "Power on TT_RFIC_VCC,L2C,0p6,fail\n");
		return ret;
	case LDO_AVDD_0P9:
		sat_info(0x186, "Power on TT_RFIC_AVCC,L8B,0p9\n");
		ret = handle_avdd_0p9(true);
		if (ret < 0)
			sat_info(0x189, "Power on TT_RFIC_AVCC,L8B,0p9,fail\n");
		return ret;
	}
	return 0;
}

static int satellite_power_off(int id)
{
	int ret;

	switch (id) {
	case LDO_DVDD_0P75:
		sat_info(0x197, "Power off TT_SOC_VDD,L2G,0p75\n");
		ret = handle_dvdd_0p75(false);
		if (ret < 0)
			sat_info(0x19a, "Power off TT_SOC_VDD,L2G,0p75,fail\n");
		return ret;
	case LDO_DVDD_0P8:
		sat_info(0x19e, "Power off TT_SOC_IOVDD,L3D,0p8\n");
		ret = handle_dvdd_0p8(false);
		if (ret < 0)
			sat_info(0x1a1, "Power off TT_SOC_IOVDD,L3D,0p8,fail\n");
		return ret;
	case LDO_DVDD_0P6:
		sat_info(0x1a5, "Power off TT_RFIC_VCC,L2C,0p6\n");
		ret = handle_dvdd_0p6(false);
		if (ret < 0)
			sat_info(0x1a8, "Power off TT_RFIC_VCC,L2C,0p6,fail\n");
		return ret;
	case LDO_AVDD_0P9:
		sat_info(0x1ad, "Power off TT_RFIC_AVCC,L8B,0p9\n");
		ret = handle_avdd_0p9(false);
		if (ret < 0)
			sat_info(0x1b0, "Power off TT_RFIC_AVCC,L8B,0p9,fail\n");
		return ret;
	}
	return 0;
}

/* 1 enabled, 0 disabled, -1 no regulator */
static int satellite_get_ldo_states(int ldo)
{
	if (ldo < LDO_DVDD_0P75 || ldo > LDO_AVDD_0P9)
		return 0;
	if (!sat_ldo(ldo)) {
		pr_err("%s: satellite_get_ldo_status null for %s \n", __func__,
		       ldo_name[ldo]);
		return -1;
	}
	return regulator_is_enabled(sat_ldo(ldo)) > 0;
}

/* bit0 0p75, bit1 0p8, bit2 0p6, bit3 0p9 (a missing rail sets all of its
 * own and higher bits, as the original's byte arithmetic did), bits4-7 PA */
static u32 oplus_satellite_power_get(void)
{
	if (!s_satellite_pdata) {
		pr_err("%s: oplus_satellite_power_get s_satellite_pdata null\n", __func__);
		return 0;
	}
	return (satellite_get_ldo_states(LDO_DVDD_0P75) & 0xff) |
	       ((satellite_get_ldo_states(LDO_DVDD_0P8) & 0x7f) << 1) |
	       ((satellite_get_ldo_states(LDO_DVDD_0P6) << 2) & 0xff) |
	       ((satellite_get_ldo_states(LDO_AVDD_0P9) << 3) & 0xff) |
	       ((gpio_get_value(sat_gpio(GPIO_PA)) & 0xf) << 4);
}

/* ---- pins --------------------------------------------------------------- */

/* state 1 = alt_sleep_clk_default (clock on), 0 = alt_sleep_clk_disable */
static int satellite_switch_pinctl_state(int state)
{
	struct pinctrl_state *ps;
	int ret;

	sat_info(0xdb, "enter satellite_switch_pinctl_state\n");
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
	int id;

	if (!s_satellite_pdata) {
		pr_err("%s: satellite_power_off_by_user s_satellite_pdata null\n", __func__);
		return -EINVAL;
	}
	gpio_direction_output(sat_gpio(GPIO_RST), 0);
	gpio_direction_output(sat_gpio(GPIO_AP2CP), 0);
	if (satellite_switch_pinctl_state(0))
		pr_err("%s: Unable to switch to PIN_STATE_701_CLKDEFAULT \n", __func__);
	gpio_direction_output(sat_gpio(GPIO_PA), 0);
	for (id = LDO_AVDD_0P9; id >= LDO_DVDD_0P75; id--) {
		if (satellite_power_off(id)) {
			sat_info(0x1d6, "Power off fail,power id:%d\n", id);
			return -EIO;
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
			line, MOD_TAG, "satellite_ioctl", name);
		return -EFAULT;
	}
	pr_info("[line:%d][module:%s][%s] %s value:%d\n", line + 4, MOD_TAG,
		"satellite_ioctl", name, value);
	gpio_direction_output(sat_gpio(idx), value);
	return 0;
}

static int satellite_get_gpio_ioctl(int idx, int __user *uarg, int line,
				    const char *name)
{
	int v = gpio_get_value(sat_gpio(idx));

	pr_info("[line:%d][module:%s][%s] %s gpio_status:%d\n", line, MOD_TAG,
		"satellite_ioctl", name, v);
	s_satellite_pdata->gpios[idx].value = v;
	return put_user(v, uarg) ? -EFAULT : 0;
}

static long satellite_ioctl(struct file *f, unsigned int cmd, unsigned long arg)
{
	void __user *uarg = (void __user *)arg;
	int value;

	sat_info(0x315, "enter satellite_ioctl\n");
	if (!s_satellite_pdata || !s_probe_finished) {
		pr_err("%s: SATELLITE Probing Pending.Try Again\n", __func__);
		return -EAGAIN;
	}
	sat_info(0x31b, "satellite_ioctl cmd = %d\n", abs((int)(cmd - OPLUS_POWER_ON)));

	switch (cmd) {
	case OPLUS_POWER_ON:
	case OPLUS_POWER_OFF:
		if (cmd == OPLUS_POWER_ON)
			sat_info(0x33e, "Enter Powen on ebable\n");
		else
			sat_info(0x34a, "Enter Powen on disable\n");
		if (get_user(value, (int __user *)uarg)) {
			sat_info(cmd == OPLUS_POWER_ON ? 0x340 : 0x34c,
				 "OPLUS_AP2CP_GPIO_SET_VALUE copy_from_user value fail");
			return -EFAULT;
		}
		pr_err("%s: SATELLITE_CMD_PWR_CTRL value: %d\n", __func__, value);
		return cmd == OPLUS_POWER_ON ? satellite_power_on(value)
					     : satellite_power_off(value);
	case OPLUS_GPIO_RST_SET_VALUE:
		sat_info(0x333, "Enter OPLUS_GPIO_RST_SET_VALUE\n");
		return satellite_set_gpio_ioctl(GPIO_RST, uarg, 0x335,
						"OPLUS_GPIO_RST_SET_VALUE");
	case OPLUS_AP2CP_GPIO_SET_VALUE:
		sat_info(799, "Enter OPLUS_AP2CP_GPIO_SET_VALUE\n");
		return satellite_set_gpio_ioctl(GPIO_AP2CP, uarg, 0x321,
						"OPLUS_AP2CP_GPIO_SET_VALUE");
	case OPLUS_CP2AP_GPIO_GET_VALUE:
		sat_info(0x329, "Enter OPLUS_CP2AP_GPIO_GET_VALUE\n");
		return satellite_get_gpio_ioctl(GPIO_CP2AP, uarg, 0x32b,
						"OPLUS_CP2AP_GPIO_GET_VALUE");
	case OPLUS_PA_GPIO_SET_VALUE:
		sat_info(0x356, "Enter OPLUS_PA_GPIO_SET_VALUE\n");
		return satellite_set_gpio_ioctl(GPIO_PA, uarg, 0x358,
						"OPLUS_PA_GPIO_SET_VALUE");
	case OPLUS_RF_GPIO_SET_VALUE:
		sat_info(0x360, "Enter OPLUS_RF_GPIO_SET_VALUE\n");
		return satellite_set_gpio_ioctl(GPIO_RF, uarg, 0x362,
						"OPLUS_RF_GPIO_SET_VALUE");
	case OPLUS_RF_GPIO_GET_VALUE:
		sat_info(0x36a, "Enter OPLUS_RF_GPIO_GET_VALUE\n");
		return satellite_get_gpio_ioctl(GPIO_RF, uarg, 0x36c,
						"OPLUS_RF_GPIO_GET_VALUE");
	case OPLUS_CLK_ENABLE:
		sat_info(0x374, "OPLUS_CLK_ENABLE\n");
		if (satellite_switch_pinctl_state(1)) {
			pr_err("%s: Unable to switch to PIN_STATE_701_CLKACTIVE \n", __func__);
			return -EFAULT;
		}
		return 0;
	case OPLUS_CLK_DISABLE:
		sat_info(0x37c, "OPLUS_CLK_DISABLE\n");
		if (satellite_switch_pinctl_state(0)) {
			pr_err("%s: Unable to switch to PIN_STATE_701_CLKDEFAULT \n", __func__);
			return -EFAULT;
		}
		return 0;
	case OPLUS_STATE_GET: {
		struct satellite_ldo_state st = {};

		sat_info(900, "Enter OPLUS_STATE_GET\n");
		if (copy_from_user(&st, uarg, sizeof(st))) {
			sat_info(0x386, "OPLUS_CLK_DISABLE copy_from_user value fail");
			return -EFAULT;
		}
		sat_info(0x38a, "OPLUS_STATE_GET ldo_state.ldo_type:%d\n", st.ldo_type);
		st.state = satellite_get_ldo_states(st.ldo_type);
		sat_info(0x38c, "OPLUS_STATE_GET ldo_state.state:%d\n", st.state);
		return copy_to_user(uarg, &st, sizeof(st)) ? -EFAULT : 0;
	}
	case OPLUS_POWER_STATE_CHECK:
		sat_info(0x392, "Enter OPLUS_POWER_STATE_CHECK");
		value = oplus_satellite_power_get();
		if (put_user(value, (int __user *)uarg))
			sat_info(0x395, "Power state copy to user failed\n");
		return 0;
	case OPLUS_POWER_OFF_BY_USER:
		if (satellite_power_off_by_user())
			sat_info(0x39a, "Power off by user failed\n");
		return 0;
	}
	sat_info(0x3bb, "Wrong cmd index\n");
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
	sat_info(0x3cf, "value=%d\n", 0);
	if (copy_from_user(kbuf, buf, len))
		memset(kbuf, 0, sizeof(kbuf));
	sat_info(0x3d2, "value00=%d\n", kbuf[0] - '0');
	satellite_power_on(kbuf[0] - '0');
	*off += len;
	return len;
}

static int satellite_open(struct inode *inode, struct file *f)
{
	sat_info(0x2f5, "satellite_open\n");
	return 0;
}

static int satellite_fasync(int fd, struct file *f, int on)
{
	sat_info(0x302, "satellite_fasync\n");
	return fasync_helper(fd, f, on, &satellite_key_fasync);
}

static int satellite_release(struct inode *inode, struct file *f)
{
	sat_info(0x308, "satellite_release\n");
	satellite_fasync(-1, f, 0);
	return 0;
}

static const struct file_operations satellite_dev_fops = {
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
				   "satellite_701", pd);
	if (ret) {
		pr_err("%s: satellite_setup_irq irq:%d,rc:%d", __func__, irq, ret);
		return ret;
	}
	sat_info(0x2ec, "satellite_setup_irq irq:%d,rc:%d", irq, 0);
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

static void satellite_gpio_populate_dt_pinfo(struct platform_device *pdev,
					     struct satellite_platform_data *pd)
{
	struct satellite_gpio_info *g;
	int i;

	for (i = 0; i < GPIO_NUM; i++) {
		g = &pd->gpios[i];
		g->gpio = of_get_named_gpio(pdev->dev.of_node, g->dt_name, 0);
		if (g->gpio < 0) {
			sat_info(0x27d, "gpio %d is invalid!\n", i);
			continue;
		}
		if (gpio_request(g->gpio, g->label ?: "")) {
			sat_notice(0x277, "failed to request gpio %d\n", g->gpio);
			g->gpio = -1;
			continue;
		}
		sat_info(0x280, "gpio_request: %d\n", g->gpio);
	}
	sat_info(0x28d, "leave satellite_gpio_populate_dt_pinfo\n");
}

static int satellite_power_vreg_init(struct platform_device *pdev,
				     struct satellite_platform_data *pd)
{
	static const struct { int ldo; const char *supply; int line; } v[] = {
		{ LDO_DVDD_0P6,  "satellite,dvdd_0p6",  0x242 },
		{ LDO_DVDD_0P75, "satellite,dvdd_0p75", 0x24e },
		{ LDO_AVDD_0P9,  "satellite,avdd_0p9",  599 },
		{ LDO_DVDD_0P8,  "satellite,dvdd_0p8",  0x263 },
	};
	int i;

	sat_info(0x236, "enter satellite_power_vreg_init\n");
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

	sat_info(0x3eb, "enter satellite_probe!!!\n");
	s_satellite_major = register_chrdev(0, CHRDEV_NAME, &satellite_dev_fops);
	if (s_satellite_major < 0) {
		pr_err("%s: failed to allocate char dev\n", __func__);
		return -1;
	}
	s_satellite_class = class_create("satellite-dev");
	if (IS_ERR(s_satellite_class)) {
		pr_err("%s: coudn't create class\n", __func__);
		ret = -1;
		goto err_chrdev;
	}
	dev = device_create(s_satellite_class, NULL, MKDEV(s_satellite_major, 0),
			    NULL, "701_satellite");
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
	sat_info(0x40f, "enter satellite_wakeup_notify!!!\n");
	if (!pd->ws) {
		pr_err("%s, Failed to wakeup_source_register satellite_wakeup_notify\n",
		       __func__);
		ret = -1;
		goto err_free;
	}
	pd->gpios = satellite_gpio_info_table;
	s_satellite_pdata = pd;
	satellite_gpio_populate_dt_pinfo(pdev, pd);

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
	satellite_gpio_free_all(pd);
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
	free_irq(pd->irq, pd);
	satellite_gpio_free_all(pd);
	wakeup_source_unregister(pd->ws);
	kfree(pd);
	s_satellite_pdata = NULL;
}

static const struct of_device_id satellite_match_table[] = {
	{ .compatible = "oplus,701_satellite" },
	{}
};
MODULE_DEVICE_TABLE(of, satellite_match_table);

static struct platform_driver satellite_power_driver = {
	.probe	= satellite_probe,
	.remove	= satellite_remove,
	.driver	= {
		.name		= "oplus_satellite",
		.owner		= THIS_MODULE,
		.of_match_table	= satellite_match_table,
	},
};

static int __init satellite_init(void)
{
	int ret;

	s_probe_finished = false;
	sat_info(0x480, "enter satellite_init\n");
	ret = platform_driver_register(&satellite_power_driver);
	if (ret)
		pr_err("%s: failed to register platform driver\n", __func__);
	else
		sat_info(0x486, "satellite_init end\n");
	return ret;
}

static void __exit satellite_exit(void)
{
	platform_driver_unregister(&satellite_power_driver);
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
