# SPDX-License-Identifier: GPL-2.0-only
#
# uvoice-en75xx: OpenWrt integration package wiring uvoice + libudsp to
# EcoNet/Airoha EN75xx/AN75xx kernel FXS drivers (/dev/en75xx-fxsN).
#
include $(TOPDIR)/rules.mk

PKG_NAME:=uvoice-en75xx
PKG_VERSION:=1.0.0
PKG_RELEASE:=1
PKG_LICENSE:=GPL-2.0-only
PKG_MAINTAINER:=Sirherobrine23

include $(INCLUDE_DIR)/package.mk

define Package/uvoice-en75xx
  SECTION:=net
  CATEGORY:=Network
  SUBMENU:=Telephony
  TITLE:=uvoice/libudsp configuration for EN75xx FXS lines
  DEPENDS:=+uvoice +libudsp +udsp-slic-en75xx +kmod-en75xx-pcm
endef

define Package/uvoice-en75xx/description
  Configures uvoice and libudsp to use the en75xx TDM backend and
  udsp-slic-en75xx.so SLIC plug-in over /dev/en75xx-fxsN on EcoNet/Airoha
  EN75xx/AN75xx platforms.
endef

define Build/Compile
endef

define Package/uvoice-en75xx/install
	$(INSTALL_DIR) $(1)/etc/uci-defaults
	$(INSTALL_BIN) ./files/99-uvoice-en75xx $(1)/etc/uci-defaults/99-uvoice-en75xx
endef

$(eval $(call BuildPackage,uvoice-en75xx))
