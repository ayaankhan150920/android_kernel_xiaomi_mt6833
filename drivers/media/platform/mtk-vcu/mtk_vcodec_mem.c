/*
 * Copyright (c) 2017 MediaTek Inc.
 * Author: Yunfei Dong <yunfei.dong@mediatek.com>
 *
 * This program is free software; you can redistribute it and/or modify
 * it under the terms of the GNU General Public License version 2 as
 * published by the Free Software Foundation.
 *
 * This program is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 * GNU General Public License for more details.
 */

#include "mtk_vcodec_mem.h"

/*
 * #undef pr_debug
 * #define pr_debug pr_info
 */

#ifdef CONFIG_MTK_ION
#include <linux/ktime.h>
#include <linux/moduleparam.h>
#include <linux/scatterlist.h>
#include "ion_priv.h"
#include "mtk/mtk_ion.h"

/*
 * vpud's working buffers can be up to 128MB. Getting them from the page
 * allocator is slow when little memory is free, so take the pages from ION and
 * map them for the VCU as before. The 32-bit vpud's library asked ION for
 * cached memory from the camera heap (ion_alloc_camera), so do the same. It
 * is only the source of the pages: user space still picks a cached or uncached
 * mapping by the mmap offset. Falls back to vb2-dma-contig if anything fails.
 */
struct vcu_buf {
	struct device *dev;
	struct ion_handle *handle;
	struct sg_table sgt;
	dma_addr_t iova;
	void *vaddr;
	void *dc_priv;	/* set when the buffer came from vb2-dma-contig */
	unsigned long size;
	struct list_head idle;
};

/*
 * Getting and mapping a buffer can take hundreds of ms once free memory is
 * low, which stalls the start of a recording. Keep the last freed ones, mapped,
 * and hand them out again.
 */
#define VCU_IDLE_MAX_ONE	(8UL << 20)

static unsigned int idle_buffer_mb = 24;
module_param(idle_buffer_mb, uint, 0644);
MODULE_PARM_DESC(idle_buffer_mb, "freed video buffers to keep for reuse, MB");

static LIST_HEAD(vcu_idle);	/* newest first */
static unsigned long vcu_idle_bytes;
static DEFINE_MUTEX(vcu_idle_lock);

static struct ion_client *vcu_ion_client;
static DEFINE_MUTEX(vcu_ion_lock);

static struct ion_client *vcu_ion_get_client(void)
{
	struct ion_client *client;

	mutex_lock(&vcu_ion_lock);
	if (!vcu_ion_client && g_ion_device) {
		client = ion_client_create(g_ion_device, "mtk_vcu");
		if (!IS_ERR_OR_NULL(client))
			vcu_ion_client = client;
	}
	client = vcu_ion_client;
	mutex_unlock(&vcu_ion_lock);

	return client;
}

static int vcu_buf_from_ion(struct vcu_buf *buf, unsigned long size,
			    s64 *pages_ms)
{
	struct ion_client *client = vcu_ion_get_client();
	struct scatterlist *src, *dst;
	struct sg_table *pages;
	unsigned long mapped = 0;
	dma_addr_t next;
	ktime_t start;
	int i, nents, ret;

	if (!client)
		return -ENODEV;

	start = ktime_get();
	buf->handle = ion_alloc(client, size, 0, ION_HEAP_CAMERA_MASK,
				ION_FLAG_CACHED | ION_FLAG_CACHED_NEEDS_SYNC);
	*pages_ms = ktime_ms_delta(ktime_get(), start);
	if (IS_ERR_OR_NULL(buf->handle))
		return -ENOMEM;

	buf->vaddr = ion_map_kernel(client, buf->handle);
	if (IS_ERR_OR_NULL(buf->vaddr)) {
		ret = -ENOMEM;
		goto err_free;
	}

	/* Mapping writes into the table, so do not hand it ION's own */
	pages = buf->handle->buffer->sg_table;
	ret = sg_alloc_table(&buf->sgt, pages->nents, GFP_KERNEL);
	if (ret)
		goto err_unmap_kernel;
	dst = buf->sgt.sgl;
	for_each_sg(pages->sgl, src, pages->nents, i) {
		sg_set_page(dst, sg_page(src), src->length, src->offset);
		dst = sg_next(dst);
	}

	nents = dma_map_sg(buf->dev, buf->sgt.sgl, buf->sgt.orig_nents,
			   DMA_BIDIRECTIONAL);
	if (nents <= 0) {
		ret = -ENOMEM;
		goto err_free_table;
	}

	/* The VCU is given one address and a length */
	next = sg_dma_address(buf->sgt.sgl);
	for_each_sg(buf->sgt.sgl, dst, nents, i) {
		if (sg_dma_address(dst) != next)
			break;
		next += sg_dma_len(dst);
		mapped += sg_dma_len(dst);
	}
	if (mapped < size) {
		ret = -EFBIG;
		goto err_unmap_sg;
	}
	buf->iova = sg_dma_address(buf->sgt.sgl);

	return 0;

err_unmap_sg:
	dma_unmap_sg(buf->dev, buf->sgt.sgl, buf->sgt.orig_nents,
		     DMA_BIDIRECTIONAL);
err_free_table:
	sg_free_table(&buf->sgt);
err_unmap_kernel:
	ion_unmap_kernel(client, buf->handle);
err_free:
	ion_free(client, buf->handle);

	return ret;
}

