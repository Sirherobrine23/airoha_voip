#
# EN75xx voice stack (PCM/TDM + FXS SLIC drivers) for OpenWrt.
#
include $(TOPDIR)/rules.mk

PKG_NAME:=en75xx-voip
PKG_RELEASE:=5
PKG_LICENSE:=GPL-2.0-only
PKG_MAINTAINER:=Sirherobrine23

include $(INCLUDE_DIR)/kernel.mk
include $(INCLUDE_DIR)/package.mk

# The package can be consumed in two ways:
#  1. tools/install-openwrt.sh copies src/include/vendor/firmware here; or
#  2. the repository itself is used as an OpenWrt src-link feed.
#
# In the second case GNU make resolves the package/feeds symlink before setting
# CURDIR, so walking four directories up from this Makefile reaches the project
# root (openwrt/package/kernel/en75xx-voip -> project root).
EN75XX_VOIP_SOURCE_DIR:=$(if $(wildcard $(CURDIR)/src/Makefile),$(CURDIR),$(realpath $(CURDIR)/../../../..))

include ./firmware.mk

define KernelPackage/en75xx-lec
  SUBMENU:=Voice over IP
  TITLE:=OSLEC line echo canceller
  DEPENDS:=@TARGET_econet||TARGET_airoha
  FILES:=$(PKG_BUILD_DIR)/en75xx-lec.ko
  AUTOLOAD:=$(call AutoLoad,49,en75xx-lec)
endef

define KernelPackage/en75xx-pcm
  SUBMENU:=Voice over IP
  TITLE:=EcoNet/Airoha EN75xx PCM/TDM controller
  DEPENDS:=@TARGET_econet||TARGET_airoha +kmod-en75xx-lec
  FILES:= \
	$(PKG_BUILD_DIR)/en75xx-pcm.ko \
	$(PKG_BUILD_DIR)/en75xx-voice.ko
  AUTOLOAD:=$(call AutoLoad,50,en75xx-pcm en75xx-voice)
endef

define KernelPackage/en75xx-pcm/description
 TDM engine behind the FXS ports on EN751221, EN7528 and EN7523, plus
 the /dev/en75xx-fxsN character device that carries 8 kHz 16-bit linear
 audio to userspace.
endef

define KernelPackage/en75xx-slic-serial
  SUBMENU:=Voice over IP
  TITLE:=EcoNet/Airoha EN75xx ISI/CSI/ZSI SLIC transports
  DEPENDS:=+kmod-en75xx-pcm
  FILES:= \
	$(PKG_BUILD_DIR)/en75xx-isi-spi.ko \
	$(PKG_BUILD_DIR)/en75xx-zsi.ko
  AUTOLOAD:=$(call AutoLoad,51,en75xx-isi-spi en75xx-zsi)
endef

define KernelPackage/en75xx-slic-serial/description
 Shared serial transport for SLIC control protocols multiplexed over the
 EN75xx PCM wrapper. It supports Skyworks ISI, MaxLinear/Lantiq CSI and
 EN751221/EN7523 CSI; the framing is described by the controller compatible.
endef

define KernelPackage/en75xx-slic-le9642
  SUBMENU:=Voice over IP
  TITLE:=Zarlink/Microsemi VE886 (Le96xx/ZL88xxx) FXS (ZSI/SPI)
  DEPENDS:=+kmod-en75xx-pcm +kmod-en75xx-slic-serial +en75xx-zarlink-firmware
  FILES:=$(PKG_BUILD_DIR)/en75xx-slic-le9642.ko
  AUTOLOAD:=$(call AutoLoad,52,en75xx-slic-le9642)
endef

define KernelPackage/en75xx-slic-le9642/description
 Pure GPL-2.0 Zarlink/Microsemi VE886/VP886/VP887 SLIC driver (Le9622,
 Le9641, Le9642, Le9651, Le9652, Le9662, ZL88601, ZL88801) over ZSI or
 SPI. Loads external profile firmware blobs via request_firmware() and
 exposes hook, ring, faults and linefeed through /dev/en75xx-fxsN.
endef

