#pragma once
#include <stdint.h>
struct fake_stats { unsigned submits, commands, binds, live, syncobjs, fence_waits, last_wait_count, faults; int refuse_long_lists; };
extern struct fake_stats fake;
extern int fake_hold; /* leave work unfinished until fake_finish() */
void fake_finish(void);
int fake_mapped(uint64_t iova, uint64_t size);
void fake_lose(int fd); /* as after a GPU fault */
