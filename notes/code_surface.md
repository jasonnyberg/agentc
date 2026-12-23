# AgentC code surface inventory

Task t_a4c3d9e3. Snapshot of branch `hermes` at f182bee. Paths are relative to the repo root; `file:N` is a line number in the current tree.
Scope: tracked source outside `LocalContext/`, `tests/`, `*/tests/`. Public = installed headers, exported `extern "C"` symbols, executables, scripts, config, env vars. Private class members and `.cpp`-only helpers are not listed.
This is a header/CLI-level survey, not a per-function audit of the ~2.6k-line `edict/edict_vm_core.cpp` or of `alloc.h` internals. The built-in word table was NOT enumerated exhaustively (see section 4).

## 1. Build / packaging

Top level `CMakeLists.txt`: project `AgentC` VERSION 0.1.0, languages CXX and C, C++17 (`CMakeLists.txt:2-6`).
- Option `AGENTC_INSTALL` default ON registers install() rules (`CMakeLists.txt:19`).
- GoogleTest v1.14.0 fetched via URL with SHA256 pin (`CMakeLists.txt:25-28`); `INSTALL_GTEST` forced OFF.
- `add_subdirectory` order: listree (:40), tests (:79), demo (:82), cartographer (:88), extensions (:91), edict (:94), kanren (:97), cpp-agent (:100), treesitter (:103). Library `reflect` (SHARED) = `core/alloc.cpp core/cursor.cpp core/debug.cpp core/root1_resource_broker.cpp` (`CMakeLists.txt:41-51`); links PUBLIC `listree`; headers of `core/*.h` installed to `include/agentc/core`.

Other options and cache vars:
- `AGENTC_ENABLE_TCC` default ON (`edict/CMakeLists.txt:15`).
- `AGENTC_TCC_ROOT` cache path, initialised from the ENV var of the same name (`edict/CMakeLists.txt:16`). Sets `AGENTC_HAVE_TCC` when libtcc is found.
- `AGENTC_WITH_SDL_DEMO` default OFF (`demo/CMakeLists.txt:7`).

Targets (CMake):

| Target | Type | Source dir | Installed |
|---|---|---|---|
| reflect | shared lib | core/ | yes |
| listree | shared lib (`listree/CMakeLists.txt:3`) | listree/ | yes |
| cartographer | shared lib (`cartographer/CMakeLists.txt:9`) | cartographer/ | yes (+ headers) |
| kanren | shared lib (`kanren/CMakeLists.txt:4`) | kanren/ | yes (+ headers) |
| libedict | shared lib (`edict/CMakeLists.txt:91`) | edict/ | yes |
| edict | exe (`edict/CMakeLists.txt:103`) | edict/main.cpp | yes |
| edict_worker_exec | exe (:111) | edict/worker_exec_main.cpp | yes |
| agentc_tcc_worker_exec | exe, only if TCC found (:144) | edict/tcc_worker_exec_main.cpp | yes |
| agentc_treesitter, tree_sitter_edict | shared libs (`treesitter/CMakeLists.txt:16,24`) | treesitter/ | yes |
| agentc_extensions | shared lib (`extensions/CMakeLists.txt:4`) | extensions/ | NOT installed (no install rule) |
| agent_runtime | shared lib (`cpp-agent/CMakeLists.txt:16`) | cpp-agent/runtime | NOT installed |
| cpp-agent | exe (`cpp-agent/CMakeLists.txt:44`) | cpp-agent/main.cpp | NOT installed |
| agent_runtime_mock | shared lib (test, :62) | | no |
| agentmath_poc, agentthreads_poc | test libs (`cartographer/CMakeLists.txt:13-14`) | | no |
| cartographer_parse / _resolve / _dump / _schema_inspect / _resolve_inspect, agentc_visualize | exes (`cartographer/CMakeLists.txt:40-58`) | | NOT installed (install rule covers only the `cartographer` lib target, `:19`) |
| demo_* (11 exes, `demo/CMakeLists.txt:12-42`) | exes | demo/ | no |
| test exes: reflect_tests, listree_tests, cursor_tail_test, edict_tests, splice_test, cartographer_tests, kanren_tests, treesitter_tests, cpp_agent_tests | | | no |

Installed edict headers (`edict/CMakeLists.txt:121-138`): `agentc_root1_primitives.h agentc_tcc_api.h agentc_worker_primitives.h block_accumulator.h edict_compiler.h edict_intern_service.h edict_repl.h edict_types.h edict_vm.h edict_worker_runtime.h pipe_io.h root1_await_scheduler.h static_declaration_image.h static_slot_table_image.h tcc_runtime.h tcc_shared.h`. Treesitter installs only `tree_sitter_bridge.h structural_diff.h knowledge_graph.h` (`treesitter/CMakeLists.txt:50`).
Note: target `tree_sitter_edict` has OUTPUT_NAME `tree-sitter-edict` (`treesitter/CMakeLists.txt:16-20`), so the file is `libtree-sitter-edict.so`, matching the RPM spec (`packaging/agentc-devel.spec:54`). The pkg-config Libs line does not link it.

