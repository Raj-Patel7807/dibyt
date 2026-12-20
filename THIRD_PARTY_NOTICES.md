# Third-Party Notices

## Dependencies

| Component | Version | License | Use |
|---|---|---|---|
| SQLite amalgamation | 3.55.0 | Public domain | Agent-local state store. Fetched by CMake from a pinned URL and verified by SHA3-256; not redistributed in this repository. |
| nlohmann/json | 3.11.3 | MIT | Parses cloud API replies in the agent. Fetched by CMake from a pinned URL and verified by SHA-256; not redistributed in this repository. |
| OpenSSL | 3.x (system library) | Apache-2.0 | TLS 1.3 for data-plane and cloud connections. Linked from the operating system; the `.deb` depends on `libssl3`. |
| Cloud npm packages (`pg` and dev tools) | see `apps/cloud/package.json` | MIT and compatible | Cloud control plane runtime and tests |
| Dashboard npm packages | see `apps/dashboard/package.json` | MIT and compatible | Web dashboard build and tests |
| Archivo font (variable, weight and width) | 5.3.1 (`@fontsource-variable/archivo`) | OFL-1.1 | Dashboard and share page text. Redistributed in `apps/dashboard/public/assets/` with its license, `archivo-LICENSE.txt` |

## Historical academic material

`legacy/cn-project/` preserves the IT305 Socket Programming course project (Groups 056 & 069,
PG28) that preceded Dibyt: four client/server stages, benchmark results, and the final report.

- The material was co-authored by the project owner and group members. It is **not** relicensed under
  Apache-2.0 without agreement from all contributors.
- Files are kept verbatim for provenance. The final report contains student details and is excluded
  from any relicensing.
- Dibyt's own code and documentation (everything outside `legacy/`) are Apache-2.0.
