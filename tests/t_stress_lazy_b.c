#include "../variants/lazy_b_paged.c"
#define V_NAME "lazy_b_paged"
#define REG(n,c,a,g,s) lcb_register(c,g,s)
#define GPU_WROTE(id) lcb_gpu_wrote(id)
#define USE_ALIAS 0
#define INIT() lcb_init()
#include "harness_stress.c"
