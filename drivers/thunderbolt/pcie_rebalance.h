/* SPDX-License-Identifier: GPL-2.0 */
/*
 * Dynamic PCIe bridge MMIO window rebalancing for Thunderbolt switches whose
 * internal non-hotplug endpoints (e.g. OWC ThunderBay ASM1164 AHCI) finish
 * link training after early boot PCI enumeration gave 100% of the switch's
 * MMIO window to a sibling HotPlug+ daisy-chain port.
 */
#ifndef _DRIVERS_THUNDERBOLT_PCIE_REBALANCE_H
#define _DRIVERS_THUNDERBOLT_PCIE_REBALANCE_H

#include <linux/errno.h>
#include <linux/ioport.h>
#include <linux/kernel.h>
#include <linux/sizes.h>
#include <linux/types.h>

static inline u32 tb_icm_encode_bridge_mmio_window(resource_size_t region_start,
						   resource_size_t region_end,
						   bool enabled)
{
	if (!enabled)
		return 0x0000fff0U;

	return ((u32)(region_start >> 16) & 0x0000fff0U) |
	       ((u32)region_end & 0xfff00000U);
}

static inline bool tb_icm_plan_mmio_tail_trim(resource_size_t win_start,
					      resource_size_t win_end,
					      resource_size_t max_used_end,
					      bool have_used,
					      resource_size_t reclaim_size,
					      resource_size_t *target_end)
{
	resource_size_t reclaim_aligned;
	resource_size_t min_keep_end;

	if (!reclaim_size || win_end <= win_start)
		return false;

	reclaim_aligned = ALIGN(reclaim_size, SZ_1M);
	if (have_used && max_used_end >= win_start)
		min_keep_end = ALIGN(max_used_end + 1, SZ_1M) - 1;
	else
		min_keep_end = win_start + SZ_1M - 1;

	if (win_end <= min_keep_end || win_end - min_keep_end < reclaim_aligned)
		return false;

	*target_end = win_end - reclaim_aligned;
	return true;
}

static inline int tb_icm_trim_resource_tree_tail(struct resource *res,
						 resource_size_t target_end)
{
	struct resource *child, *next;
	int err;

	if (!res)
		return -EINVAL;

	for (child = res->child; child; child = next) {
		next = child->sibling;
		err = tb_icm_trim_resource_tree_tail(child, target_end);
		if (err)
			return err;
	}

	if (!res->parent || res->end <= target_end)
		return 0;

	if (res->start > target_end) {
		if (res->child)
			return -EBUSY;
		return release_resource(res);
	}

	return adjust_resource(res, res->start, target_end - res->start + 1);
}

#endif /* _DRIVERS_THUNDERBOLT_PCIE_REBALANCE_H */
