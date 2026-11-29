// copyback_engine.c -- comprehensive version (API in copyback_engine.h; synthetic-tested, never run in a real game).
// Combines: logger_b (page-granular observation + RIP histogram + periodic dump),
//           lazy_c (page-granular lazy copy-back, adaptive backoff, flush API),
//           plus a runtime mode switch, a per-buffer allowlist, and race-free copying
//           through an optional alias view.
//
// MODES (env LCB_MODE):
//   eager  (default) passthrough: copy every time, no protection, zero risk
//   log    copy eagerly (data always right) but arm pages to record who reads what
//   lazy   skip the copy; arm pages, copy a page only when the CPU touches it
//
// OTHER ENV:
//   LCB_ALLOW=<file>   in lazy mode, only buffers whose name appears (one per line)
//                      are lazy; the rest stay eager. Build this from a log run.
//   LCB_LOG=<path>     CSV output (default copyback_log.csv), rewritten every 30 s
//   LCB_ALLOW_UNSAFE_LAZY=1   allow lazy on buffers with no alias view (racy; see below)
//   LCB_HOTKEYS=1      live mode switching: Ctrl+Shift+F9 eager / F10 log / F11 lazy / F12 dump CSV
//   LCB_CONTROL=<file> live mode switching by writing eager|log|lazy|dump into this file
// The mode can also be changed from code at any time with lcb_set_mode() (see "live control").
//
// SINGLE HOOK: replace the runtime's copy-back with lcb_on_gpu_write(id). It performs
// the copy itself according to the mode. (If the runtime's copy is more than a plain
// memcpy, use lcb_before_copyback/lcb_after_copyback in log mode instead.)
//
// ALIAS VIEW (required for lazy mode): the game's buffer must be backed by a section so a
// second view can be mapped. Use lcb_alloc_aliased() to create such a buffer and pass the
// second view as `alias` to lcb_register. The handler then copies through the alias while
// the game's view is still NOACCESS, and only unprotects afterwards, so another thread can
// never read a half-copied page (stress test: 0 wrong reads in 6.9 M).
// A buffer registered WITHOUT an alias stays eager in lazy mode (with a stderr note) because
// the unprotect-then-copy fallback returns wrong data to concurrent readers (0.02-0.08% of
// reads in the stress test). Set LCB_ALLOW_UNSAFE_LAZY=1 to force it anyway, e.g. for
// single-threaded readers or measurements. Call lcb_init() BEFORE lcb_register().

#include <windows.h>
#ifdef _MSC_VER
#pragma comment(lib, "user32.lib")   // GetAsyncKeyState (hotkeys); with MinGW add -luser32
#endif
#include <stdio.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include "copyback_engine.h"

#define PAGE 4096
#define MAX_BUFS 256
#define RIP_SLOTS 8
#define HOT_NUM 1
#define HOT_DEN 4
#define BACKOFF_CYCLES 128
#define DUMP_INTERVAL_MS 30000

typedef struct { uint64_t rip, hits; } RipSlot;

typedef struct {
    char name[48];
    uint8_t *cpu;            // the game's view
    uint8_t *alias;          // optional second view of the same memory (writable)
    const uint8_t *gpu;      // where the GPU wrote
    size_t size, npages;
    uint8_t *pbase;          // first fully covered page: only whole pages inside the buffer are ever protected,
    size_t plen;             // so a partial first/last page (and its neighbours' bytes) stay accessible
    size_t head, tail;       // bytes before pbase / after pbase+plen: always copied eagerly
    int dead;                // unregistered (slot is recycled by the next lcb_register)
    int arm_failed;          // times VirtualProtect(NOACCESS) failed for this buffer
    int lazy_ok;             // lazy mode actually applies: allowlisted AND (alias view OR unsafe override)
    int forced_eager;        // allowlisted but has no alias view, so it stays eager (see LCB_ALLOW_UNSAFE_LAZY)
    int too_small;           // allowlisted but smaller than one whole page: nothing protectable, always eager
    uint8_t *armed;          // log: watching; lazy: copy owed
    uint32_t *page_reads, *page_writes;
    LONG faulted;            // pages faulted this cycle
    LONG eager_left;         // adaptive backoff
    int any_armed;           // any page currently PAGE_NOACCESS (lock held when touched)
    int armed_lazy;          // current arming owes a copy (lazy) vs. only observes (log). Decided when
                             // armed, NOT from g_mode, so a live mode switch can't strand stale pages.
    LONG64 cycles, reads, writes, first_read_frame;
    RipSlot rips[RIP_SLOTS];
    SRWLOCK lock;
} Buf;

