// SPDX-License-Identifier: GPL-2.0
/*
 * i2c-vl822 - Linux I2C bus adapter for the VIA Labs VL822 USB hub's
 *             vendor I2C bridge, as found in Dough/Eve Spectrum monitors.
 *
 * The hub exposes a vendor-specific USB device (2109:8886) whose control
 * endpoint bridges to the scaler's DDC bus. This driver registers that bus
 * as a standard i2c_adapter, so every kernel and userspace I2C consumer
 * works over it: ddcutil, i2c-dev, and in particular ddcci-dkms, which
 * exposes DDC/CI monitors as /sys/class/backlight devices that PowerDevil
 * drives with the normal Plasma brightness slider.
 *
 * This matters where the DisplayPort sideband cannot carry DDC/CI - MST
 * docks, most notably - because this path does not touch DisplayPort at all.
 *
 * Each monitor has its own hub, so each appears as a separate USB device and
 * gets its own i2c_adapter. The adapter's parent is the USB interface, so
 * /sys/bus/i2c/devices/i2c-N/device identifies which physical monitor it is.
 *
 * Protocol (reverse-engineered from VLI MStarISPTool v0.0.0.5; all requests
 * are vendor type, device recipient, on endpoint 0):
 *
 *   hub reg read   0xC0 0xF6  wValue=reg  wIndex=0        -> 1 byte
 *   hub reg write  0x40 0xF6  wValue=reg  wIndex=data     (byte sign-extended)
 *   i2c write      0x40 0xB2  data = [addr8_w, payload...]
 *   i2c write w/rs 0x40 0xB7  same, leaves a repeated start pending
 *   i2c read       0xC0 0xA3  wIndex=addr8_r             -> up to 32 bytes
 *   i2c block read 0xC0 0xA7/0xA8/0xA9  first/middle/last, 32 bytes each
 *
 * The DDC pins must first be enabled via hub registers 0xF6A0 and 0xF6A1,
 * bit 2. This driver enables them once at probe and holds them enabled,
 * which removes the per-transaction settle delay userspace tools need.
 *
 * Known bridge limits, established empirically:
 *   - single reads of 12..32 bytes work; 64 bytes fails. Reads longer than
 *     32 bytes are therefore split across the 0xA7/0xA8/0xA9 chunk requests.
 *   - occasional replies come back shifted by one byte. Nothing can be done
 *     about that at the adapter level; DDC/CI consumers detect it by
 *     checksum and retry (ddcci also has a SKIP_FIRST_BYTE quirk).
 *
 * Copyright (C) 2026
 */

#include <linux/backlight.h>
#include <linux/ctype.h>
#include <linux/delay.h>
#include <linux/firmware.h>
#include <linux/i2c.h>
#include <linux/kernel.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/pci.h>
#include <linux/slab.h>
#include <linux/usb.h>

#define VL822_VID		0x2109
#define VL822_PID		0x8886

/* vendor requests */
#define VL822_REQ_HUBREG	0xF6
#define VL822_REQ_I2C_W		0xB2
#define VL822_REQ_I2C_WRS	0xB7
#define VL822_REQ_I2C_R		0xA3
#define VL822_REQ_RD_FIRST	0xA7
#define VL822_REQ_RD_MID	0xA8
#define VL822_REQ_RD_LAST	0xA9

#define VL822_RT_OUT		(USB_DIR_OUT | USB_TYPE_VENDOR | USB_RECIP_DEVICE)
#define VL822_RT_IN		(USB_DIR_IN  | USB_TYPE_VENDOR | USB_RECIP_DEVICE)

/* hub GPIO registers gating the DDC pins */
#define VL822_REG_IO		0xA0
#define VL822_REG_HL		0xA1
#define VL822_PIN_BIT		0x04

#define VL822_CHUNK		32	/* bridge read granularity */
#define VL822_BUFSZ		64	/* bounce buffer */
#define VL822_MAX_WRITE		(VL822_BUFSZ - 1)

/* DDC/CI, used only by the optional native backlight */
#define DDC_SLAVE		0x37
#define DDC_ADDR_W		0x6E
#define DDC_HOST		0x51
#define DDC_HOST_EVEN		0x50
#define VCP_LUMINANCE		0x10

/* EDID emulation */
#define EDID_SLAVE		0x50
#define EDID_SEG_SLAVE		0x30
#define EDID_MAX		512

