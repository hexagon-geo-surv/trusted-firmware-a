/*
 * Copyright (c) 2026, MediaTek Inc. All rights reserved.
 *
 * SPDX-License-Identifier: BSD-3-Clause
 */

#ifndef GPUEB_REG_H
#define GPUEB_REG_H

#include <lib/utils_def.h>
#include <platform_def.h>

/*
 * MT8196 MFG / GPUEB register layout (MFG CODA) and the GPUEB firmware message
 * formats BL31 has to build. Message layouts are ABI with the GPUEB firmware.
 */

/*******************************************************************************
 * GPUEB SRAM (also holds the AP <-> GPUEB GPR window)
 ******************************************************************************/
#define GPUEB_SRAM_BASE			(0x4B000000)

/*
 * The only part of GPUEB SRAM BL31 touches: the 4KB page above TCM_LOCK_ADDR
 * that holds the GPRs and the mbox0 shared memory.
 */
#define GPUEB_SHARED_PAGE		(GPUEB_SRAM_BASE + 0x9F000)
#define GPUEB_SHARED_PAGE_SIZE		(0x1000)

#define GPUEB_GPR_BASE			(GPUEB_SRAM_BASE + 0x9FD00)
#define GPUEB_SRAM_GPR_SIZE_4B		(0x4)
#define GPUEB_GPR(_n)			(GPUEB_GPR_BASE + \
					 ((_n) * GPUEB_SRAM_GPR_SIZE_4B))

/*
 * GPR2 is GPUEB_INIT_FOOTPRINT; the GPUEB firmware writes
 * GPUEB_BOOT_UP_COMPLETE there once a cold boot is done, which is what
 * coreboot gpueb_wait_boot_up_done() polls for.
 */
#define GPUEB_INIT_FOOTPRINT_GPR	GPUEB_GPR(2)
#define GPUEB_BOOT_UP_COMPLETE		U(0x55667788)

/*
 * GPR13 is where GPUEB publishes the gpufreq IPI magic. NS reads it once, and
 * since NS cannot write the shared page, BL31 clears it when the gpufreq
 * CMD_INIT_SHARED_MEM request goes out.
 */
#define GPUEB_IPI_MAGIC_GPR		GPUEB_GPR(13)

/*******************************************************************************
 * DEVAPC GPU_AO1: the permission of the GPUEB SRAM shared page for NS-EL1
 *
 * MFG_S_GPUEB_TCM_MPOOL is slave 13 of GPU_AO1_SYS0 (mtk-fsp
 * src/mt8196/devapc.c gpu_ao1_sys0_devices[]). 16 slaves of 2 bits each per
 * register, so domain 0 (APMCU) holds it in D0_APC_0[27:26]. Only read, to
 * report whether mtk-fsp locked the page.
 ******************************************************************************/
#define DEVAPC_GPU_AO1_BASE		(IO_PHYS + 0x3B8A0000)
#define DEVAPC_GPU_AO1_SIZE		(0x1000)
#define DEVAPC_GPU_AO1_SYS0_D0_APC_0	(DEVAPC_GPU_AO1_BASE + 0x000)
#define DAPC_GPUEB_TCM_MPOOL_SHIFT	U(26)
#define DAPC_PERM_MASK			U(0x3)
#define DAPC_PERM_NO_PROTECTION		U(0)

/* GPR10: GPUEB low power state, GPUEB_ON_RESUME once a warm boot is done */
#define GPUEB_LP_STATE_GPR		GPUEB_GPR(10)
#define GPUEB_ON_RESUME			U(0x1)

