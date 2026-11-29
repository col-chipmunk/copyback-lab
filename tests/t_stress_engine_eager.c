#include "../copyback_engine.c"
#define V_NAME "engine_eager"
#define REG(n,c,a,g,s) lcb_register(n,c,a,g,s)
#define GPU_WROTE(id) lcb_on_gpu_write(id)
#define USE_ALIAS 0
#define INIT() (_putenv("LCB_MODE=eager"), _putenv("LCB_LOG=log_engine_eager.csv"), lcb_init())
#include "harness_stress.c"
