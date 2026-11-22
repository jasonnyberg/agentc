# Contract: AgentC Runtime JSON Config / Request / Response

## Purpose
Define the JSON payloads exchanged across the AgentC runtime C ABI.

## Design Principles
- JSON is the wire/config shape.
- Provider-specific request/response details are normalized behind the runtime boundary.
- Request payloads may override runtime defaults, but the runtime remains the authority for provider selection and credential resolution.

## 1. Runtime Config JSON

### Recommended operator file
The intended operator-facing configuration file is `agentc-config.json` at the project root (or any alternate path passed via `--config` / `AGENTC_CONFIG`).

### Resolution precedence
1. request-level `provider` / `model`
2. persisted canonical root runtime preferences
3. explicit host CLI flags / env overrides
4. runtime config file (`agentc-config.json`)
5. built-in fallback defaults

### Minimal config
```json
{
  "default_provider": "google",
  "default_model": "gemini-3.1-pro-preview"
}
```

### Recommended config
```json
{
  "default_provider": "google",
  "default_model": "gemini-3.1-pro-preview",
  "defaults": {
    "timeout_ms": 30000,
    "response_mode": "text",
    "include_raw": false
  },
  "providers": {
    "google": {
      "enabled": true,
      "default_model": "gemini-3.1-pro-preview",
      "api_key_env": "GEMINI_API_KEY",
      "base_url": "https://generativelanguage.googleapis.com"
    },
    "openai": {
      "enabled": true,
      "default_model": "gpt-4.1",
      "api_key_env": "OPENAI_API_KEY",
      "base_url": "https://api.openai.com"
    },
    "github-copilot": {
      "enabled": true,
      "default_model": "gpt-4o"
    }
  },
  "policy": {
    "max_request_bytes": 1048576
  }
}
```

### Required fields
- none strictly required if the caller always supplies provider/model in each request

### Practically required fields for a reusable runtime
- `default_provider`
- `default_model`
- `providers`

### Implementation status
The cpp-agent runtime reads `default_provider`, `default_model`,
`providers.<p>.{enabled, default_model, base_url, api_key, api_key_env}` and
`policy.max_request_bytes`. A request larger than `policy.max_request_bytes`
is rejected with error code `request_too_large` (the stream API returns an
empty string and sets `last_error_json`). `api_key_env` names an environment
variable that is read when no literal `api_key` is set. Credential
resolution order: request `options.api_key`, provider `api_key`, provider
`api_key_env`, then fixed environment variables (`GEMINI_API_KEY`/`GOOGLE_API_KEY`,
`OPENAI_API_KEY`, `COPILOT_GITHUB_TOKEN`/`GH_TOKEN`/`GITHUB_TOKEN`) and
`~/.pi/agent/auth.json`.
There is no timeout, raw-response, or auth-file-path configuration: those keys
(`defaults.*`, `policy.allow_raw_response`, `policy.max_timeout_ms`,
`providers.<p>.auth_json_path`) were removed because nothing reads them.

### Config semantics
- `default_provider`: fallback provider when request omits `provider`
- `default_model`: fallback model when request omits `model`
- `providers`: provider-specific configuration blocks
- `policy`: runtime-side safety limits (currently `max_request_bytes`)

### Provider block semantics
Each provider block may define:
- `enabled`
- `default_model`
- `base_url`
- credential hints such as:
  - `api_key`
  - `api_key_env`
  - provider-specific refresh/config details
- provider-specific optional settings

## 2. Request JSON

### Minimal request
```json
{
  "prompt": "Say hello"
}
```

### Full request
```json
{
  "request_id": "optional-client-request-id",
  "provider": "google",
  "model": "gemini-3.1-pro-preview",
  "system": "You are a careful assistant.",
  "prompt": "Summarize the current task.",
  "messages": [
    { "role": "user", "text": "Previous message" }
  ],
  "response_mode": "text",
  "options": {
    "temperature": 0.2,
    "max_output_tokens": 1024,
    "timeout_ms": 30000,
    "include_raw": false
  },
  "metadata": {
    "session": "local-repl"
  }
}
```

