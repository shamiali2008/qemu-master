/*
 * Copyright (C) 2025, NVIDIA CORPORATION
 * NVIDIA Tegra241 CMDQ-Virtualization extension for SMMUv3
 *
 * Written by Nicolin Chen, Shameer Kolothum
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "qemu/error-report.h"
#include "qemu/log.h"
#include "trace.h"
#include <math.h>

#include "hw/arm/smmuv3.h"
#include "hw/irq.h"
#include "smmuv3-accel.h"
#include "smmuv3-internal.h"
#include "system/ramblock.h"
#include "exec/ramlist.h"
#include "tegra241-cmdqv.h"

static bool tegra241_cmdqv_init_vcmdq_page0(Tegra241CMDQV *cmdqv, Error **errp)
{
    SMMUv3State *smmu = cmdqv->smmu;
    SMMUv3AccelState *s_accel = smmu->s_accel;
    IOMMUFDViommu *viommu;
    char *name;

    if (!s_accel) {
        return true;
    }

    viommu = &s_accel->viommu;
    if (!iommufd_backend_viommu_mmap(viommu->iommufd, viommu->viommu_id,
                                     VCMDQ_REG_PAGE_SIZE,
                                     cmdqv->cmdqv_data.out_vintf_mmap_offset,
                                     &cmdqv->vcmdq_page0, errp)) {
        cmdqv->vcmdq_page0 = NULL;
        return false;
    }

    name = g_strdup_printf("%s vcmdq", memory_region_name(&cmdqv->mmio_cmdqv));
    memory_region_init_ram_device_ptr(&cmdqv->mmio_vcmdq_page,
                                      memory_region_owner(&cmdqv->mmio_cmdqv),
                                      name, 0x10000, cmdqv->vcmdq_page0);
    memory_region_add_subregion_overlap(&cmdqv->mmio_cmdqv, 0x10000,
                                        &cmdqv->mmio_vcmdq_page, 1);
    g_free(name);

    name = g_strdup_printf("%s vintf", memory_region_name(&cmdqv->mmio_cmdqv));
    memory_region_init_ram_device_ptr(&cmdqv->mmio_vintf_page,
                                      memory_region_owner(&cmdqv->mmio_cmdqv),
                                      name, 0x10000, cmdqv->vcmdq_page0);
    memory_region_add_subregion_overlap(&cmdqv->mmio_cmdqv, 0x30000,
                                        &cmdqv->mmio_vintf_page, 1);
    g_free(name);

    return true;
}

/* Note that offset aligns down to 0x1000 */
static uint64_t tegra241_cmdqv_read_vintf(Tegra241CMDQV *cmdqv, hwaddr offset)
{
    int i;

    switch (offset) {
    case A_VINTF0_CONFIG:
        return cmdqv->vintf_config;
    case A_VINTF0_STATUS:
        return cmdqv->vintf_status;
    case A_VINTF0_LVCMDQ_ERR_MAP_0 ... A_VINTF0_LVCMDQ_ERR_MAP_3:
        i = (offset - A_VINTF0_LVCMDQ_ERR_MAP_0) / 4;
        return cmdqv->vintf_cmdq_err_map[i];
    default:
        qemu_log_mask(LOG_UNIMP, "%s unhandled read access at 0x%" PRIx64 "\n",
                      __func__, offset);
        return 0;
    }
}

