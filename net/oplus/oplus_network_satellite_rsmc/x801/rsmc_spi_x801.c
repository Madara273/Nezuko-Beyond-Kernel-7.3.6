// SPDX-License-Identifier: GPL-2.0
/*
 * X801 SPI transport and board resources: the "cetc,rsmc" SPI driver parses
 * the DT (GPIOs with their antenna truth tables, TCXO supply, SPI settings,
 * platform, MediaTek PMIC voter), and rsmc_register_dev_x801() claims the
 * GPIOs, sets up the TCXO and the data-ready IRQ once the netlink side is up.
 *
 * Chip registers are 32-bit SPI frames: byte 0 is the address (bit 7 set to
 * read), bytes 1-3 the 24-bit value.
 */
#include <linux/delay.h>
#include <linux/gpio.h>
#include <linux/interrupt.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/of_gpio.h>
#include <linux/of_platform.h>
#include <linux/pinctrl/consumer.h>
#include <linux/platform_device.h>
#include <linux/regmap.h>
#include <linux/regulator/consumer.h>
#include <linux/slab.h>
#include <linux/spi/spi.h>
#include <linux/unaligned.h>
#include "rsmc_x801.h"

#define SPI_MIN_SPEED	1625000
#define SPI_MAX_SPEED	5000000

static struct smc_core_data *g_smc_core;
static bool g_irq_enabled;

struct smc_core_data *smc_get_core_data_x801(void)
{
	return g_smc_core;
}

static int rsmc_spi_xfer(struct smc_core_data *cd, const void *tx, void *rx, u32 len)
{
	struct spi_transfer t = { .tx_buf = tx, .rx_buf = rx, .len = len, .bits_per_word = 8 };

	return spi_sync_transfer(cd->spi, &t, 1);
}

int rsmc_spi_read_x801(void *buf, u32 len)
{
	struct smc_core_data *cd = g_smc_core;
	int ret;

	len = min_t(u32, len, sizeof(cd->rx_buf));
	mutex_lock(&cd->spi_mutex);
	memset(cd->tx_buf, 0, sizeof(cd->tx_buf));
	ret = rsmc_spi_xfer(cd, cd->tx_buf, cd->rx_buf, len);
	if (ret)
		rsmc_info("spi_sync fail %d", ret);
	memcpy(buf, cd->rx_buf, len);
	mutex_unlock(&cd->spi_mutex);
	return ret ?: len;
}

int rsmc_spi_write_x801(const void *buf, u32 len)
{
	struct smc_core_data *cd = g_smc_core;
	int ret;

	if (len > sizeof(cd->tx_buf)) {
		rsmc_info("tx_buf memcpy_s fail");
		return -EINVAL;
	}
	mutex_lock(&cd->spi_mutex);
	memcpy(cd->tx_buf, buf, len);
	ret = rsmc_spi_xfer(cd, cd->tx_buf, NULL, len);
	if (ret)
		rsmc_info("spi_sync error = %d", ret);
	mutex_unlock(&cd->spi_mutex);
	return ret ?: len;
}

/* one register frame, retried once after 5 ms */
static int rsmc_spi_reg_xfer(struct smc_core_data *cd)
{
	int ret = rsmc_spi_xfer(cd, cd->reg_tx, cd->reg_rx, 4);

	if (ret) {
		rsmc_info("spi_sync %d", ret);
		mdelay(5);
		ret = rsmc_spi_xfer(cd, cd->reg_tx, cd->reg_rx, 4);
		rsmc_info("spi_sync %d", ret);
	}
	return ret;
}

int rsmc_spi_reg_read(u8 addr, u32 *val)
{
	struct smc_core_data *cd = g_smc_core;
	int ret;

	if (!val)
		return -EINVAL;
	mutex_lock(&cd->spi_mutex);
	memset(cd->reg_tx, 0, sizeof(cd->reg_tx));
	cd->reg_tx[0] = addr | 0x80;
	ret = rsmc_spi_reg_xfer(cd);
	*val = get_unaligned_be32(cd->reg_rx);
	mutex_unlock(&cd->spi_mutex);
	pr_info("INFO(%s:%d) SPI reg read success\n", kbasename(__FILE__), __LINE__);
	rsmc_info("addr:%d,value:0x%x", addr, *val);
	return ret;
}

