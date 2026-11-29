// harness_lazy.c -- synthetic tests for the lazy copy-back variants and the engine.
// A wrapper (t_*.c) includes the variant, defines the macros below, then includes this.
//   V_NAME, REG(name,cpu,alias,gpu,size), GPU_WROTE(id), INIT(), USE_ALIAS
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define NP 64
#define SZ ((size_t)NP * 4096)
#define RACE_N 20000

static double g_freq;
static double now_us(void) { LARGE_INTEGER t; QueryPerformanceCounter(&t); return (double)t.QuadPart * 1e6 / g_freq; }
static uint8_t expv(int gen, int p) { return (uint8_t)(1 + (gen * 31 + p * 3) % 200); }  // 1..200, never 0xEE

typedef struct { uint8_t *cpu, *alias, *gpu; int id; } TB;

static uint8_t *alloc_priv(void) { return VirtualAlloc(NULL, SZ, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE); }

static TB make_buf(const char *name) {
    TB t; memset(&t, 0, sizeof t);
    t.gpu = alloc_priv();
#if USE_ALIAS == 2
    lcb_alloc_aliased(SZ, (void **)&t.cpu, (void **)&t.alias);   // engine's own helper
#elif USE_ALIAS
    HANDLE h = CreateFileMappingA(INVALID_HANDLE_VALUE, NULL, PAGE_READWRITE, 0, (DWORD)SZ, NULL);
    t.cpu   = MapViewOfFile(h, FILE_MAP_ALL_ACCESS, 0, 0, SZ);
    t.alias = MapViewOfFile(h, FILE_MAP_ALL_ACCESS, 0, 0, SZ);
#else
    t.cpu = alloc_priv();
#endif
    memset(t.cpu, 0xEE, SZ);                    // stale marker
    t.id = REG(name, t.cpu, t.alias, t.gpu, SZ);
    return t;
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

    // T1 correctness, random reads
    { TB t = make_buf("t1"); unsigned s = 12345; int bad = 0;
      for (int gen = 1; gen <= 2000; gen++) { gpu_fill(&t, gen); GPU_WROTE(t.id);
        for (int k = 0; k < 3; k++) { s = s * 1103515245u + 12345u; int p = (s >> 8) % NP;
          if (rd(&t, p, 0) != expv(gen, p) || rd(&t, p, 4095) != expv(gen, p)) bad++; } }
      printf("T1 correctness (2000 cycles, 6000 reads): wrong=%d\n", bad); }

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
             tt / 20000, bad, armed ? "yes" : "NO (went eager)", armed); }

    // T3b never read, then read: staleness check
    { TB t = make_buf("t3b"); double tt = 0;
      for (int gen = 1; gen <= 20000; gen++) { gpu_fill(&t, gen); double a = now_us(); GPU_WROTE(t.id); tt += now_us() - a; }
      uint8_t v = rd(&t, 10, 0);
      printf("T3b never read (20000 cycles): %.2f us/cycle, late read %s\n", tt / 20000, v == expv(20000, 10) ? "correct" : "STALE/WRONG"); }

    // T4 hot: every page every cycle
    { TB t = make_buf("t4"); double tt = 0; int bad = 0;
      for (int gen = 1; gen <= 3000; gen++) { gpu_fill(&t, gen);
        double a = now_us(); GPU_WROTE(t.id);
        for (int p = 0; p < NP; p++) if (rd(&t, p, 0) != expv(gen, p)) bad++;
        tt += now_us() - a; }
      gpu_fill(&t, 3001); GPU_WROTE(t.id);
      printf("T4 hot (all pages/cycle, 3000 cycles): %.2f us/cycle, wrong=%d, armed at end=%d\n", tt / 3000, bad, count_noaccess(&t)); }

    // T5 race: two readers hit the same page the moment it is published
    { TB t = make_buf("t5"); g_tb = &t;
      HANDLE h0 = CreateThread(NULL, 0, reader, (LPVOID)0, 0, NULL), h1 = CreateThread(NULL, 0, reader, (LPVOID)1, 0, NULL);
      for (int gen = 1; gen <= RACE_N; gen++) { gpu_fill(&t, gen); GPU_WROTE(t.id); InterlockedExchange(&g_gen, gen);
        while (g_rdone[0] != gen || g_rdone[1] != gen) YieldProcessor(); }
      WaitForSingleObject(h0, 5000); WaitForSingleObject(h1, 5000);
      printf("T5 two-thread race (%d gens): wrong reads reader0=%ld reader1=%ld\n", RACE_N, g_bad[0], g_bad[1]); }
    return 0;
}
