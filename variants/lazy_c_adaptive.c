// lazy_c_adaptive.c -- SKETCH, untested. Page-granular lazy copy-back with:
//   * per-buffer locks (no global lock in the fault path)
//   * adaptive fallback that PROBES again later (v. lazy_b, which never goes back)
//   * a fence hook: arm only when the GPU's work for this buffer has completed
//   * lcb_flush_range for API boundaries (ReadFile/WriteFile/driver calls)
//
// Adaptive rule: after each arm cycle, if more than HOT_FRACTION of pages were
// faulted in, the buffer is "hot": copy eagerly for the next BACKOFF cycles, then
// try lazy again (the game's access pattern can change between scenes).

#include <windows.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#define PAGE 4096
#define MAX_BUFS 256
#define HOT_FRACTION_NUM 1     // hot if faulted pages >= pages * 1/4
#define HOT_FRACTION_DEN 4
#define BACKOFF_CYCLES 128

typedef struct {
    uint8_t *cpu; const uint8_t *gpu; size_t size, npages;
    uint8_t *pending;                 // 1 = page armed, copy owed
    volatile LONG faulted;            // pages faulted this cycle
    LONG eager_left;                  // >0: copy eagerly this many more cycles
    int any_armed;                    // skip VirtualProtect on the eager path when nothing is armed
    SRWLOCK lock;
} Buf;

static Buf g_bufs[MAX_BUFS];
static int g_n;

int lcb_register(void *cpu, const void *gpu, size_t size) {
    Buf *b = &g_bufs[g_n];
    b->cpu = cpu; b->gpu = gpu; b->size = size; b->npages = size / PAGE;
    b->pending = calloc(b->npages, 1);
    InitializeSRWLock(&b->lock);
    return g_n++;
}

// Call when the GPU work that writes this buffer is KNOWN COMPLETE (fence signaled),
// not merely submitted -- otherwise a lazily copied page may be read mid-write.
void lcb_gpu_wrote_fenced(int id) {
    Buf *b = &g_bufs[id]; DWORD old;
    AcquireSRWLockExclusive(&b->lock);

    // Evaluate last cycle's pattern.
    if (b->faulted * HOT_FRACTION_DEN >= (LONG)b->npages * HOT_FRACTION_NUM && b->eager_left == 0)
        b->eager_left = BACKOFF_CYCLES;
    b->faulted = 0;

    if (b->eager_left > 0) {
        b->eager_left--;
        if (b->any_armed) {
            VirtualProtect(b->cpu, b->size, PAGE_READWRITE, &old);
            memset(b->pending, 0, b->npages);
            b->any_armed = 0;
        }
        memcpy(b->cpu, b->gpu, b->size);
        // Note: while eager we can't observe faults, so "hot" is decided purely by the
        // backoff timer; the first lazy cycle after it re-measures.
    } else {
        VirtualProtect(b->cpu, b->size, PAGE_NOACCESS, &old);
        memset(b->pending, 1, b->npages);
        b->any_armed = 1;
    }
    ReleaseSRWLockExclusive(&b->lock);
}

// Flush any owed pages overlapping [p, p+len). Call before kernel/driver reads.
void lcb_flush_range(int id, const void *p, size_t len) {
    Buf *b = &g_bufs[id]; DWORD old;
    size_t first = ((const uint8_t *)p - b->cpu) / PAGE;
    size_t last  = (((const uint8_t *)p - b->cpu) + len - 1) / PAGE;
    AcquireSRWLockExclusive(&b->lock);
    for (size_t pg = first; pg <= last && pg < b->npages; pg++)
        if (b->pending[pg]) {
            VirtualProtect(b->cpu + pg*PAGE, PAGE, PAGE_READWRITE, &old);
            memcpy(b->cpu + pg*PAGE, b->gpu + pg*PAGE, PAGE);
            b->pending[pg] = 0;
            InterlockedIncrement(&b->faulted);
        }
    ReleaseSRWLockExclusive(&b->lock);
}

static LONG CALLBACK handler(PEXCEPTION_POINTERS ep) {
    EXCEPTION_RECORD *er = ep->ExceptionRecord;
    if (er->ExceptionCode != EXCEPTION_ACCESS_VIOLATION) return EXCEPTION_CONTINUE_SEARCH;
    uint8_t *a = (uint8_t *)er->ExceptionInformation[1];
    for (int i = 0; i < g_n; i++) {
        Buf *b = &g_bufs[i];
        if (a < b->cpu || a >= b->cpu + b->size) continue;
        lcb_flush_range(i, a, 1);          // copies just the faulting page
        return EXCEPTION_CONTINUE_EXECUTION;
    }
    return EXCEPTION_CONTINUE_SEARCH;
}

void lcb_init(void) { AddVectoredExceptionHandler(1, handler); }