static unsigned int timeout_ms = 1000;
module_param(timeout_ms, uint, 0644);
MODULE_PARM_DESC(timeout_ms, "USB control transfer timeout in ms (default 1000)");

static unsigned int pin_settle_ms = 200;
module_param(pin_settle_ms, uint, 0644);
MODULE_PARM_DESC(pin_settle_ms, "settle delay after enabling the DDC pins, ms (default 200)");

static unsigned int xfer_delay_ms = 5;
module_param(xfer_delay_ms, uint, 0644);
MODULE_PARM_DESC(xfer_delay_ms, "minimum delay after each I2C message, ms (default 5). Raise if transfers are unreliable; DDC/CI consumers add their own spec delays on top.");

static unsigned int ddc_delay_ms = 50;
module_param(ddc_delay_ms, uint, 0644);
MODULE_PARM_DESC(ddc_delay_ms, "DDC/CI turnaround delay used by the native backlight, ms (default 50)");

static bool chunk_read = true;
module_param(chunk_read, bool, 0644);
MODULE_PARM_DESC(chunk_read, "split reads longer than 32 bytes across the bridge's chunk requests (default Y). If N, long reads are truncated to 32 bytes and the remainder padded with 0xFF.");

static unsigned int max_read = 130;
module_param(max_read, uint, 0644);
MODULE_PARM_DESC(max_read, "hard ceiling on bytes actually fetched per read (default 130, which is what ddcci asks for)");

static bool auto_ddcci = true;
module_param(auto_ddcci, bool, 0444);
MODULE_PARM_DESC(auto_ddcci, "instantiate a 'ddcci' i2c client at 0x37 on each adapter (default Y). This bypasses EDID-based probing, which the bridge cannot satisfy.");

static bool native_backlight;
module_param(native_backlight, bool, 0444);
MODULE_PARM_DESC(native_backlight, "register a /sys/class/backlight device directly from this driver instead of relying on ddcci-backlight (default N). Disables auto_ddcci when set.");

static bool emulate_edid = true;
module_param(emulate_edid, bool, 0444);
MODULE_PARM_DESC(emulate_edid, "answer reads at slave 0x50 from an EDID supplied as firmware, so ddcutil and libddcutil accept the bus (default Y). Without it the bridge returns 0xFF there and every EDID-based consumer rejects the bus.");

static char *adapter_name;
module_param(adapter_name, charp, 0444);
MODULE_PARM_DESC(adapter_name, "override the i2c adapter name. Defaults to \"DPMST\" when parent_pci is in effect (see there), otherwise \"VL822 USB I2C bridge at <usb-port-path>\".");

static char *parent_pci;
module_param(parent_pci, charp, 0444);
MODULE_PARM_DESC(parent_pci, "PCI address of the GPU to use as the adapter's sysfs parent, e.g. \"0000:65:00.0\". ddcutil only considers buses whose parent chain reaches a device of PCI class 0x03xxxx (display) or 0x0axxxx (docking station); a USB parent is rejected. Since ddcutil 3.0 a bus under a GPU that no DRM connector links to is skipped as well, unless it is named \"DPMST\", so the adapter is named that by default when this is set.");

static bool pins_off_on_exit = true;
module_param(pins_off_on_exit, bool, 0644);
MODULE_PARM_DESC(pins_off_on_exit, "disable the DDC pins when unbinding (default Y)");

struct vl822 {
	struct usb_device	*udev;
	struct usb_interface	*intf;
	struct i2c_adapter	adap;
	struct i2c_client	*ddcci;
	struct backlight_device	*bl;
	struct pci_dev		*parent_pdev;
	struct mutex		lock;	/* serialises bridge access and buf */
	u8			*buf;	/* DMA-safe bounce buffer */
	u8			*edid;	/* emulated EDID, NULL if none */
	unsigned int		edid_len;
	u16			edid_off;
};

/* ------------------------------------------------------------------ */
/* USB primitives                                                      */
/* ------------------------------------------------------------------ */

static int vl822_ctrl(struct vl822 *v, u8 rt, u8 req, u16 val, u16 idx,
		      void *data, u16 len)
{
	unsigned int pipe = (rt & USB_DIR_IN)
			  ? usb_rcvctrlpipe(v->udev, 0)
			  : usb_sndctrlpipe(v->udev, 0);

	return usb_control_msg(v->udev, pipe, req, rt, val, idx, data, len,
			       timeout_ms);
}

