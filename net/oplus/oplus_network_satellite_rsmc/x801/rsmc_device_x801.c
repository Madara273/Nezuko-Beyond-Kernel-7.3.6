// SPDX-License-Identifier: GPL-2.0
/*
 * X801 device control: power sequencing (PMIC voter, TCXO, enable/reset
 * GPIOs, PLL bring-up over SPI registers), firmware download, the antenna
 * switch truth tables, and the SPI receive thread that turns chip IRQs into
 * uplink messages.
 *
 * Power-on flow, driven by RSMC_MSG_INIT messages from userspace: each one
 * carries one firmware block; after the last block the chip is powered,
 * handshaken ('$' -> 0xaa, 'U' -> 0x55, 0xaa), fed 254-byte blocks
 * ('$'/'*' marker, length, data, xor check byte acked by the chip) and then
 * must answer with a "$STA,..." self-test line within 250 jiffies, or the
 * download is retried up to 3 times.
 */
#include <linux/delay.h>
#include <linux/gpio.h>
#include <linux/kthread.h>
#include <linux/pinctrl/consumer.h>
#include <linux/regmap.h>
#include <linux/regulator/consumer.h>
#include <linux/sched.h>
#include <linux/semaphore.h>
#include <linux/slab.h>
#include <linux/string.h>
#include <linux/timer.h>
#include <uapi/linux/sched/types.h>
#include "rsmc_x801.h"

#define FW_BLOCK		254
#define WAIT_STA_TIMEOUT	250	/* jiffies */
#define SPI_RECV_TIMEOUT	250	/* jiffies */

enum { SPI_IDLE, SPI_SENDING, SPI_RECEIVING };
enum { ANT_DEFAULT, ANT_RX, ANT_TX };

/* download error codes reported in rsmc_init_rsp.err */
enum { DL_OK, DL_HANDSHAKE_TIMEOUT = 3, DL_HANDSHAKE_FAIL, DL_CRC_FAIL, DL_STA_FAIL };

static u8 Srx_Ant_Switch_Flag = 1;

static struct {
	bool chip_on;
	struct mutex access_mutex;
	u32 ant_state;
	u32 ant_mode;		/* what to restore after a $DTX: 0 rx, 1 default */
	struct timer_list wait_sta_timer;
	bool sta_ok;
	u32 sta_retry;
	u32 dl_err;
	struct semaphore spi_sem;
	int spi_status;
	struct timer_list spi_recv_timer;
	bool spi_recv_timer_on;
	atomic_t spi_irq;
	rsmc_msg_fn up_notify;
} g_dev;

static struct task_struct *g_rsmc_spi_ctx;

static struct {
	u8 *buf;
	u32 block_num;
	u32 file_len;
	u32 block_len;
} g_rsmc_fw_ctx;

static void fw_buffer_free(void)
{
	kvfree(g_rsmc_fw_ctx.buf);
	g_rsmc_fw_ctx.buf = NULL;
}

void send_msg_to_ctrl_x801(void *msg)
{
	if (msg && g_dev.up_notify)
		g_dev.up_notify(msg);
}

int get_spi_status(void)
{
	return g_dev.spi_status;
}

static void gpio_out(int gpio, int val)
{
	if (gpio >= 0)
		gpio_set_value(gpio, val);
}

static void rsmc_voter_update(struct smc_core_data *cd, u32 reg, const char *what)
{
	int ret;

	if (IS_ERR_OR_NULL(cd->voter_regmap)) {
		rsmc_info("voter regmap is invalid");
		return;
	}
	ret = regmap_update_bits(cd->voter_regmap, reg, cd->voter_mask, cd->voter_mask);
	if (ret)
		rsmc_info("regmap_update_bits failed - reg:0x%x, mask:0x%x, ret:%d",
			  reg, cd->voter_mask, ret);
	else
		rsmc_info("%s voter - reg:0x%x, mask:0x%x", what, reg, cd->voter_mask);
}

/* the voter block has set (reg + 1) and clear (reg + 2) registers */
static void rsmc_voter_set(struct smc_core_data *cd)
{
	rsmc_voter_update(cd, cd->voter_reg + 1, "set");
}

static void rsmc_voter_clr(struct smc_core_data *cd)
{
	rsmc_voter_update(cd, cd->voter_reg + 2, "clr");
}

