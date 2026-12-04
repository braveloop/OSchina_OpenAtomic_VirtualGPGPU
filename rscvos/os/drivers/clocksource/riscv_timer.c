#include <rvos/os.h>
#include <rvos/platform.h>

static uint64_t timebase_hz;

int timer_configure_from_dt(void)
{
    DeviceNode cpus;
    unsigned int hz;

    if (of_find_node("/cpus", &cpus) != 0 ||
        of_get_u32(&cpus, "timebase-frequency", &hz) != 0 ||
        hz < TIMER_TICKS_PER_SEC)
        return -1;

    timebase_hz = hz;
    return 0;
}

/* 设置下次时钟中断的cnt值 */
void set_next_trigger()
{
    if (timebase_hz == 0 ||
        sbi_set_timer(r_mtime() + timebase_hz / TIMER_TICKS_PER_SEC) != 0)
        panic("SBI timer programming failed");
}

/* 开启S模式下的时钟中断 */
void timer_init()
{
    set_next_trigger();

   reg_t sie = r_sie();
   sie |= SIE_STIE;
   w_sie(sie);

   reg_t sstatus = r_sstatus();
   sstatus |= (1L << 1);
   w_sstatus(sstatus);
}


/* 以us为单位返回时间 */
uint64_t get_time_us()
{
    uint64_t ticks = r_mtime();

    if (timebase_hz == 0)
        return 0;
    return (ticks / timebase_hz) * 1000000ULL +
           (ticks % timebase_hz) * 1000000ULL / timebase_hz;
}
