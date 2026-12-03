/*
 * Copyright (c) 2026, MediaTek Inc. All rights reserved.
 *
 * SPDX-License-Identifier: BSD-3-Clause
 */

#include <errno.h>
#include <stdbool.h>
#include <stdint.h>

#include <arch_helpers.h>
#include <common/debug.h>
#include <lib/cassert.h>
#include <lib/mmio.h>
#include <lib/mmio_poll.h>
#include <lib/spinlock.h>
#include <lib/utils_def.h>
#include <smccc_helpers.h>

#include "gpueb_helper.h"
#include "gpueb_ipi.h"
#include "gpueb_reg.h"
#include <lib/mtk_init/mtk_init.h>
#include <lpm_v2/mt_lp_api.h>
#include <mtk_mmap_pool.h>
#include <mtk_sip_svc.h>

#define MODULE_TAG	"[GPUEB]"

/*
 * MFG_RPC, MFG_VCORE_AO_CONFIG, the GPUEB cfgreg bank and the GPUEB SRAM GPR
 * window all sit outside MTK_DEV_RNG1, so they need their own mappings. CLK_CFG_6
 * and SPM_MFG0_PWR_CON are already covered by the platform wide MTK_DEV_RNG1
 * region. Of GPUEB SRAM only the GPR / mbox0 shared page is mapped; BL31 has no
 * business with the firmware image below it.
 */
static const mmap_region_t gpueb_mmap[] MTK_MMAP_SECTION = {
	MAP_REGION_FLAT(GPUEB_SHARED_PAGE, GPUEB_SHARED_PAGE_SIZE,
			MT_DEVICE | MT_RW | MT_SECURE),
	MAP_REGION_FLAT(GPUEB_CFGREG_PAGE, GPUEB_CFGREG_PAGE_SIZE,
			MT_DEVICE | MT_RW | MT_SECURE),
	MAP_REGION_FLAT(MFG_RPC_BASE, MFG_RPC_SIZE,
			MT_DEVICE | MT_RW | MT_SECURE),
	MAP_REGION_FLAT(MFG_VCORE_AO_CFG_BASE, MFG_VCORE_AO_CFG_SIZE,
			MT_DEVICE | MT_RW | MT_SECURE),
	MAP_REGION_FLAT(GPUEB_MBOX_REG_PAGE, GPUEB_MBOX_REG_PAGE_SIZE,
			MT_DEVICE | MT_RW | MT_SECURE),
	MAP_REGION_FLAT(DEVAPC_GPU_AO1_BASE, DEVAPC_GPU_AO1_SIZE,
			MT_DEVICE | MT_RO | MT_SECURE),
	{ 0 }
};
DECLARE_MTK_MMAP_REGIONS(gpueb_mmap);

enum mfg_mt8196_e2_con {
	MFG_MT8196_A0,
	MFG_MT8196_B0,
};

static enum mfg_mt8196_e2_con mfg_e2_con;
static spinlock_t gpueb_lock;
static bool gpueb_ready;

/*******************************************************************************
 * State helpers
 ******************************************************************************/
enum mfg0_pwr_sta gpueb_mfg0_pwr_sta(void)
{
	uint32_t val = mmio_read_32(MFG_RPC_MFG0_PWR_CON);

	return ((val & MFG0_PWR_ACK_BITS) == MFG0_PWR_ACK_BITS) ?
		MFG0_PWR_ON : MFG0_PWR_OFF;
}

/* GHPM / MFG power state, read under gpueb_lock and printed outside of it */
struct ghpm_info {
	uint32_t ghpm_ro[3];
	uint32_t mfg0_rpc_pwr_con;
	uint32_t mfg0_spm_pwr_con;
	uint32_t mfg1_pwr_con;
	uint32_t mfg2_pwr_con;
	uint32_t mfg37_pwr_con;
	uint32_t protect_en_sta;
	uint32_t slv_slp_prot_rdy;
	uint32_t sodi_emi;
	bool mfg0_on;
	/* Only valid when mfg0_on is set */
	uint32_t lp_state_gpr;
	uint32_t mdsp_cfg;
};

