/*
 * Rockchip RK3588 SCMI server
 *
 * The RK3588 firmware exposes SCMI through the SMC transport rather
 * than through a mailbox.  This model provides the shared memory area
 * and a minimal server implementing the Base and Clock protocols.  It
 * is intended to let a guest exercise the standard arm,scmi-smc path
 * without running a complete BL31 image.
 *
 * Copyright (C) 2026 Process Mission
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "qapi/error.h"
#include "qemu/bswap.h"
#include "hw/arm/arm-smc.h"
#include "hw/core/qdev-properties.h"
#include "hw/core/sysbus.h"
#include "hw/misc/rk3588-scmci.h"
#include "system/memory.h"
#include "system/reset.h"
#include "target/arm/cpu.h"
#include "target/arm/internals.h"

#define RK3588_SCMI_SHORT_NAME_SIZE     16
#define RK3588_SCMI_MAX_STR_SIZE        64
#define RK3588_SCMI_RESP_MAX            256
#define RK3588_SCMI_CLOCK_RATE          1000000000ULL
#define RK3588_SCMI_CLOCK_NAME          "qemu-scmc-clk"

/* SCMI shared memory layout, see Linux struct scmi_shared_mem. */
#define SCMI_SHMEM_RESERVED             0x00
#define SCMI_SHMEM_CHANNEL_STATUS       0x04
#define SCMI_SHMEM_RESERVED1            0x08
#define SCMI_SHMEM_FLAGS                0x10
#define SCMI_SHMEM_LENGTH               0x14
#define SCMI_SHMEM_MSG_HEADER           0x18
#define SCMI_SHMEM_MSG_PAYLOAD          0x1c

#define SCMI_SHMEM_CHANNEL_FREE         BIT(0)
#define SCMI_SHMEM_CHANNEL_ERROR        BIT(1)

#define SCMI_MSG_ID(hdr)                ((hdr) & 0xff)
#define SCMI_MSG_PROTOCOL(hdr)          (((hdr) >> 10) & 0xff)

#define SCMI_PROTOCOL_BASE              0x10
#define SCMI_PROTOCOL_CLOCK             0x14

#define SCMI_SUCCESS                    0
#define SCMI_ERR_SUPPORT                (-1)
#define SCMI_ERR_PARAMS                 (-2)

#define SCMI_BASE_PROTOCOL_VERSION      0x00020001
#define SCMI_CLOCK_PROTOCOL_VERSION     0x00020000

#define SCMI_CLOCK_STATE_CONTROL_ALLOWED BIT(31)
#define SCMI_CLOCK_RATE_CONTROL_ALLOWED  BIT(29)

#define SCMI_CLOCK_SET_ASYNC            BIT(0)

struct RK3588SCMIState {
    /*< private >*/
    SysBusDevice parent_obj;

    /*< public >*/
    MemoryRegion shmem;
    uint8_t *shmem_ptr;
    uint64_t clock_rate;
    uint32_t clock_config;
    bool smc_registered;
};

static uint32_t rk3588_scmi_rd32(RK3588SCMIState *s, hwaddr offset)
{
    return ldl_le_p(s->shmem_ptr + offset);
}

static void rk3588_scmi_wr32(RK3588SCMIState *s, hwaddr offset, uint32_t value)
{
    stl_le_p(s->shmem_ptr + offset, value);
}

static void rk3588_scmi_put_name(uint8_t *dst, const char *name)
{
    size_t len = strlen(name);

    memset(dst, 0, RK3588_SCMI_SHORT_NAME_SIZE);
    memcpy(dst, name, MIN(len, RK3588_SCMI_SHORT_NAME_SIZE));
}

