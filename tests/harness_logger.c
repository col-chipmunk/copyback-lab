// harness_logger.c -- synthetic test for the loggers.
//   Buffer 0: "game" reads page 3 every cycle, writes page 9 every 10th cycle.
//   Buffer 1: never touched by the game.
// Hook-based loggers (a,b): the harness plays the runtime, doing the copy-back between hooks.
// Working-set logger (c): no hooks; the game just reads buffer 0 page 3 over ~1.5 s.
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#define NP 64
#define SZ ((size_t)NP * 4096)

int main(void) {
    uint8_t *cpu0 = VirtualAlloc(NULL, SZ, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
    uint8_t *cpu1 = VirtualAlloc(NULL, SZ, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
    uint8_t *gpu  = VirtualAlloc(NULL, SZ, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
    memset(gpu, 7, SZ); memset(cpu0, 1, SZ); memset(cpu1, 1, SZ);   // pages resident before logging starts
    int id0 = lcb_register(cpu0, SZ), id1 = lcb_register(cpu1, SZ);
    lcb_init();
    printf("=== %s ===\n", V_NAME);
    volatile uint8_t sink = 0;
#ifdef LOGGER_HOOKS
    for (int it = 0; it < 500; it++) {
        lcb_before_copyback(id0); memcpy(cpu0, gpu, SZ); lcb_after_copyback(id0);
        lcb_before_copyback(id1); memcpy(cpu1, gpu, SZ); lcb_after_copyback(id1);
        lcb_frame();
        sink += cpu0[3 * 4096 + 5];
        if (it % 10 == 0) cpu0[9 * 4096 + 1] = (uint8_t)it;
    }
    printf("ran 500 cycles; expected: buf0 reads=500 writes=50, buf1 reads=0\n");
#else
    (void)id0; (void)id1;
    for (int it = 0; it < 150; it++) { sink += cpu0[3 * 4096 + 5]; Sleep(10); }
    printf("ran ~1.5 s; expected: buf0 exactly 1 page touched, buf1 0 (upper bound only)\n");
#endif
    lcb_dump(LOG_FILE);
    FILE *f = fopen(LOG_FILE, "r"); char line[256]; long long v0 = -1, v1 = -1;
    while (f && fgets(line, sizeof line, f)) {
        fputs(line, stdout);
        // buffer rows come first: "<id>,size,<col2>,<col3>,..." ; column 3 = reads (hook loggers) or pages_touched (working-set logger)
        if ((line[0] == '0' || line[0] == '1') && line[1] == ',') {
            long long *dst = line[0] == '0' ? &v0 : &v1;
            if (*dst < 0) { char *t = line; for (int c = 0; c < 3 && t; c++) { t = strchr(t, ','); if (t) t++; } if (t) *dst = atoll(t); }
        }
    }
    if (f) fclose(f);
#ifdef LOGGER_HOOKS
    int ok = v0 == 500 && v1 == 0;
    printf("CHECK: buffer0 reads=%lld (want 500), buffer1 reads=%lld (want 0)\n", v0, v1);
#else
    int ok = v0 == 1 && v1 == 0;
    printf("CHECK: buffer0 pages touched=%lld (want 1), buffer1=%lld (want 0)\n", v0, v1);
#endif
    printf("RESULT: %s\n", ok ? "PASS" : "FAIL");
    return ok ? 0 : 1;
}
