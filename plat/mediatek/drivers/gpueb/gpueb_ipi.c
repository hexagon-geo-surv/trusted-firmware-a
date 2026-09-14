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
#include <lib/mmio.h>
#include <lib/mmio_poll.h>
#include <lib/utils_def.h>
#include <plat/common/platform.h>

#include "gpueb_helper.h"
#include "gpueb_ipi.h"
#include "gpueb_reg.h"
#include <platform_def.h>

#define MODULE_TAG		"[GPUEB-IPI]"

/*
 * How long to wait for GPUEB to consume the previous message on the pin. GPUEB
 * drains a pin in the low tens of microseconds; anything longer must not be
 * spent in EL3 with a lock held and interrupts masked, so return -EBUSY and let
 * the caller retry from NS-EL1.
 */
#define GPUEB_IPI_BUSY_TIMEOUT_US	U(100)

static const uint32_t pin_msg_size[GPUEB_IPI_SEND_PIN_NUM] =
	GPUEB_IPI_SEND_MSG_SIZES;
static uint32_t pin_slot[GPUEB_IPI_SEND_PIN_NUM];
static bool ipi_inited;

/*
 * Per-CPU payload staging. Sized to the widest pin. The owner is recorded so a
 * caller that migrates between staging and sending is rejected instead of
 * shipping a partially written payload.
 */
static struct {
	uint32_t slot[GPUEB_IPI_STAGE_SLOTS];
	uint32_t valid_slots;
} stage_buf[PLATFORM_CORE_COUNT];

int gpueb_ipi_init(void)
{
	uint32_t i, ofs = 0U;

	/*
	 * All GPUEB send pins live on mbox 0, so a pin's slot offset is the
	 * running sum of the msg_size of the pins before it, in the order of the
	 * DTS send table. Recomputing it here rather than hardcoding offsets
	 * keeps the layout in one place.
	 */
	for (i = 0U; i < GPUEB_IPI_SEND_PIN_NUM; i++) {
		if (pin_msg_size[i] > GPUEB_IPI_MAX_SLOTS) {
			ERROR("%s: pin %u msg_size %u exceeds %u\n", MODULE_TAG,
			      i, pin_msg_size[i], GPUEB_IPI_MAX_SLOTS);
			return -EINVAL;
		}
		pin_slot[i] = ofs;
		ofs += pin_msg_size[i];
	}

	if (pin_msg_size[GPUEB_IPI_ID_SLEEP] != GPUEB_SLEEP_IPI_SLOTS) {
		ERROR("%s: IPI_ID_SLEEP msg_size %u != %u\n", MODULE_TAG,
		      pin_msg_size[GPUEB_IPI_ID_SLEEP], GPUEB_SLEEP_IPI_SLOTS);
		return -EINVAL;
	}

	if (pin_msg_size[GPUEB_IPI_ID_TIMER] < GPUEB_TS_SLOT_NUM) {
		ERROR("%s: IPI_ID_TIMER msg_size %u < %u\n", MODULE_TAG,
		      pin_msg_size[GPUEB_IPI_ID_TIMER], GPUEB_TS_SLOT_NUM);
		return -EINVAL;
	}

	/*
	 * The receive pins are laid out after the send pins in the same mbox, so
	 * the send pins alone must stay well inside the window.
	 */
	if (ofs > GPUEB_MBOX0_SMEM_SLOTS) {
		ERROR("%s: send pins need %u slots, mbox0 has %u\n", MODULE_TAG,
		      ofs, GPUEB_MBOX0_SMEM_SLOTS);
		return -EINVAL;
	}

	INFO("%s: %u send pins in %u slots, SLEEP@%u TIMER@%u\n", MODULE_TAG,
	     GPUEB_IPI_SEND_PIN_NUM, ofs, pin_slot[GPUEB_IPI_ID_SLEEP],
	     pin_slot[GPUEB_IPI_ID_TIMER]);

	ipi_inited = true;

	return 0;
}

