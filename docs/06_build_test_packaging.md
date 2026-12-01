# Build, test, and packaging

## 1. Build baseline

Sitometron requires CMake 3.28 or later, Ninja, and a C++20 compiler. Supported bootstrap compiler
lanes are GCC on Ubuntu 24.04 and MSVC on Windows. In-source builds are rejected.

Developer presets:

```text
dev-linux
dev-windows
release
asan-ubsan
tsan
```

Issues #105 and #106 enable and qualify the production External REST v1 adapter: the
`sitometron_http` target, on by default, builds `src/http/http_server.cpp` and serves the Phase 1
routes that this document's `API` rows name. Issue #134 implements optional startup registration
from an ADR-0015-verified file. Without `--applications`, production still registers no Application;
with it, a registered create can commit and return `202`. Contract tests also compose the shared
production Backend with test-only identifiers. Owner decision A of 2026-10-24 is implemented as
one independent I/O thread for External REST and one independent I/O thread for Worker HTTP v1.
Both listeners submit to the one shared writer.
A handler waits synchronously only for the completion of its own request after the writer admits it,
including the earlier writer turns ahead of that request; it does not wait for another Job to finish.
An answer decided from the committed snapshot waits for no writer turn, and a terminal report never
waits for acknowledgment authorization. Every ingress-admitted cancel still reaches its own
completion, including unknown and resolved-replay Jobs (one reducer-rejection turn), and a
committing create reaches it in production as well. ADR-0015 Section 6 retains this model, and
Accepted ADR-0017 applies the same per-listener model to Worker HTTP v1.
Issue #141 starts the registered executable as one local process under ADR-0016. Issue #147
implements Worker HTTP v1 under ADR-0017. `--worker-listen ADDRESS:PORT` enables its own loopback
listener. The daemon binds it before building the runner, then starts listening before External REST.
The runner passes the canonical bound `SITOMETRON_WORKER_ENDPOINT` to each process, overriding any
inherited value. A Worker reports `running` and repeats the identical terminal report until it is
acknowledged, it receives a final response (a `4xx` other than `408`), or a cooperative stop ends
repetition ([ADR-0017 Section 9](adr/0017-let-a-worker-report-over-loopback-http-and-repeat-until-acknowledged.md#9-what-a-worker-must-do)).
The two listeners still share one writer. Without the option the daemon adds no endpoint and the
process inherits the daemon's environment. A protocol-less child exiting while still `preparing`
ends the Job `failed`, with exit confirmation and cleanup recorded. A child that exits after
cancel keeps the latched `cancelled` outcome.

The timer port (#128) does not exist yet, so no preparation timeout fires. A live process that
reports nothing keeps the Job in `preparing` until it reports or the Job is stopped. A terminal
report alone does not close the Job: the process still has to exit, by itself or after a stop.
On Linux, a process that ignores SIGTERM after cancel stays in `stopping` until shutdown force-stops it.
External REST v1 has no terminate route. Gate #123 owns the end-to-end path. Unresolved Jobs after
restart still close admission (`OPS-004`). Executable digests are verified only at startup, not
again at launch; stops target only the created process, never its descendants.
On Linux, `sitometrond` refuses startup before listening if `SIGCHLD` is ignored or
`SA_NOCLDWAIT` is set, without changing any process-wide signal disposition (Issue #141).
Linux children inherit only descriptors 0, 1 and 2: spawn file actions close descriptors from 3
upward in the child; a libc without `posix_spawn_file_actions_addclosefrom_np` refuses runner
startup rather than enumerating descriptors in the multithreaded parent.
The other adapter options remain disabled because their dependencies are not in the manifest.
See [the dependency policy](09_dependency_policy.md).

## 2. C++ style and analysis

Project C++ follows Google C++ Style with a 100-column limit. `.clang-format` is authoritative.
Project code compiles with warnings as errors; third-party code does not inherit project warnings.

Phase 0A PR CI requires:

- Linux configure, build, and CTest;
- Windows configure, build, and CTest;
- pinned development-time Draft 2020-12 schema-tooling tests on Linux and Windows;
- clang-format dry-run;
- clang-tidy 18.1.3 with warnings treated as errors on the frozen tracked translation units;
- Linux ASan/UBSan with the same CTest name set as `dev-linux`;
- pinned Gitleaks 8.30.1 secret scanning of the exact event head on Linux;
- repository-relative link and repository governance validation on Linux and Windows;
- positive and negative core dependency-isolation checks.

The Linux clang-tidy step resolves the absolute `clang-tidy-18` application and runs the
standard-library-only `tools/run_clang_tidy.py` helper against
`build/dev-linux/compile_commands.json`. The helper intersects tracked `apps/**/*.cpp`,
`src/**/*.cpp`, and `tests/**/*.cpp` files with that database, requires the enumerated 47-source set (Issue #147) and
LLVM 18.1.3, and fails on diagnostics, tool errors, missing inputs, or selection drift.

The sanitizer step reuses the separately provisioned x64-linux dependency installation, configures
the existing `asan-ubsan` preset with manifest and applocal acquisition disabled, and requires exact
CTest-name parity with the enumerated 196-test `dev-linux` suite. It runs without suppressions using
`ASAN_OPTIONS=detect_leaks=1:halt_on_error=1:abort_on_error=1` and
`UBSAN_OPTIONS=halt_on_error=1:print_stacktrace=1`.

The Linux secret-scan step checks out the exact pull-request head or push head a second time
without persisted credentials and runs the standard-library-only `tools/run_secret_scan.py` helper
against it. The helper asserts that `HEAD` equals the event-selected commit, materializes only
tracked regular-file blobs (modes `100644`/`100755`) into a run-owned tree, and validates the
repository-owned pins `tools/gitleaks-tool-version.txt` and `tools/gitleaks-linux-x64.sha256`
plus `.gitleaks.toml` from that tree. `tools/acquire_gitleaks.py` then downloads the official
Gitleaks 8.30.1 Linux x64 archive through at most two HTTPS redirects on `github.com` and
`release-assets.githubusercontent.com`, verifies the SHA-256 pin, inspects raw tar headers,
extracts only the `gitleaks` executable into the run-owned directory, and requires the reported
version to equal the pin. Every invocation uses `gitleaks dir` with `--no-banner`, `--no-color`,
`--redact=100`, `--ignore-gitleaks-allow`, an explicit empty run-owned ignore file, the
materialized configuration, and `--exit-code 1`. Before the repository scan, ephemeral probes
built outside Git require the synthetic canary to exit `1`, a one-character near-match to exit
`0`, an inline `gitleaks:allow` canary to exit `1`, and a canary whose fingerprint is listed in a
`.gitleaksignore` at the process working directory to exit `1`. Gitleaks 8.30.1 still honors a
`.gitleaksignore` at the scanned tree root even when an explicit ignore path is given, so the helper
fails closed when any tracked path is named `.gitleaksignore`; the materialized tree therefore
never contains one. Repository exit `0` is clean, exit `1` is a finding, and any other exit or
process-start failure is a tool failure; the helper returns `0`, `1`, or `2` respectively, prints
only bounded stage/category lines, writes no report, and removes every run-owned file. The
configuration extends the built-in rules with exactly one canary rule and permits no allowlist or
other suppression; any exception requires an owner re-freeze.

`tools/check_relative_links.py` validates every repository-relative Markdown link and anchor in the
tracked Markdown files without network access. It ignores exactly the `http`, `https`, and `mailto`
schemes and fails closed on every other scheme, on any query in a local target, and on malformed or
ambiguous percent-escapes, encoded separators, control characters, backslashes, drive or UNC forms,
and `.`/`..` escapes. Paths resolve against Git-tracked entries, so repository spelling stays
case-sensitive on Windows; a directory link needs an exact tracked directory, a trailing `/`, and no
fragment, and no implicit README or index resolution occurs. Anchors come only from ATX headings:
the validator removes an optional closing `#` run, replaces links and images with their visible
label, strips HTML tags, unescapes entities, drops backtick and emphasis delimiters, normalizes to
NFC, casefolds, maps each whitespace run to one `-`, keeps Unicode letters, numbers, and marks plus
`-` and `_`, and appends `-1`, `-2`, and so on to later collisions. Setext headings and raw HTML
`id`/`name` anchors are not anchor sources, and fenced-code contents are ignored.

The development-only `docs` dependency group supplies `markdown-it-py` in CommonMark mode for
block and inline structure. Code spans are bounded by their containing block; link titles are not
rescanned as Markdown. Fenced and indented code, and raw HTML blocks, are not Markdown link sources;
HTML attributes are not crawled. Inline links, images, autolinks, and references are checked, including
unused or duplicate definitions. URLs reach repository policy without normalization or scheme
filtering; character escapes in destinations are not silently rewritten into another tracked path.
Undefined full/collapsed references and malformed definition candidates fail closed; undefined
shortcut labels remain text. Labels nest at most eight levels, inline bare destinations at most seven
parenthesis levels, and exceeding the parser's structural nesting limit is a validation error.
The existing ATX slug, path, and governance policies remain repository-owned.

`tools/check_repository_governance.py` validates repository-owned governance invariants only: the
ADR status vocabulary with its core metadata sections and decision date, the independent Contract
Registry maturity and implementation vocabularies, an Accepted ADR authority on every Normative row,
a traceable Issue or design authority on every Planned-maturity row, an authority link in every
Planned-not-normative banner, and the fields the Issue forms and pull-request template must declare
as required. It is a bounded repository-format parser rather than a general YAML implementation: it
requires LF-normalized UTF-8 issue-form text, unique expected `id`/label blocks, and `required: true`
in the correct validation or checkbox block. Actual Issue completeness, clean-room provenance, owner
decisions, current-head authorization, and Gate evidence remain human and provider review evidence;
CI never calls a GitHub API to infer them.

Later Gate Issues own the remaining qualification lanes.

## 3. Test policy

Production behavior follows RED, GREEN, REFACTOR. Intentional RED commits are permitted only in a
feature branch and must contain the expected acceptance or reproduction-test failure. A GREEN commit
must follow before merge.

Unit tests are deterministic. Use fake clocks, deterministic UUID generation, fake Journal and
ApplicationRunner ports, and explicit event injection. Do not use real sleeps to establish ordering.

CTest `in_source_build_rejected` qualifies the top-level CMake guard in a run-owned fixture without
configuring the source checkout. CTest `unit_tests_reject_real_sleep` fail-closed enumerates tracked
`tests/unit/**/*.cpp`, `tests/support/**/*.{cpp,hpp}`, and `tests/tooling/**/*.{sh,ps1,py}` files
through Git. It rejects the frozen C/C++, PowerShell, shell, and Python sleep tokens in normalized
raw text, including comments and strings, and self-qualifies negative and benign fixtures.

Development-time Python checks run with Python 3.12.13 and dependencies frozen by `uv.lock`:

```text
uv sync --frozen --only-group schema --only-group docs
uv run --frozen --no-build --only-group schema --only-group docs python -m unittest discover -s tests/tooling -p 'test_*.py' -v
uv run --frozen --no-build --only-group schema python tools/validate_core_contract.py
uv run --frozen --no-build --only-group schema python tools/validate_supervisor_contract.py
uv run --frozen --no-build --only-group docs python tools/check_relative_links.py
uv run --frozen --no-build --only-group docs python tools/check_repository_governance.py
```

`tools/json_schema_validator.py` checks Draft 2020-12 schema definitions, an explicit local-only
schema registry, local reference resolution, known formats, and instances.
`tools/validate_core_contract.py` applies it to every core schema plus the contract and vector
documents. Contract-specific checks remain in their own validators; generic JSON Schema validation
does not interpret project extension keywords.

The same `unittest` discovery runs the network-free contract tests for `tools/run_clang_tidy.py`,
`tools/acquire_gitleaks.py`, `tools/run_secret_scan.py`, `tools/check_relative_links.py`, and
`tools/check_repository_governance.py` on Linux and native Windows. Those
tests inject HTTP, subprocess, and filesystem seams and never download a tool or scan real
history.

## 4. Requirement-to-test mapping

Each normative Requirement ID maps directly to required test or check names. Test implementations
may iterate internal machine-readable vectors without creating a second stable fixture-ID registry.

| Requirement | Required tests or checks | Status |
|---|---|---|
| `NFR-001` | CI jobs `linux`, `windows` | Active |
| `NFR-002` | Legacy check names retired by Issue #17; standard-header enforcement continues under `NFR-005` | Requirement Superseded |
| `NFR-003` | CI jobs `linux`, `windows`; CTest `in_source_build_rejected` | Active |
| `NFR-004` | CTests `sitometron_core_tests`, `core_port_fake_contracts`, `job_fake_effect_observation`, `unit_tests_reject_real_sleep`; C++ test `job_successful_lifecycle_slice` | Active |
| `NFR-005` | CTests `core_dependency_allowlist` (including the reviewed standard-header allowlist), `core_dependency_rejects_unapproved_target`, `core_dependency_rejects_unapproved_private_include`, `core_public_api_dependency_isolation`, `core_dependency_api_smoke`; CI jobs `linux`, `windows` | Normative under Accepted ADR-0004; implemented by Issue #17 |
| `JOB-001` | CTest `core_job_contract`; C++ test `job_closed_state_set` | Active |
| `JOB-002` | CTest `core_job_contract`; C++ tests `job_state_event_vectors`, `job_command_vectors` | Active |
| `JOB-003` | C++ test `job_first_cause_vectors` | Active |
| `JOB-004` | C++ test `job_finalization_vectors` | Active |
| `JOB-005` | C++ test `job_timeout_vectors` | Active |
| `JOB-006` | C++ test `job_late_cleanup_vectors` | Active |
| `JOB-007` | C++ test `job_ordering_vectors` | Active |
| `JOB-008` | C++ tests `job_ingress_linearization_order`, `job_ingress_single_writer`, `job_ingress_source_classification`, `job_ingress_capacity_and_reserve`, `job_ingress_coalescing`, `job_ingress_fail_closed`, `job_create_returns_identity`, `job_ingress_completion_await` | Normative under Accepted ADR-0003; implementation checks active under Issue #12 and deterministic adverse/race qualification active under Issue #13; creation identity and the completion wait active under Issue #80; ADR-0014 retirement/reserve changes active under Issue #120 (`OPS-006`) |
| `JOB-009` | CTests `core_supervisor_decision_contract`, `core_supervisor_decision_complete`; C++ tests `job_supervisor_drives_to_cleanup`, `job_supervisor_overtakes`, `job_supervisor_rejection_rederives`, `job_supervisor_ingress_results`, `job_supervisor_no_writer_reentry` | Active under Accepted ADR-0012 under Issue #104; implemented and activated by Issue #133 |
| `ID-001` | CTests `identity_uuidv7_canonical`, `identity_uuidv7_monotonic_burst`, `identity_uuidv4_canonical`, `identity_stable_id_grammar`, `identity_never_repeats_within_instance`, `identity_source_never_exhausted`, `clock_recorded_at_rfc3339`, `clock_monotonic_instant`, `identity_dependency_allowlist`, `identity_public_api_isolation`, `identity_source_reads_no_other_clock_or_entropy`, `identity_seed_failure_refuses_startup`, `sitometrond_composes_production_identity` | Active under Accepted ADR-0013 under Issue #102; implemented and activated by Issue #115 |
| `APP-001` | CTests `registry_schema_vectors`, `registry_startup_refuses_invalid`, `registry_bundle_digest_verified`, `registry_absent_keeps_empty_set`, `rest_v1_sitometrond_options` (extended with repeated and empty `--applications`), `rest_v1_registered_application_creates`, `registry_launch_identity_from_entry`, `registry_dependency_allowlist`, `registry_public_api_isolation`; the schema half of `registry_schema_vectors` also runs via `tools/validate_application_registry.py` in the Linux and Windows CI step "Validate Application registry" | Active under Accepted ADR-0015; registry loading and verification implemented by Issue #134, launch identity implemented and activated by Issue #133 |
| `WRK-001` | CTests `process_launch_observed_after_start`, `process_failed_start_reports_failed`, `process_exit_confirmed_mode`, `process_stop_before_start_skips_launch`, `process_stop_delivery`, `process_handoff_bounded`, `process_normal_full_waits`, `process_exit_reported_after_rejected_observation`, `process_reaped_after_failure`, `process_dependency_allowlist`, `process_public_api_isolation`, `rest_v1_protocol_less_process_fails` | Active under Issue #141, implementing Accepted ADR-0016 under Issue #126 after Issue #133 |
| `WRK-002` | CTests `worker_v1_listener_loopback_only`, `worker_v1_endpoint_in_environment`, `worker_v1_running_after_launch_observed`, `worker_v1_outcome_recorded_then_acknowledged`, `worker_v1_repetition_answered_from_binding`, `worker_v1_conflicting_report_refused`, `worker_v1_identity_mismatch_refused`, `worker_v1_report_after_exit_refused`, `worker_v1_job_not_resident`, `worker_v1_not_ready_and_busy`, `worker_v1_listener_has_its_own_thread`, `worker_v1_request_rules`, `worker_v1_error_envelope_and_codes`, `worker_v1_openapi_contract`, `rest_v1_worker_job_succeeds` | Active in HTTP-enabled builds under Accepted ADR-0017 (Issue #127); routes and checks implemented by Issue #147 |
| `OPS-006` | C++ tests `job_retirement_oldest_closed_first`, `job_retirement_requires_closed`, `job_retirement_not_under_free_slot`, `job_retirement_resets_slot`, `job_retirement_stale_timer_rejected`, `job_retirement_late_fact_absent`, `job_trace_ring_wraps`; CTests `journal_replay_retires_like_writer`, `journal_replay_capacity_after_retirement`, `rest_v1_retired_job_absent`, `rest_v1_daemon_outlives_max_jobs` | Active under Accepted ADR-0014 under Issue #103; implemented and activated by Issue #120 |
| `OPS-001` | C++ tests `job_ingress_shutdown_quiescence`, `job_ingress_callback_lifetime`, `job_ingress_readiness_failure` | Normative under Accepted ADR-0003; implementation checks active under Issue #12 and deterministic adverse/race qualification active under Issue #13 |
| `JRN-001` | CTests `core_job_contract`, `job_fake_logical_commit_results`; C++ tests `job_journal_envelope_vectors`, `job_logical_sequence_exhaustion_fail_closed` | Contract, logical fake-result, complete writer-envelope construction, and non-wrapping sequence checks active; physical record encoding is active under `JRN-004` (Issue #57) and segment layout under `JRN-005` (Issue #59) |
| `JRN-002` | C++ test `job_logical_commit_order`; CTest `job_fake_effect_observation`; C++ test `job_physical_disk_sync_order` | Logical commit-before-activation/effect ordering active under Issue #12 and deterministically qualified under Issue #13; physical append/data-sync ordering (`job_physical_disk_sync_order`) active under Issue #59 |
| `JRN-003` | C++ tests `job_rejected_input_no_append`, `job_logical_commit_failure_fail_closed`, `job_physical_commit_failure_fail_closed`; CTest `job_fake_logical_commit_results` | Reducer, fake logical-result, and writer fail-closed reaction checks active with Issue #13 adverse-path qualification; physical commit-failure reaction (`job_physical_commit_failure_fail_closed`) active under Issue #59 |
| `JRN-004` | CTests `journal_record_roundtrip_vectors`, `journal_record_size_bound`, `journal_record_oversize_schema_valid_rejected`, `journal_parser_rejects_noncanonical` | Normative under Accepted ADR-0006 under Issue #51; checks active under Issue #57 |
| `JRN-005` | CTests `job_physical_disk_sync_order`, `journal_segment_creation_durable`, `journal_segment_rotation`, `journal_segment_restart_continues` | Normative under Accepted ADR-0006 under Issue #51; checks active under Issue #59 |
| `JRN-006` | CTests `journal_commit_result_classification`, `journal_adapter_poisoned_after_failure`, `job_physical_commit_failure_fail_closed` | Normative under Accepted ADR-0006 under Issue #51; checks active under Issue #59 |
| `JRN-007` | CTests `journal_directory_exclusive_lock`, `journal_daemon_never_rewrites` | Normative under Accepted ADR-0006 under Issue #51; checks active under Issue #59 |
| `OPS-002` | CTests `journal_startup_torn_tail_refusal`, `journal_startup_corruption_refusal`, `journal_startup_segment_name_mismatch`, `journal_startup_capacity_refusal`, `journal_startup_sequence_exhausted_refusal`, `journal_startup_empty_active_segment` | Normative under Accepted ADR-0006 under Issue #51; checks active under Issue #61 |
| `OPS-003` | CTests `journal_replay_reproduces_vectors`, `journal_replay_dispatches_no_effects`, `journal_replay_sequence_continuation` | Normative under Accepted ADR-0006 under Issue #51; checks active under Issue #61 |
| `OPS-004` | CTests `journal_unresolved_jobs_block_admission`, `journal_resolved_jobs_seed_writer` | Normative under Accepted ADR-0006 under Issue #51; checks active under Issue #64 |
| `OPS-005` | CTests `journal_prune_prefix_only`, `journal_prune_refuses_open_jobs`, `journal_prune_keeps_last_record`, `journal_quarantine_torn_tail`, `journal_maintenance_requires_lock`, `journal_maintenance_faults`, `journal_maintenance_system_file_system` | Normative under Accepted ADR-0006 under Issue #51; checks active under Issue #69 |
| `API-001` | CTests `rest_v1_loopback_only`, `rest_v1_openapi_contract`, `rest_v1_unknown_route_and_method` | Normative under Accepted ADR-0008 under Issue #76; #105 activates loopback and unknown-route/method, #106 activates the OpenAPI contract check |
| `API-002` | CTests `rest_v1_create_commits_before_202`, `rest_v1_create_rejects_unknown_application`, `rest_v1_create_never_waits` | Normative under Accepted ADR-0008 under Issue #76; checks active under Issue #106 |
| `API-003` | CTests `rest_v1_job_resource_from_committed_state`, `rest_v1_list_resident_in_creation_order` | Normative under Accepted ADR-0008 under Issue #76; checks active under Issue #106 |
| `API-004` | CTests `rest_v1_cancel_status_mapping`, `rest_v1_cancel_records_configured_principal` | Normative under Accepted ADR-0008 under Issue #76; checks active under Issue #106 |
| `API-005` | CTests `rest_v1_validation_before_submission`, `rest_v1_error_envelope_and_codes`, `rest_v1_errors_leak_nothing` | Normative under Accepted ADR-0008 under Issue #76; checks active under Issue #106 |
| `API-006` | CTests `rest_v1_health_and_readiness`, `rest_v1_not_ready_refuses_writes` | Normative under Accepted ADR-0008 under Issue #76; health/readiness active under #105 and the distinct readiness-write check active under #106 |
| `API-007` | CTests `rest_v1_malformed_request_refused`, `rest_v1_bare_lf_refused`, `rest_v1_http10_request_answered`, `rest_v1_absolute_form_target`, `rest_v1_targets_without_a_path`, `rest_v1_header_receive_timeout`, `rest_v1_target_too_long`, `rest_v1_headers_too_large`, `rest_v1_unknown_transfer_coding`, `rest_v1_transfer_encoding_with_content_length_refused` (Section 1); `rest_v1_body_bound_after_routing`, `rest_v1_body_receive_timeout` (Section 2); `rest_v1_create_serialized`, `rest_v1_already_pending_is_busy` (Section 3); `rest_v1_query_refused` (Section 4); `rest_v1_create_without_body` (Section 5); `rest_v1_unlisted_methods_refused` (Section 6); `rest_v1_error_details_empty` (Section 7); `rest_v1_json_rejects_raw_nul`, `rest_v1_json_rejects_invalid_utf8`, `rest_v1_json_rejects_trailing_data`, `rest_v1_json_rejects_duplicate_keys_at_any_depth` (Section 8); `rest_v1_registered_application_id_form` (Section 9); `rest_v1_cancel_body` (Section 10) of ADR-0009 | Normative under Accepted ADR-0009 under Issue #86; Issue #105 activates its Section 1, 2, 4, 6, and 7 names; #106 activates the remaining names |

Issue #106 activates the remaining 21 frozen API check names and additionally activates
`rest_v1_json_rejects_leading_bom`, `rest_v1_json_rejects_lone_surrogate`, and
`rest_v1_sitometrond_empty_registry`. All 24 additions have recorded intentional RED before implementation.

Issue #115 activates all thirteen `ID-001` names in HTTP-enabled and HTTP-off builds. Issue #120
activates all eleven `OPS-006` names above, including nine non-REST names in HTTP-off builds.
Issue #134 activates seven APP-001 names and extends the existing options check. Issue #133
activates the seven JOB-009 CTests and APP-001's `registry_launch_identity_from_entry`.
Issue #141 activates all twelve WRK-001 names, including both process boundary scanners and the
production protocol-less-process check. Issue #147 activates all fifteen WRK-002 names alongside
WRK-001, including the successful and failed Worker outcomes through the production composition.
The enumerated current totals are 196 unique HTTP-enabled names, 98 unique HTTP-off names, and
196 ASan/UBSan names. Development and ASan/UBSan name sets match exactly. All thirteen identity
names and all seven supervisor names remain in every configuration. HTTP-off removes only the 98
enumerated HTTP/registry/process checks, including launch identity and all WRK-002 names; it builds
no process target or helper. Local TSan covers Worker checks, process runtime selectors, and the
touched orchestrator/supervisor checks.
These totals come from each built tree's CTest enumeration, not addition-based predictions.
The identity generator, clock, and registered test-only Backend fixtures exercise real values.
Without a registry option, production creates still reach neither identity nor clock. With a
verified registry, a registered production create reaches all three identity operations and the
precommit clock; autonomous resource and launch-intent commits then use that same clock.
Thread-safe forwarding counters remain in the daemon composition.
Formatting/arithmetic/collision vectors use injected inputs without real sleeps. The burst check logs its observed rate and conservative per-microsecond occupancy and asserts
strict increase only when eligible; distinctness is unconditional. The three ID-001 scanner checks use the
workflow's build-metadata validation exception for RED, with positive and planted-rejection controls.

The historical `rest_v1_job_routes_not_ready` selector retains its transport vectors but now
asserts normative Job-route outcomes, not Issue #105's interim blanket `503` response. It remains
distinct from `rest_v1_not_ready_refuses_writes`, which covers registered writes under closed and
failed admission and validates unregistered applications before ingress.

Issue #105 additionally gives each adapter-owned `400 malformed_request` refusal its own CTest entry:

| Adapter-owned refusal | RFC authority | CTest |
|---|---|---|
| A bare LF line ending in the request line, a field line, or the terminating empty line (the adapter does not exercise the RFC 9112 Section 2.2 option to recognize LF alone) | RFC 9112 Section 2.2 | `rest_v1_bare_lf_refused` |
| Invalid request-target form (not origin-form, absolute-form, asterisk-form, or authority-form), or an http or https URI without a host | RFC 9112 Sections 3.1-3.2; RFC 9110 Sections 4.2.1-4.2.2 and 7.1 | `rest_v1_invalid_request_target_refused` |
| CONNECT authority-form with an empty or out-of-range port (port `0` and leading-zero forms are accepted when their numeric value is at most `65535`) | RFC 9110 Section 9.3.6 | `rest_v1_invalid_request_target_refused` |
| Missing Host field in HTTP/1.1 | RFC 9112 Section 3.2 | `rest_v1_missing_host_refused` |
| More than one Host field line | RFC 9112 Section 3.2 | `rest_v1_repeated_host_refused` |
| Host value is not a valid `uri-host [ ":" port ]` value | RFC 9112 Section 3.2; RFC 9110 Section 7.2 | `rest_v1_invalid_host_refused` |
| Transfer-Encoding has a final coding other than `chunked` | RFC 9112 Sections 6.1 and 6.3 | `rest_v1_nonfinal_transfer_coding_refused` |
| `chunked` is repeated inside one Transfer-Encoding field | RFC 9112 Sections 6.1, 6.3, and 7.1 | `rest_v1_repeated_chunked_refused` |
| `chunked` has a transfer parameter | RFC 9112 Section 7.1; RFC 9110 Section 10.1.4 | `rest_v1_chunked_parameters_refused` |
| Transfer-coding or transfer-parameter syntax is invalid (for example a parameter without `=` or a non-tchar byte in a coding); empty list elements are ignored as RFC 9110 Section 5.6.1.2 requires, bounded only by the header limit | RFC 9112 Section 6.1; RFC 9110 Sections 5.6.1.2, 5.6.2, and 10.1.4 | `rest_v1_invalid_transfer_coding_refused` |
| Transfer-Encoding combined with Content-Length | RFC 9112 Sections 6.1 and 6.3 | `rest_v1_transfer_encoding_with_content_length_refused` |
| Transfer-Encoding appears in an HTTP/1.0 request | RFC 9112 Section 6.1 | `rest_v1_http10_transfer_encoding_refused` |
| Obsolete line folding (obs-fold) in a field line | RFC 9112 Section 5.2 | `rest_v1_obs_fold_refused` |

Beast 1.91.0 owns the remaining parser refusals in `rest_v1_malformed_request_refused`, including
invalid request-line syntax, invalid field syntax, and invalid Content-Length syntax or value. The
adapter must not duplicate those cases. After the adapter's checks, it hands Beast a single canonical
`Transfer-Encoding: chunked` line. The adapter-owned list above was established by the RED probe
against the pinned Beast source and header parser behavior; a final report records the exact probe
command and representative output.

Issue #106's JSON tests establish these additional adapter-owned `400 request/malformed_json`
refusals. ADR-0011 Section 2 requires the adapter to close only the pinned library's leniencies:

| Adapter-owned JSON refusal | Authority | CTest |
|---|---|---|
| A raw NUL anywhere in the complete decoded body, including after a valid value | ADR-0009 Section 8; ADR-0011 Section 2 | `rest_v1_json_rejects_raw_nul` |
| Duplicate decoded keys in the same object at any depth, including objects in arrays | ADR-0009 Section 8; ADR-0011 Section 2 | `rest_v1_json_rejects_duplicate_keys_at_any_depth` |
| An initial UTF-8 byte-order mark | ADR-0011 Sections 2 and 4 | `rest_v1_json_rejects_leading_bom` |

The pinned nlohmann-json 3.12.0#2 library owns syntax, invalid UTF-8
(`rest_v1_json_rejects_invalid_utf8`), trailing non-whitespace
(`rest_v1_json_rejects_trailing_data`), and the escaped lone-surrogate narrowing
(`rest_v1_json_rejects_lone_surrogate`, ADR-0011 Section 3). The named
`library-number-overflow-406` vector in `rest_v1_validation_before_submission` maps parse-time
exception 406 for `1e1000` to `400 malformed_json`, like every library parse error; it adds no
adapter number checker. Escaped U+0000 and a BOM inside a string remain valid JSON and reach
validation. The explicit-byte-range probe observed exactly three library-accepted malformed
classes: raw-NUL termination, duplicate keys, and a leading BOM. No custom UTF-8, trailing-data,
or surrogate scanner is authorized by these tests.

Validation, including `422 job/unknown_application`, precedes writer submission even while
admission is closed. A registered create (from a verified production file or a contract fixture)
reaches the writer's `not_ready` or `service_failed` result. `rest_v1_not_ready_refuses_writes` records both arms of that ordering.

A `HEAD` response carries the status and headers of the `GET`-equivalent response and no content
(RFC 9110 Section 9.3.2).

The startup configuration and in-process composed-daemon smoke are covered by
`rest_v1_sitometrond_options`, which also exercises representative unknown, repeated, missing,
malformed, and out-of-range command-line values. The executable entrypoint smoke is
`rest_v1_sitometrond_entrypoint`: malformed options and their documented status `2` run on every
platform; the valid subprocess starts on loopback port `0`, answers health and readiness, and is
stopped with `SIGTERM` on POSIX. Windows runs only the malformed-option portion because the test
has no portable clean console-signal path that also verifies exit status `0`.

Issue #134 implements APP-001's registry loading and verification. Qualification has three
distinct stages. ADR-0015 Section 1 states: "The JSON Schema states both of these rules and every rule of the
table except that `executable` is absolute and that `application_id` is unique; Sitometron-owned
code checks those two"; Section 4 additionally requires owned code to check every schema rule.
Stage A checks schema rules only (types, required/unknown members, counts, Unicode code-point
lengths, identifier/digest forms, and U+0000). CTest `registry_schema_vectors` runs the shared
instances through that production stage alone, through a private seam under `src/registry/`.
The JSON Schema half runs separately as `tools/validate_application_registry.py`, in its own
"Validate Application registry" CI step beside "Validate core contracts" on Linux and Windows;
`tests/tooling/test_application_registry.py` qualifies its positive and negative controls.
Neither project CMake nor runtime invokes Python or uv. Stage B checks unique identifiers and
native absolute paths under `registry_startup_refuses_invalid`; stage C checks real files and
digests under `registry_bundle_digest_verified`. A one-character or maximum-length executable
can be schema/stage-A-valid yet fail B or C: these extrema are never shortened or skipped.
The shared file is read in full, requires minimum inventories of 179 schema and 69 loader-only
rows, and rejects duplicate IDs across both groups. Each ID belongs to exactly one C++ check:
`registry_schema_vectors` consumes the schema group once; `registry_startup_refuses_invalid`
consumes the loader-only group once, including native-path lexical controls without remote I/O.
Each check asserts its executed ID set equals its file group and reports execution counts.
Independent startup companions assert schema-fault diagnostics without re-consuming schema IDs.
The two APP-001 scanners run real-target positive and planted-rejection controls under the
workflow's build-metadata validation exception. Their negative-control driver introduces no third
public CTest name. Issue #133 activates `registry_launch_identity_from_entry`: production creation
retains the verified Application identifier, version, and digest in core-owned launch inputs until
the launch intent commits. Its check compares the committed identity for interleaved entries and
preserves unresolved-replay refusal after a registry change.

Issue #133 implements the private ADR-0012 supervisor and its shared machine-readable decision
vectors. Its fixed resource placeholder uses `kEmptyAllocationId = "empty-allocation"`, schema
`allocation.v1`, version `1`, payload `{}`, and SHA-256
`44136fa355b3678a1146ad16f7e8649e94fb4fc21fe77e8310c060f61caaff8a`.
Release and finalization have no operational work and cannot fail. The Session retainer port only
moves requests into a preallocated `max_jobs + 1` mailbox; a composition-owned producer submits the
matching `session_retained` after handoff, waits for its own completion, and uses the internal
level-triggered normal-capacity wait on `normal_full`. Admission closure stops it; admitted work
drains and the producer is joined before sealing and before destroying its mailbox. It never
re-enters ingress from handoff. The core supervisor also stops at normal-admission closure,
including critical continuations, drains its own completions once, and is joined before sealing.
Per-physical-slot marks, parking and launch ownership reset on retirement, with old completions
accounted separately until taken. A repeated identical rejection stops only that Job and keeps a
bounded private diagnostic, without a service-wide failure latch.

The C++ `core_supervisor_decision_contract` and `core_supervisor_decision_complete` checks read the
same decision vectors as `tools/validate_supervisor_contract.py`. The latter's vector and
completeness checks run as separate pinned-uv CI steps beside core-contract validation on both
platforms, with `--no-build`; neither CMake nor runtime starts Python. Completeness derives the
fixed point from `job_created`, not from the seed list. The reconciled 25 seeds are the 24 accepting
control branches plus ADR-0012 Context's post-finalization success-timeout example. Producer histories
track current one-shot timer registrations and pending Worker delivery identities. Reducer-accepted
but undeliverable overtakes are named individually in the contract and output, never silently
skipped or submitted with forged sources. All vector IDs and generated deliverable overtakes are
consumed exactly once by their C++ checks and execution counts are reported.

Owning design Issues add required test names to this table before production implementation. A test
name may change only with the corresponding Requirement review. A Planned check name is stable even
before its implementation; the owning Gate must record activation evidence before it closes.

## 5. Evidence

A production PR records structured RED evidence and final GREEN commands as required by
[the development workflow](development_workflow.md). Documentation-only changes provide link,
formatting, schema, and workflow validation instead of a RED test.

## 6. Dependency provisioning evidence

The canonical wrappers read the independent lowercase tool pin in
`tools/vcpkg-tool-commit.txt` and validate the official origin and exact clean checkout before
bootstrapping. The tool pin is separate from the manifest `builtin-baseline`; equality is recorded
evidence, not a required invariant. Linux uses `.cache/vcpkg/x64-linux`,
`build/vcpkg-installed/x64-linux`, `build/dev-linux`, and `build/bootstrap-locks/x64-linux.lock`;
Windows uses `.cache/vcpkg/x64-windows`, `build/vcpkg-installed/x64-windows`, `build/dev-windows`,
and `build/bootstrap-locks/x64-windows.lock`. First runs may contact the network for clone, bootstrap, pinned port sources,
configured caches, or proxies. Values that may contain credentials are never printed. Native host prerequisites are Bash/Git/CMake 3.28+/Ninja/GCC/G++/curl/zip/unzip/tar on Linux and PowerShell 7.3+/Git/CMake 3.28+/Ninja plus an initialized x64 MSVC Developer PowerShell on Windows; the Windows wrapper does not require curl or tar.

Each invocation explicitly provisions the manifest, then configures through the existing platform
preset with `CMAKE_TOOLCHAIN_FILE`, `VCPKG_TARGET_TRIPLET`, `VCPKG_INSTALLED_DIR`,
`VCPKG_MANIFEST_INSTALL=OFF`, and `VCPKG_APPLOCAL_DEPS=OFF`. Existing cache identity is checked
before and after configuration. Warm runs are non-destructive and repeat provisioning; failures
are fail-fast and safely retried by rerunning the same command. CI-equivalent means this C++
provision/configure/build/full-CTest path only; schema/core/format/cache/direct-port,
z-applocal, dependency-policy, and other repository evidence remains separate CI responsibility. The filesystem binary cache is
an optional `actions/cache` optimization; its keys include cache format, OS, architecture, triplet,
manifest hash, and runner image identity. A cache miss remains correct.

The direct manifest and closure/license evidence are recorded in
[`dependency_closure.md`](dependency_closure.md). The manifest, immutable baseline, and separately
verified tool checkout are the resolution authority; closure tables are audit evidence and not an
unofficial lock file.

When `SITOMETRON_ENABLE_HTTP=ON`, the dependency integration registers these CTests:
`http_dependency_allowlist`, `http_dependency_rejects_unapproved_include`,
`http_dependency_rejects_unapproved_target`, `http_public_api_dependency_isolation`, and
`http_dependency_api_smoke`. The HTTP checks are conditional on that option; all core dependency
checks remain unconditional. These scanners guard against accidental use of unapproved dependencies rather than deliberate
evasion, require literal `<...>` or `"..."` include directives, reject the dependency root words
`boost` and `nlohmann` outright in public headers, and track unusual directive spellings in
[Issue #100](https://github.com/tetsuh/sitometron/issues/100).

## 7. Packaging

> **Planned, not yet normative:** [Issue #35](https://github.com/tetsuh/sitometron/issues/35)
> tracks assignment of the future Phase 6 release Design Issue and ADR that will own this mechanism.
> Implementers must not treat this outline as a finalized contract.

The bootstrap creates no install package, release tag, or publication workflow. Phase 6 decides the
daemon, C++ SDK, Python SDK, symbols, signing, version coordination, and release automation units.
