// SPDX-License-Identifier: GPL-2.0
/*
 * Raw command channel to the AudioReach APM.
 *
 * Each open file gets its own GPR port and a block of memory shared with the
 * DSP. Commands are sent one at a time and wait for their response. Large
 * payloads (graph open, calibration) go out of band through the shared block;
 * the DSP keeps references to registered calibration, so the block is only
 * reused when the caller asks for it and is unmapped when the file closes.
 */
#include <linux/dma-mapping.h>
#include <linux/fs.h>
#include <linux/miscdevice.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/of.h>
#include <linux/of_platform.h>
#include <linux/slab.h>
#include <linux/uaccess.h>
#include <linux/wait.h>
#include <dt-bindings/soc/qcom,gpr.h>
#include <uapi/sound/q6apm-raw.h>

#include "audioreach.h"
#include "q6apm.h"

#define RAW_POOL_SIZE		SZ_1M
#define RAW_MAX_INBAND		SZ_4K
#define RAW_RSP_MAX		SZ_4K
#define RAW_SID_MASK		0xf
#define RAW_TIMEOUT		(5 * HZ)

struct q6apm_raw {
	struct device *dma_dev;
	gpr_device_t *gdev;
	gpr_port_t *port;

	struct mutex lock;
	wait_queue_head_t wait;

	void *pool;
	dma_addr_t pool_dma;
	u64 pool_dsp;		/* pool address as the DSP sees it */
	size_t pool_used;
	u32 pool_handle;

	u32 token;
	bool done;
	bool external;
	u32 rsp_opcode;
	u32 rsp_size;
	u8 rsp[RAW_RSP_MAX];
};

static gpr_device_t *raw_gdev;
static struct device *raw_dma_dev;
static int raw_sid;

static int q6apm_raw_callback(const struct gpr_resp_pkt *data, void *priv, int op)
{
	struct q6apm_raw *raw = priv;
	const struct gpr_hdr *hdr = &data->hdr;

	if (hdr->token != READ_ONCE(raw->token))
		return 0;

	/* Accepted events only mean the command is under way */
	if (hdr->opcode == GPR_BASIC_EVT_ACCEPTED)
		return 0;

	raw->rsp_opcode = hdr->opcode;
	raw->rsp_size = min_t(u32, data->payload_size, RAW_RSP_MAX);
	memcpy(raw->rsp, data->payload, raw->rsp_size);
	WRITE_ONCE(raw->done, true);
	wake_up(&raw->wait);

	return 0;
}

static int q6apm_raw_send(struct q6apm_raw *raw, u32 opcode, u32 dst_port,
			  const void *payload, u32 size)
{
	struct gpr_pkt *pkt;
	int ret;

	pkt = kzalloc(GPR_HDR_SIZE + size, GFP_KERNEL);
	if (!pkt)
		return -ENOMEM;

	pkt->hdr.version = GPR_PKT_VER;
	pkt->hdr.hdr_size = GPR_PKT_HEADER_WORD_SIZE;
	pkt->hdr.pkt_size = GPR_HDR_SIZE + size;
	pkt->hdr.dest_domain = GPR_DOMAIN_ID_ADSP;
	pkt->hdr.src_domain = GPR_DOMAIN_ID_APPS;
	pkt->hdr.src_port = raw->port->id;
	pkt->hdr.dest_port = dst_port;
	pkt->hdr.opcode = opcode;
	pkt->hdr.token = ++raw->token;
	if (size)
		memcpy(pkt->payload, payload, size);

	WRITE_ONCE(raw->done, false);
	ret = gpr_send_port_pkt(raw->port, pkt);
	kfree(pkt);
	if (ret < 0)
		return ret;

	if (!wait_event_timeout(raw->wait, READ_ONCE(raw->done), RAW_TIMEOUT))
		return -ETIMEDOUT;

	return 0;
}

static u32 q6apm_raw_status(struct q6apm_raw *raw)
{
	const struct gpr_ibasic_rsp_result_t *res = (void *)raw->rsp;

	if (raw->rsp_opcode == GPR_BASIC_RSP_RESULT && raw->rsp_size >= sizeof(*res))
		return res->status;
	return 0;
}

