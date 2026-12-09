// SPDX-License-Identifier: GPL-2.0-only
/*
 * sht45-hwmon.c - hwmon driver for the Sensirion SHT45 humidity and
 * temperature sensor.
 *
 * Sampling is on demand: a read of the hwmon attributes triggers a
 * measurement when the cached value is older than update_interval. Unlike the
 * in-tree sht4x driver the interval may be lowered to 20 ms, and the
 * repeatability used for the measurement can be selected at runtime.
 *
 * Command bytes, delays and the conversion formulas follow the Sensirion
 * SHT4x datasheet.
 */

#include <linux/crc8.h>
#include <linux/delay.h>
#include <linux/hwmon.h>
#include <linux/i2c.h>
#include <linux/jiffies.h>
#include <linux/limits.h>
#include <linux/minmax.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/slab.h>

#define SHT45_CMD_MEASURE_HIGH		0xfd
#define SHT45_CMD_MEASURE_MEDIUM	0xf6
#define SHT45_CMD_MEASURE_LOW		0xe0
#define SHT45_CMD_READ_SERIAL		0x89
#define SHT45_CMD_SOFT_RESET		0x94

/*
 * Heater measurements are a single command that both heats and measures, and
 * are not exposed yet. The commands are 0x39 (high, 1 s), 0x32 (high, 0.1 s),
 * 0x2f (medium, 1 s), 0x24 (medium, 0.1 s), 0x1e (low, 1 s) and 0x15
 * (low, 0.1 s); the first two take 1100 ms and the rest 110 ms.
 */

#define SHT45_CRC8_POLYNOMIAL		0x31
#define SHT45_RESPONSE_LEN		6

#define SHT45_DELAY_HIGH_US		8300
#define SHT45_DELAY_MEDIUM_US		4500
#define SHT45_DELAY_LOW_US		2500
#define SHT45_DELAY_SLACK_US		2000

#define SHT45_INTERVAL_DEFAULT_MS	1000
#define SHT45_INTERVAL_MIN_MS		20

struct sht45_mode {
	const char *name;
	u8 cmd;
	unsigned int delay_us;
};

static const struct sht45_mode sht45_modes[] = {
	{ "high",   SHT45_CMD_MEASURE_HIGH,   SHT45_DELAY_HIGH_US },
	{ "medium", SHT45_CMD_MEASURE_MEDIUM, SHT45_DELAY_MEDIUM_US },
	{ "low",    SHT45_CMD_MEASURE_LOW,    SHT45_DELAY_LOW_US },
};

struct sht45_data {
	struct i2c_client *client;
	struct mutex lock;
	bool valid;
	unsigned long last_update;
	unsigned int interval_ms;
	const struct sht45_mode *mode;
	s32 temperature;
	s32 humidity;
};

DECLARE_CRC8_TABLE(sht45_crc8_table);

static int sht45_measure(struct sht45_data *data)
{
	struct i2c_client *client = data->client;
	u8 raw[SHT45_RESPONSE_LEN];
	u8 cmd = data->mode->cmd;
	u16 t_ticks;
	u16 rh_ticks;
	int ret;

	mutex_lock(&data->lock);

	if (data->valid &&
	    time_before(jiffies, data->last_update + msecs_to_jiffies(data->interval_ms))) {
		mutex_unlock(&data->lock);
		return 0;
	}

	ret = i2c_master_send(client, &cmd, 1);
	if (ret != 1) {
		ret = ret < 0 ? ret : -EIO;
		goto out;
	}

	usleep_range(data->mode->delay_us,
		     data->mode->delay_us + SHT45_DELAY_SLACK_US);

	ret = i2c_master_recv(client, raw, sizeof(raw));
	if (ret != sizeof(raw)) {
		ret = ret < 0 ? ret : -ENODATA;
		goto out;
	}

	if (crc8(sht45_crc8_table, raw, 2, CRC8_INIT_VALUE) != raw[2] ||
	    crc8(sht45_crc8_table, &raw[3], 2, CRC8_INIT_VALUE) != raw[5]) {
		dev_err(&client->dev, "data integrity check failed\n");
		ret = -EIO;
		goto out;
	}

	t_ticks = (u16)(raw[0] << 8) | raw[1];
	rh_ticks = (u16)(raw[3] << 8) | raw[4];

	data->temperature = ((21875 * (s32)t_ticks) >> 13) - 45000;
	data->humidity = ((15625 * (s32)rh_ticks) >> 13) - 6000;
	data->last_update = jiffies;
	data->valid = true;
	ret = 0;

out:
	mutex_unlock(&data->lock);

	return ret;
}

static umode_t sht45_is_visible(const void *drvdata, enum hwmon_sensor_types type,
				u32 attr, int channel)
{
	switch (type) {
	case hwmon_temp:
	case hwmon_humidity:
		return 0444;
	case hwmon_chip:
		return 0644;
	default:
		return 0;
	}
}

static int sht45_hwmon_read(struct device *dev, enum hwmon_sensor_types type,
			    u32 attr, int channel, long *val)
{
	struct sht45_data *data = dev_get_drvdata(dev);
	int ret;

	switch (type) {
	case hwmon_temp:
		ret = sht45_measure(data);
		if (!ret)
			*val = data->temperature;
		return ret;
	case hwmon_humidity:
		ret = sht45_measure(data);
		if (!ret)
			*val = data->humidity;
		return ret;
	case hwmon_chip:
		*val = data->interval_ms;
		return 0;
	default:
		return -EOPNOTSUPP;
	}
}