static uintptr_t pin_slot_addr(uint32_t chan_id, uint32_t slot)
{
	return GPUEB_MBOX0_SMEM_BASE +
	       ((pin_slot[chan_id] + slot) * MBOX_SLOT_SIZE);
}

/*
 * [base, base + size) must sit inside the GPUEB carveout. The GPUEB master
 * bypasses the SMMU, so a physical address taken from NS is the same
 * class of primitive as GPUMPU_RSV_ADDR in GPR6: left unchecked it would let
 * the caller aim GPUEB at arbitrary memory.
 */
static int check_resv_range(const char *what, uint64_t base, uint64_t size)
{
	if ((size == 0ULL) || (base < GPUEB_RESV_MEM_BASE) ||
	    (size > GPUEB_RESV_MEM_SIZE) ||
	    (base > (GPUEB_RESV_MEM_BASE + GPUEB_RESV_MEM_SIZE - size))) {
		VERBOSE("%s: %s 0x%lx+0x%lx outside carveout 0x%lx+0x%lx\n",
			MODULE_TAG, what, (unsigned long)base,
			(unsigned long)size, (unsigned long)GPUEB_RESV_MEM_BASE,
			(unsigned long)GPUEB_RESV_MEM_SIZE);
		return -EINVAL;
	}

	return 0;
}

static int check_gpufreq_payload(const uint32_t *payload, uint32_t nr_slots)
{
	uint64_t base;

	if (nr_slots <= GPUFREQ_SLOT_CMD)
		return -EINVAL;

	/* Every other gpufreq command is plain OPP / limit control traffic */
	if (payload[GPUFREQ_SLOT_CMD] != GPUFREQ_CMD_INIT_SHARED_MEM)
		return 0;

	/* CMD_INIT_SHARED_MEM hands GPUEB the gpufreq shared status buffer */
	if (nr_slots <= GPUFREQ_SLOT_SHMEM_SIZE)
		return -EINVAL;

	base = ((uint64_t)payload[GPUFREQ_SLOT_SHMEM_BASE_HI] << 32) |
	       payload[GPUFREQ_SLOT_SHMEM_BASE_LO];

	return check_resv_range("gpufreq shared mem", base,
				payload[GPUFREQ_SLOT_SHMEM_SIZE]);
}

/*
 * Pins in GPUEB_IPI_NS_SEND_PINS that carry an address get checked here. The
 * rest is opaque control traffic that NS is entitled to send. A pin
 * that takes an address (e.g. GPUMPU) needs a check here before it is opened.
 */
static int check_payload(uint32_t chan_id, const uint32_t *payload,
			 uint32_t nr_slots)
{
	switch (chan_id) {
	case GPUEB_IPI_ID_GPUFREQ:
		return check_gpufreq_payload(payload, nr_slots);
	default:
		return 0;
	}
}

static int mbox0_send(uint32_t chan_id, const uint32_t *payload,
		      uint32_t nr_slots)
{
	uint32_t sta;
	uint32_t i;

	/* Step 1: previous message on this pin must have been consumed */
	if (mmio_read_32_poll_timeout(GPUEB_MBOX0_SEND_STA, sta,
				      (sta & BIT(chan_id)) == 0U,
				      GPUEB_IPI_BUSY_TIMEOUT_US) != 0) {
		/* Expected now and then, the caller retries on -EBUSY */
		VERBOSE("%s: pin %u busy, SEND_STA=0x%x\n", MODULE_TAG,
			chan_id, sta);
		return -EBUSY;
	}

	/* Step 2: payload into the mbox shared memory, 32 bits at a time */
	for (i = 0U; i < nr_slots; i++)
		mmio_write_32(pin_slot_addr(chan_id, i), payload[i]);

	/*
	 * Step 3: make the payload visible before raising the interrupt. The
	 * payload sits in GPUEB SRAM and SET_IRQ in the mailbox block, two
	 * peripherals, so Device ordering alone does not keep GPUEB from
	 * taking the interrupt before the payload has landed.
	 */
	dsbsy();
	mmio_write_32(GPUEB_MBOX0_SET_IRQ, BIT(chan_id));
	/*
	 * Complete the trigger before returning to NS, which starts waiting
	 * for the reply on the receive side as soon as the SMC returns; its
	 * timeout must count from an interrupt GPUEB has actually received.
	 */
	dsbsy();

	return 0;
}