/* Snapshot the GHPM / MFG power state, with gpueb_lock held if NS can run */
static void gpueb_read_ghpm_info(struct ghpm_info *info)
{
	info->ghpm_ro[0] = mmio_read_32(MFG_GHPM_RO0_CON);
	info->ghpm_ro[1] = mmio_read_32(MFG_GHPM_RO1_CON);
	info->ghpm_ro[2] = mmio_read_32(MFG_GHPM_RO2_CON);
	info->mfg0_rpc_pwr_con = mmio_read_32(MFG_RPC_MFG0_PWR_CON);
	info->mfg0_spm_pwr_con = mmio_read_32(SPM_MFG0_PWR_CON);
	info->mfg1_pwr_con = mmio_read_32(MFG_RPC_MFG1_PWR_CON);
	info->mfg2_pwr_con = mmio_read_32(MFG_RPC_MFG2_PWR_CON);
	info->mfg37_pwr_con = mmio_read_32(MFG_RPC_MFG37_PWR_CON);
	info->protect_en_sta = mmio_read_32(MFGSYS_PROTECT_EN_STA_0);
	info->slv_slp_prot_rdy = mmio_read_32(MFG_RPC_SLV_SLP_PROT_RDY_STA);
	info->sodi_emi = mmio_read_32(MFG_SODI_EMI);

	/* GPUEB SRAM and cfgreg are only reachable while MFG0 is powered */
	info->mfg0_on = (gpueb_mfg0_pwr_sta() == MFG0_PWR_ON);
	if (!info->mfg0_on)
		return;

	info->lp_state_gpr = mmio_read_32(GPUEB_LP_STATE_GPR);
	info->mdsp_cfg = mmio_read_32(GPUEB_CFGREG_MDSP_CFG);
}

/* Print a snapshot taken by gpueb_read_ghpm_info(), no lock needed */
static void gpueb_print_ghpm_info(const struct ghpm_info *info)
{
	ERROR("%s: GHPM_RO0=0x%x GHPM_RO1=0x%x GHPM_RO2=0x%x\n", MODULE_TAG,
	      info->ghpm_ro[0], info->ghpm_ro[1], info->ghpm_ro[2]);
	ERROR("%s: MFG0_PWR_CON=0x%x/0x%x MFG1=0x%x MFG2=0x%x MFG37=0x%x\n",
	      MODULE_TAG, info->mfg0_rpc_pwr_con, info->mfg0_spm_pwr_con,
	      info->mfg1_pwr_con, info->mfg2_pwr_con, info->mfg37_pwr_con);
	ERROR("%s: PROTECT_EN_STA=0x%x SLV_SLP_PROT_RDY=0x%x SODI_EMI=0x%x\n",
	      MODULE_TAG, info->protect_en_sta, info->slv_slp_prot_rdy,
	      info->sodi_emi);

	if (!info->mfg0_on)
		return;

	ERROR("%s: LP_STATE_GPR=0x%x MDSP_CFG=0x%x\n", MODULE_TAG,
	      info->lp_state_gpr, info->mdsp_cfg);
}

/* Read and print in one go, for gpueb_init() where nothing else runs yet */
static void gpueb_dump_ghpm_info(void)
{
	struct ghpm_info info = { 0 };

	gpueb_read_ghpm_info(&info);
	gpueb_print_ghpm_info(&info);
}

/*******************************************************************************
 * coreboot -> GPUEB firmware handoff (GPR6 / GPUMPU_RSV_ADDR)
 *
 * That word programs the base of the region the GPUEB DMA master works on, but
 * it lives in the AP-writable part of the GPUEB shared-memory window, above the
 * TCM lock boundary. NS-EL1 can therefore rewrite it while GPUEB is running and
 * have the firmware pick the new value up on the next warm boot, pointing the
 * GPUEB master at memory of its choosing.
 *
 * arm() overwrites it with the PFN of the carveout BL31 knows about, discarding
 * anything NS wrote. verify() only reports, and is meant to run after a warm
 * boot to catch a value that got through.
 *
 * Both need MFG0 powered on to reach GPUEB SRAM, and return -EAGAIN otherwise.
 * verify() returns -EACCES when the PFN does not match.
 ******************************************************************************/