/* Note that offset aligns down to 0x10000 */
static uint64_t tegra241_cmdqv_read_vcmdq(Tegra241CMDQV *cmdqv, hwaddr offset,
                                          int index)
{
    uint32_t *ptr = NULL;
    uint64_t off;

    /*
     * Each VCMDQ instance occupies a 128 byte region (0x80).
     * The hardware layout is:
     *   vcmdq_page0 + (index * 0x80) + (offset - 0x10000)
     */
    if (cmdqv->vcmdq_page0) {
        off = (0x80 * index) + (offset - 0x10000);
        ptr = (uint32_t *)(cmdqv->vcmdq_page0 + off);
    }

    switch (offset) {
    case A_VCMDQ0_CONS_INDX:
        if (ptr) {
            cmdqv->vcmdq_cons_indx[index] = *ptr;
        }
        return cmdqv->vcmdq_cons_indx[index];
    case A_VCMDQ0_PROD_INDX:
        if (ptr) {
            cmdqv->vcmdq_prod_indx[index] = *ptr;
        }
        return cmdqv->vcmdq_prod_indx[index];
    case A_VCMDQ0_CONFIG:
        if (ptr) {
            cmdqv->vcmdq_config[index] = *ptr;
        }
        return cmdqv->vcmdq_config[index];
    case A_VCMDQ0_STATUS:
        if (ptr) {
            cmdqv->vcmdq_status[index] = *ptr;
        }
        return cmdqv->vcmdq_status[index];
    case A_VCMDQ0_GERROR:
        if (ptr) {
            cmdqv->vcmdq_gerror[index] = *ptr;
        }
        return cmdqv->vcmdq_gerror[index];
    case A_VCMDQ0_GERRORN:
        if (ptr) {
            cmdqv->vcmdq_gerrorn[index] = *ptr;
        }
        return cmdqv->vcmdq_gerrorn[index];
    case A_VCMDQ0_BASE_L:
        return cmdqv->vcmdq_base[index];
    case A_VCMDQ0_BASE_H:
        return cmdqv->vcmdq_base[index] >> 32;
    case A_VCMDQ0_CONS_INDX_BASE_DRAM_L:
        return cmdqv->vcmdq_cons_indx_base[index];
    case A_VCMDQ0_CONS_INDX_BASE_DRAM_H:
        return cmdqv->vcmdq_cons_indx_base[index] >> 32;
    default:
        qemu_log_mask(LOG_UNIMP,
                      "%s unhandled read access at 0x%" PRIx64 "\n",
                      __func__, offset);
        return 0;
    }
}

static void tegra241_cmdqv_event_read(void *opaque)
{
    Tegra241CMDQV *cmdqv = opaque;
    struct {
        struct iommufd_vevent_header hdr;
        struct iommu_vevent_tegra241_cmdqv vevent;
    } buf;
    ssize_t readsz = sizeof(buf);
    uint32_t last_seq = cmdqv->last_event_seq;
    ssize_t bytes;

    bytes = read(cmdqv->veventq->veventq_fd, &buf, readsz);
    if (bytes <= 0) {
        if (errno == EAGAIN || errno == EINTR) {
            return;
        }
        error_report("Tegra241 CMDQV: vEVENTQ: read failed (%s)",
                     strerror(errno));
        return;
    }

    if (bytes < readsz) {
        error_report("Tegra241 CMDQV: vEVENTQ: incomplete read (%zd/%zd bytes)",
                     bytes, readsz);
        return;
    }

    if (buf.hdr.flags & IOMMU_VEVENTQ_FLAG_LOST_EVENTS) {
        error_report("Tegra241 CMDQV: vEVENTQ has lost events");
        return;
    }

    /* Check sequence in hdr for lost events if any */
    if (cmdqv->event_start) {
        uint32_t expected = (last_seq == INT_MAX) ? 0 : last_seq + 1;

        if (buf.hdr.sequence != expected) {
            uint32_t delta;

            if (buf.hdr.sequence >= last_seq) {
                delta = buf.hdr.sequence - last_seq;
            } else {
                /* Handle wraparound from INT_MAX */
                delta = (INT_MAX - last_seq) + buf.hdr.sequence + 1;
            }
            error_report("Tegra241 CMDQV: vEVENTQ: detected lost %u event(s)",
                         delta - 1);
        }
    }

    if (buf.vevent.lvcmdq_err_map[0] || buf.vevent.lvcmdq_err_map[1]) {
        cmdqv->vintf_cmdq_err_map[0] =
            buf.vevent.lvcmdq_err_map[0] & 0xffffffff;
        cmdqv->vintf_cmdq_err_map[1] =
            (buf.vevent.lvcmdq_err_map[0] >> 32) & 0xffffffff;
        cmdqv->vintf_cmdq_err_map[2] =
            buf.vevent.lvcmdq_err_map[1] & 0xffffffff;
        cmdqv->vintf_cmdq_err_map[3] =
            (buf.vevent.lvcmdq_err_map[1] >> 32) & 0xffffffff;
        for (int i = 0; i < 4; i++) {
            cmdqv->cmdq_err_map[i] = cmdqv->vintf_cmdq_err_map[i];
        }
        cmdqv->vi_err_map[0] |= 0x1;
        qemu_irq_pulse(cmdqv->irq);
        trace_tegra241_cmdqv_err_map(
        cmdqv->vintf_cmdq_err_map[3], cmdqv->vintf_cmdq_err_map[2],
        cmdqv->vintf_cmdq_err_map[1], cmdqv->vintf_cmdq_err_map[0]);
    }

    cmdqv->last_event_seq = buf.hdr.sequence;
    cmdqv->event_start = true;
}