static int ipi_send_common(uint32_t chan_id, const uint32_t *payload,
			   uint32_t nr_slots)
{
	int ret;

	if (!ipi_inited)
		return -EINVAL;

	if (chan_id >= GPUEB_IPI_SEND_PIN_NUM) {
		VERBOSE("%s: bad channel %u\n", MODULE_TAG, chan_id);
		return -EINVAL;
	}

	/*
	 * Require an explicit length rather than treating 0 as "the whole pin".
	 * Only the first nr_slots slots are written; slots past them keep the
	 * previous message.
	 */
	if ((nr_slots == 0U) || (nr_slots > pin_msg_size[chan_id])) {
		VERBOSE("%s: pin %u takes 1..%u slots, got %u\n", MODULE_TAG,
			chan_id, pin_msg_size[chan_id], nr_slots);
		return -EINVAL;
	}

	/* The mbox shared memory lives inside GPUEB SRAM */
	if (gpueb_mfg0_pwr_sta() != MFG0_PWR_ON)
		return -EAGAIN;

	ret = check_payload(chan_id, payload, nr_slots);
	if (ret != 0)
		return ret;

	/*
	 * GPR13 holds the gpufreq IPI magic, which NS reads once and which has
	 * to be cleared before CMD_INIT_SHARED_MEM goes out. NS cannot write the
	 * shared page, so clear it here. check_payload() already made sure the
	 * command slot is there.
	 */
	if ((chan_id == GPUEB_IPI_ID_GPUFREQ) &&
	    (payload[GPUFREQ_SLOT_CMD] == GPUFREQ_CMD_INIT_SHARED_MEM))
		mmio_write_32(GPUEB_IPI_MAGIC_GPR, 0U);

	return mbox0_send(chan_id, payload, nr_slots);
}

int gpueb_ipi_send(uint32_t chan_id, const uint32_t *payload, uint32_t nr_slots)
{
	/*
	 * Only the pins in GPUEB_IPI_NS_SEND_PINS can be driven directly. That
	 * keeps out IPI_ID_SLEEP, which is reserved for gpueb_ipi_send_sleep()
	 * inside the MFG0 power ops so a suspend request always comes with a
	 * GPR6 re-arm, and every pin whose firmware handler takes a physical
	 * address BL31 does not check.
	 */
	if ((chan_id >= GPUEB_IPI_SEND_PIN_NUM) ||
	    ((GPUEB_IPI_NS_SEND_PINS & BIT(chan_id)) == 0U)) {
		VERBOSE("%s: pin %u is not sendable from NS\n", MODULE_TAG,
			chan_id);
		return -EACCES;
	}

	return ipi_send_common(chan_id, payload, nr_slots);
}

int gpueb_ipi_send_sleep(uint32_t event, uint32_t off_state)
{
	uint32_t payload[GPUEB_SLEEP_IPI_SLOTS];

	if ((event != GPUEB_SUSPEND_POWER_OFF) &&
	    (event != GPUEB_SUSPEND_POWER_ON))
		return -EINVAL;

	if ((off_state != GPUEB_MFG1_OFF) && (off_state != GPUEB_MFG1_ON))
		return -EINVAL;

	/* struct gpueb_slp_ipi_data: { event, off_state, magic } */
	payload[0] = event;
	payload[1] = off_state;
	payload[2] = GPUEB_SLEEP_IPI_MAGIC;

	return ipi_send_common(GPUEB_IPI_ID_SLEEP, payload,
			       GPUEB_SLEEP_IPI_SLOTS);
}