static int q6apm_raw_map_pool(struct q6apm_raw *raw)
{
	struct {
		struct apm_cmd_shared_mem_map_regions cmd;
		struct apm_shared_map_region_payload region;
	} __packed map = {};
	int ret;

	map.cmd.mem_pool_id = APM_MEMORY_MAP_SHMEM8_4K_POOL;
	map.cmd.num_regions = 1;
	map.region.shm_addr_lsw = lower_32_bits(raw->pool_dsp);
	map.region.shm_addr_msw = upper_32_bits(raw->pool_dsp);
	map.region.mem_size_bytes = RAW_POOL_SIZE;

	ret = q6apm_raw_send(raw, APM_CMD_SHARED_MEM_MAP_REGIONS, APM_MODULE_INSTANCE_ID,
			     &map, sizeof(map));
	if (ret)
		return ret;

	if (raw->rsp_opcode != APM_CMD_RSP_SHARED_MEM_MAP_REGIONS || raw->rsp_size < 4)
		return -EIO;

	raw->pool_handle = *(u32 *)raw->rsp;
	return 0;
}

static void q6apm_raw_unmap_pool(struct q6apm_raw *raw)
{
	u32 handle = raw->pool_handle;

	if (handle)
		q6apm_raw_send(raw, APM_CMD_SHARED_MEM_UNMAP_REGIONS, APM_MODULE_INSTANCE_ID,
			       &handle, sizeof(handle));
	raw->pool_handle = 0;
}

static int q6apm_raw_open(struct inode *inode, struct file *file)
{
	struct q6apm_raw *raw;
	int ret;

	if (!raw_gdev || !raw_dma_dev || !q6apm_is_adsp_ready())
		return -ENODEV;

	raw = kzalloc(sizeof(*raw), GFP_KERNEL);
	if (!raw)
		return -ENOMEM;

	mutex_init(&raw->lock);
	init_waitqueue_head(&raw->wait);
	raw->gdev = raw_gdev;
	raw->dma_dev = raw_dma_dev;

	raw->pool = dma_alloc_coherent(raw->dma_dev, RAW_POOL_SIZE, &raw->pool_dma, GFP_KERNEL);
	if (!raw->pool) {
		ret = -ENOMEM;
		goto err_free;
	}

	/* Behind an IOMMU the DSP addresses memory with its stream ID on top */
	raw->pool_dsp = raw->pool_dma;
	if (raw_sid >= 0) {
		if (upper_32_bits(raw->pool_dma)) {
			ret = -EOVERFLOW;
			goto err_dma;
		}
		raw->pool_dsp |= (u64)raw_sid << 32;
	}

	raw->port = gpr_alloc_port(raw->gdev, raw->dma_dev, q6apm_raw_callback, raw);
	if (IS_ERR(raw->port)) {
		ret = PTR_ERR(raw->port);
		goto err_dma;
	}

	ret = q6apm_raw_map_pool(raw);
	if (ret)
		goto err_port;

	file->private_data = raw;
	return 0;

err_port:
	gpr_free_port(raw->port);
err_dma:
	dma_free_coherent(raw->dma_dev, RAW_POOL_SIZE, raw->pool, raw->pool_dma);
err_free:
	kfree(raw);
	return ret;
}

static int q6apm_raw_release(struct inode *inode, struct file *file)
{
	struct q6apm_raw *raw = file->private_data;

	mutex_lock(&raw->lock);
	if (raw->external)
		q6apm_set_backends_external(false);
	q6apm_raw_unmap_pool(raw);
	mutex_unlock(&raw->lock);

	gpr_free_port(raw->port);
	/*
	 * If the unmap timed out the DSP may still reference the pool, so keep
	 * the memory rather than hand it back.
	 */
	if (!raw->pool_handle && raw->done)
		dma_free_coherent(raw->dma_dev, RAW_POOL_SIZE, raw->pool, raw->pool_dma);
	else
		dev_warn(raw->dma_dev, "raw pool still mapped, keeping it\n");
	kfree(raw);
	return 0;
}

