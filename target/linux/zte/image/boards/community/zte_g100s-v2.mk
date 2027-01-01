# SPDX-License-Identifier: GPL-2.0-only
#
# ZTE ZXEN G100S HW V2.0 (G100S-XG, vid=101, FTTR Wi-Fi 6 enterprise gateway):
#  - ZX279133 (133s, dual Cortex-A53, capped <= 1.2 GHz), 512 MiB DDR3
#    (dedicated 32 MiB Wi-Fi WOE offload @ 0x93000000), GigaDevice 256 MiB
#    SPI-NAND (128 KiB PEB, 2048 B page, 128 B OOB, 8-bit on-die ECC):
#    16 MiB raw FIT kernel @ 0x01700000 + 216 MiB shared dynamic UBI
#    @ 0x02700000 + 1 MiB bbt_reserved @ 0x0ff00000 RO (preserving first
#    23 MiB OEM u-boot/u-boot-env/others/parameter tags/wlan/usercfg/dbus RO).
#  - 1x 2.5G RTL8226B/RTL8221B-VB-CG (MDIO0 PHY1, gpio1.0 reset, ZX279201
#    companion UNI57) + 3x 1G GE + USB + Upstream GN28L96 + Downstream FTTR
#    UX3326 (i2c-fttr-bob 0x60).
#  - MediaTek MT7916 DBDC Wi-Fi 6 (dual PCIe 14c3:790a + 14c3:7906, JFFS2
#    "wlan" /caldata 0x7916) via native mac80211/mt76 (kmod-mt7915e) + 16B WOE.
#
# Persistent nand-ubi profile: builds both initramfs.itb and
# squashfs-sysupgrade.bin (sysupgrade-tar). KERNEL_SIZE 15360k reserves 1 MiB
# (8 PEBs) for bad blocks inside the 16 MiB kernel partition.

define Device/zte_g100s-v2
  $(Device/zte-xgpon-onu-nand-ubi)
  DEVICE_VENDOR := ZTE
  DEVICE_MODEL := ZXEN G100S
  DEVICE_VARIANT := V2.0
  DEVICE_DTS := zx279133-zte-g100s-v2
  KERNEL_SIZE := 15360k
  DEVICE_PACKAGES += \
	kmod-zte-zx279201 \
	kmod-mt7915e \
	kmod-mt7916-firmware \
	kmod-zte-nnp-wed \
	zte-nnp-wed-diag \
	wpad-openssl \
	iw \
	iwinfo \
	zte-wlan-caldata \
	zte-fttrd \
	luci-app-zte-fttr
  SUPPORTED_DEVICES := zte,g100s-v2 zte,zxen-g100s-v2
endef
TARGET_DEVICES += zte_g100s-v2