static void vcu_buf_release(struct vcu_buf *buf)
{
	dma_unmap_sg(buf->dev, buf->sgt.sgl, buf->sgt.orig_nents,
		     DMA_BIDIRECTIONAL);
	sg_free_table(&buf->sgt);
	ion_unmap_kernel(vcu_ion_client, buf->handle);
	ion_free(vcu_ion_client, buf->handle);
	kfree(buf);
}

static struct vcu_buf *vcu_idle_take(struct device *dev, unsigned long size)
{
	struct vcu_buf *buf, *found = NULL;

	mutex_lock(&vcu_idle_lock);
	list_for_each_entry(buf, &vcu_idle, idle) {
		if (buf->size == size && buf->dev == dev) {
			list_del(&buf->idle);
			vcu_idle_bytes -= size;
			found = buf;
			break;
		}
	}
	mutex_unlock(&vcu_idle_lock);

	if (found) {
		/* A fresh buffer is zeroed, and the last video must not show */
		memset(found->vaddr, 0, PAGE_ALIGN(size));
		dma_sync_sg_for_device(dev, found->sgt.sgl,
				       found->sgt.orig_nents,
				       DMA_BIDIRECTIONAL);
	}

	return found;
}

static void vcu_idle_add(struct vcu_buf *buf)
{
	unsigned long max = (unsigned long)READ_ONCE(idle_buffer_mb) << 20;
	struct vcu_buf *old, *tmp;
	LIST_HEAD(drop);

	mutex_lock(&vcu_idle_lock);
	if (buf->size <= VCU_IDLE_MAX_ONE) {
		list_add(&buf->idle, &vcu_idle);
		vcu_idle_bytes += buf->size;
		buf = NULL;
	}
	while (vcu_idle_bytes > max) {
		old = list_last_entry(&vcu_idle, struct vcu_buf, idle);
		list_move(&old->idle, &drop);
		vcu_idle_bytes -= old->size;
	}
	mutex_unlock(&vcu_idle_lock);

	if (buf)
		vcu_buf_release(buf);
	list_for_each_entry_safe(old, tmp, &drop, idle)
		vcu_buf_release(old);
}

static void *vcu_buf_alloc(struct device *dev, unsigned long attrs,
	unsigned long size, enum dma_data_direction dma_dir, gfp_t gfp_flags)
{
	const struct vb2_mem_ops *dc = &vb2_dma_contig_memops;
	struct vcu_buf *buf;
	ktime_t start = ktime_get();
	s64 ms, pages_ms = 0;
	int ret;

	buf = vcu_idle_take(dev, size);
	if (buf)
		return buf;

	buf = kzalloc(sizeof(*buf), GFP_KERNEL);
	if (!buf)
		return ERR_PTR(-ENOMEM);
	buf->dev = dev;
	buf->size = size;

	ret = vcu_buf_from_ion(buf, size, &pages_ms);
	if (ret) {
		pr_info("[VCU] %lu bytes from ION failed (%d), using dma-contig\n",
			size, ret);
		buf->dc_priv = dc->alloc(dev, attrs, size, dma_dir, gfp_flags);
		if (IS_ERR_OR_NULL(buf->dc_priv)) {
			kfree(buf);
			return ERR_PTR(-ENOMEM);
		}
		buf->iova = *(dma_addr_t *)dc->cookie(buf->dc_priv);
		buf->vaddr = dc->vaddr(buf->dc_priv);
	} else {
		pr_info_once("[VCU] video buffers come from ION\n");
	}

	ms = ktime_ms_delta(ktime_get(), start);
	if (ms >= 20)
		pr_info("[VCU] slow buffer alloc: %lu bytes in %lld ms (pages %lld ms)\n",
			size, ms, pages_ms);

	return buf;
}

