# SPDX-License-Identifier: GPL-2.0
#
# Out-of-tree build of the EN75xx voice stack.
#
#   make -C /path/to/linux M=$PWD modules
#
# Module split, and why:
#   en75xx-pcm     the TDM/DMA engine; everything else is a client
#   en75xx-voice   /dev/en75xx-fxsN and the line registry
#   en75xx-zsi     ZSI transport (Le9642 and friends)
#   en75xx-isi-spi ISI/CSI transport, exposed as a spi_controller
#   en75xx-slic-*  one pure GPL-2.0 driver per SLIC family

obj-m += en75xx-lec.o
obj-m += en75xx-pcm.o
obj-m += en75xx-voice.o
obj-m += en75xx-zsi.o
obj-m += en75xx-isi-spi.o
obj-m += en75xx-slic-le9642.o
obj-m += en75xx-slic-le89xx.o
obj-m += en75xx-slic-si3219x.o
obj-m += en75xx-slic-dxs.o

en75xx-lec-objs            := ../vendor/oslec/echo.o

en75xx-pcm-objs            := en75xx_pcm.o
en75xx-voice-objs          := en75xx_voice_core.o
en75xx-zsi-objs            := en75xx_zsi.o
en75xx-isi-spi-objs        := en75xx_isi_spi.o
en75xx-slic-le9642-objs    := en75xx_slic_le9642.o en75xx_le96xx_fw.o
en75xx-slic-le89xx-objs    := en75xx_slic_le89xx.o en75xx_le96xx_fw.o
en75xx-slic-si3219x-objs   := en75xx_slic_si3219x.o en75xx_proslic_fw.o
en75xx-slic-dxs-objs       := en75xx_slic_dxs.o

ccflags-y += -I$(src)/../vendor/oslec
ccflags-y += -I$(src)/../include
