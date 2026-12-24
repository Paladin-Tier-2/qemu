/* SPDX-License-Identifier: GPL-2.0-or-later */
#ifndef HW_VIRTIO_GPU_SUBMIT_H
#define HW_VIRTIO_GPU_SUBMIT_H

#include "qemu/bswap.h"
#include "qemu/iov.h"
#include "standard-headers/linux/virtio_gpu.h"

/*
 * Accept only the exact empty context-zero submission. Any flags, fence,
 * ring, payload or extension must go through the renderer as usual.
 */
static inline bool virtio_gpu_is_empty_submit(const struct iovec *iov,
                                              unsigned int count)
{
    const struct virtio_gpu_cmd_submit empty = {
        .hdr.type = cpu_to_le32(VIRTIO_GPU_CMD_SUBMIT_3D),
    };
    uint8_t bytes[sizeof(empty) + 1];

    /* Read one extra byte to reject trailing data even across descriptors. */
    return iov_to_buf(iov, count, 0, bytes, sizeof(bytes)) == sizeof(empty) &&
           !memcmp(bytes, &empty, sizeof(empty));
}

#endif