External dependencies (from CMake):
- asio 1.30.2 (`cpp-agent/CMakeLists.txt:7`, URL fetch, no hash).
- nlohmann/json v3.11.3, single-header URL (`cpp-agent/CMakeLists.txt:10`, `edict/CMakeLists.txt:8`, no hash).
- libcurl (`find_package(CURL REQUIRED)`, `cpp-agent/CMakeLists.txt:14`).
- libclang (`find_library`, `cartographer/CMakeLists.txt:4`).
- libffi via pkg-config (REQUIRED, `cartographer/CMakeLists.txt:7`).
- libtree-sitter (`find_library(TREE_SITTER_LIB tree-sitter)`, `treesitter/CMakeLists.txt:8`).
- libtcc (optional, see above).
- SDL3 (optional, demo only, `demo/CMakeLists.txt:54`).
- GoogleTest 1.14.0 (tests).
- RPM: `agentc-devel` 0.1.0, `Requires: libtree-sitter, libffi` (`packaging/agentc-devel.spec:2,17-18`). It lists `%files` for the bins/libs of the table above.
- `cmake/agentc.pc.in`: pkg-config `agentc`, version = `PROJECT_VERSION`, Libs `-ledict -lagentc_treesitter -lcartographer -lkanren -lreflect -llistree`, Cflags `-I${includedir}` where includedir = `<prefix>/include/agentc`.

`makefile` (wrapper): targets `all compile cmake build clean distclean test test_listree test_edict test_cartographer test_kanren edict_golden visualize_demo repl debug test_debug gendocs pi_install`. `compile` runs `make pi_install`, which runs `pi install $(PWD)/pi_integration` (`makefile:11-16`). `edict_golden` and `gendocs` call `scripts/edict_demo.sh` and `scripts/gendocs.py`; the `scripts/` dir is NOT in the tracked tree, so those two targets are dangling. `visualize_demo` uses `demo.h`, which is not tracked either.

## 2. Executables / CLI

### 2.1 `edict` (`edict/main.cpp`)
Usage text at `edict/main.cpp:275-287`; option parsing at `:117-146`; mode dispatch from `:337`.
```
edict [--session ID|--session-id ID] [--session-base DIR] [-h|--help]            REPL
edict [session opts] -e CODE...        # args after -e joined with spaces, evaluate, print stack
edict [session opts] FILE              # any arg not starting with '-' is a script file
edict [session opts] -                 # script from stdin
edict [session opts] --ipc IN OUT      # named pipes (files opened as ifstream/ofstream)
edict [session opts] --socket PATH     # unix socket server
```
- Session options are only recognised BEFORE the mode word.
- Session id must be non-empty, not `.`/`..`, and only `[A-Za-z0-9._-]` (`:82-91`, `isSafeSessionId`).
- `--session-base` default is env `EDICT_SESSION_BASE`, else `/tmp/session` (`:118`).
- Exit codes: 0 ok, 1 runtime/IO error or save failure, 2 usage error (`-e` with no code, bad `--ipc/--socket` arg count, unknown `-x` mode).
- `-e` lowers the debug level to `DEBUG_WARNING` (`:346`).
- `--socket`: `unlink`s the path first and after, listens, accepts ONE client, then redirects stdin/stdout to it and runs the REPL (`:403-460`).
- A session, when enabled, is restored at start and saved on exit; also creates a Root1 resource broker and await scheduler (`StartupSession`, `:55-65`).
- On session restore, volatile VM-owned builtins are stripped from the root before building the VM (`stripVolatileStartupBindings`, `:94-115`; names list at :105-111).
- REPL commands: `exit`, `quit` (`edict/edict_repl.cpp:71`), `help` (:178), `clear` (:181), `stack` (:185).
- Env vars: `AGENTC_EDICT_TRACE_STARTUP` (any non-empty value other than "0" enables `EDICT-STARTUP:` stderr trace; read in `main.cpp:40`, `edict_vm_bootstrap.cpp:29`, `edict_vm_core.cpp:56`); `EDICT_TRACE` (`edict_compiler.cpp:30`, `edict_vm_core.cpp:72`); `EDICT_SESSION_BASE`; `AGENTC_TCC_WORKER_EXEC` (`tcc_runtime.cpp:142`, overrides the compiled-in worker path `AGENTC_TCC_WORKER_EXECUTABLE`); `HOME` (`edict_vm_ffi.cpp:158`).