static int vl822_hub_reg_read(struct vl822 *v, u8 reg, u8 *out)
{
	int ret = vl822_ctrl(v, VL822_RT_IN, VL822_REQ_HUBREG, reg, 0,
			     v->buf, 1);

	if (ret < 0)
		return ret;
	if (ret < 1)
		return -EIO;
	*out = v->buf[0];
	return 0;
}

static int vl822_hub_reg_write(struct vl822 *v, u8 reg, u8 val)
{
	/* the vendor tool sign-extends the data byte into wIndex */
	u16 idx = (val < 0x80) ? val : (0xFF00 | val);
	int ret = vl822_ctrl(v, VL822_RT_OUT, VL822_REQ_HUBREG, reg, idx,
			     NULL, 0);

	return ret < 0 ? ret : 0;
}

/* enable or disable the DDC pins (the vendor tool calls this SettingHDMII2C) */
static int vl822_pins(struct vl822 *v, bool on)
{
	static const u8 regs[] = { VL822_REG_IO, VL822_REG_HL };
	bool changed = false;
	unsigned int i;
	int ret;

	for (i = 0; i < ARRAY_SIZE(regs); i++) {
		u8 cur, want;

		ret = vl822_hub_reg_read(v, regs[i], &cur);
		if (ret)
			return ret;

		want = on ? (cur | VL822_PIN_BIT) : (cur & (u8)~VL822_PIN_BIT);
		if (want == cur)
			continue;

		ret = vl822_hub_reg_write(v, regs[i], want);
		if (ret)
			return ret;

		ret = vl822_hub_reg_read(v, regs[i], &cur);
		if (ret)
			return ret;
		if ((cur & VL822_PIN_BIT) != (on ? VL822_PIN_BIT : 0)) {
			dev_err(&v->intf->dev,
				"hub reg 0xF6%02X did not take (0x%02X)\n",
				regs[i], cur);
			return -EIO;
		}
		changed = true;
	}

	if (on && changed && pin_settle_ms)
		msleep(pin_settle_ms);

	return 0;
}

/* ------------------------------------------------------------------ */
/* I2C algorithm                                                       */
/* ------------------------------------------------------------------ */

static int vl822_i2c_write(struct vl822 *v, u16 addr, const u8 *src, u16 len,
			   bool repeated_start)
{
	int ret;

	if (len > VL822_MAX_WRITE)
		return -EOPNOTSUPP;

	v->buf[0] = (u8)(addr << 1);
	if (len)
		memcpy(v->buf + 1, src, len);

	ret = vl822_ctrl(v, VL822_RT_OUT,
			 repeated_start ? VL822_REQ_I2C_WRS : VL822_REQ_I2C_W,
			 0, 0, v->buf, len + 1);

	return ret < 0 ? ret : 0;
}

static int vl822_i2c_read(struct vl822 *v, u16 addr, u8 *dst, u16 len)
{
	u16 raddr = (u16)((addr << 1) | 1);
	u16 want, done = 0;
	int ret;

	if (!len)
		return 0;

	/* anything we fail to fetch stays 0xFF, exactly as an idle bus reads */
	memset(dst, 0xFF, len);

	want = len;
	if (want > max_read)
		want = max_read;
	if (!chunk_read && want > VL822_CHUNK)
		want = VL822_CHUNK;

	if (want <= VL822_CHUNK) {
		ret = vl822_ctrl(v, VL822_RT_IN, VL822_REQ_I2C_R, 0, raddr,
				 v->buf, want);
		if (ret < 0)
			return ret;
		memcpy(dst, v->buf, min_t(u16, (u16)ret, want));
		return 0;
	}

	while (done < want) {
		u16 n = min_t(u16, VL822_CHUNK, want - done);
		u8 req;

		if (done == 0)
			req = VL822_REQ_RD_FIRST;
		else if (done + n >= want)
			req = VL822_REQ_RD_LAST;
		else
			req = VL822_REQ_RD_MID;

		ret = vl822_ctrl(v, VL822_RT_IN, req, 0, raddr, v->buf, n);
		if (ret < 0) {
			if (done == 0)
				return ret;
			/*
			 * Close the transaction so the bridge is not left
			 * mid-read, then report what we did get. The caller
			 * sees 0xFF padding, which DDC/CI parsers handle via
			 * the length field in the header.
			 */
			vl822_ctrl(v, VL822_RT_IN, VL822_REQ_RD_LAST, 0, raddr,
				   v->buf, 1);
			return 0;
		}

		memcpy(dst + done, v->buf, min_t(u16, (u16)ret, n));
		if ((u16)ret < n)
			break;
		done += n;
	}

	return 0;
}

