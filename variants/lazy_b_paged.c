// lazy_b_paged.c -- SKETCH. Lazy copy-back via page protection, page granularity.
//
// Idea: instead of copying GPU results into the game's CPU-visible buffer after
// every GPU write, arm the buffer's pages with PAGE_NOACCESS. If the game's CPU
// never touches them, no copy happens. On the first CPU access, a vectored
// exception handler does the copy for that page, re-enables access, and resumes.
//
// Hooks you'd wire into the translation layer:
//   lcb_register(...)    when a buffer is created (returns -1 if rejected: copy eagerly yourself)
//   lcb_gpu_wrote(...)   where the eager copy-back currently runs (replace it)
//   lcb_flush(...)       before any API call that reads the buffer in-kernel
//                        (ReadFile/WriteFile/memcpy-in-driver): kernel-mode access
//                        returns an error instead of faulting, so flush first.
//
// Sketch limits: cpu must be page-aligned and size a multiple of 4096 (the engine handles any
// size); one global lock (lazy_c uses per-buffer locks); no unregister (the engine has one).

#include <windows.h>
#include <stdio.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#define PAGE 4096
#define MAX_BUFS 256
// Adaptive rule (a rate, not a lifetime total): if at least HOT_NUM/HOT_DEN of a buffer's
// pages were faulted in last cycle, copy eagerly for BACKOFF_CYCLES cycles, then probe lazy again.
#define HOT_NUM 1
#define HOT_DEN 4
#define BACKOFF_CYCLES 128

typedef struct {
    uint8_t *cpu;        // game-visible range (page aligned)
    const uint8_t *gpu;  // where the GPU wrote (unified memory: shared source)
    size_t   size;
    uint8_t *armed;      // per-page: 1 = NOACCESS, copy pending
    int      any_armed;  // skip VirtualProtect on the eager path when nothing is armed
    LONG     faulted;    // pages faulted this cycle
    LONG     eager_left; // >0: copy eagerly this many more cycles
} Buf;

static Buf g_bufs[MAX_BUFS];
static int g_n;
static SRWLOCK g_lock = SRWLOCK_INIT;

int lcb_register(void *cpu, const void *gpu, size_t size) {
    if (g_n >= MAX_BUFS) { fprintf(stderr, "lazy_b: MAX_BUFS reached, buffer not managed\n"); return -1; }
    if (((uintptr_t)cpu | size) & (PAGE - 1) || !size) { fprintf(stderr, "lazy_b: needs page-aligned cpu and size multiple of 4096\n"); return -1; }
    Buf *b = &g_bufs[g_n];
    b->cpu = cpu; b->gpu = gpu; b->size = size;
    b->armed = calloc(size / PAGE, 1);
    return g_n++;
}

// Replaces the eager memcpy. Cheap: just flips page protection.
void lcb_gpu_wrote(int id) {
    if (id < 0 || id >= g_n) return;
    Buf *b = &g_bufs[id];
    DWORD old;
    size_t npages = b->size / PAGE;
    AcquireSRWLockExclusive(&g_lock);

    // Judge last cycle by how many pages the CPU actually touched.
    if (b->faulted * HOT_DEN >= (LONG)npages * HOT_NUM && b->eager_left == 0)
        b->eager_left = BACKOFF_CYCLES;
    b->faulted = 0;

    if (b->eager_left > 0) {
        b->eager_left--;
        if (b->any_armed) {                 // only pay for VirtualProtect if pages are still armed
            if (!VirtualProtect(b->cpu, b->size, PAGE_READWRITE, &old))
                fprintf(stderr, "lazy_b: VirtualProtect(READWRITE) failed (%lu)\n", GetLastError());
            memset(b->armed, 0, npages);
            b->any_armed = 0;
        }
        memcpy(b->cpu, b->gpu, b->size);
    } else if (VirtualProtect(b->cpu, b->size, PAGE_NOACCESS, &old)) {
        memset(b->armed, 1, npages);
        b->any_armed = 1;
    } else {                                // cannot arm: never believe pages are armed when they are not
        fprintf(stderr, "lazy_b: VirtualProtect(NOACCESS) failed (%lu); copying eagerly\n", GetLastError());
        memcpy(b->cpu, b->gpu, b->size);
        memset(b->armed, 0, npages);
        b->any_armed = 0;
    }
    ReleaseSRWLockExclusive(&g_lock);
}

// Call before kernel/driver code reads a buffer on the game's behalf.
void lcb_flush(int id) {
    if (id < 0 || id >= g_n) return;
    Buf *b = &g_bufs[id];
    DWORD old;
    AcquireSRWLockExclusive(&g_lock);
    if (!VirtualProtect(b->cpu, b->size, PAGE_READWRITE, &old))
        fprintf(stderr, "lazy_b: VirtualProtect(READWRITE) failed (%lu)\n", GetLastError());
    for (size_t p = 0; p < b->size / PAGE; p++)
        if (b->armed[p]) { memcpy(b->cpu + p*PAGE, b->gpu + p*PAGE, PAGE); b->armed[p] = 0; }
    b->any_armed = 0;
    ReleaseSRWLockExclusive(&g_lock);
}

// A fault we did not cause: if the page is already accessible another thread handled it (retry);
// otherwise it is the game's own fault, so pass it on. An unconditional retry loops forever.
static LONG retry_if_accessible(uint8_t *a) {
    MEMORY_BASIC_INFORMATION m;
    return (VirtualQuery(a, &m, sizeof m) && (m.Protect & (PAGE_READWRITE | PAGE_EXECUTE_READWRITE)))
           ? EXCEPTION_CONTINUE_EXECUTION : EXCEPTION_CONTINUE_SEARCH;
}

static LONG CALLBACK handler(PEXCEPTION_POINTERS ep) {
    if (ep->ExceptionRecord->ExceptionCode != EXCEPTION_ACCESS_VIOLATION)
        return EXCEPTION_CONTINUE_SEARCH;
    if (ep->ExceptionRecord->ExceptionInformation[0] > 1) return EXCEPTION_CONTINUE_SEARCH;   // execute (DEP) faults are never ours
    uint8_t *addr = (uint8_t *)ep->ExceptionRecord->ExceptionInformation[1];
    for (int i = 0; i < g_n; i++) {
        Buf *b = &g_bufs[i];
        if (addr < b->cpu || addr >= b->cpu + b->size) continue;

        size_t p = (size_t)(addr - b->cpu) / PAGE;
        DWORD old; int handled = 0;
        AcquireSRWLockExclusive(&g_lock);
        if (b->armed[p]) {
            if (!VirtualProtect(b->cpu + p*PAGE, PAGE, PAGE_READWRITE, &old))
                fprintf(stderr, "lazy_b: VirtualProtect(READWRITE) failed (%lu)\n", GetLastError());
            memcpy(b->cpu + p*PAGE, b->gpu + p*PAGE, PAGE);  // copy only what was touched
            b->armed[p] = 0;
            b->faulted++;                                    // feeds the per-cycle hot rule
            handled = 1;
        }
        ReleaseSRWLockExclusive(&g_lock);
        return handled ? EXCEPTION_CONTINUE_EXECUTION : retry_if_accessible(addr);
    }
    return EXCEPTION_CONTINUE_SEARCH;          // not ours
}

void lcb_init(void) { AddVectoredExceptionHandler(1, handler); }
