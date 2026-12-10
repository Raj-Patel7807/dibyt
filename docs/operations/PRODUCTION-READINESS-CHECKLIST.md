# Production Readiness Checklist — Dibyt

**Verdict:** NOT READY. Dibyt is pre-alpha. Items are checked only with recorded evidence.
Current status and evidence: [ENDGAME-PLAN.md](../ENDGAME-PLAN.md). The final gate is Phase 14.

## 1. Quality
- [x] C++20 build with `-Werror` passes (Phase 00 baseline, Linux/GCC 12).
- [x] Unit tests pass: 15/15 `ctest` (Phase 00 baseline).
- [ ] Networked integration and end-to-end transfer tests.
- [ ] Windows and macOS builds verified in CI.
- [ ] Measured network throughput (current benchmark is local disk copy only).

## 2. Security
- [x] Constant-time token comparison helper and `FilesystemJail` path containment (unit tested).
- [ ] Authenticated data-plane handshake.
- [ ] TLS for data plane and control plane.
- [ ] Rate limiting and request size limits on HTTP endpoints.
- [ ] Threat model re-reviewed against the implemented system.

## 3. Operations
- [ ] Durable SQLite state with migrations.
- [ ] Running server daemon with `/health` endpoint.
- [ ] Graceful shutdown (signal handling) with checkpoint flush.
- [ ] Docker image and compose smoke test verified.
- [ ] CI release job packages the correct binary paths.

## 4. Product
- [ ] Remote fetch with pause/resume/cancel and crash recovery.
- [ ] Self-hosted mode without a cloud account.
- [ ] Cloud control plane (accounts, devices, metadata, commands) with no file bytes stored.
- [ ] Share links and recipient downloads through the agent.
- [ ] Dashboard showing real data and pending vs acknowledged command state.
