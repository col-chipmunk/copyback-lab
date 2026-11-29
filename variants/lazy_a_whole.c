// lazy_a_whole.c -- SKETCH, untested. Simplest lazy copy-back: whole-buffer granularity.
//
// GPU wrote -> arm whole buffer (NOACCESS). First CPU touch of ANY page copies the
// ENTIRE buffer. Good for small buffers that are read all-or-nothing; wasteful for
// big buffers that are read sparsely (see lazy_b_paged.c).
//
// KNOWN RACE: the handler re-enables access before/while copying, so a second thread
// can read a half-copied buffer. Fix = copy through a second mapped view while the
// game's view is still NOACCESS (see copyback_engine.c, "alias" option).

#include <windows.h>
#include <stdio.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#define MAX_BUFS 256

typedef struct {
    uint8_t *cpu; const uint8_t *gpu; size_t size;
    volatile LONG pending;
    SRWLOCK lock;
} Buf;

static Buf g_bufs[MAX_BUFS];
static int g_n;

// Sketch limits: cpu must be page-aligned and size a multiple of 4096 (the engine handles any size).
// Returns -1 if rejected (bad alignment/size, or MAX_BUFS reached): the caller must then copy eagerly itself.
int lcb_register(void *cpu, const void *gpu, size_t size) {
    if (g_n >= MAX_BUFS) { fprintf(stderr, "lazy_a: MAX_BUFS reached, buffer not managed\n"); return -1; }
    if (((uintptr_t)cpu | size) & 4095 || !size) { fprintf(stderr, "lazy_a: needs page-aligned cpu and size multiple of 4096\n"); return -1; }
    Buf *b = &g_bufs[g_n];
    b->cpu = cpu; b->gpu = gpu; b->size = size;
    InitializeSRWLock(&b->lock);
    return g_n++;
}

void lcb_gpu_wrote(int id) {            // replaces the eager memcpy
    if (id < 0 || id >= g_n) return;
    Buf *b = &g_bufs[id]; DWORD old;
    AcquireSRWLockExclusive(&b->lock);
    if (VirtualProtect(b->cpu, b->size, PAGE_NOACCESS, &old)) b->pending = 1;
    else {                              // cannot arm (large pages, image-backed mapping...): copy now rather than serve stale data
        fprintf(stderr, "lazy_a: VirtualProtect(NOACCESS) failed (%lu); copying eagerly\n", GetLastError());
        memcpy(b->cpu, b->gpu, b->size); b->pending = 0;
    }
    ReleaseSRWLockExclusive(&b->lock);
}

void lcb_flush(int id) {                // call before kernel/driver reads the buffer
    if (id < 0 || id >= g_n) return;
    Buf *b = &g_bufs[id]; DWORD old;
    AcquireSRWLockExclusive(&b->lock);
    if (b->pending) {
        if (!VirtualProtect(b->cpu, b->size, PAGE_READWRITE, &old))
            fprintf(stderr, "lazy_a: VirtualProtect(READWRITE) failed (%lu)\n", GetLastError());
        memcpy(b->cpu, b->gpu, b->size);
        b->pending = 0;
    }
    ReleaseSRWLockExclusive(&b->lock);
}

// A fault we did not cause (page already accessible = another thread handled it: retry; still no access
// = the game's own fault: pass it on). Returning CONTINUE_EXECUTION unconditionally loops forever.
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
        if (b->pending) { lcb_flush(i); return EXCEPTION_CONTINUE_EXECUTION; }
        return retry_if_accessible(a);
    }
    return EXCEPTION_CONTINUE_SEARCH;
}

void lcb_init(void) { AddVectoredExceptionHandler(1, handler); }