static int rsmc_tcxo_power_ctrl(struct smc_core_data *cd, bool on)
{
	int ret;

	if (!cd->tcxo_type) {
		rsmc_info("regulator %s not gotten yet", "tcxo-vcc");
		return -ENODEV;
	}
	rsmc_info("power %s %d", "tcxo-vcc status: ", on);
	if (!cd->tcxo_use_count) {
		rsmc_info("power use_count is invalid");
		return -ENODEV;
	}
	switch (cd->tcxo_type) {
	case TCXO_TYPE_GPIO:
		gpio_out(cd->tcxo_gpio, on);
		return 0;
	case TCXO_TYPE_LDO:
		if (IS_ERR_OR_NULL(cd->tcxo_reg)) {
			rsmc_info("fail to get %s", "tcxo-vcc");
			return -ENODEV;
		}
		/* keep enable/disable balanced: user power-off may come while off */
		if (on == (regulator_is_enabled(cd->tcxo_reg) > 0))
			return 0;
		ret = on ? regulator_enable(cd->tcxo_reg) : regulator_disable(cd->tcxo_reg);
		rsmc_info("tcxo-power-vcc enable result: %d", ret);
		return ret;
	default:
		rsmc_info("invalid power type %d", cd->tcxo_type);
		return 0;
	}
}

static bool rsmc_tcxo_power_status_check(struct smc_core_data *cd)
{
	int v;

	if (!cd->tcxo_type) {
		rsmc_info("regulator not configured, assume OFF");
		return false;
	}
	if (!cd->tcxo_use_count) {
		rsmc_info("power use_count invalid, assume OFF");
		return false;
	}
	switch (cd->tcxo_type) {
	case TCXO_TYPE_GPIO:
		if (cd->tcxo_gpio < 0)
			return false;
		v = gpio_get_value(cd->tcxo_gpio);
		rsmc_info("GPIO %d value: %d", cd->tcxo_gpio, v);
		return v == 1;
	case TCXO_TYPE_LDO:
		if (IS_ERR_OR_NULL(cd->tcxo_reg)) {
			rsmc_info("regulator invalid, assume OFF");
			return false;
		}
		v = regulator_is_enabled(cd->tcxo_reg);
		rsmc_info("LDO regulator_is_enabled result: %d", v);
		return v > 0;
	default:
		rsmc_info("invalid power type %d", cd->tcxo_type);
		return false;
	}
}

static int chip_disable(struct smc_core_data *cd)
{
	int ret;

	if (cd->platform == 0)
		rsmc_voter_clr(cd);
	gpio_out(cd->llna_gpio, TRUTH_DEFAULT(cd->llna_truth));
	gpio_out(cd->mcu_rst_gpio, 0);
	mdelay(5);
	gpio_out(cd->soc_en_gpio, 0);
	mdelay(5);
	ret = rsmc_tcxo_power_ctrl(cd, false);
	if (cd->platform == 0) {
		ret = pinctrl_select_state(cd->spi_pinctrl, cd->spi_default);
		if (ret)
			pr_info("INFO(%s:%d) change spi state to default err\n",
				kbasename(__FILE__), __LINE__);
	}
	return ret;
}

void rsmc_user_power_off_x801(void)
{
	struct smc_core_data *cd = smc_get_core_data_x801();
	int ret;

	rsmc_info("enter");
	if (!cd) {
		rsmc_info("core data is NULL");
		return;
	}
	ret = chip_disable(cd);
	if (ret)
		rsmc_info("chip disable failed, ret=%d", ret);
	else
		rsmc_info("chip disable completed successfully");
}

/* bit0 LNA off default, bit1 MCU out of reset, bit2 SoC enabled, bit3 TCXO on */
int rsmc_check_power_status_x801(void)
{
	struct smc_core_data *cd = smc_get_core_data_x801();
	u32 status = 0;
	int v;

	rsmc_info("enter");
	if (!cd) {
		rsmc_info("core data is NULL");
		return -1;
	}
	if (cd->llna_gpio >= 0) {
		v = gpio_get_value(cd->llna_gpio);
		rsmc_info("Llna_gpio %d value %d, default_state %d", cd->llna_gpio, v,
			  TRUTH_DEFAULT(cd->llna_truth));
		if (v != TRUTH_DEFAULT(cd->llna_truth))
			status |= BIT(0);
	}
	if (cd->mcu_rst_gpio >= 0) {
		v = gpio_get_value(cd->mcu_rst_gpio);
		rsmc_info("mcu_reset_gpio %d value %d", cd->mcu_rst_gpio, v);
		if (v)
			status |= BIT(1);
	}
	if (cd->soc_en_gpio >= 0) {
		v = gpio_get_value(cd->soc_en_gpio);
		rsmc_info("soc_en_gpio %d value %d", cd->soc_en_gpio, v);
		if (v)
			status |= BIT(2);
	}
	if (rsmc_tcxo_power_status_check(cd)) {
		status |= BIT(3);
		rsmc_info("TCXO power is ON");
	} else {
		rsmc_info("TCXO power is OFF");
	}
	rsmc_info("power_status 0x%x", status);
	return status != 0;
}

