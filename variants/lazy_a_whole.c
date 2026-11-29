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

int lcb_register(void *cpu, const void *gpu, size_t size) {
    Buf *b = &g_bufs[g_n];
    b->cpu = cpu; b->gpu = gpu; b->size = size;
    InitializeSRWLock(&b->lock);
    return g_n++;
}

void lcb_gpu_wrote(int id) {            // replaces the eager memcpy
    Buf *b = &g_bufs[id]; DWORD old;
    AcquireSRWLockExclusive(&b->lock);
    VirtualProtect(b->cpu, b->size, PAGE_NOACCESS, &old);
    b->pending = 1;
    ReleaseSRWLockExclusive(&b->lock);
}

void lcb_flush(int id) {                // call before kernel/driver reads the buffer
    Buf *b = &g_bufs[id]; DWORD old;
    AcquireSRWLockExclusive(&b->lock);
    if (b->pending) {
        VirtualProtect(b->cpu, b->size, PAGE_READWRITE, &old);
        memcpy(b->cpu, b->gpu, b->size);
        b->pending = 0;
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
        lcb_flush(i);
        return EXCEPTION_CONTINUE_EXECUTION;
    }
    return EXCEPTION_CONTINUE_SEARCH;
}

void lcb_init(void) { AddVectoredExceptionHandler(1, handler); }
