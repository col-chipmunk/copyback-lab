// copyback_logger.c -- SKETCH, untested. Observation-only: never skips a copy.
//
// The existing eager copy-back keeps running, so game data is always correct.
// After each copy-back we arm the buffer (PAGE_NOACCESS). Any CPU access traps,
// gets logged (buffer, page, read/write, RIP, frame), access is restored, and the
// game continues. The next copy-back re-arms. Output: per-buffer stats on exit.
//
// Wiring (two hooks around the runtime's existing copy-back):
//   lcb_before_copyback(id)  -> disarm so the runtime's own memcpy doesn't self-fault
//   ...runtime copy-back runs...
//   lcb_after_copyback(id)   -> arm and start watching
//   lcb_frame()              -> call once per present, for frame numbering
//
// Caveat: NOACCESS makes kernel-side reads (ReadFile/WriteFile into the buffer)
// fail instead of fault. If you see odd I/O errors, that's why: log those
// buffers via a hook on the I/O call rather than relying on the trap.

#include <windows.h>
#include <stdio.h>
#include <stdint.h>

#define PAGE 4096
#define MAX_BUFS 256

typedef struct {
    uint8_t *cpu; size_t size;
    volatile LONG armed;                 // 1 while watching
    volatile LONG64 copybacks;           // times the runtime copied back
    volatile LONG64 reads, writes;       // CPU accesses seen
    volatile LONG64 first_read_frame;    // -1 until seen
    volatile LONG64 last_rip;
} Buf;

static Buf g_bufs[MAX_BUFS];
static int g_n;
static volatile LONG64 g_frame;

void lcb_frame(void) { InterlockedIncrement64(&g_frame); }

int lcb_register(void *cpu, size_t size) {
    Buf *b = &g_bufs[g_n];
    b->cpu = cpu; b->size = size; b->first_read_frame = -1;
    return g_n++;
}

void lcb_before_copyback(int id) {
    Buf *b = &g_bufs[id]; DWORD old;
    if (InterlockedExchange(&b->armed, 0))
        VirtualProtect(b->cpu, b->size, PAGE_READWRITE, &old);
}

void lcb_after_copyback(int id) {
    Buf *b = &g_bufs[id]; DWORD old;
    InterlockedIncrement64(&b->copybacks);
    VirtualProtect(b->cpu, b->size, PAGE_NOACCESS, &old);
    InterlockedExchange(&b->armed, 1);
}

static LONG CALLBACK handler(PEXCEPTION_POINTERS ep) {
    EXCEPTION_RECORD *er = ep->ExceptionRecord;
    if (er->ExceptionCode != EXCEPTION_ACCESS_VIOLATION) return EXCEPTION_CONTINUE_SEARCH;
    uint8_t *addr = (uint8_t *)er->ExceptionInformation[1];
    for (int i = 0; i < g_n; i++) {
        Buf *b = &g_bufs[i];
        if (addr < b->cpu || addr >= b->cpu + b->size || !b->armed) continue;

        DWORD old;
        // Unprotect the whole buffer: we only need "was it touched", not per-page detail.
        // (Per-page granularity: unprotect just this page and keep the rest armed.)
        if (InterlockedExchange(&b->armed, 0))
            VirtualProtect(b->cpu, b->size, PAGE_READWRITE, &old);

        if (er->ExceptionInformation[0] == 0) {          // 0 = read, 1 = write
            InterlockedIncrement64(&b->reads);
            LONG64 f = g_frame;
            InterlockedCompareExchange64(&b->first_read_frame, f, -1);
        } else {
            InterlockedIncrement64(&b->writes);
        }
        b->last_rip = (LONG64)ep->ContextRecord->Rip;
        return EXCEPTION_CONTINUE_EXECUTION;
    }
    return EXCEPTION_CONTINUE_SEARCH;
}

void lcb_dump(const char *path) {
    FILE *f = fopen(path, "w");
    fprintf(f, "id,size,copybacks,cpu_reads,cpu_writes,first_read_frame,last_rip\n");
    for (int i = 0; i < g_n; i++) {
        Buf *b = &g_bufs[i];
        fprintf(f, "%d,%zu,%lld,%lld,%lld,%lld,0x%llx\n", i, b->size,
                b->copybacks, b->reads, b->writes, b->first_read_frame, b->last_rip);
    }
    fclose(f);
}

static void dump_at_exit(void) { lcb_dump("copyback_log.csv"); }
void lcb_init(void) { AddVectoredExceptionHandler(1, handler); atexit(dump_at_exit); }
// Call lcb_dump("copyback_log.csv") on shutdown, and also every ~60s while testing,
// since games often get killed rather than exiting cleanly.