static void get_ant_gpio_value(struct smc_core_data *cd)
{
	static const char * const vc_name[] = { "vc1", "vc2", "vc3", "vc4" };
	const struct { int gpio; const char *name; } g[] = {
		{ cd->tx_ant_gpio, "tx_ant" }, { cd->rx_ant_gpio, "rx_ant" },
		{ cd->llna_gpio, "Llna" }, { cd->s2lna_gpio, "S2lna" },
		{ cd->lprotect_gpio, "Lprotect" }, { cd->srx_switch_gpio, "Srx_ant_switch" },
	};
	int i;

	for (i = 0; i < 4; i++)
		if (cd->vc_ant_gpio[i] >= 0)
			rsmc_info("%s_ant_gpio %d get:%d", vc_name[i], cd->vc_ant_gpio[i],
				  gpio_get_value(cd->vc_ant_gpio[i]));
	for (i = 0; i < ARRAY_SIZE(g); i++)
		if (g[i].gpio >= 0)
			rsmc_info("%s_gpio %d get:%d", g[i].name, g[i].gpio, gpio_get_value(g[i].gpio));
}

static void set_vc_ant(struct smc_core_data *cd, int shift)
{
	int i;

	for (i = 0; i < 4; i++)
		gpio_out(cd->vc_ant_gpio[i], (cd->vc_truth[i] >> shift) & 1);
}

static void enable_default_ant(void)
{
	struct smc_core_data *cd = smc_get_core_data_x801();

	if (!cd)
		return;
	rsmc_info("");
	g_dev.ant_state = ANT_DEFAULT;
	get_ant_gpio_value(cd);
	gpio_out(cd->rx_ant_gpio, 1);
	gpio_out(cd->tx_ant_gpio, 0);
	set_vc_ant(cd, 1);
	gpio_out(cd->pa_gpio, 0);
	gpio_out(cd->llna_gpio, TRUTH_DEFAULT(cd->llna_truth));
	gpio_out(cd->lprotect_gpio, TRUTH_DEFAULT(cd->lprotect_truth));
	gpio_out(cd->s2lna_gpio, TRUTH_DEFAULT(cd->s2lna_truth));
	get_ant_gpio_value(cd);
}

static void enable_rx_ant(void)
{
	struct smc_core_data *cd = smc_get_core_data_x801();

	if (!cd)
		return;
	rsmc_info("");
	g_dev.ant_state = ANT_RX;
	get_ant_gpio_value(cd);
	set_vc_ant(cd, 2);
	gpio_out(cd->tx_ant_gpio, 1);
	gpio_out(cd->rx_ant_gpio, 0);
	gpio_out(cd->pa_gpio, 0);
	gpio_out(cd->llna_gpio, TRUTH_RX(cd->llna_truth));
	gpio_out(cd->lprotect_gpio, TRUTH_RX(cd->lprotect_truth));
	gpio_out(cd->s2lna_gpio, TRUTH_RX(cd->s2lna_truth));
	get_ant_gpio_value(cd);
}

static void enable_tx_ant(void)
{
	struct smc_core_data *cd = smc_get_core_data_x801();

	if (!cd)
		return;
	rsmc_info("");
	g_dev.ant_state = ANT_TX;
	get_ant_gpio_value(cd);
	set_vc_ant(cd, 3);
	gpio_out(cd->rx_ant_gpio, 0);
	gpio_out(cd->tx_ant_gpio, 1);
	gpio_out(cd->pa_gpio, 1);
	gpio_out(cd->llna_gpio, TRUTH_TX(cd->llna_truth));
	gpio_out(cd->s2lna_gpio, TRUTH_TX(cd->s2lna_truth));
	get_ant_gpio_value(cd);
}

static void enable_lrx_protect(void)
{
	struct smc_core_data *cd = smc_get_core_data_x801();

	if (!cd)
		return;
	rsmc_info("");
	get_ant_gpio_value(cd);
	gpio_out(cd->lprotect_gpio, TRUTH_TX(cd->lprotect_truth));
	get_ant_gpio_value(cd);
}

static void enable_tx_ant_protected(void)
{
	enable_tx_ant();
	msleep(5);
	enable_lrx_protect();
}

static void select_srx_ant(void)
{
	struct smc_core_data *cd = smc_get_core_data_x801();

	if (!cd)
		return;
	rsmc_info("");
	g_dev.ant_state = ANT_RX;
	get_ant_gpio_value(cd);
	gpio_out(cd->srx_switch_gpio, Srx_Ant_Switch_Flag);
	Srx_Ant_Switch_Flag ^= 1;
	get_ant_gpio_value(cd);
}

/* antenna switching driven by commands going to the chip */
static void req_cmd_ant_ctrl(const char *cmd)
{
	const char *p;
	int a, b;

	if ((p = strstr(cmd, "$DTX")))
		enable_tx_ant_protected();
	if ((p = strstr(cmd, "$RNA")))
		enable_default_ant();
	if ((p = strstr(cmd, "$RDA"))) {
		if (sscanf(p, "$RDA,%d", &a) < 1) {
			rsmc_info("RDA param fail");
		} else {
			rsmc_info("enable rx status: %d", a);
			if (a == 1)
				enable_rx_ant();
			else
				enable_default_ant();
		}
	}
	if ((p = strstr(cmd, "$STX")))
		enable_tx_ant_protected();
	if ((p = strstr(cmd, "$SRX"))) {
		b = 0;
		if (sscanf(p, "$SRX,%d,%d", &a, &b) < 1) {
			rsmc_info("SRX param fail");
		} else {
			rsmc_info("srx status:%d,freq:%d", a, b);
			rsmc_info("Srx_ant_switch_flag:%d", Srx_Ant_Switch_Flag);
			if (b == 2 && a == 1) {
				select_srx_ant();
				enable_rx_ant();
			} else {
				enable_default_ant();
			}
		}
	}
}

