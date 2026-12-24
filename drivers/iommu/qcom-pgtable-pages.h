/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef __QCOM_PGTABLE_PAGES_H
#define __QCOM_PGTABLE_PAGES_H

#include <linux/mm.h>
#include "iommu-pages.h"

/* one zeroed page for a table, counted as page table memory */
static inline struct page *qcom_pgtable_alloc_page(gfp_t gfp)
{
	void *virt = iommu_alloc_pages_sz(gfp, PAGE_SIZE);

	return virt ? virt_to_page(virt) : NULL;
}

static inline void qcom_pgtable_free_page(struct page *page)
{
	iommu_free_pages(page_address(page));
}

#endif /* __QCOM_PGTABLE_PAGES_H */