static void tegra241_cmdqv_free_veventq(Tegra241CMDQV *cmdqv)
{
    SMMUv3State *smmu = cmdqv->smmu;
    SMMUv3AccelState *s_accel = smmu->s_accel;
    IOMMUFDViommu *viommu = &s_accel->viommu;
    IOMMUFDVeventq *veventq = cmdqv->veventq;

    if (!veventq) {
        return;
    }

    iommufd_backend_free_id(viommu->iommufd, veventq->veventq_id);
    g_free(veventq);
    cmdqv->veventq = NULL;
}

static bool tegra241_cmdqv_alloc_veventq(Tegra241CMDQV *cmdqv, Error **errp)
{
    SMMUv3State *smmu = cmdqv->smmu;
    SMMUv3AccelState *s_accel = smmu->s_accel;
    IOMMUFDViommu *viommu = &s_accel->viommu;
    IOMMUFDVeventq *veventq;
    uint32_t veventq_id;
    uint32_t veventq_fd;

    if (cmdqv->veventq) {
        return true;
    }

    if (!iommufd_backend_alloc_veventq(viommu->iommufd, viommu->viommu_id,
                                       IOMMU_VEVENTQ_TYPE_TEGRA241_CMDQV,
                                       1 << 16, &veventq_id, &veventq_fd,
                                       errp)) {
        error_append_hint(errp, "Tegra241 CMDQV: failed to alloc veventq");
        return false;
    }

    veventq = g_new(IOMMUFDVeventq, 1);
    veventq->veventq_id = veventq_id;
    veventq->veventq_fd = veventq_fd;
    veventq->viommu = viommu;
    cmdqv->veventq = veventq;

    /* Set up event handler for veventq fd */
    fcntl(veventq_fd, F_SETFL, O_NONBLOCK);
    qemu_set_fd_handler(veventq_fd, tegra241_cmdqv_event_read, NULL, cmdqv);
    return true;
}

