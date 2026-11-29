#ifndef POLARIS_RAMSTORE_H
#define POLARIS_RAMSTORE_H

#include <3ds.h>

#define RAM_MAX_PHOTOS 64
// ~16MB
#define RAM_MAX_BYTES  (16u * 1024 * 1024)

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