static int sht45_hwmon_write(struct device *dev, enum hwmon_sensor_types type,
			     u32 attr, int channel, long val)
{
	struct sht45_data *data = dev_get_drvdata(dev);

	if (type != hwmon_chip)
		return -EOPNOTSUPP;

	data->interval_ms = clamp_val(val, SHT45_INTERVAL_MIN_MS, INT_MAX);

	return 0;
}

static const struct hwmon_channel_info * const sht45_info[] = {
	HWMON_CHANNEL_INFO(chip, HWMON_C_UPDATE_INTERVAL),
	HWMON_CHANNEL_INFO(temp, HWMON_T_INPUT),
	HWMON_CHANNEL_INFO(humidity, HWMON_H_INPUT),
	NULL
};

static const struct hwmon_ops sht45_hwmon_ops = {
	.is_visible = sht45_is_visible,
	.read = sht45_hwmon_read,
	.write = sht45_hwmon_write,
};

static const struct hwmon_chip_info sht45_chip_info = {
	.ops = &sht45_hwmon_ops,
	.info = sht45_info,
};

static ssize_t serial_number_show(struct device *dev, struct device_attribute *attr,
				  char *buf)
{
	struct sht45_data *data = dev_get_drvdata(dev);
	struct i2c_client *client = data->client;
	u8 cmd = SHT45_CMD_READ_SERIAL;
	u8 raw[SHT45_RESPONSE_LEN];
	int ret;

	mutex_lock(&data->lock);
	ret = i2c_master_send(client, &cmd, 1);
	if (ret == 1) {
		usleep_range(1000, 3000);
		ret = i2c_master_recv(client, raw, sizeof(raw));
	}
	mutex_unlock(&data->lock);

	if (ret != sizeof(raw))
		return ret < 0 ? ret : -EIO;

	if (crc8(sht45_crc8_table, raw, 2, CRC8_INIT_VALUE) != raw[2] ||
	    crc8(sht45_crc8_table, &raw[3], 2, CRC8_INIT_VALUE) != raw[5])
		return -EIO;

	return sysfs_emit(buf, "%02X%02X%02X%02X\n", raw[0], raw[1], raw[3], raw[4]);
}
static DEVICE_ATTR_RO(serial_number);

static ssize_t precision_show(struct device *dev, struct device_attribute *attr,
			      char *buf)
{
	struct sht45_data *data = dev_get_drvdata(dev);

	return sysfs_emit(buf, "%s\n", data->mode->name);
}

static ssize_t precision_store(struct device *dev, struct device_attribute *attr,
			       const char *buf, size_t count)
{
	struct sht45_data *data = dev_get_drvdata(dev);
	int i;

	for (i = 0; i < ARRAY_SIZE(sht45_modes); i++) {
		if (!sysfs_streq(buf, sht45_modes[i].name)) {
			continue;
		}

		mutex_lock(&data->lock);
		data->mode = &sht45_modes[i];
		data->valid = false;
		mutex_unlock(&data->lock);

		return count;
	}

	return -EINVAL;
}
static DEVICE_ATTR_RW(precision);

static void sht45_remove_attrs(void *drvdata)
{
	struct i2c_client *client = drvdata;

	device_remove_file(&client->dev, &dev_attr_precision);
	device_remove_file(&client->dev, &dev_attr_serial_number);
}

static int sht45_reset(struct i2c_client *client)
{
	u8 cmd = SHT45_CMD_SOFT_RESET;
	int ret;

	ret = i2c_master_send(client, &cmd, 1);
	if (ret != 1)
		return ret < 0 ? ret : -EIO;

	usleep_range(1000, 3000);

	return 0;
}

static int sht45_probe(struct i2c_client *client)
{
	struct sht45_data *data;
	struct device *hwmon;
	int ret;

	if (!i2c_check_functionality(client->adapter, I2C_FUNC_I2C))
		return -EOPNOTSUPP;

	data = devm_kzalloc(&client->dev, sizeof(*data), GFP_KERNEL);
	if (!data)
		return -ENOMEM;

	data->client = client;
	data->interval_ms = SHT45_INTERVAL_DEFAULT_MS;
	data->mode = &sht45_modes[0];
	mutex_init(&data->lock);

	crc8_populate_msb(sht45_crc8_table, SHT45_CRC8_POLYNOMIAL);

	ret = sht45_reset(client);
	if (ret)
		return ret;

	i2c_set_clientdata(client, data);

	hwmon = devm_hwmon_device_register_with_info(&client->dev, "sht45", data,
						     &sht45_chip_info, NULL);
	if (IS_ERR(hwmon))
		return PTR_ERR(hwmon);

	ret = device_create_file(&client->dev, &dev_attr_serial_number);
	if (ret)
		return ret;

	ret = device_create_file(&client->dev, &dev_attr_precision);
	if (ret) {
		device_remove_file(&client->dev, &dev_attr_serial_number);
		return ret;
	}

	ret = devm_add_action_or_reset(&client->dev, sht45_remove_attrs, client);
	if (ret)
		return ret;

	return 0;
}

static const struct i2c_device_id sht45_ids[] = {
	{ "sht45-hwmon" },
	{ }
};
MODULE_DEVICE_TABLE(i2c, sht45_ids);

static struct i2c_driver sht45_driver = {
	.driver = {
		.name = "sht45-hwmon",
	},
	.probe = sht45_probe,
	.id_table = sht45_ids,
};

module_i2c_driver(sht45_driver);

MODULE_AUTHOR("truebigsand");
MODULE_DESCRIPTION("SHT45 humidity and temperature sensor driver");
MODULE_LICENSE("GPL");