static uint64_t tegra241_cmdqv_read(void *opaque, hwaddr offset, unsigned size)
{
    Tegra241CMDQV *cmdqv = (Tegra241CMDQV *)opaque;
    Error *local_err = NULL;
    int index;

    if (!cmdqv->vcmdq_page0) {
        tegra241_cmdqv_init_vcmdq_page0(cmdqv, &local_err);
        if (local_err) {
            error_report_err(local_err);
            local_err = NULL;
        }
    }

    if (offset > TEGRA241_CMDQV_IO_LEN) {
        qemu_log_mask(LOG_UNIMP,
                      "%s offset 0x%" PRIx64 " off limit (0x50000)\n", __func__,
                      offset);
        return 0;
    }

    /* Fallback to cached register values */
    switch (offset) {
    case A_CONFIG:
        return cmdqv->config;
    case A_PARAM:
        return cmdqv->param;
    case A_STATUS:
        return cmdqv->status;
    case A_VI_ERR_MAP ... A_VI_ERR_MAP_1:
        return cmdqv->vi_err_map[(offset - A_VI_ERR_MAP) / 4];
    case A_VI_INT_MASK ... A_VI_INT_MASK_1:
        return cmdqv->vi_int_mask[(offset - A_VI_INT_MASK) / 4];
    case A_CMDQ_ERR_MAP ... A_CMDQ_ERR_MAP_3:
        return cmdqv->cmdq_err_map[(offset - A_CMDQ_ERR_MAP) / 4];
    case A_CMDQ_ALLOC_MAP_0 ... A_CMDQ_ALLOC_MAP_127:
        return cmdqv->cmdq_alloc_map[(offset - A_CMDQ_ALLOC_MAP_0) / 4];
    case A_VINTF0_CONFIG ... A_VINTF0_LVCMDQ_ERR_MAP_3:
        return tegra241_cmdqv_read_vintf(cmdqv, offset);
    case A_VI_VCMDQ0_CONS_INDX ... A_VI_VCMDQ127_GERRORN:
        offset -= 0x20000;
        QEMU_FALLTHROUGH;
    case A_VCMDQ0_CONS_INDX ... A_VCMDQ127_GERRORN:
        /*
         * Align offset down to 0x10000 while extracting the index:
         *   VCMDQ0_CONS_INDX  (0x10000) => 0x10000, 0
         *   VCMDQ1_CONS_INDX  (0x10080) => 0x10000, 1
         *   VCMDQ2_CONS_INDX  (0x10100) => 0x10000, 2
         *   ...
         *   VCMDQ127_CONS_INDX (0x13f80) => 0x10000, 127
         */
        index = (offset - 0x10000) / 0x80;
        return tegra241_cmdqv_read_vcmdq(cmdqv, offset - 0x80 * index, index);
    case A_VI_VCMDQ0_BASE_L ... A_VI_VCMDQ127_CONS_INDX_BASE_DRAM_H:
        offset -= 0x20000;
        QEMU_FALLTHROUGH;
    case A_VCMDQ0_BASE_L ... A_VCMDQ127_CONS_INDX_BASE_DRAM_H:
        /*
         * Align offset down to 0x20000 while extracting the index:
         *   VCMDQ0_BASE_L  (0x20000) => 0x20000, 0
         *   VCMDQ1_BASE_L  (0x20080) => 0x20000, 1
         *   VCMDQ2_BASE_L  (0x20100) => 0x20000, 2
         *   ...
         *   VCMDQ127_BASE_L (0x23f80) => 0x20000, 127
         */
        index = (offset - 0x20000) / 0x80;
        return tegra241_cmdqv_read_vcmdq(cmdqv, offset - 0x80 * index, index);
    default:
        qemu_log_mask(LOG_UNIMP, "%s unhandled read access at 0x%" PRIx64 "\n",
                      __func__, offset);
        return 0;
    }
}

/* Note that offset aligns down to 0x1000 */
static void tegra241_cmdqv_write_vintf(Tegra241CMDQV *cmdqv, hwaddr offset,
                                       uint64_t value, unsigned size)
{
    switch (offset) {
    case A_VINTF0_CONFIG:
        /* Strip off HYP_OWN setting from guest kernel */
        value &= ~R_VINTF0_CONFIG_HYP_OWN_MASK;

        cmdqv->vintf_config = value;
        if (value & R_VINTF0_CONFIG_ENABLE_MASK) {
            cmdqv->vintf_status |= R_VINTF0_STATUS_ENABLE_OK_MASK;
        } else {
            cmdqv->vintf_status &= ~R_VINTF0_STATUS_ENABLE_OK_MASK;
        }
        break;
    default:
        qemu_log_mask(LOG_UNIMP, "%s unhandled write access at 0x%" PRIx64 "\n",
                      __func__, offset);
        return;
    }
}

