// SPDX-License-Identifier: MIT
/* libigt executes on the host. Only the RV64 guest opens the accel nodes. */
#include <igt_core.h>
#include <sys/wait.h>

IGT_TEST_DESCRIPTION("Exercise the TGPU DRM accelerator in signed RV64 guests.");

static void guest(const char *command)
{
    int status = system(command);

    igt_assert_f(status >= 0 && WIFEXITED(status) && WEXITSTATUS(status) == 0,
                 "Guest check failed (%d): %s\n", status, command);
}

igt_main
{
    igt_subtest("context-isolation")
        guest("python3 -B tests/suites/guest.py isolation");

    igt_subtest("managed-fault")
        guest("python3 -B tests/suites/guest.py managed");

    igt_subtest("flr-peer")
        guest("python3 -B tests/suites/guest.py flr");
}
