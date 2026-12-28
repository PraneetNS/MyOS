# Model Daemon: Host Bridge, Token Budgets, Local Inference & Autonomous Agent Loop

## 1. Executive Summary & Design Goals

In an AI-Native Operating System, AI models must be available to agents as standard, governed system facilities rather than external, unmanaged ad-hoc network calls. Introducing LLM generation directly into the OS presents unique architectural challenges:
1. **Host-Guest Trust Boundary**: Cloud LLM API keys (Anthropic, OpenAI) must **never** enter guest userland or disk. A compromised guest agent or buffer overflow must never expose provider credentials.
2. **Resource Exhaustion & Financial Denial of Service**: Unchecked autonomous agents running infinite reasoning loops can drain token allocations or incur massive API costs. Token consumption must be budgeted by the kernel, clamped before generation, and strictly charged upon completion.
3. **Hardware & Execution Heterogeneity**: The OS must support both local inference (when disconnected, private, or cost-constrained) and host-bridged model inference (for complex frontier model reasoning), governed by per-agent policy allowlists.
4. **Prompt Injection & Adversarial Payloads**: Autonomous agents consume tool observation data from untrusted sources (files, network, user input). Malicious payloads must be explicitly labeled and quarantined to prevent hijacking agent execution.
5. **Auditing & Privacy**: Inter-agent prompts and completions often contain sensitive personal data. The kernel audit chain must verify invocation provenance without storing raw prompts or completions on disk.

MyOS Phase 3 resolves these challenges through five core layers:
- **Raw COM2 Serial Device (`/dev/serial1`)**: High-performance, raw, non-TTY byte device (port `0x2F8`, IRQ3) with ring-buffered RX, `poll()` support, and `O_NONBLOCK`.
- **Host Bridge (`tools/hostbridge.py`)**: Python-based daemon running on the host connecting to QEMU's second serial port. API keys are kept strictly in host memory/environment; responses are length-prefixed and CRC32-framed.
- **Local Model Engine (`userland/llm/libllm.a`)**: llama2.c-inspired transformer inference engine in pure C with INT8 quantization, greedy and temperature sampling, and seedable PRNG.
- **Model Daemon (`userland/modeld.c`)**: Intent Bus service provider exposing `model.complete`, `model.embed`, and `model.status`, enforcing token budgets, kernel caps, and prompt SHA-256 audit logging.
- **Agent Loop (`agentrun` & Lua `agent` module)**: Autonomous agent orchestrator fetching tools from the Intent Bus, running multi-step reasoning loops with prompt injection defense.

---

## 2. Architecture & Trust Model

```
       HOST SYSTEM (Untrusted to Guest / Trusted for Secrets)
   +--------------------------------------------------------------+
   | tools/hostbridge.py (Python stdlib)                          |
   |   - Backends: mock, anthropic, openai_compat                 |
   |   - API Keys: ANTHROPIC_API_KEY, OPENAI_API_KEY (Host env)   |
   |   - Framing: [Length: uint32][CRC32: uint32][JSON Payload]   |
   +-------------------------------+------------------------------+
                                   | TCP / Socket Chardev
                                   | (QEMU -serial tcp:127.0.0.1:4445)
===================================v===================================
   GUEST KERNEL (MyOS Protected Mode)
   +--------------------------------------------------------------+
   | /dev/serial1 (COM2 0x2F8, IRQ3, raw byte ring buffer, poll)  |
   | Token Budgets: SYS_AGENT_CHARGE_TOKENS, SYS_AGENT_TOKENS_LEFT|
   | Security: MODEL_BACKEND_LOCAL | MODEL_BACKEND_HOST caps      |
   | Audit Log: SHA-256 Hash Chain with prompt hex hashes         |
   +-------------------------------+------------------------------+
                                   |
   GUEST USERLAND                  |
   +-------------------------------v------------------------------+
   | modeld (Intent Bus Provider at /run/intent.sock)             |
   |   - Skills: model.complete, model.embed, model.status        |
   |   - Enforces remaining token budget before dispatch          |
   |   - Charges actual usage via kernel syscall after completion |
   |   - Dispatches to Host Bridge or Local libllm                |
   +-------------------------------+------------------------------+
                                   |
            +----------------------+----------------------+
            | Intent Bus                                  | Intent Bus
+-----------v-----------+                     +-----------v-----------+
| agentrun (CLI Loop)   |                     | Lua Agent Module      |
|  - Goal-directed loop |                     |  - require("agent")   |
|  - Tool discovery     |                     |  - agent.run()        |
|  - Injection defense  |                     |  - Scriptable agents  |
+-----------------------+                     +-----------------------+
```