static Buf g_bufs[MAX_BUFS];
static int g_n;
static volatile Mode g_mode = M_EAGER;   // changeable live: see lcb_set_mode()
static int g_ever_active;                // mode has been log/lazy at some point (gates CSV output)
// Serializes lcb_dump (hotkey, control file, 30 s timer, exit) so dumps can't clobber one shared .tmp file,
// and register/unregister against dumps so a recycled slot is never half-initialised while a dump reads it.
static SRWLOCK g_dump_lock = SRWLOCK_INIT;
static volatile LONG64 g_frame;
static int g_unsafe;                 // LCB_ALLOW_UNSAFE_LAZY=1: allow lazy without an alias view (racy)
static char g_log_path[MAX_PATH] = "copyback_log.csv";
static volatile LONG g_run = 1;

/* Call once per presented frame, from one thread. Besides numbering frames it records frame
 * time per mode, so a live A/B (toggle modes while playing) comes with its own numbers. A frame
 * that spans a mode switch is discarded. Results appear in the CSV header. */
static double g_ft_sum[3], g_ft_max[3]; static LONG64 g_ft_n[3];
void lcb_frame(void) {
    static LARGE_INTEGER last, freq; static int last_mode = -1;
    InterlockedIncrement64(&g_frame);
    LARGE_INTEGER t; QueryPerformanceCounter(&t);
    if (!freq.QuadPart) QueryPerformanceFrequency(&freq);
    int m = (int)g_mode;
    if (last.QuadPart && last_mode == m) {
        double dt = (double)(t.QuadPart - last.QuadPart) * 1000.0 / (double)freq.QuadPart;
        g_ft_sum[m] += dt; g_ft_n[m]++; if (dt > g_ft_max[m]) g_ft_max[m] = dt;
    }
    last = t; last_mode = m;
}

/* ---- allowlist ---------------------------------------------------------- */
static char *g_allow; static int g_allow_set;
static void load_allow(void) {
    const char *path = getenv("LCB_ALLOW");
    if (!path) return;
    FILE *f = fopen(path, "rb"); if (!f) return;
    fseek(f, 0, SEEK_END); long n = ftell(f); fseek(f, 0, SEEK_SET);
    g_allow = calloc(n + 2, 1); fread(g_allow, 1, n, f); fclose(f);
    g_allow_set = 1;
}
static int allowed(const char *name) {
    if (!g_allow_set) return 1;                       // no file: all buffers allowed
    char line[64]; const char *p = g_allow;
    while (*p) {
        size_t k = strcspn(p, "\r\n");
        if (k && k < sizeof line) { memcpy(line, p, k); line[k] = 0; if (!strcmp(line, name)) return 1; }
        p += k; while (*p == '\r' || *p == '\n') p++;
    }
    return 0;
}

/* ---- alias helper -------------------------------------------------------- */
/* Allocates `size` bytes (a multiple of 4096) backed by a pagefile section and maps it twice:
 * hand *game_view to the game as its buffer, pass *alias_view to lcb_register. The alias is
 * what makes lazy mode race-free. Returns 1 on success. Use this wherever the runtime creates
 * the game-visible buffer; plain VirtualAlloc memory cannot be aliased after the fact. */
int lcb_alloc_aliased(size_t size, void **game_view, void **alias_view) {
    unsigned long long s = (unsigned long long)size;
    HANDLE h = CreateFileMappingA(INVALID_HANDLE_VALUE, NULL, PAGE_READWRITE, (DWORD)(s >> 32), (DWORD)s, NULL);
    if (!h) return 0;
    *game_view  = MapViewOfFile(h, FILE_MAP_ALL_ACCESS, 0, 0, size);
    *alias_view = MapViewOfFile(h, FILE_MAP_ALL_ACCESS, 0, 0, size);
    CloseHandle(h);                       // the views keep the section alive
    return *game_view && *alias_view;
}

