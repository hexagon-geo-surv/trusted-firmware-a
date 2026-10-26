/*
 * Copyright (c) 2026, Qualcomm Technologies, Inc. and/or its subsidiaries.
 *
 * SPDX-License-Identifier: BSD-3-Clause
 *
 * GPU GX GDSC power sequences of the bruin SoCs, built against the chipset's
 * clock_hwio.h.
 */

#include <errno.h>
#include <stdbool.h>

#include <arch_helpers.h>
#include "bruin_clock.h"
#include "clock_hwio.h"
#include <common/debug.h>
#include <drivers/delay_timer.h>
#include <drivers/qti/clock/clock_driver.h>
#include <lib/mmio.h>

#define CLOCK_STEP_DELAY_US	1U

static struct clock_power_domain_desc gpu_gx_gdsc = {
	.gdscr_addr = GPUCC_GPU_CC_GX_GDSCR,
};

/* The TZ vote register has the CBCR CLK_ENABLE and CLK_OFF fields. */
static struct clock_desc gpu_smmu_clk = {
	.cbcr_addr = GCC_TZ_VOTE_GPU_SMMU_CLK,
};

static int clock_enable_gpu_gx_gdsc(void)
{
	mmio_setbits_32(GPUCC_GPU_CC_GX_BCR, GPUCC_GPU_CC_GX_BCR_BLK_ARES_BMSK);
	dsb();
	udelay(CLOCK_STEP_DELAY_US);
	mmio_clrbits_32(GPUCC_GPU_CC_GX_BCR, GPUCC_GPU_CC_GX_BCR_BLK_ARES_BMSK);
	dsb();

	mmio_setbits_32(GPUCC_GPU_CC_GX_DOMAIN_MISC,
			GPUCC_GPU_CC_GX_DOMAIN_MISC_GPU_GX_GMEM_RESET_BMSK);
	dsb();
	udelay(CLOCK_STEP_DELAY_US);
	mmio_clrbits_32(GPUCC_GPU_CC_GX_DOMAIN_MISC,
			GPUCC_GPU_CC_GX_DOMAIN_MISC_GPU_GX_GMEM_RESET_BMSK);
	dsb();

	mmio_clrbits_32(GPUCC_GPU_CC_GX_DOMAIN_MISC,
			GPUCC_GPU_CC_GX_DOMAIN_MISC_GPU_GX_GMEM_CLAMP_IO_BMSK);
	dsb();

	clock_hal_enable_power_domain(&gpu_gx_gdsc);
	if (clock_hal_wait_for_power_domain_on(&gpu_gx_gdsc) != 0) {
		WARN("Clock: GPU GX GDSC power-up timed out\n");
		return -ETIMEDOUT;
	}

	return 0;
}

/* Power the GPU GX domain for the boot-time GPU SMMU setup. */
int bruin_clock_gpu_init(void)
{
	/* Accesses to the GPU SMMU registers hang without its clock. */
	clock_hal_set_clock(&gpu_smmu_clk, true);
	if (clock_hal_wait_for_clock_on(&gpu_smmu_clk) != 0) {
		ERROR("Clock: GPU SMMU clock stays off\n");
		return -ETIMEDOUT;
	}

	if (clock_enable_gpu_gx_gdsc() != 0) {
		ERROR("Clock: GPU GX GDSC enable failed\n");
		return -ETIMEDOUT;
	}

	/*
	 * Keep the GDSC votes working and retain the GPU state, which holds
	 * the GPU SMMU registers, across power collapse.
	 */
	clock_hal_gdsc_retain(GPUCC_GPU_CC_TZ_GDSC_CTRL_GPU_CX);
	clock_hal_gdsc_retain(GPUCC_GPU_CC_TZ_GDSC_CTRL_GPU_GX);

	return 0;
}

void bruin_clock_gpu_gdsc_disable(void)
{
	clock_hal_disable_power_domain(&gpu_gx_gdsc);
	if (clock_hal_wait_for_power_domain_off(&gpu_gx_gdsc) != 0) {
		WARN("Clock: GPU GX GDSC power-down timed out\n");
	}

	mmio_setbits_32(GPUCC_GPU_CC_GX_DOMAIN_MISC,
			GPUCC_GPU_CC_GX_DOMAIN_MISC_GPU_GX_GMEM_CLAMP_IO_BMSK);

	if (gpu_smmu_clk.tfa_enabled) {
		clock_hal_set_clock(&gpu_smmu_clk, false);
	}
}