static void vcu_buf_put(void *buf_priv)
{
	struct vcu_buf *buf = buf_priv;

	if (buf->dc_priv) {
		vb2_dma_contig_memops.put(buf->dc_priv);
		kfree(buf);
	} else {
		vcu_idle_add(buf);
	}
}

static void *vcu_buf_cookie(void *buf_priv)
{
	return &((struct vcu_buf *)buf_priv)->iova;
}

static void *vcu_buf_vaddr(void *buf_priv)
{
	return ((struct vcu_buf *)buf_priv)->vaddr;
}

/* The four operations the VCU queue uses */
static const struct vb2_mem_ops vcu_buf_memops = {
	.alloc	= vcu_buf_alloc,
	.put	= vcu_buf_put,
	.cookie	= vcu_buf_cookie,
	.vaddr	= vcu_buf_vaddr,
};
#else
#define vcu_buf_memops vb2_dma_contig_memops
#endif

struct mtk_vcu_queue *mtk_vcu_mem_init(struct device *dev,
	struct device *cmdq_dev)
{
	struct mtk_vcu_queue *vcu_queue;

	pr_debug("Allocate new vcu queue !\n");
	vcu_queue = kzalloc(sizeof(struct mtk_vcu_queue), GFP_KERNEL);
	if (vcu_queue == NULL) {
		pr_info("Allocate new vcu queue fail!\n");
		return NULL;
	}
	INIT_LIST_HEAD(&vcu_queue->pa_pages.list);
	vcu_queue->mem_ops = &vcu_buf_memops;
	vcu_queue->dev = dev;
	vcu_queue->cmdq_dev = cmdq_dev;
	vcu_queue->num_buffers = 0;
	vcu_queue->map_buf_pa = 0;
	mutex_init(&vcu_queue->mmap_lock);

	return vcu_queue;
}

void mtk_vcu_mem_release(struct mtk_vcu_queue *vcu_queue)
{
	struct mtk_vcu_mem *vcu_buffer;
	unsigned int buffer;
	struct vcu_pa_pages *tmp;
	struct list_head *p, *q;

	mutex_lock(&vcu_queue->mmap_lock);
	pr_debug("Release vcu queue !\n");
	if (vcu_queue->num_buffers != 0) {
		for (buffer = 0; buffer < vcu_queue->num_buffers; buffer++) {
			vcu_buffer = &vcu_queue->bufs[buffer];
			if (vcu_buffer->dbuf == NULL)
				vcu_queue->mem_ops->put(vcu_buffer->mem_priv);
			else
				fput(vcu_buffer->dbuf->file);

			pr_debug("Free %d dbuf = %p size = %d mem_priv = %lx ref_cnt = %d\n",
				 buffer, vcu_buffer->dbuf,
				 (unsigned int)vcu_buffer->size,
				 (unsigned long)vcu_buffer->mem_priv,
				 atomic_read(&vcu_buffer->ref_cnt));
		}
	}

	list_for_each_safe(p, q, &vcu_queue->pa_pages.list) {
		tmp = list_entry(p, struct vcu_pa_pages, list);
		cmdq_mbox_buf_free(
			vcu_queue->cmdq_dev,
			(void *)(unsigned long)tmp->kva,
			(dma_addr_t)tmp->pa);
		pr_info("Free cmdq pa %llx ref_cnt = %d\n", tmp->pa,
			atomic_read(&tmp->ref_cnt));
		list_del(p);
		kfree(tmp);
	}
	mutex_unlock(&vcu_queue->mmap_lock);
	kfree(vcu_queue);
	vcu_queue = NULL;
}

void *mtk_vcu_set_buffer(struct mtk_vcu_queue *vcu_queue,
	struct mem_obj *mem_buff_data, struct vb2_buffer *src_vb,
	struct vb2_buffer *dst_vb)
{
	struct mtk_vcu_mem *vcu_buffer;
	unsigned int num_buffers, plane;
	unsigned int buffer;
	dma_addr_t *dma_addr = NULL;
	struct dma_buf *dbuf = NULL;
	void *mem_priv;
	int op;