static bool tegra241_cmdqv_setup_vcmdq(Tegra241CMDQV *cmdqv, int index,
                                       Error **errp)
{
    SMMUv3State *smmu = cmdqv->smmu;
    SMMUv3AccelState *s_accel = smmu->s_accel;
    uint64_t base_mask = (uint64_t)R_VCMDQ0_BASE_L_ADDR_MASK |
                         (uint64_t)R_VCMDQ0_BASE_H_ADDR_MASK << 32;
    uint64_t addr = cmdqv->vcmdq_base[index] & base_mask;
    uint64_t log2 = cmdqv->vcmdq_base[index] & R_VCMDQ0_BASE_L_LOG2SIZE_MASK;
    uint64_t size = 1ULL << (log2 + 4);
    IOMMUFDHWqueue *vcmdq = cmdqv->vcmdq[index];
    IOMMUFDViommu *viommu;
    IOMMUFDHWqueue *hw_queue;
    uint32_t hw_queue_id;

    /* Ignore any invalid address. This may come as part of reset etc */
    if (!cpu_physical_memory_is_ram(addr)) {
        return true;
    }

    if (vcmdq) {
        iommufd_backend_free_id(s_accel->viommu.iommufd, vcmdq->hw_queue_id);
        cmdqv->vcmdq[index] = NULL;
        g_free(vcmdq);
    }

    if (!tegra241_cmdqv_alloc_veventq(cmdqv, errp)) {
        return false;
    }

    viommu = &s_accel->viommu;
    if (!iommufd_backend_alloc_hw_queue(viommu->iommufd, viommu->viommu_id,
                                        IOMMU_HW_QUEUE_TYPE_TEGRA241_CMDQV,
                                        index, addr, size, &hw_queue_id,
                                        errp)) {
        tegra241_cmdqv_free_veventq(cmdqv);
        return false;
    }
    hw_queue = g_new(IOMMUFDHWqueue, 1);
    hw_queue->hw_queue_id = hw_queue_id;
    hw_queue->viommu = viommu;

    cmdqv->vcmdq[index] = hw_queue;
    return true;
}

/* Note that offset aligns down to 0x10000 */
static void
tegra241_cmdqv_write_vcmdq(Tegra241CMDQV *cmdqv, hwaddr offset, int index,
                           uint64_t value, unsigned size, Error **errp)
{
    uint32_t *ptr = NULL;
    uint64_t off;

    if (cmdqv->vcmdq_page0) {
        off = (0x80 * index) + (offset - 0x10000);
        ptr = (uint32_t *)(cmdqv->vcmdq_page0 + off);
    }

    switch (offset) {
    case A_VCMDQ0_CONS_INDX:
        if (ptr) {
            *ptr = value;
        }
        cmdqv->vcmdq_cons_indx[index] = value;
        return;
    case A_VCMDQ0_PROD_INDX:
        if (ptr) {
            *ptr = value;
        }
        cmdqv->vcmdq_prod_indx[index] = (uint32_t)value;
        return;
    case A_VCMDQ0_CONFIG:
        if (ptr) {
            *ptr = (uint32_t)value;
        } else {
            if (value & R_VCMDQ0_CONFIG_CMDQ_EN_MASK) {
                cmdqv->vcmdq_status[index] |= R_VCMDQ0_STATUS_CMDQ_EN_OK_MASK;
            } else {
                cmdqv->vcmdq_status[index] &= ~R_VCMDQ0_STATUS_CMDQ_EN_OK_MASK;
            }
        }
        cmdqv->vcmdq_config[index] = (uint32_t)value;
        return;
    case A_VCMDQ0_GERRORN:
        if (ptr) {
            *ptr = (uint32_t)value;
        }
        cmdqv->vcmdq_gerrorn[index] = (uint32_t)value;
        return;
    case A_VCMDQ0_BASE_L:
        if (size == 8) {
            cmdqv->vcmdq_base[index] = value;
        } else if (size == 4) {
            cmdqv->vcmdq_base[index] =
                (cmdqv->vcmdq_base[index] & 0xffffffff00000000ULL) |
                (value & 0xffffffffULL);
        }
        tegra241_cmdqv_setup_vcmdq(cmdqv, index, errp);
        return;
    case A_VCMDQ0_BASE_H:
        cmdqv->vcmdq_base[index] =
            (cmdqv->vcmdq_base[index] & 0xffffffffULL) |
            ((uint64_t)value << 32);
        tegra241_cmdqv_setup_vcmdq(cmdqv, index, errp);
        return;
    case A_VCMDQ0_CONS_INDX_BASE_DRAM_L:
        if (size == 8) {
            cmdqv->vcmdq_cons_indx_base[index] = value;
        } else if (size == 4) {
            cmdqv->vcmdq_cons_indx_base[index] =
                (cmdqv->vcmdq_cons_indx_base[index] & 0xffffffff00000000ULL) |
                (value & 0xffffffffULL);
        }
        return;
    case A_VCMDQ0_CONS_INDX_BASE_DRAM_H:
        cmdqv->vcmdq_cons_indx_base[index] =
            (cmdqv->vcmdq_cons_indx_base[index] & 0xffffffffULL) |
            ((uint64_t)value << 32);
        return;
    default:
        qemu_log_mask(LOG_UNIMP,
                      "%s unhandled write access at 0x%" PRIx64 "\n",
                      __func__, offset);
        return;
    }
}

