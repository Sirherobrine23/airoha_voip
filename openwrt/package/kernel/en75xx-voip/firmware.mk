#
# Firmware blobs for the EN75xx voice stack.
#
# Included from the kmod Makefile; kept separate so the blob list does
# not clutter the module definitions.
#
define Package/en75xx-proslic-firmware
  SECTION:=firmware
  CATEGORY:=Firmware
  TITLE:=ProSLIC DSP patches and presets for EN75xx FXS
  DEPENDS:=+kmod-en75xx-slic-si3219x
endef

define Package/en75xx-proslic-firmware/description
 DSP patch and preset config images for Skyworks/Silicon Labs ProSLIC
 families (Si3217x, Si3218x, Si3219x, Si3226x, Si3228x), converted by
 tools/proslic-patch2fw.py and tools/proslic-cfg2fw.py. The driver selects
 blobs by chipset, revision and BOM variant.
endef

define Package/en75xx-proslic-firmware/install
	$(INSTALL_DIR) $(1)/lib/firmware/en75xx/proslic
	$(INSTALL_DATA) $(EN75XX_VOIP_SOURCE_DIR)/firmware/proslic/*.fw \
		$(1)/lib/firmware/en75xx/proslic/
endef

define Package/en75xx-zarlink-firmware
  SECTION:=firmware
  CATEGORY:=Firmware
  TITLE:=Zarlink/Microsemi VE886/VE890 profile blobs for EN75xx FXS
endef

define Package/en75xx-zarlink-firmware/description
 External profile blobs (LE96XXPF v1) for Zarlink/Microsemi VE886
 (Le9622/Le9641/Le9642/Le9651/Le9652/Le9662/ZL88601/ZL88801) and VE890
 (Le89116/Le89156/Le89316) SLICs, converted by tools/zarlink-profile2fw.py.
endef

define Package/en75xx-zarlink-firmware/install
	$(INSTALL_DIR) $(1)/lib/firmware/en75xx/zarlink
	$(INSTALL_DATA) $(EN75XX_VOIP_SOURCE_DIR)/firmware/zarlink/*.fw \
		$(1)/lib/firmware/en75xx/zarlink/
endef

define Package/en75xx-dxs-firmware
  SECTION:=firmware
  CATEGORY:=Firmware
  TITLE:=MaxLinear DUSLIC-XS firmware
endef

define Package/en75xx-dxs-firmware/description
 PRAM patch and BBD coefficient blobs for the PEF32001/PEF32002. The
 adapter requires explicit board-selected PRAM and BBD images in voice
 mode. The bundled PRAM targets Nokia G-240G-E.
endef

define Package/en75xx-dxs-firmware/install
	$(INSTALL_DIR) $(1)/lib/firmware/airoha-voice
	$(INSTALL_DATA) $(EN75XX_VOIP_SOURCE_DIR)/firmware/dxs/DXS_FW.bin $(1)/lib/firmware/airoha-voice/
	$(INSTALL_DATA) $(EN75XX_VOIP_SOURCE_DIR)/firmware/dxs/DXS_BBD.bin $(1)/lib/firmware/airoha-voice/
	if [ -f $(EN75XX_VOIP_SOURCE_DIR)/firmware/dxs/DXS_BBD_IBB12.bin ]; then \
		$(INSTALL_DATA) $(EN75XX_VOIP_SOURCE_DIR)/firmware/dxs/DXS_BBD_IBB12.bin $(1)/lib/firmware/airoha-voice/; \
	fi
	if [ -f $(EN75XX_VOIP_SOURCE_DIR)/firmware/dxs/DXS_FW_mitrastar.bin ]; then \
		$(INSTALL_DATA) $(EN75XX_VOIP_SOURCE_DIR)/firmware/dxs/DXS_FW_mitrastar.bin $(1)/lib/firmware/airoha-voice/; \
	fi
	$(INSTALL_DIR) $(1)/lib/firmware/voice
	$(LN) /lib/firmware/airoha-voice/DXS_FW.bin \
		$(1)/lib/firmware/voice/dxs_firmware.bin
	$(LN) /lib/firmware/airoha-voice/DXS_BBD.bin \
		$(1)/lib/firmware/voice/dxs_bbd.bin
endef