/* antenna switching driven by the chip's responses */
static void spi_recv_data_proc(const char *data, u32 len)
{
	struct {
		struct rsmc_msg hdr;
		char data[RSMC_DATA_MAX];
	} m = { .hdr = { RSMC_MSG_SOC_DATA, RSMC_MSG_MAX, 1 } };
	const char *p;
	int v;

	memcpy(m.data, data, min_t(u32, len, RSMC_DATA_MAX - 1));

	if ((p = strstr(m.data, "$DTX"))) {
		if (sscanf(p, "$DTX,%d", &v) < 1)
			rsmc_info("DTX param fail");
		else if (v != 3 && g_dev.ant_mode == 0)
			enable_rx_ant();
		else if (v != 3 && g_dev.ant_mode == 1)
			enable_default_ant();
	}
	if ((p = strstr(m.data, "$STX"))) {
		if (sscanf(p, "$STX,%d", &v) < 1)
			rsmc_info("STX param fail");
		else if (v != 3)
			enable_default_ant();
	}
	if ((p = strstr(m.data, "$AC3"))) {
		if (sscanf(p, "$AC3,%d", &v) < 1)
			rsmc_info("AC3 param fail");
		else if (v != 0)
			enable_default_ant();
	}
	if ((p = strstr(m.data, "$LOS"))) {
		if (sscanf(p, "$LOS,%d", &v) < 1)
			rsmc_info("LOS param fail");
		else if (v == 2)
			enable_default_ant();
	}
	send_msg_to_ctrl_x801(&m);
}

/*
 * Parse the chip's power-on self test. Returns 2 when a check failed (the
 * line is not forwarded), 1 on a passing self test (heartbeat starts), 0
 * otherwise.
 */
static int sta(const char *s)
{
	char soc[128] = "", fw[128] = "";
	int cpu = 0, adc = 0, rfspi = 0, bbreg = 0, agc = 0, power = 0, polar = 0, ret;
	unsigned int cs;

	if (!s || g_dev.sta_ok)
		return 0;
	s = strstr(s, "$STA");
	if (!s) {
		pr_info("INFO(%s:%d) can't find sta\n", kbasename(__FILE__), __LINE__);
		return 0;
	}
	pr_info("INFO(%s:%d) cmd is %s\n", kbasename(__FILE__), __LINE__, s);
	ret = sscanf(s, "$STA,%127[^,],%127[^,],%d,%d,%d,%d,%d,%d,%d*%x\r\n", soc, fw,
		     &cpu, &adc, &rfspi, &bbreg, &agc, &power, &polar, &cs);
	if (ret < 1) {
		rsmc_info("sscanf fail");
		pr_info("INFO(%s:%d) result %d\n", kbasename(__FILE__), __LINE__, ret);
		return 0;
	}
	rsmc_info("soc:%s,fw:%s,cpu:%d,adc:%d,rfspi:%d,bbreg:%d,agc:%d,power:%d,polar:%d",
		  soc, fw, cpu, adc, rfspi, bbreg, agc, power, polar);
	if (rfspi || bbreg || polar)
		return 2;
	rsmc_start_heartbeat_x801();
	g_dev.sta_ok = true;
	return 1;
}

static void rsmc_spi_recv_callback(struct timer_list *t)
{
	struct rsmc_msg m = { RSMC_MSG_SPI_RECV_TO, sizeof(m), 0 };

	rsmc_info("");
	rsmc_nl_dn_msg_notify_inter_nonblock(&m);
}

static void rsmc_start_spi_recv_timer(void)
{
	rsmc_info("spi_status:%d", g_dev.spi_status);
	if (g_dev.spi_recv_timer_on) {
		rsmc_info("spi_recv_timer is already running!");
		return;
	}
	g_dev.spi_status = SPI_RECEIVING;
	g_dev.spi_recv_timer_on = true;
	g_dev.spi_recv_timer.expires = jiffies + SPI_RECV_TIMEOUT;
	add_timer(&g_dev.spi_recv_timer);
	rsmc_info("end");
}

static void rsmc_stop_spi_recv_timer(void)
{
	rsmc_info("spi_status:%d", g_dev.spi_status);
	if (g_dev.spi_recv_timer_on) {
		rsmc_info("del spi recv timer");
		timer_delete_sync(&g_dev.spi_recv_timer);
		g_dev.spi_recv_timer_on = false;
	}
	if (g_dev.spi_status != SPI_IDLE) {
		g_dev.spi_status = SPI_IDLE;
		up(&g_dev.spi_sem);
	}
	rsmc_info("end");
}

