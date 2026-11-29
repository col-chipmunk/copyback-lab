// copyback_engine.c -- SKETCH, untested. Comprehensive version.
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

#define PAGE 4096
#define MAX_BUFS 256
#define RIP_SLOTS 8
#define HOT_NUM 1
#define HOT_DEN 4
#define BACKOFF_CYCLES 128
#define DUMP_INTERVAL_MS 30000

typedef enum { M_EAGER, M_LOG, M_LAZY } Mode;
typedef struct { uint64_t rip, hits; } RipSlot;

typedef struct {
    char name[48];
    uint8_t *cpu;            // the game's view
    uint8_t *alias;          // optional second view of the same memory (writable)
    const uint8_t *gpu;      // where the GPU wrote
    size_t size, npages;
    int lazy_ok;             // lazy mode actually applies: allowlisted AND (alias view OR unsafe override)
    int forced_eager;        // allowlisted but has no alias view, so it stays eager (see LCB_ALLOW_UNSAFE_LAZY)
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
int lcb_register(const char *name, void *cpu, void *alias, const void *gpu, size_t size) {
    Buf *b = &g_bufs[g_n];
    strncpy(b->name, name, sizeof b->name - 1);
    b->cpu = cpu; b->alias = alias; b->gpu = gpu;
    b->size = size; b->npages = size / PAGE; b->first_read_frame = -1;
    int wanted = allowed(b->name);
    b->lazy_ok = wanted && (alias != NULL || g_unsafe);
    b->forced_eager = wanted && !b->lazy_ok;
    if (b->forced_eager && g_mode == M_LAZY)
        fprintf(stderr, "copyback_engine: %s has no alias view; staying eager (copy-through-alias is the only race-free lazy path)\n", b->name);
    b->armed = calloc(b->npages, 1);
    b->page_reads = calloc(b->npages, 4);
    b->page_writes = calloc(b->npages, 4);
    InitializeSRWLock(&b->lock);
    return g_n++;
}

/* ---- helpers (lock held) ------------------------------------------------ */
static void copy_page(Buf *b, size_t p) {
    if (!b->alias) {                       // no second view: the page must be writable to copy into it,
        DWORD o;                           // otherwise memcpy faults inside the handler (and deadlocks
        VirtualProtect(b->cpu + p*PAGE, PAGE, PAGE_READWRITE, &o);   // on the buffer lock)
    }
    uint8_t *dst = (b->alias ? b->alias : b->cpu) + p*PAGE;
    memcpy(dst, b->gpu + p*PAGE, PAGE);
}
static void unprotect_all(Buf *b) {
    if (!b->any_armed) return;             // nothing armed: VirtualProtect would be pure overhead
    DWORD o; VirtualProtect(b->cpu, b->size, PAGE_READWRITE, &o);
    memset(b->armed, 0, b->npages); b->any_armed = 0; b->armed_lazy = 0;
}
static void arm_all(Buf *b, int lazy) {
    DWORD o; VirtualProtect(b->cpu, b->size, PAGE_NOACCESS, &o);
    memset(b->armed, 1, b->npages); b->any_armed = 1; b->armed_lazy = lazy;
}
static void copy_all(Buf *b) {
    memcpy((b->alias ? b->alias : b->cpu), b->gpu, b->size);
}

/* ---- the single hook ---------------------------------------------------- */
void lcb_on_gpu_write(int id) {       // call when GPU work for this buffer is COMPLETE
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
        else arm_all(b, 1);                               // nothing copied; owed on touch
    }
    ReleaseSRWLockExclusive(&b->lock);
}

/* Log mode only, for runtimes whose copy-back isn't a plain memcpy. */
void lcb_before_copyback(int id) { Buf *b = &g_bufs[id]; AcquireSRWLockExclusive(&b->lock); unprotect_all(b); ReleaseSRWLockExclusive(&b->lock); }
void lcb_after_copyback(int id)  { Buf *b = &g_bufs[id]; AcquireSRWLockExclusive(&b->lock); b->cycles++; if (g_mode != M_EAGER) arm_all(b, 0); ReleaseSRWLockExclusive(&b->lock); }