static void tegra241_cmdqv_write(void *opaque, hwaddr offset, uint64_t value,
                                 unsigned size)
{
    Tegra241CMDQV *cmdqv = (Tegra241CMDQV *)opaque;
    Error *local_err = NULL;
    int index;

    if (!cmdqv->vcmdq_page0) {
        tegra241_cmdqv_init_vcmdq_page0(cmdqv, &local_err);
        if (local_err) {
            error_report_err(local_err);
            local_err = NULL;
        }
    }

    if (offset > TEGRA241_CMDQV_IO_LEN) {
        qemu_log_mask(LOG_UNIMP,
                      "%s offset 0x%" PRIx64 " off limit (0x50000)\n", __func__,
                      offset);
        return;
    }

    switch (offset) {
    case A_CONFIG:
        cmdqv->config = value;
        if (value & R_CONFIG_CMDQV_EN_MASK) {
            cmdqv->status |= R_STATUS_CMDQV_ENABLED_MASK;
        } else {
            cmdqv->status &= ~R_STATUS_CMDQV_ENABLED_MASK;
        }
        break;
    case A_VI_INT_MASK ... A_VI_INT_MASK_1:
        cmdqv->vi_int_mask[(offset - A_VI_INT_MASK) / 4] = value;
        break;
    case A_CMDQ_ALLOC_MAP_0 ... A_CMDQ_ALLOC_MAP_127:
        cmdqv->cmdq_alloc_map[(offset - A_CMDQ_ALLOC_MAP_0) / 4] = value;
        break;
    case A_VINTF0_CONFIG ... A_VINTF0_LVCMDQ_ERR_MAP_3:
        tegra241_cmdqv_write_vintf(cmdqv, offset, value, size);
        break;
    case A_VI_VCMDQ0_CONS_INDX ... A_VI_VCMDQ127_GERRORN:
        offset -= 0x20000;
        QEMU_FALLTHROUGH;
    case A_VCMDQ0_CONS_INDX ... A_VCMDQ127_GERRORN:
        /*
         * Align offset down to 0x10000 while extracting the index:
         *   VCMDQ0_CONS_INDX  (0x10000) => 0x10000, 0
         *   VCMDQ1_CONS_INDX  (0x10080) => 0x10000, 1
         *   VCMDQ2_CONS_INDX  (0x10100) => 0x10000, 2
         *   ...
         *   VCMDQ127_CONS_INDX (0x13f80) => 0x10000, 127
         */
        index = (offset - 0x10000) / 0x80;
        tegra241_cmdqv_write_vcmdq(cmdqv, offset - 0x80 * index, index, value,
                                   size, &local_err);
        break;
    case A_VI_VCMDQ0_BASE_L ... A_VI_VCMDQ127_CONS_INDX_BASE_DRAM_H:
        offset -= 0x20000;
        QEMU_FALLTHROUGH;
    case A_VCMDQ0_BASE_L ... A_VCMDQ127_CONS_INDX_BASE_DRAM_H:
        /*
         * Align offset down to 0x20000 while extracting the index:
         *   VCMDQ0_BASE_L  (0x20000) => 0x20000, 0
         *   VCMDQ1_BASE_L  (0x20080) => 0x20000, 1
         *   VCMDQ2_BASE_L  (0x20100) => 0x20000, 2
         *   ...
         *   VCMDQ127_BASE_L (0x23f80) => 0x20000, 127
         */
        index = (offset - 0x20000) / 0x80;
        tegra241_cmdqv_write_vcmdq(cmdqv, offset - 0x80 * index, index, value,
                                   size, &local_err);
        break;
    default:
        qemu_log_mask(LOG_UNIMP, "%s unhandled write access at 0x%" PRIx64 "\n",
                      __func__, offset);
    }

    if (local_err) {
        error_report_err(local_err);
    }
}