void up_spi_sema(void)
{
	up(&g_dev.spi_sem);
}

/* data-ready IRQ from the chip */
void rsmc_spi_recv_proc(void)
{
	atomic_inc(&g_dev.spi_irq);
	up(&g_dev.spi_sem);
}

/*
 * One 128-byte read per chip IRQ. A frame "^<len><type><text>" is data; any
 * other content (including "^^^", the chip asking to be clocked) is acked
 * with 0xaaaa and the receive timer started.
 */
static void rsmc_spi_recv(void)
{
	static const u8 ack[2] = { 0xaa, 0xaa };
	u8 buf[0x88] = {};
	u32 len;

	if (!g_dev.chip_on) {

		atomic_dec_if_positive(&g_dev.spi_irq);
		return;
	}
	rsmc_spi_read_x801(buf, 0x80);
	rsmc_info("X801 RECV:%*phN%*phN", 64, buf, 64, buf + 64);

	if (buf[0] != '^' || (buf[1] == '^' && buf[2] == '^')) {
		rsmc_start_spi_recv_timer();
		rsmc_spi_write_x801(ack, sizeof(ack));
		rsmc_info("spi_irq:%d", atomic_dec_return(&g_dev.spi_irq));
		return;
	}

	len = min_t(u32, buf[1], 0x80);
	buf[len] = 0;
	pr_info("INFO(%s:%d) X801_DATA << %x|%d|%d|%s\n", kbasename(__FILE__), __LINE__,
		buf[0], len, buf[2], buf + 3);
	rsmc_info("spi_irq:%d", atomic_dec_return(&g_dev.spi_irq));
	rsmc_stop_spi_recv_timer();
	if (sta((char *)buf + 3) != 2)
		spi_recv_data_proc((char *)buf + 3, len);
	rsmc_update_soc_rx_jiffies();
	rsmc_info("exit");
}

static int rsmc_spi_msg_thread(void *data)
{
	struct rsmc_msg *msg;

	rsmc_info("enter");
	while (!kthread_should_stop()) {
		down(&g_dev.spi_sem);
		if (kthread_should_stop())
			break;
		rsmc_info("spi_status:%d,spi_irq:%d", g_dev.spi_status, atomic_read(&g_dev.spi_irq));
		while (atomic_read(&g_dev.spi_irq) > 0)
			rsmc_spi_recv();
		if (g_dev.spi_status == SPI_RECEIVING)
			continue;
		g_dev.spi_status = SPI_SENDING;
		while ((msg = rsmc_nl_dn_get_spi_msg())) {
			rsmc_process_cmd_x801(msg);
			kvfree(msg);
		}
		g_dev.spi_status = SPI_IDLE;
	}
	rsmc_info("exit");
	return 0;
}

static int rsmc_create_spi_task(void)
{
	struct sched_param sp = { .sched_priority = 99 };
	struct task_struct *t;

	t = kthread_run(rsmc_spi_msg_thread, NULL, "rsmc_spi_msg_thread");
	if (IS_ERR(t)) {
		rsmc_info("failed to create thread");
		return -EINVAL;
	}
	sched_setscheduler(t, SCHED_FIFO, &sp);
	g_rsmc_spi_ctx = t;
	return 0;
}

static void exit_spi_task(void)
{
	if (!g_rsmc_spi_ctx)
		return;
	up(&g_dev.spi_sem);
	rsmc_info("g_rsmc_spi_ctx sema");




	kthread_stop(g_rsmc_spi_ctx);
	g_rsmc_spi_ctx = NULL;
}

/* write @val to chip register @addr and read it back, up to 5 tries */
static bool rsmc_reg_cfg(u8 addr, u32 val)
{
	u32 v;
	int i;

	for (i = 0; i < 5; i++) {
		v = 0;
		rsmc_spi_reg_write(addr, val);
		rsmc_info("reg%02x config 0x%x", addr, val);
		mdelay(1);
		rsmc_spi_reg_read(addr, &v);
		rsmc_info("reg%02x check 0x%x,0x%x", addr, v, v >> 1);
		if (v >> 1 == val || v == val)
			return true;
	}
	return false;
}