/* ---- registration ------------------------------------------------------- */
/* Returns the buffer id, or -1 if it is not managed (all MAX_BUFS slots live): the caller must then do its
 * own copy-back. Slots freed by lcb_unregister are recycled first, so a long-running game that creates and
 * destroys buffers never runs out. Register/unregister may be called from any thread; they are serialized
 * against each other and against lcb_dump, and the fault handler ignores a slot until it is fully set up. */
int lcb_register(const char *name, void *cpu, void *alias, const void *gpu, size_t size) {
    AcquireSRWLockExclusive(&g_dump_lock);
    int slot = -1;
    for (int i = 0; i < g_n; i++) if (g_bufs[i].dead) { slot = i; break; }
    if (slot < 0) {
        if (g_n >= MAX_BUFS) {
            fprintf(stderr, "copyback_engine: MAX_BUFS (%d) reached, %s is not managed\n", MAX_BUFS, name);
            ReleaseSRWLockExclusive(&g_dump_lock);
            return -1;
        }
        slot = g_n;
    }
    Buf *b = &g_bufs[slot];
    if (b->dead) { free(b->armed); free(b->page_reads); free(b->page_writes); }
    memset(b, 0, sizeof *b);                // plen == 0 while we fill it in: the handler skips this slot
    strncpy(b->name, name, sizeof b->name - 1);
    b->cpu = cpu; b->alias = alias; b->gpu = gpu;
    b->size = size; b->first_read_frame = -1;
    uintptr_t s = (uintptr_t)cpu, e = s + size;
    uintptr_t pb = (s + PAGE - 1) & ~(uintptr_t)(PAGE - 1), pe = e & ~(uintptr_t)(PAGE - 1);
    size_t plen = 0;
    if (pe > pb) { b->pbase = (uint8_t *)pb; plen = pe - pb; b->head = pb - s; b->tail = e - pe; }
    else { b->pbase = NULL; b->head = size; b->tail = 0; }      // too small to protect any whole page
    b->npages = plen / PAGE;
    int allow = allowed(b->name);
    b->too_small = allow && b->npages == 0;
    int wanted = allow && b->npages > 0;
    b->lazy_ok = wanted && (alias != NULL || g_unsafe);
    b->forced_eager = wanted && !b->lazy_ok;
    if (b->forced_eager && g_mode == M_LAZY)
        fprintf(stderr, "copyback_engine: %s has no alias view; staying eager (copy-through-alias is the only race-free lazy path)\n", b->name);
    b->armed = calloc(b->npages ? b->npages : 1, 1);
    b->page_reads = calloc(b->npages ? b->npages : 1, 4);
    b->page_writes = calloc(b->npages ? b->npages : 1, 4);
    InitializeSRWLock(&b->lock);
    MemoryBarrier();
    b->plen = plen;                         // publish last: from here the handler may act on this slot
    if (slot == g_n) g_n++;
    ReleaseSRWLockExclusive(&g_dump_lock);
    return slot;
}

