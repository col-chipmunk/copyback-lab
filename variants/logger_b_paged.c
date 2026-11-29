// logger_b_paged.c -- SKETCH, untested. Observation-only, page-granular.
//
// Like logger_a_whole.c, the runtime's eager copy-back still runs (data always
// correct). Difference: only the FAULTING page is unprotected, the rest stay armed,
// so one cycle yields a per-page picture of what the CPU actually reads.
// Adds a per-buffer histogram of the top reader instruction addresses (RIPs) --
// those are the addresses to open in Ghidra.
//
// Hooks: lcb_before_copyback(id) / lcb_after_copyback(id) around the runtime's copy,
//        lcb_frame() once per present.

#include <windows.h>
#include <stdio.h>
#include <stdint.h>
#include <stdlib.h>

#define PAGE 4096
#define MAX_BUFS 256
#define RIP_SLOTS 8

typedef struct { uint64_t rip; uint64_t hits; } RipSlot;

typedef struct {
    uint8_t *cpu; size_t size, npages;
    uint8_t *armed;                    // per page, 1 = still watching
    uint32_t *page_reads, *page_writes;
    volatile LONG64 copybacks, reads, writes;
    LONG64 first_read_frame;
    RipSlot rips[RIP_SLOTS];
    SRWLOCK lock;
} Buf;

static Buf g_bufs[MAX_BUFS];
static int g_n;
static volatile LONG64 g_frame;

void lcb_frame(void) { InterlockedIncrement64(&g_frame); }

// Sketch limit: cpu page-aligned and size a multiple of 4096 (the engine handles any size). Returns -1 if rejected.
int lcb_register(void *cpu, size_t size) {
    if (g_n >= MAX_BUFS) { fprintf(stderr, "logger_b: MAX_BUFS reached, buffer not logged\n"); return -1; }
    if (((uintptr_t)cpu | size) & (PAGE - 1) || !size) { fprintf(stderr, "logger_b: needs page-aligned cpu and size multiple of 4096\n"); return -1; }
    Buf *b = &g_bufs[g_n];
    b->cpu = cpu; b->size = size; b->npages = size / PAGE; b->first_read_frame = -1;
    b->armed = calloc(b->npages, 1);
    b->page_reads = calloc(b->npages, 4);
    b->page_writes = calloc(b->npages, 4);
    InitializeSRWLock(&b->lock);
    return g_n++;
}

void lcb_before_copyback(int id) {
    if (id < 0 || id >= g_n) return;
    Buf *b = &g_bufs[id]; DWORD old;
    AcquireSRWLockExclusive(&b->lock);
    if (!VirtualProtect(b->cpu, b->size, PAGE_READWRITE, &old))
        fprintf(stderr, "logger_b: VirtualProtect(READWRITE) failed (%lu)\n", GetLastError());
    for (size_t p = 0; p < b->npages; p++) b->armed[p] = 0;
    ReleaseSRWLockExclusive(&b->lock);
}

void lcb_after_copyback(int id) {
    if (id < 0 || id >= g_n) return;
    Buf *b = &g_bufs[id]; DWORD old;
    AcquireSRWLockExclusive(&b->lock);
    InterlockedIncrement64(&b->copybacks);
    if (VirtualProtect(b->cpu, b->size, PAGE_NOACCESS, &old))
        for (size_t p = 0; p < b->npages; p++) b->armed[p] = 1;
    else    // can't observe this buffer: say so instead of logging "never read" for something we could not watch
        fprintf(stderr, "logger_b: VirtualProtect(NOACCESS) failed (%lu); buffer %d is NOT being observed\n", GetLastError(), id);
    ReleaseSRWLockExclusive(&b->lock);
}

// A fault we did not cause: retry only if the page is accessible now (another thread handled it);
// otherwise it is the game's own fault. An unconditional retry loops forever.
static LONG retry_if_accessible(uint8_t *a) {
    MEMORY_BASIC_INFORMATION m;
    return (VirtualQuery(a, &m, sizeof m) && (m.Protect & (PAGE_READWRITE | PAGE_EXECUTE_READWRITE)))
           ? EXCEPTION_CONTINUE_EXECUTION : EXCEPTION_CONTINUE_SEARCH;
}

