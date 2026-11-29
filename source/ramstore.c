#include <3ds.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "ramstore.h"

static RamPhoto photos[RAM_MAX_PHOTOS];
static int count = 0;
static size_t total = 0;
static LightLock lock;
static bool lockReady = false;

static void ensureLock(void)
{
    if (!lockReady) { LightLock_Init(&lock); lockReady = true; }
}

static void dropOldest(void)
{
    if (!count) return;
    total -= photos[0].size;
    free(photos[0].data);
    memmove(&photos[0], &photos[1], (size_t)(count - 1) * sizeof photos[0]);
    count--;
}

bool ramStoreAdd(const char *name, u8 *data, size_t size)
{
    if (!data || !size) return false;
    if (size > RAM_MAX_BYTES) { free(data); return false; }
    ensureLock();
    LightLock_Lock(&lock);
    while (count && (count >= RAM_MAX_PHOTOS || total + size > RAM_MAX_BYTES)) dropOldest();
    RamPhoto *p = &photos[count++];
    snprintf(p->name, sizeof p->name, "%s", name);
    p->data = data;
    p->size = size;
    total += size;
    LightLock_Unlock(&lock);
    return true;
}

int ramStoreCount(void) { return count; }

const RamPhoto *ramStoreGet(int i) { return (i >= 0 && i < count) ? &photos[i] : NULL; }

const RamPhoto *ramStoreFind(const char *name)
{
    for (int i = 0; i < count; i++)
        if (!strcmp(photos[i].name, name)) return &photos[i];
    return NULL;
}

size_t ramStoreBytes(void) { return total; }

void ramStoreClear(void)
{
    ensureLock();
    LightLock_Lock(&lock);
    while (count) dropOldest();
    LightLock_Unlock(&lock);
}
