/*
 * Copyright (c) 2026, MediaTek Inc. All rights reserved.
 *
 * SPDX-License-Identifier: BSD-3-Clause
 */

#ifndef GPUEB_HELPER_H
#define GPUEB_HELPER_H

#include <stdbool.h>
#include <stdint.h>

#include <lib/utils_def.h>

/*
 * SMC ops of MTK_SIP_KERNEL_GPUEB_CONTROL (SiP function ID 0x530), selected by
 * x1. The values are ABI shared with the NS GPUEB driver and must not change.
 * Values 1..5 and 8 are reserved; any op not listed here is rejected.
 */
enum gpueb_smc_op {
	/* Arm the GPUEB watchdog for a coredump. Re-arms GPR6 first. */
	GPUEB_SMC_OP_TRIGGER_WDT	= 0,
	/*
	 * MFG0 power on / off through GHPM. On: power up, wait for GPUEB to
	 * resume and check GPR6. Off: re-arm GPR6, ask GPUEB to suspend over
	 * IPI_ID_SLEEP (x2 = enum mfg0_off_state) and wait for MFG0 to go down;
	 * returns -EBUSY (MTK_SIP_E_LOCK_FAIL) if the sleep pin is not drained
	 * yet, for the caller to retry.
	 */
	GHPM_SWWA_SMC_OP_MFG0_ON	= 6,
	GHPM_SWWA_SMC_OP_MFG0_OFF	= 7,
	/* Check GPR6 against the carveout, see gpueb_resv_pfn_verify() */
	GPUEB_SMC_OP_VERIFY_RESV_PFN	= 9,
	/*
	 * Mailbox send. An SMC carries three argument registers while a pin can
	 * be 9 slots wide, so the payload is staged first, see gpueb_ipi.h:
	 *
	 *   IPI_STAGE     x2 = first slot, x3 = slots n,n+1, x4 = slots n+2,n+3
	 *   IPI_SEND      x2 = chan_id,    x3 = nr_slots
	 *   IPI_TS_UPDATE x2 = header,     x3 = tick, x4 = ts
	 *
	 * Only the send direction is handled; receive stays with the caller.
	 */
	GPUEB_SMC_OP_IPI_STAGE		= 10,
	GPUEB_SMC_OP_IPI_SEND		= 11,
	GPUEB_SMC_OP_IPI_TS_UPDATE	= 12,
	/*
	 * Read-only status query. Answered even if gpueb_init() failed and
	 * without touching MFG0, so a caller can tell whether this driver is
	 * present and usable:
	 *
	 *   a0 = MTK_SIP_E_SUCCESS
	 *   a1 = GPUEB_STATUS_* bits
	 *   a2 = raw DEVAPC_GPU_AO1_SYS0_D0_APC_0, for debugging
	 */
	GPUEB_SMC_OP_GET_STATUS		= 13,
};

/* GPUEB_SMC_OP_GET_STATUS a1 bits */
#define GPUEB_STATUS_READY		BIT(0)	/* gpueb_init() succeeded */
#define GPUEB_STATUS_DEVAPC_LOCKED	BIT(1)	/* shared page not NS-writable */

/* MFG0 power state */
enum mfg0_pwr_sta {
	MFG0_PWR_OFF = 0,
	MFG0_PWR_ON  = 1,
};

/*
 * Return the MFG0 MTCMOS state: on only when both power acks are set.
 */
enum mfg0_pwr_sta gpueb_mfg0_pwr_sta(void);

#endif /* GPUEB_HELPER_H */
