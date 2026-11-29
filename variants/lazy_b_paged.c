// lazy_b_paged.c -- SKETCH. Page-granular lazy copy-back with adaptive backoff. (This file is the merge of the
// earlier lazy_b and lazy_c sketches: they had the same adaptive rule and handler, and lazy_c only added the
// items below, so the simpler one was dropped.)
//   * per-buffer locks (no global lock in the fault path)
//   * adaptive fallback that PROBES again later
//   * a fence hook: arm only when the GPU's work for this buffer has completed
//   * lcb_flush_range for API boundaries (ReadFile/WriteFile/driver calls)
//
// Adaptive rule: after each arm cycle, if more than HOT_FRACTION of pages were
// faulted in, the buffer is "hot": copy eagerly for the next BACKOFF cycles, then
// try lazy again (the game's access pattern can change between scenes).
//
// Sketch limits: cpu must be page-aligned and size a multiple of 4096 (the engine handles any
// size); no unregister (the engine has one). lcb_register returns -1 when it rejects a buffer
// (bad alignment/size or MAX_BUFS): the caller must then copy eagerly itself.

#include <windows.h>
#include <stdio.h>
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
    if (g_n >= MAX_BUFS) { fprintf(stderr, "lazy_b: MAX_BUFS reached, buffer not managed\n"); return -1; }
    if (((uintptr_t)cpu | size) & (PAGE - 1) || !size) { fprintf(stderr, "lazy_b: needs page-aligned cpu and size multiple of 4096\n"); return -1; }
    Buf *b = &g_bufs[g_n];
    b->cpu = cpu; b->gpu = gpu; b->size = size; b->npages = size / PAGE;
    b->pending = calloc(b->npages, 1);
    InitializeSRWLock(&b->lock);
    return g_n++;
}

// Call when the GPU work that writes this buffer is KNOWN COMPLETE (fence signaled),
// not merely submitted -- otherwise a lazily copied page may be read mid-write.
void lcb_gpu_wrote_fenced(int id) {
    if (id < 0 || id >= g_n) return;
    Buf *b = &g_bufs[id]; DWORD old;
    AcquireSRWLockExclusive(&b->lock);

    // Evaluate last cycle's pattern.
    if (b->faulted * HOT_FRACTION_DEN >= (LONG)b->npages * HOT_FRACTION_NUM && b->eager_left == 0)
        b->eager_left = BACKOFF_CYCLES;
    b->faulted = 0;

    if (b->eager_left > 0) {
        b->eager_left--;
        if (b->any_armed) {
            if (!VirtualProtect(b->cpu, b->size, PAGE_READWRITE, &old))
                fprintf(stderr, "lazy_b: VirtualProtect(READWRITE) failed (%lu)\n", GetLastError());
            memset(b->pending, 0, b->npages);
            b->any_armed = 0;
        }
        memcpy(b->cpu, b->gpu, b->size);
        // Note: while eager we can't observe faults, so "hot" is decided purely by the
        // backoff timer; the first lazy cycle after it re-measures.
    } else if (VirtualProtect(b->cpu, b->size, PAGE_NOACCESS, &old)) {
        memset(b->pending, 1, b->npages);
        b->any_armed = 1;
    } else {                            // cannot arm: never believe pages are armed when they are not
        fprintf(stderr, "lazy_b: VirtualProtect(NOACCESS) failed (%lu); copying eagerly\n", GetLastError());
        memcpy(b->cpu, b->gpu, b->size);
        memset(b->pending, 0, b->npages);
        b->any_armed = 0;
    }
    ReleaseSRWLockExclusive(&b->lock);
}

// Flush any owed pages overlapping [p, p+len). Call before kernel/driver reads.
// Returns how many pages it copied (0 = nothing was owed there).
int lcb_flush_range(int id, const void *p, size_t len) {
    if (id < 0 || id >= g_n || !len) return 0;
    Buf *b = &g_bufs[id]; DWORD old; int n = 0;
    ptrdiff_t s = (const uint8_t *)p - b->cpu, e = s + (ptrdiff_t)len - 1;
    if (e < 0) return 0;
    if (s < 0) s = 0;
    size_t first = (size_t)s / PAGE, last = (size_t)e / PAGE;
    AcquireSRWLockExclusive(&b->lock);
    for (size_t pg = first; pg <= last && pg < b->npages; pg++)
        if (b->pending[pg]) {
            if (!VirtualProtect(b->cpu + pg*PAGE, PAGE, PAGE_READWRITE, &old))
                fprintf(stderr, "lazy_b: VirtualProtect(READWRITE) failed (%lu)\n", GetLastError());
            memcpy(b->cpu + pg*PAGE, b->gpu + pg*PAGE, PAGE);
            b->pending[pg] = 0;
            InterlockedIncrement(&b->faulted);
            n++;
        }
    ReleaseSRWLockExclusive(&b->lock);
    return n;
}

// A fault we did not cause: if the page is already accessible another thread handled it (retry);
// otherwise it is the game's own fault, so pass it on. An unconditional retry loops forever.
static LONG retry_if_accessible(uint8_t *a) {
    MEMORY_BASIC_INFORMATION m;
    return (VirtualQuery(a, &m, sizeof m) && (m.Protect & (PAGE_READWRITE | PAGE_EXECUTE_READWRITE)))
           ? EXCEPTION_CONTINUE_EXECUTION : EXCEPTION_CONTINUE_SEARCH;
}

static LONG CALLBACK handler(PEXCEPTION_POINTERS ep) {
    EXCEPTION_RECORD *er = ep->ExceptionRecord;
    if (er->ExceptionCode != EXCEPTION_ACCESS_VIOLATION) return EXCEPTION_CONTINUE_SEARCH;
    if (er->ExceptionInformation[0] > 1) return EXCEPTION_CONTINUE_SEARCH;   // execute (DEP) faults are never ours
    uint8_t *a = (uint8_t *)er->ExceptionInformation[1];
    for (int i = 0; i < g_n; i++) {
        Buf *b = &g_bufs[i];
        if (a < b->cpu || a >= b->cpu + b->size) continue;
        if (lcb_flush_range(i, a, 1)) return EXCEPTION_CONTINUE_EXECUTION;   // copied just the faulting page
        return retry_if_accessible(a);
    }
    return EXCEPTION_CONTINUE_SEARCH;
}

void lcb_init(void) { AddVectoredExceptionHandler(1, handler); }