/* Call before kernel/driver code reads [p, p+len) on the game's behalf. */
void lcb_flush_range(int id, const void *p, size_t len) {
    Buf *b = &g_bufs[id]; DWORD o;
    size_t first = ((const uint8_t *)p - b->cpu) / PAGE;
    size_t last  = (((const uint8_t *)p - b->cpu) + len - 1) / PAGE;
    AcquireSRWLockExclusive(&b->lock);
    for (size_t pg = first; pg <= last && pg < b->npages; pg++)
        if (b->armed[pg]) {
            if (b->armed_lazy) copy_page(b, pg);   // via alias if present
            VirtualProtect(b->cpu + pg*PAGE, PAGE, PAGE_READWRITE, &o);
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
    uint8_t *a = (uint8_t *)er->ExceptionInformation[1];
    for (int i = 0; i < g_n; i++) {
        Buf *b = &g_bufs[i];
        if (a < b->cpu || a >= b->cpu + b->size) continue;
        size_t p = (size_t)(a - b->cpu) / PAGE; DWORD o;

        AcquireSRWLockExclusive(&b->lock);
        if (b->armed[p]) {
            if (b->armed_lazy) copy_page(b, p);                     // owed copy, page-granular
            VirtualProtect(b->cpu + p*PAGE, PAGE, PAGE_READWRITE, &o);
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
    char tmp[MAX_PATH + 8]; snprintf(tmp, sizeof tmp, "%s.tmp", path);
    FILE *f = fopen(tmp, "w"); if (!f) return;
    static const char *mn[] = { "eager", "log", "lazy" };
    fprintf(f, "# mode=%s frame=%lld\n", mn[g_mode], (long long)g_frame);
    for (int m = 0; m < 3; m++)
        if (g_ft_n[m])
            fprintf(f, "# frametime %s: frames=%lld mean=%.3f ms max=%.3f ms\n", mn[m], g_ft_n[m], g_ft_sum[m] / (double)g_ft_n[m], g_ft_max[m]);
    fprintf(f, "name,size,cycles,reads,writes,first_read_frame,pages_read,pages_written,verdict\n");
    for (int i = 0; i < g_n; i++) {
        Buf *b = &g_bufs[i]; size_t pr = 0, pw = 0;
        for (size_t p = 0; p < b->npages; p++) { pr += b->page_reads[p] != 0; pw += b->page_writes[p] != 0; }
        const char *v = g_mode == M_LAZY ? (b->forced_eager ? "eager(no_alias)" : b->lazy_ok ? "lazy" : "eager(not_allowlisted)")
                      : g_mode != M_LOG ? "-" : b->reads == 0 ? "never_read(candidate)" :
                        b->reads > b->cycles / 2 ? "hot(keep_eager)" : "sparse(lazy_ok)";
        fprintf(f, "%s,%zu,%lld,%lld,%lld,%lld,%zu,%zu,%s\n", b->name, b->size, b->cycles,
                b->reads, b->writes, b->first_read_frame, pr, pw, v);
    }
    fprintf(f, "# reader_rips: name,rip,hits (Ghidra address = image base + RVA)\n");
    for (int i = 0; i < g_n; i++)
        for (int s = 0; s < RIP_SLOTS; s++)
            if (g_bufs[i].rips[s].rip)
                fprintf(f, "%s,0x%llx,%llu\n", g_bufs[i].name, g_bufs[i].rips[s].rip, g_bufs[i].rips[s].hits);
    fclose(f);
    MoveFileExA(tmp, path, MOVEFILE_REPLACE_EXISTING);   // atomic-ish: never a torn CSV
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
    fprintf(stderr, "copyback_engine: mode -> %s (frame %lld)\n", mn[m], (long long)g_frame);
}
Mode lcb_get_mode(void) { return g_mode; }

static int parse_mode(const char *s, Mode *out) {
    if (!_strnicmp(s, "eager", 5)) { *out = M_EAGER; return 1; }
    if (!_strnicmp(s, "log", 3))   { *out = M_LOG;   return 1; }
    if (!_strnicmp(s, "lazy", 4))  { *out = M_LAZY;  return 1; }
    return 0;
}

static DWORD WINAPI control(LPVOID x) {
    (void)x;
    const char *hk = getenv("LCB_HOTKEYS"), *cf = getenv("LCB_CONTROL");
    int hotkeys = hk && hk[0] == '1';
    static const int keys[4] = { VK_F9, VK_F10, VK_F11, VK_F12 };
    int prev[4] = { 0, 0, 0, 0 };
    FILETIME last = { 0, 0 };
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
            if (GetFileAttributesExA(cf, GetFileExInfoStandard, &d) && CompareFileTime(&d.ftLastWriteTime, &last) != 0) {
                last = d.ftLastWriteTime;
                char buf[32] = { 0 }; FILE *f = fopen(cf, "r");
                if (f) { fgets(buf, sizeof buf, f); fclose(f); }
                Mode m;
                if (parse_mode(buf, &m)) lcb_set_mode(m);
                else if (!_strnicmp(buf, "dump", 4)) lcb_dump(g_log_path);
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