static int vl822_xfer(struct i2c_adapter *adap, struct i2c_msg *msgs, int num)
{
	struct vl822 *v = i2c_get_adapdata(adap);
	int i, ret = 0;

	mutex_lock(&v->lock);

	for (i = 0; i < num; i++) {
		struct i2c_msg *m = &msgs[i];

		if (m->flags & I2C_M_TEN) {
			ret = -EOPNOTSUPP;
			break;
		}

		/*
		 * Serve the EDID slave from memory. The bridge reaches the
		 * scaler's DDC bus, which has no EDID EEPROM on it, so without
		 * this every EDID-based consumer - ddcutil included - discards
		 * the bus before trying DDC/CI at 0x37.
		 */
		if (v->edid && m->addr == EDID_SLAVE) {
			if (m->flags & I2C_M_RD) {
				u16 j;

				for (j = 0; j < m->len; j++) {
					u16 off = v->edid_off + j;

					m->buf[j] = (off < v->edid_len)
						  ? v->edid[off] : 0xFF;
				}
				v->edid_off += m->len;
			} else if (m->len >= 1) {
				v->edid_off = m->buf[m->len - 1];
			}
			continue;
		}

		/* NAK the E-DDC segment pointer so consumers fall back */
		if (v->edid && m->addr == EDID_SEG_SLAVE) {
			ret = -ENXIO;
			break;
		}

		if (m->flags & I2C_M_RD) {
			ret = vl822_i2c_read(v, m->addr, m->buf, m->len);
		} else {
			bool rs = (i + 1 < num) &&
				  (msgs[i + 1].flags & I2C_M_RD) &&
				  msgs[i + 1].addr == m->addr;

			ret = vl822_i2c_write(v, m->addr, m->buf, m->len, rs);
		}

		if (ret < 0)
			break;

		if (xfer_delay_ms)
			msleep(xfer_delay_ms);
	}

	mutex_unlock(&v->lock);

	return ret < 0 ? ret : num;
}

static u32 vl822_func(struct i2c_adapter *adap)
{
	return I2C_FUNC_I2C | I2C_FUNC_SMBUS_EMUL;
}

static const struct i2c_algorithm vl822_algo = {
	.master_xfer	= vl822_xfer,
	.functionality	= vl822_func,
};

static const struct i2c_adapter_quirks vl822_quirks = {
	.max_write_len	= VL822_MAX_WRITE,
	/* reads are chunked internally, so no ceiling is advertised */
};

/* ------------------------------------------------------------------ */
/* Optional native backlight (fallback if ddcci will not bind)         */
/* ------------------------------------------------------------------ */

static u8 ddc_checksum(u8 seed, const u8 *b, size_t n)
{
	u8 x = seed;
	size_t i;

	for (i = 0; i < n; i++)
		x ^= b[i];
	return x;
}

static int vl822_ddc_msg(struct vl822 *v, const u8 *tx, u16 txlen,
			 u8 *rx, u16 rxlen)
{
	struct i2c_msg msg;
	int ret;

	msg.addr  = DDC_SLAVE;
	msg.flags = 0;
	msg.len   = txlen;
	msg.buf   = (u8 *)tx;

	ret = i2c_transfer(&v->adap, &msg, 1);
	if (ret < 0)
		return ret;

	if (!rxlen)
		return 0;

	msleep(ddc_delay_ms);

	msg.flags = I2C_M_RD;
	msg.len   = rxlen;
	msg.buf   = rx;

	ret = i2c_transfer(&v->adap, &msg, 1);
	return ret < 0 ? ret : 0;
}