/* ---- helpers (lock held) ------------------------------------------------ */
static size_t page_off(Buf *b, size_t p) { return (size_t)(b->pbase - b->cpu) + p * PAGE; }   // offset from cpu
static int copy_page(Buf *b, size_t p) {   // 1 on success
    size_t off = page_off(b, p);
    if (!b->alias) {                       // no second view: the page must be writable to copy into it,
        DWORD o;                           // otherwise memcpy faults inside the handler (and deadlocks
        if (!VirtualProtect(b->cpu + off, PAGE, PAGE_READWRITE, &o)) return 0;   // on the buffer lock)
    }
    memcpy((b->alias ? b->alias : b->cpu) + off, b->gpu + off, PAGE);
    return 1;
}
// Pays any owed copy for page p and makes it accessible. Returns 0 if it could not (the caller must NOT
// retry the faulting instruction then: that would loop forever, so let the fault surface instead).
static int release_page(Buf *b, size_t p) {
    DWORD o;
    if (b->armed_lazy && !copy_page(b, p)) return 0;
    if (!VirtualProtect(b->pbase + p*PAGE, PAGE, PAGE_READWRITE, &o)) {
        fprintf(stderr, "copyback_engine: %s: VirtualProtect(READWRITE) failed on page %zu (%lu)\n", b->name, p, GetLastError());
        return 0;
    }
    return 1;
}
static void copy_edges(Buf *b) {           // the parts of the buffer outside the protected whole pages
    uint8_t *dst = b->alias ? b->alias : b->cpu;
    if (b->head) memcpy(dst, b->gpu, b->head);
    if (b->tail) memcpy(dst + b->size - b->tail, b->gpu + b->size - b->tail, b->tail);
}
static void unprotect_all(Buf *b) {
    if (!b->any_armed) return;             // nothing armed: VirtualProtect would be pure overhead
    DWORD o;
    if (!VirtualProtect(b->pbase, b->plen, PAGE_READWRITE, &o))
        fprintf(stderr, "copyback_engine: %s: VirtualProtect(READWRITE) failed (%lu)\n", b->name, GetLastError());
    memset(b->armed, 0, b->npages); b->any_armed = 0; b->armed_lazy = 0;
}
// Returns 1 if the pages are now really NOACCESS. On failure (large pages, image-backed mapping, ...) nothing is
// marked armed, so the bookkeeping can never claim protection that does not exist; the caller must copy eagerly.
static int arm_all(Buf *b, int lazy) {
    if (!b->plen) return 0;                // nothing protectable (buffer smaller than a page)
    if (lazy) copy_edges(b);               // partial head/tail pages can't be protected: copy them now
    DWORD o;
    if (!VirtualProtect(b->pbase, b->plen, PAGE_NOACCESS, &o)) {
        if (!b->arm_failed++) fprintf(stderr, "copyback_engine: %s: VirtualProtect(NOACCESS) failed (%lu); staying eager for it\n", b->name, GetLastError());
        return 0;
    }
    memset(b->armed, 1, b->npages); b->any_armed = 1; b->armed_lazy = lazy;
    return 1;
}
static void copy_all(Buf *b) {
    memcpy((b->alias ? b->alias : b->cpu), b->gpu, b->size);
}

/* ---- the single hook ---------------------------------------------------- */
static int bad_id(int id) { return id < 0 || id >= g_n || g_bufs[id].dead; }

/* Stop managing a buffer (call BEFORE freeing/unmapping it). Unprotects it and removes it from the
 * handler's view, so a later genuine fault at that address is never mistaken for ours. */
void lcb_unregister(int id) {
    if (bad_id(id)) return;
    Buf *b = &g_bufs[id];
    AcquireSRWLockExclusive(&g_dump_lock);      // lock order everywhere: g_dump_lock, then a buffer's lock
    AcquireSRWLockExclusive(&b->lock);
    unprotect_all(b);
    b->dead = 1; b->pbase = NULL; b->plen = 0; b->npages = 0; b->size = 0;
    ReleaseSRWLockExclusive(&b->lock);
    ReleaseSRWLockExclusive(&g_dump_lock);
}

void lcb_on_gpu_write(int id) {       // call when GPU work for this buffer is COMPLETE (id -1 = not managed: no-op)
    if (bad_id(id)) return;
    Buf *b = &g_bufs[id];
    Mode mode = g_mode;               // read once: a live switch takes effect from the next cycle
    AcquireSRWLockExclusive(&b->lock);
    b->cycles++;

    if (mode == M_EAGER || (mode == M_LAZY && !b->lazy_ok)) {
        unprotect_all(b);             // no-op unless pages are still armed (e.g. just switched away)
        copy_all(b);                  // full copy also repays anything a lazy cycle still owed
    } else if (mode == M_LOG) {
        unprotect_all(b);
        copy_all(b);                  // correct data first...
        arm_all(b, 0);                // ...then watch for reads
    } else { /* M_LAZY */
        if (b->faulted * HOT_DEN >= (LONG)b->npages * HOT_NUM && b->eager_left == 0)
            b->eager_left = BACKOFF_CYCLES;               // too hot: copy eagerly a while
        b->faulted = 0;
        if (b->eager_left > 0) { b->eager_left--; unprotect_all(b); copy_all(b); }
        else if (!arm_all(b, 1)) copy_all(b);             // nothing copied; owed on touch. Can't arm -> copy now, never serve stale data
    }
    ReleaseSRWLockExclusive(&b->lock);
}