	pr_debug("[%s] %d iova = %llx src_vb = %p dst_vb = %p\n",
		__func__, vcu_queue->num_buffers, mem_buff_data->iova,
		src_vb, dst_vb);

	mutex_lock(&vcu_queue->mmap_lock);
	num_buffers = vcu_queue->num_buffers;
	if (mem_buff_data->len > CODEC_ALLOCATE_MAX_BUFFER_SIZE ||
		mem_buff_data->len == 0U || num_buffers >= CODEC_MAX_BUFFER) {
		pr_info("Set buffer fail: buffer len = %u num_buffers = %d !!\n",
			   mem_buff_data->len, num_buffers);
		mutex_unlock(&vcu_queue->mmap_lock);
		return ERR_PTR(-EINVAL);
	}

	for (buffer = 0; buffer < num_buffers; buffer++) {
		vcu_buffer = &vcu_queue->bufs[buffer];
		if (mem_buff_data->iova == (u64)vcu_buffer->iova) {
			atomic_inc(&vcu_buffer->ref_cnt);
			mem_priv = vcu_buffer->mem_priv;
			mutex_unlock(&vcu_queue->mmap_lock);
			return mem_priv;
		}
	}

	vcu_buffer = &vcu_queue->bufs[num_buffers];
	if (dbuf == NULL && src_vb != NULL)
		for (plane = 0; plane < src_vb->num_planes; plane++) {
			dma_addr = src_vb->vb2_queue->mem_ops->cookie(
				src_vb->planes[plane].mem_priv);
			if (*dma_addr == mem_buff_data->iova) {
				dbuf = src_vb->planes[plane].dbuf;
				vcu_buffer->size = src_vb->planes[plane].length;
				vcu_buffer->mem_priv = src_vb->planes[plane].mem_priv;
				op = DMA_TO_DEVICE;
				pr_debug("src size = %d mem_buff_data len = %d\n",
					(unsigned int)vcu_buffer->size,
					(unsigned int)mem_buff_data->len);
			}
		}
	if (dbuf == NULL && dst_vb != NULL)
		for (plane = 0; plane < dst_vb->num_planes; plane++) {
			dma_addr = dst_vb->vb2_queue->mem_ops->cookie(
				dst_vb->planes[plane].mem_priv);
			if (*dma_addr == mem_buff_data->iova) {
				dbuf = dst_vb->planes[plane].dbuf;
				vcu_buffer->size = dst_vb->planes[plane].length;
				vcu_buffer->mem_priv = dst_vb->planes[plane].mem_priv;
				op = DMA_FROM_DEVICE;
				pr_debug("dst size = %d mem_buff_data len = %d\n",
					(unsigned int)vcu_buffer->size,
					(unsigned int)mem_buff_data->len);
			}
		}

	if (dbuf == NULL) {
		mutex_unlock(&vcu_queue->mmap_lock);
		pr_debug("Set buffer not found: buffer len = %u iova = %llx !!\n",
			   mem_buff_data->len, mem_buff_data->iova);
		return ERR_PTR(-ENOMEM);
	}
	vcu_buffer->dbuf = dbuf;
	vcu_buffer->iova = *dma_addr;
	get_file(dbuf->file);
	vcu_queue->num_buffers++;
	atomic_set(&vcu_buffer->ref_cnt, 1);
	mem_priv = vcu_buffer->mem_priv;
	pr_debug("[%s] Num_buffers = %d iova = %llx dbuf = %p size = %d mem_priv = %lx\n",
		__func__, vcu_queue->num_buffers, mem_buff_data->iova,
		vcu_buffer->dbuf, (unsigned int)vcu_buffer->size,
		(unsigned long)mem_priv);
	mutex_unlock(&vcu_queue->mmap_lock);

	return mem_priv;
}

void *mtk_vcu_get_buffer(struct mtk_vcu_queue *vcu_queue,
						 struct mem_obj *mem_buff_data)
{
	void *cook, *dma_addr;
	struct mtk_vcu_mem *vcu_buffer;
	unsigned int buffers;
	void *mem_priv;

