/*
 * Copyright (c) 2026, Qualcomm Technologies, Inc. and/or its subsidiaries.
 *
 * SPDX-License-Identifier: BSD-3-Clause
 *
 * TF-A clock driver back-end for shikra: image init hooks.
 */

#include <stddef.h>
#include <stdint.h>

#include "bruin_clock.h"
#include "clock_hwio.h"
#include <drivers/qti/chipinfo/chipinfo.h>
#include <drivers/qti/clock/clock.h>
#include <drivers/qti/clock/clock_cfg.h>
#include <drivers/qti/clock/clock_driver.h>
#include <lib/mmio.h>
#include <lib/utils_def.h>

/* Secure GDSC controls not tied to a part chipinfo reports. */
static const uintptr_t shikra_tz_gdscs[] = {
	GCC_TZ_USB30_PRIM_SGDSCR,
	GCC_TZ_USB20_SGDSCR,
};

int clock_init_image(struct clock_drv_ctxt *drv_ctxt)
{
	size_t i;
	int ret;

	(void)drv_ctxt;

	/* Enable clocks required for init. */
	ret = clock_group_enable(CLOCK_GROUP_INIT);
	if (ret != 0) {
		return ret;
	}

	ret = clock_group_enable(CLOCK_GROUP_QDSS);
	if (ret != 0) {
		return ret;
	}

	/*
	 * SPDM is moved inside QDSS block, it will be configured as a QDSS
	 * slave. gcc_qdss_cfg_ahb_clk is a replacement of
	 * gcc_spdm_cfg_ahb_clk.
	 */
	mmio_setbits_32(GCC_APCS_TZ_CLOCK_BRANCH_ENA_VOTE,
			GCC_APCS_TZ_CLOCK_BRANCH_ENA_VOTE_QDSS_CFG_AHB_CLK_ENA_BMSK);

	/*
	 * A part chipinfo reports disabled is not clocked by the init group
	 * and has no SMMU state to retain.
	 */
	if (!chipinfo_is_part_disabled(CHIPINFO_PART_GPU, 0U)) {
		ret = bruin_clock_gpu_init();
		if (ret != 0) {
			return ret;
		}
	}
	if (!chipinfo_is_part_disabled(CHIPINFO_PART_CAMERA, 0U)) {
		clock_hal_sgdscr_retain(GCC_TZ_CAMSS_TOP_SGDSCR);
	}
	if (!chipinfo_is_part_disabled(CHIPINFO_PART_DISPLAY, 0U)) {
		clock_hal_gdsc_retain(DISP_CC_TZ_MDSS_CORE_GDSC_SW_CTL);
	}

	bruin_clock_mem_core_init();

	for (i = 0U; i < ARRAY_SIZE(shikra_tz_gdscs); i++) {
		clock_hal_sgdscr_retain(shikra_tz_gdscs[i]);
	}

	return 0;
}

int clock_post_init_image(struct clock_drv_ctxt *drv_ctxt)
{
	int ret;

	(void)drv_ctxt;

	bruin_clock_boot_imem_release();

	/* Restore clocks enabled during init to their original state. */
	if (!chipinfo_is_part_disabled(CHIPINFO_PART_GPU, 0U)) {
		bruin_clock_gpu_gdsc_disable();
	}

	ret = clock_group_disable(CLOCK_GROUP_QDSS);
	if (ret != 0) {
		return ret;
	}

	return clock_group_disable(CLOCK_GROUP_INIT);
}