static int gpueb_resv_pfn_arm(void)
{
	uint32_t pfn;

	/* GPUEB SRAM is only reachable while MFG0 is powered */
	if (gpueb_mfg0_pwr_sta() != MFG0_PWR_ON)
		return -EAGAIN;

	pfn = mmio_read_32(GPUMPU_RSV_ADDR_GPR);
	if (pfn != GPUEB_RESV_MEM_PFN)
		ERROR("%s: GPUMPU_RSV_ADDR was 0x%x, expected 0x%x, restoring\n",
		      MODULE_TAG, pfn, GPUEB_RESV_MEM_PFN);

	mmio_write_32(GPUMPU_RSV_ADDR_GPR, GPUEB_RESV_MEM_PFN);

	/*
	 * Read back, which also waits for the write to complete: a write that
	 * does not stick means the shared window is not writable from EL3
	 * either, and silently continuing would leave the caller believing the
	 * handoff is sane.
	 */
	pfn = mmio_read_32(GPUMPU_RSV_ADDR_GPR);
	if (pfn != GPUEB_RESV_MEM_PFN) {
		ERROR("%s: failed to arm GPUMPU_RSV_ADDR, reads back 0x%x\n",
		      MODULE_TAG, pfn);
		return -EIO;
	}

	return 0;
}

static int gpueb_resv_pfn_verify(void)
{
	uint32_t pfn;

	if (gpueb_mfg0_pwr_sta() != MFG0_PWR_ON)
		return -EAGAIN;

	pfn = mmio_read_32(GPUMPU_RSV_ADDR_GPR);
	if (pfn != GPUEB_RESV_MEM_PFN) {
		ERROR("%s: GPUMPU_RSV_ADDR tampered: 0x%x != 0x%x\n",
		      MODULE_TAG, pfn, GPUEB_RESV_MEM_PFN);
		return -EACCES;
	}

	return 0;
}

/*******************************************************************************
 * GHPM sequencer
 ******************************************************************************/
static void ghpm_enable(bool enable)
{
	/*
	 * A0 gates the sequencer with MFG_GHPM_CFG0_CON[0]; B0 moved the enable
	 * into an RPC dummy register. Mirrors __ghpm_enable()/__ghpm_disable().
	 */
	bool is_a0 = (mfg_e2_con == MFG_MT8196_A0);
	uintptr_t reg = is_a0 ? MFG_GHPM_CFG0_CON : MFG_RPCTOP_DUMMY_REG_2;
	uint32_t bit = is_a0 ? GHPM_EN : GHPM_EN_FOR_MT8196_B0;

	mmio_clrsetbits_32(reg, bit, enable ? bit : 0U);
}

static int ghpm_wait_idle(void)
{
	uint32_t ro0;

	if (mmio_read_32_poll_timeout(MFG_GHPM_RO0_CON, ro0,
				      (ro0 & GHPM_STATE) == 0U,
				      GPUEB_WAIT_TIMEOUT_US) != 0) {
		ERROR("%s: GHPM not idle, RO0=0x%x\n", MODULE_TAG, ro0);
		return -ETIMEDOUT;
	}

	return 0;
}

/* GHPM idle, and both GHPM and the MFG0 power acks agree on the target state */
static bool ghpm_pwr_state_reached(uint32_t ro0, bool on)
{
	return ((ro0 & GHPM_STATE) == 0U) &&
	       (((ro0 & GHPM_PWR_STATE) == GHPM_PWR_STATE) == on) &&
	       ((gpueb_mfg0_pwr_sta() == MFG0_PWR_ON) == on);
}

static int ghpm_wait_pwr_state(bool on)
{
	uint32_t ro0;

	if (mmio_read_32_poll_timeout(MFG_GHPM_RO0_CON, ro0,
				      ghpm_pwr_state_reached(ro0, on),
				      GPUEB_WAIT_TIMEOUT_US) != 0) {
		ERROR("%s: wait MFG0 %s timeout, RO0=0x%x\n", MODULE_TAG,
		      on ? "on" : "off", ro0);
		return -ETIMEDOUT;
	}

	if ((ro0 & TIMEOUT_ERR_RECORD) == TIMEOUT_ERR_RECORD) {
		ERROR("%s: GHPM timeout error record asserted, RO0=0x%x\n",
		      MODULE_TAG, ro0);
		return -EIO;
	}

	return 0;
}

