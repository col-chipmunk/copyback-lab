"""Generates the thin t_*.c wrappers: each includes one variant, maps its API onto the
harness macros, then includes the harness. Run from the tests/ directory."""

LAZY_REG = '#define REG(n,c,a,g,s) lcb_register(c,g,s)'
ENG_REG = '#define REG(n,c,a,g,s) lcb_register(n,c,a,g,s)'


def lazy(name, inc, gpu_wrote, h="harness_lazy.c"):
    # sketches: known-racy without an alias view (reported, not asserted); must reject odd sizes
    return f'''#include "{inc}"
#define V_NAME "{name}"
#define RACE_FREE 0
#define ODD_OK 0
{LAZY_REG}
#define GPU_WROTE(id) {gpu_wrote}
#define USE_ALIAS 0
#define INIT() lcb_init()
#include "{h}"
'''


def engine(name, mode, alias, h="harness_lazy.c", unsafe=False, toggle=False, fuzz=False):
    # USE_ALIAS 2 = the harness calls the engine's lcb_alloc_aliased() helper
    unsafe_env = '_putenv("LCB_ALLOW_UNSAFE_LAZY=1"), ' if unsafe else ''
    if fuzz:
        unsafe_env += '_putenv("LCB_QUIET=1"), '
    toggle_def = ('#define TOGGLE 1\n' if toggle else '') + ('#define FUZZ 1\n' if fuzz else '')
    race_free = 0 if unsafe else 1      # everything except the explicit unsafe override must be race-free
    return f'''#include "../copyback_engine.c"
{toggle_def}#define RACE_FREE {race_free}
#define ODD_OK 1
#define V_NAME "{name}"
{ENG_REG}
#define GPU_WROTE(id) lcb_on_gpu_write(id)
#define USE_ALIAS {2 if alias else 0}
#define INIT() (_putenv("LCB_MODE={mode}"), _putenv("LCB_LOG=log_{name}.csv"), {unsafe_env}lcb_init())
#include "{h}"
'''


def logger(name, inc, hooks, logfile):
    return f'''#include "{inc}"
#define V_NAME "{name}"
{'#define LOGGER_HOOKS 1' if hooks else ''}
#define LOG_FILE "{logfile}"
#include "harness_logger.c"
'''


files = {
    "t_lazy_a.c": lazy("lazy_a_whole", "../variants/lazy_a_whole.c", "lcb_gpu_wrote(id)"),
    "t_lazy_b.c": lazy("lazy_b_paged", "../variants/lazy_b_paged.c", "lcb_gpu_wrote(id)"),
    "t_lazy_c.c": lazy("lazy_c_adaptive", "../variants/lazy_c_adaptive.c", "lcb_gpu_wrote_fenced(id)"),
    "t_engine_eager.c": engine("engine_eager", "eager", False),
    "t_engine_log.c": engine("engine_log", "log", False),
    "t_engine_lazy.c": engine("engine_lazy", "lazy", False),                      # no alias: now forced eager
    "t_engine_lazy_unsafe.c": engine("engine_lazy_unsafe", "lazy", False, unsafe=True),
    "t_engine_lazy_alias.c": engine("engine_lazy_alias", "lazy", True),
    "t_logger_a.c": logger("logger_a_whole", "../variants/logger_a_whole.c", True, "out_logger_a.csv"),
    "t_logger_b.c": logger("logger_b_paged", "../variants/logger_b_paged.c", True, "out_logger_b.csv"),
    "t_logger_c.c": logger("logger_c_workingset", "../variants/logger_c_workingset.c", False, "workingset_log.csv"),
    # heavier workload (harness_stress.c)
    "t_stress_lazy_a.c": lazy("lazy_a_whole", "../variants/lazy_a_whole.c", "lcb_gpu_wrote(id)", "harness_stress.c"),
    "t_stress_lazy_b.c": lazy("lazy_b_paged", "../variants/lazy_b_paged.c", "lcb_gpu_wrote(id)", "harness_stress.c"),
    "t_stress_lazy_c.c": lazy("lazy_c_adaptive", "../variants/lazy_c_adaptive.c", "lcb_gpu_wrote_fenced(id)", "harness_stress.c"),
    "t_stress_engine_eager.c": engine("engine_eager", "eager", False, "harness_stress.c"),
    "t_stress_engine_lazy.c": engine("engine_lazy", "lazy", False, "harness_stress.c"),
    "t_stress_engine_lazy_unsafe.c": engine("engine_lazy_unsafe", "lazy", False, "harness_stress.c", unsafe=True),
    # live toggle: one run switches lazy -> eager -> log -> lazy -> eager under load, 80 frames each
    "t_toggle_engine.c": engine("engine_toggle", "eager", True, "harness_stress.c", toggle=True),
    # chaos: random mode flips every 1-3 ms + random scene changes, 2000 frames, 4 readers
    "t_fuzz_engine.c": engine("engine_fuzz", "lazy", True, "harness_stress.c", fuzz=True),
    # edge cases (engine only)
    "t_edge.c": '#include "../copyback_engine.c"\n#define HAVE_UNREGISTER 1\n#include "harness_edge.c"\n',
    "t_edge_overflow.c": '#include "../copyback_engine.c"\n#include "harness_overflow.c"\n',
    # LCB_CONTROL file switching
    "t_control.c": '#include "../copyback_engine.c"\n#include "harness_control.c"\n',
    "t_stress_engine_lazy_alias.c": engine("engine_lazy_alias", "lazy", True, "harness_stress.c"),
}
for fn, body in files.items():
    with open(fn, "w", newline="\n") as f:
        f.write(body)
    print("wrote", fn)
