// SPDX-License-Identifier: GPL-2.0

#include <linux/module.h>
#include <linux/kernel.h>
#include <linux/i2c.h>
#include <linux/of.h>
#include <linux/delay.h>
#include <linux/device.h>

#define LOG_TAG			"satellite_hl7603"

/* register map (decoded from the probe/config sequence) */
#define HL7603_CHIP_ID		0x00	/* ro: 0xb3 or 0xc0 */
#define HL7603_CONFIG1		0x01
#define HL7603_VOUT_VSEL	0x02
#define HL7603_ILIMSET1		0x03
#define HL7603_ILIMSET2		0x04

#define HL7603_CONFIG1_INIT	0x68
#define HL7603_ILIMSET1_INIT	0x08
#define HL7603_ILIMSET2_INIT	0x02
#define HL7603_CONFIG1_RESET	BIT(7)	/* mask 0x80, shift 7: soft reset */

struct hl7603_chip {
	u32 chip_id;
	u32 vout_voltage;
	struct i2c_client *client;
	struct device *dev;
};

static int hl7603_write_byte(struct hl7603_chip *chip, u8 reg, u8 val)
{
	int ret;

	if (!chip) {
		pr_info("[line:%d][module:%s][%s] hl7603_write_byte\n", 109, LOG_TAG, "hl7603_write_byte");
		return -1;
	}
	ret = i2c_smbus_write_byte_data(chip->client, reg, val);
	if (ret)
		pr_info("[line:%d][module:%s][%s] hl7603_write_byte fail, ret=%d\n",
			176, LOG_TAG, "hl7603_write_byte", ret);
	return ret;
}

static int hl7603_read_byte(struct hl7603_chip *chip, u8 reg, u8 *val)
{
	int ret;

	if (!chip) {
		pr_info("[line:%d][module:%s][%s] hl7603_read_byte\n", 123, LOG_TAG, "hl7603_read_byte");
		return -1;
	}
	ret = i2c_smbus_read_byte_data(chip->client, reg);
	if (ret < 0)
		return 0;
	*val = (u8)ret;
	return ret;
}

/* read reg, return the (mask<<shift) field shifted down */
static __maybe_unused int hl7603_read_interface(struct hl7603_chip *chip, u8 reg, u8 *val,
				 u8 mask, u8 shift)
{
	int raw = 0, ret = -1;

	if (chip) {
		raw = i2c_smbus_read_byte_data(chip->client, reg);
		if (raw < 0)
			raw = 0;
		ret = raw;
	}
	pr_info("[line:%d][module:%s][%s] [hl7603_read_interface] Reg[%x]=0x%x\n",
		151, LOG_TAG, "hl7603_read_interface", reg, raw & 0xff);
	*val = (u8)(((raw & 0xff) & (mask << shift)) >> shift);
	pr_info("[line:%d][module:%s][%s] [hl7603_read_interface] val=0x%x\n",
		154, LOG_TAG, "hl7603_read_interface", *val);
	return ret;
}

/* read-modify-write the (mask<<shift) field of reg to val */
static int hl7603_config_interface(struct hl7603_chip *chip, u8 reg, u8 val,
				   u8 mask, u8 shift)
{
	int raw = 0, ret;

	if (chip) {
		raw = i2c_smbus_read_byte_data(chip->client, reg);
		if (raw < 0)
			raw = 0;
	}
	pr_info("[line:%d][module:%s][%s] hl7603_config_interface read, hl7603_reg=%d\n",
		170, LOG_TAG, "hl7603_config_interface", raw & 0xff);
	raw = (raw & ~(mask << shift)) | (val << shift);
	pr_info("[line:%d][module:%s][%s] after changhe hl7603_reg=%d\n",
		173, LOG_TAG, "hl7603_config_interface", raw & 0xff);

	if (!chip) {
		pr_info("[line:%d][module:%s][%s] hl7603_write_byte\n", 109, LOG_TAG, "hl7603_write_byte");
		return 0;
	}
	ret = i2c_smbus_write_byte_data(chip->client, reg, raw);
	if (ret)
		pr_info("[line:%d][module:%s][%s] hl7603_write_byte fail, ret=%d\n",
			176, LOG_TAG, "hl7603_config_interface", ret);
	return ret;
}

static u8 hl7603_get_reg_value(struct hl7603_chip *chip, u8 reg)
{
	int raw = 0;

	if (chip) {
		raw = i2c_smbus_read_byte_data(chip->client, reg);
		if (raw < 0)
			raw = 0;
	}
	pr_info("[line:%d][module:%s][%s] [hl7603_read_interface] Reg[%x]=0x%x\n",
		151, LOG_TAG, "hl7603_read_interface", reg, raw & 0xff);
	return (u8)(raw & 0xff);
}

static void hl7603_parse_dts(struct hl7603_chip *chip)
{
	struct device_node *np = chip->dev->of_node;

	if (!np) {
		pr_info("[line:%d][module:%s][%s] hl7603_parse_dts np null\n",
			270, LOG_TAG, "hl7603_parse_dts");
		return;
	}
	if (of_property_read_u32(np, "oplus,hl7603_vout_voltage",
				 &chip->vout_voltage) < 0)
		pr_info("[line:%d][module:%s][%s] of_property_read_u32 hl7603_vout_voltage fail\n",
			276, LOG_TAG, "hl7603_parse_dts");
}