static int ghpm_wait_gpueb_resume(void)
{
	uint32_t lp_state;

	if (mmio_read_32_poll_timeout(GPUEB_LP_STATE_GPR, lp_state,
				      lp_state == GPUEB_ON_RESUME,
				      GPUEB_WAIT_TIMEOUT_US) != 0) {
		ERROR("%s: GPUEB resume timeout, LP_STATE_GPR=0x%x\n",
		      MODULE_TAG, lp_state);
		return -ETIMEDOUT;
	}

	return 0;
}

/*
 * coreboot cold boots GPUEB (GPUEB_WARM_BOOT = 0, SRAM zeroed), and a cold boot
 * reports completion in GPR2 rather than in the warm resume GPR10. Accept
 * either, so this does not depend on the firmware also setting GPR10.
 */
static int ghpm_wait_gpueb_cold_boot(void)
{
	uint32_t footprint;

	if (mmio_read_32_poll_timeout(GPUEB_INIT_FOOTPRINT_GPR, footprint,
				      (footprint == GPUEB_BOOT_UP_COMPLETE) ||
				      (mmio_read_32(GPUEB_LP_STATE_GPR) ==
				       GPUEB_ON_RESUME),
				      GPUEB_COLD_BOOT_TIMEOUT_US) != 0) {
		ERROR("%s: GPUEB cold boot timeout, FOOTPRINT=0x%x LP_STATE_GPR=0x%x\n",
		      MODULE_TAG, footprint, mmio_read_32(GPUEB_LP_STATE_GPR));
		return -ETIMEDOUT;
	}

	return 0;
}

static int ghpm_trigger_on(void)
{
	int ret;

	/* Ungate CLK_MFG_EB before the sequencer needs it */
	mmio_write_32(CLK_CFG_6_CLR, PDN_MFG_EB_BIT);

	ret = ghpm_wait_idle();
	if (ret != 0)
		goto err_gate;

	/*
	 * A persistent state error, not something a retry can fix, so report
	 * -EIO rather than -EBUSY (which asks the caller to retry).
	 */
	if ((mmio_read_32(MFG_GHPM_RO0_CON) & GHPM_PWR_STATE) ==
	    GHPM_PWR_STATE) {
		ERROR("%s: MFG0 was not turned off by GHPM last time\n",
		      MODULE_TAG);
		ret = -EIO;
		goto err_gate;
	}

	ghpm_enable(true);
	mmio_clrbits_32(MFG_GHPM_CFG0_CON, ON_SEQ_TRI);
	mmio_setbits_32(MFG_GHPM_CFG0_CON, ON_SEQ_TRI);
	ghpm_enable(false);
	/*
	 * Complete the trigger before returning: the caller then polls the
	 * MFG0 power ack, and its timeout must count from a sequence GHPM has
	 * actually received, not from one still posted on the bus.
	 */
	dsbsy();

	return 0;

err_gate:
	/* The sequence never started, so MFG0 is still off: gate it again */
	mmio_write_32(CLK_CFG_6_SET, PDN_MFG_EB_BIT);
	return ret;
}

/*
 * Follow SPM's MFG PLL request around an MFG0 transition. Called with
 * gpueb_lock held so the request cannot get out of step with MFG0 when ON and
 * OFF race on two CPUs; mt_gpueb_hwctrl() takes the SPM lock, and SPM never
 * takes gpueb_lock, so the nesting is safe.
 */
static void gpueb_pll_req(bool enable)
{
	int ret = mt_gpueb_hwctrl(enable ? GPUEB_PLL_EN : GPUEB_PLL_DIS, NULL);

	if (ret != 0)
		WARN("%s: GPUEB_PLL_%s failed (%d)\n", MODULE_TAG,
		     enable ? "EN" : "DIS", ret);
}

