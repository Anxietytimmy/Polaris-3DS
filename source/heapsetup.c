#include <3ds.h>
#include <3ds/allocator/mappable.h>

#define HEAP_AREA_MAX (OS_HEAP_AREA_END - OS_HEAP_AREA_BEGIN)  
// 24MB minimum
#define LINEAR_MIN    (24u * 1024 * 1024)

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

    // Linear given a fixed amount while the rest is heap, anything left over flows back into linear
    u32 linear = LINEAR_MIN;
    if (linear > remaining / 2) linear = (remaining / 2) & ~0xFFFu;
    u32 heap = remaining - linear;
    if (heap > HEAP_AREA_MAX) {
        heap = HEAP_AREA_MAX;
        linear = remaining - heap;
    }
    __ctru_heap_size = heap;
    __ctru_linear_heap_size = linear;

    // Main heap
    rc = svcControlMemory(&__ctru_heap, OS_HEAP_AREA_BEGIN, 0x0, __ctru_heap_size, MEMOP_ALLOC, MEMPERM_READ | MEMPERM_WRITE);
    if (R_FAILED(rc)) svcBreak(USERBREAK_PANIC);

    // Linear heap
    rc = svcControlMemory(&__ctru_linear_heap, 0x0, 0x0, __ctru_linear_heap_size, MEMOP_ALLOC_LINEAR, MEMPERM_READ | MEMPERM_WRITE);
    if (R_FAILED(rc)) svcBreak(USERBREAK_PANIC);

    mappableInit(OS_MAP_AREA_BEGIN, OS_MAP_AREA_END);

    fake_heap_start = (char *)__ctru_heap;
    fake_heap_end = fake_heap_start + __ctru_heap_size;
}