/* bring the 26 MHz PLL up over the SPI register interface */
static void config_26m_pll(void)
{
	u32 v;
	int i;

	for (i = 0; i <= 6; i++) {
		v = 0;
		rsmc_spi_reg_read(i, &v);
		rsmc_info("addr:%d,value:0x%x,0x%x", i, v, v >> 1);
	}
	if (!rsmc_reg_cfg(0, 0x527091) ||	/* enable spi */
	    !rsmc_reg_cfg(1, 1) ||		/* pll reset */
	    !rsmc_reg_cfg(3, 0x465) ||		/* pll */
	    !rsmc_reg_cfg(4, 0x476) ||		/* clock */
	    !rsmc_reg_cfg(1, 0))		/* release pll reset */
		return;
	for (i = 0; i < 5; i++) {
		mdelay(1);
		v = 0;
		rsmc_spi_reg_read(2, &v);
		rsmc_info("reg02 value:0x%x,pll:%d,val:0x%x,pll:%d", v, (v >> 2) & 1, v >> 1,
			  (v >> 3) & 1);
		if (v & (BIT(2) | BIT(3)))
			break;
	}
}

static int chip_power_hardware_on(struct smc_core_data *cd)
{
	int ret;

	if (cd->platform == 0)
		rsmc_voter_set(cd);
	ret = rsmc_tcxo_power_ctrl(cd, true);
	if (ret)
		return ret;
	mdelay(cd->tcxo_delay_ms);
	if (cd->soc_en_gpio >= 0) {
		pr_info("INFO(%s:%d) Enter enable gpio\n", kbasename(__FILE__), __LINE__);
		gpio_set_value(cd->soc_en_gpio, 1);
	}
	if (cd->platform == 0) {
		ret = pinctrl_select_state(cd->spi_pinctrl, cd->spi_active);
		if (ret) {
			pr_info("INFO(%s:%d) change spi state to active err\n",
				kbasename(__FILE__), __LINE__);
			return ret;
		}
	}
	mdelay(5);
	gpio_out(cd->llna_gpio, !TRUTH_DEFAULT(cd->llna_truth));
	rsmc_spi_set_min_speed();
	config_26m_pll();
	rsmc_spi_set_max_speed();
	gpio_out(cd->mcu_rst_gpio, 1);
	mdelay(5);
	return 0;
}

static void chip_power_on(bool on)
{
	struct smc_core_data *cd = smc_get_core_data_x801();
	int ret;

	if (!cd)
		return;
	rsmc_info("status %d", on);
	ret = on ? chip_power_hardware_on(cd) : chip_disable(cd);
	if (ret) {
		rsmc_info("chip_power_hardware_ctrl error, ret %d", ret);
		return;
	}
	if (cd->soc_en_gpio >= 0)
		rsmc_info("soc_en_gpio value %d", gpio_get_value(cd->soc_en_gpio));
	if (cd->pa_gpio >= 0)
		rsmc_info("pa_pwr_gpio value %d", gpio_get_value(cd->pa_gpio));
	if (cd->mcu_rst_gpio >= 0)
		rsmc_info("mcu_reset_gpio value %d", gpio_get_value(cd->mcu_rst_gpio));
}

static u8 spi_xfer_byte(u8 out)
{
	u8 in = 0;

	if (out)
		rsmc_spi_write_x801(&out, 1);
	rsmc_spi_read_x801(&in, 1);
	return in;
}

static int fw_device_start_handshake(void)
{
	u8 c;
	int i;

	for (i = 0; i < 5; i++) {
		c = spi_xfer_byte(0);
		rsmc_info("X801:dload << %c", c);
		if (c == '$')
			break;
		mdelay(10);
	}
	if (i == 5)
		return DL_HANDSHAKE_TIMEOUT;

	rsmc_info("X801:dload >> 0xaa");
	c = spi_xfer_byte(0xaa);
	rsmc_info("X801:dload << 0x%x", c);
	if (c == 'U') {
		rsmc_info("X801:dload >> 0x55");
		c = spi_xfer_byte(0x55);
		rsmc_info("X801:dload << 0x%x", c);
		if (c == 0xaa) {
			rsmc_info("X801:dload handshake succ");
			return DL_OK;
		}
	}
	rsmc_info("X801:dload handshake fail");
	return DL_HANDSHAKE_FAIL;
}

static void rsmc_wait_sta_timeout(struct timer_list *t)
{
	struct rsmc_msg m = { RSMC_MSG_WAIT_STA_TO, sizeof(m), 0 };

	rsmc_info("");
	rsmc_nl_dn_msg_notify_inter_nonblock(&m);
}

static bool rsmc_firmware_download_proc(void)
{
	u32 len = g_rsmc_fw_ctx.file_len, nblk = DIV_ROUND_UP(len, FW_BLOCK);
	u32 i, j, off = 0, n;
	u8 blk[FW_BLOCK + 2], cs, rsp;
	int err;

	rsmc_info("rsmc fw start, file_len:%d", len);
	err = fw_device_start_handshake();
	if (err) {
		g_dev.dl_err = err;
		rsmc_info("fw_device_start_handshake fail");
		return false;
	}
	if (!g_rsmc_fw_ctx.buf) {
		rsmc_info("fw_buffer is null");
		return false;
	}
	for (i = 1; i <= nblk; i++) {
		n = i == nblk ? len - off : FW_BLOCK;
		blk[0] = i == nblk ? '*' : '$';
		blk[1] = n + 1;
		cs = blk[0] ^ blk[1];
		for (j = 0; j < n; j++) {
			blk[2 + j] = g_rsmc_fw_ctx.buf[off + j];
			cs ^= blk[2 + j];
		}
		rsmc_spi_write_x801(blk, n + 2);
		rsmc_spi_read_x801(&rsp, 1);
		if (rsp != cs) {
			rsmc_info("X801:dload id:%d/%d,crc:%d/%d", i, nblk, rsp, cs);
			g_dev.dl_err = DL_CRC_FAIL;
			return false;
		}
		off += n;
	}
	rsmc_info("X801:dload >> 0x55");
	rsp = 0x55;
	rsmc_spi_write_x801(&rsp, 1);
	return true;
}