static int mfg0_on_locked(void)
{
	int ret;

	if (gpueb_mfg0_pwr_sta() == MFG0_PWR_ON)
		return 0;

	ret = ghpm_trigger_on();
	if (ret != 0)
		return ret;

	ret = ghpm_wait_pwr_state(true);
	if (ret != 0)
		return ret;

	ret = ghpm_wait_gpueb_resume();
	if (ret != 0)
		return ret;

	/*
	 * The warm boot has already consumed GPR6, so this cannot prevent a
	 * poisoned PFN from being used - it makes the attempt visible and stops
	 * the caller from treating GPUEB as trustworthy afterwards.
	 */
	return gpueb_resv_pfn_verify();
}

static int mfg0_off_locked(uint32_t off_state)
{
	int ret;

	if (gpueb_mfg0_pwr_sta() == MFG0_PWR_OFF)
		return 0;

	/*
	 * Last chance to touch GPUEB SRAM before it stops being reachable. The
	 * shared page is retained across an MFG0 power-down (that is what makes
	 * a warm boot possible), so whatever sits in GPR6 now is what the next
	 * warm boot reads.
	 *
	 * The calling CPU cannot run NS code between this re-arm and the sleep
	 * IPI below, but other CPUs can. What keeps them from rewriting GPR6 in
	 * between is mtk-fsp locking the shared page (MFG_S_GPUEB_TCM_MPOOL)
	 * read-only for NS; this re-arm is defence in depth on top of that.
	 */
	ret = gpueb_resv_pfn_arm();
	if (ret != 0)
		return ret;

	/*
	 * Ask GPUEB to suspend itself and let it drive the GHPM off sequence.
	 * -EBUSY means GPUEB has not drained the pin yet: do not force MFG0 off
	 * underneath a GPUEB that may still be running, report it so the caller
	 * retries. Every retry arms GPR6 again.
	 */
	ret = gpueb_ipi_send_sleep(GPUEB_SUSPEND_POWER_OFF, off_state);
	if (ret != 0)
		return ret;

	ret = ghpm_wait_pwr_state(false);
	if (ret != 0)
		return ret;

	/* Gate CLK_MFG_EB once the domain is down */
	mmio_write_32(CLK_CFG_6_SET, PDN_MFG_EB_BIT);

	return 0;
}

/*
 * GHPM_SWWA_SMC_OP_MFG0_ON/OFF: the only way NS can change the MFG0 power state,
 * so that every GPUEB warm boot starts from a GPR6 value BL31 armed itself.
 * on() powers MFG0 up, waits for GPUEB to resume and checks GPR6. off() re-arms
 * GPR6, asks GPUEB to suspend over IPI_ID_SLEEP and waits for MFG0 to go down,
 * returning -EBUSY for the caller to retry when the sleep pin is not drained.
 */
static int gpueb_ghpm_mfg0_on(void)
{
	struct ghpm_info info = { 0 };
	int ret;

	spin_lock(&gpueb_lock);
	ret = mfg0_on_locked();
	/*
	 * Track the actual MFG0 state rather than ret: a failed PFN check
	 * (-EACCES) still leaves the domain powered.
	 */
	if (gpueb_mfg0_pwr_sta() == MFG0_PWR_ON)
		gpueb_pll_req(true);
	if (ret != 0)
		gpueb_read_ghpm_info(&info);
	spin_unlock(&gpueb_lock);

	/* Print outside of the lock, the console is slow */
	if (ret != 0)
		gpueb_print_ghpm_info(&info);

	return ret;
}

/*
 * off_state is GPUEB_MFG1_OFF (MFG1 is powered off with MFG0) or GPUEB_MFG1_ON
 * (MFG1 stays on, vcore off allowed). It is forwarded verbatim to GPUEB in the
 * sleep IPI payload.
 */