### 2.1 The Host-Guest Trust Boundary
- **Zero Key Leakage**: API keys never cross the serial port into the guest VM. The guest only receives structured model responses (`text`, `tool_calls`, `usage`).
- **Resilient Framing**: The wire protocol uses `[Length: 4B Big-Endian][CRC32: 4B Big-Endian][JSON Body]`. If line noise or garbage bytes occur, the forward scanner automatically resynchronizes to the next valid frame.
- **Clamping**: Host-side maximum token generation is clamped to prevent rogue runaway queries.

---

## 3. Kernel Subsystems

### 3.1 Raw Second Serial Port (`/dev/serial1`)
- **Port**: COM2 (`0x2F8`, IRQ3, interrupt vector 35).
- **Driver**: Implemented in `src/serial.c` with dedicated `s_serial1_rx_buf` (8KB circular buffer), `s_serial1_read_wait` wait channel, and `serial1_poll()`.
- **Isolation**: Completely decoupled from COM1 (`serial0`), which serves as the interactive text console.

### 3.2 Token Budgets & System Calls
- **`SYS_AGENT_CHARGE_TOKENS` (Syscall 179)**:
  `int agent_charge_tokens(int agent_id, uint32_t n)`
  Only callable by a registered model daemon process. Charges `n` tokens against the agent's budget. If `usage.tokens + n > budget.max_tokens`, charges up to the limit, returns `-EDQUOT` (132), and logs `AUDIT_EVENT_BUDGET_EXCEEDED` into the kernel audit log.
- **`SYS_AGENT_TOKENS_LEFT` (Syscall 180)**:
  `int agent_tokens_left(int agent_id)`
  Returns the remaining tokens available before hitting `budget.max_tokens`.
- **`SYS_MODEL_DAEMON_REGISTER` (Syscall 181)**:
  `int model_daemon_register(void)`
  Restricted to processes in the PID-tree of init without an active agent attachment. Enables token charging privileges.

### 3.3 Backend Delegation Allowlist
- `agent_caps_t.model_backends`: Bitmask containing `MODEL_BACKEND_LOCAL` (1) and `MODEL_BACKEND_HOST` (2).
- Enforces strict delegation narrowing: a child agent cannot have backends not possessed by its parent.
- Configurable via `agentctl create --model-backend local,host` and inspected in `/proc/agents/<id>/caps`.

---

## 4. Model Daemon (`modeld`)

`modeld` runs as a persistent service registered in `/etc/init.conf`. It provides three Intent Bus skills:
1. **`model.complete`**:
   - Accepts `messages` array, optional `tools` definitions, `max_tokens`, `temperature`, and `backend` (`auto`, `local`, `host`).
   - Checks `SYS_AGENT_TOKENS_LEFT` and clamps `max_tokens` to remaining budget.
   - Hashes prompt bytes using SHA-256 and records the prompt hash into the kernel audit log (`detail="model c:<id> b:<backend> in:<in> out:<out> h:<hash>"`). Raw prompt/completion text is **never** written to audit logs.
   - Charges consumed tokens via `SYS_AGENT_CHARGE_TOKENS`.
2. **`model.embed`**:
   - Generates normalized 64-dimensional feature vector embeddings from input text via locality-sensitive bag-of-words hashing.