int gpueb_ipi_stage(uint32_t first_slot, uint64_t pair0, uint64_t pair1)
{
	uint32_t cpu = plat_my_core_pos();
	uint32_t i;

	if (cpu >= PLATFORM_CORE_COUNT)
		return -EINVAL;

	if (first_slot > (GPUEB_IPI_STAGE_SLOTS - 4U)) {
		VERBOSE("%s: stage slot %u out of range\n", MODULE_TAG,
			first_slot);
		return -EINVAL;
	}

	/* Staging always starts from slot 0, so a restart resets the length */
	if (first_slot == 0U)
		stage_buf[cpu].valid_slots = 0U;

	if (first_slot != stage_buf[cpu].valid_slots) {
		VERBOSE("%s: stage slot %u not contiguous with %u\n", MODULE_TAG,
			first_slot, stage_buf[cpu].valid_slots);
		return -EINVAL;
	}

	stage_buf[cpu].slot[first_slot + 0U] = (uint32_t)pair0;
	stage_buf[cpu].slot[first_slot + 1U] = (uint32_t)(pair0 >> 32);
	stage_buf[cpu].slot[first_slot + 2U] = (uint32_t)pair1;
	stage_buf[cpu].slot[first_slot + 3U] = (uint32_t)(pair1 >> 32);

	stage_buf[cpu].valid_slots = first_slot + 4U;

	for (i = stage_buf[cpu].valid_slots; i < GPUEB_IPI_STAGE_SLOTS; i++)
		stage_buf[cpu].slot[i] = 0U;

	return 0;
}

int gpueb_ipi_send_staged(uint32_t chan_id, uint32_t nr_slots)
{
	uint32_t cpu = plat_my_core_pos();
	int ret;

	if (cpu >= PLATFORM_CORE_COUNT)
		return -EINVAL;

	/*
	 * Everything the caller asked to send must actually have been staged on
	 * this CPU. Catches a migration between the stage and send calls as well
	 * as a send with no staging at all.
	 */
	if ((nr_slots == 0U) || (nr_slots > stage_buf[cpu].valid_slots)) {
		VERBOSE("%s: %u slots requested, %u staged on cpu%u\n", MODULE_TAG,
			nr_slots, stage_buf[cpu].valid_slots, cpu);
		return -EINVAL;
	}

	ret = gpueb_ipi_send(chan_id, stage_buf[cpu].slot, nr_slots);

	/*
	 * One staged payload, one send, whatever the result: a retry after
	 * -EBUSY must stage again from slot 0 rather than reissue IPI_SEND
	 * alone.
	 */
	stage_buf[cpu].valid_slots = 0U;

	return ret;
}

int gpueb_ipi_ts_update(uint32_t header, uint64_t tick, uint64_t ts)
{
	if (!ipi_inited)
		return -EINVAL;

	if ((header & ~GPUEB_TS_HEADER_MASK) != 0U) {
		VERBOSE("%s: bad timesync header 0x%x\n", MODULE_TAG, header);
		return -EINVAL;
	}

	if (gpueb_mfg0_pwr_sta() != MFG0_PWR_ON)
		return -EAGAIN;

	/*
	 * No trigger interrupt for this pin: GPUEB polls the slots. Write tick
	 * high then low, then ts low then high, with a barrier after each, so
	 * GPUEB can never observe a half updated pair. Device ordering only
	 * covers the order the writes leave this CPU in; GPUEB reads the SRAM
	 * through its own port, so each write is completed before the next is
	 * issued. The last barrier completes the update before returning, so
	 * the next SMC cannot overlap it.
	 */
	mmio_write_32(pin_slot_addr(GPUEB_IPI_ID_TIMER, GPUEB_TS_SLOT_TICK_H),
		      (uint32_t)(tick >> 32) | header);
	dsbsy();
	mmio_write_32(pin_slot_addr(GPUEB_IPI_ID_TIMER, GPUEB_TS_SLOT_TICK_L),
		      (uint32_t)tick);
	dsbsy();
	mmio_write_32(pin_slot_addr(GPUEB_IPI_ID_TIMER, GPUEB_TS_SLOT_TS_L),
		      (uint32_t)ts);
	dsbsy();
	mmio_write_32(pin_slot_addr(GPUEB_IPI_ID_TIMER, GPUEB_TS_SLOT_TS_H),
		      (uint32_t)(ts >> 32) | header);
	dsbsy();

	return 0;
}