### 2.2 `cpp-agent` daemon (`cpp-agent/main.cpp`)
Flags (`:57-73`): `--socket PATH`, `--config FILE`, `--state-base DIR`, `--session NAME`, `--provider NAME`, `--model NAME`, `--system-prompt TEXT`. Any other argument throws `Unknown argument`; a flag with no value throws `Missing value for X`. There is no `--help`.

| Option | Default | Env override |
|---|---|---|
| socket | `/tmp/agentc.sock` | none |
| config | "" (then `./agentc-config.json` if it exists, `:91-95`) | `AGENTC_CONFIG` |
| state-base | `/tmp/agentc_session_state` | `AGENTC_STATE_BASE` |
| session | `default` | `AGENTC_SESSION` |
| provider | `google` | `AGENTC_PROVIDER` |
| model | `gemini-3.1-pro-preview` | `AGENTC_MODEL` |
| system-prompt | `You are a helpful coding assistant.` | `AGENTC_SYSTEM_PROMPT` |
(`cpp-agent/main.cpp:38-44`; config-path resolution `:88-96`.)

Behavior (`:118-244`):
- Ignores SIGPIPE, loads the config JSON (or a minimal in-code default `{default_provider, default_model, defaults:{timeout_ms:30000, include_raw:false, response_mode:"text"}}`, `:78-87`).
- Calls `SessionStateStore::configureFileBackedAllocators()` BEFORE any Listree allocation, restores the agent root if the session exists, and otherwise builds `make_default_agent_root(system_prompt, provider, model)`.
- If the VM ctor throws a message containing "Library changed", it clears the session and cold-restarts.
- Calls `rehydrate_vm_runtime_state(...)`.
- Listens on a unix socket (asio). Accepts clients sequentially in one thread. Banner: `AgentC Session Attached.\n> `.
- Line protocol, one line per request: `exit` (detach), `reset-session` (clear + rebuild root), `shutdown-agent` (stops server); anything else runs `run_vm_agent_turn_native` and replies `Agent: <text>\n> ` or `Agent error: <msg>\n> `. The root is saved after every successful turn.
- Provider access goes through the Edict `llm`/`agentc` modules over `agent_runtime`; see section 3.

### 2.3 Cartographer tools (`cartographer/`)
- `cartographer_parse HEADER...`: all argv are passed as string args (`cartographer_parse.cpp:21-24`); emits `parser_json_v1` on stdout.
- `cartographer_resolve LIB SCHEMA|-`: args passed through (`cartographer_resolve.cpp:21-24`).
- `cartographer_dump HEADER`: usage check at `cartographer_dump.cpp:129-135`.
- `cartographer_schema_inspect [FILE|-]` reads stdin by default (`:114-124`).
- `cartographer_resolve_inspect [FILE|-]` (`:83-93`).
- `agentc_visualize HEADER`: dot output (`visualizer.cpp`).
- Shared CLI logic: `cartographer/tool_cli.{h,cpp}`; option `--no-addresses` accepted as first arg (`tool_cli.cpp:101`).

### 2.4 Shell scripts
- `agentc.sh` (zsh, meant to be sourced): `BUILD` env defaults to `<dir>/build` (`agentc.sh:3`); defines functions `edict`, `cartographer_dump`, `cartographer_parse`, `cartographer_schema_inspect`, `cartographer_resolve`, `cartographer_resolve_inspect`, `agentc_visualize`, `agentc_visualize_dot` (needs `xdot`), pipelines `agentc_schema`, `agentc_resolve`, and `agentc_test`.
- `edict.sh` (152 lines), `demo_runner.sh`, `demo_live_llm.sh`, `demo_local_llm.sh`, `test_raw.sh`, and `cpp-agent/demo/*.sh`: demo/launcher wrappers (not itemised).

## 3. Configuration

### 3.1 Runtime config JSON (`agentc-config.json` at repo root; `cpp-agent/config/runtime.default.json`)
Keys present in files: `default_provider` ("google"), `default_model` ("gemini-3.1-pro-preview"), `defaults.{timeout_ms:30000, response_mode:"text", include_raw:false}`, `providers.<name>.{enabled, default_model, api_key_env, auth_json_path, base_url}`, `policy.{allow_raw_response:false, max_request_bytes:1048576, max_timeout_ms:120000}`.
- Providers in `agentc-config.json`: google (`gemini-3.1-pro-preview`, `GEMINI_API_KEY`, `https://generativelanguage.googleapis.com`), openai (`gpt-4.1`, `OPENAI_API_KEY`, `https://api.openai.com`), github-copilot (`gpt-4o`, `~/.pi/agent/auth.json`, `https://api.individual.githubcopilot.com`), local (`qwen`, `http://localhost:8081/v1`).
- `runtime.default.json` is identical except it has no `local` provider.

