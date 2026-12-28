<div align="center">

<img src="assets/logo.svg" width="160">

# SchemaProvider

**Multi-vendor LLM client for C++20 with typed errors, usage and per-call knobs.**

[![License: MIT](https://img.shields.io/badge/license-MIT-blue.svg)](LICENSE)
[![C++20](https://img.shields.io/badge/C%2B%2B-20-blue.svg)](CMakeLists.txt)

</div>

---

> [!WARNING]
> **No Warranty / Use Strictly at Your Own Risk:** SchemaProvider is a volunteer, pre-1.0 open-source project provided strictly **"AS IS"** with no warranty, no support obligation, and no security or maintenance SLA. All operational, financial, security, legal, and compliance risks of using, linking, or redistributing this software rest solely with the user. See [Disclaimer and Limitation of Liability](#disclaimer-and-limitation-of-liability), [SECURITY.md](SECURITY.md), and [LICENSE](LICENSE).

SchemaProvider is a C++20 client for five LLM API families: Chat Completions, Responses, Messages, Gemini generate and Interactions. A **family** is a wire protocol, not a model or endpoint operator. Each family has a typed request encoder and response codec; the runtime supplies HTTP/SSE transport, deadlines, cancellation and owned results.

The current package is **0.4.9 alpha**, with interface revision **7** and shared-library generation **7**. Rebuild and reinstall consumers with matching headers and libraries: typed `Media` replaces `Image`, request controls grow, generated media joins owned outcomes/events, and the client gains the non-chat endpoints (images, decisions, embeddings, rerank, moderation, speech, transcription, video jobs, files, batches, token counts) and realtime WebSocket sessions. 0.4.1 adds [host archive custody](docs/USAGE.md#host-native-archive-custody): encrypted, authenticated records kept in the host's own storage under a host key source, built when libsodium is found. 0.4.2 adds [cost bounds and estimates of non-chat endpoint calls](docs/USAGE.md#the-bound-of-an-endpoint-call), takes the per-provider facts the encoders had in code from the descriptor policy (credential schemes, API routes, control rules, provider limits, the families of the model listings) and gives a Chat custom voice its own field; the grown public structs carry capability bits 18 to 22, so consumers rebuild. 0.4.3 bounds and estimates [batches](docs/USAGE.md#the-bound-of-an-endpoint-call) from the requests they carry, bounds embeddings at a routing gateway at the request's price cap, prices request extensions that change the rate (Messages fast mode, inference geography) from the policy, covers image output and refuses listed prices it cannot read at a routing gateway, and gives every refusal its reason code where it is raised; capability bits 23 and 24 mark the grown structs. 0.4.4 adds [a cost bound for one model response of a realtime session](docs/USAGE.md#realtime-sessions) from the host-stated input and the setup's output cap (capability bit 25). 0.4.5 adds [provider-side search stores](docs/USAGE.md#non-chat-endpoints) (OpenAI vector stores, Google file search stores), OpenRouter's Files API and Batch API with a bound at the batch tier's route ceiling, assets in an OpenRouter decisions request, a price for cached audio input, the default origins of the model listings as policy data, and an installed `request_controls::check_routing`; capability bits 26 to 28 mark the grown structs. 0.4.6 bounds and estimates a request that may carry image input at the catalogue's `input_image` rate. 0.4.7 keeps a routing gateway's per-endpoint rows (provider, tag, quantization, limits, prices) in the catalogue for the models a refresh reads (capability bit 29). 0.4.8 adds an optional schema-driven gRPC and gRPC-Web client component (`sp_grpc` / `SchemaProvider::grpc`, `-DSP_BUILD_GRPC=ON`), a fail-closed Linux `inotify` cache for `NativeArchive` capacity queries, generic `routed_origins` decoupled from OpenRouter-only wire extensions and route ceilings, and `DescriptorPolicy::with_origin_auth` for lightweight per-origin auth scheme overrides. 0.4.9 adds OpenAI GPT-6 catalogue models (`gpt-6`, `gpt-6-mini`, `gpt-6-nano`), `max` reasoning effort, persistent reasoning, background `response_jobs` lifecycle polling/cancellation/deletion/compaction, `ClockTool`/`VideoReadTool`, direct Responses audio/video inputs, and 12-hour prompt cache writes (`cache_write_12h`, capability bit 31); plus Google `gemini-live-1` and `gemini-live-duplex-1`, the `live_interactions` full-duplex WebSocket codec (`GoogleLiveInteractionsCodec`), 3-lane `realtime::Session` pacing (`idle_keepalive_interval`, latest-wins `VideoFrame`), ephemeral `auth_tokens` custody (`auth_tokens::Create`/`Delete`), hybrid duration+token pricing (capability bit 32), and the standalone `examples/gemini-live` example. See [media inputs and outputs](docs/USAGE.md#media-inputs-and-generated-outputs) and the [interface 6-to-7 migration](docs/MIGRATION.md#from-interface-6-to-7). Provider-reported monetary metadata remains separate from token counts, estimates and invoices. Native archive file storage remains v3 (`spna3`), host custody records (format version 1) use `spna4:` references, and portable history remains v2; policy/native binding compatibility is checked independently. Neither the linked-interface check nor shared-library version promises source or cross-toolchain ABI compatibility. Earlier interface 3–6 execution records retain their original scope.

## Why SchemaProvider exists

Most C++ LLM wrappers treat vendor APIs as interchangeable JSON-over-HTTP endpoints. In multi-turn tool and reasoning loops, that assumption breaks silently:

| Failure Mode | Typical Thin Wrapper / Naive Client | SchemaProvider |
| :--- | :--- | :--- |
| **SSE stream drops after `HTTP 200` before terminal frame** | Returns truncated text as a normal completion | Fails closed with `ErrorKind::Truncated` and preserves partial output in `Failure::partial` |
| **Multi-turn reasoning & thought signatures** (Claude `signature`, OpenAI `encrypted_content`, Gemini `thoughtSignature`) | Drops or flattens reasoning blocks, breaking subsequent tool-result turns or corrupting state | Seals provider-authentic `NativeReplay` with HMAC-SHA256 lineage and verifies descriptor/model/config digests before replay |
| **Server-executed vs. client-executed tools** (`web_search`, `code_execution`, MCP approval vs. local function calls) | Mixes all tool calls into one list, tricking the host into executing server-side tools locally | Explicitly classifies `ToolCallKind::{ClientExecuted, ServerExecuted, ApprovalRequest}`; `executable_tool_calls()` returns only `ClientExecuted` |
| **Token usage & gateway cost reporting** | Conflates missing counters with `0` and loses floating-point USD precision | Distinguishes `std::nullopt` (**unknown**) from `0` (**known zero**) with `Evidence`, and converts OpenRouter USD to integer `nano_usd` |
| **Vendor fact drift** (new model rules, header versions) | Hardcodes model names in C++, so each vendor change is a rebuild, or forwards whatever fields the caller supplies | Keeps vendor facts in a closed, bounded policy that `load_policy_bundle_file()` can load at startup and pin by SHA-256 identity; request fields stay typed per family |

## Performance (model-free SDK comparison)

Measured against a model-free local mock TLS peer using the reproducible [SDK comparison harness](benchmarks/sdk_comparison/README.md) (**closed-loop** service time at fixed concurrency, not model inference or network latency). All rows run HTTP/1.1 over TLS with peer CA verification (1 system + 1 user message, `max_tokens=256`, 1,213-byte reply, 50 SSE text deltas when streamed, `reps=3` fresh processes per cell; `n=20` for cold start).

- **Host & toolchain:** AMD Ryzen 7 5800X (x86_64 Linux), client pinned to 2 physical cores, 4 mock peer worker processes pinned to 4 separate cores; `gcc 13.3.0`, `OpenSSL 3.0.13`, `rustc 1.100.0`, `libcurl 8.5.0` (system) and `libcurl 8.23.0` (private build).
- **Contenders:** SchemaProvider `0.4.9` at commit `32db1df` (Phase 4B, measured from the identical uncommitted tree on top of `dae3246c13ad`) built with `neojson v0.2.1`; `genai (Rust)` `0.7.1-WIP` (`06eca2124811`); and the `null-curl` C floor (`libcurl 8.5.0`, no parsing or validation).
- **Per-request work & pooling:** SchemaProvider performs typed request encoding, policy admission, per-request deadline/stall timers, bounded queues with back-pressure, stream causality and terminal-evidence checks, and owned immutable outcomes on every request. Both `null-curl` and `SchemaProvider` opened zero new connections during every measured window.

### Streamed (50 SSE text deltas; `req/s · client CPU µs/req`)

| API · Concurrency | `null-curl` (8.5.0) | `SchemaProvider` (libcurl 8.5.0) | `SchemaProvider` (libcurl 8.23.0) | `genai (Rust)` |
|---|---:|---:|---:|---:|
| OpenAI · `c=1` | 2,140 · 72.4 µs | 1,392 · 311 µs | **1,474 · 300 µs** | 762 · 1,036 µs† |
| OpenAI · `c=32` | 9,866 · 91.7 µs‡ | 8,113 · 238 µs | **8,401 · 231 µs** | 5,254 · 352 µs† |
| OpenAI · `c=128` | 10,677 · 90.6 µs‡ | 7,658 · 257 µs | **7,823 · 249 µs** (`p50 15.6 ms`) | 5,167 · 377 µs† (`p50 24.2 ms`) |
| Anthropic · `c=1` | 2,182 · 70.3 µs | 1,442 · 302 µs | **1,507 · 298 µs** | 1,004 · 705 µs† |
| Anthropic · `c=32` | 10,224 · 88.5 µs‡ | **8,537 · 223 µs**‡ | 7,687 · 245 µs‡ | 6,813 · 244 µs† |
| Anthropic · `c=128` | 10,778 · 91.1 µs‡ | **8,871** · 222 µs | 8,827 · **217 µs**‡ (`p50 14.0 ms`) | 6,720 · 277 µs† (`p50 17.6 ms`) |

### Buffered (`req/s · client CPU µs/req`)

| API · Concurrency | `null-curl` (8.5.0) | `SchemaProvider` (libcurl 8.5.0) | `SchemaProvider` (libcurl 8.23.0) | `genai (Rust)` |
|---|---:|---:|---:|---:|
| OpenAI · `c=1` | 2,693 · 61.1 µs | **2,499** · 91.5 µs | 2,367 · 104 µs | 2,453 · **85.4 µs** |
| OpenAI · `c=8` | 12,277 · 62.9 µs | 11,319 · 110 µs | 11,376 · 118 µs | **11,760 · 102 µs** |
| OpenAI · `c=32` | 14,825 · 65.2 µs‡ | 14,546 · 116 µs‡ | **15,055** · 115 µs‡ | 14,896 · **110 µs**‡ |
| OpenAI · `c=128` | 15,211 · 63.9 µs‡ | 13,594 · 119 µs‡ | 14,302 · 117 µs‡ (`p50 7.15 ms`) | **15,158 · 111 µs**‡ (`p50 7.23 ms`) |
| Anthropic · `c=1` | 2,823 · 59.1 µs | 2,320 · 103 µs | **2,389** · 107 µs | 2,322 · **80.9 µs** |
| Anthropic · `c=128` | 15,167 · 65.7 µs‡ | 14,251 · 121 µs‡ | 12,240 · 115 µs‡ | **14,764 · 107 µs**‡ |

### Cold start, footprint, and peak RSS

| Metric | `null-curl` (8.5.0) | `SchemaProvider` (libcurl 8.5.0) | `SchemaProvider` (libcurl 8.23.0) | `genai (Rust)` |
|---|---:|---:|---:|---:|
| Cold start (`n=20`, median) | 11–12 ms | 16 ms | **12–13 ms** | 35–37 ms |
| Stripped binary | 0.02 MB | **6.08 MB** | **6.08 MB** | 8.65 MB |
| Peak RSS (`c=1` / `c=128` buffered) | 13 / 22 MiB | 20–21 / 35 MiB | 15–16 / 27–28 MiB | **10 / 18 MiB** |

- ‡ The mock peer used at least 80% of the cores it could use during the window, so throughput and latency measure the peer ceiling as well as the client.
- † `genai (Rust)` stops polling streamed response bodies at the terminal event (`[DONE]` / `message_stop`), so connections are not always returned to `reqwest`'s pool and new connections opened in streamed windows.
- See [benchmarks/sdk_comparison/README.md](benchmarks/sdk_comparison/README.md) for the full method, fairness rules, and multi-language reference sessions (including Python SDKs, Vercel AI SDK on Node, and ClickHouse `ai-sdk-cpp`).

## Install and use the unstable C++ SDK

Build prerequisites are CMake 3.20+, a C++20 compiler and standard library implementing `std::stop_token`, Python 3 for configuration generation, standalone Asio headers, libcurl 7.88+ and either yyjson or neojson `>= 0.2.1` (`-DSP_JSON_BACKEND=NEOJSON -DNEOJSON_ROOT=...`). Asio and libcurl belong to the transport only: a runtime-only or WebAssembly build needs neither (see [build options](#build-options-and-webassembly)). Supply an installed JSON backend library or its source tree; configuration does not download dependencies. The SDK libraries have no OpenSSL dependency: SHA-256, HMAC-SHA256, constant-time comparison and operating-system entropy are implemented in-tree (`src/crypto`). TLS comes from your libcurl's backend, and the test suite uses the `openssl` command-line tool only to generate throwaway certificates (its optional `crypto_openssl_differential` check also links OpenSSL's libcrypto into that one test when the development files are installed).

```sh
cmake -S . -B build-sdk -DSP_BUILD_TESTS=OFF -DSP_BUILD_CANARY=OFF \
  -DBUILD_SHARED_LIBS=OFF -DCMAKE_INSTALL_PREFIX="$PWD/install-sdk" \
  -DYYJSON_ROOT="$YYJSON_ROOT"
cmake --build build-sdk
cmake --install build-sdk
```

Use a separate build directory and `-DBUILD_SHARED_LIBS=ON` for shared libraries. Set `CMAKE_PREFIX_PATH` to the installation prefix in your consumer project:

```cmake
cmake_minimum_required(VERSION 3.20)
project(first_request LANGUAGES CXX)
find_package(SchemaProvider 0.4.9 EXACT CONFIG REQUIRED)
add_executable(first_request main.cpp)
target_link_libraries(first_request PRIVATE SchemaProvider::transport)
target_compile_features(first_request PRIVATE cxx_std_20)
```

For a reproducible deployment, pin the exact package version you built. The installed targets are `SchemaProvider::{core,json,descriptor,codecs,wire,transport,runtime,js_host}`; `transport` exists only when the package was built with the libcurl transport and `js_host` only with `SP_BUILD_JS_HOST`. An application that constructs a `Client` with `Client(descriptor, Options)` links `SchemaProvider::transport`, the libcurl backend, which brings the runtime and everything below it. `SchemaProvider::runtime` alone is for code that only uses a `Client` somebody else constructed, or that constructs one over its own executor and HTTP transport with `Client(descriptor, Options, executor, transport)` ([the host seam](docs/USAGE.md#the-host-seam)), and must not load libcurl. Public headers use names such as `<runtime/client.h>` and `<core/value.h>`; the target exports the `include/SchemaProvider` include root.

### Build options and WebAssembly

| Option | Default | Effect |
|---|---|---|
| `SP_BUILD_TRANSPORT` | `ON`; `OFF` on WebAssembly | `ON` requires libcurl 7.88+ and Asio and builds `sp_transport`, the libcurl backend and the public `Client(descriptor, Options)` constructor. `AUTO` builds it only when libcurl is found. `OFF` never does, and then `sp_runtime` and everything below it configure and build without libcurl or Asio. |
| `SP_BUILD_JS_HOST` | `OFF` | Emscripten with `SP_THREADS=OFF` only. Builds `sp_js_host`, the reference host for a JavaScript environment: an executor over `queueMicrotask` and `setTimeout`, and an HTTP transport over `globalThis.fetch`, `ReadableStream` and `AbortController`. It uses neither Asyncify nor JSPI nor `<emscripten/fetch.h>`. With `SP_BUILD_RUNTIME_TESTS=ON` it also builds its Node test and the example. |
| `SP_THREADS` | `ON`; `OFF` on WebAssembly | `OFF` drops `-pthread` and `Threads::Threads`, defines `ASIO_DISABLE_THREADS` (exported to consumers by the CMake targets) and removes the default worker pool: a `Client` needs an executor the host supplies. The transport needs threads, so `SP_THREADS=OFF` cannot build it. |
| `SP_WITH_SODIUM` | `AUTO` | Builds host-native archive custody (`<core/native_archive_custody.h>`, `spna4:` record references) with libsodium `>= 1.0.19` (`1.0.22` pinned in [`config/dependencies.json`](config/dependencies.json), fetched/built by `tools/fetch_libsodium.py`). `AUTO` uses libsodium when found, `ON` requires it, and `OFF` builds the unavailable stub (`ErrorKind::Unsupported`, `archive.custody.unavailable`). Pass `-DSODIUM_ROOT=<prefix>` for a non-system prefix, and `-DSODIUM_USE_STATIC_LIBS=ON` on Windows when linking a static library without a CMake config target. |

`-DSP_BUILD_TESTS=OFF -DSP_BUILD_CANARY=OFF` are required with a transport-free build (the complete suite exercises the transport); `-DSP_BUILD_RUNTIME_TESTS=ON` builds the tests that do not need it. An installed package built without the transport still answers `find_package(SchemaProvider CONFIG REQUIRED COMPONENTS runtime)`, and `COMPONENTS transport` then fails.

A WebAssembly target is Emscripten, tested with 6.0.13; a WASI toolchain (`CMAKE_SYSTEM_NAME=WASI`) takes the same defaults but has not been built. The runtime builds and its test runs under Node. The CI job in [.github/workflows/sdk-wasm.yml](.github/workflows/sdk-wasm.yml) does exactly this:

```sh
emcmake cmake -S . -B build-wasm -G Ninja -DCMAKE_BUILD_TYPE=Release \
  -DYYJSON_ROOT="$YYJSON_ROOT" -DSP_BUILD_TESTS=OFF -DSP_BUILD_CANARY=OFF -DSP_BUILD_RUNTIME_TESTS=ON \
  -DSP_BUILD_JS_HOST=ON
cmake --build build-wasm
node build-wasm/sp_host_runtime_tests.js
node tests/js_host_test.mjs build-wasm/sp_js_host_tests.js build-wasm/sp_js_host_example.js
```

The second test runs a buffered and an SSE chat through the JavaScript host, and the [example](examples/README.md#javascript-host-webassembly), against an HTTP server that the test starts in the same Node process. `ctest` runs both.

Exceptions are required: the runtime returns its configuration errors by catching them. The Emscripten build adds `-fexceptions` (and exports it with the targets) unless `CMAKE_CXX_FLAGS` already names `-fexceptions` or `-fwasm-exceptions` (the runtime test also passes under Node with `-DCMAKE_CXX_FLAGS=-fwasm-exceptions`), and configuration stops if exceptions are disabled. A host supplies the executor and the HTTP transport through [the host seam](docs/USAGE.md#the-host-seam), and `SP_BUILD_JS_HOST` builds one for JavaScript environments. What does not exist on WebAssembly yet: realtime sessions (the seam reserves a byte-stream hook for WebSocket and nothing implements it) and directory-backed native archive custody (it has no file backend, so `NativeArchive::provision` and `open` return an `ErrorKind::Unsupported` error and nothing is stored; host-backed custody via `NativeArchive::open_custody` and `PreResolvedSecretSource` is available with `-DSP_WITH_SODIUM=ON`). See [single-thread and WebAssembly hosts](docs/USAGE.md#single-thread-and-webassembly-hosts).

## First request

This complete program talks to a local Chat Completions peer and prints its text. It needs no model, credentials or paid API. Save it as `main.cpp` and run the [local peer recipe](docs/USAGE.md#run-the-first-request-without-a-hosted-api) before starting the executable.

```cpp
#include <runtime/client.h>
#include <chrono>
#include <iostream>

int main() {
    try {
        sp::runtime::require_interface_contract(
            sp::EXPECTED_INTERFACE_REVISION, sp::capability::RequiredProvider);
        sp::runtime::Client client(
            sp::descriptor::presets::loopback_chat("http://127.0.0.1:8765"));

        sp::runtime::RunOptions run;
        run.streaming = false;
        run.deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
        auto result = client.complete(
            sp::chat::Request::simple("example-model", "Say hello.", 64), run);

        if (const auto* error = sp::as_error(result)) {
            std::cerr << error->safe_message << '\n';
            return 2;
        }
        const auto& completion = *sp::as_completion(result);
        std::cout << completion.joined_text() << '\n';
        if (const auto out_tokens = completion.usage.output_total_value())
            std::cout << "output tokens: " << *out_tokens << '\n';
        else
            std::cout << "output tokens: unknown\n";
    } catch (const sp::descriptor::ConfigError& error) {
        std::cerr << error.pointer << ": " << error.expected << '\n';
        return 3;
    } catch (const sp::runtime::InterfaceContractError& error) {
        std::cerr << error.what() << '\n';
        return 4;
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
```

With the linked local peer running, expected output is:

```text
Hello.
output tokens: 0
```

Built-in presets in `sp::descriptor::presets` (`openai_chat`, `openai_responses`, `anthropic_messages`, `google_generate()` (every model) or `google_generate(model)`, `google_interactions`, `openrouter_chat`, `openrouter_responses`, `openrouter_messages`, and `loopback_chat`) construct validated descriptors through `sp::descriptor::load`. Each protocol family also provides `Request::simple(model, prompt_or_history, max_tokens, system_prompt)`, while `Completion` and `Message` expose read-only projections (`joined_text()`, `joined_thinking()`, `first_refusal()`, `executable_tool_calls()`, `invalid_tool_calls()`) alongside the full `std::variant` AST.

For a hosted endpoint, pass credentials through `sp::runtime::Client(descriptor, std::move(api_key))` or `sp::runtime::Options::with_api_key(...)` (or load a custom HTTPS descriptor via `sp::descriptor::load`). Do not put credentials in descriptor JSON or print encoded request bodies. [Configuration and credential rules](docs/USAGE.md#descriptors-credentials-and-defaults) explain validation and defaults.

To [count input tokens](docs/USAGE.md#count-input-tokens) before generating a reply, pass `sp::tokens::GooglePrompt::simple(model, prompt)` or `sp::tokens::Count{request}` to `client.complete`. The [quickstart](examples/README.md#count-input-tokens) supports `--count-tokens` for Gemini, OpenAI Responses and Anthropic Messages.

## Owned requests, results and configuration

The typed SDK replaces descriptor interpretation with family code and closed immutable configuration. Encoders own message ordering, tool validation and native replay checks; codecs own stream causality, usage meaning and terminal evidence. Interface 4 adds declared reasoning/tool/sampling controls, Responses provider-held cursors and an explicit Gemini portable-history path without restoring the interpreter. JSON supplies admitted routes, bindings, stop mappings, defaults and model/error facts; it cannot add loops, callbacks, templates or event actions.

When a vendor introduces a new model rule or header version between C++ releases, hosts can load an external policy bundle at startup with `sp::descriptor::load_policy_bundle_file(path, expected_sha256_hex)` (or `load_policy_files`) without recompiling the SDK; a nonempty `expected_sha256_hex` must equal the policy's identity or the load fails. Request fields remain the typed members of each family's request struct. See [descriptors, credentials and defaults](docs/USAGE.md#descriptors-credentials-and-defaults).

Use `Client::prepare()` when your host must validate and inspect a request before persisting a dispatch receipt or claiming a budget. Preparation encodes once, reserves a bounded slot and keeps the original deadline, but sends nothing. Move the resulting `PreparedRequest` into `start()` or `complete()` once. Dropping it releases the slot. The direct `complete(Request, RunOptions)` and `start(Request, RunOptions, Callbacks)` paths prepare internally.

[The usage guide](docs/USAGE.md) covers family-specific controls, deployment headers, asynchronous callbacks, backpressure, failures, nullable usage, raw observations, native continuation and the distinct Responses cursor/Gemini portable-history paths. [The migration guide](docs/MIGRATION.md) maps removed NeoGraph APIs to the typed boundary and explains the interface 3→4 source cutover.

## Relationship to NeoGraph

SchemaProvider can run without NeoGraph. The SDK owns protocol requests, transport, codecs and outcomes. NeoGraph's `neograph::llm::SchemaProvider` adapter owns the coroutine/cancellation bridge and host delivery policy. Graphs, tool execution, budgets, journals and run identity remain NeoGraph responsibilities. The adapter's `Provider::prepare` plus `dispatch`/`invoke` is distinct from the SDK's `Client::prepare` plus `start`/`complete`.

For other hosts, see the [standalone C++/cppdotenv and shared-library/ctypes/LangGraph examples](examples/README.md). The C ABI shim is example-only and keeps typed history inside C++; it is not a separate SDK Python package or a stable product ABI.

The old NeoGraph `Provider::complete`, `OpenAIProvider`, `RateLimitedProvider` and descriptor interpreter are removed, without compatibility shims. Standalone image endpoints, Veo operations and OpenRouter Decisions remain separate typed NeoGraph clients; this SDK covers artifacts received within supported chat protocols, not those endpoints. NeoGraph ships its own Python bindings; other Python hosts can build the example shim above. Native Bedrock/Vertex authentication and Responses WebSocket are outside the current SDK.

## Documentation and evidence

- [Usage](docs/USAGE.md): runnable local first use, configuration, request controls and result handling.
- [Migration](docs/MIGRATION.md): interface 7 media cutover, earlier interfaces and the NeoGraph adapter boundary.
- [Design](docs/DESIGN.md): current architecture, with labeled historical proposals.
- [Conformance](docs/CONFORMANCE.md): separately scoped execution records, behavioral properties and remaining gates.
- [PoC and historical evidence](docs/POC_PLAN.md): separate cohort-scoped results, including the old-ABI lossless NO-GO and interface 3 typed-cutover provenance.
- [Roadmap](docs/ROADMAP.md): implemented work versus unclaimed release/platform/vendor gates.
- [Research](docs/RESEARCH.md) and [decisions](docs/decisions/): source-linked rationale; external papers are not proof of SDK behavior.
- [SDK comparison harness](benchmarks/sdk_comparison/README.md): a reproducible comparison of this SDK with other LLM client SDKs against a mock peer. It holds the method, the pins, the tooling, and committed reference sessions under `benchmarks/sdk_comparison/results/`.
- [SDK benchmark records](benchmarks/current-sdk-benchmark-results.json) and [summary](benchmarks/current-sdk-summary.json): model-free protocol/ownership measurements, not model inference speed.
- [Qualification summary](config/qualification-final-summary.json): the paid baseline achieved 293/300 pairs, not an all-family pass. Google carrier acceptance does not prove signature validation or native consumption. That campaign has no remaining authorized calls.
- [Security policy](SECURITY.md): best-effort vulnerability reporting with no SLA or maintenance commitment.

## Disclaimer and Limitation of Liability

SchemaProvider is a personal, pre-1.0 open-source software project provided strictly **"AS IS" and "AS AVAILABLE"**, with **all faults** and **without warranty of any kind**, whether express, implied, statutory, or otherwise — including, without limitation, implied warranties of merchantability, fitness for a particular purpose, title, quiet enjoyment, accuracy, security, uninterrupted operation, or non-infringement.

**ALL RISK ARISING FROM ACCESSING, COMPILING, CONFIGURING, INTEGRATING, EXECUTING, DEPLOYING, LINKING, OR REDISTRIBUTING THIS SOFTWARE RESTS SOLELY AND EXCLUSIVELY WITH THE USER.** By using this project, you acknowledge and agree that:

- **No liability:** To the maximum extent permitted by applicable law, in no event shall the author(s), maintainer(s), contributor(s), or copyright holder(s) be liable for any direct, indirect, incidental, special, exemplary, consequential, or punitive damages, or any loss of profits, revenue, savings, data, goodwill, business interruption, service downtime, security breach, or procurement of substitute goods or services, arising out of or in any way connected with the use of or inability to use this software, regardless of the theory of liability (contract, tort, negligence, strict liability, indemnity, or otherwise), even if advised of the possibility of such damages.
- **API billing, cost bounds, and estimates:** Token counts, catalogue prices, cost bounds, and monetary estimates produced by this SDK are informational software outputs only — not provider invoices, spending guarantees, or financial controls. You are solely responsible for all API fees, overages, rate limits, quota consumption, and provider account charges.
- **Credentials, data, and external outputs:** You are solely responsible for safeguarding API keys, tokens, TLS configuration, archive encryption keys, host storage, prompts, and outputs, and for verifying any content, tool calls, or actions produced by third-party endpoints or models.
- **Third-party and transitive dependencies:** This software relies on or optionally integrates with external, system, and transitive libraries and upstream services. No warranty is made that any dependency, pre-built artifact, or build environment is free of defects or vulnerabilities (including CVEs). You are solely responsible for auditing, pinning, updating, patching, rebuilding, and satisfying all third-party license and attribution obligations (see [THIRD_PARTY_NOTICES.md](THIRD_PARTY_NOTICES.md)) for anything you deploy or redistribute.
- **No maintenance, support, or SLA:** There is no obligation to maintain this repository, review issues or pull requests, fix bugs, backport patches, respond to vulnerability reports, or continue development. Any updates or support are purely voluntary and may stop at any time without notice (see [SECURITY.md](SECURITY.md)).
- **Not for high-risk environments:** This software is not designed, tested, or certified for life-support, medical, aviation, nuclear, emergency response, safety-critical control, financial, or legal decision-making systems where failure could lead to death, personal injury, property loss, or severe financial or regulatory harm.

This section summarizes and reinforces the warranty disclaimer and limitation of liability in [LICENSE](LICENSE) (MIT License) without altering or restricting the permissions granted under MIT, and without claiming to waive any liability that cannot lawfully be excluded under applicable mandatory law. Nothing in this repository constitutes legal, security, or compliance advice.

## License

MIT. See [LICENSE](LICENSE), [THIRD_PARTY_NOTICES.md](THIRD_PARTY_NOTICES.md), and [SECURITY.md](SECURITY.md).
