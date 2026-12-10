# Dibyt — Move data. Recover by design.

[![License](https://img.shields.io/badge/license-Apache--2.0-blue.svg)](LICENSE)
[![C++ Standard](https://img.shields.io/badge/C%2B%2B-20-blue.svg)](CMakeLists.txt)
[![Status](https://img.shields.io/badge/status-pre--alpha-orange.svg)](docs/ENDGAME-PLAN.md)

Dibyt is a local-first file distribution system written in C++20. A publisher's local Dibyt agent
scans, hashes, and serves a collection; recipients download it through their own agent with parallel
streams, checkpoints, resume, and SHA-256 verification. An optional cloud control plane will manage
accounts, devices, share links, transfer history, and remote controls. It stores metadata only, never
file contents.

> **Status: pre-alpha.** The core libraries (manifest scanning, SHA-256, frame codec, staging and
> atomic finalization, lease scheduler, SQLite state with crash recovery) are implemented and tested.
> Networked transfer, the server daemon, the HTTP API, and the cloud control plane are **not implemented yet**.
> See the [Endgame Plan](docs/ENDGAME-PLAN.md) for the verified inventory and roadmap, and the
> [Decision Log](docs/decision.md) for product direction.

---

## What works today

| Feature | State |
|---|---|
| Collection scan with path sanitization and SHA-256 manifest | Implemented |
| Contract v1: IDs, transfer and command state machines, error codes ([spec](docs/architecture/CONTRACTS.md)) | Implemented in C++ and TypeScript, tested against `contracts/v1/contract.json` |
| Binary frame codec (24-byte header, CRC32, 16 MiB payload cap) | Implemented |
| Staging with SHA-256 verification and atomic rename | Implemented |
| Local state in SQLite (transfers, tasks, checkpoints, leases) with migrations and crash recovery | Implemented |
| Parallel transfer engine | Local directory copy only (no network yet) |
| TCP socket layer | Library only, loopback tested; not used by the apps |
| `dibyt-server`, REST API, dashboard | Placeholders; no running HTTP or TCP service |
| Cloud accounts, devices, share links, remote commands | Not started |

## Build and test

Prerequisites: a C++20 compiler (GCC 12+ or Clang 14+), CMake 3.22+, Ninja or Make. The first
configure downloads the pinned SQLite amalgamation (see [STORAGE.md](docs/design/STORAGE.md)).

```bash
cmake -B build -G Ninja -DCMAKE_BUILD_TYPE=Release -DDIBYT_BUILD_TESTS=ON
cmake --build build
ctest --test-dir build --output-on-failure
./build/benchmark_runner      # local disk-to-disk benchmark, not network throughput
```

Dashboard:

```bash
npm --prefix apps/dibyt-dashboard ci
npm --prefix apps/dibyt-dashboard run lint
npm --prefix apps/dibyt-dashboard run test
npm --prefix apps/dibyt-dashboard run build
```

## CLI (current behavior)

```bash
# Scan a directory and print a collection summary (nothing is persisted or served yet)
dibyt publish --path /path/to/data --name dataset_01 [--json]

# Copy a local directory with parallel workers and SHA-256 verification
dibyt fetch --path /path/to/source --dest /path/to/downloads --workers 4 [--overwrite] [--json]

# Placeholder: always reports idle
dibyt status [--json]
```

Remote fetch, share links, and pause/resume are planned; see the [Endgame Plan](docs/ENDGAME-PLAN.md).

## Architecture

- **Control plane** (HTTP/JSON): accounts, devices, collection and transfer metadata, commands, and
  activity. Website commands stay *pending* until the relevant agent acknowledges them.
- **Data plane** (Dibyt TCP framing protocol): file bytes, preferably directly between authorized
  devices. Only manifest-backed, authorized collection files are served.
- **Local agent** (C++): scanning, hashing, transfer, verification, checkpoints, recovery, and
  execution of authorized commands. Self-hosted use works without a cloud account.

Details: [Architecture](docs/architecture/ARCHITECTURE.md) (target design),
[Protocol](docs/protocol/PROTOCOL.md), [Decision Log](docs/decision.md).

## Documentation

- [Endgame Plan](docs/ENDGAME-PLAN.md) — verified inventory, baseline results, phases
- [Decision Log](docs/decision.md) — product direction and open decisions
- [Architecture](docs/architecture/ARCHITECTURE.md) and [Contracts v1](docs/architecture/CONTRACTS.md)
- [Product Requirements](docs/product/PRD.md)
- [Protocol Specification](docs/protocol/PROTOCOL.md)
- [Threat Model](docs/security/THREAT_MODEL.md)
- [Testing](docs/development/TESTING.md)
- [Production Readiness Checklist](docs/operations/PRODUCTION-READINESS-CHECKLIST.md)
- [Academic predecessor analysis](docs/design/LEGACY_ANALYSIS.md) and
  [archive catalog](legacy/academic/cn-project/INDEX.md)

## License

- Dibyt source code and documentation are released under the **Apache License, Version 2.0**. See
  [LICENSE](LICENSE) and [NOTICE](NOTICE).
- Historical coursework in `legacy/academic/cn-project/` is preserved for academic attribution. See
  [THIRD_PARTY_NOTICES.md](THIRD_PARTY_NOTICES.md).