/*
 * GPR6 is the coreboot -> GPUEB firmware handoff of the GPUEB reserved DRAM
 * page frame number, written as GPUMPU_RSV_ADDR by
 * coreboot/src/soc/mediatek/mt8196/gpueb.c:gpueb_reset().
 *
 * Unlike the GPUEB firmware image, this word is NOT covered by the GPUEB TCM
 * lock: coreboot locks [0, TCM_LOCK_ADDR) with TCM_LOCK_ADDR = 0x9F000, and the
 * GPR/mailbox shared-memory window at 0x9F000..0xA0000 is deliberately left
 * AP-writable so the AP <-> GPUEB mailbox works. The lock granularity is 4KB
 * and the whole shared window is a single 4KB page, so the PFN slot cannot be
 * locked without also locking the mailbox.
 *
 * BL31 therefore treats GPR6 as untrusted and re-arms it from the carveout
 * platform_def.h already describes for EMI MPU (GPUEB_SHARED_BASE/SIZE), which
 * must stay in sync with:
 *   coreboot  src/soc/mediatek/mt8196/include/soc/memlayout.ld
 *             RESV_MEMORY_GPUEB(0xA0000000, 2M)
 *   DT        gpueb-reserved-memory@a0000000
 */
#define GPUMPU_RSV_ADDR_GPR		GPUEB_GPR(6)
#define GPUEB_RESV_MEM_BASE		((uint64_t)GPUEB_SHARED_BASE)
#define GPUEB_RESV_MEM_SIZE		((uint64_t)GPUEB_SHARED_SIZE)
#define GPUEB_RESV_PAGE_SHIFT		U(12)
#define GPUEB_RESV_MEM_PFN		((uint32_t)(GPUEB_RESV_MEM_BASE >> \
						    GPUEB_RESV_PAGE_SHIFT))

/*******************************************************************************
 * GPUEB CFGREG, register offsets relative to 0x4B140100
 ******************************************************************************/
#define GPUEB_CFGREG_PAGE		(0x4B140000)
#define GPUEB_CFGREG_PAGE_SIZE		(0x1000)
#define GPUEB_CFGREG_BASE		(GPUEB_CFGREG_PAGE + 0x100)

#define GPUEB_CFGREG_WDT_CON		(GPUEB_CFGREG_BASE + 0x0018)
#define WDT_EN				BIT(31)
/*
 * Shortest programmable counter value. The WDT counts on the GPUEB 26MHz
 * source, so 1 tick expires immediately after the enable write retires.
 */
#define WDT_FORCE_TIMEOUT_CNT		U(0x1)
#define GPUEB_CFGREG_MDSP_CFG		(GPUEB_CFGREG_BASE + 0x0034)

/*******************************************************************************
 * GPUEB mailbox 0
 *
 * Matches the "gpueb" DT node: mbox0_base is a window inside the GPUEB SRAM
 * shared area, the irq set/clear and status registers live in a separate bank.
 *
 *   mbox0_base   0x4B09FD80
 *   mbox0_send   0x4B170000  (AP -> GPUEB pending status)
 *   mbox0_set    0x4B170004  (AP -> GPUEB trigger)
 *   mbox0_clr    0x4B170074
 *   mbox0_recv   0x4B170078
 ******************************************************************************/
#define GPUEB_MBOX0_SMEM_BASE		(GPUEB_SRAM_BASE + 0x9FD80)
#define GPUEB_MBOX0_SMEM_SLOTS		U(160)		/* DTS mbox-size */
#define MBOX_SLOT_SIZE			U(4)		/* DTS slot-size */

#define GPUEB_MBOX_REG_PAGE		(0x4B170000)
#define GPUEB_MBOX_REG_PAGE_SIZE	(0x1000)
#define GPUEB_MBOX0_SEND_STA		(GPUEB_MBOX_REG_PAGE + 0x0000)
#define GPUEB_MBOX0_SET_IRQ		(GPUEB_MBOX_REG_PAGE + 0x0004)

/*
 * IPI channel ids, in the same order as the "send-name-table" property. The
 * slot offset of a pin is the running sum of the msg_size of every preceding
 * send pin on the same mbox, so BL31
 * recomputes it from this table rather than hardcoding the result.
 */
#define GPUEB_IPI_ID_FAST_DVFS_EVENT	U(0)
#define GPUEB_IPI_ID_GPUFREQ		U(1)
#define GPUEB_IPI_ID_SLEEP		U(2)
#define GPUEB_IPI_ID_TIMER		U(3)
#define GPUEB_IPI_ID_FHCTL		U(4)
#define GPUEB_IPI_ID_CCF		U(5)
#define GPUEB_IPI_ID_GPUMPU		U(6)
#define GPUEB_IPI_ID_FAST_DVFS		U(7)
#define GPUEB_IPI_ID_IPIR_C_MET		U(8)
#define GPUEB_IPI_ID_IPIS_C_MET		U(9)
#define GPUEB_IPI_ID_BRISKET		U(10)
#define GPUEB_IPI_ID_PPB		U(11)
#define GPUEB_IPI_SEND_PIN_NUM		U(12)