static int gpueb_ghpm_mfg0_off(uint32_t off_state)
{
	struct ghpm_info info = { 0 };
	int ret;

	spin_lock(&gpueb_lock);
	ret = mfg0_off_locked(off_state);
	/*
	 * Drop the PLL request only once the domain is actually down, so an
	 * -EBUSY retry (MFG0 still on) leaves SC_MFG_PLL_EN untouched.
	 */
	if (gpueb_mfg0_pwr_sta() == MFG0_PWR_OFF)
		gpueb_pll_req(false);
	/* -EBUSY is an expected, retried condition: don't flood the console */
	if ((ret != 0) && (ret != -EBUSY))
		gpueb_read_ghpm_info(&info);
	spin_unlock(&gpueb_lock);

	/* Print outside of the lock, the console is slow */
	if ((ret != 0) && (ret != -EBUSY))
		gpueb_print_ghpm_info(&info);

	return ret;
}

/*******************************************************************************
 * Watchdog
 ******************************************************************************/
/* Force a GPUEB watchdog reset so GPUEB leaves a coredump behind */
static int gpueb_trigger_wdt(void)
{
	uint32_t wdt_con = 0U;
	int ret;

	/* Hold gpueb_lock so MFG0 cannot go down under the MMIO below */
	spin_lock(&gpueb_lock);

	if (gpueb_mfg0_pwr_sta() != MFG0_PWR_ON) {
		ret = -EAGAIN;
		goto out;
	}

	/*
	 * The reset that follows boots GPUEB again from GPR6, so re-arm it as
	 * the MFG0 off path does; otherwise NS could poison GPR6 and use the
	 * WDT to get it latched.
	 */
	ret = gpueb_resv_pfn_arm();
	if (ret != 0)
		goto out;

	/*
	 * Arm the GPUEB watchdog with the shortest count and stop kicking it, so
	 * GPUEB takes its own exception path and leaves a coredump behind. GHPM
	 * additionally resets MFG0 on an APB watchdog, keep that enabled so the
	 * domain cannot be left half alive. Reading WDT_CON back waits for the
	 * write to complete.
	 */
	mmio_setbits_32(MFG_GHPM_CFG0_CON, APB_WDT_RST_EN);
	mmio_write_32(GPUEB_CFGREG_WDT_CON, WDT_EN | WDT_FORCE_TIMEOUT_CNT);
	wdt_con = mmio_read_32(GPUEB_CFGREG_WDT_CON);

out:
	spin_unlock(&gpueb_lock);

	/* Log only once the lock is dropped */
	if (ret == -EAGAIN)
		VERBOSE("%s: cannot trigger WDT, MFG0 is off\n", MODULE_TAG);
	else if (ret == 0)
		INFO("%s: WDT armed, WDT_CON=0x%x\n", MODULE_TAG, wdt_con);

	return ret;
}

/*******************************************************************************
 * Status
 ******************************************************************************/
/* mtk-fsp locks the shared page with anything but NO_PROTECTION for domain 0 */
static bool gpueb_devapc_locked(uint32_t d0_apc_0)
{
	return ((d0_apc_0 >> DAPC_GPUEB_TCM_MPOOL_SHIFT) & DAPC_PERM_MASK) !=
	       DAPC_PERM_NO_PROTECTION;
}

/*
 * Read once at the very start of gpueb_init(), before any step that can fail:
 * GET_STATUS can arrive at any time and must not touch MFG MMIO. mtk-fsp
 * programs DEVAPC before BL31 runs and nothing changes it afterwards.
 */
static uint32_t gpueb_d0_apc_0;

/*
 * The DEVAPC state is reported even when gpueb_init() failed: that is exactly
 * the case where the caller needs to know the page is locked, since it cannot
 * fall back to writing the page itself then either.
 */
static void gpueb_get_status(struct smccc_res *smccc_ret)
{
	uint64_t status = 0U;

	if (gpueb_ready)
		status |= GPUEB_STATUS_READY;
	if (gpueb_devapc_locked(gpueb_d0_apc_0))
		status |= GPUEB_STATUS_DEVAPC_LOCKED;

	smccc_ret->a1 = status;
	smccc_ret->a2 = gpueb_d0_apc_0;
}

/*******************************************************************************
 * SMC service
 ******************************************************************************/
