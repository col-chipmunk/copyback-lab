// copyback_engine.h -- public API of copyback_engine.c (the engine is a single .c you compile into your layer).
#ifndef COPYBACK_ENGINE_H
#define COPYBACK_ENGINE_H
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef enum { M_EAGER, M_LOG, M_LAZY } Mode;

// Setup. Call lcb_init() BEFORE lcb_register(). Reads LCB_MODE, LCB_ALLOW, LCB_LOG, LCB_ALLOW_UNSAFE_LAZY,
// LCB_HOTKEYS, LCB_CONTROL, LCB_QUIET from the environment (see the top of copyback_engine.c).
void lcb_init(void);

// Allocate a game-visible buffer backed by a section and mapped twice; pass alias_view to lcb_register.
int  lcb_alloc_aliased(size_t size, void **game_view, void **alias_view);

// Returns the buffer id, or -1 if not managed (all slots live): then do your own eager copy-back.
int  lcb_register(const char *name, void *cpu, void *alias, const void *gpu, size_t size);
void lcb_unregister(int id);                  // call BEFORE freeing/unmapping the buffer; frees the slot for reuse

// The one hook: replaces the runtime's copy-back. A no-op for id -1.
void lcb_on_gpu_write(int id);
// Log mode only, for runtimes whose copy-back is more than a memcpy: wrap it between these.
void lcb_before_copyback(int id);
void lcb_after_copyback(int id);
// Before kernel/driver code (ReadFile, WriteFile, ...) touches [p, p+len) of a lazily-managed buffer.
void lcb_flush_range(int id, const void *p, size_t len);

// Once per presented frame, from one thread: numbers frames and records frame time per mode.
void lcb_frame(void);

// Live control.
void lcb_set_mode(Mode m);
Mode lcb_get_mode(void);
void lcb_dump(const char *path);              // write the CSV report now

#ifdef __cplusplus
}
#endif
#endif