static int32_t rk3588_scmi_base_protocol(RK3588SCMIState *s, uint8_t msg_id,
                                          const uint8_t *req, size_t req_len,
                                          uint8_t *resp, size_t *resp_len)
{
    uint32_t value;

    switch (msg_id) {
    case 0x0: /* PROTOCOL_VERSION */
        stl_le_p(resp, SCMI_BASE_PROTOCOL_VERSION);
        *resp_len = 4;
        return SCMI_SUCCESS;

    case 0x1: /* PROTOCOL_ATTRIBUTES */
        resp[0] = 1; /* one implemented protocol: Clock */
        resp[1] = 1; /* one agent */
        resp[2] = 0;
        resp[3] = 0;
        *resp_len = 4;
        return SCMI_SUCCESS;

    case 0x2: /* PROTOCOL_MESSAGE_ATTRIBUTES */
        if (req_len < 4) {
            return SCMI_ERR_PARAMS;
        }
        stl_le_p(resp, 0);
        *resp_len = 4;
        return SCMI_SUCCESS;

    case 0x3: /* BASE_DISCOVER_VENDOR */
    case 0x4: /* BASE_DISCOVER_SUB_VENDOR */
        rk3588_scmi_put_name(resp, "QEMU");
        *resp_len = RK3588_SCMI_SHORT_NAME_SIZE;
        return SCMI_SUCCESS;

    case 0x5: /* BASE_DISCOVER_IMPLEMENT_VERSION */
        stl_le_p(resp, 1);
        *resp_len = 4;
        return SCMI_SUCCESS;

    case 0x6: /* BASE_DISCOVER_LIST_PROTOCOLS */
        if (req_len < 4) {
            return SCMI_ERR_PARAMS;
        }
        value = ldl_le_p(req);
        if (value == 0) {
            stl_le_p(resp, 1);
            resp[4] = SCMI_PROTOCOL_CLOCK;
            resp[5] = 0;
            resp[6] = 0;
            resp[7] = 0;
            *resp_len = 8;
        } else {
            stl_le_p(resp, 0);
            *resp_len = 4;
        }
        return SCMI_SUCCESS;

    case 0x7: /* BASE_DISCOVER_AGENT */
        if (req_len < 4) {
            return SCMI_ERR_PARAMS;
        }
        value = ldl_le_p(req);
        stl_le_p(resp, value);
        rk3588_scmi_put_name(resp + 4, "QEMU");
        *resp_len = 4 + RK3588_SCMI_SHORT_NAME_SIZE;
        return SCMI_SUCCESS;

    default:
        return SCMI_ERR_SUPPORT;
    }
}