static long q6apm_raw_cmd(struct q6apm_raw *raw, struct q6apm_raw_cmd __user *uarg)
{
	struct q6apm_raw_cmd cmd;
	void *inband = NULL;
	u32 size;
	int ret;

	if (copy_from_user(&cmd, uarg, sizeof(cmd)))
		return -EFAULT;
	if (cmd.flags & ~(Q6APM_RAW_OOB | Q6APM_RAW_POOL_RESET) || cmd.reserved)
		return -EINVAL;

	if (cmd.flags & Q6APM_RAW_POOL_RESET)
		raw->pool_used = 0;

	if (cmd.flags & Q6APM_RAW_OOB) {
		struct apm_cmd_header *hdr;
		size_t off = ALIGN(raw->pool_used, 64);

		if (!cmd.payload_size || cmd.payload_size > RAW_POOL_SIZE - off)
			return -ENOSPC;
		if (copy_from_user(raw->pool + off, u64_to_user_ptr(cmd.payload),
				   cmd.payload_size))
			return -EFAULT;
		raw->pool_used = off + cmd.payload_size;

		inband = kzalloc(sizeof(*hdr), GFP_KERNEL);
		if (!inband)
			return -ENOMEM;
		hdr = inband;
		hdr->payload_address_lsw = lower_32_bits(raw->pool_dsp + off);
		hdr->payload_address_msw = upper_32_bits(raw->pool_dsp + off);
		hdr->mem_map_handle = raw->pool_handle;
		hdr->payload_size = cmd.payload_size;
		size = sizeof(*hdr);
	} else {
		size = cmd.payload_size;
		if (size > RAW_MAX_INBAND)
			return -E2BIG;
		if (size) {
			inband = memdup_user(u64_to_user_ptr(cmd.payload), size);
			if (IS_ERR(inband))
				return PTR_ERR(inband);
		}
	}

	ret = q6apm_raw_send(raw, cmd.opcode, cmd.dst_port, inband, size);
	kfree(inband);
	if (ret)
		return ret;

	cmd.rsp_opcode = raw->rsp_opcode;
	cmd.status = q6apm_raw_status(raw);
	size = min(cmd.rsp_size, raw->rsp_size);
	if (cmd.rsp && size &&
	    copy_to_user(u64_to_user_ptr(cmd.rsp), raw->rsp, size))
		return -EFAULT;
	cmd.rsp_size = raw->rsp_size;

	if (copy_to_user(uarg, &cmd, sizeof(cmd)))
		return -EFAULT;
	return 0;
}

static long q6apm_raw_ioctl(struct file *file, unsigned int ioc, unsigned long arg)
{
	struct q6apm_raw *raw = file->private_data;
	long ret;

	u32 on;

	switch (ioc) {
	case Q6APM_RAW_CMD:
		mutex_lock(&raw->lock);
		ret = q6apm_raw_cmd(raw, (void __user *)arg);
		mutex_unlock(&raw->lock);
		return ret;
	case Q6APM_RAW_EXTERNAL:
		if (get_user(on, (u32 __user *)arg))
			return -EFAULT;
		mutex_lock(&raw->lock);
		if (!!on != raw->external) {
			raw->external = !!on;
			q6apm_set_backends_external(raw->external);
		}
		mutex_unlock(&raw->lock);
		return 0;
	default:
		return -ENOTTY;
	}
}

static const struct file_operations q6apm_raw_fops = {
	.owner = THIS_MODULE,
	.open = q6apm_raw_open,
	.release = q6apm_raw_release,
	.unlocked_ioctl = q6apm_raw_ioctl,
	.compat_ioctl = compat_ptr_ioctl,
	.llseek = noop_llseek,
};

static struct miscdevice q6apm_raw_misc = {
	.minor = MISC_DYNAMIC_MINOR,
	.name = "q6apm-raw",
	.fops = &q6apm_raw_fops,
	.mode = 0600,
};

/*
 * The shared memory must be reachable by the DSP, so allocate it for the
 * device whose IOMMU stream is used for audio buffers: the APM DAI node.
 */
static struct device *q6apm_raw_find_dma_dev(struct device *apm_dev)
{
	struct device_node *np;
	struct platform_device *pdev;

	np = of_get_compatible_child(apm_dev->of_node, "qcom,q6apm-dais");
	if (!np)
		return NULL;
	pdev = of_find_device_by_node(np);
	of_node_put(np);
	return pdev ? &pdev->dev : NULL;
}

int q6apm_raw_register(gpr_device_t *gdev)
{
	int ret;

	struct of_phandle_args args;

	raw_dma_dev = q6apm_raw_find_dma_dev(&gdev->dev);
	if (!raw_dma_dev)
		return -ENODEV;
	if (of_parse_phandle_with_fixed_args(raw_dma_dev->of_node, "iommus", 1, 0, &args) < 0) {
		raw_sid = -1;
	} else {
		raw_sid = args.args[0] & RAW_SID_MASK;
		of_node_put(args.np);
	}
	raw_gdev = gdev;

	ret = misc_register(&q6apm_raw_misc);
	if (ret) {
		put_device(raw_dma_dev);
		raw_dma_dev = NULL;
		raw_gdev = NULL;
	}
	return ret;
}

void q6apm_raw_unregister(void)
{
	if (!raw_gdev)
		return;
	misc_deregister(&q6apm_raw_misc);
	put_device(raw_dma_dev);
	raw_dma_dev = NULL;
	raw_gdev = NULL;
}
