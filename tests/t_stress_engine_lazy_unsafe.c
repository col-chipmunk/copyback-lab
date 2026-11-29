#include "../copyback_engine.c"
#define RACE_FREE 0
#define ODD_OK 1
#define V_NAME "engine_lazy_unsafe"
#define REG(n,c,a,g,s) lcb_register(n,c,a,g,s)
#define GPU_WROTE(id) lcb_on_gpu_write(id)
#define USE_ALIAS 0
#define INIT() (_putenv("LCB_MODE=lazy"), _putenv("LCB_LOG=log_engine_lazy_unsafe.csv"), _putenv("LCB_ALLOW_UNSAFE_LAZY=1"), lcb_init())
#include "harness_stress.c"
