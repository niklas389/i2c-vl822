#!/bin/bash
# Install i2c-vl822 as a DKMS module.
#
#   sudo ./install.sh          install or reinstall
#   sudo ./install.sh remove   uninstall
set -euo pipefail

NAME=i2c-vl822
VER=0.4.3
SRC=/usr/src/${NAME}-${VER}
HERE="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"

[[ $EUID -eq 0 ]] || { echo "run as root" >&2; exit 1; }
command -v dkms >/dev/null || { echo "dkms is not installed (pacman -S dkms)" >&2; exit 1; }

remove() {
    if dkms status "${NAME}/${VER}" 2>/dev/null | grep -q .; then
        dkms remove "${NAME}/${VER}" --all || true
    fi
    rm -rf "${SRC}"
}

if [[ "${1:-install}" == "remove" ]]; then
    modprobe -r "${NAME}" 2>/dev/null || true
    remove
    rm -f /etc/modprobe.d/${NAME}.conf /etc/udev/rules.d/99-${NAME}.rules
    udevadm control --reload 2>/dev/null || true
    echo "removed"
    exit 0
fi

if [[ ! -d /usr/lib/modules/$(uname -r)/build ]] && [[ ! -d /lib/modules/$(uname -r)/build ]]; then
    echo "kernel headers for $(uname -r) are missing (pacman -S linux-headers)" >&2
    exit 1
fi

remove

install -d "${SRC}"
install -m 0644 "${HERE}/i2c-vl822.c" "${HERE}/Makefile" "${HERE}/dkms.conf" "${SRC}/"

dkms add -m "${NAME}" -v "${VER}"
dkms build -m "${NAME}" -v "${VER}"
dkms install -m "${NAME}" -v "${VER}"

install -D -m 0644 "${HERE}/modprobe-i2c-vl822.conf" /etc/modprobe.d/${NAME}.conf
install -D -m 0644 "${HERE}/99-i2c-vl822.rules" /etc/udev/rules.d/99-${NAME}.rules
udevadm control --reload 2>/dev/null || true

modprobe i2c-dev 2>/dev/null || true
modprobe "${NAME}"

echo
echo "installed. Bound devices:"
ls -l /sys/bus/usb/drivers/${NAME}/ 2>/dev/null | grep -- '->' || echo "  (none - is the monitor's USB hub connected and set to 'Always on'?)"
echo
echo "I2C adapters:"
# with parent_pci set the adapter is named DPMST, so go by the probe message
dmesg 2>/dev/null | grep -o 'registered VL822 USB I2C bridge as .*' | sort -u \
    || echo "  (none; check dmesg | tail -20)"