	mutex_lock(&vcu_queue->mmap_lock);
	buffers = vcu_queue->num_buffers;
	if (mem_buff_data->len > CODEC_ALLOCATE_MAX_BUFFER_SIZE ||
		mem_buff_data->len == 0U || buffers >= CODEC_MAX_BUFFER) {
		pr_info("Get buffer fail: buffer len = %u num_buffers = %d !!\n",
			   mem_buff_data->len, buffers);
		mutex_unlock(&vcu_queue->mmap_lock);
		return ERR_PTR(-EINVAL);
	}

	vcu_buffer = &vcu_queue->bufs[buffers];
	vcu_buffer->mem_priv = vcu_queue->mem_ops->alloc(vcu_queue->dev, 0,
		mem_buff_data->len, 0, 0);
	vcu_buffer->size = mem_buff_data->len;
	vcu_buffer->dbuf = NULL;
	if (IS_ERR_OR_NULL(vcu_buffer->mem_priv)) {
		mutex_unlock(&vcu_queue->mmap_lock);
		return ERR_PTR(-ENOMEM);
	}

	cook = vcu_queue->mem_ops->vaddr(vcu_buffer->mem_priv);
	dma_addr = vcu_queue->mem_ops->cookie(vcu_buffer->mem_priv);

	mem_buff_data->iova = *(dma_addr_t *)dma_addr;
	vcu_buffer->iova = *(dma_addr_t *)dma_addr;
	mem_buff_data->va = CODEC_MSK((unsigned long)cook);
	mem_buff_data->pa = 0;
	vcu_queue->num_buffers++;
	atomic_set(&vcu_buffer->ref_cnt, 1);
	mem_priv = vcu_buffer->mem_priv;

	pr_debug("[%s] Num_buffers = %d iova = %llx va = %llx size = %d mem_priv = %lx\n",
		__func__, vcu_queue->num_buffers, mem_buff_data->iova,
		mem_buff_data->va, (unsigned int)vcu_buffer->size,
		(unsigned long)mem_priv);
	mutex_unlock(&vcu_queue->mmap_lock);

	return mem_priv;
}

void *mtk_vcu_get_page(struct mtk_vcu_queue *vcu_queue,
						 struct mem_obj *mem_buff_data)
{
	dma_addr_t temp_pa = 0;
	void *mem_priv;
	struct vcu_pa_pages *tmp;

	mem_priv =
		cmdq_mbox_buf_alloc(vcu_queue->cmdq_dev, &temp_pa);
	tmp = kmalloc(sizeof(struct vcu_pa_pages), GFP_KERNEL);
	if (!tmp)
		return ERR_PTR(-ENOMEM);

	mutex_lock(&vcu_queue->mmap_lock);
	tmp->pa = temp_pa;
	mem_buff_data->pa = temp_pa;
	tmp->kva = (unsigned long)mem_priv;
	mem_buff_data->va = CODEC_MSK((unsigned long)mem_priv);
	mem_buff_data->iova = 0;
	atomic_set(&tmp->ref_cnt, 1);
	list_add_tail(&tmp->list, &vcu_queue->pa_pages.list);
	mutex_unlock(&vcu_queue->mmap_lock);

	return mem_priv;
}

int mtk_vcu_free_buffer(struct mtk_vcu_queue *vcu_queue,
						struct mem_obj *mem_buff_data)
{
	struct mtk_vcu_mem *vcu_buffer;
	void *cook, *dma_addr;
	unsigned int buffer, num_buffers, last_buffer;
	int ret = -EINVAL;

	mutex_lock(&vcu_queue->mmap_lock);
	num_buffers = vcu_queue->num_buffers;
	if (num_buffers != 0U) {
		for (buffer = 0; buffer < num_buffers; buffer++) {
			vcu_buffer = &vcu_queue->bufs[buffer];
			if (vcu_buffer->dbuf != NULL)
				continue;
			cook = vcu_queue->mem_ops->vaddr(vcu_buffer->mem_priv);
			dma_addr =
				vcu_queue->mem_ops->cookie(
				    vcu_buffer->mem_priv);

			if (mem_buff_data->va == CODEC_MSK((unsigned long)cook) &&
			mem_buff_data->iova == *(dma_addr_t *)dma_addr &&
				mem_buff_data->len == vcu_buffer->size &&
				atomic_read(&vcu_buffer->ref_cnt) == 1) {
				pr_debug("Free buff = %d iova = %llx va = %llx, queue_num = %d\n",
						 buffer, mem_buff_data->iova,
						 mem_buff_data->va,
						 num_buffers);
				vcu_queue->mem_ops->put(vcu_buffer->mem_priv);
				atomic_dec(&vcu_buffer->ref_cnt);

				last_buffer = num_buffers - 1U;
				if (last_buffer != buffer)
					vcu_queue->bufs[buffer] =
						vcu_queue->bufs[last_buffer];
				vcu_queue->bufs[last_buffer].mem_priv = NULL;
				vcu_queue->bufs[last_buffer].size = 0;
				vcu_queue->bufs[last_buffer].dbuf = NULL;
				vcu_queue->num_buffers--;
				ret = 0;
				break;
			}
		}
	}
	mutex_unlock(&vcu_queue->mmap_lock);