/* Log mode only, for runtimes whose copy-back isn't a plain memcpy. */
void lcb_before_copyback(int id) { if (bad_id(id)) return; Buf *b = &g_bufs[id]; AcquireSRWLockExclusive(&b->lock); unprotect_all(b); ReleaseSRWLockExclusive(&b->lock); }
void lcb_after_copyback(int id)  { if (bad_id(id)) return; Buf *b = &g_bufs[id]; AcquireSRWLockExclusive(&b->lock); b->cycles++; if (g_mode != M_EAGER) arm_all(b, 0); ReleaseSRWLockExclusive(&b->lock); }

/* Call before kernel/driver code reads [p, p+len) on the game's behalf. */
void lcb_flush_range(int id, const void *p, size_t len) {
    if (bad_id(id) || !len) return;
    Buf *b = &g_bufs[id];
    AcquireSRWLockExclusive(&b->lock);
    if (!b->plen) { ReleaseSRWLockExclusive(&b->lock); return; }
    ptrdiff_t s0 = (const uint8_t *)p - b->pbase, e0 = s0 + (ptrdiff_t)len - 1;   // relative to the protected region
    if (e0 < 0) { ReleaseSRWLockExclusive(&b->lock); return; }
    if (s0 < 0) s0 = 0;
    size_t first = (size_t)s0 / PAGE, last = (size_t)e0 / PAGE;
    for (size_t pg = first; pg <= last && pg < b->npages; pg++)
        if (b->armed[pg] && release_page(b, pg)) {   // copy via alias if present, then make accessible
            b->armed[pg] = 0; b->faulted++;
        }
    ReleaseSRWLockExclusive(&b->lock);
}

/* ---- fault handler ------------------------------------------------------ */
static void note_rip(Buf *b, uint64_t rip) {
    int empty = -1, mn = 0;
    for (int i = 0; i < RIP_SLOTS; i++) {
        if (b->rips[i].rip == rip) { b->rips[i].hits++; return; }
        if (!b->rips[i].rip && empty < 0) empty = i;
        if (b->rips[i].hits < b->rips[mn].hits) mn = i;
    }
    int s = empty >= 0 ? empty : mn; b->rips[s].rip = rip; b->rips[s].hits = 1;
}

static LONG CALLBACK handler(PEXCEPTION_POINTERS ep) {
    EXCEPTION_RECORD *er = ep->ExceptionRecord;
    if (er->ExceptionCode != EXCEPTION_ACCESS_VIOLATION) return EXCEPTION_CONTINUE_SEARCH;
    // ExceptionInformation[0]: 0 = read, 1 = write, 8 = execute (DEP). Only reads and writes can be ours. An execute
    // fault on a read/write page is never fixed by unprotecting it, and "retry, the page is accessible" would loop forever.
    if (er->ExceptionInformation[0] > 1) return EXCEPTION_CONTINUE_SEARCH;
    uint8_t *a = (uint8_t *)er->ExceptionInformation[1];
    for (int i = 0; i < g_n; i++) {
        Buf *b = &g_bufs[i];
        if (!b->plen || a < b->pbase || a >= b->pbase + b->plen) continue;   // only the protected whole pages are ours
        size_t p = (size_t)(a - b->pbase) / PAGE;

        AcquireSRWLockExclusive(&b->lock);
        if (b->armed[p]) {
            if (!release_page(b, p)) {                              // owed copy + unprotect, page-granular
                ReleaseSRWLockExclusive(&b->lock);
                return EXCEPTION_CONTINUE_SEARCH;                   // never retry a fault we could not clear
            }
            b->armed[p] = 0; b->faulted++;
            if (er->ExceptionInformation[0] == 0) {                 // read
                b->page_reads[p]++; b->reads++;
                if (b->first_read_frame < 0) b->first_read_frame = g_frame;
                note_rip(b, (uint64_t)ep->ContextRecord->Rip);
            } else { b->page_writes[p]++; b->writes++; }
            ReleaseSRWLockExclusive(&b->lock);
            return EXCEPTION_CONTINUE_EXECUTION;
        }
        // Not armed: either another thread already handled this page (access is now
        // allowed -> just retry) or it's a genuine fault (let others handle it).
        MEMORY_BASIC_INFORMATION mbi; int ok = VirtualQuery(a, &mbi, sizeof mbi) &&
            (mbi.Protect & (PAGE_READWRITE | PAGE_EXECUTE_READWRITE));
        ReleaseSRWLockExclusive(&b->lock);
        return ok ? EXCEPTION_CONTINUE_EXECUTION : EXCEPTION_CONTINUE_SEARCH;
    }
    return EXCEPTION_CONTINUE_SEARCH;
}