static const MemoryRegionOps mmio_cmdqv_ops = {
    .read = tegra241_cmdqv_read,
    .write = tegra241_cmdqv_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
};

bool tegra241_cmdqv_alloc_viommu(SMMUv3State *s, HostIOMMUDeviceIOMMUFD *idev,
                                 uint32_t *out_viommu_id, Error **errp)
{
    Tegra241CMDQV *cmdqv = s->cmdqv;

    if (!iommufd_backend_alloc_viommu(idev->iommufd, idev->devid,
                                      IOMMU_VIOMMU_TYPE_TEGRA241_CMDQV,
                                      idev->hwpt_id, &cmdqv->cmdqv_data,
                                      sizeof(cmdqv->cmdqv_data), out_viommu_id,
                                      errp)) {
        error_append_hint(errp, "NVIDIA Tegra241 CMDQV is unsupported");
        s->tegra241_cmdqv = false;
        return false;
    }
    return true;
}

static size_t tegra241_cmdqv_min_ram_pagesize(void)
{
    RAMBlock *rb;
    size_t pg, min_pg = SIZE_MAX;

    RAMBLOCK_FOREACH(rb) {
        MemoryRegion *mr = rb->mr;

        /* Only consider real RAM regions */
        if (!mr || !memory_region_is_ram(mr)) {
            continue;
        }

        /* Skip RAM regions that are not backed by a memory-backend */
        if (!object_dynamic_cast(mr->owner, TYPE_MEMORY_BACKEND)) {
            continue;
        }

        pg = qemu_ram_pagesize(rb);
        if (pg && pg < min_pg) {
            min_pg = pg;
        }
    }

    return (min_pg == SIZE_MAX) ? qemu_real_host_page_size() : min_pg;
}