	if (ret != 0)
		pr_info("Can not free memory va %llx iova %llx len %u!\n",
			   mem_buff_data->va, mem_buff_data->iova,
			   mem_buff_data->len);

	return ret;
}

int mtk_vcu_free_page(struct mtk_vcu_queue *vcu_queue,
						struct mem_obj *mem_buff_data)
{
	int ret = -EINVAL;
	struct vcu_pa_pages *tmp;
	struct list_head *p, *q;

	mutex_lock(&vcu_queue->mmap_lock);
	list_for_each_safe(p, q, &vcu_queue->pa_pages.list) {
		tmp = list_entry(p, struct vcu_pa_pages, list);
		if (tmp->pa == mem_buff_data->pa &&
			CODEC_MSK(tmp->kva) == mem_buff_data->va &&
			atomic_read(&tmp->ref_cnt) == 1) {
			ret = 0;
			cmdq_mbox_buf_free(
				vcu_queue->cmdq_dev,
				(void *)(unsigned long)
				tmp->kva,
				(dma_addr_t)mem_buff_data->pa);
			atomic_dec(&tmp->ref_cnt);
			list_del(p);
			kfree(tmp);
			break;
		}
	}
	mutex_unlock(&vcu_queue->mmap_lock);

	if (ret != 0)
		pr_info("Can not free memory va %llx pa %llx len %u!\n",
			   mem_buff_data->va, mem_buff_data->pa,
			   mem_buff_data->len);

	return ret;
}

/* Drop one entry, the caller holds mmap_lock */
static void vcu_buf_remove(struct mtk_vcu_queue *vcu_queue, unsigned int buffer)
{
	unsigned int last_buffer = vcu_queue->num_buffers - 1U;

	if (last_buffer != buffer)
		vcu_queue->bufs[buffer] = vcu_queue->bufs[last_buffer];
	vcu_queue->bufs[last_buffer].mem_priv = NULL;
	vcu_queue->bufs[last_buffer].size = 0;
	vcu_queue->bufs[last_buffer].dbuf = NULL;
	atomic_set(&vcu_queue->bufs[last_buffer].ref_cnt, 0);
	vcu_queue->num_buffers--;
}

void mtk_vcu_buffer_ref_dec(struct mtk_vcu_queue *vcu_queue,
	void *mem_priv)
{
	struct mtk_vcu_mem *vcu_buffer;
	unsigned int buffer, num_buffers;

	mutex_lock(&vcu_queue->mmap_lock);
	num_buffers = vcu_queue->num_buffers;
	for (buffer = 0; buffer < num_buffers; buffer++) {
		vcu_buffer = &vcu_queue->bufs[buffer];
		if (vcu_buffer->mem_priv == mem_priv) {
			if (atomic_read(&vcu_buffer->ref_cnt) > 0)
				atomic_dec(&vcu_buffer->ref_cnt);
			else
				pr_info("[VCU][Error] %s fail\n", __func__);

			/*
			 * An imported video buffer is done with once its last
			 * mapping is gone. Keeping it would pin the dma-buf for
			 * as long as vpud runs and fill up the table.
			 */
			if (atomic_read(&vcu_buffer->ref_cnt) == 0 &&
			    vcu_buffer->dbuf != NULL) {
				fput(vcu_buffer->dbuf->file);
				vcu_buf_remove(vcu_queue, buffer);
				break;
			}
		}
	}
	mutex_unlock(&vcu_queue->mmap_lock);
}

void vcu_io_buffer_cache_sync(struct device *dev,
	struct dma_buf *dbuf, int op)
{
	struct dma_buf_attachment *buf_att;
	struct sg_table *sgt;

