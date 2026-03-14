#!/bin/bash
# Сборка OpenWrt для Securifi Almond 3S
# Использование: ./build-almond-3s.sh [clean]
set -e
cd "$(dirname "$0")"

if [ "$1" = "clean" ]; then
    echo "=== Полная очистка ==="
    make dirclean
fi

echo "=== Feeds ==="
./scripts/feeds update -a
./scripts/feeds install -a

echo "=== Конфигурация ==="
cat > .config << "CONF"
CONFIG_TARGET_ramips=y
CONFIG_TARGET_ramips_mt7621=y
CONFIG_TARGET_ramips_mt7621_DEVICE_securifi_almond-3s=y

# Ядро: /dev/mem для GPIO дисплея
CONFIG_KERNEL_DEVMEM=y

# LCD дисплей ILI9340X
CONFIG_PACKAGE_kmod-lcd-gpio=y

# I2C тачскрин SX8650
CONFIG_PACKAGE_kmod-i2c-core=y
CONFIG_PACKAGE_kmod-i2c-mt7621=y
CONFIG_PACKAGE_i2c-tools=y

# LTE модем
CONFIG_PACKAGE_kmod-usb3=y
CONFIG_PACKAGE_kmod-usb-net-qmi-wwan=y
CONFIG_PACKAGE_kmod-usb-serial=y
CONFIG_PACKAGE_kmod-usb-serial-option=y
CONFIG_PACKAGE_kmod-usb-net-cdc-mbim=y
CONFIG_PACKAGE_uqmi=y

# VPN
CONFIG_PACKAGE_openvpn-openssl=y
CONFIG_PACKAGE_luci-app-openvpn=y
CONFIG_PACKAGE_wireguard-tools=y
CONFIG_PACKAGE_kmod-wireguard=y
CONFIG_PACKAGE_luci-proto-wireguard=y

# DNS
CONFIG_PACKAGE_https-dns-proxy=y
CONFIG_PACKAGE_luci-app-https-dns-proxy=y

# LuCI
CONFIG_PACKAGE_luci=y
CONFIG_PACKAGE_luci-ssl=y
CONFIG_PACKAGE_luci-i18n-base-ru=y

# Утилиты
CONFIG_PACKAGE_htop=y
CONFIG_PACKAGE_nano=y
CONFIG_PACKAGE_openssh-sftp-server=y
CONFIG_PACKAGE_curl=y
CONFIG_PACKAGE_tcpdump=y
CONF

make defconfig

echo "=== Сборка ($(nproc) ядер) ==="
make -j$(nproc) V=s 2>&1 | tee build.log

echo "=== Результат ==="
ls -lh bin/targets/ramips/mt7621/*almond*sysupgrade* 2>/dev/null
ls -lh bin/targets/ramips/mt7621/*almond*initramfs* 2>/dev/null
find bin/ -name "*lcd*" 2>/dev/null
