# SPDX-License-Identifier: GPL-2.0-only
ccflags-y += -I$(src) -I$(src)/inc -DDSP_TRACE_INCLUDE_PATH=.

obj-$(CONFIG_QCOM_FASTRPC_CAF) += frpc-adsprpc.o
frpc-adsprpc-y := fastrpc.o fastrpc_rpmsg.o