int rsmc_spi_reg_write(u8 addr, u32 val)
{
	struct smc_core_data *cd = g_smc_core;
	int ret;

	mutex_lock(&cd->spi_mutex);
	put_unaligned_be32(val & 0xffffff, cd->reg_tx);
	cd->reg_tx[0] = addr & 0x7f;
	ret = rsmc_spi_reg_xfer(cd);
	pr_info("INFO(%s:%d) SPI reg write success\n", kbasename(__FILE__), __LINE__);
	mutex_unlock(&cd->spi_mutex);
	return ret;
}

static int rsmc_spi_set_speed(u32 hz)
{
	struct smc_core_data *cd = g_smc_core;

	if (!cd)
		return -EINVAL;
	cd->spi->bits_per_word = 8;
	cd->spi->mode = SPI_MODE_0;
	cd->spi->max_speed_hz = hz;
	if (spi_setup(cd->spi)) {
		rsmc_info("spi setup fail");
		return -EIO;
	}
	rsmc_info("set speed %d succ", cd->spi->max_speed_hz);
	return 0;
}

int rsmc_spi_set_min_speed(void)
{
	return rsmc_spi_set_speed(SPI_MIN_SPEED);
}

int rsmc_spi_set_max_speed(void)
{
	return rsmc_spi_set_speed(SPI_MAX_SPEED);
}

void rsmc_spi_irq_ctl_x801(bool enable)
{
	struct smc_core_data *cd = g_smc_core;

	/* keep enable/disable depth balanced across the download retries */
	if (enable != g_irq_enabled) {
		if (enable)
			enable_irq(cd->irq);
		else
			disable_irq(cd->irq);
		g_irq_enabled = enable;
	}
	rsmc_info("irq:%d,ctl:%d", cd->irq, enable);
}

static irqreturn_t rsmc_irq_thread(int irq, void *data)
{
	rsmc_info("irq:%d, spi status:%d", irq, get_spi_status());
	rsmc_spi_recv_proc();
	return IRQ_HANDLED;
}

static int smc_setup_irq(struct smc_core_data *cd)
{
	int irq = gpio_to_irq(cd->irq_gpio);
	int rc = request_threaded_irq(irq, NULL, rsmc_irq_thread,
				      IRQF_TRIGGER_FALLING | IRQF_ONESHOT | IRQF_NO_SUSPEND,
				      "rsmc", cd);

	rsmc_info("irq:%d,rc:%d", irq, rc);
	if (rc)
		return rc;
	irq_set_irq_wake(irq, 1);
	disable_irq(irq);
	g_irq_enabled = false;
	cd->irq = irq;
	return 0;
}

static void smc_setup_out_gpio(int gpio, const char *label, int val)
{
	int ret;

	if (gpio < 0)
		return;
	ret = gpio_request(gpio, label);
	if (ret) {
		rsmc_info("%s %d request failed %d", label, gpio, ret);
		return;
	}
	rsmc_info("%s %d value %d", label, gpio, gpio_get_value(gpio));
	ret = gpio_direction_output(gpio, val);
	if (ret)
		rsmc_info("%s %d output %d err %d", label, gpio, val, ret);
	else
		rsmc_info("%s %d value %d", label, gpio, gpio_get_value(gpio));
}

static void smc_setup_irq_gpio(int gpio)
{
	int ret;

	if (gpio < 0)
		return;
	ret = gpio_request(gpio, "rsmc_irq");
	if (ret) {
		rsmc_info("irq_gpio %d request failed %d", gpio, ret);
		return;
	}
	rsmc_info("irq_gpio %d value %d", gpio, gpio_get_value(gpio));
	gpio_set_value(gpio, 1);
	ret = gpio_direction_input(gpio);
	if (ret)
		rsmc_info("irq_gpio %d input err %d", gpio, ret);
	else
		rsmc_info("irq_gpio %d value %d", gpio, gpio_get_value(gpio));
}

