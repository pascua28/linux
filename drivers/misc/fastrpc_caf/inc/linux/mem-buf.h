/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Minimal mem-buf compatibility shim for mainline Linux kernels without
 * downstream QTI Gunyah/CPZ mem-buf hypervisor tracking.
 *
 * All HLOS DMA-BUFs are reported as exclusively owned by QCOM_SCM_VMID_HLOS
 * (non-secure), matching standard single-VM Linux behavior.
 */
#ifndef _FASTRPC_CAF_MEM_BUF_H
#define _FASTRPC_CAF_MEM_BUF_H

#include <linux/dma-buf.h>
#include <linux/firmware/qcom/qcom_scm.h>

static inline int mem_buf_current_vmid(void)
{
	return QCOM_SCM_VMID_HLOS;
}

static inline int mem_buf_dma_buf_get_vmperm(struct dma_buf *dmabuf,
					     const int **vmids,
					     const int **perms,
					     int *nr_acl_entries)
{
	static const int hlos_vmid = QCOM_SCM_VMID_HLOS;
	static const int hlos_perm = QCOM_SCM_PERM_RWX;

	if (!dmabuf || !vmids || !perms || !nr_acl_entries)
		return -EINVAL;

	*vmids = &hlos_vmid;
	*perms = &hlos_perm;
	*nr_acl_entries = 1;
	return 0;
}

#endif /* _FASTRPC_CAF_MEM_BUF_H */