/*
 * The function ID is ABI: NS callers and hypervisor SMC filters encode
 * 0xC2000530 directly rather than deriving it from mtk_sip_def.h. Pin it so
 * renumbering the entry there is a build failure instead of silently
 * undispatched calls.
 */
CASSERT(MTK_SIP_KERNEL_GPUEB_CONTROL_AARCH64 == U(0xC2000530),
	assert_gpueb_kernel_smc_id_mismatch);

static u_register_t gpueb_kernel_control(u_register_t x1, u_register_t x2,
					 u_register_t x3, u_register_t x4,
					 void *handle,
					 struct smccc_res *smccc_ret)
{
	uint32_t request_ops = (uint32_t)x1;
	int ret;

	/* Has to answer even when init failed, so the caller can tell */
	if (request_ops == GPUEB_SMC_OP_GET_STATUS) {
		gpueb_get_status(smccc_ret);
		return MTK_SIP_E_SUCCESS;
	}

	/*
	 * IPI_STAGE packs two slots into each of x3/x4 and IPI_TS_UPDATE passes
	 * 64-bit tick/ts in them; SMC32 would truncate those to 32 bits, so
	 * take the SMC64 ID only.
	 */
	if (GET_SMC_CC(read_ctx_reg(get_gpregs_ctx(handle), CTX_GPREG_X0)) ==
	    SMC_32) {
		VERBOSE("%s: %s, SMC32 is not supported\n", MODULE_TAG, __func__);
		return MTK_SIP_E_INVALID_PARAM;
	}

	if (!gpueb_ready) {
		VERBOSE("%s: %s, driver not initialised\n", MODULE_TAG, __func__);
		return MTK_SIP_E_NOT_SUPPORTED;
	}

	/*
	 * Every op that touches MFG0 MMIO holds gpueb_lock, so the power state it
	 * checked cannot be changed under it by an MFG0_OFF on another CPU.
	 */
	switch (request_ops) {
	case GPUEB_SMC_OP_TRIGGER_WDT:
		/* Takes gpueb_lock itself so it can log outside of it */
		ret = gpueb_trigger_wdt();
		break;
	case GHPM_SWWA_SMC_OP_MFG0_ON:
		ret = gpueb_ghpm_mfg0_on();
		break;
	case GHPM_SWWA_SMC_OP_MFG0_OFF:
		/* x2 carries enum mfg0_off_state, forwarded to GPUEB verbatim */
		if ((x2 != GPUEB_MFG1_OFF) && (x2 != GPUEB_MFG1_ON)) {
			ret = -EINVAL;
			break;
		}
		ret = gpueb_ghpm_mfg0_off((uint32_t)x2);
		break;
	case GPUEB_SMC_OP_VERIFY_RESV_PFN:
		spin_lock(&gpueb_lock);
		ret = gpueb_resv_pfn_verify();
		spin_unlock(&gpueb_lock);
		break;
	case GPUEB_SMC_OP_IPI_STAGE:
		/* Per-CPU staging buffer, no shared state to serialise */
		ret = gpueb_ipi_stage((uint32_t)x2, x3, x4);
		break;
	case GPUEB_SMC_OP_IPI_SEND:
		spin_lock(&gpueb_lock);
		ret = gpueb_ipi_send_staged((uint32_t)x2, (uint32_t)x3);
		spin_unlock(&gpueb_lock);
		break;
	case GPUEB_SMC_OP_IPI_TS_UPDATE:
		spin_lock(&gpueb_lock);
		ret = gpueb_ipi_ts_update((uint32_t)x2, x3, x4);
		spin_unlock(&gpueb_lock);
		break;
	default:
		VERBOSE("%s: %s, unknown request_ops = %u\n", MODULE_TAG,
			__func__, request_ops);
		return MTK_SIP_E_INVALID_PARAM;
	}