static bool rsmc_firmware_download(void)
{
	int tries;

	rsmc_info("");
	for (tries = 0; tries < 5; tries++) {
		chip_power_on(true);
		if (rsmc_firmware_download_proc()) {
			rsmc_info("firmware download success");
			g_dev.chip_on = true;
			g_dev.spi_status = SPI_IDLE;
			rsmc_spi_irq_ctl_x801(true);
			rsmc_info("rsmc_start_wait_sta_timer");
			mod_timer(&g_dev.wait_sta_timer, jiffies + WAIT_STA_TIMEOUT);
			return true;
		}
		rsmc_info("firmware download failure");
		chip_power_on(false);
		g_dev.chip_on = false;
	}
	return false;
}

static void rsmc_send_init_rsp(u32 result, u32 enable, u32 err)
{
	struct rsmc_init_rsp rsp = {
		.hdr = { RSMC_MSG_INIT_RSP, sizeof(rsp), 1 },
		.result = result, .enable = enable, .err = err,
	};

	send_msg_to_ctrl_x801(&rsp);
}

static void rsmc_disable(bool notify)
{
	if (!g_dev.chip_on) {
		rsmc_info("soc already off");
	} else {
		rsmc_info("enter");
		rsmc_spi_irq_ctl_x801(false);
		enable_default_ant();
		g_dev.ant_mode = 1;
		chip_power_on(false);
		g_dev.chip_on = false;
		rsmc_clear_dn_inter_msg_list();
		rsmc_clear_dn_spi_msg_list();
		rsmc_info("clear msg list done");
		rsmc_stop_heartbeat_x801();
		rsmc_info("rsmc_stop_heartbeat_x801");
		exit_spi_task();
		rsmc_info("exit_spi_task");
	}
	if (notify)
		rsmc_send_init_rsp(1, 0, 0);
	rsmc_info("exit");
}

/* layout of an RSMC_MSG_INIT message */
struct rsmc_init_msg {
	struct rsmc_msg hdr;
	u32 enable;
	u32 file_len;
	u32 block_len;
	u32 block_idx;
	u8 data[];
};

static bool recv_fw_data_buffer(const struct rsmc_init_msg *m)
{
	u32 off;

	g_rsmc_fw_ctx.file_len = m->file_len;
	if (!m->file_len || !m->block_len) {
		rsmc_info("data err file_len:%d,block_idx:%d,block_len:%d", m->file_len,
			  m->block_idx, m->block_len);
		goto fail;
	}
	if (m->block_idx == 0) {
		fw_buffer_free();
		g_rsmc_fw_ctx.buf = kvzalloc(m->file_len, GFP_KERNEL);
		if (!g_rsmc_fw_ctx.buf) {
			rsmc_info("fw_buffer request memory fail");
			goto fail;
		}
		g_rsmc_fw_ctx.block_len = m->block_len;
		g_rsmc_fw_ctx.block_num = DIV_ROUND_UP(m->file_len, m->block_len);
	}
	if (!g_rsmc_fw_ctx.buf) {
		rsmc_info("fw_buffer is NULL");
		goto fail;
	}

	off = g_rsmc_fw_ctx.block_len * m->block_idx;
	if (m->file_len != g_rsmc_fw_ctx.file_len || m->block_idx >= g_rsmc_fw_ctx.block_num ||
	    m->block_len > g_rsmc_fw_ctx.file_len - off ||
	    m->hdr.len < sizeof(*m) || m->block_len > m->hdr.len - sizeof(*m))
		goto fail;
	memcpy(g_rsmc_fw_ctx.buf + off, m->data, m->block_len);
	rsmc_info("sum:%d,file_len:%d,every_block_len:%d,block_len:%d,block_idx:%d",
		  g_rsmc_fw_ctx.block_num, g_rsmc_fw_ctx.file_len, g_rsmc_fw_ctx.block_len,
		  m->block_len, m->block_idx);
	return true;
fail:
	fw_buffer_free();
	return false;
}

