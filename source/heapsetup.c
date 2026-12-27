#include <3ds.h>
#include <3ds/allocator/mappable.h>
#include "ramstore.h"

#define HEAP_AREA_MAX (OS_HEAP_AREA_END - OS_HEAP_AREA_BEGIN)  

// 13MB for app processes (1MB more room for saving), + a set amount per memory mode for saving photos to memory
// (64 = 2MB, 80 = 2.5MB, 124 = 3MB, 178 = 4MB)
#define HEAP_KEEP (13u * 1024 * 1024 + RAM_MAX_BYTES)

// 10MB Minimum 
#define LINEAR_MIN (16u * 1024 * 1024)

// Shrink whenever the kernel screams
#define LINEAR_STEP   (8u * 1024 * 1024)


extern char *fake_heap_start;
extern char *fake_heap_end;
extern u32 __ctru_heap, __ctru_linear_heap;
extern u32 __ctru_heap_size, __ctru_linear_heap_size;

void __system_allocateHeaps(void)
{
    Result rc;

    // How much memory this process may still commit
    Handle reslimit = 0;
    rc = svcGetResourceLimit(&reslimit, CUR_PROCESS_HANDLE);
    if (R_FAILED(rc)) svcBreak(USERBREAK_PANIC);
    ResourceLimitType type = RESLIMIT_COMMIT;
    s64 maxCommit = 0, curCommit = 0;
    svcGetResourceLimitLimitValues(&maxCommit, reslimit, &type, 1);
    svcGetResourceLimitCurrentValues(&curCommit, reslimit, &type, 1);
    svcCloseHandle(reslimit);
    u32 remaining = (u32)(maxCommit - curCommit) & ~0xFFFu;

    // Fixed amount for heap, linear gets remaining
    // Frame saving is faster in linear
    u32 heap = HEAP_KEEP;
    if (remaining < heap + LINEAR_MIN) heap = remaining > 2 * LINEAR_MIN ? remaining - LINEAR_MIN : remaining / 2;
    heap &= ~0xFFFu;
    u32 linear = remaining - heap;

    // Allocate linear first, if its refused then step down until it doesn't scream
    // 172MB mode has issues, who could have guessed.
    for (;;) {
        rc = svcControlMemory(&__ctru_linear_heap, 0x0, 0x0, linear, MEMOP_ALLOC_LINEAR, MEMPERM_READ | MEMPERM_WRITE);
        if (R_SUCCEEDED(rc)) break;
        if (linear <= LINEAR_MIN) svcBreak(USERBREAK_PANIC);
        linear = linear > LINEAR_MIN + LINEAR_STEP ? linear - LINEAR_STEP : LINEAR_MIN;
    }
    __ctru_linear_heap_size = linear;

    // Main heap, whatever is 
    heap = remaining - linear;
    if (heap > HEAP_AREA_MAX) heap = HEAP_AREA_MAX;
    heap &= ~0xFFFu;
    __ctru_heap_size = heap;
    rc = svcControlMemory(&__ctru_heap, OS_HEAP_AREA_BEGIN, 0x0, __ctru_heap_size, MEMOP_ALLOC, MEMPERM_READ | MEMPERM_WRITE);
    if (R_FAILED(rc)) svcBreak(USERBREAK_PANIC);

    mappableInit(OS_MAP_AREA_BEGIN, OS_MAP_AREA_END);

    fake_heap_start = (char *)__ctru_heap;
    fake_heap_end = fake_heap_start + __ctru_heap_size;
}
