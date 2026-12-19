// SPDX-License-Identifier: GPL-2.0
/* Direct ioctl coverage, independent of libtgpu and its argument checks. */
#include <errno.h>
#include <fcntl.h>
#include <sys/ioctl.h>
#include <unistd.h>
#include "../../kselftest.h"
#include <tgpu_uapi.h>

static int run(int fd, struct tgpu_request *r)
{
	return ioctl(fd, DRM_IOCTL_TGPU_EXEC, r) < 0 ? -errno : 0;
}

int main(void)
{
	const char *path = "/dev/accel/accel0";
	struct tgpu_request r = { .abi = TGPU_LINUX_ABI, .op = TGPU_OP_INFO };
	int a, b;
	__u32 handle, ctx;

	ksft_print_header();
	a = open(path, O_RDWR | O_CLOEXEC);
	if (a < 0 && errno == ENOENT)
		ksft_exit_skip("No accelerator node\n");
	if (a < 0 || (b = open(path, O_RDWR | O_CLOEXEC)) < 0)
		ksft_exit_fail_perror("open accelerator");
	ksft_set_plan(9);
	if (run(a, &r))
		ksft_exit_fail_msg("TGPU_OP_INFO failed\n");
	ctx = r.context;
	ksft_test_result(ctx && r.size == (4ULL << 30), "4 GiB VRAM\n");
	ksft_test_result(!run(b, &r) && r.context && r.context != ctx,
			 "two opens have distinct contexts\n");
	r.abi++;
	ksft_test_result(run(a, &r) == -EINVAL, "reject unknown ABI\n");
	r.abi = TGPU_LINUX_ABI;
	r.flags = 1;
	ksft_test_result(run(a, &r) == -EINVAL, "reject reserved flags\n");
	r = (struct tgpu_request){ .abi = TGPU_LINUX_ABI, .op = TGPU_OP_ALLOC };
	ksft_test_result(run(a, &r) == -EINVAL, "reject empty allocation\n");
	r.size = 65537;
	if (run(a, &r))
		ksft_exit_fail_msg("two-page allocation failed\n");
	handle = r.handle;
	ksft_test_result(r.gpu_va && !(r.gpu_va & 65535), "64 KiB alignment\n");
	r = (struct tgpu_request){ .abi = TGPU_LINUX_ABI, .op = TGPU_OP_FREE,
				   .handle = handle };
	ksft_test_result(run(b, &r) == -ENOENT, "reject foreign handle\n");
	ksft_test_result(!run(a, &r), "owner still holds object\n");
	ksft_test_result(run(a, &r) == -ENOENT, "reject double free\n");
	close(b);
	close(a);
	ksft_finished();
}