static void smc_setup_tcxo_pwr(struct smc_core_data *cd)
{
	int ret;

	if (cd->tcxo_use_count)
		goto ok;
	if (cd->tcxo_type == TCXO_TYPE_GPIO) {
		ret = gpio_request(cd->tcxo_gpio, "rsmc-tcxo-vcc-gpio");
		if (ret) {
			rsmc_info("request gpio %d for %s failed", cd->tcxo_gpio, "rsmc-tcxo-vcc-gpio");
			return;
		}
		rsmc_info("tcxo_pwr_gpio %d value %d", cd->tcxo_gpio, gpio_get_value(cd->tcxo_gpio));
		ret = gpio_direction_output(cd->tcxo_gpio, 0);
		if (ret) {
			rsmc_info("tcxo_pwr_gpio %d output high err %d", cd->tcxo_gpio, ret);
			return;
		}
		rsmc_info("tcxo_pwr_gpio %d value %d", cd->tcxo_gpio, gpio_get_value(cd->tcxo_gpio));
	} else if (cd->tcxo_type == TCXO_TYPE_LDO) {
		cd->tcxo_reg = regulator_get(&cd->spi->dev, "rsmc-tcxo-vcc");
		if (IS_ERR_OR_NULL(cd->tcxo_reg)) {
			rsmc_info("fail to get %s", "rsmc-tcxo-vcc");
			return;
		}
		if (regulator_set_voltage(cd->tcxo_reg, cd->tcxo_uv, cd->tcxo_uv)) {
			regulator_put(cd->tcxo_reg);
			cd->tcxo_reg = NULL;
			rsmc_info("fail to set %s", "rsmc-tcxo-vcc");
			return;
		}
		rsmc_info("tcxo-vcc setup succ!");
	}
ok:
	cd->tcxo_use_count++;
}

void rsmc_tcxo_power_free(struct smc_core_data *cd)
{
	if (!cd || !cd->tcxo_type || --cd->tcxo_use_count > 0)
		return;
	switch (cd->tcxo_type) {
	case TCXO_TYPE_GPIO:
		gpio_direction_output(cd->tcxo_gpio, 0);
		gpio_free(cd->tcxo_gpio);
		break;
	case TCXO_TYPE_LDO:
		if (IS_ERR_OR_NULL(cd->tcxo_reg))
			rsmc_info("fail to get %s", "tcxo-vcc");
		else
			regulator_put(cd->tcxo_reg);
		cd->tcxo_reg = NULL;
		break;
	default:
		rsmc_info("invalid power type %d", cd->tcxo_type);
	}
}

static void smc_free_gpio(struct smc_core_data *cd)
{
	const int g[] = {
		cd->soc_en_gpio, cd->mcu_rst_gpio, cd->pa_gpio, cd->tx_ant_gpio, cd->rx_ant_gpio,
		cd->vc_ant_gpio[0], cd->vc_ant_gpio[1], cd->vc_ant_gpio[2], cd->irq_gpio,
		cd->vc_ant_gpio[3], cd->llna_gpio, cd->s2lna_gpio, cd->lprotect_gpio,
		cd->srx_switch_gpio,
	};
	int i;

	for (i = 0; i < ARRAY_SIZE(g); i++)
		if (g[i] >= 0)
			gpio_free(g[i]);
}

int rsmc_register_dev_x801(void)
{
	static const char * const vc_label[] = {
		"rsmc_vc1_ant", "rsmc_vc2_ant", "rsmc_vc3_ant", "rsmc_vc4_ant"
	};
	struct smc_core_data *cd = g_smc_core;
	int i, ret;

	rsmc_info("enter");
	if (!cd) {
		rsmc_info("input null");
		return -EINVAL;
	}
	if (cd->registered) {
		rsmc_info("smc have registerd");
		return -EINVAL;
	}

	smc_setup_tcxo_pwr(cd);
	smc_setup_out_gpio(cd->soc_en_gpio, "rsmc_soc_en", 0);
	smc_setup_out_gpio(cd->mcu_rst_gpio, "rsmc_mcu_reset", 0);
	smc_setup_out_gpio(cd->tx_ant_gpio, "rsmc_tx_ant", 0);
	smc_setup_out_gpio(cd->rx_ant_gpio, "rsmc_rx_ant", 1);
	for (i = 0; i < 4; i++)
		smc_setup_out_gpio(cd->vc_ant_gpio[i], vc_label[i], cd->vc_truth[i] & 1);
	smc_setup_out_gpio(cd->llna_gpio, "Llna_gpio", cd->llna_truth & 1);
	smc_setup_out_gpio(cd->s2lna_gpio, "S2lna_gpio", cd->s2lna_truth & 1);
	smc_setup_out_gpio(cd->lprotect_gpio, "Lprotect_gpio", cd->lprotect_truth & 1);
	smc_setup_out_gpio(cd->srx_switch_gpio, "Srx_ant_switch_gpio", cd->srx_switch_truth & 1);
	smc_setup_out_gpio(cd->pa_gpio, "rsmc_pa_pwr", 0);
	smc_setup_irq_gpio(cd->irq_gpio);

	rsmc_info("enter smc_setup_spi");
	ret = rsmc_spi_set_min_speed();
	if (ret) {
		rsmc_info("spi dev init fail");
		smc_free_gpio(cd);
		rsmc_tcxo_power_free(cd);
		return ret;
	}
	spi_set_drvdata(cd->spi, cd);
	if (smc_setup_irq(cd)) {
		rsmc_info("failed to setup irq");
		return 0;
	}
	cd->registered = 1;
	return 0;
}

