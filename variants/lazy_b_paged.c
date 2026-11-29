// lazy_copyback.c -- SKETCH, untested. Illustrates lazy copy-back via page protection.
//
// Idea: instead of copying GPU results into the game's CPU-visible buffer after
// every GPU write, arm the buffer's pages with PAGE_NOACCESS. If the game's CPU
// never touches them, no copy happens. On the first CPU access, a vectored
// exception handler does the copy for that page, re-enables access, and resumes.
//
// Hooks you'd wire into the translation layer:
//   lcb_register(...)    when a buffer is created
//   lcb_gpu_wrote(...)   where the eager copy-back currently runs (replace it)
//   lcb_before_api_read  before any API call that reads the buffer in-kernel
//                        (ReadFile/WriteFile/memcpy-in-driver): kernel-mode access
//                        returns an error instead of faulting, so flush first.

#include <windows.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#define PAGE 4096
#define MAX_BUFS 256
#define EAGER_AFTER_FAULTS 64   // adaptive: hot buffers go back to eager copy

typedef struct {
    uint8_t *cpu;        // game-visible range (page aligned)
    const uint8_t *gpu;  // where the GPU wrote (unified memory: shared source)
    size_t   size;
    uint8_t *armed;      // per-page: 1 = NOACCESS, copy pending
    volatile LONG faults;
    int      eager;
} Buf;

static Buf g_bufs[MAX_BUFS];
static int g_n;
static SRWLOCK g_lock = SRWLOCK_INIT;

int lcb_register(void *cpu, const void *gpu, size_t size) {
    Buf *b = &g_bufs[g_n];
    b->cpu = cpu; b->gpu = gpu; b->size = size;
    b->armed = calloc(size / PAGE, 1);
    return g_n++;
}

// Replaces the eager memcpy. Cheap: just flips page protection.
void lcb_gpu_wrote(int id) {
    Buf *b = &g_bufs[id];
    DWORD old;
    if (b->eager) {
        // Pages may still be armed from an earlier lazy cycle: unprotect first so the
        // memcpy doesn't fault into our own handler.
        VirtualProtect(b->cpu, b->size, PAGE_READWRITE, &old);
        memset(b->armed, 0, b->size / PAGE);
        memcpy(b->cpu, b->gpu, b->size);
        return;
    }
    VirtualProtect(b->cpu, b->size, PAGE_NOACCESS, &old);
    memset(b->armed, 1, b->size / PAGE);
}

// Call before kernel/driver code reads a buffer on the game's behalf.
void lcb_flush(int id) {
    Buf *b = &g_bufs[id];
    DWORD old;
    VirtualProtect(b->cpu, b->size, PAGE_READWRITE, &old);
    for (size_t p = 0; p < b->size / PAGE; p++)
        if (b->armed[p]) { memcpy(b->cpu + p*PAGE, b->gpu + p*PAGE, PAGE); b->armed[p] = 0; }
}

static LONG CALLBACK handler(PEXCEPTION_POINTERS ep) {
    if (ep->ExceptionRecord->ExceptionCode != EXCEPTION_ACCESS_VIOLATION)
        return EXCEPTION_CONTINUE_SEARCH;
    uint8_t *addr = (uint8_t *)ep->ExceptionRecord->ExceptionInformation[1];
    for (int i = 0; i < g_n; i++) {
        Buf *b = &g_bufs[i];
        if (addr < b->cpu || addr >= b->cpu + b->size) continue;

        size_t p = (size_t)(addr - b->cpu) / PAGE;
        DWORD old;
        AcquireSRWLockExclusive(&g_lock);
        if (b->armed[p]) {
            VirtualProtect(b->cpu + p*PAGE, PAGE, PAGE_READWRITE, &old);
            memcpy(b->cpu + p*PAGE, b->gpu + p*PAGE, PAGE);  // copy only what was touched
            b->armed[p] = 0;
            // Log (buffer id, page, RIP) here: this is your real "who reads it" data.
            if (InterlockedIncrement(&b->faults) > EAGER_AFTER_FAULTS) b->eager = 1;
        }
        ReleaseSRWLockExclusive(&g_lock);
        return EXCEPTION_CONTINUE_EXECUTION;   // retry the faulting instruction
    }
    return EXCEPTION_CONTINUE_SEARCH;          // not ours
}

void lcb_init(void) { AddVectoredExceptionHandler(1, handler); }
