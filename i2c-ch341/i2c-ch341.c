// SPDX-License-Identifier: GPL-2.0-only
/*
 * i2c-ch341.c - I2C adapter for the CH341A USB bridge.
 *
 * The CH341A exposes an I2C master through a streaming command interface on
 * its bulk endpoints: a packet starts with CH341_CMD_STREAM, carries START,
 * OUT, IN and STOP commands, and ends with CH341_CMD_STM_END. The bus state
 * survives across packets, so a transfer of several messages keeps the bus
 * asserted and relies on a fresh START between messages to build a repeated
 * start.
 *
 * Only the I2C interface is implemented. The GPIO, interrupt and UIO
 * interfaces of the chip are left alone.
 *
 * The stream command encoding follows the CH341A datasheet. An earlier
 * implementation of the same protocol is Gunar Schorcht's i2c-ch341-usb
 * driver, also GPL-2.0, which served as a cross-check for the byte layout.
 */

#include <linux/i2c.h>
#include <linux/kernel.h>
#include <linux/module.h>
#include <linux/moduleparam.h>
#include <linux/mutex.h>
#include <linux/slab.h>
#include <linux/usb.h>

#define CH341_VID			0x1a86
#define CH341_PID			0x5512

/* Both bulk endpoints report a 32 byte max packet size. */
#define CH341_PACKET_SIZE		32
#define CH341_TIMEOUT_MS		1000

#define CH341_CMD_STREAM		0xaa
#define CH341_CMD_STM_SET		0x60
#define CH341_CMD_STM_STA		0x74
#define CH341_CMD_STM_STO		0x75
#define CH341_CMD_STM_OUT		0x80
#define CH341_CMD_STM_IN		0xc0
#define CH341_CMD_STM_END		0x00

/* Speed codes accepted by CH341_CMD_STM_SET. */
#define CH341_SPEED_20K			0
#define CH341_SPEED_100K		1
#define CH341_SPEED_400K		2
#define CH341_SPEED_750K		3

struct ch341_i2c {
	struct usb_device *usb_dev;
	struct i2c_adapter adap;
	unsigned int ep_in;
	unsigned int ep_out;
	struct mutex lock;
	u8 out[CH341_PACKET_SIZE];
	u8 in[CH341_PACKET_SIZE];
};

static unsigned int speed = CH341_SPEED_100K;
module_param(speed, uint, 0644);
MODULE_PARM_DESC(speed, "I2C bus speed: 0=20k, 1=100k, 2=400k, 3=750k");

static int ch341_packet(struct ch341_i2c *ch, int out_len, int in_len)
{
	int actual;
	int ret;

	ret = usb_bulk_msg(ch->usb_dev, usb_sndbulkpipe(ch->usb_dev, ch->ep_out),
			   ch->out, out_len, &actual, CH341_TIMEOUT_MS);
	if (ret)
		return ret;

	if (!in_len)
		return 0;

	ret = usb_bulk_msg(ch->usb_dev, usb_rcvbulkpipe(ch->usb_dev, ch->ep_in),
			   ch->in, in_len, &actual, CH341_TIMEOUT_MS);
	if (ret)
		return ret;
	if (actual != in_len)
		return -EREMOTEIO;

	return 0;
}

static int ch341_set_speed(struct ch341_i2c *ch)
{
	if (speed > CH341_SPEED_750K) {
		dev_warn(&ch->adap.dev, "speed %u out of range, using 100 kHz\n", speed);
		speed = CH341_SPEED_100K;
	}

	ch->out[0] = CH341_CMD_STREAM;
	ch->out[1] = CH341_CMD_STM_SET | speed;
	ch->out[2] = CH341_CMD_STM_END;

	return ch341_packet(ch, 3, 0);
}

/*
 * Best effort bus release after a failed transfer. A message that stopped
 * half way leaves the bus asserted, so push a STOP to free it again.
 */