/* ---- reporting ---------------------------------------------------------- */
void lcb_dump(const char *path) {
    AcquireSRWLockExclusive(&g_dump_lock);     // one dump at a time, so they cannot share and clobber the .tmp file
    char tmp[MAX_PATH + 8]; snprintf(tmp, sizeof tmp, "%s.tmp", path);
    FILE *f = fopen(tmp, "w");
    if (!f) { fprintf(stderr, "copyback_engine: cannot write %s\n", tmp); ReleaseSRWLockExclusive(&g_dump_lock); return; }
    static const char *mn[] = { "eager", "log", "lazy" };
    Mode mode = g_mode;
    fprintf(f, "# mode=%s frame=%lld\n", mn[mode], (long long)g_frame);
    for (int m = 0; m < 3; m++)
        if (g_ft_n[m])
            fprintf(f, "# frametime %s: frames=%lld mean=%.3f ms max=%.3f ms\n", mn[m], g_ft_n[m], g_ft_sum[m] / (double)g_ft_n[m], g_ft_max[m]);
    // read_faults / write_faults = pages that faulted at least once per copy-back cycle, NOT instruction or access
    // counts: a page read 500 times in one cycle counts once. The verdict below compares read_faults to cycles.
    fprintf(f, "name,size,cycles,read_faults,write_faults,first_read_frame,pages_read,pages_written,verdict\n");
    static RipSlot rips[MAX_BUFS][RIP_SLOTS];  // snapshot, so the rip table is consistent with the rows above
    int n = g_n;
    for (int i = 0; i < n; i++) {
        Buf *b = &g_bufs[i];
        AcquireSRWLockExclusive(&b->lock);     // consistent snapshot of this buffer (the fault handler updates under this lock)
        if (b->dead) { ReleaseSRWLockExclusive(&b->lock); memset(rips[i], 0, sizeof rips[i]); continue; }
        size_t pr = 0, pw = 0;
        for (size_t p = 0; p < b->npages; p++) { pr += b->page_reads[p] != 0; pw += b->page_writes[p] != 0; }
        char name[sizeof b->name]; memcpy(name, b->name, sizeof name);
        size_t size = b->size; LONG64 cycles = b->cycles, reads = b->reads, writes = b->writes, first = b->first_read_frame;
        int forced = b->forced_eager, lazy_ok = b->lazy_ok, arm_failed = b->arm_failed, tiny = b->too_small;   // not "small": that is a macro in rpcndr.h
        memcpy(rips[i], b->rips, sizeof rips[i]);
        ReleaseSRWLockExclusive(&b->lock);
        const char *v = mode == M_LAZY ? (forced ? "eager(no_alias)" : lazy_ok ? "lazy" : tiny ? "eager(too_small)" : "eager(not_allowlisted)")
                      : mode != M_LOG ? "-" : arm_failed ? "unobservable(VirtualProtect_failed)" : reads == 0 ? "never_read(candidate)" :
                        reads > cycles / 2 ? "hot(keep_eager)" : "sparse(lazy_ok)";
        fprintf(f, "%s,%zu,%lld,%lld,%lld,%lld,%zu,%zu,%s\n", name, size, cycles, reads, writes, first, pr, pw, v);
    }
    fprintf(f, "# reader_rips: name,rip,hits (Ghidra address = image base + RVA)\n");
    for (int i = 0; i < n; i++)
        for (int s = 0; s < RIP_SLOTS; s++)
            if (rips[i][s].rip)
                fprintf(f, "%s,0x%llx,%llu\n", g_bufs[i].name, rips[i][s].rip, rips[i][s].hits);
    fclose(f);
    // Atomic-ish replace: never a torn CSV. If something holds the CSV open (a viewer, Excel), the rename fails
    // with a sharing violation; retry briefly, and if it is still locked keep the fresh report in <path>.tmp.
    BOOL moved = FALSE;
    for (int tries = 0; tries < 20 && !(moved = MoveFileExA(tmp, path, MOVEFILE_REPLACE_EXISTING)); tries++) Sleep(5);
    if (!moved)
        fprintf(stderr, "copyback_engine: %s is locked (%lu); the latest report is in %s\n", path, GetLastError(), tmp);
    ReleaseSRWLockExclusive(&g_dump_lock);
}