Keys actually read by `cpp-agent/runtime/core/runtime.cpp`: `default_provider` (:513), `providers` (:518,529,550,569), `providers.<p>.enabled` (default true, :150), `providers.<p>.default_model` (:530), top-level `default_model` fallback (:533), `providers.<p>.base_url` (:551), `providers.<p>.api_key` (:570, literal key in config).
Not consumed anywhere under `cpp-agent/` (grep): `api_key_env`, `auth_json_path` (key name; the code hardcodes `~/.pi/agent/auth.json` via `credentials.cpp:24`), `policy.*`, and `defaults.*` (only written by `main.cpp:83-85`, never read back). They are documentation-only at present. Credentials really come from env vars (3.3).

### 3.2 Request JSON for `Runtime::request_json` / `stream_request_json` (`runtime.cpp`)
- Required: `prompt` (string) OR `messages` (array); otherwise error (:197, :367).
- Message fields: `role`, `text` or `content`, `name`, `tool_call_id` (:56-102).
- Optional: `system`, `provider`, `model`, `request_id` (generated if absent, :376), `stream_test_text` (:207), `options.{max_output_tokens, temperature, reasoning_effort, api_key}`.
- Error codes emitted via `set_error`: `config_invalid`, `parse_error`, `internal_error` (plus provider-specific ones).
- `last_trace_json()` includes `api`, `stream_id`, `request_has_prompt`, `request_message_count` (:593-596).

### 3.3 Environment variables (complete grep of `getenv` outside tests)
| Var | Consumer |
|---|---|
| EDICT_SESSION_BASE | edict/main.cpp:118 |
| AGENTC_EDICT_TRACE_STARTUP | edict main.cpp:40, vm_bootstrap.cpp:29, vm_core.cpp:56 |
| EDICT_TRACE | edict_compiler.cpp:30, edict_vm_core.cpp:72 |
| AGENTC_TCC_WORKER_EXEC | edict/tcc_runtime.cpp:142 |
| AGENTC_TCC_ROOT | CMake only (edict/CMakeLists.txt:16) |
| AGENTC_BUILD_DIR | treesitter/tree_sitter_bridge.cpp:240 (finds `treesitter/libtree-sitter-edict.so`) |
| HOME | edict_vm_ffi.cpp:158; credentials.cpp:25 |
| AGENTC_CONFIG, AGENTC_STATE_BASE, AGENTC_SESSION, AGENTC_PROVIDER, AGENTC_MODEL, AGENTC_SYSTEM_PROMPT | cpp-agent/main.cpp:38-44 |
| GEMINI_API_KEY, then GOOGLE_API_KEY | credentials.cpp:220-221 (error: "Set GEMINI_API_KEY") |
| OPENAI_API_KEY | credentials.cpp:226 |
| COPILOT_GITHUB_TOKEN, GH_TOKEN, GITHUB_TOKEN (tried in that order, each exchanged for a Copilot token; failure is swallowed and falls back to `~/.pi/agent/auth.json` key `github-copilot`) | credentials.cpp:230-245 |
| BUILD | agentc.sh:3 |
| EDICT_PATH, AGENTC_SOCKET_PATH, AGENTC_USE_SOCKET ("true"), AGENTC_PIPE_DIR (default /tmp) | pi_integration/extensions/agentc_extension.ts:16-24 |

## 4. Library public API

### 4.1 reflect / core (`core/`)
- `core/alloc.h` (1803 lines): `SlabId` (pair of uint16, :45), `ArenaStore`/`MemoryArenaStore`/`FileArenaStore` (:208-240), `BlobAllocator` (:263), `Allocator<T>` slab allocator with `Checkpoint`, `AllocatorStats`, `SlabStat` (:631, :887, :1198-1202), smart pointer `CPtr<T>` (:1687), persistence/watermark traits (`ArenaPersistenceTraits`, `ArenaWatermarkResetTraits`, :191-203), `ArenaSlabBackingPolicy` (:95), `ArenaRootState`/`ArenaRootAnchor` (:100-105).
- `core/container.h`: `CLL<T>` circular linked list (:28), `AATree<T>` (:69).
- `core/cursor.h` `agentc::Cursor` (:26): ctor `explicit Cursor(CPtr<ListreeValue>)` (:53); `resolve(path, insert=false)`, `next/prev/up/down`, `find(pattern)`, `filter(pred)`, `getValue/getItem/getName/getPath`, `isValid/isListMode`, `assign`, `remove`, `removeHeadOnly`, `create(name, value=nullptr)`, `push(value, atEnd=true)`, `pop(fromEnd=false)`, `forEach`, `forEachChild`, `traverse`, `reset`, `clone`, `getLastError`; statics `parsePathString`, `createEmpty`, `createList`, `createFromString`; template `assignValue<T>` (:59-107).
- `core/debug.h`: `enum DebugLevel` incl. `DEBUG_ERROR/WARNING/INFO/DETAIL/TRACE`, global `currentDebugLevel`, `agentc::log::{vm,alloc,kanren,ffi,cursor}` flags, macros `LOG_VM/ALLOC/KANREN/FFI/CURSOR`, `DEBUG_*` (:21-52).
- `core/root1_resource_broker.h` (342 lines): `ResourceKey`, `AcquireStatus`, `MailboxEventKind`, `MailboxPayloadKind`, `PublicationDescriptor`, `MailboxDescriptor`, `MailboxRing`, `CoordinationSlab`, `BrokerEvent`, `Root1ResourceBroker` (:240; participants, resources, leases, publications, mailboxes; backed by eventfd/epoll per G110).