static void tegra241_cmdqv_init_regs(SMMUv3State *s, Tegra241CMDQV *cmdqv)
{
    SMMUv3AccelState *s_accel = s->s_accel;
    uint32_t data_type = IOMMU_HW_INFO_TYPE_TEGRA241_CMDQV;
    struct iommu_hw_info_tegra241_cmdqv cmdqv_info;
    SMMUv3AccelDevice *accel_dev;
    Error *local_err = NULL;
    size_t pgsize;
    uint64_t caps;
    uint32_t val;
    int i;

    if (QLIST_EMPTY(&s_accel->device_list)) {
        error_report("tegra241-cmdqv=on: requires at least one cold-plugged "
                     "vfio-pci device");
        goto out_err;
    }

    accel_dev = QLIST_FIRST(&s_accel->device_list);
    if (!iommufd_backend_get_device_info(accel_dev->idev->iommufd,
                                         accel_dev->idev->devid,
                                         &data_type, &cmdqv_info,
                                         sizeof(cmdqv_info), &caps,
                                         NULL, &local_err)) {
        error_append_hint(&local_err, "Failed to get Host CMDQV device info");
        error_report_err(local_err);
        goto out_err;
    }

    if (data_type != IOMMU_HW_INFO_TYPE_TEGRA241_CMDQV) {
        error_report("Wrong data type (%d) from Host CMDQV device info",
                     data_type);
        goto out_err;
    }
    if (cmdqv_info.version != TEGRA241_CMDQV_VERSION) {
        error_report("Wrong version (%d) from Host CMDQV device info",
                     cmdqv_info.version);
        goto out_err;
    }
    if (cmdqv_info.log2vcmdqs != TEGRA241_CMDQV_NUM_CMDQ_LOG2) {
        error_report("Wrong num of cmdqs (%d) from Host CMDQV device info",
                     cmdqv_info.version);
        goto out_err;
    }
    if (cmdqv_info.log2vsids != TEGRA241_CMDQV_NUM_SID_PER_VM_LOG2) {
        error_report("Wrong num of SID per VM (%d) from Host CMDQV device info",
                     cmdqv_info.version);
        goto out_err;
    }

    cmdqv->config = V_CONFIG_RESET;
    cmdqv->param =
        FIELD_DP32(cmdqv->param, PARAM, CMDQV_VER, TEGRA241_CMDQV_VERSION);
    cmdqv->param = FIELD_DP32(cmdqv->param, PARAM, CMDQV_NUM_CMDQ_LOG2,
                          TEGRA241_CMDQV_NUM_CMDQ_LOG2);
    cmdqv->param = FIELD_DP32(cmdqv->param, PARAM, CMDQV_NUM_SID_PER_VM_LOG2,
                          TEGRA241_CMDQV_NUM_SID_PER_VM_LOG2);
    trace_tegra241_cmdqv_init_regs(cmdqv->param);
    cmdqv->status = R_STATUS_CMDQV_ENABLED_MASK;
    for (i = 0; i < 2; i++) {
        cmdqv->vi_err_map[i] = 0;
        cmdqv->vi_int_mask[i] = 0;
        cmdqv->cmdq_err_map[i] = 0;
    }
    cmdqv->vintf_config = 0;
    cmdqv->vintf_status = 0;
    for (i = 0; i < 4; i++) {
        cmdqv->vintf_cmdq_err_map[i] = 0;
    }
    for (i = 0; i < 128; i++) {
        cmdqv->cmdq_alloc_map[i] = 0;
        cmdqv->vcmdq_cons_indx[i] = 0;
        cmdqv->vcmdq_prod_indx[i] = 0;
        cmdqv->vcmdq_config[i] = 0;
        cmdqv->vcmdq_status[i] = 0;
        cmdqv->vcmdq_gerror[i] = 0;
        cmdqv->vcmdq_gerrorn[i] = 0;
        cmdqv->vcmdq_base[i] = 0;
        cmdqv->vcmdq_cons_indx_base[i] = 0;
    }

    /*
     * CMDQ must not cross a physical RAM backend page. Adjust CMDQS so the
     * queue fits entirely within the smallest backend page size.
     * FIXME: Migration support requires this to be taken care.
     */
    pgsize = tegra241_cmdqv_min_ram_pagesize();
    val = FIELD_EX32(s->idr[1], IDR1, CMDQS);
    s->idr[1] = FIELD_DP32(s->idr[1], IDR1, CMDQS, MIN(log2(pgsize) - 4, val));

    return;

out_err:
    exit(1);
}

void tegra241_cmdqv_reset(SMMUv3State *s)
{
    SMMUv3AccelState *s_accel = s->s_accel;
    Tegra241CMDQV *cmdqv = s->cmdqv;
    int i;

    if (!s_accel || !cmdqv) {
        return;
    }

    for (i = 127; i >= 0; i--) {
        if (cmdqv->vcmdq[i]) {
            iommufd_backend_free_id(s_accel->viommu.iommufd,
                                    cmdqv->vcmdq[i]->hw_queue_id);
            g_free(cmdqv->vcmdq[i]);
            cmdqv->vcmdq[i] = NULL;
        }
    }
    tegra241_cmdqv_init_regs(s, cmdqv);
}

void tegra241_cmdqv_init(SMMUv3State *s)
{
    SysBusDevice *sbd = SYS_BUS_DEVICE(OBJECT(s));
    Tegra241CMDQV *cmdqv;

    if (!s->tegra241_cmdqv) {
        return;
    }

    cmdqv = g_new0(Tegra241CMDQV, 1);
    memory_region_init_io(&cmdqv->mmio_cmdqv, OBJECT(s), &mmio_cmdqv_ops, cmdqv,
                          "tegra241-cmdqv", TEGRA241_CMDQV_IO_LEN);
    sysbus_init_mmio(sbd, &cmdqv->mmio_cmdqv);
    sysbus_init_irq(sbd, &cmdqv->irq);
    cmdqv->smmu = s;
    s->cmdqv = cmdqv;
}
