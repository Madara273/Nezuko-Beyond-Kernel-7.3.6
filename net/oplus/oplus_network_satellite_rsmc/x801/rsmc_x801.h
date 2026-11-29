/* SPDX-License-Identifier: GPL-2.0 */
/*
 * Internal interface of oplus_network_satellite_rsmc's X801 driver:
 * start (rsmc_start_x801.c), netlink message loop (rsmc_msg_loop_x801.c),
 * device control (rsmc_device_x801.c) and SPI transport (rsmc_spi_x801.c).
 */
#ifndef _RSMC_X801_H
#define _RSMC_X801_H

#include <linux/types.h>
#include <linux/mutex.h>
#include <linux/kernel.h>

struct spi_device;
struct device_node;
struct pinctrl;
struct pinctrl_state;
struct regulator;
struct regmap;

#define rsmc_info(fmt, ...) \
	pr_info("INFO(%s:%d) %s: " fmt "\n", kbasename(__FILE__), __LINE__, __func__, ##__VA_ARGS__)

/*
 * Every message (netlink <-> kernel <-> chip) starts with this header; len
 * counts the header. module 0 = addressed to the kernel, 1 = to userspace.
 */
struct rsmc_msg {
	u16 type;
	u16 len;
	u32 module;
};

#define RSMC_DATA_MAX		400
#define RSMC_MSG_MAX		(sizeof(struct rsmc_msg) + RSMC_DATA_MAX)	/* 0x198 */

enum {
	RSMC_MSG_INIT		= 0,	/* u32 enable + firmware block, see rsmc_set_init_x801 */
	RSMC_MSG_DATA		= 1,	/* NMEA-style command string for the chip */
	RSMC_MSG_ANT_DATA	= 2,	/* u32 antenna mode + command string */
	RSMC_MSG_INIT_RSP	= 1000,
	RSMC_MSG_SOC_DATA	= 1001,	/* string received from the chip */
	RSMC_MSG_SOC_ERR	= 1002,
	RSMC_MSG_HB_LOST	= 2000,	/* userspace heartbeat lost: power off */
	RSMC_MSG_HB		= 2001,
	RSMC_MSG_SPI_RECV_TO	= 2003,
	RSMC_MSG_WAIT_STA_TO	= 2004,
};

/* reply to RSMC_MSG_INIT (and to a power-off), module 1 */
struct rsmc_init_rsp {
	struct rsmc_msg hdr;
	u32 result;
	u32 enable;
	u32 err;
};

typedef void (*rsmc_msg_fn)(void *msg);

/* SPI-side state, one per probed "cetc,rsmc" device */
struct smc_core_data {
	u8 tx_buf[0x200];
	u8 reg_tx[4];
	u8 reg_rx[4];
	u8 rx_buf[0x81];
	u8 platform;			/* 0 = MediaTek (voter, SPI pinctrl), 1 = QCOM */
	struct spi_device *spi;
	struct device_node *np;
	u32 spi_max_speed;
	u16 spi_mode;
	u8 spi_bits;
	u8 spi_bus_id;
	struct mutex spi_mutex;
	int registered;
	int irq;
	int soc_en_gpio;
	int mcu_rst_gpio;
	int tx_ant_gpio;
	int rx_ant_gpio;
	int pa_gpio;
	int irq_gpio;
	int vc_ant_gpio[4];
	u32 vc_truth[4];
	int llna_gpio;
	int s2lna_gpio;
	int lprotect_gpio;
	int srx_switch_gpio;
	u32 llna_truth;
	u32 s2lna_truth;
	u32 lprotect_truth;
	u32 srx_switch_truth;
	int tcxo_use_count;
	u32 tcxo_type;			/* 0 none, 1 GPIO, 2 LDO */
	int tcxo_gpio;
	u32 tcxo_uv;
	u32 tcxo_delay_ms;
	struct regulator *tcxo_reg;
	struct pinctrl *spi_pinctrl;
	struct pinctrl_state *spi_default;
	struct pinctrl_state *spi_active;
	struct pinctrl *irq_pinctrl;
	struct pinctrl_state *irq_active;
	struct regmap *voter_regmap;
	u32 voter_reg;
	u32 voter_mask;
	u32 voter_version;
};

#define TCXO_TYPE_GPIO	1
#define TCXO_TYPE_LDO	2

/* truth-table bits: default / rx / tx state of an antenna GPIO */
#define TRUTH_DEFAULT(t)	(((t) >> 1) & 1)
#define TRUTH_RX(t)		(((t) >> 2) & 1)
#define TRUTH_TX(t)		(((t) >> 3) & 1)

/* rsmc_start_x801.c */
int rsmc_start_x801(void);
void rsmc_stop_x801(void);

/* rsmc_msg_loop_x801.c */
int rsmc_init_x801(void);
void rsmc_exit_x801(void);
void rsmc_nl_dn_msg_notify_inter_nonblock(const void *msg);
void rsmc_clear_dn_inter_msg_list(void);
void rsmc_clear_dn_spi_msg_list(void);
void *rsmc_nl_dn_get_spi_msg(void);
void rsmc_process_cmd_x801(struct rsmc_msg *msg);
void rsmc_start_heartbeat_x801(void);
void rsmc_stop_heartbeat_x801(void);
void rsmc_update_soc_rx_jiffies(void);
void rsmc_update_soc_tx_jiffies(void);

/* rsmc_device_x801.c */
rsmc_msg_fn rsmc_device_reg_x801(rsmc_msg_fn up_notify);
void rsmc_device_unreg_x801(void);
void send_msg_to_ctrl_x801(void *msg);
int rsmc_check_power_status_x801(void);
void rsmc_user_power_off_x801(void);
int get_spi_status(void);
void up_spi_sema(void);
void rsmc_spi_recv_proc(void);

/* rsmc_spi_x801.c */
int rsmc_spi_init_x801(void);
void rsmc_spi_exit_x801(void);
struct smc_core_data *smc_get_core_data_x801(void);
int rsmc_register_dev_x801(void);
void rsmc_unregister_dev_x801(void);
int rsmc_spi_read_x801(void *buf, u32 len);
int rsmc_spi_write_x801(const void *buf, u32 len);
int rsmc_spi_reg_read(u8 addr, u32 *val);
int rsmc_spi_reg_write(u8 addr, u32 val);
int rsmc_spi_set_min_speed(void);
int rsmc_spi_set_max_speed(void);
void rsmc_spi_irq_ctl_x801(bool enable);
void rsmc_tcxo_power_free(struct smc_core_data *cd);

#endif /* _RSMC_X801_H */