### 4.2 listree (`listree/listree.h`)
Namespace `agentc`. Classes: `TraversalVisitState` (:49), `ListreeValueRef` (:157), `ListreeItem` (:172), `ListreeValue` (:198), `ListreeStaticMountLease` (:307), `ListreeStaticMountRegistry` (:348). Enums: `LtvFlags` (:72), `TraversalOrder`, `TraversalDirection`; `TraversalOptions` (:151).
- `ListreeValue` methods: `find(name, insert=false)`, `remove(name)`, `put(value, atEnd=true)`, `get(pop=false, fromEnd=false)`, `addItemValue`, `popItemValue`, `getLength`, `duplicate`, `copy(maxDepth=-1, ctx=nullptr)`, `forEachList`, `forEachTree`, `traverse`, `toDot`, `pin/unpin`, `setReadOnly(recursive=false)`, `clearFlags`.
- Factories (:370-377): `createNullValue`, `createListValue`, `createStringValue(str, flags=Duplicate)`, `createBinaryValue(data,len)`, `createCursorValue(Cursor*)`, `addNamedItem`, `addListItem`.
- JSON: `std::string toJson(CPtr<ListreeValue>)` (:386), `CPtr<ListreeValue> fromJson(const std::string&)` (:399), `resetTransientListreeValue` (:400).
- Static mounts: `ListreeStaticMountRegistry::{mountActiveRoot(root[,metadata]), unmount, root, rootId, metadata, active}` (:350-356).

### 4.3 edict (installed headers; `edict/`)
- `EdictCompiler::compile(const std::string&) -> BytecodeBuffer` and `Tokenizer` (`edict_compiler.h:52-88`).
- `EdictVM` (`edict_vm.h:47`): ctor `explicit EdictVM(CPtr<ListreeValue> root=nullptr, std::vector<CPtr<ListreeValue>> staticBases={})` (:83); `execute(const BytecodeBuffer&)`, `executeBorrowedStaticCode(const uint8_t*, size_t)`, `resume()`, `setError/getError`, `reset()`, `getCursor/setCursor`, `loadBuiltins/loadCoreBuiltins`, `installBootstrapImportCapsule`, rewrite API (`addRewriteRule`, `getRewriteRuleCount/Pattern/Replacement`, `removeRewriteRule`, `get/setRewriteMode`, `get/setLookupMode`, `getLastRewriteTrace`), `get/setAllowUnsafeFfiCalls`, transactions (`beginTransaction/rollbackTransaction/commitTransaction` with `TransactionCheckpoint`), stack access (`getStackTop`, `getStackSize`, `getResourceDepth`, `dumpStack`, `pushData/popData/peekData`) (:84-154). `execute` returns a bit mask incl. `VM_ERROR` (checked in main.cpp).
- `EdictREPL` (`edict_repl.h:34`): ctors on (root, staticBases[, in, out]); `run()`, `bool runScript(std::istream&)`, `getVM()`, `setSchedulerPump(std::function<void()>)`.
- `edict_types.h`, `block_accumulator.h`, `pipe_io.h`, `root1_await_scheduler.h`, `static_declaration_image.h`, `static_slot_table_image.h`, `edict_worker_runtime.h`, `edict_intern_service.h`: supporting types (not itemised).
- `tcc_runtime.h`: `TccCompilerService` with `availability`, `compile(source)`, `run(moduleId,args)`, `listSymbols`, `drop`, `startIsolated`, `status(jobId)`, `collect`, `cancel`, `allowProcessSymbol`, `allowLibrarySymbol`, `clearAllowedSymbols`; free function `runTccWorkerExecChildMain(argc, argv)`. Each returns a `TccEnvelope`.
- C ABI for TCC-compiled guest code, `agentc_tcc_api.h`: `agentc_tcc_arg_count`, `agentc_tcc_arg_text`, `agentc_tcc_parse_i64`, `agentc_tcc_parse_f64`, `agentc_tcc_result_text/i64/f64`, `agentc_tcc_log`.
- C ABI `agentc_root1_primitives.h` (all `ltv f(ltv...)`): `agentc_root1_resource_create_ltv`, `participant_register_ltv`, `poll_ltv`, `mailbox_send_ltv`, `mailbox_drain_ltv`, `resource_acquire_ltv`, `resource_release_ltv`, `lease_register_ltv`, `heartbeat_ltv`, `recover_expired_ltv`, `await_ltv`, `send_cancellation_ltv`, `send_backpressure_ltv`.
- C ABI `agentc_worker_primitives.h`: `agentc_worker_edict_{active_count,lifecycle_status,prepare_task,capacity_status,run_status,run_status_prepared,start_status,start_status_prepared,drain_events,request_cancel,collect_status,validate_result_contract,drop}_ltv`.
- Built-in words seen in the bootstrap installer (`edict/edict_vm_bootstrap.cpp:194-330`; a name list, not a verified word table): `reset yield dup swap ref assign remove remove_head ! . print fail test lax strict strict_null strict_fail ffi_closure freeze to_json from_json await HeapUtilization speculate rewrite_{define,list,remove,apply,mode,trace} unsafe_extensions_{allow,block,status}`, `__bootstrap_import`, plus namespaces: `cursor`, `parser`, `resolver` (`import, import_deferred, import_status, import_collect, import_resolved, import_resolved_json, ...`), `cartographer` (`curate_*`), `treesitter`, `kgraph` (`add_node, add_edge, get_node, nodes, edges, ...`), `overlay`, `tcc` (`available, compile, run, symbols, drop, start_isolated, status, collect, cancel, allow_*_symbol, clear_symbols`), `intern_run/start/sync/cancel`.