static void ch341_bus_stop(struct ch341_i2c *ch)
{
	ch->out[0] = CH341_CMD_STREAM;
	ch->out[1] = CH341_CMD_STM_STO;
	ch->out[2] = CH341_CMD_STM_END;
	ch341_packet(ch, 3, 0);
}

/*
 * A write message becomes one packet per 27 bytes of payload:
 *
 *   STREAM | STA | OUT n | addr | data... | [STO] | END
 *
 * Long payloads continue in further packets without a STOP in between, which
 * keeps them inside the single I2C message they came from.
 */
static int ch341_write_msg(struct ch341_i2c *ch, struct i2c_msg *msg, bool last)
{
	unsigned int sent = 0;
	int ret;

	do {
		unsigned int room;
		unsigned int chunk;
		int k = 0;

		/* STREAM, OUT and END always present; STA and the address byte
		 * only open the message, STOP only closes the transfer.
		 */
		room = CH341_PACKET_SIZE - 3;
		if (!sent)
			room -= 2;
		if (last)
			room -= 1;

		chunk = min(msg->len - sent, room);

		ch->out[k++] = CH341_CMD_STREAM;
		if (!sent) {
			ch->out[k++] = CH341_CMD_STM_STA;
			ch->out[k++] = CH341_CMD_STM_OUT | (chunk + 1);
			ch->out[k++] = msg->addr << 1;
		} else {
			ch->out[k++] = CH341_CMD_STM_OUT | chunk;
		}

		if (chunk)
			memcpy(&ch->out[k], msg->buf + sent, chunk);
		k += chunk;
		sent += chunk;

		if (last && sent == msg->len)
			ch->out[k++] = CH341_CMD_STM_STO;
		ch->out[k++] = CH341_CMD_STM_END;

		ret = ch341_packet(ch, k, 0);
		if (ret)
			return ret;
	} while (sent < msg->len);

	return 0;
}

/*
 * A read message is a fixed sequence: START, the address with the read bit,
 * one IN command per byte, and NACK on the last byte. Reads are not split
 * across packets because the chip keeps clocking bytes in; anything longer
 * than a single packet can carry is refused instead.
 */
static int ch341_read_msg(struct ch341_i2c *ch, struct i2c_msg *msg, bool last)
{
	unsigned int need;
	int k = 0;
	int i;
	int ret;

	/* STREAM, STA, OUT, address, one IN per byte, optional STOP, END */
	need = 4 + msg->len + (last ? 2 : 1);
	if (need > CH341_PACKET_SIZE)
		return -EOPNOTSUPP;

	ch->out[k++] = CH341_CMD_STREAM;
	ch->out[k++] = CH341_CMD_STM_STA;
	ch->out[k++] = CH341_CMD_STM_OUT | 1;
	ch->out[k++] = (msg->addr << 1) | 1;

	for (i = 0; i + 1 < msg->len; i++)
		ch->out[k++] = CH341_CMD_STM_IN | 1;
	if (msg->len)
		ch->out[k++] = CH341_CMD_STM_IN;

	if (last)
		ch->out[k++] = CH341_CMD_STM_STO;
	ch->out[k++] = CH341_CMD_STM_END;

	ret = ch341_packet(ch, k, msg->len);
	if (ret)
		return ret;

	if (msg->len)
		memcpy(msg->buf, ch->in, msg->len);

	return 0;
}

static int ch341_xfer(struct i2c_adapter *adap, struct i2c_msg *msgs, int num)
{
	struct ch341_i2c *ch = i2c_get_adapdata(adap);
	int ret = 0;
	int i;

	if (num <= 0)
		return -EINVAL;

	mutex_lock(&ch->lock);

	for (i = 0; i < num; i++) {
		bool last = (i == num - 1);

		if (msgs[i].flags & I2C_M_TEN) {
			ret = -EOPNOTSUPP;
			break;
		}
		if (msgs[i].addr > 0x7f) {
			ret = -EINVAL;
			break;
		}

		if (msgs[i].flags & I2C_M_RD)
			ret = ch341_read_msg(ch, &msgs[i], last);
		else
			ret = ch341_write_msg(ch, &msgs[i], last);

		if (ret) {
			ch341_bus_stop(ch);
			break;
		}
	}

	mutex_unlock(&ch->lock);

	return ret ? ret : num;
}

