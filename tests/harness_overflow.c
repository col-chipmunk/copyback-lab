// harness_overflow.c -- registering more buffers than MAX_BUFS must not corrupt memory.
// Runs as its own process because the unfixed engine tends to crash here.
#include <stdio.h>
int main(void) {
    lcb_init();
    int valid = 0, rejected = 0;
    for (int i = 0; i < 300; i++) {
        uint8_t *c = VirtualAlloc(NULL, 4096, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
        uint8_t *g = VirtualAlloc(NULL, 4096, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
        int id = lcb_register("o", c, NULL, g, 4096);
        if (id < 0) rejected++; else valid++;
        lcb_on_gpu_write(id);                 // must be a harmless no-op for a rejected id
    }
    printf("registered ok=%d rejected=%d (want 256 / 44)\n", valid, rejected);
    int ok = valid == 256 && rejected == 44;
    printf("RESULT: %s\n", ok ? "PASS" : "FAIL");
    return ok ? 0 : 1;
}
