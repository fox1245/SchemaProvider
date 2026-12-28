# SchemaProvider outside NeoGraph

These examples use the installed C++ SDK directly. They do not link NeoGraph. Install the matching **0.4.9 alpha / interface 7** SDK using the [SDK build recipe](../README.md#install-and-use-the-unstable-c-sdk), then set `SDK_PREFIX` to that installation directory. A static SDK used inside the example shared library must be built with position-independent code (`-DCMAKE_POSITION_INDEPENDENT_CODE=ON` on ELF platforms).

Both consumers load a named key using [`cppdotenv::dotenv_values`](https://github.com/fox1245/cppdotenv) without modifying the process environment. Their CMake projects fetch pinned cppdotenv source if needed; an offline build can set `FETCHCONTENT_SOURCE_DIR_CPPDOTENV` to an existing checkout. No model download or local inference runtime is needed.

Run the commands below from the SchemaProvider repository root.

## Credential-free peer

The standard-library peer implements the small buffered Chat tool loop used by both examples. It is a protocol fixture, not an LLM. Use only synthetic credentials with it; do not send a real API key to a local fixture.

```sh
printf 'EXAMPLE_API_KEY=LOCAL_EXAMPLE_SYNTHETIC_KEY\n' > examples/local.env
PEER_EXPECTED_API_KEY=LOCAL_EXAMPLE_SYNTHETIC_KEY \
  python3 examples/python-ctypes/fake_chat_peer.py 8765
```

Leave that terminal running. If the port is occupied, choose another and change the consumers' base URL. The peer validates the synthetic Authorization header when `PEER_EXPECTED_API_KEY` is set. Its default 300 ms response delay makes overlapping requests observable; `GET /stats` reports the request count and maximum requests in flight.

## Multi-family C++ quickstart (`examples/quickstart`)

```sh
cmake -S examples/quickstart -B examples/quickstart/build \
  -DCMAKE_BUILD_TYPE=Release -DCMAKE_PREFIX_PATH="$SDK_PREFIX"
cmake --build examples/quickstart/build
examples/quickstart/build/sp_quickstart \
  http://127.0.0.1:8765 example-model examples/local.env EXAMPLE_API_KEY "Add 2 and 3."
```

The credential-free peer above is a tool-loop fixture, not a chat model: it answers a request that has no tool result with a call to `add(a, b)` built from the first two integers in the user text, and it fails on a prompt without two integers. So the command above prints an empty text line, `tool calls requested: 1` and `output tokens: 7`; it proves the connection, the key header and the typed outcome, not a conversation. `sp_quickstart` declares no tools and does not run the loop; use `sp_chat_standalone` below for that. Against a hosted model, give it any prompt.

`sp_quickstart` demonstrates the lightweight ergonomic layer (`sp::descriptor::presets`, `Request::simple`, `Client(descriptor, api_key)`, `sp::as_completion`, `joined_text()`, `output_total_value()`, and `cost_nano_usd_value()`) across all five protocol families. Pass a built-in preset name (`openai-chat`, `openai-responses`, `anthropic`, `gemini`, `interactions`, `openrouter-chat`, `openrouter-responses`, `openrouter-messages`) or an `http(s)://` base URL.

### Count input tokens

With the quickstart built above, set `DOTENV` to your private dotenv file. Each command sends only a count request to the named provider. It prints the input token total and any breakdown the provider reports.

```sh
examples/quickstart/build/sp_quickstart --count-tokens gemini gemini-2.5-flash "$DOTENV" GEMINI_API_KEY "What is the highest mountain in Africa?"
examples/quickstart/build/sp_quickstart --count-tokens openai-responses gpt-5-nano "$DOTENV" OPENAI_API_KEY "What is the highest mountain in Africa?"
examples/quickstart/build/sp_quickstart --count-tokens anthropic claude-haiku-4-5 "$DOTENV" ANTHROPIC_API_KEY "What is the highest mountain in Africa?"
```

See [Count input tokens](../docs/USAGE.md#count-input-tokens) for the C++ API, multi-turn input and Google Cloud configuration.

## C++ standalone tool loop

```sh
cmake -S examples/cpp-standalone -B examples/cpp-standalone/build \
  -DCMAKE_BUILD_TYPE=Release -DCMAKE_PREFIX_PATH="$SDK_PREFIX"
cmake --build examples/cpp-standalone/build
examples/cpp-standalone/build/sp_chat_standalone \
  http://127.0.0.1:8765 example-model examples/local.env EXAMPLE_API_KEY
```

On a multi-configuration generator, build with `--config Release` and use the executable under `build/Release`.

The program creates `sp::runtime::Client`, declares `add(a,b)`, executes the requested tool locally via `message.executable_tool_calls()` (which strictly filters `ToolCallKind::ClientExecuted`), and sends its result back via `sp::Message::tool_result(...)`. Assistant history remains in the SDK's typed representation, including sealed native state. The expected final answer is `The sum is 5.`

CLI: `sp_chat_standalone <base-url> <model> <dotenv-path> <key-name> [question]`. It uses `/v1/chat/completions`, a 64-token output cap, a 10-second deadline per request, no automatic retries, and at most four tool turns. Missing credentials, failed requests, invalid tool arguments and incomplete final answers return a nonzero exit status.

For OpenAI, use `https://api.openai.com`, a tool-capable model, your private dotenv path and `OPENAI_API_KEY`. A real run incurs provider charges. No real-provider acceptance is established by the local fixture.

## Shared library → ctypes → LangGraph

```sh
cmake -S examples/python-ctypes -B examples/python-ctypes/build \
  -DCMAKE_BUILD_TYPE=Release -DCMAKE_PREFIX_PATH="$SDK_PREFIX"
cmake --build examples/python-ctypes/build
python3 -m venv examples/python-ctypes/.venv
examples/python-ctypes/.venv/bin/python -m pip install 'langgraph==1.2.14'
examples/python-ctypes/.venv/bin/python examples/python-ctypes/langgraph_agent.py \
  --base-url http://127.0.0.1:8765 --dotenv examples/local.env --key-name EXAMPLE_API_KEY
```

The library is `libsp_capi.so` on Linux, `libsp_capi.dylib` on macOS, or `sp_capi.dll` on Windows. The wrapper checks `SP_CAPI_LIBRARY` first, otherwise the example's `build/` directory. For Windows/MSVC, build with `--config Release`, set `SP_CAPI_LIBRARY` to the DLL in `build/Release`, and use `.venv\Scripts\python.exe`. Python, the shim and all native dependencies must have matching architecture; shared SDK/libcurl dependencies must be discoverable by the platform loader.

The graph executes `llm → tools → llm`: C++ performs the request and retains typed history; Python runs `add` and controls the graph. It prints the final answer plus four independent parallel graph answers. This script makes **ten requests** in the ordinary one-tool-per-chat case; use the local peer unless you intend those paid calls. `--descriptor` accepts a JSON descriptor for another Chat endpoint, with `--model`, `--dotenv` and `--key-name` selecting your deployment.

### Boundary and lifetime rules

- This is an **example-only C ABI**, not a supported SchemaProvider C API or independent Python package. It exposes text and client-executed tools for the `openai.chat` family only. Other families and typed media are SDK features, not exposed by this small wrapper.
- C++ objects, exceptions and allocators do not cross the boundary. Handles are opaque; turns and answers are UTF-8 JSON. Strings returned by the library must be freed with `sp_capi_string_free`; the ctypes wrapper does so even if UTF-8 decoding fails.
- Use `with Client(...)` and `with client.conversation(...)`, or call `close()` explicitly. Do not depend on garbage collection for native teardown. A conversation retains its SDK client after the parent handle closes; creating a new conversation from a closed client is an error.
- `ctypes.CDLL` releases the GIL during native calls. Independent conversations can share a client and overlap; one conversation serializes its sends. The Python wrapper serializes `close()` against creation/send. Raw C callers must never destroy a handle concurrently with its use.
- The shim calls the SDK's existing blocking `complete()` convenience layer; it does not add another execution engine. It is not an asyncio-native awaitable or a streaming-event bridge: `streaming=True` changes the provider wire, but this wrapper still returns one final JSON outcome. Async callers can offload it to a worker thread; cancelling that Python wait does not cancel the native request.
- Failed sends leave conversation history unchanged. Attempt evidence distinguishes whether a request may already have reached the provider; missing evidence is not permission to retry. The example does not retry a failed send automatically at the graph level.
- Reading dotenv inside C++ keeps the key out of Python variables and process-environment exports, **not out of the process**. ctypes loads the library into Python's address space. This is neither a security sandbox nor a secure-erasure guarantee; do not print or log credentials.

### Exercised scope

The examples were built and run on Linux x86_64/WSL with Python 3.12 and LangGraph 1.2.14. The local graph produced `The sum is 5.`, and four two-request chats overlapped (peer observed four requests in flight). Credential loading was checked against an accepting/rejecting synthetic header oracle. Parent-close lifetime, closed handles, repeated close and deadline-history rollback were exercised. The parent-close use-after-free was reproduced and corrected under ASan+UBSan.

Windows and macOS shared-library build/run are **not yet verified for these examples**; platform filenames and build instructions are recipes, not execution evidence. Local runs do not establish vendor media acceptance or a speedup over other clients.

## JavaScript host (WebAssembly)

`examples/js-host` wires the [host seam](../docs/USAGE.md#the-host-seam) for a JavaScript environment: a module that creates `sp::runtime::js::make_executor()` and `make_fetch_transport()` and passes them to `Client(descriptor, options, executor, transport)`, and a Node script that loads it. The module has no thread to block on, so it starts the call, returns to the event loop, and reports the outcome through a JavaScript callback. It is built with the rest of the Emscripten job (`-DSP_BUILD_JS_HOST=ON`, see the [README](../README.md#build-options-and-webassembly)) as `sp_js_host_example.js`.

```sh
OPENROUTER_API_KEY=... node examples/js-host/run.mjs build-wasm/sp_js_host_example.js <model> "Say hello." stream
```

Without `stream` the call is buffered. A fifth argument replaces the preset's base URL (a local peer, for one). The key comes from the environment and is never printed; in a browser it would be visible to the page's user, so keep it on a server you control.

`examples/js-host/custody_handoff.mjs` is the companion helper for host-backed archive custody (`-DSP_WITH_SODIUM=ON`). It transfers a 32..64-byte `Uint8Array` secret into a `sp::PreResolvedSecretSource` via `sp_custody_secret_alloc` and `sp_custody_secret_commit`, indexing `Module.HEAPU8` after any `await` (so a `WebAssembly.Memory.grow` cannot leave a stale view) and zeroing both the `Uint8Array` and the transfer region of `HEAPU8` in `finally`. Keys must never be JavaScript strings; after a WebAssembly trap the host must discard the module instance and its memory because C++ destructors and memory wipes did not run; in a browser, run the custody-holding WebAssembly module inside a dedicated Web Worker so main-thread scripts do not share its linear memory.

## Gemini Live & Live Interactions

[`examples/gemini-live`](gemini-live/README.md) links `SchemaProvider::runtime` and `SchemaProvider::transport` to run live WebSocket sessions against `gemini-live-duplex-1` (2-step REST live session + ephemeral `auth_tokens` custody + `interaction.connect` + `interaction.complete` + token revocation, or 1-step `interaction.create`) and `gemini-live-1` (`BidiGenerateContent`). It streams 16 kHz mono PCM input with continuous zero-PCM keepalives, receives 24 kHz mono PCM replies and live transcripts, prices cumulative duration and token usage via `sp::pricing::estimate`, and can write the resulting dialogue to a RIFF PCM WAV file such as [`examples/gemini-live/sample_conversation.wav`](gemini-live/sample_conversation.wav) (`938,444` bytes, `19.55 s`, `24 kHz 16-bit mono`). See [gemini-live/README.md](gemini-live/README.md) for build and run commands.

## OpenAI GPT-Live

[`examples/openai-live`](openai-live/README.md) links `SchemaProvider::runtime` and `SchemaProvider::transport` to run full-duplex WebSocket sessions against OpenAI GPT-Live (`gpt-live-1.2` on `/v1/live/sessions`, `sp::realtime::Endpoint::OpenAILive`, `sp::realtime::LiveRole::Primary`). It provides `commentary` mode (mute/unmute + `session.commentary.append` -> 24 kHz PCM reply) and `duplex` mode (24 kHz PCM TTS uplink -> user ASR + spoken reply), closes via `session.close`, prices cumulative duration via `sp::pricing::estimate`, and can write the output to a 24 kHz 16-bit mono RIFF PCM WAV file. See [openai-live/README.md](openai-live/README.md) for build and run commands.

## Other C++ agent frameworks

[`RunEdgeAI/agents.cpp`](https://github.com/RunEdgeAI/agents.cpp) documents hosted-provider integrations, tools and workflow patterns. [`mozilla-ai/agent.cpp`](https://github.com/mozilla-ai/agent.cpp) documents local agents tightly coupled to llama.cpp and explicitly says it is not intended for external LLM APIs. These are primary-source discoveries, not built SchemaProvider integrations or performance comparisons. SchemaProvider is a protocol client; it does not require an agent framework at all.
