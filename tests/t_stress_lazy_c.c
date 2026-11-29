#include "../variants/lazy_c_adaptive.c"
#define V_NAME "lazy_c_adaptive"
#define RACE_FREE 0
#define ODD_OK 0
#define REG(n,c,a,g,s) lcb_register(c,g,s)
#define GPU_WROTE(id) lcb_gpu_wrote_fenced(id)
#define USE_ALIAS 0
#define INIT() lcb_init()
#include "harness_stress.c"