/* ---- live control -------------------------------------------------------- */
/* Switch modes while the game runs. Safe at any time: a buffer's current arming keeps its own
 * rules until its next cycle (armed_lazy), and the next lcb_on_gpu_write for it repays any owed
 * copy with a full copy before applying the new mode. Three ways to trigger it:
 *   - code:      lcb_set_mode(M_EAGER | M_LOG | M_LAZY)
 *   - hotkeys:   LCB_HOTKEYS=1, then Ctrl+Shift+F9 = eager, F10 = log, F11 = lazy, F12 = dump CSV now
 *   - file:      LCB_CONTROL=<path>; write "eager", "log", "lazy" or "dump" into it (applied when the
 *                file's modified time changes, and once at startup if it already exists)
 * Each change is announced on stderr. The CSV header reports frame time per mode (needs lcb_frame()). */
void lcb_set_mode(Mode m) {
    if (m == g_mode) return;
    static const char *mn[] = { "eager", "log", "lazy" };
    if (m != M_EAGER) g_ever_active = 1;
    g_mode = m;
    if (!getenv("LCB_QUIET"))
        fprintf(stderr, "copyback_engine: mode -> %s (frame %lld)\n", mn[m], (long long)g_frame);
}
Mode lcb_get_mode(void) { return g_mode; }

static int first_word_is(const char *s, const char *word) {   // whole-word, case-insensitive
    while (*s == ' ' || *s == '\t' || *s == '\r' || *s == '\n') s++;
    size_t n = strlen(word);
    if (_strnicmp(s, word, n)) return 0;
    char c = s[n];
    return c == 0 || c == ' ' || c == '\t' || c == '\r' || c == '\n';
}

// Exact match on the first word (case-insensitive): "eagerly" or "logging" must NOT switch modes.
static int parse_mode(const char *s, Mode *out) {
    while (*s == ' ' || *s == '\t' || *s == '\r' || *s == '\n') s++;
    char w[16]; size_t n = 0;
    while (n < sizeof w - 1 && ((*s >= 'a' && *s <= 'z') || (*s >= 'A' && *s <= 'Z'))) w[n++] = *s++;
    w[n] = 0;
    if (*s && *s != ' ' && *s != '\t' && *s != '\r' && *s != '\n') return 0;   // word continues (too long / has digits etc.)
    if (!_stricmp(w, "eager")) { *out = M_EAGER; return 1; }
    if (!_stricmp(w, "log"))   { *out = M_LOG;   return 1; }
    if (!_stricmp(w, "lazy"))  { *out = M_LAZY;  return 1; }
    return 0;
}