Edict modules shipped as source (`cpp-agent/edict/modules/`, each starts with a header comment stating prerequisites): `agentc.edict` (wrappers over `libagent_runtime`), `agentc_agent_root.edict`, `agentc_curated.edict`, `agentc_hello_loop.edict`, `agentc_stateful_loop.edict`, `agentc_provider_contracts.edict`, `cognitive.edict` (G095), `intern.edict` (G111), `llm.edict`, `overlay.edict` (G093), `root1.edict`, `worker.edict`. Load order dependencies: most require `agentc.edict` first; `intern.edict` requires `worker.edict`.

### 4.4 cartographer (`cartographer/`, namespace `agentc::cartographer`)
- `Mapper` (`mapper.h:29`): `parseDescription(filename, ParseDescription&)`, `parse(filename) -> CPtr<ListreeValue>`, static `materialize(ParseDescription)`; `NodeDescription`, `ParseDescription`.
- `FFI` (`ffi.h:31`): `loadLibrary(path)`, `loadProcessSymbols()`, `invoke(funcName, definition, args)`, static `isBlocked(funcName)` (deny list).
- `CartographerService` (`service.h:48`): `import(ImportRequest)`, `importResolvedFile(path)`, `importDeferred`, `importStatus(requestId)`, `collect(requestId)`, `terminateSubprocess()`; statics `safetyTagForFunction`, `serviceBoundaryName`, `status{Queued,Running,Ready,ImportFailed,StartupFailed,TransportFailed,WorkerDecodeFailed}`, `isPendingStatus`, `isReadyStatus`; `ImportExecutionMode`, `ImportRequest`, `ImportResult`.
- `protocol::` (`protocol.h`): `versionName()`, `encodeImportRequest`, `decodeImportRequest(msg, out, error)`, `encodeParseDescription`, `parserSchemaFormatName()`.
- `resolver::` (`resolver.h`): `ResolvedSymbol`, `ResolvedApi`, `resolverSchemaFormatName()`, `encodeResolvedApi`, `decodeResolvedApi`. `parser::` (`parser.h`) and `toolcli::` (`tool_cli.h`) wrap schema JSON and the CLI tools.
- C ABI `ltv_api.h`: `ltv_create_null/string/binary`, `ltv_ref`, `ltv_unref`, `ltv_flags`, `ltv_data`, `ltv_length`, `ltv_get_named`, `ltv_set_named`, `ltv_pack_scalar(ctype, val, dest)`, `ltv_unpack_scalar(ctype, src)`; C++ helpers `cptr_to_ltv`, `ltv_borrow`, `ltv_adopt` (:160-172). `LTV` is an opaque handle.
- C ABI `boxing_ffi.h`: `agentc_box(source, typeDef)`, `agentc_unbox`, `agentc_box_free`.
- Schema formats: `parser_json_v1`, `resolver_json_v1`. The exact JSON key sets are defined in `protocol.cpp` and `resolver.cpp` and were not enumerated.