void rsmc_unregister_dev_x801(void)
{
	struct smc_core_data *cd = g_smc_core;

	if (!cd)
		return;

	if (cd->registered)
		free_irq(cd->irq, cd);
	cd->registered = 0;
	smc_free_gpio(cd);
	rsmc_tcxo_power_free(cd);
}

static int smc_get_gpio(struct device_node *np, const char *name)
{
	int gpio = of_get_named_gpio(np, name, 0);

	rsmc_info("%s = %d", name, gpio);
	return gpio;
}

static void smc_get_truth(struct device_node *np, const char *name, u32 *val)
{
	if (!of_property_read_u32(np, name, val))
		rsmc_info("%s %d", name, *val);
}

static int smc_parse_gpio_config_x801(struct device_node *np, struct smc_core_data *cd)
{
	static const char * const vc_gpio[] = {
		"rsmc_vc1_ant_gpio", "rsmc_vc2_ant_gpio", "rsmc_vc3_ant_gpio", "rsmc_vc4_ant_gpio"
	};
	static const char * const vc_truth[] = {
		"vc1_truth_table_value", "vc2_truth_table_value",
		"vc3_truth_table_value", "vc4_truth_table_value"
	};
	int i;

	cd->soc_en_gpio = smc_get_gpio(np, "en_gpio");
	if (cd->soc_en_gpio == -EPROBE_DEFER) {
		pr_info("INFO(%s:%d) en_gpio EPROBE_DEFER error!\n", kbasename(__FILE__), __LINE__);
		return -EPROBE_DEFER;
	}
	cd->mcu_rst_gpio = smc_get_gpio(np, "mcu_rst_gpio");
	if (cd->mcu_rst_gpio == -EPROBE_DEFER) {
		pr_info("INFO(%s:%d) mcu_rst_gpio EPROBE_DEFER error!\n", kbasename(__FILE__),
			__LINE__);
		return -EPROBE_DEFER;
	}
	cd->pa_gpio = smc_get_gpio(np, "pa_gpio");
	cd->rx_ant_gpio = smc_get_gpio(np, "rx_ant_gpio");
	cd->tx_ant_gpio = smc_get_gpio(np, "tx_ant_gpio");
	cd->irq_gpio = smc_get_gpio(np, "irq_gpio");
	for (i = 0; i < 4; i++) {
		cd->vc_ant_gpio[i] = smc_get_gpio(np, vc_gpio[i]);
		smc_get_truth(np, vc_truth[i], &cd->vc_truth[i]);
	}
	cd->llna_gpio = smc_get_gpio(np, "Llna_gpio");
	smc_get_truth(np, "Llna_truth_table_value", &cd->llna_truth);
	cd->s2lna_gpio = smc_get_gpio(np, "S2lna_gpio");
	smc_get_truth(np, "S2lna_truth_table_value", &cd->s2lna_truth);
	cd->lprotect_gpio = smc_get_gpio(np, "Lprotect_gpio");
	smc_get_truth(np, "Lprotect_truth_table_value", &cd->lprotect_truth);
	cd->srx_switch_gpio = smc_get_gpio(np, "Srx_ant_switch_gpio");
	smc_get_truth(np, "Srx_ant_switch_truth_table_value", &cd->srx_switch_truth);
	return 0;
}

static void smc_parse_spi_config_x801(struct device_node *np, struct smc_core_data *cd)
{
	u32 v;

	if (!of_property_read_u32(np, "spi-max-frequency", &v)) {
		cd->spi_max_speed = v;
		rsmc_info("spi-max-frequency configured %d", v);
	}
	if (!of_property_read_u32(np, "spi-bus-id", &v)) {
		cd->spi_bus_id = v;
		rsmc_info("spi-bus-id configured %d", v);
	}
	if (!of_property_read_u32(np, "spi-mode", &v)) {
		cd->spi_mode = v;
		rsmc_info("spi-mode configured %d", v);
	}
	if (!of_property_read_u32(np, "bits-per-word", &v)) {
		cd->spi_bits = v;
		rsmc_info("bits-per-word configured %d", v);
	}
	if (!cd->spi_max_speed)
		cd->spi_max_speed = 1000000;
	if (!cd->spi_bits)
		cd->spi_bits = 8;
	cd->spi->mode = cd->spi_mode;
	cd->spi->max_speed_hz = cd->spi_max_speed;
	cd->spi->bits_per_word = cd->spi_bits;
}