/* returns current value, and max via *maxp */
static int vl822_vcp_get(struct vl822 *v, u8 code, int *maxp)
{
	u8 tx[5] = { DDC_HOST, 0x82, 0x01, code, 0 };
	u8 rx[12];
	int attempt, ret;

	tx[4] = ddc_checksum(DDC_ADDR_W, tx, 4);

	for (attempt = 0; attempt < 3; attempt++) {
		u8 *p = rx;

		memset(rx, 0, sizeof(rx));
		ret = vl822_ddc_msg(v, tx, sizeof(tx), rx, sizeof(rx));
		if (ret < 0) {
			msleep(ddc_delay_ms);
			continue;
		}

		/* tolerate the one-byte shift the bridge sometimes produces */
		if (p[0] != DDC_ADDR_W && rx[1] == DDC_ADDR_W)
			p = rx + 1;

		if (p[0] != DDC_ADDR_W || p[1] != 0x88 || p[2] != 0x02 ||
		    p[3] != 0x00 || p[4] != code) {
			msleep(ddc_delay_ms);
			continue;
		}

		if (ddc_checksum(DDC_HOST_EVEN, p, 11) != 0) {
			msleep(ddc_delay_ms);
			continue;
		}

		if (maxp)
			*maxp = (p[6] << 8) | p[7];
		return (p[8] << 8) | p[9];
	}

	return -EIO;
}

static int vl822_vcp_set(struct vl822 *v, u8 code, u16 value)
{
	u8 tx[7] = { DDC_HOST, 0x84, 0x03, code,
		     (u8)(value >> 8), (u8)(value & 0xFF), 0 };

	tx[6] = ddc_checksum(DDC_ADDR_W, tx, 6);

	return vl822_ddc_msg(v, tx, sizeof(tx), NULL, 0);
}

static int vl822_bl_update(struct backlight_device *bd)
{
	struct vl822 *v = bl_get_data(bd);
	int ret;

	ret = vl822_vcp_set(v, VCP_LUMINANCE, (u16)bd->props.brightness);
	if (ret < 0)
		return ret;

	msleep(ddc_delay_ms);
	return 0;
}

static int vl822_bl_get(struct backlight_device *bd)
{
	struct vl822 *v = bl_get_data(bd);
	int cur = vl822_vcp_get(v, VCP_LUMINANCE, NULL);

	return cur < 0 ? bd->props.brightness : cur;
}

static const struct backlight_ops vl822_bl_ops = {
	.options	= BL_CORE_SUSPENDRESUME,
	.update_status	= vl822_bl_update,
	.get_brightness	= vl822_bl_get,
};

static void vl822_register_backlight(struct vl822 *v)
{
	struct backlight_properties props;
	char name[64];
	int cur, max = 100;
	size_t i;

	cur = vl822_vcp_get(v, VCP_LUMINANCE, &max);
	if (cur < 0) {
		dev_warn(&v->intf->dev,
			 "monitor did not answer a luminance read (%d); not registering a backlight device\n",
			 cur);
		return;
	}
	if (max <= 0)
		max = 100;

	scnprintf(name, sizeof(name), "vl822-%s", dev_name(&v->intf->dev));
	for (i = 0; name[i]; i++)
		if (!isalnum(name[i]) && name[i] != '-')
			name[i] = '-';

	memset(&props, 0, sizeof(props));
	props.type		= BACKLIGHT_RAW;
	props.scale		= BACKLIGHT_SCALE_LINEAR;
	props.max_brightness	= max;
	props.brightness	= cur;

	v->bl = backlight_device_register(name, &v->intf->dev, v,
					  &vl822_bl_ops, &props);
	if (IS_ERR(v->bl)) {
		dev_warn(&v->intf->dev, "backlight registration failed: %ld\n",
			 PTR_ERR(v->bl));
		v->bl = NULL;
		return;
	}

	dev_info(&v->intf->dev, "backlight %s registered (%d/%d)\n",
		 name, cur, max);
}

/* ------------------------------------------------------------------ */
/* EDID emulation                                                      */
/* ------------------------------------------------------------------ */

static const u8 edid_header[8] = { 0x00, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0x00 };

/*
 * Look for <usb-port-path>.bin, e.g. i2c-vl822/5-1.2.1.1.5.bin, so each
 * monitor gets its own EDID and ddcutil can match each bus to the right DRM
 * connector. Copy it straight out of the connector:
 *   cat /sys/class/drm/card1-DP-11/edid > /lib/firmware/i2c-vl822/<path>.bin
 */
