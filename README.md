# sitometron

Sitometron is a cross-platform controller for admitting, scheduling, supervising, and observing
trusted local compute applications. It is designed as an application-agnostic control plane and
keeps computation graphs, parameter interpretation, and artifact payloads outside its core.

The project is in its bootstrap phase. No production API or compatibility guarantee exists yet.

## Design boundaries

`sitometron_core` is a C++20 dependency-minimal domain library under Accepted
[ADR-0004](docs/adr/0004-allow-explicit-core-dependencies.md). Its implemented closed allowlist
permits nlohmann/json, Boost.UUID, and Boost.Hash2 behind Sitometron-owned public types, plus the
private synchronization facilities approved by
[ADR-0003](docs/adr/0003-define-single-state-writer-ingress-contract.md). The five active
`NFR-005` checks reject unapproved headers, targets, includes, private links, and public dependency
or concurrency leakage on Linux and Windows. HTTP, Sitos, Zenoh, Holoscan, Python, logging
backends, hardware-topology libraries, and platform process APIs remain in adapters composed only
by `sitometrond`.

See:

- [Overview](docs/00_overview.md)
- [Requirements](docs/01_requirements.md)
- [Architecture](docs/02_architecture.md)
- [Core contracts](docs/03_core_contracts.md)
- [Build and test](docs/06_build_test_packaging.md)
- [Issue breakdown](docs/07_issue_breakdown.md)
- [Contract Registry](docs/08_contract_registry.md)
- [Dependency policy](docs/09_dependency_policy.md)
- [ADR process](docs/10_adr_process.md)
- [Clean-room policy](docs/clean-room-policy.md)
- [Development workflow](docs/development_workflow.md)

## Build

Supported host prerequisites:

- Linux/WSL: Bash, Git, CMake 3.28+, Ninja, GCC/G++, curl, zip/unzip, and tar.
- Native Windows: PowerShell 7.3+, Git, CMake 3.28+, Ninja, and an initialized x64 MSVC Developer PowerShell with `cl.exe`.

The wrapper owns the pinned vcpkg checkout and manifest provisioning; no pre-provisioned checkout is required. Use the canonical, fail-fast bootstrap from the repository root. It reads the independent lowercase
vcpkg tool pin in `tools/vcpkg-tool-commit.txt`, uses the official
`https://github.com/microsoft/vcpkg.git` origin, provisions outside project CMake, and runs the
matching configure, build, and full CTest presets:

```sh
./bootstrap.sh
```

```powershell
.\bootstrap.ps1
```

Linux uses `.cache/vcpkg/x64-linux`, `build/vcpkg-installed/x64-linux`, `build/dev-linux`, and
`build/bootstrap-locks/x64-linux.lock`. Windows uses `.cache/vcpkg/x64-windows`,
`build/vcpkg-installed/x64-windows`, `build/dev-windows`, and
`build/bootstrap-locks/x64-windows.lock`. First runs may
use the network for clone, vcpkg bootstrap, pinned port sources, caches, or proxies; diagnostics
never print credential-bearing values. Warm runs reprovision explicitly and never repair, reset,
clean, or delete an existing checkout. Native Windows requires PowerShell 7.3+ in an initialized
x64 MSVC Developer PowerShell. See the [build and test specification](docs/06_build_test_packaging.md).

For manual Linux verification after provisioning `build/vcpkg-installed/x64-linux`:

```sh
cmake --preset dev-linux \
  -DCMAKE_TOOLCHAIN_FILE="$VCPKG_ROOT/scripts/buildsystems/vcpkg.cmake" \
  -DVCPKG_TARGET_TRIPLET=x64-linux \
  -DVCPKG_INSTALLED_DIR="$PWD/build/vcpkg-installed/x64-linux" \
  -DVCPKG_MANIFEST_INSTALL=OFF \
  -DVCPKG_APPLOCAL_DEPS=OFF
cmake --build --preset dev-linux
ctest --preset dev-linux
```

For manual Windows verification after provisioning `build/vcpkg-installed/x64-windows`:

```powershell
cmake --preset dev-windows `
  -DCMAKE_TOOLCHAIN_FILE="$env:VCPKG_ROOT/scripts/buildsystems/vcpkg.cmake" `
  -DVCPKG_TARGET_TRIPLET=x64-windows `
  -DVCPKG_INSTALLED_DIR="$PWD/build/vcpkg-installed/x64-windows" `
  -DVCPKG_MANIFEST_INSTALL=OFF `
  -DVCPKG_APPLOCAL_DEPS=OFF
