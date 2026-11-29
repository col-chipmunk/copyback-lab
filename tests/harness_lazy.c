// harness_lazy.c -- synthetic tests for the lazy copy-back variants and the engine.
// A wrapper (t_*.c) includes the variant, defines the macros below, then includes this.
//   V_NAME, REG(name,cpu,alias,gpu,size), GPU_WROTE(id), INIT(), USE_ALIAS
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define NP 64
#define SZ ((size_t)NP * 4096)
#define RACE_N 20000

// Wrapper-supplied expectations (default: the strictest-possible-no, i.e. racy sketch):
//   RACE_FREE 1  -> T5 must see zero wrong reads (eager, alias-view lazy, log mode).
//   ODD_OK    1  -> registering a non-page-multiple size must succeed and stay correct (engine);
//                   0 -> the sketch must reject it loudly (return < 0) rather than go out of bounds.
#ifndef RACE_FREE
#define RACE_FREE 0
#endif
#ifndef ODD_OK
#define ODD_OK 0
#endif
static int g_fail;
static void expect(const char *what, int ok) { if (!ok) { printf("  [FAIL] %s\n", what); g_fail++; } }

static double g_freq;
static double now_us(void) { LARGE_INTEGER t; QueryPerformanceCounter(&t); return (double)t.QuadPart * 1e6 / g_freq; }
static uint8_t expv(int gen, int p) { return (uint8_t)(1 + (gen * 31 + p * 3) % 200); }  // 1..200, never 0xEE

typedef struct { uint8_t *cpu, *alias, *gpu; int id; } TB;

static uint8_t *alloc_sz(size_t n) { return VirtualAlloc(NULL, n, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE); }
static uint8_t *alloc_priv(void) { return alloc_sz(SZ); }

static TB make_buf_sz(const char *name, size_t size) {
    TB t; memset(&t, 0, sizeof t);
    t.gpu = alloc_sz(size);
#if USE_ALIAS == 2
    lcb_alloc_aliased(size, (void **)&t.cpu, (void **)&t.alias);   // engine's own helper
#elif USE_ALIAS
    HANDLE h = CreateFileMappingA(INVALID_HANDLE_VALUE, NULL, PAGE_READWRITE, 0, (DWORD)size, NULL);
    t.cpu   = MapViewOfFile(h, FILE_MAP_ALL_ACCESS, 0, 0, size);
    t.alias = MapViewOfFile(h, FILE_MAP_ALL_ACCESS, 0, 0, size);
#else
    t.cpu = alloc_sz(size);
#endif
    memset(t.cpu, 0xEE, size);                  // stale marker
    t.id = REG(name, t.cpu, t.alias, t.gpu, size);
    return t;
}
static TB make_buf(const char *name) { return make_buf_sz(name, SZ); }

static volatile LONG g_t6_done, g_t7_done;
static DWORD WINAPI watchdog(LPVOID a) {        // an unconditional-retry handler loops forever on a foreign fault
    volatile LONG *done = (volatile LONG *)a; Sleep(5000);
    if (!*done) { printf("  [FAIL] %s hung: handler retried a fault it did not own (infinite fault loop)\n", done == &g_t6_done ? "T6" : "T7"); fflush(stdout); ExitProcess(2); }
    return 0;
}
static void gpu_fill(TB *t, int gen) { for (int p = 0; p < NP; p++) memset(t->gpu + (size_t)p * 4096, expv(gen, p), 4096); }
static int count_noaccess(TB *t) {
    int n = 0;
    for (int p = 0; p < NP; p++) { MEMORY_BASIC_INFORMATION m; VirtualQuery(t->cpu + (size_t)p * 4096, &m, sizeof m); if (m.Protect == PAGE_NOACCESS) n++; }
    return n;
}
static uint8_t rd(TB *t, int p, int off) { return *(volatile uint8_t *)(t->cpu + (size_t)p * 4096 + off); }

