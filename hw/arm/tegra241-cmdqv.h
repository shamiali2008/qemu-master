/*
 * Copyright (C) 2025, NVIDIA CORPORATION
 * NVIDIA Tegra241 CMDQ-Virtualiisation extension for SMMUv3
 *
 * Written by Nicolin Chen, Shameer Kolothum
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#ifndef HW_TEGRA241_CMDQV_H
#define HW_TEGRA241_CMDQV_H

#include CONFIG_DEVICES

#define TEGRA241_CMDQV_IO_LEN 0x50000

typedef struct Tegra241CMDQV {
    struct iommu_viommu_tegra241_cmdqv cmdqv_data;
    SMMUv3State *smmu;
    MemoryRegion mmio_cmdqv;
    qemu_irq irq;
    MemoryRegion mmio_vcmdq_page;
    MemoryRegion mmio_vintf_page;
    void *vcmdq_page0;
} Tegra241CMDQV;

#define VCMDQ_REG_PAGE_SIZE 0x10000

#ifdef CONFIG_TEGRA241_CMDQV
bool tegra241_cmdqv_alloc_viommu(SMMUv3State *s, HostIOMMUDeviceIOMMUFD *idev,
                                 uint32_t *out_viommu_id, Error **errp);
void tegra241_cmdqv_init(SMMUv3State *s);
#else
static inline void tegra241_cmdqv_init(SMMUv3State *s)
{
}
static inline bool
tegra241_cmdqv_alloc_viommu(SMMUv3State *s, HostIOMMUDeviceIOMMUFD *idev,
                            uint32_t *out_viommu_id, Error **errp)
{
    return true;
}
#endif

#endif /* HW_TEGRA241_CMDQV_H */
