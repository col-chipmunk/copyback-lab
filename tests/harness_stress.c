// harness_stress.c -- heavier synthetic workload. Wrapper macros as in harness_lazy.c.
//
// 22 buffers (~133 MB): 6x16MB never-read, 8x4MB sparse (10 random pages/frame),
// 4x1MB medium (25% of pages/frame), 4x256KB hot (every page, by every worker).
// 4 worker threads play the game's CPU side and verify a stamp at both ends of every page
// they read. 400 frames; at frame 201 a "scene change" happens: hot buffers stop being read
// and the sparse buffers become fully read. Per frame the main thread plays the fake GPU
// (stamps every page; untimed), calls the hook for every buffer (timed), then releases the workers.
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define NW 4
#ifndef RACE_FREE
#define RACE_FREE 0         // wrapper sets 1 for eager, alias-view lazy, toggle and chaos builds
#endif
#if defined(FUZZ)
#define FRAMES 2000         // chaos build: a thread flips modes every 1-3 ms while the access pattern keeps moving
#define PHASE2 1000000
#elif defined(TOGGLE)
#define FRAMES 400
#define PHASE2 1000000      // no scene change: the toggle build compares modes on one steady workload
#else
#define FRAMES 400
#define PHASE2 200
#endif
#define PG 4096

typedef enum { K_NEVER, K_SPARSE, K_MEDIUM, K_HOT } Kind;
typedef struct { Kind kind; size_t size, np; uint8_t *cpu, *alias, *gpu; int id; } SB;
static SB g_b[64]; static int g_nb;

static double g_freq;
static double now_ms(void) { LARGE_INTEGER t; QueryPerformanceCounter(&t); return (double)t.QuadPart * 1e3 / g_freq; }

