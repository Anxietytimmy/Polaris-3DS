#ifndef POLARIS_RAMSTORE_H
#define POLARIS_RAMSTORE_H

#include <3ds.h>

#define RAM_MAX_PHOTOS 64
// Defined by memory mode, 2MB if 64, 2.5 if 80, 3 if 124 and 4 if 178
static inline u32 ramPhotoBudget(void)
{
    u32 app = osGetMemRegionSize(MEMREGION_APPLICATION) >> 20;
    return (app <= 72 ? 2048u : app <= 100 ? 2560u : app <= 150 ? 3072u : 4096u) * 1024;
}
#define RAM_MAX_BYTES  ramPhotoBudget()

typedef struct {
    char name[32];     
    u8 *data;          
    size_t size;
} RamPhoto;

bool ramStoreAdd(const char *name, u8 *data, size_t size);

int ramStoreCount(void);
const RamPhoto *ramStoreGet(int i);
const RamPhoto *ramStoreFind(const char *name);


size_t ramStoreBytes(void); 
void ramStoreClear(void);  

#endif