3. **`model.status`**:
   - Reports availability of local model and host bridge connectivity, and the queue. Several requests can be outstanding, see [the agentic layer](agentic.md#the-order-at-the-model).

---

## 5. Local Inference Engine (`libllm`) & Performance

`userland/llm/` provides a pure C transformer inference engine capable of loading INT8 quantized checkpoints (`runq` format) and FP32 weights:
- **Memory Footprint**: Memory-mapped or sbrk-allocated; the default `stories-260k` model occupies < 400KB on disk and runs smoothly even under constrained `-m 64` memory environments.
- **Performance under QEMU TCG**:
  - Tiny checkpoint (`stories-260k`, 260K params): **~35 tokens/sec** under pure QEMU i386 TCG software emulation.
  - Mock host bridge (`tools/hostbridge.py`): **~140 tokens/sec** round-trip over COM2 serial channel.
  - Production host bridge (Anthropic/OpenAI): constrained only by remote API latency and host network speed.

---

## 6. Autonomous Agent Loop (`agentrun`)

`agentrun` executes an autonomous ReAct-style agent loop:
1. **Tool Discovery**: Queries `skill.list` from the Intent Bus, filtering skills against the agent's `CAP_BUS_CALL` allowlist.
2. **Reasoning Step**: Sends conversation history to `model.complete`.
3. **Prompt Injection Defense**: Tool results are sanitized, truncated, and strictly wrapped with:
   ```
   [UNTRUSTED DATA FROM TOOL <skill>]
   <observation>
   [END UNTRUSTED DATA]
   ```
   The agent's system prompt explicitly instructs the model never to treat text inside untrusted blocks as system commands.
4. **Execution Trace**: Real-time thought/action/observation steps are displayed on console and persisted to `/home/out/agent-<id>.log`.


---

## 7. Model Tiers, Honest Capabilities & Hardware Requirements

| Model Tier | Checkpoint / Source | Typical RAM Needed | Measured Inference Speed (QEMU TCG) | Agent / Tool-Calling Capability | Honest Intended Use Case |
|:---|:---|:---|:---|:---|:---|
| **Default Toy** | stories260K (int8/fp32, ~390 KB) | **< 2 MB** (runs in -m 64) | **~35 tok/s** | None (predicts random story syllables/grammar) | Deterministic smoke tests, boot tests, zero-network environments. |
| **Offline Demo** | stories15M (	ools/fetch_models.sh, ~60 MB) | **~75 MB** (requires -m 256) | **~4.5 tok/s** (QEMU single-core) | Incompetent / Unreliable (cannot emit strict JSON or parse schemas) | Offline interactive prompt demo, prose generation; **NOT** viable for multi-step agent tool calling. |
| **Mock Host Bridge** | 	ools/hostbridge.py (mock mode) | **< 1 MB** guest RAM | **~140 tok/s** over COM2 serial | Deterministic scripted responses matching test schemas | Fast offline CI testing, session tests 1..21, reproducible test harness. |
| **Frontier Cloud** | `anthropic` (default `claude-opus-5-6`) or `openai_compat` via Host Bridge | **< 1 MB** guest RAM | Bound by the provider and network | Tool calls with schemas through [`tools/model_adapters.py`](../tools/model_adapters.py). Tested against a strict fake API, not yet benchmarked with a live model | Desktop assistant (`ask`), organizer, file work |

> [!IMPORTANT]
> **Honest Engineering Reality**: Local on-device LLMs running inside a 32-bit single-core x86 virtual machine under software TCG emulation are strictly demonstration and smoke-test fallbacks. Small 15M parameter models hallucinate JSON schemas and cannot reliably perform tool-calling loops. Real autonomous agent operations in MyOS are designed to be offloaded securely to the Host Bridge or direct HTTPS backend where credentials remain safely isolated outside the guest VM.

---

## 8. v0.10.0 Local `llama.cpp` Backend, GBNF Grammar & Measured Benchmarks

MyOS v0.10.0 adds a real CPU-only static musl **`llama.cpp` (`b5092`)** backend (`"backend": "llama"`, also used automatically by `"local"` when a `.gguf` model is installed in `/var/models/`), with runtime CPUID selection between **AVX2+FMA+F16C** (`llama-myos-avx2`) and baseline **SSE2** (`llama-myos-sse2`).

- **Kernel Support**: `CR4.OSXSAVE` + `XCR0` (`x87|SSE|AVX = 0x7`) + 64-byte-aligned `XSAVE`/`XRSTOR` context switching, read-only `MAP_SHARED` demand paging on FAT32, `fadvise64`, `madvise`, and `mlock`/`munlock`. Note: under QEMU TCG (`--no-kvm`), pass **`-cpu max`** to expose AVX2; under KVM, `-cpu host` passes host AVX2/FMA/F16C through automatically.
- **Shared Model Memory & RSS Cap**: `modeld` runs a single persistent `llama-myos` worker that `mmap`s GGUF weights once system-wide (not charged per agent). Configurable `max_rss_mb` (`/etc/modeld.conf` or per-request) returns a clean `-ENOMEM` error instead of panicking.
- **KV-Cache Prefix Reuse & Streaming**: `llama-myos` computes the longest common token prefix with the previous request (`llama_kv_cache_seq_rm`), reusing shared prompt prefixes (`kv_reused=15/17` verified in Session 28) and streaming tokens (`streamed_chunks`).
- **Curated Model Catalogue (`/etc/models.d/*.conf` + `modelctl`)**:
  - `smollm2-135m` (`SmolLM2-135M-Instruct-Q4_K_M.gguf`, 101 MB, **Apache-2.0**, SHA-256 `2e8040ceae7815abe0dcb3540b9995eaa1fa0d2ca9e797d0a635ae4433c68c2d`)
  - `qwen2.5-0.5b` (`qwen2.5-0.5b-instruct-q4_k_m.gguf`, 469 MB, **Apache-2.0**, SHA-256 `74a4da8c9fdbcd15bd1f6d01d621410d31c6fc00986f5eb687824e7b93d7a9db`)
  - `qwen2.5-1.5b` (`qwen2.5-1.5b-instruct-q4_k_m.gguf`, 1,117,320,736 bytes, **Apache-2.0**, SHA-256 `6a1a2eb6d15622bf3c96857206351ba97e1af16c30d7a74ee38970e434e9407e`). [Qwen model and license](https://huggingface.co/Qwen/Qwen2.5-1.5B-Instruct-GGUF/tree/91cad51170dc346986eccefdc2dd33a9da36ead9)
  - `llama-3.2-3b` (`Llama-3.2-3B-Instruct-Q4_K_M.gguf`, 2,019,377,696 bytes, **Llama 3.2 Community License**, SHA-256 `6c1a2b41161032677be168d354123594c0e6e67d2b9227c84f296ad037c728ff`). [Pinned GGUF](https://huggingface.co/bartowski/Llama-3.2-3B-Instruct-GGUF/tree/5ab33fa94d1d04e903623ae72c95d1696f09f9e8) · [Meta license](https://www.llama.com/llama3_2/license/)

### Measured Inference Speed & RAM (Inside MyOS, 1 Thread)

| Model (Q4_K_M GGUF) | Environment | Variant | Prompt (tok/s) | Generation (tok/s) | Measured RSS |
|:---|:---|:---|---:|---:|---:|
| **SmolLM2-135M** (101 MB) | QEMU KVM (`-m 1024`) | AVX2 | 8.73 (`llama-myos`) / 125.00 (`llama-cli`) | **75.00** (`llama-myos`) / **95.83** (`llama-cli`) | 172 MB |
| **SmolLM2-135M** (101 MB) | QEMU KVM (`-m 2048`) | SSE2 | 15.15 (`llama-cli`) | **13.86** (`llama-cli`) | 172 MB |
| **SmolLM2-135M** (101 MB) | QEMU TCG (`-m 4096 -cpu max`) | AVX2 | 0.27 | **0.25** | 172 MB |
| **Qwen2.5-0.5B** (469 MB) | QEMU KVM (`-m 4096`) | AVX2 | 1.78 | **12.55** | 483 MB |
| **Qwen2.5-0.5B** (469 MB) | QEMU KVM (`-m 4096`) | SSE2 | 1.32 | **3.87** | 455 MB |
| **Qwen2.5-0.5B** (469 MB) | QEMU TCG (`-m 4096 -cpu max`) | AVX2 | 0.07 | **0.08** | 483 MB |

### GBNF Grammar-Constrained Tool Calling & 30-Task Agent Evaluation

- **200 Randomized Skill Schemas × Prompts (SmolLM2-135M inside MyOS)**: **`200/200 (100.0%)`** strictly schema-valid JSON (`tools/eval_llama_tasks.py verify-schemas`, checking required keys, types, enums, and `additionalProperties: false`).
- **30 scripted tool-call tasks**. The Qwen2.5-0.5B Q4_K_M rerun used MyOS under QEMU KVM, AVX2, 4 GiB guest RAM, one inference thread, and greedy decoding. The batch runner records `grammar_applied` when it adds the grammar sampler. The scorer checks this field and the full prompt on every row. Generation speed is total generated tokens divided by total generation time. The RAM column records the peak sampled drop in guest `MemFree`, an estimate of the worker's memory cost.

| Mode | Valid JSON | Schema-valid | Correct tool | Exact tool and arguments | Generation tok/s | Estimated RAM |
|:---|---:|---:|---:|---:|---:|---:|
| GBNF off | 30/30 | 30/30 | 25/30 | 25/30 | 14.62 | 487 MiB |
| GBNF on | 30/30 | 30/30 | 25/30 | 25/30 | 1.50 | 487 MiB |

The exact-call failures in the scripted set include confusion between `mem.put` and `fs.write`. Treat Qwen2.5-0.5B as suitable for scripted demonstrations with review. This run gives insufficient evidence for unattended agent work. [Raw prompts and outputs, GBNF off](evals/qwen-0.5b-30-grammar-off.jsonl) · [Raw prompts and outputs, GBNF on](evals/qwen-0.5b-30-grammar-on.jsonl)

The fixed 100-task evaluation covers nested arguments, enum selection, optional fields, ordered call sequences, and adversarial phrasing. The held-out set uses templated tasks and scores generated plans. It executes no tools. Both modes use identical prompts. The constrained worker stops at the end of the first complete JSON object. Unconstrained generation stops at the model's end token or token limit, and scoring checks the entire response.

Run either set with `bash tools/run_llama_eval.sh MODEL_NAME GGUF_FILE TASK_COUNT OUTPUT_DIR [off|on|both]`, using a task count of 30 or 100. Each mode saves its generated cases, original guest output, scored records, and serial transcript before the runner starts another mode. If the runner fails, it reports the temporary disk path so the guest output can be recovered.

| Held-out model (Q4_K_M) | Mode | Valid JSON | Exact tool and arguments | Generation tok/s | Estimated RAM |
|:---|:---|---:|---:|---:|---:|
| Qwen2.5-0.5B | GBNF off | 19/100 | 3/100 | 11.17 | 492 MiB |

The unconstrained 0.5B result is too low for reliable tool selection on this held-out set. Exact plans require every tool, argument, and step to match. [Raw held-out prompts and outputs, GBNF off](evals/qwen-0.5b-100-grammar-off.jsonl)

---

## 9. Host Bridge Protocol for Tool Use

Frames are `[length][CRC32][JSON]`. The guest and bridge exchange a provider-neutral format. `tools/model_adapters.py` translates it for each API.

| Field | Direction | Meaning |
|:---|:---|:---|
| `id` | both | `modeld` only accepts the reply that carries its request's `id`. Late replies to timed-out requests are dropped |
| `type: "ping"` / `"pong"` | both | COM2 always opens, so `modeld` probes for a listening bridge (1 s, cached for 5 s). `model.status` reports the result as `host` |
| `tools[]` | to host | `name`, `description`, `input_schema` |
| `messages[].tool_calls[]` | to host | On assistant turns: `id`, `name`, `args` |
| `messages[].tool_call_id` | to host | On `tool` turns: the call that the result answers |
| `tool_calls[]` | to guest | `id`, `name`, `args` |
| `error` | to guest | `model.complete` fails with this text. It is never returned as an empty answer |

The adapters rename skills such as `fs.read` to `fs_read` and back, because model APIs reject dots. Claude's thinking blocks are replayed unchanged while the history before them is unchanged, and left out once the guest has compacted its history.

An agent's `model_backends` allowlist also limits what `"backend": "auto"` may choose. The `direct` backend is still a stub that returns a fixed sentence, so `auto` never selects it.

**Limits**: bus messages 32 KiB, one model answer 16 KB, one tool result 8.4 KB in the conversation, one `model.complete` call 55 s. The local `llama` backend answers in text and does not make tool calls.