static void vl822_load_edid(struct vl822 *v)
{
	const struct firmware *fw = NULL;
	char fwname[96];
	char *colon;
	int ret;

	scnprintf(fwname, sizeof(fwname), "i2c-vl822/%s.bin",
		  dev_name(&v->intf->dev));
	colon = strchr(fwname, ':');
	if (colon)
		strscpy(colon, ".bin", sizeof(fwname) - (colon - fwname));

	ret = request_firmware_direct(&fw, fwname, &v->intf->dev);
	if (ret) {
		dev_info(&v->intf->dev,
			 "no EDID firmware at %s; ddcutil will not accept this bus\n",
			 fwname);
		return;
	}

	if (fw->size < 128 || fw->size > EDID_MAX ||
	    memcmp(fw->data, edid_header, sizeof(edid_header))) {
		dev_warn(&v->intf->dev,
			 "%s is not a valid EDID (%zu bytes); ignoring\n",
			 fwname, fw->size);
		goto out;
	}

	v->edid = kmemdup(fw->data, fw->size, GFP_KERNEL);
	if (!v->edid)
		goto out;

	v->edid_len = fw->size;
	dev_info(&v->intf->dev, "serving %u-byte EDID from %s at slave 0x%02x\n",
		 v->edid_len, fwname, EDID_SLAVE);
out:
	release_firmware(fw);
}

/* ------------------------------------------------------------------ */
/* USB driver                                                          */
/* ------------------------------------------------------------------ */

/*
 * Resolve parent_pci to a struct device to hang the adapter off. Takes a
 * reference, released in disconnect.
 */
static struct device *vl822_resolve_parent(struct vl822 *v)
{
	unsigned int domain, bus, slot, func;
	struct pci_dev *pdev;

	if (!parent_pci || !parent_pci[0])
		return &v->intf->dev;

	if (sscanf(parent_pci, "%x:%x:%x.%x", &domain, &bus, &slot, &func) != 4) {
		dev_warn(&v->intf->dev,
			 "parent_pci=\"%s\" is not of the form 0000:65:00.0; using the USB parent\n",
			 parent_pci);
		return &v->intf->dev;
	}

	pdev = pci_get_domain_bus_and_slot(domain, bus, PCI_DEVFN(slot, func));
	if (!pdev) {
		dev_warn(&v->intf->dev,
			 "no PCI device at %s; using the USB parent\n", parent_pci);
		return &v->intf->dev;
	}

	if ((pdev->class >> 16) != 0x03 && (pdev->class >> 16) != 0x0a)
		dev_warn(&v->intf->dev,
			 "%s has PCI class 0x%06x, which ddcutil will still reject\n",
			 parent_pci, pdev->class);

	v->parent_pdev = pdev;
	dev_info(&v->intf->dev, "parenting the i2c adapter to PCI device %s\n",
		 parent_pci);

	return &pdev->dev;
}

