// harness_control.c -- checks LCB_CONTROL file switching and the "dump" command.
// (Hotkeys use GetAsyncKeyState and cannot be exercised headlessly; they are untested.)
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static void put(const char *s) { FILE *f = fopen("control_cmd.txt", "w"); fputs(s, f); fclose(f); }
// Writes the way a slow editor/script might: truncate, pause, then fill. The control thread must not act on the empty file.
static void put_slowly(const char *s) { FILE *f = fopen("control_cmd.txt", "w"); fflush(f); Sleep(250); fputs(s, f); fclose(f); }

int main(void) {
    remove("control_log.csv"); remove("control_cmd.txt");
    _putenv("LCB_MODE=eager"); _putenv("LCB_LOG=control_log.csv"); _putenv("LCB_CONTROL=control_cmd.txt");
    lcb_init();
    printf("start mode=%d (expect 0=eager)\n", (int)lcb_get_mode());
    const char *cmd[] = { "lazy", "log", "eager", "lazy" };
    Mode want[] = { M_LAZY, M_LOG, M_EAGER, M_LAZY };
    int ok = 1;
    for (int i = 0; i < 4; i++) {
        put(cmd[i]); Sleep(450);
        Mode got = lcb_get_mode();
        printf("wrote '%s' -> mode=%d (want %d) %s\n", cmd[i], (int)got, (int)want[i], got == want[i] ? "ok" : "FAIL");
        if (got != want[i]) ok = 0;
    }
    put("dump"); Sleep(450);
    FILE *f = fopen("control_log.csv", "r");
    printf("dump command -> control_log.csv %s\n", f ? "created ok" : "MISSING");
    if (f) fclose(f); else ok = 0;
    put("garbage"); Sleep(450);
    printf("garbage command -> mode=%d (want unchanged 2) %s\n", (int)lcb_get_mode(), lcb_get_mode() == M_LAZY ? "ok" : "FAIL");
    if (lcb_get_mode() != M_LAZY) ok = 0;
    // whole-word matching: a word that merely STARTS with a mode name must not switch modes
    const char *near_miss[] = { "eagerly", "logging", "lazyboy", "log2" };
    for (int i = 0; i < 4; i++) {
        put(near_miss[i]); Sleep(450);
        int same = lcb_get_mode() == M_LAZY;
        printf("near-miss '%s' -> mode=%d (want unchanged 2) %s\n", near_miss[i], (int)lcb_get_mode(), same ? "ok" : "FAIL");
        if (!same) ok = 0;
    }
    put_slowly("log"); Sleep(500);                       // half-written file: command must still land once it is complete
    printf("slow write 'log' -> mode=%d (want 1) %s\n", (int)lcb_get_mode(), lcb_get_mode() == M_LOG ? "ok" : "FAIL");
    if (lcb_get_mode() != M_LOG) ok = 0;
    put("lazy"); Sleep(450); put("  Eager \r\n"); Sleep(450);    // surrounding whitespace and case are fine
    printf("'  Eager \\r\\n' -> mode=%d (want 0) %s\n", (int)lcb_get_mode(), lcb_get_mode() == M_EAGER ? "ok" : "FAIL");
    if (lcb_get_mode() != M_EAGER) ok = 0;
    printf("RESULT: %s\n", ok ? "PASS" : "FAIL");
    return ok ? 0 : 1;
}