### 4.5 kanren (`kanren/`)
- C++ (`kanren.h`, namespace `agentc::kanren`): `createLogicVar`, `State::{walk, extend, unify}`, `StateStream`, goal constructors `equal, call_fresh, disj, disj_fair, succeed, fail, conj, conj_all, conde, conde_fair, conso, heado, tailo, pairo, membero, appendo, snooze`; `reify`, `run(limit, query|queries, goal)` (:67-88).
- `evaluateLogicSpec(CPtr<ListreeValue> spec) -> LogicEvalResult` (`logic_evaluator.h:30`). Spec shape per the pi tool doc: `{ fresh: [...], where: [["==", "q", "tea"]], results: [...] }`.
- C ABI (`runtime_ffi.h`): `agentc_runtime_create`, `agentc_runtime_destroy(agentc_runtime_ctx*)`, `agentc_runtime_value_from_ltv/to_ltv`, `agentc_runtime_value_retain/release`, `agentc_runtime_copy_last_error`, `agentc_logic_eval`, `agentc_logic_eval_ltv`.

### 4.6 treesitter (`treesitter/`)
- `TreeSitterBridge` (`tree_sitter_bridge.h:56`): `loadLanguageByName(name, errorMsg)`, `hasLanguage`, `getParser(name) -> shared_ptr<LanguageParser>`, `listLanguages`. `LanguageParser::{parse(source) -> Listree, parseToSExpr(source)}`.
- Edict grammar: `treesitter/edict/grammar.js`; generated `src/parser.c`, and a committed prebuilt binary `treesitter/edict/libtree-sitter-edict.so`.
- `KnowledgeGraph` static API on a Listree graph (`knowledge_graph.h:23`): `create`, `listNodes`, `listEdges`, `removeNode`, `hasNode`, `nodeCount`, `edgeCount`, plus add/get members at :28-66.
- `StructuralDiff` (`structural_diff.h:46`): `DiffEntry`, `DiffResult`, `toListree`, `toSummary`.

### 4.7 extensions (`extensions/agentc_stdlib.h`, C ABI, `typedef unsigned int ltv`)
- Memory: `agentc_ext_memory_{alloc,calloc,free,zero,slice}`.
- Strings: `agentc_ext_string_{to_cstr_ltv,from_cstr,length_ltv,equals_ltv_value}`.
- Stdio: `agentc_ext_stdin_read_line_cstr`, `agentc_ext_stdin_read_line_status_json_cstr`, `agentc_ext_stdout_write_cstr`.
- Files and shell (privileged): `agentc_ext_file_read_json_cstr(path, max_bytes)`, `agentc_ext_file_write_json_cstr(path, content)`, `agentc_ext_file_replace_json_cstr(path, old, new)`, `agentc_ext_shell_exec_json_cstr(command, max_bytes)`. These are the tool primitives; exposure to Edict is gated by `unsafe_extensions_allow`.
- Scalars: `agentc_ext_type_size_ltv`, `agentc_ext_memory_{write,read}_scalar_ltv`, `agentc_ext_memory_{write,read}_array_scalar_ltv`.
- Binary: `agentc_ext_binary_{pack_scalar,concat,slice,view_scalar}_ltv`.

### 4.8 cpp-agent runtime
- C ABI (`cpp-agent/include/agentc_runtime/agentc_runtime.h`): `agentc_runtime_version()` (returns "0.1.0", `c_api/agentc_runtime_c_api.cpp:30`), `agentc_runtime_create_json/file`, `agentc_runtime_configure_json/file` (int), `agentc_runtime_request_json`, `agentc_runtime_stream_request_json`, `agentc_runtime_stream_sync_json(runtime, stream_id)`, `agentc_runtime_last_error_json`, `agentc_runtime_last_trace_json`, `agentc_runtime_destroy`, `agentc_runtime_free_string`. Returned `char*` must be released with `agentc_runtime_free_string`.
- C++ `agentc::runtime::Runtime` (`runtime/core/runtime.h`): `Runtime()`, `Runtime(config_json)`, `configure_json`, `configure_file`, `request_json -> nlohmann::json`, `stream_request_json -> std::string`, `get_stream_manager`, `last_error_json`, `last_trace_json`.
- Built-in providers (`runtime/providers/register_builtin_providers.cpp`): google, openai, openai_codex. The config also names `github-copilot` and `local`; I did not trace how those map to the registered providers (`openai_codex` vs `github-copilot`).
- Persistence: `SessionStateStore(root_path, session_name="default")` with `configureFileBackedAllocators()`, `exists()`, `loadRoot(out, outStaticBases*, registry*, error*)`, `saveRoot(root, error*)`, `clear()`, public `static_mounts` (`session_state_store.h`). `SessionImageStore` and the manifest structs `SessionImageManifest/Bootstrap/AllocatorManifest/SlabFile` (`session_image_store.h`). Session dir layout: `bootstrap` and `manifest` files plus `roots.bin` and per-allocator slab files; paths via `sessionPath()`, `bootstrapPath()`, `manifestPath()`. `agent_root_vm_ops.h` provides `make_default_agent_root`, `rehydrate_vm_runtime_state`, `run_vm_agent_turn_native`, `reply_text_from_vm_agent_root`, `discover_vm_runtime_import_artifacts` (used by `main.cpp`).
- Credentials (`runtime/common/credentials.h`): `get_google_api_key`, `get_openai_api_key`, `get_copilot_credentials`, plus an OpenAI Codex OAuth refresh path (`credentials.cpp`, refresh JSON requires `access_token`, `refresh_token`, `expires_in`). It reads and WRITES `~/.pi/agent/auth.json` (`credentials.cpp:24-40`).
- `SocketServer` (`cpp-agent/socket_server.h`): `SocketServer(io_context, path)`, `start_accept(std::function<bool(socket)>)`, `stop()`. The callback return value says whether to keep serving.