define KernelPackage/en75xx-slic-le89xx
  SUBMENU:=Voice over IP
  TITLE:=Zarlink/Microsemi VE890 (Le89116/Le89156/Le89316) FXS (SPI)
  DEPENDS:=+kmod-en75xx-pcm +kmod-en75xx-slic-serial +en75xx-zarlink-firmware
  FILES:=$(PKG_BUILD_DIR)/en75xx-slic-le89xx.ko
  AUTOLOAD:=$(call AutoLoad,52,en75xx-slic-le89xx)
endef

define KernelPackage/en75xx-slic-le89xx/description
 Pure GPL-2.0 Zarlink/Microsemi VE890/VP890 SLIC driver (Le89116,
 Le89156, Le89316) over SPI. Loads external profile firmware blobs via
 request_firmware() and exposes hook, ring, faults and linefeed through
 /dev/en75xx-fxsN.
endef

define KernelPackage/en75xx-slic-si3219x
  SUBMENU:=Voice over IP
  TITLE:=Skyworks/SiLabs ProSLIC (Si3217x/18x/19x/26x/28x) FXS (SPI/ISI)
  DEPENDS:=+kmod-en75xx-pcm +kmod-en75xx-slic-serial +en75xx-proslic-firmware
  FILES:=$(PKG_BUILD_DIR)/en75xx-slic-si3219x.ko
  AUTOLOAD:=$(call AutoLoad,52,en75xx-slic-si3219x)
endef

define KernelPackage/en75xx-slic-si3219x/description
 Pure GPL-2.0 Skyworks/Silicon Labs ProSLIC FXS driver (Si3217x, Si3218x,
 Si3219x, Si3226x, Si3228x — 1-ch and 2-ch) over SPI/ISI. Loads external
 DSP patch and preset config blobs via request_firmware() and exposes
 hook, ring, tone, faults and linefeed through /dev/en75xx-fxsN.
endef

define KernelPackage/en75xx-slic-dxs
  SUBMENU:=Voice over IP
  TITLE:=MaxLinear PEF32001/PEF32002 DUSLIC-XS FXS (SPI/CSI)
  DEPENDS:=+kmod-en75xx-pcm +kmod-en75xx-slic-serial +en75xx-dxs-firmware
  FILES:=$(PKG_BUILD_DIR)/en75xx-slic-dxs.ko
  AUTOLOAD:=$(call AutoLoad,52,en75xx-slic-dxs)
endef

define KernelPackage/en75xx-slic-dxs/description
 Pure GPL-2.0 MaxLinear PEF32001/PEF32002 (DUSLIC-XS) FXS driver over
 SPI/CSI. Supports all DC-DC topologies via Device Tree and loads external
 DXS_FW.bin and DXS_BBD.bin blobs via request_firmware().
endef

define Build/Prepare
	test -f $(EN75XX_VOIP_SOURCE_DIR)/src/Makefile || \
		{ echo "EN75xx VoIP source tree not found: $(EN75XX_VOIP_SOURCE_DIR)" >&2; exit 1; }
	mkdir -p $(PKG_BUILD_DIR) $(PKG_BUILD_DIR)/../include $(PKG_BUILD_DIR)/../vendor/oslec
	$(CP) $(EN75XX_VOIP_SOURCE_DIR)/src/. $(PKG_BUILD_DIR)/
	$(CP) $(EN75XX_VOIP_SOURCE_DIR)/include/. $(PKG_BUILD_DIR)/../include/
	$(CP) $(EN75XX_VOIP_SOURCE_DIR)/vendor/oslec/. $(PKG_BUILD_DIR)/../vendor/oslec/
endef

define Build/Compile
	+$(KERNEL_MAKE) M=$(PKG_BUILD_DIR) modules
endef

$(eval $(call KernelPackage,en75xx-lec))
$(eval $(call KernelPackage,en75xx-pcm))
$(eval $(call KernelPackage,en75xx-slic-serial))
$(eval $(call KernelPackage,en75xx-slic-le9642))
$(eval $(call KernelPackage,en75xx-slic-le89xx))
$(eval $(call KernelPackage,en75xx-slic-si3219x))
$(eval $(call KernelPackage,en75xx-slic-dxs))
$(eval $(call BuildPackage,en75xx-proslic-firmware))
$(eval $(call BuildPackage,en75xx-zarlink-firmware))
$(eval $(call BuildPackage,en75xx-dxs-firmware))
