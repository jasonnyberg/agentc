# Docs vs code discrepancy report (t_98f25505)

Source of truth: code at branch `hermes` (f182bee). Inputs: notes/doc_claims.md, notes/code_surface.md; items below were re-checked directly in source.
Nothing was changed in code or docs. Section A = docs need fixing. Section B = code looks like the bug (flagged only). Section C = what was not verified.

## A. Docs to fix (code is right)

A1. README.md:150-152 (Prerequisites) says "CMake 3.16+".
  Code: top-level `CMakeLists.txt:1` and every subdir except cpp-agent use `cmake_minimum_required(VERSION 3.10)`; only `cpp-agent/CMakeLists.txt:1` requires 3.16. Since cpp-agent is a default subdir (`CMakeLists.txt:100`), 3.16 is effectively needed for a full build, but the top-level declares 3.10.
  Fix: keep README at 3.16 but note it is driven by cpp-agent; or raise the top-level minimum to 3.16 so the declaration matches (preferred, tiny change).

A2. README.md:517 (Repository Map) lists `markethub/` "Market-data hub consumer module"; README.md:482 (roadmap G117) and :409 (baseline `markethub_tests` 12/12) imply it is in-repo. LocalContext/Dashboard.md:39,48 says it was extracted to ~/brokerage-provider.
  Code: no `markethub/` directory (`ls`, `git ls-files | grep ^markethub` = 0), no markethub target in any CMakeLists.txt.
  Fix: delete the repository-map line; remove `markethub_tests` from the baseline list; reword G117 as "extracted to external repo".

A3. README.md:409 test baseline "verified 2026-07-07" (edict_tests 210, reflect 55, listree 83, cartographer 52, kanren 14, treesitter 28, markethub 12, cpp_agent 56).
  Code: could not be re-run here; the markethub entry is certainly stale (A2); dates predate Dashboard (2026-09-20). Fix: re-run ctest, update counts and date, drop markethub.

A4. README.md:213-216 says provider REPL slash commands are `/context` and `/reset`.
  Code: `cpp-agent/edict/modules/llm.edict:17,109-125` also accepts `/clear` (alias of /reset) and `/inspect` (alias of /context). Dashboard.md:26 is correct.
  Fix: add the two aliases to README.

A5. pi_integration/skills/agentc/SKILL.md:8 says the substrate is accessed "over a Unix Domain Socket interface".
  Code: `pi_integration/extensions/agentc_extension.ts:16-24` uses sockets only when `AGENTC_USE_SOCKET === 'true'`; default is named pipes (`edict --ipc IN OUT`, `AGENTC_PIPE_DIR`, default /tmp). LocalContext/Knowledge/Contracts/AgentcEvalContract.md:3 (pipes) is the correct one for the default.
  Fix: SKILL.md should say "named pipes by default; Unix socket when AGENTC_USE_SOCKET=true (edict --socket PATH)". Also document that `edict --socket` serves one client then exits (edict/main.cpp:403-460).