static u32 ch341_func(struct i2c_adapter *adap)
{
	/*
	 * Plain SMBus emulation is not advertised: the core would happily build
	 * block transfers longer than one packet can read back.
	 */
	return I2C_FUNC_I2C;
}

static const struct i2c_algorithm ch341_algo = {
	.master_xfer = ch341_xfer,
	.functionality = ch341_func,
};

static int ch341_probe(struct usb_interface *intf, const struct usb_device_id *id)
{
	struct usb_device *usb_dev = interface_to_usbdev(intf);
	struct usb_host_interface *alt = intf->cur_altsetting;
	struct ch341_i2c *ch;
	int i;
	int ret;

	ch = devm_kzalloc(&intf->dev, sizeof(*ch), GFP_KERNEL);
	if (!ch)
		return -ENOMEM;

	for (i = 0; i < alt->desc.bNumEndpoints; i++) {
		struct usb_endpoint_descriptor *ep = &alt->endpoint[i].desc;

		if (usb_endpoint_is_bulk_in(ep) && !ch->ep_in)
			ch->ep_in = usb_endpoint_num(ep);
		else if (usb_endpoint_is_bulk_out(ep) && !ch->ep_out)
			ch->ep_out = usb_endpoint_num(ep);
	}

	if (!ch->ep_in || !ch->ep_out) {
		dev_err(&intf->dev, "bulk endpoints not found\n");
		return -ENODEV;
	}

	ch->usb_dev = usb_get_dev(usb_dev);
	mutex_init(&ch->lock);

	ch->adap.owner = THIS_MODULE;
	ch->adap.algo = &ch341_algo;
	ch->adap.dev.parent = &intf->dev;
	snprintf(ch->adap.name, sizeof(ch->adap.name),
		 "i2c-ch341 at bus %03d device %03d",
		 usb_dev->bus->busnum, usb_dev->devnum);

	i2c_set_adapdata(&ch->adap, ch);

	ret = ch341_set_speed(ch);
	if (ret) {
		dev_err(&intf->dev, "failed to set bus speed: %d\n", ret);
		goto err_put_dev;
	}

	ret = i2c_add_adapter(&ch->adap);
	if (ret)
		goto err_put_dev;

	usb_set_intfdata(intf, ch);

	dev_info(&intf->dev, "adapter /dev/i2c-%d ready\n", ch->adap.nr);

	return 0;

err_put_dev:
	usb_put_dev(ch->usb_dev);
	return ret;
}

static void ch341_disconnect(struct usb_interface *intf)
{
	struct ch341_i2c *ch = usb_get_intfdata(intf);

	if (!ch)
		return;

	usb_set_intfdata(intf, NULL);
	i2c_del_adapter(&ch->adap);
	usb_put_dev(ch->usb_dev);

	dev_info(&intf->dev, "adapter removed\n");
}

static const struct usb_device_id ch341_ids[] = {
	{ USB_DEVICE(CH341_VID, CH341_PID) },
	{ }
};
MODULE_DEVICE_TABLE(usb, ch341_ids);

static struct usb_driver ch341_driver = {
	.name = "i2c-ch341",
	.id_table = ch341_ids,
	.probe = ch341_probe,
	.disconnect = ch341_disconnect,
};

module_usb_driver(ch341_driver);

MODULE_AUTHOR("truebigsand");
MODULE_DESCRIPTION("I2C adapter for the CH341A USB bridge");
MODULE_LICENSE("GPL");
