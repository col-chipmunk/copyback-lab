// harness_edge.c -- edge cases the other harnesses don't touch. Engine only.
// Starts in lazy mode with an allowlist (everything except "e8_excluded"); some tests switch to log mode.
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdarg.h>

#define PG 4096
static int g_fail;

static void report(const char *name, int ok, const char *fmt, ...) {
    char d[256]; va_list ap; va_start(ap, fmt); vsnprintf(d, sizeof d, fmt, ap); va_end(ap);
    printf("[%s] %s | %s\n", ok ? "PASS" : "FAIL", name, d);
    if (!ok) g_fail++;
}
static void info(const char *name, const char *fmt, ...) {
    char d[256]; va_list ap; va_start(ap, fmt); vsnprintf(d, sizeof d, fmt, ap); va_end(ap);
    printf("[INFO] %s | %s\n", name, d);
}

typedef struct { uint8_t *cpu, *alias, *gpu; size_t size; int id; } EB;

static EB eb(const char *name, size_t size) {
    EB b; memset(&b, 0, sizeof b);
    size_t alloc = (size + PG - 1) & ~(size_t)(PG - 1);
    lcb_alloc_aliased(alloc, (void **)&b.cpu, (void **)&b.alias);
    b.gpu = VirtualAlloc(NULL, alloc, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
    memset(b.cpu, 0xEE, size);                       // stale marker
    b.size = size;
    b.id = lcb_register(name, b.cpu, b.alias, b.gpu, size);
    return b;
}
static uint8_t ev(uint8_t base, size_t off) { return (uint8_t)(base + off / PG); }   // every page has its own value
static void fillpages(EB *b, uint8_t base) { for (size_t o = 0; o < b->size; o++) b->gpu[o] = ev(base, o); }
static uint8_t rd(EB *b, size_t off) { return *(volatile uint8_t *)(b->cpu + off); }
static int armed(EB *b) {
    int n = 0; for (size_t p = 0; p < b->size / PG; p++) { MEMORY_BASIC_INFORMATION m; VirtualQuery(b->cpu + p * PG, &m, sizeof m); n += m.Protect == PAGE_NOACCESS; }
    return n;
}
static int full_match(EB *b) {                      // reading every byte through the game's view faults pages in
    for (size_t o = 0; o < b->size; o++) if (rd(b, o) != b->gpu[o]) return 0;
    return 1;
}

static int csv_row(const char *path, const char *name, long long *cycles, long long *reads, char *verdict, size_t vn) {
    FILE *f = fopen(path, "r"); char line[512]; int found = 0; size_t nl = strlen(name);
    while (f && fgets(line, sizeof line, f)) {
        if (!strncmp(line, name, nl) && line[nl] == ',') {
            char *tok[10]; int n = 0;
            for (char *t = strtok(line, ",\r\n"); t && n < 10; t = strtok(NULL, ",\r\n")) tok[n++] = t;
            if (n >= 9) { *cycles = atoll(tok[2]); *reads = atoll(tok[3]); strncpy(verdict, tok[8], vn - 1); verdict[vn - 1] = 0; found = 1; }
            break;
        }
    }
    if (f) fclose(f);
    return found;
}

static volatile LONG g_dump_stop, g_torn, g_reads_ok;
static DWORD WINAPI dumper_thr(LPVOID a) { (void)a; for (int i = 0; i < 150; i++) lcb_dump("edge_dump.csv"); return 0; }
static DWORD WINAPI churn_thr(LPVOID a) {       // keeps registering/unregistering while dumps run
    (void)a;
    for (int i = 0; i < 300; i++) {
        uint8_t *c = VirtualAlloc(NULL, 2 * PG, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE), *g = VirtualAlloc(NULL, 2 * PG, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
        int id = lcb_register("churn2", c, NULL, g, 2 * PG); lcb_unregister(id);
        VirtualFree(c, 0, MEM_RELEASE); VirtualFree(g, 0, MEM_RELEASE);
    }
    return 0;
}
static DWORD WINAPI filereader(LPVOID a) {      // a complete file always starts with the "# mode=" header line
    (void)a;
    while (!g_dump_stop) {
        FILE *f = fopen("edge_dump.csv", "r");
        if (f) { char buf[512]; size_t n = fread(buf, 1, sizeof buf - 1, f); buf[n] = 0; fclose(f);
                 if (n > 0) { InterlockedIncrement(&g_reads_ok); if (strncmp(buf, "# mode=", 7)) InterlockedIncrement(&g_torn); } }
    }
    return 0;
}

static HANDLE mkfile(const char *path) { return CreateFileA(path, GENERIC_READ | GENERIC_WRITE, 0, NULL, CREATE_ALWAYS, 0, NULL); }

int main(void) {
    setvbuf(stdout, NULL, _IONBF, 0);               // a crash must not eat the output
    // allowlist: everything except e8_excluded
    { FILE *f = fopen("edge_allow.txt", "w");
      fputs("e1\ne2\ne3\ne4\ne7\ne8_allowed\ne10\ne11\ne14\nv_never\nv_hot\nv_sparse\nhooks_buf\ne15\ne17_small\ne18\n", f); fclose(f); }
    _putenv("LCB_MODE=lazy"); _putenv("LCB_ALLOW=edge_allow.txt"); _putenv("LCB_LOG=edge_log.csv");
    lcb_init();
    printf("=== engine edge cases ===\n");

    // E1: kernel-side access to an armed buffer
    { EB b = eb("e1", 8 * PG); fillpages(&b, 10);
      uint8_t *priv = VirtualAlloc(NULL, 8 * PG, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE); memset(priv, 0x42, 8 * PG);
      HANDLE h = mkfile("edge_in.bin"); DWORD n; WriteFile(h, priv, 8 * PG, &n, NULL);
      lcb_on_gpu_write(b.id); SetFilePointer(h, 0, NULL, FILE_BEGIN);
      BOOL r = ReadFile(h, b.cpu, 8 * PG, &n, NULL); DWORD err = GetLastError();
      info("E1a ReadFile into armed lazy buffer, no flush", "ok=%d err=%lu (documented limitation: kernel probes don't reach the fault handler)", r, r ? 0 : err);
      lcb_on_gpu_write(b.id); lcb_flush_range(b.id, b.cpu, 8 * PG); SetFilePointer(h, 0, NULL, FILE_BEGIN);
      r = ReadFile(h, b.cpu, 8 * PG, &n, NULL);
      report("E1b ReadFile after lcb_flush_range", r && n == 8 * PG && rd(&b, 0) == 0x42 && rd(&b, 8 * PG - 1) == 0x42, "ok=%d bytes=%lu first=0x%02x", r, n, rd(&b, 0));
      CloseHandle(h);

      fillpages(&b, 20); lcb_on_gpu_write(b.id);
      HANDLE w = mkfile("edge_out1.bin"); r = WriteFile(w, b.cpu, 8 * PG, &n, NULL); err = GetLastError(); CloseHandle(w);
      { uint8_t *chk = VirtualAlloc(NULL, 8 * PG, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE); DWORD m1 = 0;
        HANDLE rf = CreateFileA("edge_out1.bin", GENERIC_READ, 0, NULL, OPEN_EXISTING, 0, NULL);
        if (rf != INVALID_HANDLE_VALUE) { ReadFile(rf, chk, 8 * PG, &m1, NULL); CloseHandle(rf); }
        int fresh = r && m1 == 8 * PG && !memcmp(chk, b.gpu, 8 * PG), stale = r && m1 == 8 * PG && !fresh;
        info("E1c WriteFile from armed lazy buffer, no flush", "ok=%d err=%lu file=%s", r, r ? 0 : err, !r ? "n/a (call failed, safe)" : fresh ? "FRESH GPU data" : stale ? "STALE/WRONG DATA (unsafe!)" : "short");
        if (stale) report("E1c WriteFile without flush must not silently write stale data", 0, "wrote stale bytes"); }
      lcb_on_gpu_write(b.id); lcb_flush_range(b.id, b.cpu, 8 * PG);
      w = mkfile("edge_out2.bin"); r = WriteFile(w, b.cpu, 8 * PG, &n, NULL);
      SetFilePointer(w, 0, NULL, FILE_BEGIN); uint8_t *back = VirtualAlloc(NULL, 8 * PG, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
      DWORD m = 0; ReadFile(w, back, 8 * PG, &m, NULL); CloseHandle(w);
      report("E1d WriteFile after lcb_flush_range writes fresh GPU data", r && m == 8 * PG && !memcmp(back, b.gpu, 8 * PG), "ok=%d read-back=%lu", r, m);
    }

    // E2: write-first fault, then GPU rewrites a page the game dirtied
    { EB b = eb("e2", 4 * PG); fillpages(&b, 10); lcb_on_gpu_write(b.id);
      *(volatile uint8_t *)(b.cpu + PG + 100) = 0x99;
      int ok = rd(&b, PG) == ev(10, PG) && rd(&b, PG + 101) == ev(10, PG + 101) && rd(&b, 2 * PG - 1) == ev(10, 2 * PG - 1) && rd(&b, PG + 100) == 0x99;
      report("E2a game write to armed page: copy happens first, neighbours stay correct", ok, "page bytes ok=%d", ok);
      fillpages(&b, 60); lcb_on_gpu_write(b.id);
      report("E2b GPU rewrite overwrites the game's dirty byte (same as eager)", rd(&b, PG + 100) == ev(60, PG + 100), "got 0x%02x want 0x%02x", rd(&b, PG + 100), ev(60, PG + 100)); }

    // E3: size that is not a page multiple (tail bytes)
    { EB b = eb("e3", 3 * PG + 100); fillpages(&b, 30); lcb_on_gpu_write(b.id);
      uint8_t tail = rd(&b, b.size - 1);
      report("E3a non-page-multiple size: tail byte is fresh", tail == ev(30, b.size - 1), "tail=0x%02x want 0x%02x (0xEE = stale)", tail, ev(30, b.size - 1));
      report("E3b every byte matches the GPU data", full_match(&b), "full compare"); }

    // E4: buffer that does not start on a page boundary: neighbours must not be poisoned
    { uint8_t *base, *abase; lcb_alloc_aliased(4 * PG, (void **)&base, (void **)&abase);
      uint8_t *gpu = VirtualAlloc(NULL, 4 * PG, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
      memset(base, 0x5A, 4 * PG); memset(gpu, 0x11, 4 * PG);
      EB b; b.cpu = base + 512; b.alias = abase + 512; b.gpu = gpu + 512; b.size = 2 * PG;
      b.id = lcb_register("e4", b.cpu, b.alias, b.gpu, b.size);
      lcb_on_gpu_write(b.id);
      int crashed_head = 0, crashed_tail = 0; volatile uint8_t sink;
      __try { sink = base[10]; } __except (EXCEPTION_EXECUTE_HANDLER) { crashed_head = 1; }
      __try { sink = base[512 + 2 * PG + 10]; } __except (EXCEPTION_EXECUTE_HANDLER) { crashed_tail = 1; }
      (void)sink;
      report("E4a unaligned buffer: bytes before it stay readable", !crashed_head, "neighbour read %s", crashed_head ? "FAULTED (poisoned)" : "ok");
      report("E4b unaligned buffer: bytes after it stay readable", !crashed_tail, "neighbour read %s", crashed_tail ? "FAULTED (poisoned)" : "ok");
      int ok = 1; for (size_t o = 0; o < b.size; o++) if (*(volatile uint8_t *)(b.cpu + o) != 0x11) { ok = 0; break; }
      report("E4c unaligned buffer: contents correct", ok, "full compare"); }

    // E6: unrelated exceptions pass through the handler untouched
    { int c1 = 0, c2 = 0, c3 = 0;
      __try { *(volatile int *)0 = 1; } __except (EXCEPTION_EXECUTE_HANDLER) { c1 = 1; }
      __try { RaiseException(0xE0000001, 0, 0, NULL); } __except (EXCEPTION_EXECUTE_HANDLER) { c2 = 1; }
      uint8_t *na = VirtualAlloc(NULL, PG, MEM_COMMIT | MEM_RESERVE, PAGE_NOACCESS);
      __try { (void)*(volatile uint8_t *)na; } __except (EXCEPTION_EXECUTE_HANDLER) { c3 = 1; }
      report("E6 null deref / custom exception / foreign NOACCESS page still reach the game's own handler", c1 && c2 && c3, "null=%d custom=%d foreign=%d", c1, c2, c3); }

    // E7: reads that straddle pages
    { EB b = eb("e7", 8 * PG); fillpages(&b, 40); lcb_on_gpu_write(b.id);
      uint64_t v = *(volatile uint64_t *)(b.cpu + 3 * PG - 4);
      uint64_t want = ((uint64_t)ev(40, 3 * PG) * 0x01010101ull << 32) | ((uint64_t)ev(40, 3 * PG - 4) * 0x01010101ull);
      report("E7a unaligned 8-byte read across a page boundary", v == want, "got %016llx want %016llx", (unsigned long long)v, (unsigned long long)want);
      lcb_on_gpu_write(b.id);
      uint8_t *priv = VirtualAlloc(NULL, 8 * PG, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
      memcpy(priv, b.cpu, 8 * PG);
      report("E7b memcpy of all 8 armed pages out of the game's view", !memcmp(priv, b.gpu, 8 * PG), "memcmp"); }

    // E8: allowlist honoured in lazy mode
    { EB a = eb("e8_allowed", 8 * PG), x = eb("e8_excluded", 8 * PG); fillpages(&a, 50); fillpages(&x, 50);
      lcb_on_gpu_write(a.id); lcb_on_gpu_write(x.id);
      int aa = armed(&a), ax = armed(&x);
      report("E8 allowlisted buffer is lazy, excluded buffer stays eager", aa == 8 && ax == 0 && full_match(&x) && full_match(&a), "armed allowed=%d excluded=%d (want 8 / 0)", aa, ax); }

    // E9: log-mode CSV verdicts
    lcb_set_mode(M_LOG);
    { EB n = eb("v_never", 8 * PG), h = eb("v_hot", 8 * PG), s = eb("v_sparse", 8 * PG);
      for (int it = 0; it < 200; it++) {
          fillpages(&n, (uint8_t)(it % 100 + 1)); fillpages(&h, (uint8_t)(it % 100 + 1)); fillpages(&s, (uint8_t)(it % 100 + 1));
          lcb_on_gpu_write(n.id); lcb_on_gpu_write(h.id); lcb_on_gpu_write(s.id); lcb_frame();
          (void)rd(&h, PG); if (it % 10 == 0) (void)rd(&s, 2 * PG);
      }
      lcb_dump("edge_log.csv");
      long long cy, rd_; char v[64];
      int f1 = csv_row("edge_log.csv", "v_never", &cy, &rd_, v, sizeof v);
      report("E9a never-read buffer is flagged as a candidate", f1 && !strcmp(v, "never_read(candidate)"), "verdict=%s reads=%lld", v, rd_);
      int f2 = csv_row("edge_log.csv", "v_hot", &cy, &rd_, v, sizeof v);
      report("E9b read-every-cycle buffer is flagged hot", f2 && !strcmp(v, "hot(keep_eager)"), "verdict=%s reads=%lld cycles=%lld", v, rd_, cy);
      int f3 = csv_row("edge_log.csv", "v_sparse", &cy, &rd_, v, sizeof v);
      report("E9c read-1-in-10 buffer is flagged sparse", f3 && !strcmp(v, "sparse(lazy_ok)"), "verdict=%s reads=%lld cycles=%lld", v, rd_, cy); }

    // E10: log mode with the runtime doing its own copy between before/after hooks
    { EB b = eb("hooks_buf", 8 * PG); fillpages(&b, 5);
      for (int it = 0; it < 100; it++) { lcb_before_copyback(b.id); memcpy(b.cpu, b.gpu, b.size); lcb_after_copyback(b.id); (void)rd(&b, 2 * PG); }
      lcb_dump("edge_log.csv"); long long cy, rd_; char v[64];
      int f = csv_row("edge_log.csv", "hooks_buf", &cy, &rd_, v, sizeof v);
      report("E10 before/after-copyback hooks: no self-fault, reads counted", f && cy == 100 && rd_ == 100 && rd(&b, 2 * PG) == ev(5, 2 * PG), "cycles=%lld reads=%lld", cy, rd_); }
    lcb_set_mode(M_LAZY);

#ifdef HAVE_UNREGISTER
    // E11: freed buffer must not leave a stale registration that swallows foreign faults
    { EB b = eb("e11", 8 * PG); fillpages(&b, 70); lcb_on_gpu_write(b.id);
      uint8_t *old = b.cpu; lcb_unregister(b.id);
      UnmapViewOfFile(b.cpu); UnmapViewOfFile(b.alias);
      uint8_t *re = VirtualAlloc(old, 8 * PG, MEM_COMMIT | MEM_RESERVE, PAGE_NOACCESS);
      int caught = 0; __try { (void)*(volatile uint8_t *)old; } __except (EXCEPTION_EXECUTE_HANDLER) { caught = 1; }
      report("E11 after lcb_unregister + free, a genuine fault at the old address reaches the game", re == old ? caught : 1, "reallocated at same address=%d genuine fault surfaced=%d", re == old, caught); }
#endif

    // E15: slots are recycled: register+unregister far more than MAX_BUFS times without running out
    { int before = g_n, ok = 1;
      for (int i = 0; i < 1000; i++) {
          uint8_t *c = VirtualAlloc(NULL, 2 * PG, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE), *g = VirtualAlloc(NULL, 2 * PG, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
          int id = lcb_register("churn", c, NULL, g, 2 * PG);
          if (id < 0) { ok = 0; break; }
          lcb_unregister(id); VirtualFree(c, 0, MEM_RELEASE); VirtualFree(g, 0, MEM_RELEASE);
      }
      report("E15 1000 register/unregister cycles reuse slots", ok && g_n <= before + 1, "slots in use before=%d after=%d (want growth <= 1)", before, g_n); }

    // E16: concurrent dumps + register/unregister churn: the CSV must never be torn and no .tmp may be left behind
    { remove("edge_dump.csv"); lcb_dump("edge_dump.csv");
      g_dump_stop = 0; g_torn = 0; g_reads_ok = 0;
      HANDLE th[4];
      th[0] = CreateThread(NULL, 0, dumper_thr, NULL, 0, NULL); th[1] = CreateThread(NULL, 0, dumper_thr, NULL, 0, NULL);
      th[2] = CreateThread(NULL, 0, churn_thr, NULL, 0, NULL);
      HANDLE rd_th = CreateThread(NULL, 0, filereader, NULL, 0, NULL);
      WaitForMultipleObjects(3, th, TRUE, 60000);
      g_dump_stop = 1; WaitForSingleObject(rd_th, 5000);
      // While the reader held the CSV open a rename may legitimately fail and leave the fresh report in .tmp
      // (as it would if the user had the file open in a viewer). Once contention stops, one more dump must clean up.
      lcb_dump("edge_dump.csv");
      int tmp_left = GetFileAttributesA("edge_dump.csv.tmp") != INVALID_FILE_ATTRIBUTES;
      report("E16 concurrent dumps never produce a torn CSV and leave no .tmp", g_torn == 0 && g_reads_ok > 0 && !tmp_left,
             "reader saw %ld complete files, torn=%ld, tmp left behind=%d", g_reads_ok, g_torn, tmp_left); }

    // E17: an allowlisted buffer smaller than one page cannot be protected; the CSV must say so (not "not_allowlisted")
    { EB s = eb("e17_small", 100); for (size_t o = 0; o < 100; o++) s.gpu[o] = 0x37;
      lcb_on_gpu_write(s.id); lcb_dump("edge_log.csv");
      long long cy, rd_; char v[64]; int f = csv_row("edge_log.csv", "e17_small", &cy, &rd_, v, sizeof v);
      report("E17 sub-page allowlisted buffer: stays eager, correct, and is labelled too_small",
             f && !strcmp(v, "eager(too_small)") && rd(&s, 0) == 0x37 && rd(&s, 99) == 0x37, "verdict=%s first=0x%02x last=0x%02x", v, rd(&s, 0), rd(&s, 99)); }

    // E18: VirtualProtect failure. The game-visible range has a reserved-but-uncommitted second page, so protecting the
    // whole range fails (ERROR_INVALID_ADDRESS). The copy goes to a separate, fully committed alias, so the engine can
    // still copy. It must (a) not believe pages are armed, (b) fall back to a real eager copy in lazy mode, and
    // (c) say "unobservable" in log mode instead of reporting a buffer it could not watch as "never read".
    { uint8_t *base = VirtualAlloc(NULL, 2 * PG, MEM_RESERVE, PAGE_READWRITE); VirtualAlloc(base, PG, MEM_COMMIT, PAGE_READWRITE);
      uint8_t *alias = VirtualAlloc(NULL, 2 * PG, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
      uint8_t *gpu = VirtualAlloc(NULL, 2 * PG, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
      memset(gpu, 0x55, 2 * PG); memset(alias, 0xEE, 2 * PG);
      int id = lcb_register("e18", base, alias, gpu, 2 * PG);
      lcb_on_gpu_write(id);                                         // lazy mode: arming fails, must copy now
      Buf *b = &g_bufs[id];
      report("E18a lazy mode, arming fails: nothing marked armed, fallback copied the data",
             b->arm_failed >= 1 && !b->any_armed && alias[0] == 0x55 && alias[2 * PG - 1] == 0x55,
             "arm_failed=%d any_armed=%d first=0x%02x last=0x%02x (0xEE = stale)", b->arm_failed, b->any_armed, alias[0], alias[2 * PG - 1]);
      lcb_set_mode(M_LOG); lcb_on_gpu_write(id); lcb_dump("edge_log.csv"); lcb_set_mode(M_LAZY);
      long long cy, rd_; char v[64]; int f = csv_row("edge_log.csv", "e18", &cy, &rd_, v, sizeof v);
      report("E18b log mode, arming fails: verdict says unobservable, not never_read",
             f && !strcmp(v, "unobservable(VirtualProtect_failed)"), "verdict=%s", v); }

    // E14: scale -- 128 MB, never read
    { size_t sz = 128u << 20; EB b = eb("e14", sz); fillpages(&b, 80);
      uint8_t *dst = VirtualAlloc(NULL, sz, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE); memset(dst, 1, sz);
      LARGE_INTEGER q, f; QueryPerformanceFrequency(&f);
      QueryPerformanceCounter(&q); memcpy(dst, b.gpu, sz); LARGE_INTEGER q2; QueryPerformanceCounter(&q2);
      double eager_ms = (double)(q2.QuadPart - q.QuadPart) * 1e3 / f.QuadPart;
      QueryPerformanceCounter(&q); lcb_on_gpu_write(b.id); QueryPerformanceCounter(&q2);
      double cold_ms = (double)(q2.QuadPart - q.QuadPart) * 1e3 / f.QuadPart;      // first arm: RW -> NOACCESS for every page
      QueryPerformanceCounter(&q); lcb_on_gpu_write(b.id); QueryPerformanceCounter(&q2);
      double hook_ms = (double)(q2.QuadPart - q.QuadPart) * 1e3 / f.QuadPart;      // steady state: pages already NOACCESS
      QueryPerformanceCounter(&q); uint8_t late = rd(&b, 77 * PG + 5); QueryPerformanceCounter(&q2);
      double fault_us = (double)(q2.QuadPart - q.QuadPart) * 1e6 / f.QuadPart;
      info("E14 cold arm", "first hook %.2f ms vs eager copy %.2f ms: arming 32768 pages costs about what copying them does, once", cold_ms, eager_ms);
      report("E14 128 MB never-read buffer: steady-state lazy hook is far cheaper than an eager copy, late read correct",
             hook_ms < eager_ms / 10 && late == ev(80, 77 * PG + 5), "eager copy %.2f ms, steady lazy hook %.3f ms, first fault %.1f us", eager_ms, hook_ms, fault_us); }

    printf("RESULT: %s (%d failed)\n", g_fail ? "FAIL" : "PASS", g_fail);
    return g_fail ? 1 : 0;
}