static void add_bufs(Kind k, size_t size, int count) {
    for (int c = 0; c < count; c++) {
        SB *b = &g_b[g_nb]; memset(b, 0, sizeof *b);
        b->kind = k; b->size = size; b->np = size / PG;
        b->gpu = VirtualAlloc(NULL, size, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
#if USE_ALIAS == 2
        lcb_alloc_aliased(size, (void **)&b->cpu, (void **)&b->alias);   // engine's own helper
#elif USE_ALIAS
        HANDLE h = CreateFileMappingA(INVALID_HANDLE_VALUE, NULL, PAGE_READWRITE, 0, (DWORD)size, NULL);
        b->cpu   = MapViewOfFile(h, FILE_MAP_ALL_ACCESS, 0, 0, size);
        b->alias = MapViewOfFile(h, FILE_MAP_ALL_ACCESS, 0, 0, size);
#else
        b->cpu = VirtualAlloc(NULL, size, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
#endif
        memset(b->cpu, 0xEE, size);
        char name[32]; snprintf(name, sizeof name, "buf%02d", g_nb);
        b->id = REG(name, b->cpu, b->alias, b->gpu, size);
        g_nb++;
    }
}

static void stamp(SB *b, uint32_t f) {
    for (size_t p = 0; p < b->np; p++) {
        uint32_t *h = (uint32_t *)(b->gpu + p * PG), *t = (uint32_t *)(b->gpu + p * PG + PG - 8);
        h[0] = f; h[1] = (uint32_t)p; t[0] = f; t[1] = (uint32_t)p;
    }
}
static int bad_page(SB *b, size_t p, uint32_t f) {
    volatile uint32_t *h = (uint32_t *)(b->cpu + p * PG), *t = (uint32_t *)(b->cpu + p * PG + PG - 8);
    return !(h[0] == f && h[1] == (uint32_t)p && t[0] == f && t[1] == (uint32_t)p);
}
static uint32_t xr(uint32_t *s) { *s ^= *s << 13; *s ^= *s >> 17; *s ^= *s << 5; return *s; }

static volatile LONG g_f, g_done, g_stop, g_phase, g_chaos_stop;
static LONG64 g_wrong[NW], g_reads[NW];

static DWORD WINAPI worker(LPVOID a) {
    int me = (int)(INT_PTR)a; LONG last = 0;
    for (;;) {
        int spins = 0;
        while (g_f == last && !g_stop) { if (++spins > 4000) { SwitchToThread(); spins = 0; } else YieldProcessor(); }
        if (g_stop) break;
        last = g_f; uint32_t f = (uint32_t)last;
#ifdef FUZZ
        int p2 = g_phase;
#else
        int p2 = f > PHASE2;
#endif
        for (int i = 0; i < g_nb; i++) {
            SB *b = &g_b[i]; Kind k = b->kind;
            if (p2) { if (k == K_HOT) k = K_NEVER; else if (k == K_SPARSE) k = K_HOT; }
            if (k == K_NEVER) continue;
            if (k == K_SPARSE) {
                uint32_t s = f * 7919u + (uint32_t)i * 13u + 1u;
                for (int j = 0; j < 10; j++) { size_t p = xr(&s) % b->np;
                    if (j % NW == me) { g_reads[me]++; g_wrong[me] += bad_page(b, p, f); } }
            } else if (k == K_MEDIUM) {
                for (size_t p = f % 4; p < b->np; p += 4)
                    if ((int)((p / 4) % NW) == me) { g_reads[me]++; g_wrong[me] += bad_page(b, p, f); }
            } else {
                for (size_t p = 0; p < b->np; p++) { g_reads[me]++; g_wrong[me] += bad_page(b, p, f); }
            }
        }
        InterlockedIncrement(&g_done);
    }
    return 0;
}

#ifdef FUZZ
static DWORD WINAPI chaos(LPVOID a) {            // flips the engine mode at random, 1-3 ms apart, for the whole run
    (void)a; uint32_t s = 2463534242u; int flips = 0;
    while (!g_chaos_stop) { lcb_set_mode((Mode)(xr(&s) % 3)); flips++; Sleep(1 + xr(&s) % 3); }
    return (DWORD)flips;
}
#endif

static int cmp(const void *a, const void *b) { double x = *(const double *)a, y = *(const double *)b; return (x > y) - (x < y); }
static double mean(const double *v, int a, int b) { double s = 0; for (int i = a; i < b; i++) s += v[i]; return s / (b - a); }

int main(void) {
    LARGE_INTEGER fq; QueryPerformanceFrequency(&fq); g_freq = (double)fq.QuadPart;
    SYSTEM_INFO si; GetSystemInfo(&si);
    INIT();
    add_bufs(K_NEVER, 16u << 20, 6); add_bufs(K_SPARSE, 4u << 20, 8);
    add_bufs(K_MEDIUM, 1u << 20, 4); add_bufs(K_HOT, 256u << 10, 4);
    size_t total = 0; for (int i = 0; i < g_nb; i++) total += g_b[i].size;
    printf("=== %s | %d buffers, %zu MB | %d workers on %lu logical cores ===\n", V_NAME, g_nb, total >> 20, NW, si.dwNumberOfProcessors);

    HANDLE th[NW]; for (int i = 0; i < NW; i++) th[i] = CreateThread(NULL, 0, worker, (LPVOID)(INT_PTR)i, 0, NULL);
    static double hook[FRAMES], tot[FRAMES];
#ifdef FUZZ
    HANDLE chaos_th = CreateThread(NULL, 0, chaos, NULL, 0, NULL); uint32_t rs = 88172645u;
#endif
    for (int f = 1; f <= FRAMES; f++) {
#ifdef FUZZ
        if (xr(&rs) % 150 == 0) InterlockedXor(&g_phase, 1);          // scene change at random
#endif
#ifdef TOGGLE
        { static const Mode sched[5] = { M_LAZY, M_EAGER, M_LOG, M_LAZY, M_EAGER };   // 80 frames each
          if ((f - 1) % 80 == 0) lcb_set_mode(sched[(f - 1) / 80]); }
#endif
        for (int i = 0; i < g_nb; i++) stamp(&g_b[i], (uint32_t)f);       // fake GPU work, untimed
        double t0 = now_ms();
        for (int i = 0; i < g_nb; i++) GPU_WROTE(g_b[i].id);
        double t1 = now_ms();
        InterlockedExchange(&g_done, 0); InterlockedExchange(&g_f, f);
        while (g_done < NW) YieldProcessor();
        double t2 = now_ms();
        hook[f - 1] = t1 - t0; tot[f - 1] = t2 - t0;
#if defined(TOGGLE) || defined(FUZZ)
        lcb_frame();
#endif
    }
#ifdef FUZZ
    g_chaos_stop = 1; WaitForSingleObject(chaos_th, 5000); DWORD flips = 0; GetExitCodeThread(chaos_th, &flips);
    lcb_set_mode(M_EAGER);
#endif
    // staleness: never-read buffers must still be correct on a late read
    int stale = 0;
    for (int i = 0; i < g_nb; i++) if (g_b[i].kind == K_NEVER)
        for (int j = 0; j < 40; j++) { size_t p = (size_t)j * 97 % g_b[i].np; stale += bad_page(&g_b[i], p, FRAMES); }
    InterlockedExchange(&g_stop, 1); WaitForMultipleObjects(NW, th, TRUE, 10000);

    LONG64 wrong = 0, reads = 0; for (int i = 0; i < NW; i++) { wrong += g_wrong[i]; reads += g_reads[i]; }
    static double sorted[FRAMES]; memcpy(sorted, tot, sizeof tot); qsort(sorted, FRAMES, sizeof(double), cmp);
    printf("worker reads=%lld  WRONG=%lld  late-read stale on never-read buffers=%d\n", reads, wrong, stale);
#if defined(FUZZ)
    printf("chaos: %lu mode flips during %d frames; frame total mean %.2f ms, p99 %.2f ms, max %.2f ms\n", flips, FRAMES,
           mean(tot, 0, FRAMES), sorted[(int)(FRAMES * 0.99)], sorted[FRAMES - 1]);
#elif defined(TOGGLE)
    { static const char *sn[5] = { "lazy", "eager", "log", "lazy", "eager" };
      for (int s = 0; s < 5; s++)
          printf("segment %d (%-5s, frames %3d-%3d): hook %6.2f ms, frame total %6.2f ms\n", s + 1, sn[s], s * 80 + 11, s * 80 + 80,
                 mean(hook, s * 80 + 10, s * 80 + 80), mean(tot, s * 80 + 10, s * 80 + 80));
      lcb_dump("toggle_log.csv");
      FILE *f = fopen("toggle_log.csv", "r"); char line[256];
      while (f && fgets(line, sizeof line, f)) if (line[0] == '#' && strstr(line, "frametime")) fputs(line, stdout);
      if (f) fclose(f); }
#else
    printf("phase 1 (frames 50-200,  hot=read, sparse=sparse): hook %.2f ms, frame total %.2f ms\n", mean(hook, 49, PHASE2), mean(tot, 49, PHASE2));
    printf("phase 2 (frames 250-400, hot=idle, sparse=read all): hook %.2f ms, frame total %.2f ms\n", mean(hook, PHASE2 + 49, FRAMES), mean(tot, PHASE2 + 49, FRAMES));
#endif
    printf("frame total over all %d frames: mean %.2f ms, p99 %.2f ms, max %.2f ms\n", FRAMES, mean(tot, 0, FRAMES), sorted[(int)(FRAMES * 0.99)], sorted[FRAMES - 1]);
    // Pass/fail: stale data on never-read buffers is always a failure; wrong reads fail only for variants that claim to be race-free.
    { int fail = (stale != 0) || (RACE_FREE && wrong != 0);
      if (!RACE_FREE && wrong) printf("(known-racy variant: %lld wrong reads reported, not asserted)\n", wrong);
      printf("RESULT: %s\n", fail ? "FAIL" : "PASS");
      return fail ? 1 : 0; }
}
