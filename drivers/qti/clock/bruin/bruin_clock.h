/*
 * Copyright (c) 2026, Qualcomm Technologies, Inc. and/or its subsidiaries.
 *
 * SPDX-License-Identifier: BSD-3-Clause
 *
 * Clock init sequences shared by the bruin SoCs. Each chipset calls the ones
 * for the blocks it has.
 */

#ifndef BRUIN_CLOCK_H
#define BRUIN_CLOCK_H

/* bruin_clock.c */
void bruin_clock_mem_core_init(void);
void bruin_clock_boot_imem_release(void);

/* bruin_clock_gpu.c */
int bruin_clock_gpu_init(void);
void bruin_clock_gpu_gdsc_disable(void);

#endif /* BRUIN_CLOCK_H */