static int32_t rk3588_scmi_clock_protocol(RK3588SCMIState *s, uint8_t msg_id,
                                           const uint8_t *req, size_t req_len,
                                           uint8_t *resp, size_t *resp_len)
{
    uint32_t id;
    uint32_t flags;
    uint64_t rate;

    switch (msg_id) {
    case 0x0: /* PROTOCOL_VERSION */
        stl_le_p(resp, SCMI_CLOCK_PROTOCOL_VERSION);
        *resp_len = 4;
        return SCMI_SUCCESS;

    case 0x1: /* PROTOCOL_ATTRIBUTES */
        stw_le_p(resp, 1); /* one clock */
        resp[2] = 0;
        resp[3] = 0;
        *resp_len = 4;
        return SCMI_SUCCESS;

    case 0x2: /* PROTOCOL_MESSAGE_ATTRIBUTES */
        if (req_len < 4) {
            return SCMI_ERR_PARAMS;
        }
        stl_le_p(resp, 0);
        *resp_len = 4;
        return SCMI_SUCCESS;

    case 0x3: /* CLOCK_ATTRIBUTES */
        if (req_len < 4) {
            return SCMI_ERR_PARAMS;
        }
        id = ldl_le_p(req);
        if (id != 0) {
            return SCMI_ERR_PARAMS;
        }
        stl_le_p(resp, SCMI_CLOCK_STATE_CONTROL_ALLOWED |
                       SCMI_CLOCK_RATE_CONTROL_ALLOWED);
        rk3588_scmi_put_name(resp + 4, RK3588_SCMI_CLOCK_NAME);
        stl_le_p(resp + 4 + RK3588_SCMI_SHORT_NAME_SIZE, 0);
        *resp_len = 4 + RK3588_SCMI_SHORT_NAME_SIZE + 4;
        return SCMI_SUCCESS;

    case 0x4: /* CLOCK_DESCRIBE_RATES */
        if (req_len < 8) {
            return SCMI_ERR_PARAMS;
        }
        id = ldl_le_p(req);
        flags = ldl_le_p(req + 4);
        if (id != 0) {
            return SCMI_ERR_PARAMS;
        }
        if (flags == 0) {
            stl_le_p(resp, 1); /* one discrete rate follows */
            stl_le_p(resp + 4, (uint32_t)s->clock_rate);
            stl_le_p(resp + 8, (uint32_t)(s->clock_rate >> 32));
            *resp_len = 12;
        } else {
            stl_le_p(resp, 0);
            *resp_len = 4;
        }
        return SCMI_SUCCESS;

    case 0x5: /* CLOCK_RATE_SET */
        if (req_len < 16) {
            return SCMI_ERR_PARAMS;
        }
        flags = ldl_le_p(req);
        id = ldl_le_p(req + 4);
        if (id != 0) {
            return SCMI_ERR_PARAMS;
        }
        rate = ldl_le_p(req + 8) | ((uint64_t)ldl_le_p(req + 12) << 32);
        s->clock_rate = rate;
        *resp_len = 0;
        return (flags & SCMI_CLOCK_SET_ASYNC) ? SCMI_ERR_SUPPORT
                                             : SCMI_SUCCESS;

    case 0x6: /* CLOCK_RATE_GET */
        if (req_len < 4) {
            return SCMI_ERR_PARAMS;
        }
        id = ldl_le_p(req);
        if (id != 0) {
            return SCMI_ERR_PARAMS;
        }
        stl_le_p(resp, (uint32_t)s->clock_rate);
        stl_le_p(resp + 4, (uint32_t)(s->clock_rate >> 32));
        *resp_len = 8;
        return SCMI_SUCCESS;

    case 0x8: /* CLOCK_NAME_GET */
        if (req_len < 4) {
            return SCMI_ERR_PARAMS;
        }
        id = ldl_le_p(req);
        if (id != 0) {
            return SCMI_ERR_PARAMS;
        }
        memset(resp, 0, 4 + RK3588_SCMI_MAX_STR_SIZE);
        memcpy(resp + 4, RK3588_SCMI_CLOCK_NAME,
               strlen(RK3588_SCMI_CLOCK_NAME));
        *resp_len = 4 + RK3588_SCMI_MAX_STR_SIZE;
        return SCMI_SUCCESS;

    case 0x7: /* CLOCK_CONFIG_SET */
        if (req_len < 8) {
            return SCMI_ERR_PARAMS;
        }
        id = ldl_le_p(req);
        if (id != 0) {
            return SCMI_ERR_PARAMS;
        }
        s->clock_config = ldl_le_p(req + 4);
        *resp_len = 0;
        return SCMI_SUCCESS;

    case 0xb: /* CLOCK_CONFIG_GET */
        if (req_len < 4) {
            return SCMI_ERR_PARAMS;
        }
        id = ldl_le_p(req);
        if (id != 0) {
            return SCMI_ERR_PARAMS;
        }
        stl_le_p(resp, 0);
        stl_le_p(resp + 4, s->clock_config);
        stl_le_p(resp + 8, 0);
        *resp_len = 12;
        return SCMI_SUCCESS;

    default:
        return SCMI_ERR_SUPPORT;
    }
}

static void rk3588_scmi_process(RK3588SCMIState *s)
{
    uint32_t channel_status = rk3588_scmi_rd32(s, SCMI_SHMEM_CHANNEL_STATUS);
    uint32_t length = rk3588_scmi_rd32(s, SCMI_SHMEM_LENGTH);
    uint32_t header = rk3588_scmi_rd32(s, SCMI_SHMEM_MSG_HEADER);
    uint32_t protocol = SCMI_MSG_PROTOCOL(header);
    uint32_t msg_id = SCMI_MSG_ID(header);
    const uint8_t *req = s->shmem_ptr + SCMI_SHMEM_MSG_PAYLOAD;
    uint8_t resp[RK3588_SCMI_RESP_MAX];
    size_t req_len;
    size_t resp_len = 0;
    int32_t status;

    memset(resp, 0, sizeof(resp));

    if (channel_status & SCMI_SHMEM_CHANNEL_ERROR) {
        return;
    }

    if (length < 4 || length - 4 > RK3588_SCMI_SHMEM_SIZE -
                                         SCMI_SHMEM_MSG_PAYLOAD) {
        status = SCMI_ERR_PARAMS;
        resp_len = 0;
    } else {
        req_len = length - 4;

        switch (protocol) {
        case SCMI_PROTOCOL_BASE:
            status = rk3588_scmi_base_protocol(s, msg_id, req, req_len,
                                                resp, &resp_len);
            break;
        case SCMI_PROTOCOL_CLOCK:
            status = rk3588_scmi_clock_protocol(s, msg_id, req, req_len,
                                                 resp, &resp_len);
            break;
        default:
            status = SCMI_ERR_SUPPORT;
            resp_len = 0;
            break;
        }
    }

    if (resp_len > RK3588_SCMI_RESP_MAX) {
        status = SCMI_ERR_PARAMS;
        resp_len = 0;
    }


    rk3588_scmi_wr32(s, SCMI_SHMEM_MSG_HEADER, header);
    rk3588_scmi_wr32(s, SCMI_SHMEM_LENGTH, 8 + resp_len);
    rk3588_scmi_wr32(s, SCMI_SHMEM_MSG_PAYLOAD, (uint32_t)status);
    if (resp_len) {
        memcpy(s->shmem_ptr + SCMI_SHMEM_MSG_PAYLOAD + 4, resp, resp_len);
    }
    rk3588_scmi_wr32(s, SCMI_SHMEM_CHANNEL_STATUS,
                     SCMI_SHMEM_CHANNEL_FREE |
                     (status != SCMI_SUCCESS ? SCMI_SHMEM_CHANNEL_ERROR : 0));
}

