#include <timeros/os.h>


/* 设置下次时钟中断的cnt值 */
void set_next_trigger()
{
    sbi_set_timer(r_mtime() + TIMER_TIMEBASE_HZ / TIMER_TICKS_PER_SEC);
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
    return r_mtime() / (TIMER_TIMEBASE_HZ / 1000000ULL);
}
