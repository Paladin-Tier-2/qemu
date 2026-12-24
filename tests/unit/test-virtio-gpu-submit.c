/* SPDX-License-Identifier: GPL-2.0-or-later */
#include "qemu/osdep.h"
#include "hw/virtio/virtio-gpu-submit.h"

static void test_empty_submit(void)
{
    struct virtio_gpu_cmd_submit cmd = {
        .hdr.type = cpu_to_le32(VIRTIO_GPU_CMD_SUBMIT_3D),
    };
    uint8_t *bytes = (uint8_t *)&cmd;
    struct iovec iov[] = {
        { .iov_base = bytes, .iov_len = sizeof(cmd) },
        { .iov_base = bytes, .iov_len = 1 },
    };

    g_assert_true(virtio_gpu_is_empty_submit(iov, 1));
    g_assert_false(virtio_gpu_is_empty_submit(iov, 2));
    for (size_t i = 0; i < sizeof(cmd); i++) {
        /* Changing any field, including the fence or context, must block. */
        bytes[i] ^= 1;
        g_assert_false(virtio_gpu_is_empty_submit(iov, 1));
        bytes[i] ^= 1;
    }

    for (size_t i = 1; i < sizeof(cmd); i++) {
        iov[0].iov_len = i;
        iov[1].iov_base = bytes + i;
        iov[1].iov_len = sizeof(cmd) - i;
        g_assert_false(virtio_gpu_is_empty_submit(iov, 1));
        g_assert_true(virtio_gpu_is_empty_submit(iov, 2));
    }
}

int main(int argc, char **argv)
{
    g_test_init(&argc, &argv, NULL);
    g_test_add_func("/virtio-gpu/empty-submit", test_empty_submit);
    return g_test_run();
}
