/*
 * Copyright (C) 2025, NVIDIA CORPORATION
 * NVIDIA Tegra241 CMDQ-Virtualization extension for SMMUv3
 *
 * Written by Nicolin Chen, Shameer Kolothum
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"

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

static uint64_t tegra241_cmdqv_read(void *opaque, hwaddr offset, unsigned size)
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

    return 0;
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
