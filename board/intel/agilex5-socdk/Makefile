#
# Copyright (C) 2025 Altera Corporation <www.altera.com>
#
# SPDX-License-Identifier:	GPL-2.0
#

obj-y	:= socfpga.o

ifndef CONFIG_XPL_BUILD
obj-$(CONFIG_OF_SYSTEM_SETUP) += phy_address.o
obj-$(CONFIG_OF_BOARD_SETUP) += qspi.o
endif