static DWORD WINAPI control(LPVOID x) {
    (void)x;
    const char *hk = getenv("LCB_HOTKEYS"), *cf = getenv("LCB_CONTROL");
    int hotkeys = hk && hk[0] == '1';
    static const int keys[4] = { VK_F9, VK_F10, VK_F11, VK_F12 };
    int prev[4] = { 0, 0, 0, 0 };
    // Control-file state. A command is acted on only once the file has looked identical (modified time AND
    // content) on two consecutive polls, so a half-written file (truncated, not yet filled, same mtime tick)
    // is never mistaken for a finished command. It is re-acted on whenever time or content changes.
    FILETIME seen_t = { 0, 0 }, acted_t = { 0, 0 }; char seen_buf[32] = { 0 }, acted_buf[32] = { 0 };
    while (g_run) {
        if (hotkeys && (GetAsyncKeyState(VK_CONTROL) & 0x8000) && (GetAsyncKeyState(VK_SHIFT) & 0x8000)) {
            for (int k = 0; k < 4; k++) {
                int down = (GetAsyncKeyState(keys[k]) & 0x8000) != 0;
                if (down && !prev[k]) { if (k < 3) lcb_set_mode((Mode)k); else lcb_dump(g_log_path); }   // edge-triggered
                prev[k] = down;
            }
        } else memset(prev, 0, sizeof prev);
        if (cf) {
            WIN32_FILE_ATTRIBUTE_DATA d;
            if (GetFileAttributesExA(cf, GetFileExInfoStandard, &d)) {
                char buf[32] = { 0 }; FILE *f = fopen(cf, "r");
                if (f) { fgets(buf, sizeof buf, f); fclose(f); }
                int settled = CompareFileTime(&d.ftLastWriteTime, &seen_t) == 0 && !strcmp(buf, seen_buf);
                int fresh = CompareFileTime(&d.ftLastWriteTime, &acted_t) != 0 || strcmp(buf, acted_buf);
                if (settled && fresh) {
                    acted_t = d.ftLastWriteTime; strcpy(acted_buf, buf);
                    Mode m;
                    if (parse_mode(buf, &m)) lcb_set_mode(m);
                    else if (first_word_is(buf, "dump")) lcb_dump(g_log_path);
                }
                seen_t = d.ftLastWriteTime; strcpy(seen_buf, buf);
            }
        }
        Sleep(100);
    }
    return 0;
}

static DWORD WINAPI dumper(LPVOID x) { (void)x; while (g_run) { Sleep(DUMP_INTERVAL_MS); if (g_ever_active) lcb_dump(g_log_path); } return 0; }
static void at_exit(void) { g_run = 0; if (g_ever_active) lcb_dump(g_log_path); }

void lcb_init(void) {
    const char *m = getenv("LCB_MODE");
    Mode initial; if (m && parse_mode(m, &initial)) g_mode = initial;
    if (g_mode != M_EAGER) g_ever_active = 1;
    const char *l = getenv("LCB_LOG"); if (l) strncpy(g_log_path, l, MAX_PATH - 1);
    const char *u = getenv("LCB_ALLOW_UNSAFE_LAZY"); g_unsafe = u && u[0] == '1';
    load_allow();
    // Always installed now: the mode can change live. Costs nothing while no page is armed
    // (the handler only acts on addresses inside registered buffers).
    AddVectoredExceptionHandler(1, handler);
    CreateThread(NULL, 0, dumper, NULL, 0, NULL);
    CreateThread(NULL, 0, control, NULL, 0, NULL);
    atexit(at_exit);
}

/* Suggested rollout:
 *   1. LCB_MODE=log   across varied play (menus, loading, every area). Read the CSV:
 *        never_read      -> candidates;  sparse -> lazy_ok;  hot -> leave eager.
 *      Open each reader RIP in Ghidra to confirm what the game is doing with it.
 *   2. Put candidate + sparse names in an allow file.
 *   3. LCB_MODE=lazy LCB_ALLOW=allow.txt; compare frame time and look for visual bugs,
 *      I/O errors, and crashes. Any new fault in the log under lazy = a read you missed.
 *   4. Anything that misbehaves: remove its name from the allow file. No rebuild.
 */
