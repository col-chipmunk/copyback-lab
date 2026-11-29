#include "../copyback_engine.c"
#define FUZZ 1
#define RACE_FREE 1
#define ODD_OK 1
#define V_NAME "engine_fuzz"
#define REG(n,c,a,g,s) lcb_register(n,c,a,g,s)
#define GPU_WROTE(id) lcb_on_gpu_write(id)
#define USE_ALIAS 2
#define INIT() (_putenv("LCB_MODE=lazy"), _putenv("LCB_LOG=log_engine_fuzz.csv"), _putenv("LCB_QUIET=1"), lcb_init())
#include "harness_stress.c"
