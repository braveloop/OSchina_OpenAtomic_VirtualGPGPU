#include "tu_contract.h"
#if TU_IOMMU_STRICT_MODE
void tu_iommu_strict_fixture(void);
#endif

void os_main(unsigned long hart, unsigned long next_arg1)
{
    int status;

    status = tu_test_stage00(hart, next_arg1);
    if (status) {
        tu_puts("TU STAGE FAIL stage=00\n");
        goto halt;
    }
    tu_puts("TU STAGE PASS stage=00\n");
#if TU_HAS_UNIT_01
    status = tu_test_stage01();
    if (status) {
        tu_puts("TU STAGE FAIL stage=01\n");
        goto halt;
    }
    tu_puts("TU STAGE PASS stage=01\n");
#endif
#if TU_HAS_UNIT_02
    status = tu_test_stage02();
    if (status) {
        tu_puts("TU STAGE FAIL stage=02\n");
        goto halt;
    }
    tu_puts("TU STAGE PASS stage=02\n");
#endif
#if TU_IOMMU
    /* U03's cumulative DMA test must run through the IOMMU from U04 on. */
    if (tu_iommu_setup()) {
        tu_puts("TU IOMMU INIT FAIL\n");
        goto halt;
    }
#if TU_IOMMU_STRICT_MODE
    tu_iommu_strict_fixture();
#endif
#endif
#if TU_HAS_UNIT_03
    status = tu_test_stage03();
    if (status) {
        tu_puts("TU STAGE FAIL stage=03\n");
        goto halt;
    }
    tu_puts("TU STAGE PASS stage=03\n");
#endif
#if TU_HAS_UNIT_04
    status = tu_test_stage04();
    if (status) {
        tu_puts("TU STAGE FAIL stage=04\n");
        goto halt;
    }
    tu_puts("TU STAGE PASS stage=04\n");
#endif
#if TU_HAS_UNIT_05
    status = tu_test_stage05();
    if (status) {
        tu_puts("TU STAGE FAIL stage=05\n");
        goto halt;
    }
    tu_puts("TU STAGE PASS stage=05\n");
#endif
#if TU_HAS_UNIT_06
    status = tu_test_stage06();
    if (status) {
        tu_puts("TU STAGE FAIL stage=06\n");
        goto halt;
    }
    tu_puts("TU STAGE PASS stage=06\n");
#endif
#if TU_HAS_UNIT_07
    status = tu_test_unit07();
    if (status) {
        tu_puts("TU UNIT FAIL unit=07\n");
        goto halt;
    }
    tu_puts("TU UNIT PASS unit=07\n");
#endif
#if TU_HAS_UNIT_08
    status = tu_test_unit08();
    if (status) {
        tu_puts("TU UNIT FAIL unit=08\n");
        goto halt;
    }
    tu_puts("TU UNIT PASS unit=08\n");
#endif
#if TU_HAS_UNIT_09
    status = tu_test_unit09();
    if (status) {
        tu_puts("TU UNIT FAIL unit=09\n");
        goto halt;
    }
    tu_puts("TU UNIT PASS unit=09\n");
#endif
#if TU_HAS_UNIT_10
    status = tu_test_unit10();
    if (status) {
        tu_puts("TU UNIT FAIL unit=10\n");
        goto halt;
    }
    tu_puts("TU UNIT PASS unit=10\n");
#endif
#if TU_HAS_UNIT_11
    status = tu_test_unit11();
    if (status) {
        tu_puts("TU UNIT FAIL unit=11\n");
        goto halt;
    }
    tu_puts("TU UNIT PASS unit=11\n");
#endif
#if TU_HAS_UNIT_12
    status = tu_test_unit12();
    if (status) {
        tu_puts("TU UNIT FAIL unit=12\n");
        goto halt;
    }
    tu_puts("TU UNIT PASS unit=12\n");
#endif
#if TU_HAS_UNIT_13
    status = tu_test_unit13();
    if (status) {
        tu_puts("TU UNIT FAIL unit=13\n");
        goto halt;
    }
    tu_puts("TU UNIT PASS unit=13\n");
#endif
#if TU_HAS_UNIT_14
    status = tu_test_unit14();
    if (status) {
        tu_puts("TU UNIT FAIL unit=14\n");
        goto halt;
    }
    tu_puts("TU UNIT PASS unit=14\n");
#endif
#if TU_HAS_UNIT_15
    status = tu_test_unit15();
    if (status) {
        tu_puts("TU UNIT FAIL unit=15\n");
        goto halt;
    }
    tu_puts("TU UNIT PASS unit=15\n");
#endif
#if TU_HAS_UNIT_16
    status = tu_test_unit16();
    if (status) {
        tu_puts("TU UNIT FAIL unit=16\n");
        goto halt;
    }
    tu_puts("TU UNIT PASS unit=16\n");
#endif
#if TU_HAS_UNIT_17
    status = tu_test_pool_base();
    if (status) {
        tu_puts("TU BASE FAIL unit=17\n");
        goto halt;
    }
    tu_puts("TU BASE PASS unit=17\n");
#endif
#if TU_HAS_UNIT_18
    status = tu_test_free_base();
    if (status) {
        tu_puts("TU BASE FAIL unit=18\n");
        goto halt;
    }
    tu_puts("TU BASE PASS unit=18\n");
#endif
#if TU_HAS_UNIT_19
    status = tu_test_unit19();
    if (status) {
        tu_puts("TU UNIT FAIL unit=19\n");
        goto halt;
    }
    tu_puts("TU UNIT PASS unit=19\n");
#endif
#if TU_HAS_UNIT_20
    status = tu_test_unit20();
    if (status) {
        tu_puts("TU UNIT FAIL unit=20\n");
        goto halt;
    }
    tu_puts("TU UNIT PASS unit=20\n");
#endif
#if TU_HAS_UNIT_21
    status = tu_test_unit21();
    if (status) {
        tu_puts("TU UNIT FAIL unit=21\n");
        goto halt;
    }
    tu_puts("TU UNIT PASS unit=21\n");
#endif
#if TU_HAS_UNIT_22
    status = tu_test_unit22();
    if (status != 0) {
        tu_puts("TU UNIT FAIL unit=22\n");
        return;
    }
    tu_puts("TU UNIT PASS unit=22\n");
#endif
#if TU_HAS_UNIT_23
    status = tu_test_unit23();
    if (status != 0) {
        tu_puts("TU UNIT FAIL unit=23\n");
        return;
    }
    tu_puts("TU UNIT PASS unit=23\n");
#endif
#if TU_HAS_UNIT_24
    status = tu_test_unit24();
    if (status) {
        tu_puts("TU UNIT FAIL unit=24\n");
        goto halt;
    }
    tu_puts("TU UNIT PASS unit=24\n");
#endif
#if TU_HAS_UNIT_25
    status = tu_test_unit25();
    if (status) {
        tu_puts("TU UNIT FAIL unit=25\n");
        goto halt;
    }
    tu_puts("TU UNIT PASS unit=25\n");
#endif
#if TU_HAS_UNIT_26
    status = tu_test_unit26();
    if (status) {
        tu_puts("TU UNIT FAIL unit=26\n");
        goto halt;
    }
    tu_puts("TU UNIT PASS unit=26\n");
#endif
#if TU_HAS_UNIT_27
    status = tu_test_unit27();
    if (status) {
        tu_puts("TU UNIT FAIL unit=27\n");
        goto halt;
    }
    tu_puts("TU UNIT PASS unit=27\n");
#endif
#if TU_HAS_UNIT_28
    status = tu_test_unit28();
    if (status) {
        tu_puts("TU UNIT FAIL unit=28\n");
        goto halt;
    }
    tu_puts("TU UNIT PASS unit=28\n");
#endif
#if TU_HAS_UNIT_29
    status = tu_test_unit29();
    if (status) {
        tu_puts("TU UNIT FAIL unit=29\n");
        goto halt;
    }
    tu_puts("TU UNIT PASS unit=29\n");
#endif
#if TU_HAS_UNIT_30
    status = tu_test_unit30();
    if (status) {
        tu_puts("TU UNIT FAIL unit=30\n");
        goto halt;
    }
    tu_puts("TU UNIT PASS unit=30\n");
#endif
#if TU_HAS_UNIT_31
    status = tu_test_unit31();
    if (status) {
        tu_puts("TU UNIT FAIL unit=31\n");
        goto halt;
    }
    tu_puts("TU UNIT PASS unit=31\n");
#endif
#if TU_HAS_UNIT_32
    status = tu_test_unit32();
    if (status) {
        tu_puts("TU UNIT FAIL unit=32\n");
        goto halt;
    }
    tu_puts("TU UNIT PASS unit=32\n");
#endif
#if TU_HAS_UNIT_33
    status = tu_test_unit33();
    if (status) {
        tu_puts("TU UNIT FAIL unit=33\n");
        goto halt;
    }
    tu_puts("TU UNIT PASS unit=33\n");
#endif
#if TU_HAS_UNIT_34
    status = tu_test_unit34();
    if (status) {
        tu_puts("TU UNIT FAIL unit=34\n");
        goto halt;
    }
    tu_puts("TU UNIT PASS unit=34\n");
#endif
#if TU_HAS_UNIT_35
    status = tu_test_unit35();
    if (status) {
        tu_puts("TU UNIT FAIL unit=35\n");
        goto halt;
    }
    tu_puts("TU UNIT PASS unit=35\n");
#endif
#if TU_HAS_UNIT_36
    status = tu_test_unit36();
    if (status) {
        tu_puts("TU UNIT FAIL unit=36\n");
        goto halt;
    }
    tu_puts("TU UNIT PASS unit=36\n");
#endif
#if TU_HAS_UNIT_37
    status = tu_test_unit37();
    if (status) {
        tu_puts("TU UNIT FAIL unit=37\n");
        goto halt;
    }
    tu_puts("TU UNIT PASS unit=37\n");
#endif
#if TU_HAS_U17_INTEGRATION
    status = tu_test_unit17();
    if (status) {
        tu_puts("TU UNIT FAIL unit=17\n");
        goto halt;
    }
    tu_puts("TU UNIT PASS unit=17\n");
#endif
#if TU_HAS_U18_INTEGRATION
    status = tu_test_unit18();
    if (status) {
        tu_puts("TU UNIT FAIL unit=18\n");
        goto halt;
    }
    tu_puts("TU UNIT PASS unit=18\n");
#endif
#if TU_HAS_UNIT_38
    status = tu_test_unit38();
    if (status != 0) {
        tu_puts("TU UNIT FAIL unit=38\n");
        return;
    }
    tu_puts("TU UNIT PASS unit=38\n");
#endif
#if TU_HAS_UNIT_39
    status = tu_test_unit39();
    if (status != 0) {
        tu_puts("TU UNIT FAIL unit=39\n");
        return;
    }
    tu_puts("TU UNIT PASS unit=39\n");
#endif
#if TU_HAS_UNIT_40
    status = tu_test_unit40();
    if (status != 0) {
        tu_puts("TU UNIT FAIL unit=40\n");
        return;
    }
    tu_puts("TU UNIT PASS unit=40\n");
#endif
#if TU_HAS_UNIT_41
    status = tu_test_unit41();
    if (status != 0) {
        tu_puts("TU UNIT FAIL unit=41\n");
        return;
    }
    tu_puts("TU UNIT PASS unit=41\n");
#endif
#if TU_HAS_UNIT_42
    status = tu_test_unit42();
    if (status != 0) {
        tu_puts("TU UNIT FAIL unit=42\n");
        return;
    }
    tu_puts("TU UNIT PASS unit=42\n");
#endif
#if TU_HAS_UNIT_43
    status = tu_test_unit43();
    if (status != 0) {
        tu_puts("TU UNIT FAIL unit=43\n");
        return;
    }
    tu_puts("TU UNIT PASS unit=43\n");
#endif
#if TU_HAS_UNIT_44
    status = tu_test_unit44();
    if (status != 0) {
        tu_puts("TU UNIT FAIL unit=44\n");
        return;
    }
    tu_puts("TU UNIT PASS unit=44\n");
#endif
#if TU_HAS_UNIT_45
    status = tu_test_unit45();
    if (status != 0) {
        tu_puts("TU UNIT FAIL unit=45\n");
        return;
    }
    tu_puts("TU UNIT PASS unit=45\n");
#endif
#if TU_HAS_UNIT_46
    status = tu_test_unit46();
    if (status != 0) {
        tu_puts("TU UNIT FAIL unit=46\n");
        return;
    }
    tu_puts("TU UNIT PASS unit=46\n");
#endif
#if TU_HAS_UNIT_47
    status = tu_test_unit47();
    if (status != 0) {
        tu_puts("TU UNIT FAIL unit=47\n");
        return;
    }
    tu_puts("TU UNIT PASS unit=47\n");
#endif
#if TU_HAS_UNIT_48
    status = tu_test_unit48();
    if (status != 0) {
        tu_puts("TU UNIT FAIL unit=48\n");
        return;
    }
    tu_puts("TU UNIT PASS unit=48\n");
#endif
#if TU_HAS_UNIT_49
    status = tu_test_unit49();
    if (status != 0) {
        tu_puts("TU UNIT FAIL unit=49\n");
        return;
    }
    tu_puts("TU UNIT PASS unit=49\n");
#endif
#if TU_HAS_UNIT_50
    status = tu_test_unit50();
    if (status != 0) {
        tu_puts("TU UNIT FAIL unit=50\n");
        return;
    }
    tu_puts("TU UNIT PASS unit=50\n");
#endif
#if TU_HAS_UNIT_51
    status = tu_test_unit51();
    if (status != 0) {
        tu_puts("TU UNIT FAIL unit=51\n");
        return;
    }
    tu_puts("TU UNIT PASS unit=51\n");
#endif
#if TU_HAS_UNIT_52
    status = tu_test_unit52();
    if (status != 0) {
        tu_puts("TU UNIT FAIL unit=52\n");
        return;
    }
    tu_puts("TU UNIT PASS unit=52\n");
#endif
#if TU_HAS_UNIT_53
    status = tu_test_unit53();
    if (status != 0) {
        tu_puts("TU UNIT FAIL unit=53\n");
        goto halt;
    }
    tu_puts("TU UNIT PASS unit=53\n");
#endif
#if TU_HAS_UNIT_54
    status = tu_test_unit54();
    if (status != 0) {
        tu_puts("TU UNIT FAIL unit=54\n");
        goto halt;
    }
    tu_puts("TU UNIT PASS unit=54\n");
#endif
#if TU_HAS_UNIT_55
    status = tu_test_unit55();
    if (status != 0) {
        tu_puts("TU UNIT FAIL unit=55\n");
        goto halt;
    }
    tu_puts("TU UNIT PASS unit=55\n");
#endif
#if TU_HAS_UNIT_56
    status = tu_test_unit56();
    if (status != 0) {
        tu_puts("TU UNIT FAIL unit=56\n");
        goto halt;
    }
    tu_puts("TU UNIT PASS unit=56\n");
#endif
#if TU_HAS_UNIT_57
    status = tu_test_unit57();
    if (status != 0) {
        tu_puts("TU UNIT FAIL unit=57\n");
        goto halt;
    }
    tu_puts("TU UNIT PASS unit=57\n");
#endif
#if TU_HAS_UNIT_58
    status = tu_test_unit58();
    if (status != 0) {
        tu_puts("TU UNIT FAIL unit=58\n");
        goto halt;
    }
    tu_puts("TU UNIT PASS unit=58\n");
#endif
#if TU_HAS_UNIT_59
    status = tu_test_unit59();
    if (status != 0) {
        tu_puts("TU UNIT FAIL unit=59\n");
        goto halt;
    }
    tu_puts("TU UNIT PASS unit=59\n");
#endif
#if TU_HAS_UNIT_60
    status = tu_test_unit60();
    if (status != 0) {
        tu_puts("TU UNIT FAIL unit=60\n");
        goto halt;
    }
    tu_puts("TU UNIT PASS unit=60\n");
#endif
halt:
    for (;;) {
        __asm__ volatile("wfi");
    }
}
