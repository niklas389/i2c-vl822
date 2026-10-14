# i2c-vl822

A Linux kernel driver that turns the VL822 USB hub's vendor I2C bridge into
a standard `i2c_adapter`, so DDC/CI monitor control works over USB when
DisplayPort can't carry it — most notably behind a DisplayPort MST hub or
dock, where the MST-created video connectors have no usable DDC channel at
all.

Built against and tested on the **Dough / Eve Spectrum ES07D03**, which uses
this hub. It should apply to any monitor built on the same VL822-based
scaler board; see [Hardware scope](#hardware-scope).

```
USB (2109:8886) → i2c-vl822 → i2c_adapter → ddcutil / libddcutil → PowerDevil
```

## Why this exists

Some monitors put a USB hub between the host and the scaler, and expose a
vendor-specific control channel on it that can reach the scaler's DDC/CI bus
independently of DisplayPort. That matters when the DisplayPort path can't
carry DDC/CI — for example when the monitor is behind an MST dock, where the
MST sideband channel a lot of standard tooling (`ddcutil`, PowerDevil)
expects simply isn't there.

This driver exposes that USB-side bus as an ordinary Linux `i2c_adapter`, so
every normal I2C/DDC consumer — `ddcutil`, `i2c-dev`, `ddcci-driver-linux` —
works over it without knowing anything unusual is going on underneath.

The payoff, once ddcutil detects a bus, is that **PowerDevil in KDE Plasma
uses libddcutil for external-monitor brightness**, so the ordinary Plasma
slider and hardware brightness keys work — no separate app, no polling
script.

## Hardware scope

Confirmed working:

- Monitor: Dough / Eve Spectrum ES07D03 (×2)
- Hub: VIA Labs VL822 (USB VID:PID `2109:8886`)
- Path: ThinkPad USB4 Dock 5000 → DisplayPort MST → 2× ES07D03
- Host: Arch Linux, kernel 7.2.x, KDE Plasma 6.7, ddcutil 3.0.2, AMD GPU

Likely to work, not verified:

- The same monitor on a direct USB connection (no dock/MST involved) — should
  be strictly easier, since MST is what breaks the alternatives this driver
  replaces.
- Other monitors using a VL822-based scaler board. If you have one, an issue
  report with your `lsusb -d 2109:8886 -v` output and whatever the module
  logs at probe are useful even if nothing else works yet.

This driver only helps if `lsusb` shows a `2109:8886` device on your
monitor. If your monitor uses a different scaler/hub combination, this code
is not directly applicable, though the general approach (bridge → kernel
i2c_adapter → EDID emulation → ddcutil) likely transfers.

## Requirements

- Linux kernel headers matching your running kernel
- `dkms`
- `i2c-tools` (for `i2cdetect`/`i2ctransfer`, useful for diagnostics)
- `ddcutil` and `libddcutil`, for PowerDevil/Plasma integration

```bash
sudo pacman -S dkms linux-headers i2c-tools ddcutil
```

Match `linux-headers` to your kernel flavor (`linux-zen-headers`,
`linux-lts-headers`, etc.) if you're not on stock `linux`.

## Install

```bash
git clone https://github.com/<you>/i2c-vl822.git
cd i2c-vl822
sudo ./install.sh
```

This installs the source under DKMS (rebuilds automatically on kernel
updates), installs a modprobe config and udev rule, and loads the module.

Uninstall with `sudo ./install.sh remove`.

**Secure Boot:** the build gets signed automatically if you have a MOK
enrolled (see `/etc/dkms/framework.conf`, `sign_tool`). Without one,
`modprobe` fails with `Key was rejected by service`.

## Configuration

Nothing works out of the box beyond registering the adapter — DDC/CI over
this bus is reachable immediately, but making `ddcutil` and PowerDevil
*use* it needs two more pieces, both set via `/etc/modprobe.d/i2c-vl822.conf`.

### 1. An EDID, so `ddcutil` will read the bus at all

`ddcutil` requires an EDID at slave `0x50` before it will try DDC/CI at
`0x37`. The scaler's internal bus has no EDID EEPROM, so without this the
bridge returns `0xFF` there and `ddcutil` discards the bus immediately.

The driver will serve one from firmware if you provide it — the *monitor's
own* EDID, copied from its DRM connector:

```bash
# find your monitor's connector
ls /sys/class/drm/ | grep DP

# copy its EDID to the filename the driver expects (printed in dmesg at
# probe if missing: `dmesg | grep -i 'no EDID firmware'`)
sudo mkdir -p /lib/firmware/i2c-vl822
sudo cp /sys/class/drm/card1-DP-10/edid /lib/firmware/i2c-vl822/<usb-port-path>.bin
```

The filename is the USB port path of the monitor's hub, e.g.
`5-1.2.1.1.5.bin` — printed in `dmesg` after the module loads once without
a matching file.

Keep these files: without an EDID the bus is invisible to ddcutil, and the
driver instead claims `0x37` for `ddcci`, which locks libddcutil out.

With two monitors of the same model, get this pairing right by testing, not
by guessing which DRM connector is which:

```bash
sudo ddcutil --bus <N> setvcp 10 30   # watch which panel dims
# <N>: sudo dmesg | grep 'registered VL822'
```

Filenames are keyed to the USB port path, so re-derive this mapping any time
a monitor moves to a different dock port.

### 2. A parent device `ddcutil` will accept

Even with a valid EDID, `ddcutil` independently rejects any I2C bus whose
sysfs parent chain doesn't lead to a PCI device of class `0x03xxxx`
(display controller) or `0x0axxxx` (docking station) — a filter meant to
skip SMBus and other non-display adapters. A USB parent fails it, in two
separate places in ddcutil's source (bus enumeration and `i2c_check_bus`),
so the bus is invisible to `ddcutil detect` and to `ddcutil --bus N`.

The `parent_pci` option re-parents the adapter to your GPU in sysfs, which
satisfies both checks the way a real display bus would.

**ddcutil ≥ 3.0** adds a third check: a bus under a GPU driver it trusts
(`amdgpu`, `i915`, `xe`, `radeon`, `nouveau`) that no DRM connector's `ddc`
link points to is skipped without being opened. That is always true of this
bus. Buses named exactly `DPMST` are exempt — MST displays have no connector
of their own either — so with `parent_pci` set the driver names the adapter
`DPMST` by default. No extra option is needed; `adapter_name` overrides it.

```bash
sudo tee /etc/modprobe.d/i2c-vl822.conf <<'EOF'
options i2c-vl822 parent_pci=0000:65:00.0
EOF
```

Find your GPU's PCI address with `lspci | grep -i vga` or
`ddcutil detect --verbose | grep -i 'PCI device path'`.

### Putting it together

```bash
sudo modprobe -r i2c-vl822 && sudo modprobe i2c-vl822
ddcutil detect
```

Expect each monitor to appear with its correct model, serial, and — because
the EDID is the real one — its matching DRM connector, which is what lets
PowerDevil map brightness to the right screen.

### Full parameter reference

| Parameter | Default | Purpose |
|---|---|---|
| `parent_pci` | unset | PCI address to use as the adapter's sysfs parent (see above). |
| `emulate_edid` | `1` | Serve an EDID from `/lib/firmware/i2c-vl822/<usb-port-path>.bin` at slave `0x50`. |
| `auto_ddcci` | `1` | Instantiate a `ddcci` client at `0x37` on each adapter. Automatically skipped when an EDID is present, since libddcutil needs `0x37` free and is the better route in that case. |
| `native_backlight` | `0` | Register a `/sys/class/backlight` device directly via VCP `0x10`, bypassing `ddcutil`/`ddcci` entirely. Fallback path; see [Alternatives](#alternatives-if-ddcutil-doesnt-work-for-you). |
| `adapter_name` | unset | Override the adapter name. Unset means `DPMST` when `parent_pci` is in effect (required by ddcutil ≥ 3.0, see above), otherwise `VL822 USB I2C bridge at <usb-port-path>`. |
| `chunk_read` | `1` | Split reads over 32 bytes across the bridge's chunked-read requests (needed for EDID and capabilities reads). |
| `max_read` | `130` | Ceiling on bytes fetched per read; 130 matches what `ddcci` requests. |
| `xfer_delay_ms` | `5` | Minimum delay after each I2C message. |
| `pin_settle_ms` | `200` | Settle delay after enabling the DDC pins at probe. |
| `ddc_delay_ms` | `50` | DDC/CI turnaround delay used by the native-backlight path. |
| `pins_off_on_exit` | `1` | Disable the DDC pins on module unload. |
| `timeout_ms` | `1000` | USB control transfer timeout. |

Runtime-writable ones live under `/sys/module/i2c_vl822/parameters/`.

## Verifying it's working

```bash
sudo dmesg | grep -i vl822          # adapters registered (i2c-N), EDID status, parent
ddcutil detect                      # monitors found, with DRM connector?
ddcutil getvcp 10                   # brightness readable?
```

If `ddcutil detect` still misses a bus after both configuration steps above,
check that `readlink -f /sys/bus/i2c/devices/i2c-N/device` ends in your GPU's
PCI address and that `cat /sys/bus/i2c/devices/i2c-N/name` is `DPMST`.
`ddcutil detect --verbose` lists only buses it opened, so it says nothing
about a bus filtered out before that.

## Alternatives if ddcutil doesn't work for you

**`native_backlight=1`** registers a `/sys/class/backlight` device directly
from the kernel module, talking DDC/CI VCP `0x10` itself. It needs nothing
but a working VCP `0x10` read/write, so it's the fallback if `ddcutil`
detection remains stubborn. It does not integrate with PowerDevil's slider on
its own (PowerDevil drives *external* monitors through libddcutil, not
arbitrary backlight devices) — bind it to a key via `logind`:

```bash
busctl call org.freedesktop.login1 /org/freedesktop/login1/session/auto \
  org.freedesktop.login1.Session SetBrightness ssu \
  backlight vl822-<usb-port-path> 60
```

**`ddcci-driver-linux`** is a separate, independently maintained DKMS
package that exposes DDC/CI monitors as backlight devices in the traditional
way. It works over the adapter this driver provides, but as of writing its
`0.4.x` releases fail to build against kernels ≥ 7.x due to upstream API
changes (`bus_type.match` const signature, `I2C_CLASS_SPD` removal) unrelated
to this project. It's also unnecessary once the EDID + `parent_pci`
configuration above is working, since that gets you the better-integrated
libddcutil route directly.

## How it works

The VL822 exposes vendor-class USB control requests that bridge to the
scaler's I2C bus: writes, reads, and hub GPIO register access to enable the
DDC pins. This driver:

1. Claims the `2109:8886` USB interface and confirms the bridge responds.
2. Enables the DDC pins once at probe (rather than per-transaction, which
   removes a ~200 ms settle delay every other tool pays on each invocation).
3. Registers a standard `i2c_adapter`, translating `i2c_msg` transfers into
   the bridge's vendor requests, including chunking reads over 32 bytes
   across the bridge's block-read requests.
4. Optionally emulates an EDID at slave `0x50` from a firmware file, since
   the scaler's DDC bus has no physical EDID EEPROM.
5. Optionally instantiates a `ddcci` I2C client, or a native backlight
   device, depending on configuration.

Reference for the reverse-engineered protocol constants is in comments at
the top of `i2c-vl822.c`.

### Known hardware quirk: prefetch byte

Roughly one read in eight returns a payload shifted by one byte, where the
extra leading byte is the last byte of whatever the *previous* read
returned. The bridge appears to prefetch one byte ahead and occasionally
flush it late. This can't be corrected at the adapter level, since there's
no way to know from the I2C layer what the first byte "should" be — DDC/CI
consumers detect and retry on checksum failure, which handles it in
practice.

## Known limitations

- Tested on one hardware configuration (see [Hardware scope](#hardware-scope)).
  Different docks, different VL822 firmware revisions, or non-MST direct
  connections are untested, though expected to work at least as well.
- With `parent_pci` set, the adapter is named `DPMST`, as are real MST
  buses, so `i2cdetect -l` no longer singles it out; use `dmesg` to find its
  bus number.
- `parent_pci` needs to match your specific GPU and is not auto-detected.
  If it's wrong or unset, the module falls back to a USB parent and warns in
  `dmesg` rather than failing — which will look like `ddcutil` silently not
  detecting anything, so check `dmesg` before assuming the driver is broken.
- Running this module concurrently with other tools that talk to the same
  bridge (vendor ISP tools, custom scripts) will corrupt both sides' traffic.
  There's one bus; pick one owner.
- `MODULE_SOFTDEP` references `ddcci`, which is optional and not required
  for the documented (EDID + `parent_pci`) configuration.

## Uninstall

```bash
sudo ./install.sh remove
```

## Contributing

Reports of this working (or not) on other VL822-based monitors, other
docks, or non-Arch distributions are useful — please include `lsusb -d
2109:8886 -v`, `dmesg | grep -i vl822`, and your `ddcutil detect --verbose`
output.

Pull requests welcome, particularly around board/vendor detection if this
turns out to apply more broadly than one monitor family.

## Disclaimer

This project is an independent reverse-engineering effort and is not
affiliated with, endorsed by, or supported by Dough, Eve, or VIA Labs. It
communicates with your monitor's firmware over an undocumented vendor
protocol; while everything here is read-only or matches documented DDC/CI
semantics, use is at your own risk. This driver does not write to flash.

## License

GPL-2.0, matching the kernel's module licensing requirements. See
[LICENSE](LICENSE).