static int smc_parse_tcxo_power_config(struct device_node *np, struct smc_core_data *cd)
{
	u32 v;

	if (of_property_read_u32(np, "rsmc-tcxo-vcc-type", &cd->tcxo_type) || !cd->tcxo_type) {
		rsmc_info("power type not config or 0, unused");
	} else if (cd->tcxo_type == TCXO_TYPE_LDO) {
		of_property_read_u32(np, "rsmc-tcxo-vcc-value", &cd->tcxo_uv);
		pr_info("INFO(%s:%d) rsmc-tcxo-vcc-value = %d\n", kbasename(__FILE__), __LINE__,
			cd->tcxo_uv);
	} else if (cd->tcxo_type == TCXO_TYPE_GPIO) {
		cd->tcxo_gpio = of_get_named_gpio(np, "tcxo_pwr_gpio", 0);
		pr_info("INFO(%s:%d) rsmc-vcc-gpio = %d\n", kbasename(__FILE__), __LINE__,
			cd->tcxo_gpio);
		if (cd->tcxo_gpio == -EPROBE_DEFER) {
			pr_info("INFO(%s:%d) tcxo_pwr_gpio EPROBE_DEFER error!\n",
				kbasename(__FILE__), __LINE__);
			return -EPROBE_DEFER;
		}
	} else {
		rsmc_info("invaild power type %d", cd->tcxo_type);
	}
	if (!of_property_read_u32(np, "tcxo_pwr_after_delay_ms", &v)) {
		cd->tcxo_delay_ms = v;
		rsmc_info("tcxo_pwr_after_delay_ms %d", v);
	}
	return 0;
}

/* MediaTek: "mediatek,rsmc-voter" = <&node reg mask version>, set/clr at reg + 1/2 */
static int rsmc_voter_of_property_parse(struct device_node *np, struct smc_core_data *cd)
{
	struct of_phandle_args args;
	struct platform_device *pdev;
	int ret;

	if (!of_find_property(np, "mediatek,rsmc-voter", NULL)) {
		rsmc_info("rsmc voter not config");
		return -ENODEV;
	}
	ret = of_parse_phandle_with_fixed_args(np, "mediatek,rsmc-voter", 3, 0, &args);
	if (ret) {
		rsmc_info("of_parse_phandle_with_fixed_args fail");
		return ret;
	}
	pdev = of_find_device_by_node(args.np->child);
	of_node_put(args.np);
	if (!pdev) {
		rsmc_info("of_find_device_by_node fail");
		return -ENODEV;
	}
	cd->voter_regmap = dev_get_regmap(pdev->dev.parent, NULL);
	if (!cd->voter_regmap) {
		rsmc_info("dev_get_regmap fail");
		platform_device_put(pdev);
		return -ENODEV;
	}
	cd->voter_reg = args.args[0];
	cd->voter_mask = args.args[1];
	cd->voter_version = args.args[2];
	rsmc_info("voter - reg:0x%x, mask:0x%x, version:%d", cd->voter_reg, cd->voter_mask,
		  cd->voter_version);
	return 0;
}

static int smc_parse_config_x801(struct device_node *np, struct smc_core_data *cd)
{
	u32 platform = 0;
	int ret;

	ret = smc_parse_tcxo_power_config(np, cd);
	if (ret)
		return ret;
	ret = smc_parse_gpio_config_x801(np, cd);
	if (ret)
		return ret;
	smc_parse_spi_config_x801(np, cd);
	ret = of_property_read_u32(np, "platform", &platform);
	if (ret)
		return ret;
	cd->platform = platform;
	rsmc_info("platform %d", cd->platform);
	if (cd->platform == 0) {
		ret = rsmc_voter_of_property_parse(np, cd);
		if (ret)
			return ret;
	}
	cd->np = np;
	return 0;
}

