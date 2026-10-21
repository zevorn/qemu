/*
 * ARM SMC call dispatch
 *
 * Board and SoC models can register handlers for vendor or firmware
 * SMC calling convention function IDs.  The dispatch happens before the
 * architectural SMC exception handling and before QEMU's PSCI emulation,
 * so a machine can implement firmware services which share the SMC
 * conduit with PSCI.
 *
 * Copyright (C) 2026 Process Mission
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#ifndef HW_ARM_ARM_SMC_H
#define HW_ARM_ARM_SMC_H

#include "qemu/typedefs.h"

typedef bool (*ARMSCMCHandler)(CPUState *cs, void *opaque);

/*
 * Register a handler for one SMCCC function ID.  The handler returns
 * true when it has handled the call and updated the CPU registers
 * (including the return value in x0/r0).  Returns 0 on success and a
 * negative value if the function ID is already registered.
 */
int arm_register_smc_handler(uint64_t func_id, ARMSCMCHandler handler,
                             void *opaque);
void arm_unregister_smc_handler(uint64_t func_id, ARMSCMCHandler handler);

#endif /* HW_ARM_ARM_SMC_H */