### Request fields
- `request_id` — optional caller-supplied identifier
- `provider` — optional provider override
- `model` — optional model override
- `system` — optional system prompt
- `prompt` — primary text prompt for single-turn requests
- `messages` — optional normalized message history
- `response_mode` — one of:
  - `text`
  - `json`
  - `tool`
- `options` — request-level overrides
- `metadata` — caller-owned opaque metadata for traceability

### Request rules
- At least one of `prompt` or `messages` must be provided.
- `provider` and `model` are optional if config defaults resolve them.
- Request-level values override runtime defaults.
- Unknown additive fields may be ignored unless marked required by a later version.

## 3. Message JSON

### Normalized message shape
```json
{
  "role": "user",
  "text": "Hello"
}
```

### Allowed roles
- `system`
- `user`
- `assistant`
- `tool`

### Optional future fields
- `name`
- `tool_call_id`
- `content`
- `attachments`

## 4. Response JSON

### Success envelope
```json
{
  "ok": true,
  "request_id": "req-123",
  "provider": "google",
  "model": "gemini-3.1-pro-preview",
  "finish_reason": "stop",
  "message": {
    "role": "assistant",
    "text": "Hello world"
  },
  "tool_calls": [],
  "usage": {
    "input_tokens": 12,
    "output_tokens": 4,
    "cache_read_tokens": 0,
    "cache_write_tokens": 0
  },
  "error": null,
  "trace": {
    "selected_provider": "google",
    "selected_model": "gemini-3.1-pro-preview"
  },
  "raw": null
}
```

### Failure envelope
```json
{
  "ok": false,
  "request_id": "req-123",
  "provider": "google",
  "model": "gemini-3.1-pro-preview",
  "finish_reason": "error",
  "message": null,
  "tool_calls": [],
  "usage": null,
  "error": {
    "code": "provider_http_error",
    "message": "HTTP 401 from provider",
    "retryable": false,
    "provider_error": {
      "status": 401
    }
  },
  "trace": {
    "selected_provider": "google",
    "selected_model": "gemini-3.1-pro-preview"
  },
  "raw": null
}
```

### Required response fields
- `ok`
- `request_id`
- `provider`
- `model`
- `finish_reason`
- `message`
- `tool_calls`
- `error`

### Response field semantics
- `ok` — success/failure indicator
- `request_id` — caller or runtime generated id
- `provider` — provider actually selected
- `model` — model actually selected
- `finish_reason` — normalized completion status
- `message` — normalized final assistant message, if any
- `tool_calls` — normalized tool-call intents, if any
- `usage` — normalized token accounting, if available
- `error` — structured error object on failure, otherwise `null`
- `trace` — optional selection/debug data
- `raw` — optional provider-native payload if explicitly enabled

### Allowed `finish_reason` values
- `stop`
- `tool_use`
- `length`
- `error`
- `unknown`

## 5. Tool Call JSON

### Shape
```json
{
  "id": "tool-call-1",
  "name": "search_memory",
  "arguments": {
    "query": "user preference"
  }
}
```

### Purpose
The runtime may normalize provider-native tool-call objects into this stable shape, but the runtime does not execute them.

## 6. Raw Payload Policy
- `raw` is optional and should default to `null`.
- It is included only when explicitly requested by config/request and allowed by runtime policy.
- Edict should not depend on `raw` for canonical behavior.

## 7. Selection / Override Rules
Provider/model selection precedence:
1. request-level override
2. runtime config defaults
3. provider-local defaults

Timeout/option selection precedence:
1. request `options`
2. config `defaults`
3. provider-local implementation defaults
4. hard runtime caps from config `policy` (reserved; not yet enforced)

## 8. Edict Consumption Rules
The Edict layer should treat the response envelope as **data first**:
- inspect `ok`
- inspect `message` / `tool_calls` / `error`
- decide in Edict what happens next
- do not treat provider output as executable by default

## 9. Versioning Rule
The schema is additive-forward-compatible:
- existing required fields remain stable
- new optional fields may be added
- incompatible meaning changes require a version bump in the runtime library