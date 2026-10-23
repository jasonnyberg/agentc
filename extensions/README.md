# AgentC Extensions

This directory holds importable helper libraries that act as an early stdlib for AgentC.

Current modules:

- `agentc_stdlib.h` / `agentc_stdlib.cpp`
  - memory allocation and freeing
  - LTV string to owned C-string conversion
  - scalar packing into raw memory buffers
  - array/struct-style indexed field writes and reads
  - pointer slicing for subviews into existing buffers
  - typed binary packing, slicing, concatenation, and scalar views
  - stdio helpers: `agentc_ext_stdin_read_line_cstr`, `agentc_ext_stdin_status_json_cstr`, `agentc_ext_stdout_write_cstr`
  - privileged file and shell primitives: `agentc_ext_file_read_json_cstr`, `agentc_ext_file_write_json_cstr`, `agentc_ext_file_replace_json_cstr`, `agentc_ext_shell_exec_json_cstr`

Security note: the file-write/replace and shell-exec primitives are not currently
refused by the `unsafe_extensions_allow` gate (the unsafe-FFI deny list in
`cartographer/service.cpp` does not name them), so importing this library grants them
unconditionally. Treat them as privileged.

Design rules:

- Keep helpers generic and reusable across libraries and demos.
- Prefer `ltv` arguments when Edict values need to cross into native code without first becoming raw pointers.
- Use helpers to fill practical language gaps, not to hide whole foreign APIs behind one-off wrappers.
