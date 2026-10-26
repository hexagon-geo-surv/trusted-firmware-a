/*
 * Copyright (c) 2026, Qualcomm Technologies, Inc. and/or its subsidiaries.
 *
 * SPDX-License-Identifier: BSD-3-Clause
 *
 * Memory core and boot IMEM sequences of the bruin SoCs, built against the
 * chipset's clock_hwio.h.
 */

#include "bruin_clock.h"
#include "clock_hwio.h"
#include <drivers/delay_timer.h>
#include <lib/mmio.h>

#define MSS_RESTART_DELAY_US	200U

void bruin_clock_mem_core_init(void)
{
	/*
	 * SWA: Apps MMU_TCU is voted by SREG_PSCBC, not a GDSC, so a
	 * CLK_DISABLE from GCC would otherwise collapse the TCU memory along
	 * with the clock; keep it force-retained across VDDmin entry/exit.
	 */
	mmio_setbits_32(GCC_MMU_TCU_CBCR,
			GCC_MMU_TCU_CBCR_FORCE_MEM_CORE_ON_BMSK);

	/* Turn off the memcore for this otherwise-unused clock. */
	mmio_clrbits_32(GCC_BOOT_ROM_AHB_CBCR,
			GCC_BOOT_ROM_AHB_CBCR_FORCE_MEM_CORE_ON_BMSK);
}

/* Release the boot IMEM once TF-A no longer needs it. */
void bruin_clock_boot_imem_release(void)
{
	/* BOOT_IMEM is no longer required by TF-A. */
	mmio_setbits_32(TCSR_BOOT_IMEM_DISABLE,
			TCSR_BOOT_IMEM_DISABLE_BOOT_IMEM_DISABLE_BMSK);

	/*
	 * Restore the MSS Q6 RCG XO input to actually be XO and disable the
	 * AXIS2 clock since it's no longer required to be used as IMEM.
	 */
	mmio_clrbits_32(GCC_MSS_Q6SS_BOOT_GPLL0_MUXR,
			GCC_MSS_Q6SS_BOOT_GPLL0_MUXR_MUX_SEL_BMSK);
	mmio_clrbits_32(GCC_MSS_AXIS2_CBCR, GCC_MSS_AXIS2_CBCR_CLK_ENABLE_BMSK);

	/*
	 * Reset the modem after disabling BOOT_IMEM, since otherwise modem will
	 * generate a bus error on MEMNOC.
	 */
	mmio_write_32(GCC_MSS_RESTART, 1U);
	udelay(MSS_RESTART_DELAY_US);
	mmio_write_32(GCC_MSS_RESTART, 0U);
}