static int vl822_probe(struct usb_interface *intf,
		       const struct usb_device_id *id)
{
	struct vl822 *v;
	u8 probe_val;
	int ret;

	/* one adapter per physical device, not per interface */
	if (intf->cur_altsetting->desc.bInterfaceNumber != 0)
		return -ENODEV;

	v = kzalloc(sizeof(*v), GFP_KERNEL);
	if (!v)
		return -ENOMEM;

	v->buf = kzalloc(VL822_BUFSZ, GFP_KERNEL);
	if (!v->buf) {
		kfree(v);
		return -ENOMEM;
	}

	v->udev = usb_get_dev(interface_to_usbdev(intf));
	v->intf = intf;
	mutex_init(&v->lock);
	usb_set_intfdata(intf, v);

	/* confirm the bridge is really there before claiming anything */
	ret = vl822_hub_reg_read(v, VL822_REG_IO, &probe_val);
	if (ret) {
		dev_warn(&intf->dev, "hub register read failed (%d), not binding\n",
			 ret);
		goto err_free;
	}

	ret = vl822_pins(v, true);
	if (ret) {
		dev_err(&intf->dev, "could not enable DDC pins: %d\n", ret);
		goto err_free;
	}

	v->adap.owner		= THIS_MODULE;
	v->adap.algo		= &vl822_algo;
	v->adap.quirks		= &vl822_quirks;
	v->adap.dev.parent	= vl822_resolve_parent(v);
	i2c_set_adapdata(&v->adap, v);
	if (adapter_name && adapter_name[0]) {
		strscpy(v->adap.name, adapter_name, sizeof(v->adap.name));
	} else if (v->parent_pdev) {
		/*
		 * ddcutil >= 3.0 skips any bus under a known DRM driver that no
		 * DRM connector links to, without opening it. Buses named
		 * exactly "DPMST" are exempt, as they are from the PCI class
		 * filter, because MST displays have no connector of their own
		 * either - which is precisely the situation this bus is in.
		 */
		strscpy(v->adap.name, "DPMST", sizeof(v->adap.name));
	} else {
		scnprintf(v->adap.name, sizeof(v->adap.name),
			  "VL822 USB I2C bridge at %s", dev_name(&intf->dev));
	}

	ret = i2c_add_adapter(&v->adap);
	if (ret) {
		dev_err(&intf->dev, "i2c_add_adapter failed: %d\n", ret);
		goto err_pins;
	}

	dev_info(&intf->dev, "registered VL822 USB I2C bridge as i2c-%d (name \"%s\")\n",
		 v->adap.nr, v->adap.name);

	if (emulate_edid)
		vl822_load_edid(v);

	if (native_backlight) {
		vl822_register_backlight(v);
	} else if (v->edid) {
		/*
		 * With a usable EDID the ddcutil route is the better one, and
		 * it needs slave 0x37 free: i2c-dev refuses addresses claimed
		 * by a driver unless forced.
		 */
		dev_info(&intf->dev,
			 "EDID present, leaving 0x37 free for libddcutil (set auto_ddcci=0 native_backlight=1 to override)\n");
	} else if (auto_ddcci) {
		struct i2c_board_info info = {
			I2C_BOARD_INFO("ddcci", DDC_SLAVE),
		};

		/*
		 * Explicit instantiation on purpose: the bridge returns 0xFF
		 * at the EDID slave, so any detection-based probe would
		 * reject this bus.
		 */
		v->ddcci = i2c_new_client_device(&v->adap, &info);
		if (IS_ERR(v->ddcci)) {
			dev_warn(&intf->dev,
				 "could not instantiate ddcci client: %ld\n",
				 PTR_ERR(v->ddcci));
			v->ddcci = NULL;
		}
	}

	return 0;

err_pins:
	if (pins_off_on_exit)
		vl822_pins(v, false);
err_free:
	usb_set_intfdata(intf, NULL);
	usb_put_dev(v->udev);
	pci_dev_put(v->parent_pdev);
	mutex_destroy(&v->lock);
	kfree(v->buf);
	kfree(v);
	return ret;
}

static void vl822_disconnect(struct usb_interface *intf)
{
	struct vl822 *v = usb_get_intfdata(intf);

	if (!v)
		return;

	if (v->bl)
		backlight_device_unregister(v->bl);
	if (v->ddcci)
		i2c_unregister_device(v->ddcci);

	i2c_del_adapter(&v->adap);

	if (pins_off_on_exit)
		vl822_pins(v, false);

	usb_set_intfdata(intf, NULL);
	usb_put_dev(v->udev);
	pci_dev_put(v->parent_pdev);
	mutex_destroy(&v->lock);
	kfree(v->edid);
	kfree(v->buf);
	kfree(v);
}

static int vl822_resume(struct usb_interface *intf)
{
	struct vl822 *v = usb_get_intfdata(intf);
	int ret;

	if (!v)
		return 0;

	mutex_lock(&v->lock);
	ret = vl822_pins(v, true);
	mutex_unlock(&v->lock);

	if (ret)
		dev_warn(&intf->dev, "re-enabling DDC pins after resume failed: %d\n",
			 ret);

	return 0;
}

static int vl822_suspend(struct usb_interface *intf, pm_message_t message)
{
	return 0;
}

static const struct usb_device_id vl822_ids[] = {
	{ USB_DEVICE(VL822_VID, VL822_PID) },
	{ }
};
MODULE_DEVICE_TABLE(usb, vl822_ids);

static struct usb_driver vl822_driver = {
	.name			= "i2c-vl822",
	.id_table		= vl822_ids,
	.probe			= vl822_probe,
	.disconnect		= vl822_disconnect,
	.suspend		= vl822_suspend,
	.resume			= vl822_resume,
	.reset_resume		= vl822_resume,
	.supports_autosuspend	= 0,
};

module_usb_driver(vl822_driver);

MODULE_AUTHOR("i2c-vl822 contributors");
MODULE_DESCRIPTION("I2C adapter over the VL822 USB hub I2C bridge (Dough/Eve Spectrum)");
MODULE_LICENSE("GPL");
MODULE_VERSION("0.4.3");
MODULE_SOFTDEP("post: ddcci");
