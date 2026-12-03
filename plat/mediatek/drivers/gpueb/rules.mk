#
# Copyright (c) 2026, MediaTek Inc. All rights reserved.
#
# SPDX-License-Identifier: BSD-3-Clause
#

LOCAL_DIR := $(call GET_LOCAL_DIR)

MODULE := gpueb_${MTK_SOC}

PLAT_INCLUDES += -I${LOCAL_DIR}
PLAT_INCLUDES += -I${LOCAL_DIR}/${MTK_SOC}

LOCAL_SRCS-${CONFIG_MTK_GPUEB} := ${LOCAL_DIR}/gpueb.c
LOCAL_SRCS-${CONFIG_MTK_GPUEB} += ${LOCAL_DIR}/gpueb_ipi.c

$(eval $(call MAKE_MODULE,$(MODULE),$(LOCAL_SRCS-y),$(MTK_BL)))