/*
 * Send pins NS-EL1 may drive through GPUEB_SMC_OP_IPI_SEND: GPU DVFS only
 * (GPUFREQ, FAST_DVFS). Apart from GPUFREQ CMD_INIT_SHARED_MEM, which
 * check_payload() confines to the carveout, their commands carry only OPP
 * indices, limits and flags that the GPUEB firmware bounds-checks. The rest
 * stay closed rather than each needing its own payload check, since some of
 * them hand GPUEB a physical address (e.g. MET_BUFFER_INFO on IPIS_C_MET) or
 * an id the firmware dereferences (CCF). IPI_ID_SLEEP and IPI_ID_TIMER are
 * driven by BL31 itself.
 */
#define GPUEB_IPI_NS_SEND_PINS		(BIT(GPUEB_IPI_ID_GPUFREQ) | \
					 BIT(GPUEB_IPI_ID_FAST_DVFS))

/* msg_size of each send pin in slots, "send-table" third column */
#define GPUEB_IPI_SEND_MSG_SIZES	{ 4, 8, 3, 6, 9, 4, 6, 6, 1, 4, 4, 1 }

/* Widest pin, IPI_ID_FHCTL */
#define GPUEB_IPI_MAX_SLOTS		U(9)

/*
 * Staging buffer depth. Rounded up to a multiple of the 4 slots an IPI_STAGE
 * call carries, so the last stage of a 9 slot payload has somewhere to land
 * without a partial-write special case. Only the first nr_slots are ever sent.
 */
#define GPUEB_IPI_STAGE_SLOTS		U(12)

/*
 * GPUFREQ message (struct gpufreq_ipi_data):
 *   { u32 magic; u32 cmd_id; u32 target;
 *     union { struct { u64 base; u32 size; } shared_mem; ... } u; }
 * so CMD_INIT_SHARED_MEM carries the base in slots 4..5 (after the u64
 * alignment padding at slot 3) and the size in slot 6.
 */
#define GPUFREQ_CMD_INIT_SHARED_MEM	U(0)
#define GPUFREQ_SLOT_CMD		U(1)
#define GPUFREQ_SLOT_SHMEM_BASE_LO	U(4)
#define GPUFREQ_SLOT_SHMEM_BASE_HI	U(5)
#define GPUFREQ_SLOT_SHMEM_SIZE		U(6)

/* Timesync slots inside the IPI_ID_TIMER pin */
#define GPUEB_TS_SLOT_TICK_H		U(0)
#define GPUEB_TS_SLOT_TICK_L		U(1)
#define GPUEB_TS_SLOT_TS_H		U(2)
#define GPUEB_TS_SLOT_TS_L		U(3)
#define GPUEB_TS_SLOT_NUM		U(6)
/* TIMESYNC_HEADER_FREEZE (bit 31) | TIMESYNC_HEADER_VER_MASK (0x7 << 28) */
#define GPUEB_TS_HEADER_MASK		U(0xF0000000)

/* IPI_ID_SLEEP message: { event, off_state, magic } */
#define GPUEB_SLEEP_IPI_MAGIC		U(0x55667788)
#define GPUEB_SLEEP_IPI_SLOTS		U(3)

/* enum gpueb_low_power_event */
#define GPUEB_SUSPEND_POWER_OFF		U(0)
#define GPUEB_SUSPEND_POWER_ON		U(1)

/* enum mfg0_off_state */
#define GPUEB_MFG1_OFF			U(0)
#define GPUEB_MFG1_ON			U(1)

/*******************************************************************************
 * MFG RPC / GHPM
 ******************************************************************************/
#define MFG_RPC_BASE			(0x4B800000)
#define MFG_RPC_SIZE			(0x1000)