static void hl7603_reg_reset(struct hl7603_chip *chip)
{
	u8 v;

	if (hl7603_config_interface(chip, HL7603_CONFIG1, 1, 0x80, 7))
		pr_info("[line:%d][module:%s][%s] hl7603_config_interface fail\n",
			231, LOG_TAG, "hl7603_reg_reset");
	pr_info("[line:%d][module:%s][%s] config sleep timer\n",
		233, LOG_TAG, "hl7603_reg_reset");
	msleep(10);
	if (hl7603_read_byte(chip, HL7603_CONFIG1, &v) >= 0)
		pr_info("[line:%d][module:%s][%s] hl7603_reg_reset hl7603_read_byte=%d\n",
			239, LOG_TAG, "hl7603_reg_reset", v);
}

static int hl7603_driver_probe(struct i2c_client *client)
{
	struct hl7603_chip *chip;
	int ret = 0, id;
	u8 v;

	if (!client || !client->dev.of_node)
		return -ENODEV;

	chip = devm_kzalloc(&client->dev, sizeof(*chip), GFP_KERNEL);
	if (!chip)
		return -ENOMEM;
	chip->client = client;
	chip->dev = &client->dev;

	id = i2c_smbus_read_byte_data(client, HL7603_CHIP_ID);
	if (id < 1)
		goto err;
	if ((id & 0xff) != 0xb3 && (id & 0xff) != 0xc0) {
		pr_info("[line:%d][module:%s][%s] do not support hl7603x_chip_id_val\n",
			306, LOG_TAG, "hl7603_driver_probe");
		goto err;
	}
	chip->chip_id = id & 0xff;

	hl7603_parse_dts(chip);

	pr_info("[line:%d][module:%s][%s] enter hl7603_reg_config\n",
		248, LOG_TAG, "hl7603_reg_config");
	ret = hl7603_write_byte(chip, HL7603_ILIMSET2, HL7603_ILIMSET2_INIT);
	if (ret)
		pr_info("[line:%d][module:%s][%s] hl7603_write_byte HL7603_ILIMSET2 fail, ret=%d\n",
			251, LOG_TAG, "hl7603_reg_config", ret);
	ret = hl7603_write_byte(chip, HL7603_ILIMSET1, HL7603_ILIMSET1_INIT);
	if (ret)
		pr_info("[line:%d][module:%s][%s] hl7603_write_byte HL7603_ILIMSET1 fail, ret=%d\n",
			256, LOG_TAG, "hl7603_reg_config", ret);
	ret = hl7603_write_byte(chip, HL7603_CONFIG1, HL7603_CONFIG1_INIT);
	if (ret)
		pr_info("[line:%d][module:%s][%s] hl7603_write_byte HL7603_CONFIG1 fail, ret=%d\n",
			261, LOG_TAG, "hl7603_reg_config", ret);

	pr_info("[line:%d][module:%s][%s] hl7603_reg_init vout=%d\n",
		200, LOG_TAG, "hl7603_reg_init", chip->vout_voltage);
	ret = hl7603_write_byte(chip, HL7603_VOUT_VSEL, chip->vout_voltage);
	if (ret)
		pr_info("[line:%d][module:%s][%s] hl7603_write_byte HL7603_VOUT_VSEL fail, ret=%d\n",
			204, LOG_TAG, "hl7603_reg_init", ret);

	v = hl7603_get_reg_value(chip, HL7603_CONFIG1);
	pr_info("[line:%d][module:%s][%s] hl7603_read_byte HL7603_CONFIG1, hl7603_mode=%d\n",
		211, LOG_TAG, "hl7603_reg_init", v);
	v = hl7603_get_reg_value(chip, HL7603_VOUT_VSEL);
	pr_info("[line:%d][module:%s][%s] hl7603_read_byte HL7603_VOUT_VSEL, hl7603_voltage=%d\n",
		218, LOG_TAG, "hl7603_reg_init", v);

	i2c_set_clientdata(client, chip);
	return 0;
err:
	return ret < 0 ? ret : -EINVAL;
}

static void hl7603_remove(struct i2c_client *client)
{
	struct hl7603_chip *chip = i2c_get_clientdata(client);

	if (chip)
		hl7603_reg_reset(chip);
}

static void hl7603_shutdown(struct i2c_client *client)
{
	struct hl7603_chip *chip = i2c_get_clientdata(client);

	if (chip)
		hl7603_reg_reset(chip);
}

static const struct of_device_id hl7603_match_table[] = {
	{ .compatible = "oplus,satellite_hl7603" },
	{},
};
MODULE_DEVICE_TABLE(of, hl7603_match_table);

static const struct i2c_device_id hl7603_id[] = {
	{ "satellite_hl7603", 0 },
	{},
};
MODULE_DEVICE_TABLE(i2c, hl7603_id);

static struct i2c_driver hl7603_driver = {
	.driver = {
		.name		= "satellite_hl7603",
		.of_match_table	= hl7603_match_table,
	},
	.probe		= hl7603_driver_probe,
	.remove		= hl7603_remove,
	.shutdown	= hl7603_shutdown,
	.id_table	= hl7603_id,
};

static int __init satellite_hl7603_init(void)
{
	return i2c_add_driver(&hl7603_driver);
}

static void __exit satellite_hl7603_exit(void)
{
	i2c_del_driver(&hl7603_driver);
	pr_info("[line:%d][module:%s][%s] satellite_hl7603_exit\n",
		377, LOG_TAG, "satellite_hl7603_exit");
}

module_init(satellite_hl7603_init);
module_exit(satellite_hl7603_exit);
/* Preserve the legacy modalias emitted by the stock module. */
MODULE_ALIAS("i2c:atellite_hl7603");
MODULE_LICENSE("GPL v2");
MODULE_DESCRIPTION("hl7603x module driver");
MODULE_AUTHOR("zengjunyong, oppo.");
