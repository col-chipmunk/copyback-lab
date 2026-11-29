# copyback-lab

Sketches for finding and removing unnecessary GPU-to-CPU copy-back in a translation layer on unified memory.

**Status: untested design sketches (C, Windows). Not compiled or run.**

- `copyback_engine.c` - combined engine: eager / log / lazy modes, per-buffer allowlist, page-granular tracking, periodic CSV report.
- `variants/` - the pieces: lazy copy-back (whole-buffer, paged, adaptive) and loggers (whole-buffer, paged, working-set).
- `lazy_copyback.c`, `copyback_logger.c` - the first two sketches.

Suggested use: run in `log` mode over varied play, read the CSV, allowlist buffers that are never or rarely read, then try `lazy` mode.

Known limits: PAGE_NOACCESS breaks kernel-side reads (use the flush hook); the alias-view option is needed to avoid a read-during-copy race; anti-cheat may object to the exception handler.
