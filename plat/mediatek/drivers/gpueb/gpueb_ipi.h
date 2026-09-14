/*
 * Copyright (c) 2026, MediaTek Inc. All rights reserved.
 *
 * SPDX-License-Identifier: BSD-3-Clause
 */

#ifndef GPUEB_IPI_H
#define GPUEB_IPI_H

#include <stdint.h>

/*
 * Send-only AP -> GPUEB mailbox client for BL31. Sending a message on a pin is
 * a three step sequence:
 *
 *   1. bail out if the pin's bit is still set in the AP->GPUEB status register,
 *      meaning GPUEB has not consumed the previous message
 *   2. copy the payload into the mbox shared memory at the pin's slot offset
 *   3. barrier, then set the pin's bit in the trigger register
 *
 * The mbox payload area sits in the same 4KB GPUEB SRAM page as the GPRs,
 * including the GPR6 coreboot -> GPUEB handoff (DEVAPC slave
 * MFG_S_GPUEB_TCM_MPOOL). With every send going through BL31, mtk-fsp can make
 * that page read-only for NS-EL1. It is that DEVAPC lock which keeps NS from
 * poisoning GPR6 and then driving GPUEB through a warm boot; the GPR6 re-arm
 * BL31 does before each suspend request is defence in depth on top of it.
 *
 * Only the send direction lives here. The NS driver keeps the mbox receive
 * interrupt and the recv pin buffers, so a request that expects a reply is
 * "SMC to send" followed by the caller's own wait on the recv pin.
 *
 * The mbox register bank (MFG_S_GPUEB_MBOX) cannot be locked the same way: the
 * TX trigger (mbox0_set) shares one DEVAPC slave with the RX clear (mbox0_clr)
 * and RX irq enable that the NS receive path needs. NS-EL1 can thus still raise
 * a pin interrupt, but only on whatever payload BL31 last wrote.
 */

/* Derive the per-pin slot offsets and validate them against the mbox size. */
int gpueb_ipi_init(void);

/*
 * Generic send. Validates chan_id, that nr_slots fits the pin's msg_size, and
 * the payload of the pins that carry addresses.
 *
 * Returns -EAGAIN when MFG0 is off, -EBUSY when GPUEB has not consumed the
 * previous message on the pin, -EINVAL on a bad pin or payload, -EACCES for a
 * pin BL31 does not let the caller drive directly.
 */
int gpueb_ipi_send(uint32_t chan_id, const uint32_t *payload,
		   uint32_t nr_slots);

/*
 * Send struct gpueb_slp_ipi_data { event, off_state, magic } on IPI_ID_SLEEP.
 * Internal to the MFG0 power sequence: gpueb_ipi_send() refuses that pin so the
 * suspend request can only ever be issued together with a handoff re-arm.
 */
int gpueb_ipi_send_sleep(uint32_t event, uint32_t off_state);

/*
 * Payload staging for the SMC interface. An SMC carries at most three argument
 * registers, but a pin can be up to 9 slots wide (IPI_ID_FHCTL), so the caller
 * stages the payload in up to three calls and then asks for the send.
 *
 * The staging buffer is per-CPU, so concurrent senders on different CPUs cannot
 * corrupt each other's payload. That is only enough if the caller cannot be
 * preempted or migrated between the stage calls and the send: another thread on
 * the same CPU would overwrite the buffer, and a send issued from a different
 * CPU would pick up whatever was staged there. The caller must therefore keep
 * the whole stage..send sequence on one CPU with preemption (or IRQs) disabled,
 * and start every payload at slot 0, which discards any partial stage left
 * behind.
 *
 * gpueb_ipi_send_staged() consumes the staged payload even when it fails, so a
 * retry after -EBUSY has to stage the payload again before sending.
 */
int gpueb_ipi_stage(uint32_t first_slot, uint64_t pair0, uint64_t pair1);
int gpueb_ipi_send_staged(uint32_t chan_id, uint32_t nr_slots);

/*
 * Publish the AP timebase into the IPI_ID_TIMER slots. GPUEB polls these slots
 * while the AP writes them, so the write order and the barriers between them
 * are part of the contract.
 */
int gpueb_ipi_ts_update(uint32_t header, uint64_t tick, uint64_t ts);

#endif /* GPUEB_IPI_H */