#define MFG_RPC_SLV_SLP_PROT_RDY_STA	(MFG_RPC_BASE + 0x0078)
#define MFG_RPC_MFG1_PWR_CON		(MFG_RPC_BASE + 0x0500)
#define MFG_RPC_MFG0_PWR_CON		(MFG_RPC_BASE + 0x0504)
#define MFG_RPC_MFG2_PWR_CON		(MFG_RPC_BASE + 0x0508)
#define MFG_RPC_MFG37_PWR_CON		(MFG_RPC_BASE + 0x0594)
#define MFG_RPCTOP_DUMMY_REG_2		(MFG_RPC_BASE + 0x0658)
#define GHPM_EN_FOR_MT8196_B0		BIT(0)

#define MFG_GHPM_CFG0_CON		(MFG_RPC_BASE + 0x0800)
#define APB_WDT_RST_EN			BIT(24)
#define HRE_BAK_ACK_WDT_RST_EN		BIT(22)
#define HRE_RES_ACK_WDT_RST_EN		BIT(21)
#define ON_SEQ_TRI			BIT(2)
#define GHPM_EN				BIT(0)

#define MFG_GHPM_RO0_CON		(MFG_RPC_BASE + 0x09A4)
#define TIMEOUT_ERR_RECORD		BIT(18)
#define GHPM_PWR_STATE			BIT(16)
#define GHPM_STATE			GENMASK(7, 0)
#define MFG_GHPM_RO1_CON		(MFG_RPC_BASE + 0x09A8)
#define MFG_GHPM_RO2_CON		(MFG_RPC_BASE + 0x09AC)

/* MFG0 MTCMOS power acks */
#define MFG0_PWR_ACK_1ST_BIT		BIT(30)
#define MFG0_PWR_ACK_2ND_BIT		BIT(31)
#define MFG0_PWR_ACK_BITS		(MFG0_PWR_ACK_1ST_BIT | \
					 MFG0_PWR_ACK_2ND_BIT)

/*******************************************************************************
 * MFG VCORE AO CONFIG
 ******************************************************************************/
#define MFG_VCORE_AO_CFG_BASE		(0x4B860000)
#define MFG_VCORE_AO_CFG_SIZE		(0x1000)

#define MFGSYS_PROTECT_EN_STA_0		(MFG_VCORE_AO_CFG_BASE + 0x0088)
#define MFG_SODI_EMI			(MFG_VCORE_AO_CFG_BASE + 0x00CC)
#define MFG_VCORE_AO_MT8196_ID_CON	(MFG_VCORE_AO_CFG_BASE + 0x0128)

/* E2_ID_CON CODA meaning: E1 -> A0, E2 -> B0 */
#define MFG_MT8196_E1_ID		U(0x0)
#define MFG_MT8196_E2_ID		U(0x101)

/*******************************************************************************
 * VLP CKSYS: CLK_MFG_EB gating
 ******************************************************************************/
#define VLP_CLK_CFG_BASE		(IO_PHYS + 0x0C000000)
#define CLK_CFG_6			(VLP_CLK_CFG_BASE + 0x0070)
#define CLK_CFG_6_SET			(VLP_CLK_CFG_BASE + 0x0074)
#define CLK_CFG_6_CLR			(VLP_CLK_CFG_BASE + 0x0078)
#define PDN_MFG_EB_BIT			BIT(23)

/*******************************************************************************
 * SPM view of MFG0
 ******************************************************************************/
#define SPM_MFG0_PWR_CON		(SPM_BASE + 0x0EA8)

/*******************************************************************************
 * Polling budgets
 *
 * Each GHPM / GPUEB wait step of an MFG0 transition runs in EL3 with IRQs
 * masked and gpueb_lock held. A whole MFG0 on or off takes ~150 us on MT8196
 * (max ~160 us measured), so 1 ms per step leaves ample margin while bounding
 * a stuck GHPM/GPUEB to ~3 ms. The boot time wait for the GPUEB cold boot runs
 * before any NS code and keeps a longer budget.
 ******************************************************************************/
#define GPUEB_WAIT_TIMEOUT_US		U(1000)
#define GPUEB_COLD_BOOT_TIMEOUT_US	U(10000)

#endif /* GPUEB_REG_H */