static bool rk3588_scmi_smc_handler(CPUState *cs, void *opaque)
{
    RK3588SCMIState *s = RK3588_SCMCI(opaque);
    CPUARMState *env = &ARM_CPU(cs)->env;
    uint64_t func_id = is_a64(env) ? env->xregs[0] : env->regs[0];

    if (func_id != RK3588_SCMI_SMC_ID) {
        return false;
    }

    rk3588_scmi_process(s);

    if (is_a64(env)) {
        env->xregs[0] = 0;
    } else {
        env->regs[0] = 0;
    }
    return true;
}

MemoryRegion *rk3588_scmi_get_shmem(RK3588SCMIState *s)
{
    return &s->shmem;
}

static void rk3588_scmi_reset(void *opaque)
{
    RK3588SCMIState *s = opaque;

    memset(s->shmem_ptr, 0, RK3588_SCMI_SHMEM_SIZE);
    rk3588_scmi_wr32(s, SCMI_SHMEM_CHANNEL_STATUS, SCMI_SHMEM_CHANNEL_FREE);
    s->clock_rate = RK3588_SCMI_CLOCK_RATE;
    s->clock_config = 0;
}

static void rk3588_scmi_realize(DeviceState *dev, Error **errp)
{
    RK3588SCMIState *s = RK3588_SCMCI(dev);

    if (arm_register_smc_handler(RK3588_SCMI_SMC_ID, rk3588_scmi_smc_handler,
                                 s) < 0) {
        error_setg(errp, "rk3588-scmci: SMC function is already registered");
        return;
    }
    s->smc_registered = true;
    qemu_register_reset(rk3588_scmi_reset, s);
}

static void rk3588_scmi_unrealize(DeviceState *dev)
{
    RK3588SCMIState *s = RK3588_SCMCI(dev);

    if (s->smc_registered) {
        arm_unregister_smc_handler(RK3588_SCMI_SMC_ID,
                                   rk3588_scmi_smc_handler);
        s->smc_registered = false;
    }
    qemu_unregister_reset(rk3588_scmi_reset, s);
}

static void rk3588_scmi_instance_init(Object *obj)
{
    RK3588SCMIState *s = RK3588_SCMCI(obj);

    memory_region_init_ram(&s->shmem, obj, TYPE_RK3588_SCMCI,
                           RK3588_SCMI_SHMEM_SIZE, &error_fatal);
    s->shmem_ptr = memory_region_get_ram_ptr(&s->shmem);
}

static void rk3588_scmi_class_init(ObjectClass *oc, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(oc);

    dc->realize = rk3588_scmi_realize;
    dc->unrealize = rk3588_scmi_unrealize;
    dc->desc = "Rockchip RK3588 SCMI server";
    dc->user_creatable = false;
}

static const TypeInfo rk3588_scmi_typeinfo = {
    .name = TYPE_RK3588_SCMCI,
    .parent = TYPE_SYS_BUS_DEVICE,
    .instance_size = sizeof(RK3588SCMIState),
    .instance_init = rk3588_scmi_instance_init,
    .class_init = rk3588_scmi_class_init,
};

static void rk3588_scmi_register_types(void)
{
    type_register_static(&rk3588_scmi_typeinfo);
}

type_init(rk3588_scmi_register_types)
