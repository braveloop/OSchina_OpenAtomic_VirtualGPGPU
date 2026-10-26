#ifndef RVOS_TUTORIAL_COPY_H
#define RVOS_TUTORIAL_COPY_H

#include "bo.h"

#define TU_COPY_JOB_CAPACITY 16U

int tu_copy_job_prepare(TuTask *owner, const TuCopyAsync *request,
                        u64 *job, u32 *device);
#if TU_HAS_UNIT_34
int tu_copy_job_prepare_2d(TuTask *owner, const TuCopy2DAsync *request,
                           u64 *job, u32 *device);
#endif
#if TU_HAS_UNIT_35
int tu_copy_job_prepare_d2d(TuTask *owner, const TuCopyD2DAsync *request,
                            u64 *job, u32 *device);
#endif
int tu_copy_job_start(u64 job);
int tu_copy_job_poll(u64 job);
int tu_copy_job_reap(u64 job, int *result);
int tu_copy_job_cancel(u64 job);

#endif
