# Contributing to Dibyt

1. Build and run the tests as described in the [README](README.md#build-and-test). CI runs the same
   commands.
2. Keep changes small and focused. Use C++20, RAII for every resource, and bounded threads, queues,
   and buffers. The build uses `-Werror`.
3. Add or update tests for every behavior change. Never weaken a test to make it pass.
4. Update the relevant document when behavior changes: `docs/decision.md` for decisions,
   `docs/ENDGAME-PLAN.md` for implementation status.
5. Use conventional commit messages (`feat:`, `fix:`, `docs:`, ...).

Report security issues privately as described in [SECURITY.md](SECURITY.md).