## 5. pi integration (`pi_integration/`, package `agentc-pi-tools` 1.0.0)
- `package.json`: pi extensions `./extensions`, skills `./skills`; deps `typebox *`; peer `@mariozechner/pi-coding-agent *`.
- `lib/agentc.ts` class `AgentCSubstrate`: `createSocket(socketPath, edictPath)` spawns `edict --socket PATH`, waits a fixed 500 ms, connects; `createPipe(in, out, edictPath)` spawns `edict --ipc`; `eval(code)` writes `code\n` and resolves on the next line starting with `=> `; `importFFI(lib, header, alias, bindings)`; `queryLogic(spec)`; `dispose()` sends `exit` and kills the child.
- `extensions/agentc_extension.ts` registers pi tools `agentc_eval` (`edict_code`, optional `speculative`), `agentc_logic_query` (`query_spec`), `agentc_import_ffi` (`library_path`, `header_path`, `module_alias`, optional `bindings`) (:41,73,100). Env vars: see 3.3.
- The wire protocol is: one request line in, response lines prefixed `=> ` (result) or `Error: `. In `lib/agentc.ts` an `Error:` line throws from inside the readline handler, which will crash the process rather than reject the pending promise.

## 6. Notable behaviors and hazards observed
1. Duplicate exported symbol: `agentc_runtime_destroy` is defined in both `kanren/runtime_ffi.cpp:151` (takes `agentc_runtime_ctx*`) and `cpp-agent/runtime/c_api/agentc_runtime_c_api.cpp:164` (takes `void*`). Both are `extern "C"` with the same name in two shared libraries. A process that loads both will resolve one to the other by link/load order (silent ODR hazard). I did not test whether `cpp-agent` actually loads both.
2. Config keys `api_key_env`, `auth_json_path`, `policy.*`, and `defaults.*` have no reader in `cpp-agent/`; see 3.1.
3. Stray files tracked in git: `cpp-agent/runtime/persistence/session_image_store.cpp.orig` (1386 lines) and `.rej`, plus build artefacts `edict/cmake_install.cmake`, `edict/CTestTestfile.cmake`, `edict/edict_tests` (ELF binary), `listree/hardening_test` (ELF binary), `listree/repro_remove`, `treesitter/edict/libtree-sitter-edict.so`. `a.out`, `agentc_in.pipe`, `agentc_out.pipe` exist in the working dir but are not tracked.
4. Dangling makefile targets (section 1).
5. FetchContent for asio and nlohmann json has no content hash, unlike GoogleTest (`cpp-agent/CMakeLists.txt:7,10`). The build needs network access.
6. `edict --socket` serves exactly one client and then exits (it unlinks the socket after the REPL ends); `cpp-agent` serves clients one at a time, persistently.
7. Session saving in `edict` happens only on clean exit paths (`saveSession`), so a killed process loses state; `cpp-agent` saves after each turn.
8. `-e CODE` joins argv with single spaces, so shell quoting differences can change the source text.
9. `agentc_extensions` (file write/replace and `shell_exec` primitives) is built but not installed; it is gated at run time by `unsafe_extensions_allow`.
10. Default model string `gemini-3.1-pro-preview` and provider `google` are hardcoded in `cpp-agent/main.cpp:41-42` and in both JSON files.

## 7. Not covered (explicit gaps)
- Per-function signatures inside `.cpp` files and private members.
- Full list of Edict built-in words and their stack effects (the language reference lives in `LocalContext/Knowledge/`).
- `demo/` programs' CLIs (they are demos; no argument parsing audited).
- Exact JSON schemas of `parser_json_v1`, `resolver_json_v1`, the `SessionImage*` manifests, and the Edict agent-root shape.
- Bodies of `agentc.sh`'s `agentc_test`, `edict.sh`, and the `cpp-agent/demo/*.sh` scripts.
