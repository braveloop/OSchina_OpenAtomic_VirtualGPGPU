// SPDX-License-Identifier: GPL-2.0
#include <kunit/test.h>
#include "tgpu.h"

static void tgpu_vram_leaf(struct kunit *test)
{
    struct tgpu_bo bo = { .phys = SZ_16M, .permissions = TGPU_READ };

    KUNIT_EXPECT_EQ(test, tgpu_page_entry(&bo, 1),
                    0x1010000ULL | GPGPU_VM_PTE_READ |
                    GPGPU_VM_PTE_VALID | GPGPU_VM_PTE_LEAF);
    bo.permissions = 0;
    KUNIT_EXPECT_EQ(test, tgpu_page_entry(&bo, 1), 0ULL);
}

static void tgpu_managed_transition(struct kunit *test)
{
    unsigned long resident = BIT(0);
    struct tgpu_bo bo = {
        .phys = SZ_16M, .permissions = TGPU_READ | TGPU_WRITE,
        .resident = &resident, .backing = &resident,
    };

    KUNIT_EXPECT_EQ(test, tgpu_page_entry(&bo, 1),
                    0x1010000ULL | GPGPU_VM_PTE_MANAGED);
    set_bit(1, &resident);
    KUNIT_EXPECT_EQ(test, tgpu_page_entry(&bo, 1),
                    0x1010000ULL | GPGPU_VM_PTE_VALID | GPGPU_VM_PTE_LEAF |
                    GPGPU_VM_PTE_READ | GPGPU_VM_PTE_WRITE);
    clear_bit(1, &resident);
    bo.permissions = 0;
    KUNIT_EXPECT_EQ(test, tgpu_page_entry(&bo, 1), 0ULL);
}

static void tgpu_ring_capacity(struct kunit *test)
{
    u32 base = RING_ENTRIES * 3 + 1;

    KUNIT_EXPECT_FALSE(test, tgpu_ring_full(base, base));
    KUNIT_EXPECT_FALSE(test, tgpu_ring_full(base + RING_ENTRIES - 1, base));
    KUNIT_EXPECT_TRUE(test, tgpu_ring_full(base + RING_ENTRIES, base));
    KUNIT_EXPECT_TRUE(test, tgpu_ring_full(base, base + 1));
}

static struct kunit_case tgpu_cases[] = {
    KUNIT_CASE(tgpu_vram_leaf),
    KUNIT_CASE(tgpu_managed_transition),
    KUNIT_CASE(tgpu_ring_capacity),
    {}
};

static struct kunit_suite tgpu_suite = {
    .name = "tgpu",
    .test_cases = tgpu_cases,
};
kunit_test_suite(tgpu_suite);
