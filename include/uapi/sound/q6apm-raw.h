/* SPDX-License-Identifier: GPL-2.0 WITH Linux-syscall-note */
/*
 * Raw command channel to the AudioReach APM on Qualcomm audio DSPs.
 *
 * Lets a privileged service set up graphs that no ALSA PCM owns, such as the
 * voice call path between the modem and the codec, from graph and
 * calibration payloads it prepares itself.
 */
#ifndef _UAPI_SOUND_Q6APM_RAW_H
#define _UAPI_SOUND_Q6APM_RAW_H

#include <linux/ioctl.h>
#include <linux/types.h>

/* Send the payload out of band, through memory shared with the DSP */
#define Q6APM_RAW_OOB		(1 << 0)
/* Reuse the shared memory from the start before placing this payload */
#define Q6APM_RAW_POOL_RESET	(1 << 1)

struct q6apm_raw_cmd {
	__u32 opcode;		/* in: APM command opcode */
	__u32 dst_port;		/* in: destination module instance, 1 for APM */
	__u32 flags;		/* in: Q6APM_RAW_* */
	__u32 payload_size;	/* in: bytes at payload */
	__u64 payload;		/* in: user pointer to the command payload */
	__u64 rsp;		/* in: user pointer for the response payload, or 0 */
	__u32 rsp_size;		/* in: room at rsp; out: response payload bytes */
	__u32 rsp_opcode;	/* out: opcode of the response */
	__u32 status;		/* out: DSP result for basic responses, else 0 */
	__u32 reserved;
};

#define Q6APM_RAW_IOC_MAGIC	'Q'
#define Q6APM_RAW_CMD		_IOWR(Q6APM_RAW_IOC_MAGIC, 0x01, struct q6apm_raw_cmd)
/*
 * Take (1) or release (0) the codec DMA ports for graphs set up here: PCMs
 * opened while they are taken run their DAIs and codec paths without DSP
 * graphs. Released automatically when the file is closed.
 */
#define Q6APM_RAW_EXTERNAL	_IOW(Q6APM_RAW_IOC_MAGIC, 0x02, __u32)

#endif /* _UAPI_SOUND_Q6APM_RAW_H */
