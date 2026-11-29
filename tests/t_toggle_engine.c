#include "../copyback_engine.c"
#define TOGGLE 1
#define RACE_FREE 1
#define ODD_OK 1
#define V_NAME "engine_toggle"
#define REG(n,c,a,g,s) lcb_register(n,c,a,g,s)
#define GPU_WROTE(id) lcb_on_gpu_write(id)
#define USE_ALIAS 2
#define INIT() (_putenv("LCB_MODE=eager"), _putenv("LCB_LOG=log_engine_toggle.csv"), lcb_init())
#include "harness_stress.c"