static void note_rip(Buf *b, uint64_t rip) {          // tiny top-N counter, lock held
    int empty = -1, min_i = 0;
    for (int i = 0; i < RIP_SLOTS; i++) {
        if (b->rips[i].rip == rip) { b->rips[i].hits++; return; }
        if (!b->rips[i].rip && empty < 0) empty = i;
        if (b->rips[i].hits < b->rips[min_i].hits) min_i = i;
    }
    int s = empty >= 0 ? empty : min_i;               // evict least-hit slot
    b->rips[s].rip = rip; b->rips[s].hits = 1;
}

static LONG CALLBACK handler(PEXCEPTION_POINTERS ep) {
    EXCEPTION_RECORD *er = ep->ExceptionRecord;
    if (er->ExceptionCode != EXCEPTION_ACCESS_VIOLATION) return EXCEPTION_CONTINUE_SEARCH;
    if (er->ExceptionInformation[0] > 1) return EXCEPTION_CONTINUE_SEARCH;   // execute (DEP) faults are never ours
    uint8_t *a = (uint8_t *)er->ExceptionInformation[1];
    for (int i = 0; i < g_n; i++) {
        Buf *b = &g_bufs[i];
        if (a < b->cpu || a >= b->cpu + b->size) continue;
        size_t p = (size_t)(a - b->cpu) / PAGE; DWORD old; int handled = 0;
        AcquireSRWLockExclusive(&b->lock);
        if (b->armed[p]) {
            handled = 1;
            if (!VirtualProtect(b->cpu + p*PAGE, PAGE, PAGE_READWRITE, &old))
                fprintf(stderr, "logger_b: VirtualProtect(READWRITE) failed (%lu)\n", GetLastError());
            b->armed[p] = 0;
            if (er->ExceptionInformation[0] == 0) {
                b->page_reads[p]++; InterlockedIncrement64(&b->reads);
                if (b->first_read_frame < 0) b->first_read_frame = g_frame;
                note_rip(b, (uint64_t)ep->ContextRecord->Rip);
            } else {
                b->page_writes[p]++; InterlockedIncrement64(&b->writes);
            }
        }
        ReleaseSRWLockExclusive(&b->lock);
        return handled ? EXCEPTION_CONTINUE_EXECUTION : retry_if_accessible(a);
    }
    return EXCEPTION_CONTINUE_SEARCH;
}

void lcb_dump(const char *path) {
    FILE *f = fopen(path, "w");
    if (!f) { fprintf(stderr, "logger_b: cannot write %s\n", path); return; }
    // read_faults / write_faults = pages that faulted at least once per copy-back cycle, NOT instruction counts:
    // a page read 500 times in one cycle counts once.
    fprintf(f, "# buffers\nid,size,copybacks,read_faults,write_faults,first_read_frame,pages_read,pages_written\n");
    for (int i = 0; i < g_n; i++) {
        Buf *b = &g_bufs[i]; size_t pr = 0, pw = 0;
        for (size_t p = 0; p < b->npages; p++) { pr += b->page_reads[p] != 0; pw += b->page_writes[p] != 0; }
        fprintf(f, "%d,%zu,%lld,%lld,%lld,%lld,%zu,%zu\n", i, b->size, b->copybacks,
                b->reads, b->writes, b->first_read_frame, pr, pw);
    }
    fprintf(f, "# reader_rips (open in Ghidra: image base + RVA)\nid,rip,hits\n");
    for (int i = 0; i < g_n; i++)
        for (int s = 0; s < RIP_SLOTS; s++)
            if (g_bufs[i].rips[s].rip)
                fprintf(f, "%d,0x%llx,%llu\n", i, g_bufs[i].rips[s].rip, g_bufs[i].rips[s].hits);
    fclose(f);
}

static void at_exit(void) { lcb_dump("copyback_log.csv"); }
void lcb_init(void) { AddVectoredExceptionHandler(1, handler); atexit(at_exit); }