	buf_att = dma_buf_attach(dbuf, dev);
	sgt = dma_buf_map_attachment(buf_att, op);
	if (IS_ERR_OR_NULL(sgt)) {
		pr_info("%s dma_buf_map_attachment fail %p.\n", __func__, sgt);
		dma_buf_detach(dbuf, buf_att);
		return;
	}
	dma_sync_sg_for_device(dev, sgt->sgl, sgt->orig_nents, op);
	dma_buf_unmap_attachment(buf_att, sgt, op);
	dma_buf_detach(dbuf, buf_att);
}

int vcu_buffer_flush_all(struct device *dev, struct mtk_vcu_queue *vcu_queue)
{
	struct mtk_vcu_mem *vcu_buffer;
	unsigned int buffer, num_buffers;
	void *cook = NULL;

	mutex_lock(&vcu_queue->mmap_lock);
	num_buffers = vcu_queue->num_buffers;
	if (num_buffers == 0U) {
		mutex_unlock(&vcu_queue->mmap_lock);
		return 0;
	}
	for (buffer = 0; buffer < num_buffers; buffer++) {
		vcu_buffer = &vcu_queue->bufs[buffer];
		pr_debug("Cache clean %s buffer=%d iova=%lx size=%d num=%d\n",
			(vcu_buffer->dbuf == NULL) ? "working" : "io",
			buffer, (unsigned int long)vcu_buffer->iova,
			(unsigned int)vcu_buffer->size, num_buffers);

		if (vcu_buffer->dbuf == NULL) {
			cook = vcu_queue->mem_ops->vaddr(
				vcu_buffer->mem_priv);
			dmac_map_area((void *)cook, vcu_buffer->size,
						  DMA_TO_DEVICE);
		} else
			vcu_io_buffer_cache_sync(dev,
				vcu_buffer->dbuf, DMA_TO_DEVICE);
	}

	mutex_unlock(&vcu_queue->mmap_lock);
	return 0;
}

int vcu_buffer_cache_sync(struct device *dev, struct mtk_vcu_queue *vcu_queue,
	dma_addr_t dma_addr, size_t size, int op)
{
	struct mtk_vcu_mem *vcu_buffer;
	unsigned int num_buffers = 0;
	unsigned int buffer = 0;
	void *cook = NULL;

	mutex_lock(&vcu_queue->mmap_lock);
	num_buffers = vcu_queue->num_buffers;
	if (num_buffers == 0U) {
		pr_info("Cache %s buffer fail, iova = %lx, size = %d, vcu no buffers\n",
			(op == DMA_TO_DEVICE) ? "flush" : "invalidate",
			(unsigned long)dma_addr, (unsigned int)size);
		mutex_unlock(&vcu_queue->mmap_lock);
		return -1;
	}

	for (buffer = 0; buffer < num_buffers; buffer++) {
		vcu_buffer = &vcu_queue->bufs[buffer];
		if ((dma_addr + size) <=
			(vcu_buffer->iova + vcu_buffer->size) &&
			dma_addr >= vcu_buffer->iova) {
			pr_debug("Cache %s %s buffer iova=%lx range=%d (%lx %d)\n",
				(op == DMA_TO_DEVICE) ?
				"clean" : "invalidate",
				(vcu_buffer->dbuf == NULL) ?
				"working" : "io",
				(unsigned long)dma_addr, (unsigned int)size,
				(unsigned long)vcu_buffer->iova,
				(unsigned int)vcu_buffer->size);

			if (vcu_buffer->dbuf == NULL) {
				cook = vcu_queue->mem_ops->vaddr(
					vcu_buffer->mem_priv);
				if (op == DMA_TO_DEVICE)
					dmac_map_area((void *)cook, size, op);
				else
					dmac_unmap_area((void *)cook, size, op);
			} else
				vcu_io_buffer_cache_sync(dev,
					vcu_buffer->dbuf, op);
			mutex_unlock(&vcu_queue->mmap_lock);
			return 0;
		}
	}

	pr_info("Cache %s buffer fail, iova = %lx, size = %d\n",
		(op == DMA_TO_DEVICE) ? "flush" : "invalidate",
		(unsigned long)dma_addr, (unsigned int)size);

	mutex_unlock(&vcu_queue->mmap_lock);
	return -1;
}