static int satellite_pinctrl_init(struct smc_core_data *cd)
{
	cd->irq_pinctrl = devm_pinctrl_get(&cd->spi->dev);
	rsmc_info("devm_pinctrl_get");
	if (IS_ERR(cd->irq_pinctrl)) {
		rsmc_info("rsmc pinctrl get error");
		return PTR_ERR(cd->irq_pinctrl);
	}
	cd->irq_active = pinctrl_lookup_state(cd->irq_pinctrl, "irq_active");
	rsmc_info("pinctrl_lookup_state");
	if (IS_ERR(cd->irq_active)) {
		rsmc_info("get the state of pmic irq_active is fail");
		return PTR_ERR(cd->irq_active);
	}
	if (pinctrl_select_state(cd->irq_pinctrl, cd->irq_active))
		rsmc_info("change irq_active state to default err");
	else
		rsmc_info("Change irq_active gpio  in QCOM");
	return 0;
}

/* MediaTek: the SPI pins' default/active states live on the controller */
static int smc_spi_pinctrl_init(struct smc_core_data *cd)
{
	cd->spi_pinctrl = devm_pinctrl_get(cd->spi->controller->dev.parent);
	if (IS_ERR(cd->spi_pinctrl)) {
		pr_info("INFO(%s:%d) rsmc pinctrl get error\n", kbasename(__FILE__), __LINE__);
		return PTR_ERR(cd->spi_pinctrl);
	}
	cd->spi_default = pinctrl_lookup_state(cd->spi_pinctrl, "oplus_rsmc_spi_default");
	if (IS_ERR(cd->spi_default)) {
		pr_info("INFO(%s:%d) get the state of spi default is fail\n",
			kbasename(__FILE__), __LINE__);
		return PTR_ERR(cd->spi_default);
	}
	cd->spi_active = pinctrl_lookup_state(cd->spi_pinctrl, "oplus_rsmc_spi_active");
	if (IS_ERR(cd->spi_active)) {
		pr_info("INFO(%s:%d) get the state of spi active is fail\n",
			kbasename(__FILE__), __LINE__);
		return PTR_ERR(cd->spi_active);
	}
	pinctrl_select_state(cd->spi_pinctrl, cd->spi_default);
	pr_info("INFO(%s:%d) Change spi state to default\n", kbasename(__FILE__), __LINE__);
	return 0;
}

static int smc_probe(struct spi_device *spi)
{
	struct smc_core_data *cd;
	int ret;

	rsmc_info("in");
	cd = kzalloc(sizeof(*cd), GFP_KERNEL);
	if (!cd) {
		rsmc_info("malloc smc_core_data_error");
		return -ENOMEM;
	}
	cd->spi = spi;
	ret = smc_parse_config_x801(spi->dev.of_node, cd);
	if (ret == -EPROBE_DEFER)
		goto free;
	if (ret) {
		rsmc_info("parse dts fail");
		goto fail;
	}
	if (cd->platform == 1 && satellite_pinctrl_init(cd)) {
		pr_info("%s, Failed to satellite_pinctrl_init\n", __func__);
		goto fail;
	}
	mutex_init(&cd->spi_mutex);
	spi_set_drvdata(spi, cd);
	if (cd->platform == 0 && smc_spi_pinctrl_init(cd)) {
		pr_info("INFO(%s:%d) rsmc pinctrl set error\n", kbasename(__FILE__), __LINE__);
		goto fail;
	}
	g_smc_core = cd;
	rsmc_info("out");
	return 0;
fail:
	ret = -ENODEV;
free:
	kfree(cd);
	return ret;
}

static void smc_remove(struct spi_device *spi)
{
	rsmc_info("in");
	if (g_smc_core == spi_get_drvdata(spi))
		g_smc_core = NULL;
	kfree(spi_get_drvdata(spi));
}

const struct of_device_id g_rsmc_psoc_match_table_x801[] = {
	{ .compatible = "cetc,rsmc" },
	{}
};
EXPORT_SYMBOL_GPL(g_rsmc_psoc_match_table_x801);

static const struct spi_device_id rsmc_spi_id[] = {
	{ "rsmc", 0 },
	{}
};
MODULE_DEVICE_TABLE(spi, rsmc_spi_id);

static struct spi_driver g_rsmc_spi_driver = {
	.driver = {
		.name = "rsmc",
		.of_match_table = g_rsmc_psoc_match_table_x801,
	},
	.id_table = rsmc_spi_id,
	.probe = smc_probe,
	.remove = smc_remove,
};

int rsmc_spi_init_x801(void)
{
	int ret = spi_register_driver(&g_rsmc_spi_driver);

	rsmc_info("call spi_register_driver ret %d", ret);
	return ret;
}

void rsmc_spi_exit_x801(void)
{
	spi_unregister_driver(&g_rsmc_spi_driver);
}