/* ---- T5 race ---- */
static TB *g_tb; static volatile LONG g_gen, g_rdone[2], g_bad[2];
static DWORD WINAPI reader(LPVOID a) {
    int me = (int)(INT_PTR)a, last = 0;
    while (last < RACE_N) {
        while (g_gen == last) YieldProcessor();
        int gen = g_gen, p = gen % NP; uint8_t e = expv(gen, p);
        uint8_t f = rd(g_tb, p, 0), l = rd(g_tb, p, 4095);
        if (f != e || l != e) InterlockedIncrement(&g_bad[me]);
        last = gen; g_rdone[me] = gen;
    }
    return 0;
}

int main(void) {
    LARGE_INTEGER f; QueryPerformanceFrequency(&f); g_freq = (double)f.QuadPart;
    INIT();
    printf("=== %s ===\n", V_NAME);

    // baseline: eager memcpy of the whole buffer
    { uint8_t *a = alloc_priv(), *b = alloc_priv(); memset(b, 1, SZ);
      double t0 = now_us(); for (int i = 0; i < 2000; i++) memcpy(a, b, SZ); double t1 = now_us();
      printf("baseline eager memcpy (%zu KB): %.2f us/cycle\n", SZ / 1024, (t1 - t0) / 2000); }

    setvbuf(stdout, NULL, _IONBF, 0);

    // T0: odd (non-page-multiple) size. Engine: must work. Sketches: must reject, not run out of bounds.
    { TB t = make_buf_sz("odd", 4097);
      if (t.id < 0) {
          printf("T0 odd size 4097: rejected (id=%d) %s\n", t.id, ODD_OK ? "-- UNEXPECTED for the engine" : "-- sketch rejects it loudly, as designed");
          expect("T0 engine must accept odd sizes", !ODD_OK);
      } else {
          memset(t.gpu, 0x21, 4097); GPU_WROTE(t.id);
          uint8_t a = *(volatile uint8_t *)t.cpu, z = *(volatile uint8_t *)(t.cpu + 4096);
          printf("T0 odd size 4097: accepted; first=0x%02x last=0x%02x (want 0x21)\n", a, z);
          expect("T0 odd-size buffer contents correct", a == 0x21 && z == 0x21);
          expect("T0 sketches must reject odd sizes", ODD_OK);
      } }

    // T6: a fault inside a registered range that the engine does NOT own must reach the game
    { TB t = make_buf("t6"); DWORD o; HANDLE wd = CreateThread(NULL, 0, watchdog, (LPVOID)&g_t6_done, 0, NULL); (void)wd;
      VirtualProtect(t.cpu + 3 * 4096, 4096, PAGE_NOACCESS, &o);   // the game changes protection itself; nothing is armed
      int caught = 0; __try { (void)rd(&t, 3, 0); } __except (EXCEPTION_EXECUTE_HANDLER) { caught = 1; }
      g_t6_done = 1;
      printf("T6 foreign fault inside a registered range: %s\n", caught ? "reached the game's handler" : "SWALLOWED by the copy-back handler");
      expect("T6 foreign fault must not be swallowed", caught); }

    // T7: an execute (DEP) fault on a readable, writable, non-executable page inside a registered range. The page is
    // accessible for read/write, so a handler that retries "accessible" pages loops forever; it must pass the fault on.
    { TB t = make_buf("t7"); HANDLE wd = CreateThread(NULL, 0, watchdog, (LPVOID)&g_t7_done, 0, NULL); (void)wd;
      t.cpu[2 * 4096] = 0xC3;                                      // 'ret', on a PAGE_READWRITE page
      void (*fn)(void) = (void (*)(void))(t.cpu + 2 * 4096);
      int caught = 0; __try { fn(); } __except (EXCEPTION_EXECUTE_HANDLER) { caught = 1; }
      g_t7_done = 1;
      printf("T7 DEP fault inside a registered range: %s\n", caught ? "reached the game's handler" : "executed?!");
      expect("T7 execute fault must not be retried or swallowed", caught); }

    // T1 correctness, random reads
    { TB t = make_buf("t1"); unsigned s = 12345; int bad = 0;
      for (int gen = 1; gen <= 2000; gen++) { gpu_fill(&t, gen); GPU_WROTE(t.id);
        for (int k = 0; k < 3; k++) { s = s * 1103515245u + 12345u; int p = (s >> 8) % NP;
          if (rd(&t, p, 0) != expv(gen, p) || rd(&t, p, 4095) != expv(gen, p)) bad++; } }
      printf("T1 correctness (2000 cycles, 6000 reads): wrong=%d\n", bad); expect("T1 wrong reads", bad == 0); }

    // T2 granularity: how much stays armed after one touch
    { TB t = make_buf("t2"); gpu_fill(&t, 1); GPU_WROTE(t.id);
      int before = count_noaccess(&t); (void)rd(&t, 5, 0); int after = count_noaccess(&t);
      printf("T2 granularity: armed pages before touch=%d, after touching 1 page=%d (of %d)\n", before, after, NP); }

    // T3a sparse: one page per cycle
    { TB t = make_buf("t3a"); double tt = 0; int bad = 0;
      for (int gen = 1; gen <= 20000; gen++) { gpu_fill(&t, gen); int p = gen % NP;
        double a = now_us(); GPU_WROTE(t.id); uint8_t v = rd(&t, p, 0); tt += now_us() - a;
        if (v != expv(gen, p)) bad++; }
      gpu_fill(&t, 20001); GPU_WROTE(t.id);
      int armed = count_noaccess(&t);
      printf("T3a sparse (1 page/cycle, 20000 cycles): %.2f us/cycle, wrong=%d, still lazy at end=%s (armed=%d)\n",
             tt / 20000, bad, armed ? "yes" : "NO (went eager)", armed); expect("T3a wrong reads", bad == 0); }

    // T3b never read, then read: staleness check
    { TB t = make_buf("t3b"); double tt = 0;
      for (int gen = 1; gen <= 20000; gen++) { gpu_fill(&t, gen); double a = now_us(); GPU_WROTE(t.id); tt += now_us() - a; }
      uint8_t v = rd(&t, 10, 0);
      printf("T3b never read (20000 cycles): %.2f us/cycle, late read %s\n", tt / 20000, v == expv(20000, 10) ? "correct" : "STALE/WRONG");
      expect("T3b late read must be fresh", v == expv(20000, 10)); }

    // T4 hot: every page every cycle
    { TB t = make_buf("t4"); double tt = 0; int bad = 0;
      for (int gen = 1; gen <= 3000; gen++) { gpu_fill(&t, gen);
        double a = now_us(); GPU_WROTE(t.id);
        for (int p = 0; p < NP; p++) if (rd(&t, p, 0) != expv(gen, p)) bad++;
        tt += now_us() - a; }
      gpu_fill(&t, 3001); GPU_WROTE(t.id);
      printf("T4 hot (all pages/cycle, 3000 cycles): %.2f us/cycle, wrong=%d, armed at end=%d\n", tt / 3000, bad, count_noaccess(&t));
      expect("T4 wrong reads", bad == 0); }

    // T5 race: two readers hit the same page the moment it is published
    { TB t = make_buf("t5"); g_tb = &t;
      HANDLE h0 = CreateThread(NULL, 0, reader, (LPVOID)0, 0, NULL), h1 = CreateThread(NULL, 0, reader, (LPVOID)1, 0, NULL);
      for (int gen = 1; gen <= RACE_N; gen++) { gpu_fill(&t, gen); GPU_WROTE(t.id); InterlockedExchange(&g_gen, gen);
        while (g_rdone[0] != gen || g_rdone[1] != gen) YieldProcessor(); }
      WaitForSingleObject(h0, 5000); WaitForSingleObject(h1, 5000);
      printf("T5 two-thread race (%d gens): wrong reads reader0=%ld reader1=%ld%s\n", RACE_N, g_bad[0], g_bad[1],
             RACE_FREE ? "" : "  (known-racy variant: reported, not asserted)");
      if (RACE_FREE) expect("T5 race-free variant must read zero wrong", g_bad[0] == 0 && g_bad[1] == 0); }
    printf("RESULT: %s (%d failed)\n", g_fail ? "FAIL" : "PASS", g_fail);
    return g_fail ? 1 : 0;
}
