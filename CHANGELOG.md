# Changelog — Dibyt

All notable changes to this project will be documented in this file.

The format is based on [Keep a Changelog](https://keepachangelog.com/en/1.0.0/),
and this project adheres to [Semantic Versioning](https://semver.org/spec/v2.0.0.html).

---

## [Unreleased]

### Added
- Data-plane server (`src/server`, `dibyt-server`): DFP/1 handshake with token auth and version check, manifest serving from SQLite, heartbeat, bounded concurrent sessions, handshake/idle timeouts, strictly increasing request IDs, graceful shutdown on SIGINT/SIGTERM. Loopback by default; refuses to start without an access token.
- Typed DFP/1 payloads (handshake, manifest, error) with strict decoders; stable numeric error codes including `unauthorized` and `rate_limited`.
- `dibyt publish --db <file> [--collection <id>]` records collections and versioned manifests for the server.
- Real SQLite persistence for collections, manifests, transfers, tasks, leases, and agent metadata: forward migrations, constraints, savepoint-capable transactions, online backup, integrity check (`docs/design/STORAGE.md`).
- Scheduler writes leases, fence generations, completions, and failures through to SQLite and can restore a session after restart.
- Checkpoints and finalization fsync data before recording progress or renaming.
- Contract v1 (`contracts/v1/contract.json`) with C++ (`dibyt/core/contracts.hpp`) and dashboard TypeScript implementations, cross-checked by tests: prefixed ULID identifiers, transfer and command state machines, wire error codes, RFC 3339 timestamps.
- `docs/architecture/CONTRACTS.md` and a rewritten v1 `ARCHITECTURE.md`: components, deployment modes, trust boundaries, and Mermaid diagrams.
- **Repository Documentation Foundation (Sprint 01):**
  - Canonical project documentation tree under `docs/` covering Product PRD, System Architecture, Checkpoint/Resume Semantics, Dynamic Task Scheduler, Cryptographic Integrity Finalization, Binary Protocol Specification (Draft), Development Standards, Testing Strategy, Threat Model, Proposed Deployment & Runbook, and 20-Sprint Roadmap.
  - Initial Architecture Decision Records: ADR-0001 (Modular Monolith), ADR-0002 (SQLite-First State Store), ADR-0003 (Control Plane / Data Plane Separation), ADR-0004 (Linux-First Support), and ADR-0005 (Immutable Manifest Snapshots).
  - Open source governance and legal files: `LICENSE` (Apache-2.0), `NOTICE`, `AUTHORS.md`, `CONTRIBUTING.md`, `CODE_OF_CONDUCT.md`, `SECURITY.md`, `SUPPORT.md`, `THIRD_PARTY_NOTICES.md`, and `CITATION.cff`.
  - Development dotfiles: `.editorconfig`, `.gitattributes`, `.gitignore`, and `.env.example`.
  - Detailed retrospective technical analysis of the academic coursework predecessor implementations (`docs/design/LEGACY_ANALYSIS.md`).

### Fixed
- `FilesystemJail` compared paths as strings, so a symlink inside the jail pointing to a sibling directory sharing the jail's name prefix (`/srv/jail` vs `/srv/jail_old`) was accepted. Containment is now checked per path component after resolving symlinks.
- Docker Compose: the server bound to loopback inside its container (unreachable through the port mapping) and its token file was never mounted; both fixed. The dashboard and its Dockerfile are labelled as placeholders.
- Sends no longer raise SIGPIPE when a peer disconnects; frame reads enforce a per-call payload cap before allocating.
- Invalid numeric flags and environment values are reported instead of throwing.
- Log redaction covers every occurrence of `token=`, `password=`, `secret=` and `Bearer`; JSON log fields are escaped.
- Docker, compose and systemd files use the server's real options instead of a nonexistent `--config` flag and HTTP health endpoint.
- Dashboard ESLint no longer lints the `dist/` build output.

### Changed
- Repository layout: the ten `libs/*` libraries are one shared C++ library, `src/common` (with `manifest/`, `networking/`, `protocol/`, `security/`, `storage/`, `transfer/` folders), plus `src/server`; applications live in `apps/client`, `apps/server`, `apps/api` and `apps/dashboard`; tests in `tests/{common,client,server,api}`; the course project moved to `legacy/cn-project`. No behavior change.
- Documentation baseline: added `docs/ENDGAME-PLAN.md` (verified inventory, baseline build/test results, phased plan) and `docs/decision.md` (product direction, decision register, open decisions).
- README and production readiness checklist now reflect verified behavior; earlier claims of SQLite persistence, networked transfer, a running server, and completed sprints were removed.

### Removed
- Repository cleanup: duplicate Docker/compose files with wrong binary paths, unused `.env.example`, GitHub issue/PR templates, governance boilerplate (`AUTHORS.md`, `CITATION.cff`, `CODE_OF_CONDUCT.md`, `SUPPORT.md`), `AGENT.md`, and outdated or duplicated docs (PRD, runbook, self-hosting guide, readiness checklist, OpenAPI draft, dependency policy/SBOM, standards, testing, legacy analysis, scheduler/integrity/checkpoint design notes, ADR folder). Useful content was folded into `README.md`, `docs/design/STORAGE.md`, `docs/decision.md`, and `THIRD_PARTY_NOTICES.md`.
- Dead code: empty `core.cpp`, unused scheduler `transition_state`/`renew_lease`/`lifecycle_state_to_string`, unused DB-level leasing, hardcoded API endpoints, and placeholder dashboard type tests.
- Superseded or inaccurate docs: `docs/planning/ROADMAP.md`, `docs/protocol/SPECIFICATION.md` (draft conflicting with the implemented codec), `docs/security/FINAL-SECURITY-REVIEW.md`, `docs/deployment/DEPLOYMENT-VERIFICATION.md`, `docs/deployment/DEPLOYMENT.md` (duplicate of `SELF_HOSTED.md`); `docs/design/checkpointing.md` merged into `CHECKPOINT_RESUME.md`.