A6. SKILL.md:36 mentions "`Stale schema` errors".
  Code: the string `Stale schema` exists nowhere in source (grep of *.cpp/*.h/*.ts). `Failed to map header` does exist (`cartographer/parser.cpp:33`, `cartographer/service.cpp:727`).
  Fix: remove `Stale schema` or replace with the real error text.

A7. LocalContext/Knowledge/Contracts/AgentcRuntimeCAbi.md:148-151 "No streaming in v1 ... request/response only", and the function list (§Function Semantics, :58-190) omits two exported functions.
  Code: `cpp-agent/include/agentc_runtime/agentc_runtime.h:19-20` exports `agentc_runtime_stream_request_json` and `agentc_runtime_stream_sync_json`; llm/agentc modules use them (`agentc.edict:49-50`, `agentc_call_stream!`, `agentc_stream_sync!`). Dashboard.md:33 documents streaming.
  Fix: add both functions and the stream envelope; replace "No streaming in v1" with the current behavior.

A8. LocalContext/Knowledge/Contracts/AgentcRuntimeJsonContract.md:45-91 and agentc-config.json describe `providers.<p>.api_key_env`, `auth_json_path`, and `policy.{allow_raw_response,max_request_bytes,max_timeout_ms}` as honored; :279-288 lists `policy` as hard runtime caps; `defaults.*` also documented.
  Code: `cpp-agent/runtime/core/runtime.cpp` reads only `default_provider` (:513), `default_model` (:533), `providers.<p>.{enabled(:150),default_model(:530),base_url(:551),api_key(:570)}`. `api_key_env`, `auth_json_path`, `policy.*`, `defaults.*` have no reader under cpp-agent/ (`defaults` is only written, main.cpp:83-85). Credentials come from fixed env vars (GEMINI_API_KEY/GOOGLE_API_KEY, OPENAI_API_KEY, COPILOT_GITHUB_TOKEN/GH_TOKEN/GITHUB_TOKEN) and the hardcoded `~/.pi/agent/auth.json` (`credentials.cpp:24,220-245`). Undocumented in contract: provider-level literal `api_key` (runtime.cpp:570) and request `options.api_key`.
  Fix: mark these keys "reserved, not yet enforced" in the contract, or implement them (see B2). Document `api_key`.

A9. extensions/README.md:7-13 lists only memory/string/scalar/binary helpers.
  Code: `extensions/agentc_stdlib.h` also exports stdio (`agentc_ext_stdin_read_line_cstr`, `..._status_json_cstr`, `agentc_ext_stdout_write_cstr`) and privileged file/shell tool primitives (`agentc_ext_file_read_json_cstr`, `..._write_...`, `..._replace_...`, `agentc_ext_shell_exec_json_cstr`). Dashboard.md:32 does mention them.
  Fix: list stdio and file/shell helpers in extensions/README.md, with a security note (see B1).

A10. README.md:168-193 / edict.sh: fine on defaults (EDICT_DEFAULT_PRESET=local-qwen, EDICT_AUTO_CHAT=1 verified at edict.sh:19-20). Gap: README never says edict.sh requires `build/extensions/libagentc_extensions.so` and `build/cpp-agent/libagent_runtime.so` (edict.sh:113-123 exits "Missing ..." otherwise); both are in default build, so only a doc gap. README.md:310-315 `cognitive.investigation_*` example omits how the module (cpp-agent/edict/modules/cognitive.edict) is loaded.
  Fix: one sentence each.

A11. README.md:51/Edict language ref: `-e` description. Code: `-e` joins all following args with spaces (edict/main.cpp, code_surface 2.1) and drops debug level to WARNING (:346); docs do not say args are joined. Also session options are only recognised BEFORE the mode word (code_surface 2.1) — language ref :92 says "before the execution mode" (correct), README :177-183 does not state it. Fix: add one line to README.

A12. README.md:156 prerequisites list `libclang-dev`, `libffi-dev`, `libcurl` but omit others the build requires: `libtree-sitter` (`treesitter/CMakeLists.txt:8`, find_library; RPM Requires it), network access for FetchContent of GoogleTest/asio/nlohmann_json (`CMakeLists.txt:25`, `cpp-agent/CMakeLists.txt:7,10`).
  Fix: add libtree-sitter and "first configure needs network".

A13. README.md Repository Map (:509-519) omits directories that exist and matter: `tests/`, `pi_integration/` (pi package, installed via `make pi_install`), `packaging/` (RPM spec), `cmake/` (pkg-config template). The README also never mentions the cpp-agent daemon CLI (`cpp-agent --socket ...`, env AGENTC_CONFIG/AGENTC_STATE_BASE/AGENTC_SESSION/AGENTC_PROVIDER/AGENTC_MODEL/AGENTC_SYSTEM_PROMPT, protocol commands `exit`, `reset-session`, `shutdown-agent`; cpp-agent/main.cpp:38-102,118-244) or `edict --ipc/--socket`.
  Fix: add a short "Binaries and environment variables" section from notes/code_surface.md sections 2 and 3.3.

A14. Undocumented items (code surface not in README/ref docs as far as checked): installed pkg-config file `agentc.pc` and RPM target `agentc-devel` are documented only in Dashboard.md; `AGENTC_BUILD_DIR` (treesitter/tree_sitter_bridge.cpp:240), `EDICT_TRACE`, `AGENTC_EDICT_TRACE_STARTUP`, `AGENTC_TCC_WORKER_EXEC` are not documented in README. Fix: list in an env-var table.

A15. LocalContext/Dashboard.md:30 vs language ref: Dashboard lists `lax!/strict!/strict_null!/strict_fail!` and README/ref list fewer; code (`edict/edict_vm_bootstrap.cpp:212-215`) defines all four, and the ref (:376,:1523) treats `strict_null!` as alias of `strict!`. Consistent; no change needed except README should list `strict_null!` if it lists modes. (Low priority.)

## B. Code looks like the bug (NOT changed)

B1. [RESOLVED 2026-11-07: file-write/replace/shell primitives now gated; curated wrappers scope the grant (test added)] Doc claim: Dashboard / code_surface 4.7: file and shell primitives in agentc_stdlib are gated by `unsafe_extensions_allow`.
  Code: gating is `edict/edict_vm_core.cpp:773` — only functions with import tag `safety == "unsafe"` are refused while `allow_unsafe_ffi_calls` is false. The tag comes from `isUnsafeFunctionName` in `cartographer/service.cpp:198-209`, a fixed list: system, free, realloc, dlclose, fork, execve, unlink, remove, rename, kill. `agentc_ext_shell_exec_json_cstr`, `agentc_ext_file_write_json_cstr`, `agentc_ext_file_replace_json_cstr` are NOT on that list, so they import as `safe` and run without `unsafe_extensions_allow!`. (I did not execute one; this is from code reading. `agentc_ext_memory_free` is also not matched by name `free`.)
  Proposed fix (code): add those names (or an `agentc_ext_shell*`/`agentc_ext_file_write*`/`_replace*` prefix rule) to the unsafe set, then re-check the curated tool flow (`agentc_curated.edict`, `llm.edict` `provider.tools`) still works via `unsafe_extensions_allow!`. If current open behavior is intended, then docs (Dashboard:32 and code_surface) should say there is no gating.

B2. [RESOLVED 2026-11-07: `policy.max_request_bytes` and `api_key_env` implemented; unreadable keys removed from configs and contract (tests added)] Config keys `policy.*`, `api_key_env`, `auth_json_path`, `defaults.*` are documented as effective but ignored (see A8). Security-relevant: `policy.max_request_bytes`/`max_timeout_ms` are not enforced. Either implement or remove from shipped agentc-config.json and runtime.default.json.

B3. [RESOLVED 2026-11-07: kanren ABI renamed to `agentc_logic_runtime_*`; no symbol collision with libagent_runtime] Duplicate exported C symbol `agentc_runtime_destroy`: `kanren/runtime_ffi.cpp:151` (`agentc_runtime_ctx*`) and `cpp-agent/runtime/c_api/agentc_runtime_c_api.cpp:164` (`void*`). Contract doc (AgentcRuntimeCAbi.md) specifies only the cpp-agent one. A process that loads both libraries (Edict FFI imports libkanren.so and libagent_runtime.so, see edict.sh:56-57 plus README.md:256) can bind the wrong one. Proposed fix: rename the kanren one (e.g. `agentc_kanren_runtime_destroy`) and update `kanren/runtime_ffi.h`, `cartographer/tests/kanren_runtime_ffi_poc.h`, README.md:256-272 and SKILL.md if affected. Not verified at runtime.

B4. [RESOLVED 2026-11-07: dead makefile targets removed; `compile` no longer runs `pi install`] `makefile` targets `edict_golden` and `gendocs` call `scripts/edict_demo.sh` / `scripts/gendocs.py`; `scripts/` is not in the tree; `visualize_demo` uses untracked `demo.h`. Either add the scripts or drop targets. Also `make compile` runs `pi install` (makefile:11-16) as a side effect of a build target, undocumented.

B5. `pi_integration/lib/agentc.ts`: an `Error:` response line throws inside the readline handler, which would crash the process instead of rejecting the pending eval promise (code_surface section 5). Also `createSocket` waits a fixed 500 ms before connecting (race). Contradicts the AgentcEvalContract "errors returned as `Error: ...`" expectation. Fix in code: reject the pending promise.

B6. [RESOLVED 2026-11-07: .orig/.rej removed; generated artifacts untracked and ignored] Repository hygiene (docs say nothing; code tree should not contain): tracked `cpp-agent/runtime/persistence/session_image_store.cpp.orig` and `.rej`, binaries `edict/edict_tests`, `listree/hardening_test`, `listree/repro_remove`, `treesitter/edict/libtree-sitter-edict.so`, generated `edict/cmake_install.cmake`, `edict/CTestTestfile.cmake`. Note `AGENTC_BUILD_DIR` lookup (tree_sitter_bridge.cpp:240) may depend on the committed .so — check before removing.

B7. [RESOLVED 2026-11-07: URL_HASH added for asio and nlohmann_json] FetchContent for asio and nlohmann_json has no URL hash (cpp-agent/CMakeLists.txt:7,10; edict/CMakeLists.txt:8) unlike GoogleTest. Supply-chain/reproducibility concern; add URL_HASH.

B8. [RESOLVED 2026-11-07: install is self-contained: launcher + kernels + extensions/runtime/modules + tcc support; verified from `/` with no LD_LIBRARY_PATH and no ~/tinycc; spec updated] `agentc_extensions`, `agent_runtime`, `cpp-agent` and cartographer CLIs have no install() rules, yet `edict.sh` and the pi tools depend on libagentc_extensions.so / libagent_runtime.so from the build tree and `agentc-devel.spec` / `agentc.pc` advertise a dev package. Decide whether the package is meant to be usable without the build tree; if so add install rules, else document "build-tree only".

## C. Not verified / limits
- No tests or examples were executed (README example outputs, test counts, demos). Build dir has only `build/edict/edict`.
- Language reference (1654 lines), WP-* design docs, K0xx fact files, Goals/Timeline were not compared claim by claim; only the REPL command table, session section, lookup modes and overlay opcode count (7 VM_OPCODES: NEW, SET, GET, HAS, KEYS, SHADOW_KEYS, COMMIT — matches Dashboard:36/README:465) were checked.
- Confirmed OK: README modules path, llm presets (local-qwen, gemma-4-31b-it, openai-codex, gpt-5.3-codex in llm.edict:64-84), `==` and `membero` supported in kanren/logic_evaluator.cpp:145,156, README/doc links to LocalContext files exist, session-id rules and defaults match main.cpp, edict.sh defaults, agentc.sh function list, listed demos exist in demo/CMakeLists.txt, `--ipc` flag and `=> `/`Error: ` prefixes (edict/edict_repl.cpp:119,141).
- cpp-agent provider name mapping `github-copilot` / `local` (config) vs registered `google, openai, openai_codex` was not traced.
