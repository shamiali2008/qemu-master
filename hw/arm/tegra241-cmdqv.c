/*
 * Copyright (C) 2025, NVIDIA CORPORATION
 * NVIDIA Tegra241 CMDQ-Virtualization extension for SMMUv3
 *
 * Written by Nicolin Chen, Shameer Kolothum
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "qemu/log.h"

#include "hw/arm/smmuv3.h"
#include "smmuv3-accel.h"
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

static void tegra241_cmdqv_write(void *opaque, hwaddr offset, uint64_t value,
                                 unsigned size)
{
    Tegra241CMDQV *cmdqv = (Tegra241CMDQV *)opaque;
    Error *local_err = NULL;

    if (!cmdqv->vcmdq_page0) {
        tegra241_cmdqv_init_vcmdq_page0(cmdqv, &local_err);
        if (local_err) {
            error_report_err(local_err);
            local_err = NULL;
        }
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