cmake --build --preset dev-windows
ctest --preset dev-windows
```

See [the build and test specification](docs/06_build_test_packaging.md) and
[dependency policy](docs/09_dependency_policy.md) for the acquisition boundary, pin distinction,
and CI-equivalent evidence.
In-source builds are rejected.

## Daemon configuration

When HTTP is enabled, `sitometrond` requires a Journal directory and serves External REST v1 on a
loopback address. The adapter serves the create, read, list, and cancel Job routes with strict JSON
validation and committed-state responses. With `--applications PATH`, the daemon loads the
[ADR-0015](docs/adr/0015-register-applications-with-a-verified-registry-file.md) registry once at
startup and verifies every executable's declared SHA-256 before opening a listener. A successful create
for a verified identifier returns `202` only after `job_created` commits. Without the option, or with an
empty `applications` array, the registered set is empty and a valid create returns
`422 job/unknown_application` before ingress, even while admission is closed. Registration changes
only that lookup: routing, media type, size, JSON, and request-validation errors retain their order.

Issue #141 starts the registered executable as one local process under ADR-0016. Issue #147
implements [Worker HTTP v1](schemas/openapi/worker-v1.openapi.json) under ADR-0017. Set
`--worker-listen ADDRESS:PORT` to enable its separate loopback listener and I/O thread. Port `0`
selects a free port. Each child receives the bound `SITOMETRON_WORKER_ENDPOINT` in its environment;
a Worker reports `running` and repeats the identical terminal report until it is acknowledged,
it receives a final response (a `4xx` other than `408`), or a cooperative stop ends repetition
([ADR-0017 Section 9](docs/adr/0017-let-a-worker-report-over-loopback-http-and-repeat-until-acknowledged.md#9-what-a-worker-must-do)).
Use the same fixed endpoint across restarts if a surviving Worker must be able to reconnect. The
listener has no credentials, so every local process that can reach it is trusted.

Without `--worker-listen`, there is no Worker listener and the child inherits any existing
`SITOMETRON_WORKER_ENDPOINT`; unset it for protocol-less operation. A protocol-less child that
exits while still `preparing` ends the Job `failed`, with exit and cleanup recorded. A process
that exits after cancel keeps the latched `cancelled` outcome. The timer port (#128) is not yet
implemented, so no preparation timeout fires. A process that never reports `running` or that
reports a terminal outcome but does not exit keeps its Job resident until the process exits, by
itself or after a stop. On Linux a process ignoring SIGTERM after cancel can stay in `stopping`
until daemon shutdown force-stops it. External REST v1 has no terminate
route. Gate #123 owns the end-to-end path. Unresolved Jobs after restart still close admission
(`OPS-004`). Executable digests are verified only at startup; stops target only the created
process, never its descendants.

```sh
build/dev-linux/sitometrond --journal /path/to/journal \
  --listen 127.0.0.1:8080 --cancel-principal local-operator --max-jobs 32
```

Options are strict: unknown, repeated, missing, or malformed values refuse startup. The defaults
and bounds are those of Issue #105, plus the registry option implemented by Issue #134:

- `--listen ADDRESS:PORT`: `127.0.0.1:8080`; loopback only, port `0` permits an ephemeral port;
- `--worker-listen ADDRESS:PORT`: optional loopback-only Worker listener; no default, port `0` permits an ephemeral port;
- `--journal DIR`: required and has no default;
- `--applications PATH`: optional UTF-8 JSON registry; absent means no registered Applications.
  PATH uses the same native path encoding as `--journal`; `executable` values are UTF-8.
- `--cancel-principal NAME`: `local-operator`, 1–256 visible ASCII characters;
- `--max-jobs N`: 32, range 1–1024;
- `--target-limit BYTES`: 8192, range 2048–65536;
- `--header-limit BYTES`: 16384, range 8192–262144;
- `--body-limit BYTES`: 65536, range 4096–1048576;
- `--header-timeout-ms N` and `--body-timeout-ms N`: 5000 each, range 1–60000.

The registry format and shared vectors are under `schemas/application-registry/v1/`. Registry
files are capped at 1 MiB and must satisfy every ADR-0015 byte/field rule. Executable paths must be
absolute on the host and name readable regular files after following symbolic links. Missing or
invalid files, duplicate identifiers, or digest mismatches refuse startup with status `1` and a
standard-error reason (including the entry for an entry fault); repeated/empty startup options
are command-line errors with status `2`. Registry changes require a restart. Verification is at
startup only, not a guarantee against later executable replacement. The HTTP-off executable is
unchanged and reads no startup options.

The combined raw request cap is `header-limit + body-limit + 4096` bytes, including chunk framing
but excluding skipped leading empty lines.
It is checked only after route, method, and media type so it cannot change their refusal order.

## License

Apache License 2.0. See [LICENSE](LICENSE).