	switch (ret) {
	case 0:
		return MTK_SIP_E_SUCCESS;
	case -EINVAL:
		return MTK_SIP_E_INVALID_PARAM;
	case -ENODEV:
		return MTK_SIP_E_NOT_SUPPORTED;
	case -EACCES:
		return MTK_SIP_E_PERMISSION_DENY;
	case -EBUSY:
		/* Pin not drained yet: the caller is expected to retry */
		return MTK_SIP_E_LOCK_FAIL;
	default:
		/*
		 * -EAGAIN (MFG0 off), -EIO, -ETIMEDOUT: retrying will not help,
		 * so do not report them as LOCK_FAIL and have the caller spin.
		 */
		return MTK_SIP_E_INVALID_RANGE;
	}
}
DECLARE_SMC_HANDLER(MTK_SIP_KERNEL_GPUEB_CONTROL, gpueb_kernel_control);

/*******************************************************************************
 * Boot time setup
 ******************************************************************************/
static enum mfg_mt8196_e2_con gpueb_read_e2_con(void)
{
	uint32_t val = mmio_read_32(MFG_VCORE_AO_MT8196_ID_CON);

	switch (val) {
	case MFG_MT8196_E1_ID:
		return MFG_MT8196_A0;
	case MFG_MT8196_E2_ID:
		return MFG_MT8196_B0;
	default:
		WARN("%s: unknown MT8196 E2 ID 0x%x, treat as A0\n",
		     MODULE_TAG, val);
		return MFG_MT8196_A0;
	}
}

static int gpueb_init(void)
{
	uint32_t pwr_status = 0U;
	int ret;

	/* DEVAPC sits in the same always-on MFG VCORE area as the variant ID */
	mfg_e2_con = gpueb_read_e2_con();
	gpueb_d0_apc_0 = mmio_read_32(DEVAPC_GPU_AO1_SYS0_D0_APC_0);
	INFO("%s: GPU_AO1 D0_APC_0=0x%x, shared page %s for NS\n", MODULE_TAG,
	     gpueb_d0_apc_0,
	     gpueb_devapc_locked(gpueb_d0_apc_0) ? "locked" : "writable");

	ret = gpueb_ipi_init();
	if (ret != 0) {
		ERROR("%s: mailbox init failed (%d)\n", MODULE_TAG, ret);
		return ret;
	}

	/*
	 * coreboot always powers MFG0 on and cold boots GPUEB before BL31 runs,
	 * and the NS GPUEB driver expects to find MFG0 still on when it first
	 * takes over. So MFG0 being off here is a broken handover rather than
	 * something to recover from; just wait for the cold boot to complete and
	 * leave the domain on.
	 */
	if (gpueb_mfg0_pwr_sta() != MFG0_PWR_ON) {
		ERROR("%s: MFG0 is off, coreboot did not boot GPUEB\n",
		      MODULE_TAG);
		gpueb_dump_ghpm_info();
		return -ENODEV;
	}

	mmio_write_32(CLK_CFG_6_CLR, PDN_MFG_EB_BIT);
	gpueb_pll_req(true);

	ret = ghpm_wait_gpueb_cold_boot();
	if (ret != 0) {
		gpueb_dump_ghpm_info();
		return ret;
	}

	/*
	 * Nothing non-secure has run yet, so a mismatch here means coreboot and
	 * BL31 disagree about where the GPUEB carveout is rather than an attack.
	 * Either way the value GPUEB will warm boot with must be ours.
	 */
	ret = gpueb_resv_pfn_arm();
	if (ret != 0) {
		ERROR("%s: failed to arm the GPUMPU reserved PFN (%d)\n",
		      MODULE_TAG, ret);
		return ret;
	}

	if (mt_gpueb_hwctrl(GPUEB_GET_PWR_STATUS, &pwr_status) == 0)
		INFO("%s: XPU_PWR_STATUS=0x%x\n", MODULE_TAG, pwr_status);

	gpueb_ready = true;
	INFO("%s: init done, variant=%s, MFG0_PWR_CON=0x%x\n", MODULE_TAG,
	     (mfg_e2_con == MFG_MT8196_A0) ? "A0" : "B0",
	     mmio_read_32(MFG_RPC_MFG0_PWR_CON));

	return 0;
}
/*
 * gpueb_init() sends the boot PLL request through SPM, so it runs a level after
 * spm_boot_init() (MTK_PLAT_SETUP_1_INIT) rather than relying on link order.
 */
MTK_PLAT_RUNTIME_INIT(gpueb_init);
