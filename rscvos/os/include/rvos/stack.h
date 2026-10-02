#ifndef RVOS_STACK_H__
#define RVOS_STACK_H__

#include <rvos/os.h>

/* The recycled-frame container must hold every page in RVOS's 128 MiB
 * managed physical range; DMA frees can otherwise silently lose frames. */
#define MAX_SIZE ((PHYSTOP - KERNBASE) / PAGE_SIZE)

typedef struct {
    u64 data[MAX_SIZE];
    int top;    // 不能定义成无符号类型，不然会导致 -1 > 0
} Stack;

bool isEmpty(Stack *stack);
bool isFull(Stack *stack);
void initStack(Stack *stack);
void push(Stack *stack, u64 value);
u64 pop(Stack *stack);
u64 top(Stack *stack);

#endif
