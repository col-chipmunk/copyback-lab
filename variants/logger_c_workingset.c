// logger_c_workingset.c -- SKETCH, untested. Non-intrusive detector (no protection
// changes, so no I/O errors and no anti-cheat page-protection tripwires).
//
// This is the author's original technique, spelled out: trim the buffers' pages from
// the working set, then poll QueryWorkingSetEx; a page whose Valid bit is back was
// touched by something. Use it as a CROSS-CHECK against logger_b_paged.c.
//
// WHAT "TOUCHED" CAN MEAN -- treat as an upper bound on game reads:
//   * the game's CPU read or write
//   * the runtime's own copy-back memcpy  (disable/skip it while testing, or every
//     page will look touched)
//   * OS / driver / antivirus activity
// It cannot say read vs write, nor which instruction. Pages the OS trims on its own
// can also look "untouched" -> "touched" spuriously only in the safe direction
// (false positives), but a page re-trimmed between polls can hide an access
// (false negative), so poll fast and re-trim only pages you've already recorded.

#include <windows.h>
#include <psapi.h>
#include <stdio.h>
#include <stdint.h>
#include <stdlib.h>

#define PAGE 4096
#define MAX_BUFS 256
#define POLL_MS 100

typedef struct {
    uint8_t *cpu; size_t size, npages;
    uint8_t *seen;              // page ever observed back in the working set
    uint8_t *trimmed;           // page has been trimmed at least once (only then is Valid meaningful)
    PSAPI_WORKING_SET_EX_INFORMATION *info;
    LONG64 first_touch_ms;      // -1 = never
} Buf;

static Buf g_bufs[MAX_BUFS];
static int g_n;
static volatile LONG g_run = 1;
static DWORD64 g_t0;

// Returns -1 if rejected (MAX_BUFS, or smaller than a page: nothing whole to observe).
int lcb_register(void *cpu, size_t size) {
    if (g_n >= MAX_BUFS) { fprintf(stderr, "logger_c: MAX_BUFS reached, buffer not logged\n"); return -1; }
    if (((uintptr_t)cpu | size) & (PAGE - 1) || !size) { fprintf(stderr, "logger_c: needs page-aligned cpu and size multiple of 4096\n"); return -1; }
    Buf *b = &g_bufs[g_n];
    b->cpu = cpu; b->size = size; b->npages = size / PAGE; b->first_touch_ms = -1;
    b->seen = calloc(b->npages, 1);
    b->trimmed = calloc(b->npages, 1);
    b->info = calloc(b->npages, sizeof *b->info);
    return g_n++;
}

static void trim(Buf *b, size_t p) {
    // Evicts one page from the working set (it stays in RAM on the standby list).
    // Per the VirtualUnlock docs, unlocking pages that are not locked removes them
    // from the working set (it returns FALSE with ERROR_NOT_LOCKED; ignore that).
    // Targeted, unlike EmptyWorkingSet, which trims the whole process.
    VirtualUnlock(b->cpu + p*PAGE, PAGE);
}

static DWORD WINAPI poller(LPVOID arg) {
    (void)arg;
    HANDLE proc = GetCurrentProcess();
    while (g_run) {
        for (int i = 0; i < g_n; i++) {
            Buf *b = &g_bufs[i];
            for (size_t p = 0; p < b->npages; p++) b->info[p].VirtualAddress = b->cpu + p*PAGE;
            if (!QueryWorkingSetEx(proc, b->info, (DWORD)(b->npages * sizeof *b->info))) continue;
            for (size_t p = 0; p < b->npages; p++) {
                int valid = b->info[p].VirtualAttributes.Valid;
                if (!b->trimmed[p]) {                // first sight: trim, don't judge yet
                    trim(b, p); b->trimmed[p] = 1;   // (pages start resident, so Valid here means nothing)
                } else if (valid && !b->seen[p]) {   // trimmed earlier and now back: touched
                    b->seen[p] = 1;
                    if (b->first_touch_ms < 0) b->first_touch_ms = (LONG64)(GetTickCount64() - g_t0);
                }
                if (!b->seen[p] && b->trimmed[p] && valid) trim(b, p);  // defensive: re-trim if it came back unseen
            }
        }
        Sleep(POLL_MS);
    }
    return 0;
}

void lcb_dump(const char *path) {
    FILE *f = fopen(path, "w");
    if (!f) { fprintf(stderr, "logger_c: cannot write %s\n", path); return; }
    fprintf(f, "id,size,pages,pages_touched,first_touch_ms\n");
    for (int i = 0; i < g_n; i++) {
        Buf *b = &g_bufs[i]; size_t t = 0;
        for (size_t p = 0; p < b->npages; p++) t += b->seen[p];
        fprintf(f, "%d,%zu,%zu,%zu,%lld\n", i, b->size, b->npages, t, b->first_touch_ms);
    }
    fclose(f);
}

static void at_exit(void) { g_run = 0; lcb_dump("workingset_log.csv"); }
void lcb_init(void) {
    g_t0 = GetTickCount64();
    CreateThread(NULL, 0, poller, NULL, 0, NULL);
    atexit(at_exit);
}