static void rsmc_set_init_x801(const struct rsmc_init_msg *m)
{
	u32 result = 0, err = 0xff;

	mutex_lock(&g_dev.access_mutex);
	if (m->enable != 1) {
		rsmc_info("disable");
		rsmc_disable(m->hdr.type != RSMC_MSG_HB_LOST);
		goto out;
	}

	rsmc_info("enable");
	g_dev.dl_err = DL_OK;
	if (g_dev.chip_on)
		rsmc_disable(false);
	if (g_rsmc_spi_ctx || !rsmc_create_spi_task()) {
		result = recv_fw_data_buffer(m);
		if (m->block_idx == g_rsmc_fw_ctx.block_num - 1) {
			enable_default_ant();
			result = 1;
			g_dev.sta_ok = false;
			g_dev.ant_mode = 1;
			g_dev.sta_retry = 3;
			if (!rsmc_firmware_download()) {
				fw_buffer_free();
				result = 0;
			}
		}
		err = g_dev.dl_err;
	}
	rsmc_send_init_rsp(result, 1, err);
out:
	mutex_unlock(&g_dev.access_mutex);
}

/* the chip never sent a passing $STA: retry the download, then give up */
static void rsmc_stop_wait_sta_timer(void)
{
	rsmc_info("");
	timer_delete_sync(&g_dev.wait_sta_timer);
	if (g_dev.sta_ok) {
		fw_buffer_free();
		return;
	}
	rsmc_info("retry remain %d times", g_dev.sta_retry);
	if (!g_dev.sta_retry) {
		fw_buffer_free();
		g_dev.chip_on = true;
		rsmc_disable(false);
		rsmc_send_init_rsp(0, 1, DL_STA_FAIL);
		return;
	}
	g_dev.sta_retry--;
	rsmc_spi_irq_ctl_x801(false);
	atomic_inc(&g_dev.spi_irq);
	rsmc_spi_recv();
	chip_power_on(false);
	g_dev.chip_on = false;
	if (rsmc_firmware_download())
		return;
	fw_buffer_free();
	rsmc_send_init_rsp(0, 1, g_dev.dl_err);
}

static void rsmc_device_msg_proc(void *data)
{
	struct rsmc_msg *msg = data;
	char *s;
	size_t n;

	if (!msg)
		return;
	rsmc_info("msg_type:%d", msg->type);
	switch (msg->type) {
	case RSMC_MSG_INIT:
	case RSMC_MSG_HB_LOST:
		rsmc_set_init_x801(data);
		return;
	case RSMC_MSG_DATA:
	case RSMC_MSG_ANT_DATA:
		s = (char *)(msg + 1);
		if (msg->type == RSMC_MSG_ANT_DATA) {
			g_dev.ant_mode = *(u32 *)s;
			s += sizeof(u32);
		}
		req_cmd_ant_ctrl(s);
		pr_info("INFO(%s:%d) X801_DATA >> %s\n", kbasename(__FILE__), __LINE__, s);
		n = strnlen(s, RSMC_DATA_MAX);
		if (n == RSMC_DATA_MAX)
			return;
		rsmc_spi_write_x801(s, n);
		rsmc_update_soc_tx_jiffies();
		return;
	case RSMC_MSG_HB:
		if (g_dev.chip_on)
			rsmc_start_heartbeat_x801();
		return;
	case RSMC_MSG_SPI_RECV_TO:
		rsmc_stop_spi_recv_timer();
		return;
	case RSMC_MSG_WAIT_STA_TO:
		rsmc_stop_wait_sta_timer();
		return;
	}
}

rsmc_msg_fn rsmc_device_reg_x801(rsmc_msg_fn up_notify)
{
	struct smc_core_data *cd;
	int count = 0, ret;

	rsmc_info("enter");
	rsmc_spi_init_x801();
	/* wait up to 100 s for the SPI device to probe */
	while (!(cd = smc_get_core_data_x801()) && count < 100) {
		msleep(1000);
		count++;
	}
	rsmc_info("count=%d, cd=%p", count, cd);
	ret = rsmc_register_dev_x801();
	if (ret) {
		rsmc_info("register fail");
		rsmc_info("rsmc_driver_init fail, ret=%d", ret);
	}
	g_dev.chip_on = false;
	g_dev.up_notify = up_notify;
	rsmc_info("exit");
	mutex_init(&g_dev.access_mutex);
	sema_init(&g_dev.spi_sem, 0);
	atomic_set(&g_dev.spi_irq, 0);
	timer_setup(&g_dev.wait_sta_timer, rsmc_wait_sta_timeout, 0);
	timer_setup(&g_dev.spi_recv_timer, rsmc_spi_recv_callback, 0);
	return rsmc_device_msg_proc;
}

void rsmc_device_unreg_x801(void)
{
	if (!g_dev.up_notify)	/* main thread never got this far */
		return;
	exit_spi_task();
	timer_delete_sync(&g_dev.wait_sta_timer);
	timer_delete_sync(&g_dev.spi_recv_timer);
	rsmc_unregister_dev_x801();
	rsmc_spi_exit_x801();
	fw_buffer_free();
	rsmc_info("called");
}
