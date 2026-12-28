# Using the interface 7 SDK

Start with the complete [README program](../README.md#first-request). This guide explains what that program owns and how to extend it. Installed declarations, not historical sketches in DESIGN, define the API.

Source references: [runtime request/handle API](../src/runtime/client.h), [owned values/outcomes](../src/core/value.h), [descriptor admission](../src/descriptor/descriptor.h), [immutable policy](../src/descriptor/policy.h) and [native archive](../src/core/native_archive.h). Request-family headers named below define the controls; historical names such as `JsonValue`, `Client::option` and `ForeignReasoning` are not current declarations.

## Provider-reported costs

`Completion::usage.provider_cost` and `Failure::partial.usage.provider_cost` separate monetary metadata from integer token counts. The fixed-size object has optional `total`, `upstream_total`, `upstream_input` and `upstream_output` amounts, four matching `CostStatus` entries in that order, optional `is_byok`/`byok_status`, `CostSource` and independent `UsageQuality`. Amounts carry `Evidence::Reported` and `CostRounding::CeilingShortestDecimal`. No monetary leaves enter `Usage::extra` or token totals.

One `UsdAmount::nano_usd` is 1e-9 USD. The parser keeps no lexeme, so conversion recovers the shortest decimal that round-trips to the parsed binary64 value (the provider's own decimal whenever it had at most 17 significant digits) and converts that decimal exactly with integer arithmetic. It rounds upward only when that decimal has a nonzero digit beyond the ninth fractional place: `0.1` is `100000000`, `1.5e-06` is `1500` and `0.00029` is `290000` nanoUSD, so reported upstream input plus output equals the reported total, while `1.0000000001` is `1000000001` and positive subnano amounts round up to one. Reported zero stays present zero. Amounts above 2^53 nanoUSD lack the admitted precision, and values reaching the uint64 range overflow. `Missing`, `Malformed`, `PrecisionExceeded`, `Overflow`, `UnknownCurrency` and `Conflict` remain explicit unavailable statuses, not invented zero. Only policy-admitted OpenRouter origins have known USD monetary semantics; arbitrary gateways retain unknown-currency status and raw metadata.

Each reported usage object replaces its monetary snapshot, clearing stale omitted values. The enclosing `Usage::stage` is partial for updates/failures and final on successful commit. Read status/source/stage before using any amount; malformed monetary metadata does not discard otherwise-valid text or relax token-counter validation. Raw envelopes/events remain available. The JSON parser remains strict, so invalid nonfinite JSON and overflow-to-infinity can fail before cost projection; a decimal with more than 17 significant digits was already rounded by binary64 parsing and is converted from its shortest round-trip form.

OpenRouter Chat and Messages report upstream input/output using `upstream_inference_prompt_cost` / `upstream_inference_completions_cost`; Responses uses `upstream_inference_input_cost` / `upstream_inference_output_cost`. They project into the same typed `upstream_input` / `upstream_output` fields. When both spellings are supplied they must agree as parsed binary64 values before quantization; different values become `Conflict`, unavailable amount and inconsistent monetary quality even if both would round into the same nanoUSD bucket. A null/missing primary can use a known alternate. Both raw values remain retained; no arbitrary winner or arithmetic guess is introduced.

Provider-reported costs are not invoices, catalogue estimates (see [pricing by the catalogue](#pricing-by-the-catalogue)) or budget authority. This projection does not change a grant, refund an unknown hold, estimate a missing amount, or settle cumulative spending automatically. The qualification catalogue/meter keeps its existing integer microUSD arithmetic, conservative unknown holds and nonrenewable authorization lineage.

The monetary snapshot describes the currently observed wire attempt, not an automatically accumulated bill for every retry of one logical operation. Keep `AttemptEvidence::prior_usage_unknown` alongside it: an earlier attempt can incur unreported usage, even when the final attempt reports zero. Cost-only metadata (including reported zero or BYOK false) prevents the runtime from proving that a prior attempt had no usage. Do not infer a refund, free retry or complete logical-call invoice from one reported amount.

## Run the first request without a hosted API

Create a temporary consumer directory containing the README's `CMakeLists.txt` and `main.cpp`. With `SDK_PREFIX` set to your installation prefix:

The README install recipe uses `SP_BUILD_TESTS=OFF` and `SP_BUILD_CANARY=OFF` to build only the consumer product. The complete SDK property suite currently requires `SP_BUILD_CANARY=ON`; those diagnostic tools are not part of the installed consumer API. Enabling/building a tool never authorizes a hosted request.

```sh
cmake -S . -B build -DCMAKE_PREFIX_PATH="$SDK_PREFIX"
cmake --build build
```

In another terminal, run this peer. It binds only loopback, handles exactly one request and exits. It checks the actual request body before sending a synthetic response. Do not supply real credentials.

```sh
python3 - <<'PY'
import json
from http.server import BaseHTTPRequestHandler, HTTPServer

class Peer(BaseHTTPRequestHandler):
    def log_message(self, *_):
        pass

    def do_POST(self):
        request = json.loads(self.rfile.read(int(self.headers['Content-Length'])))
        valid = (
            self.path == '/v1/chat/completions'
            and request['model'] == 'example-model'
            and request['messages'] == [{'role': 'user', 'content': 'Say hello.'}]
            and request.get('max_tokens', request.get('max_completion_tokens')) == 64
            and request['stream'] is False
            and self.headers.get('Authorization') is None
        )
        if not valid:
            self.send_error(400, 'request did not match the example')
            return
        body = json.dumps({
            'id': 'local-1', 'model': 'example-model',
            'object': 'chat.completion', 'created': 1,
            'choices': [{'index': 0, 'message': {'role': 'assistant', 'content': 'Hello.'},
                         'finish_reason': 'stop'}],
            'usage': {'prompt_tokens': 3, 'completion_tokens': 0, 'total_tokens': 3}
        }).encode()
        self.send_response(200)
        self.send_header('Content-Type', 'application/json')
        self.send_header('Content-Length', str(len(body)))
        self.end_headers()
        self.wfile.write(body)
        print('matched one credential-free request', flush=True)

with HTTPServer(('127.0.0.1', 8765), Peer) as server:
    print('ready on 127.0.0.1:8765', flush=True)
    server.handle_request()
PY
```

If port 8765 is occupied, choose another localhost port and change both the
descriptor's `base_url` in `main.cpp` and the peer's `HTTPServer` address. Do not
send the example request to an unrelated service already listening on that port.

Run `./build/first_request` in the consumer terminal. Expected output, to verify against your build:

```text
Hello.
output tokens: 0
```

The zero is intentionally synthetic: the SDK must preserve a reported zero even though this peer returns text. Remove the entire `usage` member, restart the peer and rerun to check the separate missing-count path; expected output ends with `output tokens: unknown`. These scenarios exercise protocol mapping and ownership, not a real model's token counting.

For a failure scenario, replace the response object with `{'error': {'code': 'invalid_request_error', 'message': 'synthetic failure'}}` and send status 400. The executable must take its `Failure` branch, return 2 and not print successful text. To inspect raw non-2xx retention, use the result example below; do not log production bodies.

## Descriptors, credentials and defaults

A `ValidatedDescriptor` is a value returned by `sp::descriptor::load`. The result is `std::variant<ValidatedDescriptor, ConfigError>`; inspect the error arm before constructing a client. The constructor can also throw `sp::descriptor::ConfigError` for invalid runtime options. `ConfigError` is a structured value with `pointer`, `expected`, `revision` and `message`, not a `std::exception` subclass.

The closed descriptor-version-1 root accepts only these keys:

| Key | Meaning |
|---|---|
| `descriptor_version` | Exactly `1`; future versions are rejected, not guessed. |
| `revision`, `id` | Positive unsigned fact revision and stable ASCII identifier. |
| `family` | `openai.chat`, `openai.responses`, `anthropic.messages`, `google.generate` or `google.interactions`. |
| `connection` | Origin-only `base_url`, `paths.buffered`/`paths.streaming` (see [paths and route facts](#paths-and-route-facts)), optional non-reserved literal `headers`, optional `auth`: the credential scheme of the descriptor's chat calls (see [credential schemes](#credential-schemes)). |
| `bindings` | Optional admitted model/message/stream/output-cap member names and usage path segments. Defaults come from the family's policy. The Chat output cap defaults to `max_completion_tokens` on direct OpenAI (`https://api.openai.com`), whose current models reject `max_tokens`, and to `max_tokens` on every other origin, OpenRouter and compatible endpoints included. An explicit `max_output_tokens` binding wins on any origin. A binding never names a member the encoder owns (see [owned request members](#owned-request-members)). |
| `stop_reasons` | Optional raw stop values with their declared stop kinds, added to the family policy's table (`ValidatedDescriptor::stop_mappings()` lists the result, and `stop_kind(raw)` answers what the codecs decode). A descriptor may add values, but in every family it may not give a value its policy or the embedded policy lists another kind, and it may not list `error`, `failed`, `cancelled` or `incomplete`, whose meaning the codecs decide in code. Chat, Messages, Responses and Generate decode stops through the table, then through the embedded policy's row for a value the table has none for; a value neither lists is `StopKind::Unknown` with the raw value kept (see [stop reasons](#stop-reasons)). Interactions maps its statuses in code, so entries added for it change the native binding identity, not decoded stops. |
| `evidence` | Optional HTTPS documentation URLs and verification date; metadata is not runtime qualification. |

The loader rejects duplicate/unknown keys, wrong types, size/depth overflow, path traversal, URL userinfo and invalid bindings. Non-loopback origins require HTTPS. HTTP is allowed only for canonical loopback hosts. A host whose last label is a number (ASCII digits only, or `0x` with hex digits, as the URL Standard defines "ends in a number") is refused unless the whole host is a dotted-decimal IPv4 literal: `https://0x7f000001`, `https://0x7f.0.0.1`, `https://2130706433`, `https://127.1` and `https://example.0x10` are refused, while `http://127.0.0.1`, `https://api2.example.com` and `https://a1.b2` are admitted. The same check admits the origins of the policy, the catalogue and a listing source. The descriptor holds `base_url` as its origin's serialization (RFC 6454): the host's letters in lower case, the scheme's default port (`:443` for HTTPS, `:80` for HTTP) left out, any other port as its decimal number, an IPv6 literal in its brackets in its RFC 5952 text form (lower-case groups without leading zeros, the longest run of two or more zero groups as `::`), and no trailing slash, so `https://API.example.com:443/` is held, sent to and bound as `https://api.example.com` (`ValidatedDescriptor::base_url()`, `descriptor::canonical_origin`). The scheme itself must be written in lower case. Every origin the policy and the catalogue list is compared with that spelling byte for byte, and must already be in it. The same holds for the `origin` a host passes to a query (`DescriptorPolicy::auth_scheme`, `endpoint`, `route`, `model`, `defaults`, `cache_capabilities`, `endpoint_limit`, `ModelCatalogue::find`, `pricing::estimate`, `WorstCaseInput::origin`): pass `base_url()` or `canonical_origin(url)`, since these queries compare without rewriting. The paths follow the family's route facts in the descriptor policy, and in every family they may name `{model}`, so that one descriptor serves every model of its origin ([paths and route facts](#paths-and-route-facts)). Descriptors cannot script authentication, expand environment variables, interpolate prompts or merge arbitrary JSON bodies. Host endpoint allow-lists are a host responsibility; descriptor validation alone does not decide who should receive a credential.

Pass credentials separately:

```cpp
#include <cstdlib>
#include <runtime/client.h>

sp::runtime::Options options;
if (const char* key = std::getenv("PROVIDER_API_KEY"))
    options.api_key = key;  // Never print this value.
// Construct Client with an already admitted HTTPS descriptor and these options.
```

The runtime sends the key in the header of the call's [credential scheme](#credential-schemes): with the built-in policy, Bearer authorization for Chat/Responses, `x-api-key` for Messages and `x-goog-api-key` for Generate/Interactions, at every origin. It does not fetch or refresh credentials. An empty key is valid for credential-free loopback use; it is not a promise that a hosted service accepts unauthenticated requests. Messages API-version headers come from admitted descriptor/family facts. Do not use literal headers to smuggle credentials into configuration. A literal `Authorization` header is refused when the descriptor loads, and with a key set a literal `x-api-key` or `x-goog-api-key` header, in any letter case, is refused when the client is made (a `ConfigError` at `/api_key`), so the key is never sent twice.

`Client(descriptor, std::string api_key)` and `Options::with_api_key(key, runtime_policy)` are shorthand for the lines above: they set `Options::api_key` (and nothing else) and take the key by value, so move it in. The rules above are unchanged: keep the key out of descriptors, logs and encoded bodies.

`sp::descriptor::presets` (`<descriptor/presets.h>`, included by `<runtime/client.h>`) builds the descriptor for a well-known origin without writing JSON: `openai_chat`, `openai_responses`, `anthropic_messages`, `google_generate()` or `google_generate(model)`, `google_interactions`, `openrouter_chat`, `openrouter_responses`, `openrouter_messages` and `loopback_chat(base_url, path)`. Each has a `try_` form that returns the `LoadResult` variant and a form that throws `std::invalid_argument` carrying the `ConfigError` message. A preset only writes the closed descriptor-version-1 JSON for you and passes it through `descriptor::load` (or `load_with_deployment_headers` when `PresetOptions::headers` is set), so origin, HTTPS/loopback, path, header and policy admission are exactly those of a hand-written descriptor. `PresetOptions` may replace the `id`, `revision`, `base_url`, the deployment headers and the policy snapshot. A replaced `base_url` is still only a descriptor origin: which hosts may receive a credential stays your decision. `google_generate()` builds the `{model}` descriptor that serves every Gemini model through one `Client`. `google_generate(model)` builds a literal route for one model; a model that is empty, longer than 128 bytes or contains a control character, `/`, `\`, `?`, `#` or `:` is refused. A preset has a fixed default `id` (for example `openai-chat`), and the descriptor `id` is part of the native origin identity, so history sealed under a preset continues only under a descriptor with the same id and facts.

For optional Anthropic deployment headers, use explicit host preprocessing before descriptor admission:

```cpp
#include <descriptor/descriptor.h>
#include <descriptor/policy.h>

// descriptor_json is your complete Messages descriptor, not a request body.
sp::descriptor::DeploymentHeaderEnvironment environment;
environment.anthropic_beta = "your-approved-beta";
auto loaded = sp::descriptor::load_with_deployment_headers(
    descriptor_json, {}, environment, sp::descriptor::builtin_policy());
// Inspect ConfigError or consume the returned ValidatedDescriptor as above.
```

`load_with_environment_headers(descriptor_json, overrides)` reads `ANTHROPIC_WORKSPACE_ID` and `ANTHROPIC_BETA` as a host convenience. Only Messages gets these optional values; absent or empty values are omitted. Literal descriptor headers outrank environment values, and explicit `overrides` outrank both, case-insensitively. Duplicate override names, reserved headers, control characters and invalid values reject before admission. The deterministic helper avoids process-environment dependence. Neither helper reads environment in the encoder, mutates an admitted descriptor or executes a JSON template. Keep API keys in runtime options, not these headers.

There are two independent immutable policy snapshots:

| Inputs | Loader | Consumer |
|---|---|---|
| `config/runtime-defaults.json`, `config/error-policy.json` | `configuration::load_runtime_policy(runtime_json, error_json)` or `load_runtime_policy_files(runtime_path, error_path)` | Construct `runtime::Options(snapshot)` and then a new `Client`. |
| `config/descriptor-policy.json`, `config/codec-defaults.json`, and the model catalogue `config/models.json` | `descriptor::load_policy(family_json, resource_json)`, or `load_policy(family_json, resource_json, catalogue)` | Call `descriptor::load(descriptor_json, snapshot)`. |

Both loaders return a variant of snapshot or `descriptor::ConfigError`. Embedded snapshots are the default; they are generated during SDK configuration. External loads are explicit and bounded. An admission ceiling larger than the target's `std::size_t` (the shipped "no bound" ceilings are `INT64_MAX`, and `std::size_t` is 32 bits on WebAssembly) is admitted as the largest `std::size_t` instead of rejecting the snapshot, and `RuntimePolicy::clamps()` lists each one with the value the document stated; the list is empty on a 64-bit target. A default above its clamped ceiling is still rejected. Files are source inputs, not files that every installed process must discover. Existing clients/descriptors retain their admitted policy; loading a replacement affects only newly constructed values.

The runtime file also states the tunables of [realtime sessions](#realtime-sessions) and of the WebSocket transport, each as a default with an admission ceiling, all unsigned integers:

| Key | Default | Ceiling | Value it sets |
|---|---|---|---|
| `realtime_max_duration_ms` | 900000 | 86400000 | `realtime::Options::max_duration`, the longest a session runs. |
| `realtime_media_bytes` | 64000 | 1073741824 | `realtime::Options::media_bytes`, the outbound audio ring (about 2 s at 16 kHz). |
| `realtime_lead_ms` | 200 | 60000 | `realtime::Options::lead`, how far ahead of real time audio reaches the socket. |
| `realtime_inbound_media_bytes` | 33554432 | 1073741824 | `realtime::Options::inbound_media_bytes`, queued model audio. |
| `realtime_inbound_event_bytes` | 67108864 | 1073741824 | `realtime::Options::inbound_event_bytes`, the other queued events. |
| `realtime_pump_interval_ms` | 20 | 1000 | How often `next_event` wakes to move queued audio while it waits. |
| `ws_max_message_bytes` | 67108864 | 1073741824 | `transport::WsLimits::max_message_bytes`, a reassembled message and one frame's payload. |
| `ws_close_timeout_ms` | 5000 | 600000 | `transport::WsRequest::close_timeout`, how long `close()` waits for the server's Close frame. |

The default-constructed `realtime::Options`, `transport::WsLimits` and `transport::WsRequest` hold the embedded defaults, and the pump interval is the embedded one. A runtime file you load states its own values in `RuntimePolicy::defaults()` and `admission()`, which a host that sizes its own audio ring or timeouts reads instead of copying the numbers, and sets on the option structs it passes. These eight members are optional in a runtime file: a file written before they existed, or one that leaves some out, takes the embedded value (default or ceiling) of each member it leaves out. A member that is present must be an unsigned integer that fits its ceiling, else `load_runtime_policy` returns a `ConfigError` at `/defaults/<key>` or `/admission/<key>`. Every member except the lead needs a positive default and a positive ceiling (a size, a duration or an interval of zero would end the session or spin); a lead of zero sends audio as it arrives. A byte ceiling above the target's `std::size_t` is clamped and listed in `RuntimePolicy::clamps()` like the older size ceilings, and a duration ceiling must fit the clock type that holds it. A default left out of a file whose own ceiling is below the embedded default is refused at `/defaults/<key>`. The library advertises these members as `sp::capability::RealtimeRuntimeDefaults` (bit 21), which `RequiredProvider` includes.

A descriptor/codec snapshot can also be loaded from files, from one bundle, and against an expected content digest, so a vendor fact (a model rule, a header version) can be updated without rebuilding the SDK:

| Function | Reads |
|---|---|
| `descriptor::load_policy_files(family_path, resource_path, expected_sha256_hex = {})` | The two files named in the table above, each bounded by the codec admission byte limit. |
| `descriptor::load_policy_bundle(bundle_json, expected_sha256_hex = {})` and `load_policy_bundle_file(path, expected_sha256_hex = {})` | One closed JSON object `{"version":1,"descriptor_policy":{...},"codec_defaults":{...}}`. An unknown key or a version other than 1 is a `ConfigError`. The file form is bounded to twice the single-file limit. |
| `descriptor::load_verified_policy(family_json, resource_json, expected_sha256_hex = {})` | The two documents as text; the common core of the loaders above. |
| `descriptor::builtin_policy_bundle_json()` | The embedded pair in the bundle shape, a starting point for an edited bundle. |

A policy has two digests. Both are lowercase 64-digit SHA-256 values computed from the parsed documents, not the raw file bytes:
- `DescriptorPolicy::identity_hex()` is the replay identity. It covers the facts that decide how sealed history is written to and read from the wire: each family's bindings, stop reasons and Messages header version. Every native origin and archive binds it, so a policy that changes one of these facts makes history sealed under the previous snapshot `ReplayIneligible`.
- `DescriptorPolicy::content_digest_hex()` covers the whole pair, including the admission data: model defaults and limits, media allowlists, sampling rules, server-tool facts, control lists, standard service tiers, gateway origins and codec resources. Editing that data changes the content digest only, so sealed history stays replayable.

A family's `stop_reasons` in a custom policy may add rows to the embedded policy's table, but a row that gives a value the embedded table lists another kind, or that lists `error`, `failed`, `cancelled` or `incomplete`, is a `ConfigError` at `/stop_reasons`. A row the custom policy leaves out still decodes with the embedded kind, because the codecs fall back to the embedded row for a value the table has none for. A custom policy can therefore add values but can neither remap nor remove an embedded one. The fallback reads the embedded policy: the custom policy's own table, and the descriptors and native bindings that hash it, stay as written. Stop rows are wire facts, so adding or removing one changes the replay identity.

A nonempty `expected_sha256_hex` must be 64 hexadecimal digits (either case) equal to the content digest, otherwise the load returns a `ConfigError` at `/content_digest`, so a malformed or wrong pin is never ignored. An empty pin means no check. The pin compares against a value you obtained out of band; it is an integrity check, not proof of who produced the file. The bundle covers the descriptor/codec pair only: runtime and error policy still load with `configuration::load_runtime_policy`.

Family/model defaults are resolved before encoding. An unset request optional uses its admitted default, which may also be unset. An explicit value replaces that default; false and allowed zero values remain distinct from absence. Output caps must be positive, so explicit zero is rejected there. Caller caps are not silently clamped: an admitted model limit or representation/resource bound rejects an incompatible value. No policy snapshot or canary profile grants financial authority.

### Credential schemes

A scheme says which header carries the API key:

| Scheme | Header |
|---|---|
| `bearer` | `Authorization: Bearer <key>` |
| `x-api-key` | `x-api-key: <key>` |
| `x-goog-api-key` | `x-goog-api-key: <key>` |

There is no other scheme, and no request signing. A chat call uses the descriptor's `connection.auth` when it states one, else the first of its family's `auth` facts in the descriptor policy that matches the descriptor's origin. The key goes only to the descriptor's own origin, whichever scheme sends it. With a key set, a call whose scheme names no header is refused before it is sent (`InvalidConfig`, reason `credential.scheme.no_header`) rather than sent without it; the loaders admit only these three schemes, so policy and descriptor data do not reach that refusal. A descriptor for the Messages or Generate shape at a host that takes a bearer token states it:

```json
{
  "descriptor_version": 1, "revision": 1, "id": "messages-gateway", "family": "anthropic.messages",
  "connection": {"base_url": "https://llm.example.com", "paths": {"buffered": "/v1/messages", "streaming": "/v1/messages"},
                 "auth": "bearer"}
}
```

Each call of a `Client` with this descriptor and a key sends `Authorization: Bearer <key>` and no `x-api-key`. `connection.auth` admits `bearer`, `x-api-key` and `x-goog-api-key` at any origin, and any other value is a `ConfigError` at `/connection/auth`. It replaces the family policy's scheme for the descriptor's chat calls only: an [endpoint call](#non-chat-endpoints) and a [realtime session](#realtime-sessions) send the header of their endpoint fact's `auth`. It is not a header, so it is not part of the native origin identity or the archive binding, and history sealed under one scheme continues under another. `ValidatedDescriptor::auth()` returns the stated scheme (empty when there is none), and `descriptor::auth_scheme(descriptor)` the one its chat calls use.

Each family of the descriptor policy states its schemes in `auth`, an array of facts tried in order. A fact names its `scheme` and may list `origins` (canonical origins without a path, each in one fact); the last fact has no `origins` and applies at every other origin, and it is the only one without. An origin matches the descriptor's canonical `base_url` byte for byte, as the gateway and cache origins do, and a policy that lists an origin in another spelling (upper-case host letters, the default port) is a `ConfigError` at `/auth/origins`. The built-in policy states `[{"scheme": "bearer"}]` for Chat and Responses, `[{"scheme": "x-api-key"}]` for Messages and `[{"scheme": "x-goog-api-key"}]` for Generate and Interactions. A custom policy may name another scheme for an origin:

```json
"auth": [{"origins": ["https://llm.example.com"], "scheme": "bearer"}, {"scheme": "x-api-key"}]
```

A policy written before the facts, without `auth` for a family, takes that family's facts from the embedded policy and sends what it sent before. Its content digest then covers the facts it took, so a pinned older policy needs its pin refreshed once. `DescriptorPolicy::auth_scheme(family, origin)` answers which scheme a family's chat call uses at an origin, and `descriptor::credential_header(scheme, key)` gives the header name and value a scheme sends; a host that builds its own requests per provider can ask them instead of keeping its own table. For lightweight per-origin scheme overrides without cloning the full `descriptor_policy` JSON, call `DescriptorPolicy::with_origin_auth(family, origin, scheme)` or `DescriptorPolicy::with_origin_auth(const std::vector<OriginAuthRule>&)` — each rule inserts before the family's catch-all entry, preserves `identity_hex()`, and updates `content_digest_hex()` deterministically.

### Paths and route facts

A descriptor's `paths.buffered` and `paths.streaming` are origin-relative paths: segments of letters, digits, `-`, `_`, `.`, `~` and `:`, none of them empty, `.` or `..`, with no URL escape, fragment or backslash. A path may name the request's model with `{model}`, once, in both paths or in neither.

Where a family's paths may go is policy data. Each family of the descriptor policy may state `routes`, at most 16 facts. A fact has a `buffered` and a `streaming` path template and may list `origins` (canonical origins without a path, each in one fact); a fact without `origins` applies at every origin, and a family has one such fact at most. At an origin the fact that lists it applies, wherever it stands in the list, else the family's fact without origins; an origin is compared with the descriptor's `base_url` byte for byte, as the gateway, cache and credential origins are. A template is a path as above that may end in a query of `name=value` pairs joined by `&`; `{model}` stands in both templates or in neither, and never in the query. A template with `{model}` stays within the 2048-byte path limit with `policy-admission` in its place, the name the policy's own admission check uses. A Generate request carries its model in the path alone, so a Generate template names `{model}`. A malformed fact is a `ConfigError` at `/routes`, `/routes/buffered`, `/routes/streaming` or `/routes/origins`. The built-in policy states:

| Family | `routes` |
|---|---|
| `google.generate` | `[{"buffered": "/v1beta/models/{model}:generateContent", "streaming": "/v1beta/models/{model}:streamGenerateContent?alt=sse"}]` |
| `google.interactions` | `[{"buffered": "/v1beta/interactions", "streaming": "/v1beta/interactions"}]` |
| `openai.chat`, `anthropic.messages`, `openai.responses` | none |

- **Where a fact applies,** a descriptor's pair is the fact's templates as they are, and the descriptor is model-routed when they name `{model}`; or both templates with one model name of letters, digits, `-`, `.` and `_` in place of `{model}`, a literal route for that model (`ValidatedDescriptor::route_model()`), which in every family serves requests for that model only: a request for another one is `InvalidConfig` (reason `request.route.literal_model`, and for Generate `request.generate.gemini_descriptor_paths_must_target_the_same`). Only such a pair carries a query. Any other pair is a `ConfigError` at `/connection/paths/buffered` when no template fits the buffered path, or at `/connection/paths/streaming` when the streaming path does not match it. An Interactions descriptor with other literal paths still loads, as it always has, and its encoder refuses each request (`InvalidConfig`); `descriptor::route_admitted(descriptor)` says whether a descriptor's paths are its origin's route.
- **Where none applies,** any pair without a query loads, and its paths name no model, so a literal pair takes requests for any model, as before. A pair that names `{model}` in both paths is model-routed, in every family, and a literal Generate pair is refused, since nothing says where its model is. So where a custom policy's Generate facts cover only some origins, or its Generate `routes` is empty, a model-routed Generate pair at another origin carries no `?alt=sse`.
- **Requests.** On a model-routed descriptor the request's model takes the place of `{model}` (`resolved_path(streaming, model)`, which writes it with `descriptor::model_path`). It must be a name of letters, digits, `-`, `.` and `_` that is not `.` and holds no `..`, and both paths with it in place stay within 2048 bytes; for any other model `resolved_path` is empty, never a path with that model in it, and the request is refused before anything is sent (`InvalidRequest`, reason `request.route.model_name`; a Generate model outside those characters keeps the reason `request.generate.literal_model_name_required`), so a request's model never adds, removes or replaces a path segment and never reaches the query or the origin. On a descriptor that is not model-routed `resolved_path` is the descriptor's path, whatever the model. An Interactions operation on a stored interaction goes to the route's path with `/<id>` (and `/cancel`) after it and the route's query after that; an id that is `.`, `..` or holds `..` is refused (`InvalidRequest`).
- **History.** On a model-routed descriptor native history binds the buffered path with the model in it, in both modes, as Generate always has, so an answer captured on a streamed turn replays on a buffered one and the other way round, for the same model only: replaying it for another model is `ReplayIneligible`. A descriptor that is not model-routed binds the path of each mode, as before.

A host that serves a provider's wire shape under other paths writes them into the descriptor. A Messages descriptor at a host with Vertex-style paths:

```json
{
  "descriptor_version": 1, "revision": 1, "id": "messages-vertex-style", "family": "anthropic.messages",
  "connection": {"base_url": "https://llm.example.com",
                 "paths": {"buffered": "/v1/projects/p/locations/l/publishers/anthropic/models/{model}:rawPredict",
                           "streaming": "/v1/projects/p/locations/l/publishers/anthropic/models/{model}:streamRawPredict"},
                 "auth": "bearer"}
}
```

A Generate or Interactions descriptor at such a host needs a route fact for its origin in a custom policy, which replaces the built-in shape there and keeps it elsewhere:

```json
"routes": [{"origins": ["https://llm.example.com"],
            "buffered": "/v1/projects/p/locations/l/publishers/google/models/{model}:generateContent",
            "streaming": "/v1/projects/p/locations/l/publishers/google/models/{model}:streamGenerateContent?alt=sse"},
           {"buffered": "/v1beta/models/{model}:generateContent", "streaming": "/v1beta/models/{model}:streamGenerateContent?alt=sse"}]
```

The request bodies stay the family's: a different path adds or drops no body member.

A policy written before the facts, without `routes` for a family, takes that family's facts from the embedded policy and admits and sends what it did before. Its content digest then covers the facts it took, behind the marker `sp.descriptor-policy.borrowed.v1`, so a pinned older policy needs its pin refreshed once. Route facts are admission data: they are not part of the replay identity, and the native origin digest and the archive binding of a descriptor read only the descriptor, as before. `DescriptorPolicy::routes(family)` lists a family's facts, `route(family, origin)` names the one that applies at an origin, and `descriptor::valid_path(path)` and `valid_route_template(path)` check a path before it is written.

### Request controls and rules in the policy

The checks that run on a request's effective controls before anything is encoded (`descriptor::validate_choices`, and the same checks on a family's and a catalogue entry's defaults when a policy loads) read the family's policy data. No check compares the family's name.

- **Controls.** A control is refused for a family whose `controls` list does not name it: `temperature`, `top_p`, `thinking_budget`, `include_thoughts`, `reasoning_effort`, `reasoning_summary`, `thinking_level`, `thinking_summaries` and `service_tier`. The reasoning object needs both `reasoning_effort` and `reasoning_summary`. A family that lists neither `temperature` nor `top_p` refuses a request that sets either ("sampling control unsupported by typed request"); one that lists `temperature` but not `top_p` refuses `top_p`. The values of a listed control are still checked against the family's `reasoning_efforts`, `reasoning_summaries`, `thinking_levels` and `service_tiers`. A list may only leave controls out: the embedded policy lists what each family's encoder writes, and a `controls` list that names a control the embedded list of that family does not is a `ConfigError` at `/controls`, so a control that passes these checks is one the encoder writes.
- **Rules.** Four optional members of a family bind a request's members to each other:

| Member | Value | Rule | Built-in policy |
|---|---|---|---|
| `output_cap_maximum` | positive integer up to 9223372036854775807 | an output cap above it is refused ("output cap is not representable as int32") | `2147483647` for Interactions, none elsewhere |
| `thinking_budget_below_cap` | boolean | `true`: the thinking budget must be below the output cap; otherwise it may equal it | `true` for Messages, off elsewhere |
| `thinking_budget_excludes_level` | boolean | `true`: a thinking budget and a thinking level may not both be set | `true` for Generate, off elsewhere |
| `thinking_budget_excludes_temperature` | boolean | `true`: with a thinking budget, `temperature` and a `top_p` below the family's `thinking_top_p_minimum` are refused; the family must list `temperature` and `thinking_budget` | `true` for Messages, off elsewhere |

  A member that is not of its shape is a `ConfigError` at its own pointer, and so is `thinking_budget_excludes_temperature: true` for a family that does not list `temperature` and `thinking_budget`. The refusal texts and their reason codes are the ones the checks always had, and the checks run in a fixed order, so a request that breaks two rules gets the first one's answer.
- **Defaults.** A family's defaults and the defaults of each catalogue entry are checked with the same data when the policy loads, so a policy whose `controls` leave out a control its own defaults set is refused at `/defaults` or at the entry (`/model_catalogue/models/<id>/defaults/<family>`).
- **Older policies.** A policy that does not state `controls`, or a rule member, for a family takes the embedded policy's value for that family, and a rule member the embedded policy does not state for it is off. Such a policy refuses and admits what it did before. `DescriptorPolicy::control_admitted` still answers `std::nullopt` for a family without `controls`. The values a policy takes are mixed into its content digest behind the marker `sp.descriptor-policy.borrowed.v1`, so a pinned older policy needs its pin refreshed once; a policy that takes nothing keeps its digest. None of these members is part of the replay identity: editing them leaves sealed history replayable and the native origin digests and archive bindings where they were.

### Provider limits in the policy

The counts and sizes a provider bounds are policy data, not numbers in the encoders. A request over one is refused before anything is sent.

| Family | `limits` member | Bounds | Built-in policy |
|---|---|---|---|
| `anthropic.messages` | `document_title_chars` | the characters of a document title | 500 |
| | `mcp_servers` | the MCP servers of one request | 20 |
| | `container_skills` | the container skills of one request | 20 |
| `google.generate` | `transcription_vocabulary` | the custom vocabulary terms of a transcription config | 1000 |
| | `audio_sample_rate` | the largest audio sample rate | 384000 |
| | `audio_bit_rate` | the largest audio bit rate | 1000000 |
| `google.interactions` | `transcription_vocabulary` | the custom vocabulary terms of a transcription config | 1000 |

A family states its limits in an optional `limits` object of positive integers, and may state only the names of its own rows: a name another family's encoder reads is a `ConfigError` at `/limits`, and a value that is not a positive integer is one at `/limits/<name>`. The batch endpoint facts of the shapes that send their requests inline (`anthropic`, `google`) state `max_items`, the most requests one batch carries (100000 in the built-in policy); on any other fact it is a `ConfigError` at `/endpoints/max_items`. A value a custom policy states is taken as stated: it is trusted input, and a gateway that admits more than the provider does can say so.

- **Older policies.** A policy that states no `limits`, a `limits` that leaves a name out, or a batch fact without `max_items` takes the embedded policy's value for that family or shape, and refuses and admits what it did before. The values it takes are mixed into its content digest behind the marker `sp.descriptor-policy.borrowed.v1`, so a pinned older policy needs its pin refreshed once; a policy that states every limit takes nothing and keeps its digest. The limits are admission data: the replay identity, the native origin digests and the archive bindings do not change.
- **Query.** `DescriptorPolicy::limit(family, name)` answers the limit in force for a family, stated or taken from the embedded policy, and `DescriptorPolicy::endpoint_limit(endpoint, origin, "max_items")` the bound of a batch fact. Both answer `std::nullopt` for a family, a name or a fact that has no such limit. A host that checks counts before it builds a request asks them instead of keeping the numbers, and `descriptor::over_limit(descriptor, name, count)` is the comparison the encoders make.
- **Refusal texts.** The refusals keep their reason codes. Their texts no longer hold a number, because the number is the policy's (see [MIGRATION](MIGRATION.md)).

### Model catalogue

What the SDK knows about models is data in a model catalogue (`<descriptor/catalogue.h>`), not code. A policy snapshot carries one. The embedded catalogue, `config/models.json`, holds only facts confirmed by live calls; it is not a provider listing.

A catalogue never refuses a model. A model it does not know gets the family defaults and no limits, and a known model gets its entry's facts:
- **Defaults.** The entry's `defaults` for the family, over the family's own defaults. An absent member keeps the family default, and `null` leaves the control unset.
- **Limits.** `output_limit` refuses a larger output cap before dispatch, as an admitted model limit always did. `input_limit` and `context_window` are reported, not enforced.
- **Temperature.** `temperature` (`true` or `false`) says whether the model takes `temperature`. Without it, a non-empty `parameters` (a listing's supported parameters) says so by listing `temperature` or not; an empty `parameters` says nothing. A request that sets `temperature` for a model the fact refuses is `InvalidRequest` before dispatch.
- **Control values.** `control_values` lists, by control, the values the model takes for `reasoning_effort`, `reasoning_summary`, `thinking_level` or `service_tier`. An effective value outside the list is `InvalidRequest` before dispatch (`request.choice.control_value_not_admitted_for_the_model`). The family's own list still applies first, so an entry narrows it and never widens it.

These two facts are read per fact. The entries that apply at the descriptor's origin and family are visited in lookup order (the exact id, then the aliases, then the prefix profiles from the longest, an origin-scoped entry before an unscoped one of the same rank), and the first entry that states the fact decides it. An exact entry that says nothing about temperature, such as one a provider listing gives, therefore does not hide a profile that does. An entry that lists other families only is skipped. When no entry states the fact, the request is sent and the provider answers. `DescriptorPolicy::temperature_admitted(family, origin, model)` and `control_value_admitted(family, origin, model, control, value)` give a host the same answers, `std::nullopt` for "not stated" (see [queries for hosts](#queries-for-hosts)). Defaults, limits and prices come from the single best match below.

Ask how a model matched with `descriptor::model_match(descriptor, model)` or `DescriptorPolicy::model(family, origin, model)`. The result names the entry and the relation:
- `Exact`, the entry's `id`;
- `Alias`, one of its `aliases`;
- `Prefix`, the longest profile (`"match": "prefix"`) whose `id` starts the model;
- `Unknown`, no entry.

Among entries of the same rank, one that lists the family wins over one that lists other families, and one scoped to the descriptor's origin wins over an unscoped one. An entry whose `origins` does not include the descriptor's `base_url` never matches. `family_listed` is false when the entry lists other families only; the request is still admitted.

The file is closed JSON, `{"version": 1, "models": [entry, ...]}`, at most 8 MiB and 16384 entries. Only `id` is required:

| Member | Meaning |
|---|---|
| `id`, `match` | The model name (printable ASCII without spaces, at most 256 bytes), and `"exact"` (the default) or `"prefix"` for a profile. One entry per id and match. |
| `families`, `origins` | The families that serve the model, and the descriptor origins the entry applies to. Empty or absent: not stated, and every origin. |
| `aliases`, `served_as`, `alias_of` | Other names that request this model, names a response may report for it, and the model a provider-resolved alias points to. A profile has no aliases. |
| `name`, `lifecycle`, `retires_at`, `source` | Display name, lifecycle token, retirement date, and where the entry came from (`verified` in the embedded file). |
| `context_window`, `input_limit`, `output_limit` | Positive token counts. |
| `input_modalities`, `output_modalities`, `methods`, `parameters` | Tokens as a provider lists them. |
| `temperature` | Whether the model accepts `temperature`. |
| `control_values` | By control (`reasoning_effort`, `reasoning_summary`, `thinking_level`, `service_tier`), the one to sixteen unique values the model takes. |
| `pricing` | USD per unit as decimal text, by unit name (`{"prompt": "0.00000015"}`). |
| `defaults` | Request defaults by family, with the members of the family `defaults`, each optional. |
| `endpoints` | A routing gateway's endpoints of the model, as its endpoints listing gives them: an array of rows, each closed, with `tag` required (the endpoint's routing slug, a token of at most 64 bytes), `tier` (empty for the model's own endpoints, a tier name such as `batch` for a listing variant's), `provider_name` (display text), `quantization`, `service_tier`, `status` (an integer), `context_length`, `max_prompt_tokens`, `max_completion_tokens` (positive), `supported_parameters` (tokens), `discount` (a number from 0 to 1) and `pricing` (as the entry's). At most 256 rows, each tier and tag once, sorted by tier, then tag. The rows of a tier are one set: a later layer's rows of a tier replace every earlier row of that tier, and the other tiers stay. `ModelCatalogue::endpoints(model, tier)` reads one tier's rows of an exact entry. |

To use your own catalogue:
- **Load it.** `load_catalogue(json)` or `load_catalogue_file(path)`, or build one from entries in memory with `make_catalogue(entries)`.
- **Layer it.** `merge_catalogues(layers)` applies layers in order. An entry with the same id and match is merged member by member, so a later layer replaces only what it sets (one price unit, one default) and adds new entries. Put the provider facts first, verified corrections next and your own file last. `origins` are the exception to member-by-member: they scope the whole entry, so the later entry's `origins` replace the earlier ones, and an entry without `origins` applies at every origin, as the merged entry then does. The embedded catalogue over a refreshed one therefore keeps its facts at every origin, while a model that only the listing names stays at the listing's origin. The same holds for the embedded temperature profiles: a layer of yours with the same id and match (`gpt-5`, `"match": "prefix"`) and other `origins` moves the fact to those origins and away from the provider's, and one without `origins` makes it apply everywhere. A later layer that sets `parameters` but not `temperature` leaves an earlier explicit `temperature` in place, and `temperature` is read first, so the explicit value still decides.
- **Attach it.** `policy->with_catalogue(catalogue)` returns a new snapshot, and descriptors built from it use the catalogue. It replaces the catalogue, the embedded one included: attach `merge_catalogues` of `builtin_catalogue()` and yours (or put `builtin_catalogue()` in a refresh's `overlays`) to keep the embedded facts, such as the temperature profiles. A bundle may carry it as `model_catalogue`; without one, the embedded catalogue applies. Entry defaults are checked against the family rules. Control values are checked too, so that no model's default is refused at request time:
  - each entry's defaults, over each family (the family defaults included), must be admitted by the `control_values` of the entry that decides the control for the entry's models, its own or another's (a prefix profile's for an exact entry under it), at each origin where the entry applies; for an entry without `origins` that is each origin a scoped entry naming the control lists, and every other origin;
  - an entry's list for a control must share a value with each family the entry applies to (its `families`, or every family) that lists values for the control.

  A refusal points into the catalogue, with the entry id in place of an index: at `/model_catalogue/models/<id>/defaults/<family>`, whose expected text names the control and the entry whose list refuses the default, or at `/model_catalogue/models/<id>/control_values/<control>`, whose expected text names the family.
- **Mind the embedded profiles.** The embedded temperature profiles are prefix profiles at the direct provider origins (`gpt-5` and `o3` at `https://api.openai.com`, `claude-opus-4-7` at `https://api.anthropic.com`, and the others listed under [sampling controls](#reasoning-sampling-and-tool-controls)), and they take part in every lookup there. A shorter profile of yours (`gpt-` with prices or defaults) no longer matches the ids they cover at that origin, which then get no price, limit or default from it there (`model_match` reports the embedded profile, and the worst-case bound names the model under `UnboundedBy::ModelPrice`). Give those ids an entry or a longer profile of their own. At other origins your profile still applies.
- **Compare it.** `diff_catalogues(before, after)` lists the added, removed and changed entries. `to_json()` is the canonical text, and `digest()` its SHA-256. The text does not depend on the C locale (a number never gets a decimal comma) or on the order of the list members, which a catalogue keeps sorted, so the digest and the diff follow the content only.

The catalogue is admission data: it changes the policy's content digest, not its replay identity, so a new catalogue keeps sealed history replayable.

### Refreshing the catalogue from provider listings

`transport::refresh_catalogue(transport, request)` (`<transport/catalogue_refresh.h>`) builds a catalogue from the providers' model listings. The SDK never calls it on its own and never polls. Call it when your harness decides: at start-up, from a scheduled job or by hand. Then attach the result to a new policy for the clients you build next; existing clients keep their policy.

```cpp
#include <descriptor/policy.h>
#include <transport/catalogue_refresh.h>

sp::transport::Transport transport;
sp::transport::RefreshRequest request;
request.sources = {{sp::descriptor::Listing::OpenRouter},                       // public, no key
                   {sp::descriptor::Listing::Anthropic, {}, anthropic_key},
                   {sp::descriptor::Listing::Gemini, {}, gemini_key},
                   {sp::descriptor::Listing::OpenAI, {}, openai_key}};
request.sources[0].ceiling_models = {"vendor/model"};               // optional: route ceilings
request.previous = last_generated;                                  // optional
request.policy = my_policy;                                         // optional: how the keys are sent; null is the built-in policy
request.overlays = {sp::descriptor::builtin_catalogue(), my_catalogue};  // verified facts, then yours
auto refreshed = sp::transport::refresh_catalogue(transport, request);
if (auto* result = std::get_if<sp::transport::RefreshResult>(&refreshed)) {
    auto policy = sp::descriptor::builtin_policy()->with_catalogue(result->catalogue);
    // Build descriptors from `policy`; keep result->generated as the next `previous`.
}
```

The four listings:

| `Listing` | Request | Credential | Entries |
|---|---|---|---|
| `OpenRouter` | `GET /api/v1/models?output_modalities=all` | none needed (the Chat family's scheme, `authorization: Bearer`, if given) | Name, context window, output limit, modalities, supported parameters, string prices with the input bands of their long-context overrides, canonical slug as `served_as`, alias target and expiration date. Text models list the Chat, Responses and Messages families. With `ceiling_models`, the route ceilings of the named models. |
| `Gemini` | `GET /v1beta/models?pageSize=1000`, then `pageToken` | `x-goog-api-key` (the Generate family's scheme) | Id without `models/`, display name, input and output limits and methods. Models with `generateContent` list the Generate and Interactions families. |
| `Anthropic` | `GET /v1/models?limit=1000`, then `after_id` | `x-api-key`, `anthropic-version: 2023-06-01` (the Messages family's scheme and version) | Display name, input and output limits, lifecycle, retirement date and image or PDF input. |
| `OpenAI` | `GET /v1/models` | `authorization: Bearer` (the Chat family's scheme) | Ids and shutdown dates only. |

The credential column is the policy's, not a table of the refresh. The policy's `listings` facts name the family each listing belongs to and the origin a source of it defaults to, `[{"listing": "openrouter", "family": "openai.chat", "default_origin": "https://openrouter.ai"}, ...]`, and a listing request sends the key as that family's [`auth` fact](#credential-schemes) for the source's `origin` states (`DescriptorPolicy::listing_family`, `auth_scheme`), in a header named in lower case. If the family has a `header_version` (Messages), the request also sends it as `anthropic-version`, and a request without a key sends neither. The built-in policy states `openrouter` and `openai` for `openai.chat`, `gemini` for `google.generate` and `anthropic` for `anthropic.messages`. The OpenRouter listing is the gateway's Chat-shaped listing: the entries it lists include Messages, but it sends Bearer, where a Messages call at the same origin sends `x-api-key`. A policy that leaves a listing out, or has no `listings`, takes the embedded policy's family for it, and its content digest then covers the facts it took (a pinned policy of that kind needs its pin refreshed once). A `listings` fact that names a listing the SDK does not read, a family the policy does not have, or a listing twice is a `ConfigError` at `/listings` when the policy loads. The scheme follows the source's `origin`, not its `url`: a source served from a mirror or a proxy at another URL sends the key as the policy states for the origin its entries are scoped to; a proxy that needs another scheme needs an `auth` fact for that origin. Pass the policy in `RefreshRequest::policy`.

The rules of a refresh:
- **Source URL and origin.** A source's `url` is where the listing is served (https, or http on a loopback host). Its `origin` is the descriptor origin the entries are scoped to. Both default to the listing's `default_origin` in the request's policy (`DescriptorPolicy::listing_origin`; `transport::default_listing_url` gives the built-in policy's): the provider's API origin in the built-in policy (`https://openrouter.ai`, `https://generativelanguage.googleapis.com`, `https://api.anthropic.com`, `https://api.openai.com`). A policy's `default_origin` is a canonical origin without a path (`ConfigError` at `/listings/default_origin` otherwise). A `listings` fact without it, or a listing the policy leaves out, takes the embedded policy's origin, and the policy's content digest covers what it took. `"default_origin": null` states that the listing has no default: a source of it without a `url` is a `ConfigError` at `/sources/<i>/url`, and one without an `origin` at `/sources/<i>/origin`, before any request.
- **What a source owns.** Each source owns the entries whose `source` is the listing's name (`openrouter`, `gemini`, `anthropic`, `openai`) and whose origins are its origin. An id that sources of different kinds list is one entry with every origin they gave and every listing name, joined with `+` (`gemini+openai`); it is removed only when the sources that serve each of its origins listed this time and none of them names it.
- **Failures keep old entries.** A source that fails keeps its entries from `previous`, so an outage never drops models. `RefreshResult::sources` reports the failure as fixed text: never a URL, header, credential or body. A source also fails, and keeps its entries, when its listing names no models or fewer than `RefreshRequest::min_kept_percent` percent (50 by default; 0 turns this second test off) of the entries `previous` has from it (a proxy or a captive portal can answer 200 with an empty list; `RefreshRequest::allow_drop` takes such a listing as it is), when a Gemini `nextPageToken` or an Anthropic `last_id` cannot continue the listing, and when the listing does not fit the catalogue's bounds (16384 entries, 8 MiB), alone or together with the other sources.
- **Listings are provider data.** Unknown members are ignored. A value the catalogue cannot hold is left out. An id that is not a model name is counted in `skipped`, and a price that is not plain decimal text (a number, or text such as `1e-7`) or that is past the 64 units an entry keeps in `skipped_prices`. So is a price whose key is not a unit name a listing gives, in the base prices or in an override: a unit token with no tier (`/`) or band (`+`) of the catalogue's grammar, and not a route ceiling, a `tool:` fee, an item unit (`item:`) or an item ceiling (`ceiling_item:`), which only the catalogue writes; such a key appears in no report. An id listed twice in one page is one entry: a unit both copies price with the same units keeps the dearer price of each, and a unit one copy prices and the other does not, or that they band differently, is left out. A body that is not a listing fails that source.
- **Price overrides.** OpenRouter's `pricing.overrides` holds prices that apply under a condition, with the base prices those that apply under none:
  - **Units.** A key names a unit the provider's way (`prompt`) or the plain way (`input`); both are one unit, compared with the base price pricing reads for it (the plain name's, where the base lists both) and written under the base price's spelling.
  - **Long-context bands.** An override whose only condition is `min_prompt_tokens` applies to a request with strictly more input tokens than that, which is what an [input band](#pricing-by-the-catalogue) prices. Each price it lists becomes the unit of that key at that band, read exactly as a listed price is: the override `{"min_prompt_tokens": 272000, "prompt": "0.000016"}` gives `prompt+272000`. A key it leaves out keeps the base price. Several overrides give several bands of a key when the thresholds of the overrides that list the key increase in listing order, so that the later override winning and the highest band winning agree.
  - **Time windows.** An override whose only conditions are `utc_start` and `utc_end`, both clock times from 0000 to 2359 (HHMM, UTC; the window runs from the start up to, not including, the end, past midnight when the end comes first), prices the hours of that window. The listing's top-level prices are those of the window current when it is fetched, so each key such overrides list is held at the dearest of its base price and their prices for it: the same entry at every hour, never below what any window bills. A key they leave out keeps its base price. An estimate of a call outside the dearest window may then be above what that call was billed; the provider's reported cost (`Usage::provider_cost`) is the billed amount. A unit whose tokens are otherwise billed at another unit (a cache read, a cache write, audio, reasoning) is held only when the base prices and every such window list it, and a key that also has a threshold override is left out.
  - **Not held.** The grammar holds no other override: a time window with a bound missing, out of range or not a whole number, a window with a threshold, another condition, none at all, a `discount`, a threshold that is not a whole number of input tokens from 1 to 19 digits long (a band of 0 is the unit without a band), a price that is not decimal text it can read, thresholds of a key out of listing order, bands past the 64 units of an entry or more overrides than that, and a band below the base price where a later override leaves the key out, since the provider's reference can be read as the later override billing the base price again.
  - **Skipped or left out.** A price not held changes nothing when it is at most the entry's price for that key under every condition, its base price and each band. Otherwise, and for a price that cannot be read, the entry would claim a price that may be too low, so the key is left out, its base price and its bands, with the units its tokens would be billed at instead: `prompt` with a cache read, a cache write or audio input, both cache-write durations together, `completion` with reasoning or audio output, and both with a `request` fee. A bound or an estimate of a call that bills it then has no price (`unpriced`), rather than a lower one. An override that is not an object, `overrides` that is not an array, and a `discount` that is not from 0 to 1 (which may raise every price) leave out every price of the model. A price is never raised to a guessed value.
  - **Report.** `ListingPage` and `SourceReport` count every override price skipped or left out in `skipped_override_prices`, apart from `skipped_prices`, and every time-window price held at the dearest window in `window_prices_at_dearest`, and name each member left out in `withheld` (`descriptor::WithheldUnit`, an empty `unit` for every price); the tool prints them.
- **Bounds.** Each page waits at most `page_timeout` and may be at most 32 MiB, and the whole refresh at most `total_timeout` (five minutes by default); a source the deadline stops fails. A source stops after 64 pages, or when it repeats its page token.
- **Result.** `generated` is the provider facts alone, `catalogue` is `generated` with the overlays merged over it, and `diff` runs from `previous` to `generated`.
- **Blocking.** The call waits for each page, so it must not run on one of the transport's I/O threads.

Route ceilings are read only for the models a host names. An OpenRouter source's `ceiling_models` lists them, and the refresh reads each listed model's route ceiling (`ceiling_input`, `ceiling_output`, `ceiling_request`; see [pricing by the catalogue](#pricing-by-the-catalogue)) from `GET /api/v1/models/{author}/{slug}/endpoints` at the source's `url`, one request per model after the listing, with the source's key as `authorization: Bearer` if it has one. With no ids the refresh sends the requests it always sent and generates the same bytes.
- **Ids.** Each id is `author/slug`. A `~` may start the author (an alias) and a `:` variant may end the slug (`vendor/model:free`). Each part starts with a letter or a digit and holds letters, digits, `-`, `.` and `_`, so an id never names another path, escapes a character or carries a query. Each id appears once, and there are at most `max_ceiling_models` of `config/catalogue-refresh.json` (256), embedded at build time. Anything else is a `ConfigError` at `/sources/<i>/ceiling_models`, before any request: an id of another shape, a repeated id, more ids than that, or ids on a listing other than OpenRouter's.
- **Units.** A route ceiling prices every input token at `ceiling_input` and every output token at `ceiling_output`, so each is the dearest price per token of its side over every endpoint and every entry of its `overrides` (long-context and time-of-day prices):
  - `ceiling_input`: `prompt`, `input_cache_read`, `input_cache_write`, `input_cache_write_1h`, `audio`, `input_audio_cache` (the price of a cached audio input token, the unit `cache_read_audio`) and `image_token`;
  - `ceiling_output`: `completion`, `internal_reasoning`, `audio_output`, `image_output` (the price of an image output token, the unit `output_image`) and `image_token` (the listing does not say which side an image token bills, so it counts on both). The ceiling is the pin's `completion`, the only token price `provider.max_price` states, so an image output token is bounded by the same ceiling as a text one;
  - `ceiling_request`: the dearest `request` fee, written when an endpoint charges one.

  Prices are read exactly, as listed prices are, and written as the shortest decimal text that reads back as the same amount. The prices the models listing gives for the model on a side count too, its input bands included, so a ceiling is never below a price the same refresh lists; they never stand in for endpoints that could not be read. A side with a listed price the entry left out for an override it cannot hold has no known floor and gets no ceiling, and a model whose overrides cannot be read gets none. A ceiling unit the models listing itself gives a named model, with or without a band, is dropped: a ceiling comes from the endpoints. An endpoint that leaves out an optional token price is read as billing those tokens at its prompt or completion price, as `estimate` does for an entry without them, and those prices are in the ceiling. A request fee is the exception: nothing says what a fee left out costs.
- **What a ceiling covers.**
  - A ceiling bounds the token prices the endpoints listing showed at that refresh. A kept ceiling (after a failed endpoints request) is as old as the refresh that wrote it, and is not kept for a side whose token price the listing now gives above it (`ceiling_gaps` names the unit: "kept ceiling is below a price the listing gives"). Every bound and estimate at the route ceiling checks the same: a `ceiling_input` or `ceiling_output` below the dearest token price the entry lists on its side (`pricing::listed_floor`, `pricing::ceiling_below_listed`: input, cache, audio, cached audio (`cache_read_audio`, OpenRouter's `input_audio_cache`) and image input and `image_token` on the input side; output, reasoning, image and audio output and `image_token` on the output side), or a listed price at no fixed amount on that side, bounds nothing. `worst_case` reports `RouteCeiling`, and `estimate` and `upper_bound(entry, ...)` name `ceiling` in `unpriced`. `price_of` and `dearest_price_of` leave such a ceiling off the price, so `upper_bound(price, ...)` over them reports `ceiling`, and `upper_bound(entry, ...)` does the same and names a listed member that no unit reads and the table does not know. A catalogue persisted before a price was listed, or a ceiling a host wrote by hand, is therefore refused until the catalogue is refreshed. When either side of a previous ceiling is stale, a refresh does not keep any of its units.
  - Prices per item (per input image, per web search) are not covered by a ceiling. The bound of a request that carries what they price has no total ([worst-case cost](#worst-case-cost-of-a-prepared-request)).
  - An override that leaves a price key out inherits the base price, as the provider's reference states, and the ceiling reads it so.
  - The listing gives no count of a model's endpoints, so a shortened list cannot be detected.
- **Never below an endpoint.** A unit gets no ceiling when one of its prices at any endpoint is missing (`prompt` or `completion`, which every endpoint must list), negative (a variable price), not decimal text, or too large for the catalogue, and when the models listing gives a variable price on its side; the other units are still written. The whole ceiling is left out when:
  - a `request` fee cannot be read, or some endpoints list one, in their base pricing or in an override, and others do not, because a bound without `ceiling_request` charges the listed fee;
  - a `discount` of an endpoint or of one of its overrides is not a number from 0 to 1, because only such a discount keeps the listed prices an upper bound;
  - the body is not an endpoints listing: not JSON, a `data.id` of another model, an `endpoints` that is not an array, an endpoint without a `pricing` object, or `overrides` that are not an array of objects;
  - the endpoint list is empty (an alias);
  - the entry cannot hold more prices.
- **Failures.** Some endpoints requests fail: they do not complete in `page_timeout`, answer another status than 200, or are not sent before `total_timeout` passes. Such a request does not fail the source, and the model keeps the ceiling `previous` had for it. A model the listing does not name gets no entry and costs no request. A source whose listing fails sends no endpoints request and keeps its previous entries, ceilings included. A model whose ceiling is not asked for again gets none, as the listing alone gives none; a missing ceiling makes a bound at the gateway refuse rather than guess.
- **Report.** `SourceReport::ceiling_requests` counts the endpoints requests. `ceilings` counts the models written whole. `ceiling_gaps` holds a `CeilingGap` for every model or unit asked for and not written: the model, the unit (empty for the whole model), the endpoint price that left it out, a fixed reason, and whether the previous ceiling was `kept`. The gaps come by model id in order. No URL, header, credential or body is in them.
- **Layers.** Ceilings are provider facts, part of `generated`. An overlay's ceiling unit replaces the generated one, unit by unit, as for listed prices, and `diff` lists an entry whose ceiling changed in `changed`.
- **Endpoint rows.** The same endpoints listing gives the model's `endpoints`, one row per listed endpoint, keyed by its `tag`: OpenRouter documents the tag as the endpoint's slug (`provider[/variant][/region][/tier]`), which `provider.only` and `provider.order` take, while `provider_name` is a display name. A row keeps `provider_name`, `tag`, `quantization`, `service_tier`, `status`, `context_length`, `max_prompt_tokens`, `max_completion_tokens`, `supported_parameters`, `discount` and the prices; the performance statistics (`latency_last_30m`, `throughput_last_30m`, `uptime_*`) change too often to be catalogue data and are left out, and so is a member a row cannot hold.
  - **Prices.** A row's prices are read as a models listing's are: as listed, with the input bands of its long-context overrides (`prompt+128000`), a time window at the dearest, and a member left out for an override the row cannot hold, named in `endpoint_gaps`. The listing multiplies the prices by (1 - `discount`), so a discount from 0 to 1 keeps the listed prices at least what the endpoint bills; the row keeps them as listed and the discount beside them. A row whose discount is not a number from 0 to 1 keeps its tag and has no prices and no discount. A member the route ceiling reads (the ceiling's units above) at a variable (negative) price or one too large for the catalogue is left out of the row, with the units its tokens would otherwise be billed at (a variable cache read takes the prompt price with it), as a models listing's member is; a member no unit reads stays at a variable price, so a bound over it has no total.
  - **A whole set.** A model's rows are every endpoint its listing names, or none: an endpoint without a tag the catalogue can hold, a tag listed twice or more than 256 endpoints leave the model without rows, since a set with one endpoint missing could make another look like the only one a routing value names.
  - **As old as their entry.** A model the listing names gets rows only from the endpoints listing read in this refresh: one whose endpoints request fails keeps its previous ceiling and has no rows, and `diff` lists it in `changed`. A source whose listing fails keeps its previous entries whole, so their rows stay with their ceilings, as old as the refresh that wrote them, and so do the rows of a file written with `--write-partial`. A row carries no time of its own.
  - **Bounds.** The rows one refresh reads are at most `max_endpoint_rows` of `config/catalogue-refresh.json` (4096), embedded at build time: a model whose listing would pass it has no rows and a gap, and its ceiling is read as before. Rows never cost the refresh an entry or a ceiling: when the catalogue cannot hold them (beside a source's own listing, beside the entries the refresh keeps or the other sources, or under the overlays), the refresh drops every row, from the listings it took and the previous entries it keeps, and tries that step once more; only then does it fail as it would without rows. Each source whose rows were dropped has one gap without a model, "endpoint rows dropped: the catalogue cannot hold them".
  - **Batch.** A `vendor/model:batch` variant that `ceiling_models` names gives its rows to `vendor/model` under the tier (`"tier": "batch"`), in place of any the entry had there, as its prices are; the variant's own entry keeps its rows.
  - **Report.** `SourceReport::endpoint_rows` counts the models whose rows were written, and `endpoint_gaps` holds an `EndpointGap` for every model asked for without rows (an empty `tag`), every row without prices (`price` `discount`), every row without a readable `prompt` or `completion`, which every endpoint lists (`price missing at an endpoint`, `price at an endpoint is not decimal text`; the row keeps its tag and its other prices), and every price member a row left out, with fixed text. A source that fails reports no rows and one gap per model, "listing failed", as its ceilings do. The tool prints one line per gap.
  - `CatalogueEntry::endpoints` and the report's members are advertised as `sp::capability::GatewayEndpointRows` (bit 29), which `RequiredProvider` includes.

Listings are sometimes wrong. On 2026-10-19 the Gemini listing named `generateContent` for `gemini-omni-1.1-flash`, which answers only on Interactions. The embedded catalogue corrects that, so pass it as the first overlay.

The `sp_catalogue_refresh` tool, built with the tests, runs a refresh from the command line. It reads `OPENROUTER_API_KEY`, `GEMINI_API_KEY`, `ANTHROPIC_API_KEY` and `OPENAI_API_KEY` and never prints them:

```bash
sp_catalogue_refresh --out models.json --generated generated.json --builtin-overlay [--previous generated.json] [--overlay mine.json]
                     [--ceiling vendor/model]...
```

If a source fails, the tool exits 3 and writes nothing, so a scheduled job keeps the file it had during an outage; `--write-partial` writes the catalogue anyway, with the failed sources' previous entries. `--min-kept-percent` sets that share and `--allow-drop` accepts a listing that names no models or fewer than it, and `--url <source>=<url>` reads a source's listing from another URL. `--ceiling <id>` adds an OpenRouter model to `ceiling_models`. The tool then prints the counts and one line per gap, and a gap does not change the exit status. Each file is replaced whole or not at all.

### Pricing by the catalogue

`sp::pricing` (`<core/pricing.h>`) turns a catalogue entry's prices into exact amounts and estimates a call's cost from its usage. It never fetches: refresh the catalogue first when prices may have changed.

**Prices.** `price_of(entry)` reads the entry's decimal USD per unit as exact nano-USD per million units: `input`, `output`, `cache_read`, `cache_write`, `reasoning`, `input_audio`, `output_audio`, `cache_read_audio` (a cached audio input token; OpenRouter's `input_audio_cache`), and `request`, which is per request.
- **Unit names.** OpenRouter's names (`prompt`, `completion`, `input_cache_read`, `input_cache_write`, `input_cache_write_1h`, `internal_reasoning`, `audio`, `audio_output`) are the same units, and a plain name wins over them. `input_cache_write_1h` is `cache_write_1h`, the 1-hour cache write.
- **Units not read.** Other listed units, such as OpenRouter's `image` and `web_search`, stay in the entry but are not applied: no usage counter counts them. A server tool's fee is a `tool:<type>` unit that a reservation reads (`BoundRequest::tool_uses`).
- **Input length.** `price_of(entry)` takes the input length 0, which is above no band, so it gives the base rates. Reserve with `dearest_price_of` or `upper_bound(entry, tier, request)`.
- **Variable prices.** A negative listed price, OpenRouter's `-1` for a variable price, is no price, and it leaves its unit without one. A row applies to a request when it is of the request's service tier and the request is above its band (for a reservation, a band the request may reach), under either spelling of its unit, even where a higher band or the plain spelling is the one that prices the request. When such a row has a variable price, its unit has no price for that request, whatever its other rows: `price_of` leaves the unit out, `dearest_price_of` has no rate at all (a bound over it reads every unit's rate, so a price without only that unit would bound the call below the bill), the estimate bills none of its tokens at another unit's rate and names it in `unpriced` when the call billed it, and `upper_bound(entry, tier, request)` and `worst_case` give no total when they read it. A variable row that does not apply (another tier, a band the request is not above) changes nothing. An entry whose every row is variable prices no unit, as before.
- **Precision.** A price finer than 1e-15 USD rounds up.

**Estimate.** `estimate(catalogue, family, origin, completion.model, completion.usage)` prices the call by the served model's priced entry. It falls back to the requested model's entry and then sets `requested_entry`.
- **Input.** `input_uncached` bills at `input`, or else `input_total` less the cache counters. Cache reads bill at `cache_read` and cache writes at `cache_write`, or at `input` when the entry gives no cache price; `assumptions` names that rule.
- **Output.** With a `reasoning` price, reasoning tokens bill at it and the rest of `output_total` at `output`. Otherwise all output bills at `output`. `request` is charged once.
- **Dearer rates.** Messages' 1-hour cache writes bill at `cache_write_1h` and image output tokens at `output_image` (a listing's `image_output`), from the usage's breakdown (`cache_creation.ephemeral_1h_input_tokens`, `candidatesTokensDetails.IMAGE`, `output_tokens_by_modality.image`) or Chat's `completion_tokens_details.image_tokens`. Image tokens beside an entry without an `output_image` price leave no total (`output_image`). A realtime turn's image input (OpenAI `input_token_details.image_tokens`; Google Live `realtime.image_tokens`, which the codec copies from `promptTokensDetails.IMAGE`, a key a Generate usage shares and whose image tokens bill at the input rates) bills at `input_image` out of the uncached input, and leaves no total (`input_image`) where the entry has no such price. A usage that does not say how many of its input tokens were image tokens (no image count, no modality breakdown of the input, none of the OpenAI realtime input counters: a Chat or Responses usage) bills its uncached input that is not audio at the dearer of `input` and `input_image` when the request may have carried an image (assumption `input at input_image`), and a variable `input_image` leaves it no total (`input_image`). `estimate(..., facts, tier)` reads that from `RequestFacts::image_input`, so a text-only request bills at `input`; `estimate(..., tier)` without the facts cannot tell, and takes the request to have carried one. The cache reads, the cache writes and a Messages compaction iteration's input tokens may be image tokens too: each bills at the dearer of its own rate and `input_image` (assumptions `cache_read at input_image`, `cache_write at input_image`, `input at input_image`), within the bound, which reserves every input token at the dearest input rate. A realtime transcription turn's `seconds` bill at the entry's `item:second` row without a qualifier, and leave no total (`item:second`) without one; beside no token counter, the entry's `input` and `output` must be declared zeros (`"0"`), else no total (`input`, `output`). A Google Live turn's `thoughtsTokenCount`, which its output total leaves out, bills at `reasoning`, else at `output`. Without a breakdown, those tokens bill at the dearer rate and `assumptions` says so.
- **Audio.** The audio part of the input (Chat `prompt_tokens_details.audio_tokens`, Generate `promptTokensDetails.AUDIO`, Interactions `input_tokens_by_modality.audio`, a realtime turn's OpenAI `input_token_details.audio_tokens`) bills at `input_audio`, out of the uncached input, and the audio part of the output (Chat `completion_tokens_details.audio_tokens`, `candidatesTokensDetails.AUDIO`, `output_tokens_by_modality.audio`, a realtime turn's OpenAI `output_token_details.audio_tokens` or Google `responseTokensDetails.AUDIO`) at `output_audio`. Audio tokens with no such price, and more uncached audio input than uncached input, leave no total. A reported zero count is no audio.
- **Cached input by modality.** Where the usage breaks the cache reads down by modality (a realtime turn's OpenAI `input_token_details.cached_tokens_details`, Generate and Live `cacheTokensDetails`, Interactions `cached_tokens_by_modality`), the cached audio bills at `cache_read_audio` and the rest of the cache reads at `cache_read`. The audio counters above count the cached audio too, so `input_audio` bills the audio less its cached share. An entry without a `cache_read_audio` rate, or with one at a variable price, leaves cached audio unpriced (`cache_read_audio`): it is never billed at the cached text rate. So is cached audio above the audio tokens or the cache reads. A realtime turn's cached image tokens (`cached_tokens_details.image_tokens`, or `cacheTokensDetails.IMAGE` beside Live's `realtime.image_tokens`) have no unit and leave no total (`cache_read_image`); a Generate usage's cached image tokens bill among the cache reads, as its image tokens bill at the input rates. A usage without such a breakdown (Chat, Responses) bills its cache reads at `cache_read`, except that where it reports input audio and the entry lists `cache_read_audio`, as many cache reads as there are audio tokens bill at the dearer of the two rates (they may be cached audio; assumption `cache_read at cache_read_audio`), and a variable `cache_read_audio` leaves them unpriced. An OpenAI realtime turn whose text, audio and image input tokens do not sum to `input_tokens` is `UsageQuality::Inconsistent` (a conflict on `input_tokens`) and has no total (`input`).
- **Zero rates.** A unit listed at `"0"` bills at zero. When the unit it refines has a price (`input` for cache and audio input, `output` for reasoning, image and audio output), `assumptions` names it, as `reasoning at zero`.
- **Lower bound.** `lower_bound` is set when the usage is `Partial` (still arriving) or `Inconsistent` (its counters contradict each other): the provider may bill more than `total`.
- **Route ceiling.** `estimate(..., tier, true)` prices a routing gateway's call whose endpoint is unknown at the entry's route ceiling: every input token at `ceiling_input` and every output token at `ceiling_output`.
- **Rounding.** The exact sum is rounded up once, to whole nano-USD, with `Evidence::Derived` and `CostRounding::CeilingCatalogueProduct`.
- **No total.** There is no `total` when the model has no priced entry, a billed counter has no price or no count, a usage counter is not priced, or a route ceiling is asked for and missing; `unpriced` names which: `model`, `tier`, `ceiling`, `input`, `output`, `input_audio`, `output_audio`, `output_image`, `input_image`, `cache_read_audio`, `cache_read_image` or `toolUsePromptTokenCount`.
- **Variable rows.** A unit with a row that applies at a variable price prices none of the tokens it may bill: cache reads and writes are not billed at `input`, reasoning tokens not at `output`, and the unit is named in `unpriced` (`cache_read`, `cache_write`, `cache_write_1h`, `reasoning`, or the unit itself) when the usage counts any of its tokens. Without the 1-hour split, a variable 5-minute or 1-hour write rate leaves every cache write unpriced. Without a modality breakdown, a variable `output_image` leaves the output unpriced. A Messages compaction iteration has neither, so its cache writes beside a variable `cache_write_1h` and its output tokens beside a variable `output_image` are unpriced the same way, the unit named once. A variable `request` (or `ceiling_request` at the route ceiling) leaves every call unpriced. At the route ceiling a variable `ceiling_input` or `ceiling_output` is named as that unit, with any variable `request` and `ceiling_request`; a ceiling the entry does not list is `ceiling`, with the variable ceiling units but not the fees.
- **Not priced.** Server tool fees are not in an estimate; a host that reserves them settles them itself. Gemini's `toolUsePromptTokenCount` bills beyond the prompt count and has no price either, so a usage that reports it has no total.
- **Extensions.** `estimate(..., facts, tier)` takes the facts the request was prepared with (`PreparedRequest::facts()`) and prices under the tier it bills under (`pricing::billed_tier`), so `speed: "fast"` is priced at the fast rows. An extension whose value no catalogue row prices leaves no total (`unpriced` names `extension:<key>`), and two tiers leave none (`tier`). `estimate(..., tier)` without the facts reads no extension, and takes the request to have carried an image (see image input above).
- **Service tier.** `estimate(..., tier)` matches the tier exactly. The usage does not say which tier billed the call, so pass the tier the request asked for. A name the entry has no rows for, such as a response's `default` or `auto`, selects none: the reason is `tier` when the entry is priced in other tiers, and `model` when it is priced in none. List the name's rows in a catalogue layer to price it.

**More units.** An entry's `pricing` may also list, in any catalogue layer a host merges:
- `cache_write_1h` (a 1-hour cache write) and `output_image` (an image output token);
- `ceiling_input`, `ceiling_output` and `ceiling_request`, a routing gateway's route ceiling: the dearest of the model's endpoints, which a host pins as OpenRouter's `provider.max_price`. A refresh writes them for the OpenRouter models a source names in `ceiling_models` ([route ceilings](#refreshing-the-catalogue-from-provider-listings)), or a host writes them in its own layer;
- `tool:<type>`, a fee per use of a server tool (`tool:web_search_20250305`, `tool:openrouter:web_search`). A listed `"0"` is a declared zero.

Any unit may carry a service tier and an input band, in that order: `<unit>[/<tier>][+<tokens>]`.
- **Tiers.** `input/flex` and `output/priority` price a service tier. `price_of(entry, tier)` and `estimate(..., tier)` read only the tier's units, so a tier the entry does not price has no price.
- **Bands.** `input+200000` prices a call with more than 200,000 input tokens, cache reads and writes included, for all of its tokens: a long-context surcharge. Unit by unit, the highest band the call is above wins over the lower ones and the unbanded unit. `price_of(entry, tier, input_tokens)` takes the call's input length, and `estimate` takes it from the usage.
- **Malformed.** A unit whose band is not a decimal count is no unit.

**Item units.** An entry may also price an item a call makes or takes, rather than a token, under the reserved prefix `item:`. A models listing never gives one, since a listed key in the `item:` or `ceiling_item:` namespace is a skipped price, so item units come from a catalogue layer a host writes. `price_of`, `estimate`, `upper_bound` and the chat worst-case bound read no item unit; the [endpoint bound](#the-bound-of-an-endpoint-call) prices with them.
- **Kinds.** `descriptor::item_kinds` (`<descriptor/catalogue.h>`) names each kind and what one unit counts: `item:image`, an image the call makes; `item:input_image`, an image the call takes as a reference; `item:character`, a character of the text to speak, as the provider counts it; `item:second`, a second of audio taken or of video made, in whole seconds rounded up; `item:document`, a document the request ranks; `item:search_unit`, a search unit as the provider counts it. An `item:` unit of another kind is refused.
- **Qualifier.** `item:<kind>[<key>=<value>,...]` prices only a call that offers each dimension it names with that value, such as `item:image[quality=high,size=1024x1024]` or `item:image[operation=edit]`. Keys are lower-case letters, digits and `_`, in increasing order and each named once. Values are 1 to 64 letters, digits, `:`, `.`, `_` or `-`, the characters of a request token. A qualifier names one to eight dimensions (`max_item_dimensions`), and the whole unit is at most 256 bytes.
- **Tier and band.** They follow the qualifier, in the grammar's order: `item:<kind>[<qualifier>][/<tier>][+<tokens>]`, such as `item:image[quality=high]/batch+200000`.
- **One spelling.** An item unit loads only in that form. A `ConfigError` at `/models/<i>/pricing/<unit>` refuses unsorted or repeated keys, an empty qualifier, tier or band, a band of zero or with a leading zero, a qualifier after the tier or the band, and a qualifier on a unit that is not an item unit. Other units keep their rule. A later layer replaces an item unit by its exact key, and the canonical text, the digest and the diff hold it as written, so a catalogue without item units keeps its bytes.
- **Lookups.** `<core/endpoint_pricing.h>` gives the rate of an item unit for a call's dimensions (sorted by key): `dearest_item_price(entry, unit, dimensions, tier, input_tokens)`, the dearest row that applies, to reserve with; and `item_price`, the most specific row, to estimate with: of each qualifier its highest band the call is above, then the row whose qualifier names the most dimensions, the dearest of those. A row applies when it is of the unit and tier, the call is above its band, and the call offers every dimension it names with an equal value. A dimension the call leaves unset matches no row that names it, so only a row without a qualifier prices such a call: write one to state the price whatever value the provider picks.
- **Zero and absence.** A listed `"0"` is a declared zero. A unit the entry does not list has no price, never a price of zero, and a variable price (`-1`) on a row that applies gives no price.

**Reservation bound.** `upper_bound(price, BoundRequest{input_tokens, output_tokens, route_ceiling, tool_uses})` is the most a call within those bounds can bill.
- **Prices.** Pass `dearest_price_of(entry, tier, input_tokens)`: each unit at its dearest over every band a call of at most `input_tokens` may fall in. `upper_bound(entry, tier, request)` does that with the request's input limit. A `price_of(entry)` price has no bands. With any row at a variable price that the request may reach, of any unit (an unused `tool:<type>` fee's included), `dearest_price_of` is empty, so `upper_bound(price, request)` over it has no total and names `input` and `output` (for the sides with tokens) and each tool fee; bound from the entry to have the unit named: `upper_bound(entry, tier, request)` gives no total when a unit it reads has a variable row that the request may reach, and names that unit.
- **Rates.** It prices the input tokens at the dearest input rate (input, cache reads, cache writes, 1-hour writes, audio input, cached audio input, and for `upper_bound(entry, tier, request)` the input's image tokens, `input_image`, since a request may carry an image) and the output tokens at the dearest output rate (output, reasoning, image output, audio output). With `route_ceiling`, the ceiling rates replace the listed ones.
- **Fees.** It adds the request fee and each tool's fee times its uses.
- **Rounding.** It rounds up once, as `estimate` does, so for usage within the bounds `estimate` never exceeds it.
- **No total.** `unpriced` names what has no price (`input`, `output`, `ceiling`, `tool:<type>`), a unit the bound reads with a row at a variable price (`cache_read`, `cache_write`, `cache_write_1h`, `input_audio`, `cache_read_audio` for input tokens, `reasoning`, `output_image`, `output_audio` for output tokens, `request` always, and at the route ceiling `ceiling_input`, `ceiling_output`, and, when both ceilings are listed, `request` and `ceiling_request`; `ceiling` only for a ceiling the entry does not list), or `overflow`.
- **Compaction.** Messages compaction iterations and Gemini's tool-use prompt tokens bill outside the call's counters and are not bounded.

**Compared with reported cost.** On 2026-10-19 the estimate from a refreshed OpenRouter catalogue equalled OpenRouter's reported `usage.cost` to the nano-USD for `openai/gpt-5-nano` (with reasoning tokens) and `google/gemini-2.5-flash-lite`, buffered and streamed. For `meta-llama/llama-3.1-8b-instruct` it was higher than the reported cost, because OpenRouter routed the call to a cheaper endpoint than the listed price. On an aggregator the listed price is not the price of the endpoint that served the call, so prefer `Usage::provider_cost` there and use the estimate when the provider reports none.

### Worst-case cost of a prepared request

`sp::runtime::worst_case_cost(prepared, catalogue)` (`<runtime/cost.h>`) is the most a prepared chat request can bill, from the request's own caps and the catalogue's prices. It is a stateless function of its arguments: nothing is fetched, reserved or recorded, so a host keeps its own ledger and holds the amount it takes from here. `pricing::worst_case(input, catalogue)` (`<core/pricing.h>`) is the same computation over plain data, for a host that holds the facts itself.

```cpp
#include <runtime/cost.h>

auto prepared = client.prepare(std::move(request), run);
sp::runtime::WorstCaseOptions options;
options.measured_input_tokens = counted_prompt_tokens;   // optional; must not understate the prompt
auto bound = sp::runtime::worst_case_cost(prepared, *catalogue, options);   // or without `catalogue`: the descriptor policy's own
if (bound.total) {
  hold(bound.total->nano_usd);   // this one prepared request, over every attempt the retry policy allows
  if (bound.route_ceiling && !bound.pinned) { /* prepare again with provider.max_price = *bound.pin */ }
} else {
  for (const auto& why : bound.unbounded) log(sp::pricing::to_string(why.by), why.subject, why.detail);
}
```

**What is bounded.** One prepared request: the attempts the retry policy allows, each the sum over the request's model invocations (one, or `model_invocation_limit` with server tools) of:
- **Input.** With one invocation, the host's measured count, else the model entry's input limit (`input_limit`, else `context_window`), and never above that limit. With several invocations, which server tools make by re-prompting the model with their results, the first as above and each later one at the limit, which must then exist. The count is the requested model's; a fallback model is bounded by its own limit, because its tokenizer may count differently.
- **Output.** The request's output cap on every invocation, at the dearest output rate.
- **Image input.** For a request that carries an image (`RequestFacts::image_input`: an image, document or video in a message part or a tool result's part, since providers bill a document's pages and a video's frames as image input, or a continuation the service holds), and for one bounded without facts, the dearest input rate includes `input_image`, so every input token may bill at it; a variable `input_image` is `ModelPrice`, and a listed per-image `image` price leaves no total (below). A text-only request's bound does not read it. `upper_bound(price, ...)` bounds a request without image input: it reads no `input_image`, which `ModelPrice` does not hold, so bound a request with image input from the entry (`upper_bound(entry, tier, request)`, which takes the request to carry one) or with `worst_case`.
- **Fees.** The request fee once, and each server tool's fee times its cap once. Tools that share a cap (all hosted tools of a Responses request share `max_tool_calls`; a Messages tool has its own `max_uses`) are bounded at the dearest fee of the group. The unit is `tool:<type>` under the tool's wire type.
- **Candidates.** The requested model and each of Chat's fallback `models`, at the dearest.
- **Service tier.** `DescriptorPolicy::billing_tier` maps the request's tier to the catalogue's: the standard tier prices at the unlabelled rates, and a tier the entry does not price has no price. Under a tier, an entry that prices a unit the bound reads (a cache or audio unit, `input_image` for a request that may carry an image, reasoning, a request fee, a tool fee) at the standard rates without a row in the tier has no bound (`TierPrice`, "the entry prices <unit> at the standard rates but not under service tier '<tier>'"), and the estimate under that tier none (`tier`): the unit would otherwise be priced at another unit's rate. Bands are read at the largest single invocation's input.
- **Prices beyond tokens.** An entry that keeps a listed member no unit reads has no total in these cases (`UnboundedBy::ModelPrice`, the model as subject, the member in the detail), the member above zero or at no fixed amount, in any tier or band: `image` (price per input image) for a request that has an image in its input (a message part, a tool result's part, or a continuation the service holds, such as `previous_response_id` or `previous_interaction_id`), and for one bounded without facts (`upper_bound(entry, ...)` included); `web_search` for a request with an OpenRouter plugin; and any member the SDK does not know (`descriptor::listed_members` lists the ones it does) for every request. `image_token` is a token price the route ceiling covers, and `input_audio_cache` is the unit `cache_read_audio`. A member the catalogue left out because an override prices it dearer than the base price, or that only an override lists, stays in the entry at a variable price, so the check still sees it; an entry with no room for that marker keeps no price. Nothing in the entry says how many such items a call bills, so a total would be below the bill; a host that wants one states the price in its own layer as an `item:` unit or a tool fee. A listed `0` is free.
- **Extensions that change the price.** An extension value the policy's `prices` price under a tier ([policy-admitted extensions](#policy-admitted-extensions)), such as `speed: "fast"`, prices the call under that tier's rows (`pricing::billed_tier(facts, tier)`); an entry without rows in it has no bound (`TierPrice`). A value the policy prices as no row states, such as `inference_geo` other than `global`, leaves the call without a bound (`Unmodeled`, subject the extension's key). Two different tiers, the request's and an extension's, or two extensions', have no bound either (`TierPrice`, subject the extension's key), since nothing states how they combine; a batch item with `speed: "fast"` names a tier beside the batch tier, so it has none.
- **Routing gateway.** At the route ceiling (`ceiling_input`, `ceiling_output`, and the request fee, the dearer of `request` and `ceiling_request`, when the entry lists one), the dearest over the candidates. The output ceiling covers image output tokens too (`image_output`), whether or not the request asks for image output. The bound holds only if the request carries `bound.pin` as `provider.max_price`, the ceiling lowered field by field to the request's own cap; `bound.pinned` says it already does. The host prepares the request again with the pin.
- **Attempts.** The retry policy's `max_attempts` multiply the sum, or one attempt when retry is off.

The fees and the tool uses are charged once per attempt, the tokens on every invocation. The bound is for one request. A host that may send several (the steps of a run, a loop, a retry of its own after the SDK's attempts end) multiplies by their number; nothing here bounds a run.

**Endpoint calls.** For a prepared [non-chat endpoint](#non-chat-endpoints) call, the bound follows what the policy states about the operation the call performs (`PreparedRequest::endpoint_facts().billing`):
- **Not billed** (`EndpointBilling::None`: moderation, token counting, file calls, a job's poll and download, a batch's get, cancel, deletion and results, generation statistics). `total` is exactly zero (`Evidence::Derived`, `CostRounding::CeilingCatalogueProduct`) and nothing is unbounded. The catalogue is not consulted, so the model needs no entry. The usage a poll's or a generation read's answer reports is the cost of another call, the job or the generation it describes, and is not this call's.
- **Not stated** (`Unstated`: a policy without the fact's `billing`, or a per-operation statement that does not name the operation). No total, and the reason is `Billing` with the subject `<endpoint>/<operation>` (`moderation/check`). A missing statement never reads as not billed.
- **Billed by its model** (`Model`: images, decisions, embeddings, rerank, speech, transcription, a video submit). The bound is [`endpoint_worst_case_cost`](#the-bound-of-a-prepared-endpoint-call), given `WorstCaseOptions::measured_input_tokens` and no audio length, as a `WorstCase`: its `total`, `unbounded`, `entry`, `model` and `attempts`; its token lines as `input_tokens` (and `invocation_input_tokens`) and `output_tokens`; one invocation; and its `route_ceiling`, `pin` and `pinned`, set only for an embeddings call at a routing gateway bounded at its request's cap. The item lines (images, seconds, characters) are only in `EndpointBound`. A transcription whose model prices seconds above zero needs the audio's length, which only `endpoint_worst_case_cost` takes, so here it has no total (`Quantity`, subject `item:second`).
- **Carried** (a batch submit). The bound is `endpoint_worst_case_cost`, without measured input, as a `WorstCase`: its `total`, `unbounded`, `entry`, `model` and `attempts`, with no tokens and no invocations of its own, since each request it carries is bounded on its own ([the bound of a batch](#the-bound-and-the-estimate-of-a-batch)). An inline batch (Anthropic, Google) is bounded from its requests; an OpenAI batch, whose requests are in an uploaded file, has no total here (`Unmodeled`, subject `batches/submit`), and `batch_worst_case_cost` bounds it from its items.

**No bound.** `total` is unset and `unbounded` lists every reason, each with a kind, the subject and a phrase:

| `UnboundedBy` | Subject | Meaning |
|---|---|---|
| `OutputCap` | | the request states no output cap |
| `InputBound` | model | no measured count and no catalogue limit, or several invocations and no limit |
| `Invocations` | | the request does not state how many invocations it may make (an uncapped server tool) |
| `ModelPrice` | model | no entry, or an entry with no price at the origin, or no rate the bound needs, or a row of a unit it reads at a variable price (the detail names the unit and the row), or a listed `image` or `web_search` price above zero for an image input or a plugin the request carries |
| `TierPrice` | model, or extension key | the entry prices no unit under the request's tier, or an extension's value names a tier beside another |
| `ToolFee` | tool type | the entry lists no `tool:<type>` fee, or a fee row at a variable price |
| `ToolCap` | tool type | the tool's uses are uncapped: the request sets none, the policy admits none (code execution takes no `max_uses`), or the family has none (Google's built-in tools) |
| `RouteCeiling` | model | a gateway entry without a ceiling, a ceiling at an origin that is not a gateway, or one above the largest `max_price`; a ceiling row at a variable price, or at one past 64 bits, is `ModelPrice` with the unit and the row, and so, when both ceilings are listed, is a variable request fee |
| `Unmodeled` | what | OpenRouter plugins, an extension whose value changes the price in a way no catalogue row states (its key), an OpenAI batch submit (`batches/submit`: its requests are in an uploaded file) or a request that did not prepare |
| `Overflow` | | the bound does not fit 64 bits |
| `Billing` | endpoint/operation | the policy does not state whether the provider bills the endpoint call's operation |
| `Quantity` | unit | the request does not state a quantity of a unit the entry prices above zero (an endpoint call) |

An endpoint call billed by its model has the reasons, with the subjects, of [its bound](#the-bound-of-an-endpoint-call).

**Not bounded.** Messages compaction iterations and Gemini's tool-use prompt tokens bill outside the counters, as for `upper_bound`. A request that names no service tier is priced at the standard rates, because neither the request nor the policy states another; an account that bills it at a dearer tier is not covered, so name the tier to bound it. A model whose entry lists no `cache_write` rate is bounded with its other input rates, so cache writes that bill above them are not covered. For usage within the caps, `estimate` never exceeds the bound less the tool fees it does not price. The bound is for a reservation, not for settlement: settle on the usage and the provider's reported cost.

### The bound of an endpoint call

`sp::pricing::endpoint_worst_case(input, catalogue)` (`<core/endpoint_pricing.h>`) is the most one non-chat endpoint call can bill, computed over plain data: the call's facts (`EndpointFacts`, `<core/endpoint_facts.h>`) and the catalogue's prices. It is a stateless function of its arguments; nothing is fetched, reserved or recorded.

```cpp
#include <core/endpoint_pricing.h>

sp::EndpointFacts facts;                   // endpoint, operation, billing, family, origin, model, gateway
facts.dimensions = {{"quality", "high"}, {"size", "1024x1024"}};    // sorted by key, each key once
facts.quantities = {{"item:image", 2}, {"input", std::nullopt, sp::EndpointQuantity::Source::InputLimit},
                    {"output", std::nullopt, sp::EndpointQuantity::Source::OutputLimit}};
sp::pricing::EndpointWorstCaseInput input;
input.facts = &facts;
input.attempts = retry_policy.max_attempts;          // the attempts the retry policy allows
input.charge_on_accept = endpoint_fact.charge_on_accept;   // the policy's descriptor::EndpointFact for the call
auto bound = sp::pricing::endpoint_worst_case(input, *catalogue);
if (bound.total) hold(bound.total->nano_usd);
else for (const auto& why : bound.unbounded) log(sp::pricing::to_string(why.by), why.subject, why.detail);
```

**What it takes.** `EndpointWorstCaseInput` holds:
- `facts`: the call's facts.
- `service_tier`: the catalogue tier the call is priced under, empty for the standard rates. A tier the facts name (`EndpointFacts::service_tier`) is the call's; this may repeat it, and naming another is `TierPrice`.
- `measured_input_tokens`: the host's count of the input. It must not understate it.
- `stated_seconds`: the audio's length in whole seconds, rounded up, for a quantity whose source is `StatedSeconds`. It must not understate it.
- `attempts`: the attempts the retry policy allows.
- `charge_on_accept`: the provider charges the operation once it accepts it (`EndpointFact::charge_on_accept`).
- `measured_carried_input_tokens`: the host's count of the input of each request a call carries, by custom id, each id once. A request without one is bounded at its model's input limit.

**What it bounds.** By the operation's billing:
- **`None`.** Exactly zero, with no catalogue lookup.
- **`Unstated`.** No total.
- **`Carried`.** The sum of a bound of each request the call carries (`EndpointFacts::carried`), under the tier `carried_tier` ([the bound of a batch](#the-bound-and-the-estimate-of-a-batch)).
- **`Model`.** Bounded by the entry `find(family, origin, model)` gives, under the call's tier: the facts' `service_tier`, else the input's. Under a tier, only the tier's rows price the call, and an entry that prices a unit the call may be priced by (a token unit, the request fee, a route ceiling, an item unit whatever its qualifier) at the standard rates without a row of it in the tier is `TierPrice`, as for a carried request: the standard rates are not the tier's, and pricing that unit at another of the tier's rates is not its price.

**Quantities.** Each `EndpointQuantity` names a unit and its count, which is `at_most` when the request states it. Without `at_most`, the count comes from the quantity's source:
- `InputLimit`: the entry's input limit (the smaller of `input_limit` and `context_window`) times `per`, the number of inputs when the limit counts per input. A measured count is capped at that product.
- `OutputLimit`: the entry's `output_limit`.
- `StatedSeconds`: `stated_seconds`.
- `Request`: none, so the quantity is not stated.

**Dimensions.** The call offers its `dimensions` and its operation (`operation=<operation>`, added when the facts do not state it), so a row qualified by another operation does not apply. A dimension the call leaves unset is offered by no value, so only a row without a qualifier prices it. A dimension offered with an empty value is a member the call has but whose value it cannot state: it matches no row, and when a row of the unit (in the tier, in any band) names its key, that row may apply, so the unit has no price (`ModelPrice`, subject the unit with that key alone, as `item:image[operation=generate,style]`), and `dearest_item_price` and `item_price` give none.

**Prices.**
- **Input.** `input` bills at the dearest input rate: `input`, `cache_read`, `cache_write`, `cache_write_1h`, `input_audio`, `cache_read_audio` or `input_image`. An `input` rate is needed. An `input_image` quantity counts image tokens of the input: one that can be above zero needs an `input_image` rate, and an `input` quantity whose count, when both are stated, is at least its own.
- **Output.** `output` bills at the dearest output rate: `output`, `reasoning`, `output_image` or `output_audio`. An `output` rate is needed.
- **Request fee.** `request` is charged once when the entry lists it.
- **Items.** An `item:<kind>` quantity bills at `dearest_item_price` for the offered dimensions.
- **Bands.** The `input` count is the input length that picks bands. When it is not stated, every band applies, and since the call may then be above no band, a unit has a rate only when a row of it applies at every length, a row without a band in the call's tier; the rate is then the dearest over every row. Without one it is `ModelPrice` with the unit as subject: the first unit of the input or the output tokens (`input`, `output`; the other units of a set bill only above a row of the first and are taken at the dearest of their rows), `input_image` when the call has image tokens, the request fee, and an item unit whose rows the call's dimensions match are all banded. A stated length picks the bands as before.

**Declared zeros.** A quantity that can be above zero needs a rate. A listed `"0"` is a declared zero. A unit the entry does not list has no price, never a price of zero, and neither does a row that applies at a variable price (`-1`). A rate above zero needs the count. A unit whose rates are all declared zeros needs no count.

**Total.**
- **Rounding.** The lines (`EndpointLine`: unit, price key, count, rate) and the fee are summed exactly and rounded up once to whole nano-USD.
- **Attempts.** A charge-on-accept operation bounds one attempt, since the runtime sends such a call again only when the provider never accepted it. Any other operation multiplies by `attempts`.
- **Result.** `EndpointBound` holds `total`, the `entry` and `model` that priced the call, the `lines` of one attempt and the `attempts` they were multiplied by, and at a routing gateway `route_ceiling`, `pin` and `pinned` (below). With any reason in `unbounded` there is no total and no lines, never a partial sum.

**At a routing gateway.** The router picks among endpoints at different prices, so the listed rates do not bound a call there. OpenRouter enforces a request's `provider.max_price.prompt` for embeddings (a cap below every endpoint's price was refused with "No endpoints found that satisfy the max price", 2026-11-20), and does not for images, transcription or rerank (a cap below the price was served at the price), so only an embeddings call is bounded there:
- **Which calls.** A call whose every quantity is input tokens (`input`: an embeddings call without media inputs) and whose facts state the request's prompt cap above zero (`EndpointFacts::max_price`, which `embeddings::endpoint_facts` reads from the request's `extensions`). A cap of zero is no cap the bound takes, since how the gateway answers one is not known. Every other call at a routing gateway (decisions, images, rerank, speech, transcription, videos, and embeddings without the cap or with media inputs) is `RouteCeiling`, subject the model, "an endpoint call at a routing gateway has no per-item route ceiling and no pin".
- **The price.** Every input token at the lower of the entry's route ceiling `ceiling_input` (the dearest row that applies in the tier, from a refresh or a host layer) and the cap. The line's row is `ceiling_input`'s key, or `provider.max_price.prompt` when the cap is lower. The listed rates are not read.
- **The pin.** `route_ceiling` is set, `pin` is the request's cap with its prompt amount lowered to the ceiling, and `pinned` says the request's cap is at most that pin as a host writes it: the cap's amount is at most the pin's, or is what the JSON number nearest the pin's amount reads as (a pin of 20000000 nano-USD written as `0.02` reads as 20000001), so a request that carries the returned pin is `pinned`. With a cap above the ceiling the bound is at the ceiling and holds only once the request carries `pin`, as for a chat request ([worst-case cost](#worst-case-cost-of-a-prepared-request)).
- **Refused.** No `ceiling_input` row is `RouteCeiling`, subject the model; a variable one is `ModelPrice`, subject `ceiling_input`. A ceiling below an input price the entry lists (`pricing::ceiling_below_listed`) bounds nothing, so a cap above it is `RouteCeiling`, subject the model, as for a chat request; a cap below it still bounds the call at the cap. A request fee above zero, listed (`request`) or as a route ceiling (`ceiling_request`), is `RouteCeiling`, subject `request`, since no amount of the cap is known to bind a fee there; declared zeros do not refuse.
- **Units of the cap.** The cap is read in the unit `OpenRouterMaxPrice` holds and `OpenRouterRouting::max_price` sends, USD per million tokens; the live check above used a cap below the price in both that unit and per token, so it does not tell them apart.

**Reasons.**

| `UnboundedBy` | Subject | When |
|---|---|---|
| `Billing` | `<endpoint>/<operation>` | the policy does not state whether the provider bills the operation |
| `Unmodeled` | `<endpoint>/<operation>` | a call that bills the requests it carries states none of them, or names the uploaded file they are in (an OpenAI batch submit) |
| `Unmodeled` | the endpoint, `dimensions`, a unit or a price key | the call names no operation; its dimensions are unsorted, repeat a key or name another operation; image tokens (`input_image`) without an `input` quantity, or more of them than its stated count; a quantity of a unit the bound does not price; a row that applies to the call, is not a declared zero, and is of an item kind none of the quantities count, such as output seconds of a speech model |
| `ModelPrice` | model | no entry, or an entry without prices |
| `ModelPrice` | unit | no rate for a quantity that can be above zero, a variable price on a row that applies, a row of the unit that names a dimension the call offers without a value, or, with the input length not stated, no row of the unit without a band; an item unit is named with the call's operation and each offered dimension whose key a row of the unit names, such as `item:image[operation=generate,quality=high]`; the other dimensions, which change no price, are not printed |
| `RouteCeiling` | model | a routing gateway: no route ceiling or pin covers the call's prices (any call but a capped embeddings call); a capped embeddings call whose entry lists no `ceiling_input`; or an entry with a route ceiling at an origin that is not a gateway |
| `RouteCeiling` | `request` | a capped embeddings call at a routing gateway whose entry lists a request fee above zero |
| `ModelPrice` | `ceiling_input` | a capped embeddings call at a routing gateway whose route ceiling is at a variable price |
| `TierPrice` | model | the entry prices no unit under the call's tier, or prices a unit at the standard rates without a row of it in the tier; or the facts and the input name different tiers |
| `InputBound` | `input` | no `at_most`, no measured count and no input limit, and an input rate above zero |
| `OutputCap` | `output` | no `at_most` and no output limit, and an output rate above zero |
| `Quantity` | unit | an item count the request does not state, and a rate above zero |
| `Invocations` | | `attempts` is zero |
| `Overflow` | | the bound, or the bound over the attempts, does not fit 64 bits; with a unit as subject, a count that does not |

### The bound of a prepared endpoint call

`sp::runtime::endpoint_worst_case_cost(prepared, catalogue, options)` (`<runtime/cost.h>`) is `pricing::endpoint_worst_case` over the facts of a prepared endpoint call. The client states them when it prepares the call (`PreparedRequest::endpoint_facts()`), from the typed request alone, and looks nothing up in a catalogue to do so. The function is stateless: nothing is fetched, reserved or recorded. Without `catalogue` it uses the descriptor policy's own. `runtime::worst_case_cost` answers with it for an operation that bills its model ([worst-case cost](#worst-case-cost-of-a-prepared-request)).

```cpp
#include <runtime/cost.h>

auto call = client.prepare(std::move(image_request), run);
sp::runtime::EndpointCostOptions options;
options.measured_input_tokens = counted_input_tokens;   // optional; must not understate the input
auto bound = sp::runtime::endpoint_worst_case_cost(call.prepared(), *catalogue, options);
if (bound.total) hold(bound.total->nano_usd);   // with bound.lines: each unit, the price key, the count and the rate
else for (const auto& why : bound.unbounded) log(sp::pricing::to_string(why.by), why.subject, why.detail);
```

**What it takes.** `EndpointCostOptions` holds:
- `measured_input_tokens`: the host's count of the call's input. It must not understate it, and it is capped at the model's input limit (times the inputs, where the limit counts per input).
- `audio_seconds`: a transcription's audio length in whole seconds, rounded up. It must not understate it.
- `measured_carried_input_tokens`: a batch submit's count of each request's input, by custom id. Each must not understate it, and each is capped at its model's input limit.

The prepared call supplies the rest:
- **Tier.** The facts' `service_tier`, which is empty: no endpoint request names a service tier (no request type has a tier member, and no endpoint fact of the built-in policy admits one as an option), so the call is priced at the standard rates.
- **Attempts.** The retry policy's `max_attempts`, or one when retry is off.
- **Charge on acceptance.** A billed operation of an endpoint fact with `charge_on_accept` is bounded at one attempt, since the runtime sends such a call again only when the provider did not accept it. Any other billed operation is bounded at every attempt the retry policy allows. Every billed endpoint call of the built-in policy is charged on acceptance.

**What each request states.** The quantities, each a unit with where its count comes from, and the dimensions: `operation=<operation>`, and each typed member of the request under its typed name when it is set:

| Endpoint (operation) | Quantities | Dimensions |
|---|---|---|
| images (`generate`; `edit` at OpenAI when the request has references) | `item:image`: `count`. `item:input_image`: the references. `input`: the input limit. `input_image`: the input limit, when there are references. `output`: the output limit | `background`, `output_compression`, `output_format`, `quality`, `size` |
| decisions (`decide`) | `input`: the input limit. `input_image`: the input limit, when the request sends an image: an asset, or a part of the input whose `type` is `image`, `input_image`, `image_url` or `video_url`, at any depth. `output`: the output limit | |
| embeddings (`embed`) | `input`: the input limit for each input. `input_image`: the same, when an input has media. At OpenRouter, the request's cap `provider.max_price.prompt` (`EndpointFacts::max_price`) | `dimensions`, `task` |
| rerank (`rank`) | `item:document`: the documents. `item:search_unit`: not stated, so the entry must list it: unlisted, the call has no total (`ModelPrice`); listed above zero, none either (`Quantity`), since nothing bounds the count; listed as `"0"`, where the provider does not bill search units, it has one. `input`: the input limit for each document | `top` |
| speech (`speak`) | `item:character`: the bytes of `input` in UTF-8. `input`: the input limit. `output`: the output limit | `format`, `speed` (its key alone), `voice` |
| transcription (`transcribe`, `translate`) | `item:second`: `audio_seconds`. `input`: the input limit. `output`: the output limit | `language` |
| videos (`submit`) | `item:second`: `duration`. `item:input_image`: the references. `input`: the input limit. `input_image`: the input limit, when there are references. `output`: the output limit | `aspect_ratio`, `audio` (`true` or `false`), `resolution`, `size` |

- **Limits.** The input limit is the model entry's (the smaller of `input_limit` and `context_window`), or the measured count capped at it. The output limit is the entry's `output_limit`, once per call. `input_image` counts the image tokens among the input tokens, so its rate is needed only when the request has images.
- **Characters.** The UTF-8 bytes of a text are at least as many as its characters by any count (code points, UTF-16 units, grapheme clusters), so they bound the count a provider bills.
- **Extensions.** Each member of the request's `extensions` is a dimension under its own name when its value is a string, a boolean (`true`, `false`) or an unsigned integer (in decimal), such as OpenRouter's image `aspect_ratio` and `resolution`, so a row qualified by it applies. `EndpointFacts::dimensions` therefore holds the request's own values, extension members included (a user or session id, for instance): journal and log it as the request itself. A reason prints only the dimensions a row of its unit names.
- **Unset and unstated values.** A member that is unset offers no dimension, so only a row without a qualifier prices the call. A member that is set but whose value is outside the qualifier grammar (`descriptor::valid_dimension_value`: an object, an array, null, a number with a fraction or a sign, text with a space, speech `speed`) is offered with its key and an empty value. No row matches it, and a row of the priced unit that names the key leaves the call without a bound (`ModelPrice`, subject the unit with the key alone). A key outside the grammar (`valid_dimension_key`) no row can name, and it is left out.
- **A key twice.** An extension named like a typed dimension (a video extension `audio`) offers the key twice, and the bound refuses the call (`Unmodeled`, subject `dimensions`) rather than choose one.
- **Operation.** Every request type states `operation=<operation>` among its dimensions, so `item:image[operation=edit]` prices only an edit, and `pricing::dearest_item_price` and `item_price` over `EndpointFacts::dimensions` give the rates the bound prices at.
- **No quantities.** Moderation, token counting, files, a job's poll and download, batches and generation statistics state none; a batch submit states the requests it carries instead ([the bound of a batch](#the-bound-and-the-estimate-of-a-batch)). A policy that bills moderation or token counting by its model gives such a call no bound (`Unmodeled`, subject `<endpoint>/<operation>`), never its request fee alone.

**When a request has no bound.** `unbounded` names each reason, with the subjects of [the endpoint bound](#the-bound-of-an-endpoint-call). The ones a request leads to:

| Request | Reason | Subject |
|---|---|---|
| images without `count`, at an image price above zero (the provider's default count is not known; a `"0"` price needs no count) | `Quantity` | `item:image` |
| images with references, and an entry without an `input_image` rate | `ModelPrice` | `input_image` |
| transcription without `audio_seconds`, at a price per second above zero | `Quantity` | `item:second`, naming `EndpointCostOptions::audio_seconds` |
| videos without `duration`, at a price per second above zero | `Quantity` | `item:second` |
| rerank whose entry prices `item:search_unit` above zero: nothing in a request bounds search units | `Quantity` | `item:search_unit` |
| a model whose entry has no `output_limit`, at an output rate above zero | `OutputCap` | `output` |
| a quantity whose unit the entry does not list; an item unit is named with the operation and the offered dimensions a row of the unit names | `ModelPrice` | the unit |
| a member set to a value the qualifier grammar cannot hold, and a row of the priced unit qualified by it | `ModelPrice` | the unit, with the member's key alone |
| a call at a routing gateway, other than an embeddings call with `provider.max_price.prompt` and no media inputs (rerank and videos are admitted only at OpenRouter in the built-in policy) | `RouteCeiling` | the model |
| a chat request, or a call that did not prepare | `Unmodeled` | `request` |

**Limits.** The bound reads the request as it is sent:
- A member that changes the charge and that the request types do not model is priced by a row qualified by it, and refused when a row is qualified by it and the call cannot state its value. Token rows take no qualifier, so a custom policy that admits on an endpoint an extension member choosing a service tier is bounded at the standard token rates.
- Speech `speed`, the number of questions of a decision, speech `instructions` and a transcription `prompt` are no quantity: only the token limits cover what they add (the input limit, and for speech the output limit).
- `audio_seconds` is an upper bound the host states. For a provider that rounds a length up to an increment, or bills a minimum, state the length it bills. A video's `duration` is priced as requested, so such rounding or minimum is not covered there.
- The image output tokens are bounded once per call by the entry's output limit, whatever the number of images.

**Embeddings at OpenRouter.** The built-in policy admits `max_price` with a `prompt` amount (a non-negative JSON number, USD per million tokens) in the `provider` option of OpenRouter's embeddings fact only; a text value, another amount, or a cap on another endpoint is refused when the call is prepared (`InvalidRequest`), as any option outside the fact's schema is. The prepared facts hold the cap in nano-USD, rounded up from the exact value of the JSON number the request sends, so that the bound is not below the amount the gateway reads (`0.12` is 120000000, while `0.1`, whose binary value is just above it, is 100000001); an amount above `max_price_limit_nano_usd` is no cap.

```cpp
embeddings::Request request{"openai/text-embedding-3-small", {{"first"}, {"second"}}};
request.extensions = cap;   // a json::Document holding {"provider":{"max_price":{"prompt":0.02}}}: USD per million tokens
auto bound = sp::runtime::endpoint_worst_case_cost(router.prepare(request, run).prepared(), *refreshed);
if (bound.total && bound.pinned) hold(bound.total->nano_usd);   // the cap is at most the route ceiling
else if (bound.total) resend_with(*bound.pin);   // the bound is at the ceiling: send its pin as the cap
```

**Capability.** `sp::capability::EndpointCostBounds` (bit 20) in the runtime's interface contract says that the loaded library bounds endpoint calls this way; a library without it answers `Unmodeled` for every billed endpoint call. A host that admits endpoint calls by their bound requires it with `require_interface_contract(EXPECTED_INTERFACE_REVISION, capability::EndpointCostBounds)`. It is not part of `RequiredProvider`. `EndpointFacts::service_tier` and `max_price`, and `EndpointBound::route_ceiling`, `pinned` and `pin`, are advertised as `sp::capability::EndpointTierAndPin` (bit 24), which `RequiredProvider` includes.

### The estimate of an endpoint call

`sp::pricing::endpoint_estimate(facts, counted, catalogue[, tier])` (`<core/endpoint_pricing.h>`) is what a finished non-chat endpoint call cost by the catalogue: the call's facts, as it was prepared (`PreparedRequest::endpoint_facts()`, which a host journals with the call, so that it can price a job that ends after a restart), and what its result counted. `sp::runtime::endpoint_estimate(facts, result, catalogue)` (`<runtime/cost.h>`) fills `EndpointCounted` from each typed result, in the facts' tier (the standard rates, since no endpoint request names one). Where the provider reports the cost (`Usage::provider_cost`, at OpenRouter), prefer that figure; the estimate is a cross-check there, and the cost where the provider reports none.

```cpp
#include <runtime/cost.h>

auto call = client.prepare(std::move(image_request), run);
const sp::EndpointFacts facts = call.prepared().endpoint_facts();   // journal it with the call
auto bound = sp::runtime::endpoint_worst_case_cost(call.prepared(), *catalogue);
// ... the call returns an images::Result `result`
auto cost = sp::runtime::endpoint_estimate(facts, result, *catalogue);
if (cost.total) settle(cost.total->nano_usd, cost.lower_bound);
else for (const auto& name : cost.unpriced) log(name);
for (const auto& unit : sp::pricing::beyond_bound(bound, cost)) log("beyond the request:", unit);
```

**What each result counts.**

| Result | Tokens | Items | Assumed | `lower_bound` |
|---|---|---|---|---|
| `images::Result` | its usage; the image tokens of the input (`input_tokens_details.image_tokens`) at `input_image` | `item:image`: the images returned. `item:input_image`: the request's references | | fewer images than `count` |
| `decisions::Result` | its usage | | | |
| `embeddings::Result` | its usage (an embedding counts no output) | | | |
| `rerank::Result` | none (it reports `total_tokens` only), so the input rate must be a declared zero | `item:search_unit`: `usage.extra["search_units"]`. `item:document`: the request's documents | | |
| `speech::Result` | none, so the token rates must be declared zeros: a token-priced speech model has no estimate (OpenRouter's `generations::Get` by `speech::Result::id` gives the reported cost) | `item:character`: the request's UTF-8 bytes | | |
| `transcription::Result` | its usage | `item:second`: `usage.extra["seconds"]` | | |
| `jobs::State` (a video's final poll, with the submit's facts) | none | `item:second`: the request's `duration`. `item:input_image`: the references | `item:second at the request's bound` | |

A state other than `Completed` has no total (`job`): whether a failed or cancelled job bills is not stated. Any usage that is `Partial` or `Inconsistent` also sets `lower_bound`.

**How it prices.** By the operation's billing:
- **`None`.** Exactly zero. Nothing of the result is read: a poll's or a generation read's usage is another call's.
- **`Unstated`.** No total (`billing`). **`Carried`.** No total (`carried`): a batch is estimated from its result lines by [`batch_estimate`](#the-bound-and-the-estimate-of-a-batch).
- **`Model`.** The served model's entry when the response names another model priced in the tier, else the requested model's (`requested_entry`); `model` or `tier` when neither has one. The tier is the facts' `service_tier`, else the one passed; both named and different, or an entry that prices a unit at the standard rates without a row of it in the tier, is `tier`, as the bound refuses it. The dimensions and the operation as [the bound](#the-bound-of-an-endpoint-call) reads them (`operation` or `dimensions` when it would refuse them). At a routing gateway, whose bound is at the route ceiling, the entry's listed rates price the call (`listed rates`); for an embeddings call the bound prices at the request's cap, an input rate above the cap is priced at the cap, which the router does not exceed (`input at the pin`), so the estimate stays within the bound while the listed rates are at most the route ceiling.

**Tokens.** When the usage reports a token counter (input, uncached input, cache reads or writes, output, reasoning), the tokens are priced exactly as [`estimate`](#pricing-by-the-catalogue) prices a usage: the band of the usage's input tokens, the cache, reasoning and modality rules, its `assumptions` and its `unpriced` names. The input's image tokens are carved out of the uncached input and billed at `input_image`; more of them than the uncached input, or none of that rate, is `input_image`. A side the operation counts (an `input` or `output` quantity that can be above zero) whose counter the usage lacks is unpriced (`input`, `output`). When the usage reports no counter, each side the operation counts needs all of its rates, in every band, to be declared zeros, with an `input` (or `output`) row without a band, since the call may be above no band, and the image tokens a declared zero `input_image`; otherwise the side is unpriced.

**Items.** Each `item:<kind>` quantity is priced at [`item_price`](#pricing-by-the-catalogue), the most specific row that applies, at the count the result gives. Without one, a count the request fixes (`EndpointQuantity::exact`: references, documents, bytes to speak) is taken as it is; else the most the request asks for, with the assumption `<unit> at the request's bound`; else the unit is unpriced. A count of zero needs no rate, a declared zero needs no count, and a rate above zero needs one. A row that applies at a variable price, a row of a kind the operation cannot count, a row naming a member the call offers without a value, and a quantity of another unit leave no total, as the bound refuses them. Only an input counter (input, uncached input, cache reads or writes) states the input length; without one no band can be chosen, so a banded row of an item unit, of the request fee or, when the usage reports output counters alone, of the output tokens leaves the call unpriced (`input`). A length rebuilt from the uncached input and the cache counters past 64 bits is above every band.

**Total.** The request fee is charged once. Every part, tokens and items, is summed exactly and rounded up once to whole nano-USD (`Evidence::Derived`, `CostRounding::CeilingCatalogueProduct`): two roundings could put the estimate one nano-USD above the bound at the same quantities. Any unpriced unit leaves no total and no lines, never a partial total; `overflow` when the total does not fit 64 bits. `lines` are the token lines (`input` and `output`, one per rate, with the price key), the `request` fee and each item unit.

**Against the bound.** For the same facts, catalogue and tier, a result whose every counted quantity is at most the bound's quantity of its unit, priced by the entry the bound used (the requested model's), is estimated at most at the bound: its rates are the bound's or cheaper (the most specific row against the dearest, the band of its input against every band the request may reach), its quantities are no larger, and each total is rounded once. The estimate is never limited to the bound. `beyond_bound(bound, estimate)` names first `entry` when the estimate is priced by another entry than the bound's (a served model with its own entry, whose rates may exceed the bound at every quantity within the request), then each unit whose estimated quantity is above the bound's, and `total` when the estimate's total is above the bound's; it is empty when either has no total. A unit that every line of both prices at zero is not named, since no count of it changes the cost.

| Result beyond its request | Estimate | `beyond_bound` |
|---|---|---|
| more images than `count` | priced as returned | `item:image` |
| fewer images than `count` | priced as returned, `lower_bound` set: the provider may bill images it did not return | |
| a reported length above `audio_seconds` | priced at the reported seconds | `item:second` |
| a served model with its own entry | priced by the served model's entry | `entry` (and `total` when above the bound) |
| more input tokens than the measured count the bound took | priced as reported | `input` |
| a provider that rounds to a coarser increment or bills a minimum | neither the bound nor the estimate states it: compare with the reported cost | |

**Limits.** The images adapter reads the image tokens of the input from the direct provider's usage member only (`input_tokens_details.image_tokens`, OpenAI's). At a routing gateway those tokens are priced as input tokens, at the entry's listed rates, and the provider-reported cost (`Usage::provider_cost`) is the figure to prefer there.

### The bound and the estimate of a batch

A batch submit bills the chat requests it carries, each by its own model's catalogue entry under the policy's `carried_tier` (`batch` in the built-in policy, `DescriptorPolicy::carried_tier`). The catalogue states batch rates as rows of that tier (`input/batch`, `output/batch`, `cache_read/batch`, `request/batch`, ...). OpenRouter lists them: its `vendor/model:batch` entry, which the policy's `tier_variants` name, is written onto `vendor/model` under the tier by a refresh (`prompt/batch`, its bands, and the variant's route ceiling as `ceiling_input/batch` and `ceiling_output/batch` when `ceiling_models` names `vendor/model:batch`); the other listings give none, so they come from a host layer. An entry without a row in the tier has no bound (`TierPrice`): the standard rates are never taken as a bound on a batch's, since the copy does not state that a batch bills at most them.

```cpp
#include <runtime/cost.h>

auto submit = client.prepare(sp::batches::Submit{items}, run);    // Anthropic or Google: the items inline
sp::runtime::EndpointCostOptions options;
options.measured_carried_input_tokens = {{"a-1", 300}};           // optional, by custom id; must not understate
auto bound = sp::runtime::endpoint_worst_case_cost(submit.prepared(), *catalogue, options);
// OpenAI: the items the host wrote the uploaded file from, and the files::File the upload returned
auto file_bound = sp::runtime::batch_worst_case_cost(openai_submit.prepared(), chat_descriptor, items, uploaded_file, *catalogue);
// ... the batch ends; its lines decoded with batches::decode
auto cost = sp::runtime::batch_estimate(submit.prepared().endpoint_facts(), descriptor, lines, *catalogue);
```

**What a submit states.** When the client prepares an inline submit, `EndpointFacts::carried` holds each item in order: its custom id, the model it names, the output cap and the model invocations its family encoder read from it (the caps the request would have on its own), and its `RequestFacts`, whose `service_tier` is the catalogue tier the item names (`DescriptorPolicy::billing_tier`: empty for a standard tier). The items are encoded once, for the call itself. An OpenAI submit names the uploaded file instead, in `EndpointFacts::input_file`, and carries nothing.

**The bound.** Each carried request is bounded as [`worst_case`](#worst-case-cost-of-a-prepared-request) bounds a chat request, at the facts' family and origin, under `carried_tier`, at its measured input when `measured_carried_input_tokens` names its custom id (else its model's input limit), for one attempt. The bounds are summed exactly, then multiplied by the submit's own attempts: one, since a submit is charged on acceptance. Each request's reasons keep their kind, with the subject prefixed by its custom id (`TierPrice [a-1:vendor/model]`, `OutputCap [a-2:]`). A request whose entry prices under `carried_tier` but also lists, at the standard rates only, a unit the chat bound reads (`input`, the cache units, `input_audio`, `input_image` when the request carries an image, the output units, `request`, a `tool:` fee) has no bound (`TierPrice`, "the entry prices `<unit>` at the standard rates but not under service tier '`batch`'"): its tokens of that unit are not priced at the tier's other rates, since nothing states what the tier bills for them. `EndpointBound::lines` holds one line per request: unit `<custom_id>:nano_usd`, the entry that priced it, the request's bound in nano-USD as the quantity and a rate of one nano-USD per unit (`1000000` per million), so the lines sum to the total of one attempt. `entry` is the one entry every request was priced by, empty when they were priced by several.

**At OpenRouter.** The gateway may run a batch on any endpoint that serves the model's batch variant, and can move it to another for capacity or for what it carries, billing that endpoint's price. Each carried request is therefore bounded as a routed chat request is, at its entry's route ceiling under the carried tier (`ceiling_input/batch`, `ceiling_output/batch`, the dearest batch endpoint at the last refresh), never at the listed batch rate; an entry without that ceiling has no bound (`RouteCeiling [<custom_id>:<model>]`), and one without batch rows none either (`TierPrice`), since a fixed share of the standard price is never taken. A ceiling below a price the entry lists in the tier is stale and bounds nothing (`RouteCeiling`, "refresh the catalogue"). The bound sets `route_ceiling`; the batch path takes no `provider.max_price`, so it states no `pin` (`pinned` false) and holds while the batch runs on an endpoint the ceiling was read from. A route ceiling is not a billed unit: an entry with `ceiling_input` at the standard rates and none under the tier still has an estimate at the tier's listed rows. The estimate prices each line at the listed batch rates (assumption "listed rates"), so it is at most the bound; `Batch::usage.provider_cost` is the amount OpenRouter charged for the whole batch, the figure to compare with both.

**An OpenAI batch.** `batch_worst_case_cost(submit, family, items, input_file, catalogue[, options])` bounds it from `items`, written with `batches::jsonl(family, items)` and uploaded as `input_file`, only when they are that file: `input_file.id` is the file the submit names and `input_file.origin` the submit's origin, and `input_file.uploaded_sha256`, the digest of the bytes the upload sent, is the SHA-256 of `jsonl(family, items)`. Upload the file with one `files::Upload`, from memory or from a file slice: a `files::File` from a get, a listing or a chunked upload carries no upload digest and bounds nothing. The requests are priced by `family`'s family (Chat or Responses) at the submit's origin. `endpoint_worst_case_cost` and `worst_case_cost` give such a submit no total.

| Request | Reason | Subject |
|---|---|---|
| an item's model without a row in the carried tier | `TierPrice` | `<custom_id>:<model>` |
| an item that names a service tier that is not standard (Chat `flex`) | `TierPrice`, "a batch item names its own service tier" | `<custom_id>:<model>` |
| an item's entry with rows in the carried tier that lists a unit at the standard rates only (`cache_write` without `cache_write/batch`) | `TierPrice` | `<custom_id>:<model>` |
| any reason of an item's own bound (no output cap, no price, an uncapped tool) | the item's | `<custom_id>:<subject>` |
| a custom id named by two requests, or measured twice | `Unmodeled` | `<custom_id>:` |
| a policy fact without `carried_tier` | `TierPrice` | `batches/submit` |
| at a routing gateway, an item's entry without a route ceiling under the carried tier | `RouteCeiling` | `<custom_id>:<model>` |
| an OpenAI submit, to `endpoint_worst_case_cost` | `Unmodeled`, "the batch's requests are in an uploaded file" | `batches/submit` |
| to `batch_worst_case_cost`: items that are not the uploaded file (another file id or origin, other bytes, another order, no upload digest, items that do not encode), a family descriptor at another origin, a call that reads no uploaded file | `Unmodeled` | `<endpoint>/<operation>` |
| a sum past 64 bits | `Overflow` | |

A batch's get, cancel, deletion and results bill nothing, so their bound is exactly zero.

**The estimate.** `batch_estimate(submit_facts, family, lines, catalogue)` prices the result lines (`batches::decode` through `family`, the descriptor whose family encoded the requests) with the submit's facts, journaled with it. Each line is priced as [`estimate`](#pricing-by-the-catalogue) prices a chat call's usage, by the line's served model, else the requested one, at `family`'s family and the submit's origin, under `carried_tier` together with the tier its request's priced extensions name (`pricing::billed_tier` over the carried request's facts, or over the item's with the items overload), and rounded on its own as each request's bound is; the lines are summed exactly. The lines are `<custom_id>:nano_usd`, as the bound's, so `beyond_bound(bound, estimate)` names a request whose line is above its own bound.
- **Failed lines.** A request the provider failed, cancelled or let expire adds what its line reports (nothing, without usage) and sets `lower_bound`: whether the provider bills it is not stated.
- **Missing lines.** A request the submit carried (or, with the items overload, an item) that no line answers sets `lower_bound` and is named among the assumptions as `<custom_id>:no_line`.
- **Unpriced.** Any unpriced name leaves no total and no lines: a line's own reasons prefixed by its custom id (`a-1:tier`, `a-2:model`), `<custom_id>:tier` for a line priced by an entry that lists a unit at the standard rates only (as the bound refuses it) or for a request whose extension names a tier beside the carried one (`speed: "fast"`), `<custom_id>:extension:<key>` for a request whose extension's value no catalogue row prices (`inference_geo: "us"`), `<custom_id>:duplicate` also for two carried requests or items of one custom id, `extensions` for a submit that carries no request (an OpenAI file batch, priced without its items) at an origin where the family's policy prices an extension value, `<custom_id>:custom_id` for a line of a request an inline submit did not carry (or, with the overload `batch_estimate(submit_facts, family, items, lines, catalogue)`, of no item: the OpenAI file's items; no items is `items`), `<custom_id>:duplicate` for a second line of one custom id, `tier` (no `carried_tier`), `origin` (`family` at another origin), `family` (inline requests of another family), `billing` (a submit whose billing is not `Carried`; `None` is zero) and `overflow`.
- **Against the bound.** For lines within their requests' caps (input at most the measured count or the input limit, output at most the cap), priced by the entries the bound used, the estimate is at most the bound: each line's rates are its bound's or cheaper and each is rounded once. An OpenAI submit's lines priced without the items (`batch_estimate(submit_facts, family, lines, catalogue)`) do not state whether a request carried an image: a line whose usage may hold image tokens that its entry prices above their own rate, or at a variable `input_image`, has no estimate (`<custom_id>:input_image`), since priced at `input_image` it could be above a text-only item's bound and at `input` below an image's bill. The items overload reads each item's facts.

### Served model identity and routing gateways

A response may report another model name than the one requested. Providers serve aliases as dated snapshots, Google answers `lyria-3-pro-preview` as `lyria-3.5` and auto-routes `gemini-3.5-flash` to `gemini-3.6-flash`, and a gateway answers with the model it routed to. No name fails a completed response, because the provider generated and billed the answer. `Completion::model` (and `PartialCompletion::model`) records the requested name, the reported one and how they relate:

| `ServedRelation` | Reported name | Native state |
|---|---|---|
| `NotReported` | none | sealed |
| `Exact` | the requested name | sealed |
| `Snapshot` | the requested name, `-` and a suffix of digits and dashes (`claude-haiku-4-5-20251001`, `gpt-4.1-nano-2025-04-14`, `gemini-2.5-flash-001`) | sealed |
| `Listed` | a name the policy's model catalogue relates to the request: the requested entry's `aliases`, `served_as` or `alias_of`, or an entry that lists the request among its own names | sealed |
| `Routed` | another name at a declared routing gateway | sealed |
| `Unexplained` | any other name | delivered without a native seal |

Native history stays bound to the requested model. An unexplained name keeps the answer and withholds replay authority: the message has no native seal, so a continuation that has to replay its thinking or encrypted state is `ReplayIneligible`. To make a known pair replayable, list it in the catalogue (`served_as`); the embedded catalogue does this for the Google pairs above.

The reported name must stay the same for the whole response. A change is `ProtocolCorrupt` (for example `gemini.model.identity_changed` or `interactions.model.changed`). Chat records the name but never binds replay to it, because compatible servers report names of their own.

**The upstream that served the call.** A gateway also says which upstream served a call. At a declared gateway, `Completion::model.served_by` (and `PartialCompletion::model.served_by`) is the name the gateway reports in the top-level `provider` member of a Chat body and of every Chat chunk, and in a Messages body and in the `message` of `message_start`, for example `Amazon Bedrock`. A host that was charged more for a call than it held can read the name to see where the call ran, and put it in `OpenRouterRouting::ignore` (or `only`) for later requests. The name is the one the gateway reports: on 2026-10-21 OpenRouter took a reported name unchanged in `provider.ignore` and routed the next call to another upstream. Responses has no such member: its bodies and streams carry none, and `served_by` stays empty for it. Details:

- **Absent is not an error.** `served_by` is empty when the response names no upstream (the member is missing or `null`), when the name is unusable, and at any origin that is not a declared gateway, where the member is left unread and stays an unknown property.
- **Bounded.** A usable name is a nonempty string of at most 256 bytes without control characters. Anything else is not recorded and is counted as an unusable property in the codec's diagnostics, and the answer is still delivered: a name never discards a billed response.
- **The first name decides.** The first object that names an upstream sets it, and an object that leaves the member out does not unset it. A later object that names another upstream, compared byte for byte, is `ProtocolCorrupt` (`chat.identity.changed` for Chat, `messages.identity.changed` for Messages, the codes of a changed id or model), and the failure's partial result keeps the first name.
- **Metadata only.** The name is not part of the request, the configuration binding, the native seal or the replay identity. An answer decoded with it and without it is sealed the same, and a follow-up request that replays either one is byte for byte the same.
- **Library handshake.** `ServedModel` grew, so `sp::capability::ServedByUpstream` is part of `RequiredProvider`; a consumer that calls `require_interface_contract` with it refuses a library built before the field.

A gateway is declared by listing its origin in `openrouter_origins` of the family's entry (`openai.responses`, `anthropic.messages` or `openai.chat`) in the descriptor policy, and building the descriptor against that policy. The listed string is compared byte for byte with the descriptor's `base_url` as stored, which is its origin's serialization: scheme and lower-case host, plus the port if it is not the scheme's default, with no path and no trailing slash. A descriptor written with `https://GW.example.com` or `https://gw.example.com:443` is at the gateway `https://gw.example.com`; a policy that lists `https://GW.example.com` is a `ConfigError` at `/openrouter_origins` (expected `origin in its canonical spelling: lower-case host, no default port`), as is such an origin in any other policy fact, in a catalogue entry's `origins` and in a listing source's `origin`. A second origin needs its own entry. HTTP is admitted for loopback hosts only.

```cpp
#include <descriptor/descriptor.h>
#include <descriptor/policy.h>

// bundle is sp::descriptor::builtin_policy_bundle_json() with "https://llm.example.com" added to the
// "openrouter_origins" array of the "openai.responses" entry of descriptor_policy.families.
auto policy = sp::descriptor::load_policy_bundle(bundle, expected_content_digest_hex);
if (auto* error = std::get_if<sp::descriptor::ConfigError>(&policy)) { /* error->pointer names the entry */ }
// descriptor_json has "base_url": "https://llm.example.com" and the Responses paths of the gateway.
auto loaded = sp::descriptor::load(descriptor_json, std::get<sp::descriptor::PolicySnapshot>(policy));
```

A preset takes the same snapshot in `PresetOptions::policy`, together with the replaced `base_url`.

The declaration is not a model-only switch. It makes the origin an OpenRouter-profile origin for that family, so besides classifying another name as `Routed` it admits the `provider` routing object (`OpenRouterRouting`), Chat's gateway controls (`reasoning`, `include_reasoning`, `usage_include`, `models`, `plugins`), Responses `plugins`, OpenRouter server tools and image output, the policy's declared-origin media admission (`openrouter_media`) in place of `media`, assistant content arrays, `reasoning_details` and file annotations in Chat responses, one `[DONE]` after a Messages `message_stop`, an absent Chat cache-write counter as unknown instead of zero, `usage.cost` read as USD (`CostSource::OpenRouterUsd`), and `provider` read as the serving upstream (`ServedModel::served_by`) in Chat and Messages responses. Declare only an origin that behaves like OpenRouter in those respects; otherwise the SDK sends controls the service ignores or reads its cost in the wrong unit.

What the declaration keeps: the served identity must still stay the same for the whole response, the reported model is in `Completion::model` (as `Routed`) and the raw wire envelope, and native history stays bound to the requested model. What it does not cost: the origin list is admission data, so it changes `DescriptorPolicy::content_digest_hex()` and leaves the replay identity as it was, and history sealed under the embedded policy stays replayable. Use the same snapshot for every client of the deployment, and pin it with `expected_content_digest_hex`.

When a non-OpenRouter proxy or multi-provider gateway substitutes concrete served model names without OpenRouter's wire extensions, `[DONE]` framing quirks, `usage.cost` USD semantics, or route-ceiling pricing rules, list its origin in the family's `routed_origins` array instead of `openrouter_origins`. Origins in `routed_origins` enable `descriptor::routed_gateway(descriptor)` and `DescriptorPolicy::routed_origin(family, origin)` (`ServedRelation::Routed`) while leaving `descriptor::openrouter_gateway(descriptor)` false. Like `openrouter_origins`, each `routed_origins` entry must be canonical without a path (`ConfigError` at `/routed_origins`), changes `content_digest_hex()`, and leaves `identity_hex()` unchanged.

## Request families and controls

`sp::runtime::Request` is a variant of the five structs below. A request must match the client's descriptor family; a mismatch fails before network dispatch. Assign declared fields rather than using a generic `extra_fields` map. A member the SDK has no field for goes in `extensions`, and only when the policy admits it (see [policy-admitted extensions](#policy-admitted-extensions)).

| Request type / header | Family-specific fields besides model, messages and tools |
|---|---|
| `sp::chat::Request`, `<codecs/chat.h>` | `temperature`, `top_p`, `max_output_tokens`, scalar `reasoning_effort`, `service_tier`, `provider`, `response_format`, `modalities`, `audio`, OpenRouter `image_config`, `reasoning`, `include_reasoning`, `usage_include`, alternative `models`, `plugins`, `tool_choice`; choose either simple `messages` or ordered `canonical_messages`, never both. |
| `sp::messages::Request`, `<codecs/messages_request.h>` | `system` or `system_blocks`, `account_scope`, **`max_tokens`**, `thinking_budget`, `thinking_mode`, `output_effort`, `cache_control`, `tool_choice`, `temperature`, `top_p`, `provider`, `container`. |
| `sp::responses::Request`, `<codecs/responses_request.h>` | `instructions`, `account_scope`, `max_output_tokens`, `reasoning` (`effort`, `summary`), `required_tool`, `service_tier`, `temperature`, `top_p`, `store`, `response_format`, `provider`, `hosted_tools`, `max_tool_calls`, `previous_response_id`, `previous_response_history`, `parallel_tool_calls`, `verbosity`, `truncation`, `include`, `modalities`, `image_config`, `mcp_approvals`, `plugins`, `tool_choice`. |
| `sp::gemini::Request`, `<codecs/gemini_request.h>` | `system`, `account_scope`, `max_output_tokens`, `thinking_budget`, typed `thinking_level`, `include_thoughts`, `temperature`, `safety_settings`, `tool_choice`, `required_tool`, `history_mode`, `response_modalities`, `speech_config`, `image_config`, `audio_transcription_config`, `audio_format`, `builtin_tools`, `mcp_servers`, `server_tool_invocations`, `retrieval_config`. |
| `sp::interactions::Request`, `<codecs/interactions_request.h>` | `system`, `account_scope`, `max_output_tokens`, `thinking_level`, `thinking_summaries`, `service_tier`, `required_tool`, typed `response_format`, `speech_config`, `transcription_config`, `builtin_tools`, `previous_interaction_id`, `store`, `video_task`, `background`, `agent`, `lifecycle`, `interaction_id`, `tool_choice`. |

**Values the providers extend.** The SDK checks the shape of values a provider names and keeps adding, not a list of them. The service decides which values a model accepts:
- **Ratios and sizes.** An aspect ratio is `W:H`. An image size or video resolution is a short token (`2K`, `1080p`).
- **Languages and MIME types.** A language code is a language tag. A MIME type is a MIME type of the expected kind, so an audio output format must be audio.
- **Encodings and names.** Chat audio formats are lower-case tokens. Responses image options and `include_names` are lower-case tokens.
- **Schema keywords.** In a response schema, keywords the SDK knows keep their shape checks, and the others (a newer JSON Schema keyword, a provider extension) are sent as given.
- **Lists in the policy.** Reasoning efforts, server tool types and media admission stay in the policy data. A new value there needs a data update, not a release.
- **Enumerations.** Enumerations such as `messages::OutputEffort` or `gemini::ThinkingLevel` gain values only in an SDK release, added at the end.

This lists the C++ surface, not every field's availability on every model. Admitted enum/range/model facts and compiled family constraints still apply. Generate supports temperature; Interactions does not expose temperature/top-p. OpenRouter controls are admitted only at declared origins for the corresponding family, not arbitrary compatible URLs. Explicit model-prohibited temperature rejects before I/O. Messages enabled thinking has a separately documented omission rule, described below.

All generic-family messages use ordered `sp::Message::parts`:

```cpp
#include <runtime/client.h>

sp::Message user;
user.role = sp::Role::User;
user.parts.emplace_back(sp::Text{"Explain why missing usage differs from zero."});

sp::messages::Request request;
request.model = "your-selected-model";
request.system = "Answer in one sentence.";
request.messages.push_back(user);
request.max_tokens = 128;  // This family uses max_tokens in C++.
```

`sp::chat::InputMessage` is the shorter text/tool/media path. Its `media` vector is emitted in vector order before nonempty text. Use `canonical_messages` for caller-controlled Text/Media part order or retained native history.

A `Role::Tool` message may carry the results of several parallel tool calls in every family, and holds nothing else. Chat Completions takes one wire message per result, so the Chat encoder writes one `tool` message for each `ToolResult`, in the order given; one message of two results and two messages of one result each encode to the same bytes. Each result must still resolve exactly one pending call of the preceding assistant message. A Tool message that is empty or mixes in other parts is refused before dispatch as `InvalidRequest`, naming this rule.

Messages has no tool role on the wire. It now accepts a `Role::Tool` message of `ToolResult` parts only (previously `Unsupported`) and writes it as the `user` message that carries `tool_result` blocks, the same bytes as a `Role::User` message with those parts. The role still joins the message's content digest, so a later turn that continues sealed native history must resend each result message with the role it had when the history was sealed; rewriting it from `Tool` to `User` makes the history `ReplayIneligible`. The other families already accepted both roles.

Short constructors cover the common messages and add no behavior of their own. `Message::user_text`, `system_text`, `developer_text` and `assistant_text` build one `Text` part with an optional id. `Message::tool_result(tool_use_id, content, is_error = false)` builds a `Role::Tool` message with one legacy-text `ToolResult`; `content` is passed through unchanged. Generate needs that text to be one JSON object (a plain `"5"` is refused as `InvalidRequest`), the other families take any text, and `is_error` follows each family's wire: Messages and Interactions send the flag, Generate wraps the object as `error`, Responses refuses `true` as `Unsupported`, and Chat Completions has no field for it. Set `ToolResult::content_parts` yourself for typed text or media results.

Each family's request type has `Request::simple(model, prompt, max_tokens = {}, system = {})` and an overload taking a `std::vector<sp::Message>` history in place of the prompt. They set the model, the output cap and the family's own system member (a leading System message for Chat, `system` for Messages and Generate, `instructions` for Responses, `system_instruction` for Interactions) and leave every other control unset, so the family and model defaults apply as before. Chat's history overload fills `canonical_messages`, so sealed native history continues to work; that path writes message content as typed parts (`[{"type":"text",...}]`) where the prompt overload writes plain strings, which the hosted API treats alike, so keep the prompt overload for a compatible server that accepts only string content. In the other families both overloads write the same bytes. Assign further typed fields (`tools`, `reasoning`, ...) on the returned request.

Structured output uses `sp::ResponseFormat`, not a descriptor program. Tool schemas are owned immutable `sp::json::Document` values. This fragment creates a Responses request with a JSON-object response format:

```cpp
sp::responses::Request request;
request.model = "your-selected-model";
request.messages.push_back(user);  // user is the Message above.
request.max_output_tokens = 256;
request.store = false;
request.response_format = sp::ResponseFormat{};  // Kind::JsonObject
```

For `Kind::JsonSchema`, provide `name`, `schema` and optional `strict`; the encoder validates the supported schema keyword types and bounds. It does not validate a model's returned text against that schema. Refusal remains a `Refusal` part, not repaired JSON. Responses hosted tool variants cover all active OpenAI tools (`WebSearchTool`, `ImageGenerationTool`, `FileSearchTool`, `ToolSearchTool`, `ShellTool`, `CodeInterpreterTool`, `McpTool`, `ComputerTool`, `ComputerUsePreviewTool`, `ClockTool`, `VideoReadTool`, `CustomTool`, `ApplyPatchTool`, `NamespaceTool`, `ProgrammaticToolCallingTool`), plus `OpenRouterServerTool` and `GenericHostedTool` (see [Responses hosted tools](#responses-hosted-tools)). Retired `local_shell` and legacy `web_search_preview` are intentionally excluded. Tool admission and bounded invocation facts are family-specific; hosted tools do not become host-executable `ToolCall`s merely because they have a name.

A Responses function tool (`sp::responses::ToolDefinition`) has an optional `strict`. When it is unset, the policy's `strict_tools` default applies only to a strict-compatible `parameters` schema: the root is an object schema, and every object schema reached through `properties`, `items`, `prefixItems`, `anyOf`, `$defs` or `definitions` sets `"additionalProperties": false` and lists each of its properties in `required`. Any other schema is sent with `"strict": false`. An explicit `false` is sent as given. An explicit `true` on an incompatible schema returns `InvalidRequest` before dispatch, naming the tool and the first failing JSON pointer. The check is structural: it does not decide which other keywords strict mode supports, so the service still judges those.

## External runtimes and dotenv

SchemaProvider does not require NeoGraph. The [worked examples](../examples/README.md) build a standalone C++ tool loop using `cppdotenv::dotenv_values` and an example C ABI shared library loaded through Python `ctypes` by a LangGraph node. Both use the installed `SchemaProvider::transport` target and retain assistant history as typed SDK messages. The example is Chat text/client-tool-only; it is not a product Python binding or a typed-media FFI. The README records GIL, lifetime, async and credential-address-space limits and the pending Windows/macOS execution gates.

## Media inputs and generated outputs

`<core/media.h>` defines `MediaKind::{Image,Audio,Video,Document}` and `MediaSource::{Inline,Url,File}`. Inline input owns canonical padded base64 through `shared_ptr<const string>`; URL input carries an HTTPS location, and File carries a provider-held ID or Files-API URI. A chat request never makes the SDK read, upload or download a file or URL, and the SDK does not decode pixels or samples: the application supplies those bytes or references. The [file endpoints](#non-chat-endpoints) are the exception, and only when the host calls them: an upload reads the local file slice it is given, and a download writes the path it is given. `name` supplies a title/filename where representable; `detail` applies where the image wire supports it.

| Family | Input wire | Generated output |
|---|---|---|
| Chat | `image_url`, WAV/MP3 `input_audio`, PDF `file`; declared OpenRouter origins add documented audio/video/PDF forms and plain-text `file` data (verified live). | `audio` identity/transcript with request-derived format; OpenRouter `images[]`. |
| Responses | `input_image` and documented `input_file` document formats; declared OpenRouter origins add audio/video forms and plain-text/CSV `input_file` data (verified live). | Completed `image_generation_call`; other hosted tool metadata remains typed/opaque. |
| Messages | `image` and PDF/text `document`, using supported base64/URL/provider-file sources. Inline text documents decode to UTF-8. | No direct image/audio/video generation schema; hosted-tool file references remain in `ServerToolResult`. |
| Generate | `inlineData`/`fileData` image (HEIC/HEIF/AVIF included), audio, video and documented documents. | Typed `inlineData`/`fileData` preserves reported MIME parameters, spelled as reported (streamed TTS says `audio/l16; rate=24000; channels=1`); a part whose only data is `audioTranscription` (a transcription model's answer) is `Text`; consecutive inline audio frames of one concatenable MIME (raw PCM `audio/l16` or `audio/pcm`, G.711 `audio/mulaw`, `audio/alaw` or `audio/basic`, MP3) are one `Media` part, streamed as `PartDelta`s; a streamed `AUDIO_WAV` answer is one `audio/wav` part (the header and the first samples) and then one raw `audio/l16` part, as the service sends it; an empty text part without a signature is not a typed part; thought images remain opaque native parts. |
| Interactions | Image/audio/video/document `data` or `uri`; HEIC/HEIF included. Its enum `mime_type` receives the lowercase essence, not arbitrary MIME parameters. | Typed model-output media; thought-summary images stay in native JSON, not final images. |

Gemini endpoints reject `image/tiff` ("Unsupported MIME type"), so it is not admitted. Exact MIME/source lists are in [descriptor-policy.json](../config/descriptor-policy.json), not a promise that every model supports every type. MIME matching compares ASCII-case-insensitive essences. A request may spell a MIME type with whitespace around its parameters (`audio/l16; rate=24000`, as a service reports it); inline media sent as a `data:` URL is written without that whitespace (`data:audio/l16;rate=24000;base64,...`), and a MIME type containing `#` or `%`, which a URL reads as a fragment and an escape, is `InvalidRequest`. Arbitrary compatible hosts do not receive declared OpenRouter-origin privileges. Unsupported family/source forms return `Unsupported`, malformed input returns `InvalidRequest`, and media resource exhaustion returns `ResourceLimit`. A request over the size limit is `ResourceLimit` when it carries media (also in a tool result) and `InvalidRequest` when it is text alone, in every family. Registered image magic/brand checks are structural; other media containers are not guessed from short prefixes.

`ToolResult::content_parts` is an ordered `std::vector<std::variant<Text, Media>>`; leave legacy `content` empty when supplying typed parts. Supplying both is `InvalidRequest` in families that support typed results. Existing tool-call ownership, role, part-count and media resource checks still apply. Tool output is not a general-purpose copy of the user-input schema:

| Family | Typed tool-result boundary |
|---|---|
| Chat | Nonempty `content_parts` returns `Unsupported`; use legacy text `content`. |
| Responses | Text plus admitted image/document forms in `function_call_output.output`; audio/video are `Unsupported`. |
| Messages | Text plus admitted image/PDF/text-document forms in user-role `tool_result.content`. |
| Generate | Text plus admitted inline image/audio/video, PDF and `text/plain` bytes; other document types, URL/file references, names, non-default image detail and generated identity/transcript metadata are `Unsupported`. |
| Interactions | Text plus admitted images in `function_result.result`; other media kinds, names, non-default image detail and generated identity/transcript metadata are `Unsupported`. |

Generate's function-response media forms were verified live on Gemini 3 (`gemini-3.1-flash-lite`, 2026-10-11): inline `image/png`, `image/jpeg`, `image/webp`, `image/gif`, `image/heic`, `application/pdf`, `text/plain`, `audio/wav` and `video/mp4` parts were accepted and read correctly. Multimodal function responses are a Gemini 3 feature; earlier models may reject them, and that remains the vendor's decision rather than an SDK admission rule. Since interface 7 any inline document the media policy admits is sent in a function response, not only PDF and plain text. Interactions `function_result` was not part of that check and still rejects non-image media.

Generate's legacy `ToolResult::content` must parse as one JSON object, not arbitrary text or a JSON array. Beside media-only `content_parts` it is the `functionResponse.response` object and the media are its `parts`; this is how a computer use action answers `{"url": ...}` with a screenshot. Beside text parts it stays `InvalidRequest`. Typed text strings go to `functionResponse.response.output` (or `response.error` when `is_error`); inline media goes to the separate `functionResponse.parts` lane. Generate accepts alternating typed text/media and groups them into these separate ordered lanes. Each lane retains its order, but cross-lane positions are not represented; callers must not rely on cross-lane interleaving. Named blobs return `Unsupported`; no synthetic references are invented. Responses and Messages also reject tool-media controls/metadata their output wire cannot represent rather than silently dropping them.

Generate preserves `Media::name` as `displayName` on ordinary `inlineData`/`fileData` input and generated output. Its documented `video/audio/s16le` and `video/audio/wav` aliases classify as Audio, and `video/text/timestamp` as Document. Interactions ordinary input permits `name` only for Video (`Unsupported` otherwise), and emits the lowercase MIME essence.

Default decoded bounds are 5 MiB/image, 10 MiB/audio, 12 MiB/video and 10 MiB/document under one aggregate 16 MiB encoded-request budget. Base64/JSON overhead counts, so an individual bound does not promise that a request of exactly that size fits. External snapshots can select admitted resource bounds, not model capability or financial authority.

Messages decodes inline text documents to UTF-8 once and reuses the owned bytes during encoding. The retained decoded-text cache is bounded by the remaining aggregate request-byte budget as well as each document's decoded-byte bound; nested tool-result documents share that budget.

This function builds a request from an application-owned real HEIC file:

```cpp
#include <codecs/gemini_request.h>
#include <core/media.h>

sp::gemini::Request request_with_heic(std::string model, std::string_view file_bytes) {
    sp::gemini::Request request;
    request.model = std::move(model);
    auto bytes = std::make_shared<const std::string>(sp::base64_encode(file_bytes));
    request.messages.push_back(sp::Message{
        {}, sp::Role::User, {sp::Media::image("image/heic", std::move(bytes)),
                            sp::Text{"Describe this image."}}});
    return request;
}
```

Generation controls are explicit: Chat `OutputModality` with `AudioOutput{voice,format,voice_id}` or declared-origin `ImageOutput`; Generate `ResponseModality`, `SpeechConfig`, `ImageConfig` (including `background`, `task`, and `person_generation` for Nano Banana 3), `AudioTranscriptionConfig`, `AudioFormat` (`generationConfig.responseFormat.audio`: the service's `mime_type` and `delivery` tokens such as `AUDIO_L16` or `URI`, `sample_rate`, `bit_rate`); Interactions an ordered `response_format` vector of `AudioResponseFormat`, `ImageResponseFormat` (including `background`), `VideoResponseFormat` or `TextResponseFormat` (one entry emits an object, multiple entries an array), `image_task` (`generation_config.image_config.task`), `SpeechConfiguration` and `TranscriptionConfig`. Interactions transcription uses the modern nested Verbatim/Smart mode; incompatible vocabulary/diarization/timestamp combinations reject before I/O. Responses requests images through `hosted_tools` with `ImageGenerationTool`, or on a declared OpenRouter origin through `modalities` and `image_config` (the same `OpenRouterImageConfig` as Chat's `ImageOutput`). Select a model that supports the requested output. The Generate and Interactions family defaults send no thinking control, which media-only models refuse: on 2026-10-20 `lyria-3-clip-preview` returned an `audio/mpeg` clip through both Generate (`response_modalities` audio) and Interactions (an audio `response_format`).

Chat `AudioOutput` names its voice in exactly one of two members. `voice` is a preset name and is sent as the string `"voice":"<name>"` whatever its text; `voice_id` is the id of a custom voice and is sent as `"voice":{"id":"<id>"}`. Both set, or neither, is `InvalidRequest` before anything is sent (`request.chat.audio_output_takes_a_voice_or_a_voice_id_not_both`, `request.chat.audio_output_needs_a_voice_or_a_voice_id`); a set member that is not a short token, or a format the encoder does not name, is refused with `request.chat.audio_output_needs_a_voice_and_a_supported_format`. Both join the native configuration binding, a voice id behind its own marker, so a custom voice id and a preset name of the same text bind differently and a captured answer continues only under the same member and value. The linked library advertises the member as `sp::capability::ChatVoiceId`, which `RequiredProvider` includes.

Generated `Media` lives in `Completion::messages[].parts`: inline `data` is owned canonical base64; URL/file sources use `reference`; audio may carry `id`/`transcript`, and a Chat reply its `expires_at` (Unix seconds), after which the provider refuses the id: check it before replaying an older conversation, and send `transcript` as text in place of an expired reply. `expires_at` is not part of the native seal, an archived message restores without it, and an expiry that arrives after the stream's finish reason stays in `raw_events` only. Missing format evidence stays an empty MIME, not an assumed PNG/WAV/sample rate. Unsealed failure partials are description-only; sealed parts remain owned. Media descriptions/payloads and controls join native bindings, so copied bytes/provider IDs do not create replay authority.

OpenAI Chat audio SSE has an observed provider variation: metadata heartbeats may omit `choices`, and a late expiry-only audio delta after final usage may omit `finish_reason`. When validated, complete audio, final usage, `audio.expires_at`, `[DONE]` and normal transport close all agree, the SDK derives `StopKind::EndTurn` with raw stop evidence `derived:audio_usage+audio.expires_at+DONE`; it does not invent a provider finish reason. A declared OpenRouter origin orders the tail differently: the expiry-only delta comes first, then the final usage on a choice whose delta holds only the assistant role and empty text and whose `finish_reason` is null, then `[DONE]`. That order derives the same stop there and nowhere else. Heartbeats, usage alone, incomplete audio prefixes, missing terminal evidence or abnormal close cannot produce success or complete native replay authority. Ordinary Chat streams still require their chosen choice's finish reason and `[DONE]`.

Retain the owned messages/native sidecars, not just a text projection, when extending history. Chat accepts assistant content arrays and preserves generated-image native history; URL citations become `Text::citations` (see [OpenRouter plugins and citations](#openrouter-plugins-and-citations)), and declared-origin parsed-PDF `file` annotations remain owned raw-wire observations, not synthesized semantic parts or file/replay authority. Interactions `text_annotation_delta` transcription annotations merge into the current native text run; they do not reach backward across media or create a missing text part.

Image and video jobs, file uploads and downloads, and operation polling are separate calls (see [Non-chat endpoints](#non-chat-endpoints)), and the Live and Realtime WebSockets are [realtime sessions](#realtime-sessions). Primary references: [OpenAI Chat](https://developers.openai.com/api/reference/resources/chat), [Responses](https://developers.openai.com/api/reference/resources/responses/methods/create), [Anthropic vision](https://platform.claude.com/docs/en/build-with-claude/vision)/[PDFs](https://platform.claude.com/docs/en/build-with-claude/pdf-support), [Gemini media](https://ai.google.dev/gemini-api/docs/image-understanding)/[Interactions](https://ai.google.dev/api/interactions-api), [OpenRouter audio](https://openrouter.ai/docs/guides/overview/multimodal/audio)/[images](https://openrouter.ai/docs/guides/overview/multimodal/image-generation). Schema research is not live API qualification.

## Reasoning, sampling and tool controls

Chat's OpenRouter reasoning object is `sp::chat::ReasoningOptions` with optional `effort`, `max_tokens`, `exclude` and `enabled`. It is distinct from scalar `Request::reasoning_effort`. `include_reasoning`, `usage_include` (wire `usage.include`) and alternative `models` also require a declared OpenRouter origin. For example, given an admitted OpenRouter Chat descriptor:

```cpp
sp::chat::Request request;
request.model = "your-primary-model";
request.messages.push_back({sp::Role::User, "Explain the result briefly."});
request.max_output_tokens = 256;
sp::chat::ReasoningOptions reasoning;
reasoning.effort = "high";
reasoning.exclude = false;
request.reasoning = reasoning;
request.include_reasoning = true;
request.usage_include = true;
request.models = {"your-alternative-model"};
```

These fields choose wire controls; they do not authorize a hidden client retry or guarantee a gateway's backend selection. Retained OpenRouter reasoning fragments and cache/reasoning counts stay in the owned outcome. Counts still obey reported/derived and unknown-versus-zero rules.

In Chat, Responses and Messages requests, `provider` is `sp::OpenRouterRouting`, sent as OpenRouter's [`provider` object](https://openrouter.ai/docs/guides/routing/provider-selection) and admitted only at a declared OpenRouter origin. It holds optional `zdr`, `allow_fallbacks`, `require_parameters`, `data_collection` (`allow` or `deny`), the `only`/`order`/`ignore` provider lists and `max_price`. OpenRouter routes one model to endpoints with different prices, so `max_price` (`sp::OpenRouterMaxPrice`) caps the price of the endpoint it may choose; when no endpoint is priced at or below the cap, the request fails instead of reaching a dearer one. The optional amounts are integer nanoUSD (1e-9 USD, the `UsdAmount` unit): `prompt_nano_usd` and `completion_nano_usd` per million tokens, `image_nano_usd` per image, `audio_nano_usd` per audio unit and `request_nano_usd` per request. Each is sent as the exact decimal USD number, with no exponent or binary rounding: `75'000'000` is `0.075`, `15'000'000'000` is `15` and `100'000` is `0.0001`. Zero admits only free endpoints. An empty `max_price` or an amount above 2^53 nanoUSD rejects before I/O.

```cpp
sp::OpenRouterMaxPrice ceiling;
ceiling.prompt_nano_usd = 75'000'000;      // $0.075 per million prompt tokens
ceiling.completion_nano_usd = 300'000'000; // $0.30 per million completion tokens
sp::OpenRouterRouting routing;
routing.max_price = ceiling;
request.provider = routing;  // "provider":{"max_price":{"prompt":0.075,"completion":0.3}}
```

A host that keeps a default routing can check it once, when it builds its client, with `sp::request_controls::check_routing(descriptor, routing)` (`<core/request_controls.h>`): it returns `std::nullopt` or the `Error` (`InvalidRequest`, the check's `reason`, `RetrySafety::NotSent`) that the encoder gives for the same routing at prepare.

Routing joins the native configuration binding, `max_price` included: changing or removing the cap between turns makes captured native history `ReplayIneligible`. Routing without a cap keeps the binding it had before `max_price` existed. The cap filters endpoints by OpenRouter's listed prices; it bounds neither tokens nor total spending and grants no budget. Reported spending stays in `usage.provider_cost`. The linked library advertises this support as `sp::capability::OpenRouterRoutingMaxPrice`, which `RequiredProvider` includes. A consumer's own `require_interface_contract(sp::EXPECTED_INTERFACE_REVISION, sp::capability::RequiredProvider)` call, as in the README program, therefore throws `InterfaceContractError` against a library built without it instead of letting the cap be dropped. `Client` construction checks a library against its own constants and cannot detect this, so make that call at startup.

A declared OpenRouter origin may answer Responses and Messages requests with a different concrete `model` (a routing alias such as `~vendor/model-latest` resolves to a dated or provider-specific slug). That name is classified `Routed`, and a served model that changes within one response is still refused. Its Messages streams end with one extra `[DONE]` frame after `message_stop`, which is accepted only there and only once. [Served model identity and routing gateways](#served-model-identity-and-routing-gateways) says how names are classified elsewhere, how to declare an origin of your own and what the declaration turns on besides the model.

Messages has three `ThinkingMode` values. `Manual` needs a positive effective budget at least the admitted minimum and below `max_tokens`; an effective budget without a mode selects manual thinking. `Adaptive` and `Disabled` forbid an explicit budget and clear an inherited budget. The SDK's Messages encoding rule omits temperature when manual/adaptive thinking is enabled, after rejecting explicit prohibited-model temperature or an invalid range. Thinking `top_p` bounds still apply. Vendor model-specific rules can differ; this names the current SDK contract rather than a universal guarantee about every model.

```cpp
sp::messages::Request request;
request.model = "your-selected-model";
request.messages.push_back(user);  // Ordered Message from the earlier example.
request.max_tokens = 256;
request.thinking_mode = sp::messages::ThinkingMode::Adaptive;
request.output_effort = sp::messages::OutputEffort::High;
request.cache_control = sp::messages::CacheControl{sp::messages::CacheTtl::FiveMinutes};
request.tool_choice = sp::messages::ToolChoice{sp::messages::ToolChoiceMode::Auto};
```

`OutputEffort` is Low/Medium/High/Max. `CacheControl` requests ephemeral cache control with optional `CacheTtl::FiveMinutes`/`OneHour`; unset TTL emits no duration. This does not promise a cache hit or known cache usage. `request.cache_control` asks the service to place the breakpoint at the end of the prompt; to place it elsewhere, mark a part (see [Cache marks](#cache-marks)), and the request-level member is then left out. Tool choice is Auto/Any/None/Tool with an optional parallel-use flag. Named Tool requires a declared client tool: a custom tool, or a typed tool the caller runs, such as `memory`. The SDK currently rejects forced Any/Tool with enabled thinking, and None cannot carry the parallel-use flag. `provider` routing requires an admitted OpenRouter Messages origin.

A Messages server tool (`ToolDefinition` with a `type` the policy lists, such as `web_search_20260318`) takes options. Each is sent only when it is set, and the service judges whether that tool version accepts it:
- `allowed_callers` (`{"direct"}`): the `_20260318` web tools default to programmatic callers, and a model without programmatic tool calling (`claude-haiku-4-5`) refuses them with HTTP 400 unless `direct` is listed;
- `allowed_domains` or `blocked_domains` (one of the two), and `user_location` (`UserLocation`: city, region, country, timezone; sent as `approximate`);
- for `web_fetch`, `citations` (`{"enabled": …}`) and `max_content_tokens`.
`Request::container` reuses a code-execution container by the id an earlier response reported (its `container.id`, kept in the raw wire). Native replay does not bind it, so a conversation started without one sets the reported id from the second turn on. Citations on text blocks (`citations`, streamed `citations_delta`) become the text's `Text::citations`; they never fail the answer.

**Typed tools the caller runs, and the advisor (#53).** The policy's `server_tools` facts also list Messages tools that are not plain functions. Declare one as a `ToolDefinition` with its `type`, the `name` the fact gives (none for a toolset), and no schema or description:
- **Run by the caller.** Facts with `"client": true` are `memory_20250818` (`memory`), `bash_20250124` (`bash`), the `text_editor_*` versions (`str_replace_editor` or `str_replace_based_edit_tool`), and the toolsets `computer_toolset_20260801` and `browser_toolset_20260801`, which carry no name. The model calls them with ordinary `tool_use` blocks; answer with `ToolResult` as for a custom tool. A toolset member's call names its toolset in `wire_metadata` (`toolset_name`), and the result answering it is sent with the same `toolset_name`. These tools add no model invocations.
- **Options.** `ToolDefinition::options` holds a typed tool's other members, written after the typed ones: `{"max_characters": 10000}` for `text_editor_20250728`, `{"configs": {"zoom": {"enabled": false}}}` for a toolset, `{"model": "…", "max_tokens": 2048, "caching": {"type": "ephemeral", "ttl": "5m"}}` for `advisor_20260301`. The fact's schema declares them (see [Policy-admitted extensions](#policy-admitted-extensions)). Options on a tool whose fact has no schema are `Unsupported`, and members outside the schema are `InvalidRequest`.
- **The advisor.** `advisor_20260301` runs on the service like `web_search`. Its `server_tool_use` and `advisor_tool_result` blocks decode as a server call and its result, and replay as captured. Usage keeps the advisor's iteration under `iterations.<n>.*`; the advisor's `model` is a label, not a counter.
- **The MCP connector.** `Request::mcp_servers` lists remote MCP servers (`McpServer`: `name`, an `https` `url`, an optional `authorization_token`). Each server is named by exactly one `mcp_toolset` tool entry, whose options are `{"mcp_server_name": …, "default_config": {"enabled": …, "defer_loading": …}, "configs": {"<tool>": {…}}}`. The service calls the tools: an `mcp_tool_use` block decodes as a server call (`wire_type` `mcp_tool_use`, the server in `wire_metadata`), and `mcp_tool_result` as its result. Native replay binds each server's name and URL, not its token, so a rotated token keeps a conversation continuable. Pinned `tools` in a toolset (`mcp-client-2026-09-15`) are not admitted yet.
- **Kept blocks.** The policy's `response_blocks` facts list response blocks the SDK keeps whole and replays in place: `fallback`, `container_upload`, `mcp_tool_listing` (sent with `mcp-client-2026-09-15` in `Request::betas`), and `compaction` (below). Each decodes as an `Opaque` part whose `wire_metadata` is the block. A replayed block that needs a beta sends it again.
- **Compaction.** Both kinds are admitted extensions at the Anthropic origin. Each fact names its beta, and the encoder adds it:
  - **On demand.** `{"compaction": {"type": "summarize"}}`, with optional `instructions`, asks for a summary of the conversation in place of a reply. The answer stops with `StopKind::Compaction`. Its message holds one `Opaque` part of type `compaction`, whose `wire_metadata` has the summary in `content` and its `signature`. Send the same `system`, tools and thinking as the rest of the conversation. The service refuses `tool_choice` any or tool, stop sequences and structured output on that request.
  - **At a threshold.** `{"context_management": {"edits": [{"type": "compact_20260112", "trigger": {"type": "input_tokens", "value": 100000}}]}}` lets the service summarize inside an ordinary request once the input reaches the trigger, which is at least 50,000. The answer then starts with the `compaction` block. With `"pause_after_compaction": true` it stops with `Compaction` after the block; send the history back as it is to continue.
  - **Continuing.** Keep appending captured messages. A captured message that carries a summary stands for the conversation before it, so the request sends the history from the last such message, and native replay binds the history from it. You may keep the messages before it or drop them, so that the summary comes first. A summary replays under the configuration it was answered with; under another `system`, tool list or thinking mode it is `ReplayIneligible`. Messages before it are neither checked nor sent.
  - **Betas.** A signed block needs `compact-2026-09-04` and an unsigned one `compact-2026-01-12`; the encoder adds the one each replayed block needs. The service's rules apply on top: an unsigned block needs the `context_management` edit on every request that carries it, and a signed block refuses it.
  - **Usage.** The summarization is billed beside the top-level counters, which leave it out. `Usage::extra` keeps the sums of the compaction iterations as `compaction.input_tokens`, `compaction.output_tokens`, `compaction.cache_read_input_tokens` and `compaction.cache_creation_input_tokens`, and `pricing::estimate` charges them at the model's rates. A streamed `message_start` counts the input before the summary, and the counters reported after it replace that count. `context_management` metadata that reports no applied edit is accepted; a context edit the server applied is still `Unsupported`.
  - **Turns kept from before.** A turn answered before the summary and placed after it (keeping recent turns word for word, or compacting in the background) is bound to the old history, so a captured copy is `ReplayIneligible`. Send it again as plain text, which the service also asks for on Claude 5 models, whose earlier thinking no longer validates.
- **Beta headers.** A fact may name the `anthropic-beta` value its tool needs (`advisor-tool-2026-03-01`); the encoder adds it while the tool is declared. `Request::betas` adds other values, each admitted by the policy's `betas` facts at the descriptor's origin, and an unlisted value is `Unsupported`. The header carries the descriptor's own values first, then the request's, then the tools', without duplicates. A tool whose beta the origin does not admit is `Unsupported` there (the advisor through a gateway, for instance).
- **Input blocks.** The policy's `input_blocks` facts list content blocks the caller writes, each with the schema of the whole block. The built-in policy lists `search_result`. Put one in a user message as an `Opaque` part, or in a tool result's `content_parts`, with `wire_type` the block's type and `wire_metadata` the block. It is sent as given and binds native replay like any input. An unlisted type is `Unsupported`, and a block outside its schema is `InvalidRequest`. The other families refuse a block in a tool result as `Unsupported`. A citation of a search result (`search_result_location`) decodes with its `source` in `Citation::url` and the cited block range in `start` and `end`; `search_result_index` stays in `raw`.
- **Agent Skills.** `Request::skills` (`ContainerSkill`: `type` `anthropic` or `custom`, `skill_id`, an optional `version` or `latest`) loads up to 20 skills into the code-execution container. The request must declare a code-execution tool (a server-tool fact with `"container": true`), or it is `InvalidRequest`. They are sent as `container.skills`, beside `id` when `Request::container` reuses a container. Native replay binds the skills, not the container id.
- **Refused for now.** Server-side `fallbacks`, `fallback_credit_token`, mid-conversation `system` messages and tool changes are not admitted, so a request that sets them is refused before dispatch: an extension the policy does not list is `Unsupported`, and a `Role::System` message in the history is `Unsupported`. Fallbacks and credit tokens act only after a refusal, which a test cannot cause on demand, so they wait for a live case.

Generate's `ThinkingLevel` is Minimal/Low/Medium/High/XHigh, mutually exclusive with an explicit `thinking_budget`. `ToolChoice` uses Auto/Any/None/Validated and optional `allowed_function_names`; names must be declared and unique, and allow-lists apply only to Any/Validated. Do not combine it with `required_tool`.

Generate `include_thoughts` and Interactions `thinking_summaries` have nullable family defaults: unset means no family-wide thought/summary control is sent, not an implicit `true` or `false`. Exact admitted model policies may still supply defaults; the embedded `gemini-2.5-flash-lite` policies retain `include_thoughts=true` for Generate and `thinking_summaries=true` for Interactions. Explicit caller values, including `false`, override inherited defaults and remain subject to model/family constraints. Nullable family defaults do not disable thinking or silently change known thinking-model defaults; media-only models do not inherit thought controls merely from their family.

```cpp
sp::gemini::Request request;
request.model = "your-literal-model";
request.messages.push_back(user);
request.max_output_tokens = 256;
request.thinking_level = sp::gemini::ThinkingLevel::Low;
request.temperature = 0.5;
request.safety_settings = {{
    sp::gemini::SafetyCategory::Harassment,
    sp::gemini::SafetyThreshold::BlockMediumAndAbove
}};
request.tool_choice = sp::gemini::ToolChoice{sp::gemini::ToolChoiceMode::None};
```

Safety categories are Harassment/HateSpeech/SexuallyExplicit/DangerousContent/CivicIntegrity; thresholds are BlockNone/BlockOnlyHigh/BlockMediumAndAbove/BlockLowAndAbove/Off. Duplicate categories and invalid values reject. These are explicit service controls, not a safety guarantee about returned content.

**Tool choice in Chat, Responses and Interactions (#148).** Each of these requests has `tool_choice`, which says what the model may call. Everything a choice names must be declared in the same request:
- **Chat** (`sp::chat::ToolChoice`): `Auto`, `Required` or `None`, sent as that string; `Function` with `name`, a declared function; or `Auto` or `Required` with `allowed`, the names of declared functions, sent as `allowed_tools`. `Auto` lets the model pick one of them or answer, `Required` makes it call one.
- **Responses** (`sp::responses::ToolChoice`): `Auto`, `Required` or `None`; `Function` with `name`; `Hosted` with `name` set to the type of a hosted tool the request declares in `hosted_tools` (`{"type":"web_search"}`), so a type counts only where the policy's server-tool facts admitted that tool, OpenRouter's own tools at a declared OpenRouter origin included; `Mcp` with `name` set to a declared MCP server's label and, optionally, `mcp_tool`, one tool of that server; or `Auto` or `Required` with `allowed`, a list of `AllowedTool`, each a declared function, MCP server or hosted tool.
- **Interactions** (`sp::interactions::ToolChoice`): `Auto`, `Any`, `None` or `Validated`. A mode alone is sent as the mode; with `allowed`, the names of declared functions, it is the `allowed_tools` object under that mode.

```cpp
// schema is a std::shared_ptr<const sp::json::Document> holding an object schema.
auto chat = sp::chat::Request::simple("your-selected-model", "Look it up.");
chat.tools.push_back({"lookup", "Find a value", schema});
chat.tool_choice = sp::chat::ToolChoice{sp::chat::ToolChoiceMode::Required, {}, std::vector<std::string>{"lookup"}};
// "tool_choice":{"type":"allowed_tools","allowed_tools":{"mode":"required","tools":[{"type":"function","function":{"name":"lookup"}}]}}

auto responses = sp::responses::Request::simple("your-selected-model", "Search before you answer.");
responses.hosted_tools.push_back(sp::responses::WebSearchTool{});
responses.tool_choice = sp::responses::ToolChoice{sp::responses::ToolChoiceMode::Hosted, "web_search"};
// "tool_choice":{"type":"web_search"}

auto interactions = sp::interactions::Request::simple("your-selected-model", "Describe the scene.");
interactions.tools.push_back({"observe_scene", "Return observed geometry", schema});
interactions.tool_choice = sp::interactions::ToolChoice{sp::interactions::ToolChoiceMode::Validated, std::vector<std::string>{"observe_scene"}};
// "generation_config":{"tool_choice":{"allowed_tools":{"mode":"validated","tools":["observe_scene"]}}}
```

A choice is `InvalidRequest` before anything is sent when it names a function, MCP server or hosted tool the request does not declare, uses a mode the family does not have, gives an empty `allowed` list or names a tool in it twice, gives `allowed` with a mode other than `Auto` or `Required` (Chat and Responses), sets `name` or `mcp_tool` on a mode that takes none, gives an `mcp_tool` that is not short text, or names a declared MCP server as a hosted tool by its type (a server is chosen with `Mcp` and its label); each refusal has its own reason code under `request.chat.`, `request.responses.` or `request.interactions.`. `required_tool` stays in Responses and Interactions and encodes as before; it is the short form of a `Function` choice in Responses and of `Any` with that one function in Interactions, and setting both is refused. Like `required_tool`, a choice is not bound into native replay, so each turn may choose differently and a request without one encodes and binds as before. Neither request can declare a custom tool, so there is no custom choice. The linked library advertises the member as `sp::capability::TypedToolChoice`, which `RequiredProvider` includes.

Temperature facts are model catalogue facts (see [model catalogue](#model-catalogue)): the first entry of the lookup that states the fact decides whether an explicit `temperature` is refused. The embedded catalogue lists prefix profiles at the direct origins only: `gpt-5`, `gpt-6`, `o1`, `o3` and `o4` for Chat and Responses at `https://api.openai.com`, and `claude-opus-4-7`, `claude-opus-4-8`, `claude-opus-5`, `claude-sonnet-5`, `claude-haiku-5` and `claude-fable-` for Messages at `https://api.anthropic.com`, dated ids included. Catalogue matching is exact, so an id that differs from a profile by letter case (`CLAUDE-OPUS-4-7`) or by a `vendor/` prefix (`anthropic/claude-opus-4.7`) is not one of these ids, and it is sent at the provider's own origin too. So is a Claude id that no profile names (`claude-haiku-6`). At a routing gateway the fact comes from a refreshed listing's supported parameters only. A model no entry states the fact for, including a later model of those families until a profile lists it, is sent with `temperature` and the provider answers; a refusal there is an HTTP 400 that bills nothing (`RetrySafety::RejectedBeforeOutput`). The family policy keys `temperature_forbidden_model_prefixes` and `temperature_forbidden_generations` are retired: a policy that states a fact in either is refused at load, and an empty list still loads. `FamilyPolicy::temperature_forbidden_model_prefixes` (always empty) and `DescriptorPolicy::temperature_forbidden_by_generation` (always false) are deprecated and go at the next interface revision. Loading a different closed policy creates a new identity, not a live edit to an existing client's behavior. Read the admitted facts for the selected deployment; do not guess temperature support from a model name alone.

## Cache marks

A cache mark names a breakpoint in the prompt: the provider may read the prompt up to and including the marked part from its prompt cache instead of processing it again. `sp::CacheControl{ttl}` (`<core/cache_control.h>`; `messages::CacheControl` is the same type) carries an optional `CacheTtl::FiveMinutes` or `OneHour`, and an unset TTL leaves the provider's default of five minutes. A mark does not promise a hit: the provider caches only a prompt of at least its minimum length (512 to 4096 tokens, by model), and a mark on a shorter prompt is accepted and caches nothing. A 1-hour write costs more than a 5-minute one, and a read costs less than the base price; the multipliers are in the policy (below).

```cpp
sp::Text stable{reference_text};
stable.cache = sp::CacheControl{sp::CacheTtl::OneHour};   // the prompt through this part is a breakpoint
sp::messages::Request request;
request.system_blocks = {{rules_text, sp::CacheControl{sp::CacheTtl::OneHour}}, {"Answer briefly.", std::nullopt}};
request.messages.push_back(sp::Message{{}, sp::Role::User, {stable, sp::Text{this_turns_question}}});
```

**Where a mark goes.**

| Family | Carriers |
|---|---|
| Messages | `Text::cache`, `Media::cache` (an image or a document), `ToolResult::cache` (the result block, which covers its content parts), `messages::SystemBlock::cache` in `Request::system_blocks`, and `messages::ToolDefinition::cache`. |
| Chat | `Text::cache` of a text part in `canonical_messages`, system and developer messages included. The simple `messages` form has no part to mark. Another part kind with a mark is `Unsupported` where the origin takes marks. |
| Responses, Generate, Interactions | None: their caches are implicit. A mark is dropped and counted, or refused, as the policy says. |

A mark inside `ToolResult::content_parts` is `Unsupported` on Messages: the service refuses a `cache_control` inside `tool_result.content` and wants it on the result. Thinking blocks and tool calls take none. A mark on a text part with no text is `InvalidRequest`, because the service refuses it. Marks live on the request only: a part the codec returns has none, and a mark is not part of a message's native seal or content digest.

**Limits, from the policy.** `descriptor::cache_capabilities(descriptor, model)` (and `DescriptorPolicy::cache_capabilities(family, origin, model)`) answers what the descriptor's family does with a mark at its origin for that model, or `std::nullopt` when the policy states nothing:
- `supports_explicit`: marks are written. False for a provider whose cache is implicit.
- `max_breakpoints`: the most marks in one request (4 on Messages and on Anthropic's route at OpenRouter). More are `InvalidRequest` at prepare, never dropped. The request-level `cache_control` is one more mark only when it is sent, and it is sent only when no part carries a mark, so the two never add up.
- `five_minutes`, `one_hour`: whether each lifetime is offered, with its `write_multiplier` (1.25 and 2 as a multiple of the base input price where the policy states them). A lifetime the origin does not offer is `Unsupported`. `cache_marks::lifetime(capabilities, ttl)` and `cache_marks::write_multiplier(capabilities, ttl)` (`<core/cache_marks.h>`) read the fact for a mark's TTL, where an unset TTL is five minutes.
- `longest_first`: a longer lifetime may not follow a shorter one in prompt order, which is tools, then system, then messages. An unset TTL counts as five minutes. The refusal is `InvalidRequest`.
- `min_cacheable_tokens`: the shortest prompt the origin caches, where the policy states one. It is a floor for the family and origin; a model may need more, so treat it as advice.
- `ignore_unsupported`: without explicit support, a mark is dropped and reported instead of refused.

A fact is chosen by origin, and at an OpenRouter origin also by the model's route (`anthropic/`, `google/`): the first fact of the family's `cache` list whose `origins` and `routes` match. The shipped policy has marks on Messages at every origin and at OpenRouter's Anthropic route (4 marks, both lifetimes), one mark of 5 minutes on its Google route, and nothing elsewhere: Chat to other routes and to the vendor's own origin, Responses, Generate and Interactions drop the marks. A policy without a `cache` list, or with none that matches, admits no marks, and a request that carries one is `Unsupported`; a request that carries none is not affected.

**What was done with them.** `PreparedRequest::cache_marks()` returns a `CacheMarkReport` of what the encoder did: `requested` marks on the parts it sends (a mark on a message the history drops before a compaction block is not counted), `emitted` marks written, and `tail_suppressed` when `request.cache_control` was left out for them. A mark the policy says to ignore is requested and not emitted, and `request.cache_control` is then sent as before. A `cache_control` written inside a block or a tool's options (`search_result`, a toolset) counts toward the limit and the order once a typed mark is present; it never asks the policy, and a request without typed marks is unchanged.

**Replay.** Marks are a billing control, not part of what the conversation means, so they do not enter the configuration or content digest: a host may move, add or drop marks between turns and captured history stays replayable. A system prompt given as `system_blocks` is bound by its text, as `system` is. The request-level `cache_control` keeps the binding it has.

**Usage.** The service reports what it did in the usage object: `Usage::cache_read` and `cache_write` (`cache_read_input_tokens`, `cache_creation_input_tokens`), and on Messages the split by lifetime in `Usage::extra` (`cache_creation.ephemeral_5m_input_tokens`, `cache_creation.ephemeral_1h_input_tokens`). Chat reads `prompt_tokens_details.cached_tokens` and `cache_write_tokens`. Compare `cache_read` with the tokens before the breakpoint to see whether a mark hit.

**Policy data.** The `cache` member of a family in `descriptor-policy.json` lists facts: `origins` (all when absent), `routes` (model id prefixes at the family's OpenRouter origins; all when absent), `explicit`, and for an explicit fact `max_breakpoints` (1 to 16), `ttls` (`"5m"`, `"1h"`), `write_multiplier` by TTL and `longest_first`; for a fact without explicit marks `unsupported` (`"ignore"` or `"reject"`, the default). `min_cacheable_tokens` is optional. The loader refuses an unknown member, a fact after one for every origin and model, and routes outside a declared OpenRouter origin. Cache facts are admission data: they change the policy's content digest and not its replay identity.

## OpenRouter plugins and citations

**Plugins.** `chat::Request::plugins` and `responses::Request::plugins` send OpenRouter plugins at a declared OpenRouter origin. Each `OpenRouterPlugin` is an `id` plus an optional `options` object, whose members are sent beside the id: `{"id": "web", "max_results": 2}`.
- **Catalogue.** OpenRouter's catalogue is policy data, not code. The policy's `openrouter_plugins` names each plugin id the SDK sends, with the schema of its options (see [policy-admitted extensions](#policy-admitted-extensions)). The built-in policy lists the documented plugins: `web`, `web-fetch`, `file-parser`, `response-healing`, `context-compression`, `moderation`, the beta `alignment` and `armor`, and the router plugins. An id the policy does not name is `Unsupported`, and options that do not match the schema are `InvalidRequest`, so a new plugin needs a policy update, not a release.
- **Checks.** Ids must be unique, and the options must match the schema the policy declares for the plugin.
- **Replay.** The plugins are bound in the configuration digest when present.

**Citations.** `Text::citations` lists the sources an answer cites. Each `Citation` has:
- `kind`, the provider's type;
- `url`, `title`, `file_id` and `filename` where the kind has them;
- `start` and `end` offsets when the provider gives them;
- the provider's object in `raw`.

| Family | Source |
|---|---|
| Chat | `message.annotations` of type `url_citation`, buffered or streamed (a repeated streamed annotation counts once). Plain string content only. |
| Responses | Every `output_text` annotation: `url_citation`, `file_citation` (its `index` is `start`), `container_file_citation`, `file_path`. |
| Messages | Text block `citations` and `citations_delta`: `web_search_result_location` and `search_result_location` name a source, and the location kinds give character, page or block offsets into the cited document. |
| Interactions | Text annotations of type `url_citation`, `file_citation` and `place_citation`. `word_info` and `speech_metadata` describe a transcript and are not citations. |
| Generate | None: `groundingMetadata` cites spans of the whole candidate and stays in `Completion::stop.details`. |

Citations are read from the wire the message keeps. They are not part of its native seal, and an archived message restores without them: the archive keeps that wire.

**Live check.** On 2026-10-19 through OpenRouter (`openai/gpt-5-nano`), each case was answered:
- the `web` plugin with cited answers on Chat and Responses, buffered and streamed;
- `response-healing` with `context-compression` on a JSON object answer;
- `file-parser` (`pdf-text`) reading an inline PDF.

## Responses hosted tools

**Values the service names.** Sizes, qualities, formats, environments and memory limits are sent as given. The SDK checks only their shape, so a value a newer model accepts needs no SDK release:
- a size is `auto` or `WIDTHxHEIGHT`;
- the other names are lower-case tokens.

**The tools.**
- **`ToolDefinition` (`function`).** Supports `strict`, `defer_loading`, `allowed_callers` (`direct` / `programmatic`), `async`, and `output_schema`.
- **`WebSearchTool`.** `allowed_domains` (sent as `filters.allowed_domains`), an approximate `user_location`, `search_context_size`, `external_web_access`, `search_content_types` (`text` / `image`), and `image_settings` (`caption`, `max_results`).
- **`ImageGenerationTool`.** `size`, `quality` (`low`..`xhigh`/`max`/`auto`), `output_format` (`png`/`webp`/`jpeg`/`gif`/`svg`), `model`, `action`, `background`, `moderation`, `input_fidelity`, `output_compression`, `partial_images`, `complexity`, `frame_count` / `frame_duration_ms` (`gif`), `svg` (`model`, `reasoning_effort`, for `svg`), and an `input_image_mask` given as `mask_file_id` or `mask_image_url`. Partial images stay in the raw events; the finished image is the `Media` part (`image/gif` and `image/svg+xml` included).
- **`FileSearchTool`.** `vector_store_ids`, `max_num_results`, `filters`, and `ranking_options` (`ranker`, `score_threshold`, `hybrid_search`).
- **`ToolSearchTool`.** Server-side deferred-tool discovery (`execution: "server"` or omitted), or client-executed BYOT search (`execution: "client"` with `description` and `parameters`, returning a `tool_search_call` answered with `tool_search_output`).
- **`ShellTool`.** Three mutually exclusive environments: `container_auto` (`skills` with optional `version`, `inline_skills`, `file_ids`, `memory_limit`, `network_policy`), `container_reference` (`container_id`), or `local` (`local_environment` with `LocalSkill` paths). Hosted container settings (`file_ids`, `memory_limit`, `network_policy`, `container_reference`) stay unbound for native replay mobility just like `CodeInterpreterTool`, while `local_environment`, skills, and `allowed_callers` are bound. Local `shell_call` decodes as a `ClientExecuted` `ToolCall` answered with `shell_call_output`. Also supports `allowed_callers`.
- **`CodeInterpreterTool`.** Either an existing `container_id`, or an automatic container with `file_ids`, `memory_limit` and a `network_policy`, plus `allowed_callers`. The policy is `disabled`, or an allow-list of domains with optional `domain_secrets`. Native replay binds the tool, not its container, so a conversation can move to the container a response reported (the `container_id` of its `code_interpreter_call`).
- **`McpTool`.**
  - Exactly one of an https `server_url`, a `connector_id` or a `tunnel_id`.
  - `authorization`, `headers`, `allowed_tools` (tool names or `read_only`), `server_description`, `defer_loading`, and `allowed_callers`.
  - `require_approval`: either a mode (`always`, `never`) or the `approval_always` and `approval_never` filters.
  - Several servers may be declared, each with its own `server_label`.
- **`CustomTool`.** Free-form tool (`type: "custom"`) with optional `format` (`text` or `grammar` with `lark`/`regex`), `defer_loading`, `async`, and `allowed_callers`. Multiple custom tools may be declared and forced via `ToolChoiceMode::Custom` / `AllowedToolKind::Custom`. Streaming `response.custom_tool_call_input.delta`/`.done` reconciles into `custom_tool_call`, answered with `custom_tool_call_output`.
- **`ApplyPatchTool`.** Unified-diff editor (`type: "apply_patch"`) with optional `allowed_callers`. `apply_patch_call` decodes as a `ClientExecuted` `ToolCall`, answered with `apply_patch_call_output` (`is_error=true` maps to `status: "failed"`, `false` to `"completed"`).
- **`NamespaceTool`.** Groups `functions` and `custom_tools` under a shared namespace (`type: "namespace"`), compatible with `tool_search` and `defer_loading`.
- **`ProgrammaticToolCallingTool`.** Enables hosted JavaScript tool orchestration (`type: "programmatic_tool_calling"`). `program` and `program_output` items stay `Opaque` in `wire_output`, and `caller` metadata on captured calls is propagated automatically onto `function_call_output`, `custom_tool_call_output`, `apply_patch_call_output`, and `shell_call_output`.
- **`ComputerTool`** (`computer`) and **`ComputerUsePreviewTool`** (`computer_use_preview`, with an environment and a display size).
- **`OpenRouterServerTool`.** An `openrouter:` type that the policy's `openrouter_server_tools` admits, with `parameters` matching its schema, at a declared OpenRouter origin only. The built-in policy lists the documented tools that run on Responses, such as `openrouter:web_search`, `openrouter:datetime` and `openrouter:image_generation`.
- **`GenericHostedTool`.** A type the SDK has no struct for, with its other members as `options`. The policy must list it in `server_tools` with `"generic": true` and an `options` schema. The built-in policy lists none.

**Decoding.**
- **Service items.** Code interpreter calls, MCP calls and tool listings, and OpenRouter's tool steps are `Opaque` parts holding the whole item, and they replay as received.
- **Progress events.** Their events are accepted when they are named after the item's type: `response.code_interpreter_call_code.delta` or `response.mcp_call_arguments.done`, for example, where the item is the call. The item itself is checked when it is done. Other undeclared events still fail as `Unsupported`.
- **Computer calls.** A `computer_call` is a `ClientExecuted` `ToolCall` named `computer`, whose input is the whole item (`actions`, `pending_safety_checks`), and the stop is `ToolUse`. Answer it with a `ToolResult` whose `content_parts` hold the one screenshot: an inline image becomes a data URL, a file reference a `file_id`. To acknowledge safety checks, set `content` to `{"acknowledged_safety_checks": [...]}`.

**MCP approvals.** With approval required, the answer holds an `mcp_approval_request` item. It decodes as a `ToolCall` of kind `ApprovalRequest`, whose id is the request id, whose name is the MCP tool and whose input is its arguments. The stop is `ToolUse`, and `executable_tool_calls()` leaves it out. Answer it in the next request with `mcp_approvals` (`request_id`, `approve`, and a `reason` only when refusing, which is all the service accepts). The approval must answer a request in the captured history, or in the response that `previous_response_id` continues.

**OpenRouter image output.** On a declared OpenRouter origin, `modalities` (`Image`, with `Text` when text is wanted too) and `image_config` request images from an image model. OpenRouter returns the image as a base64 data URL. Its MIME becomes the `Media` MIME, and the wire keeps the URL as received.

**Configuration digest.** The tools, their options and the image output settings are configuration. They are bound only when set, so existing digests do not change. MCP authorization and header values and container domain secrets are credentials: only their names are bound, so a rotated value keeps history replayable. `mcp_approvals` answer one turn and are not bound.

**Live check.** On 2026-10-19 each case was answered:
- **`gpt-5-nano`.**
  - Code interpreter, buffered and streamed.
  - The context7 MCP server without approval, in two turns, buffered and streamed.
  - An approval filter, then the approval answered with `mcp_approvals`.
  - Partial images through `gpt-image-1-mini`.
  - Web search with a domain filter and a location.
- **`gpt-5.4-mini`.** The `computer` tool, then the screenshot answer.
- **OpenRouter.** `openrouter:datetime`, and image output from `google/gemini-2.5-flash-image`, buffered and streamed.

## Policy-admitted extensions

A provider adds request members faster than the SDK releases. Every request struct has `extensions`, a JSON object of top-level members that are sent after the typed ones, but only members the active policy admits (DESIGN section 5.7).
- **The policy fact.** A family's `extensions` lists `{"key", "origins", "value", "replay_eligible"}`. `value` is a closed schema:
  - `boolean` and `null`;
  - `integer` and `number`, with optional `minimum` and `maximum`;
  - `string`, with a required `max_length` and an optional `token`;
  - `enum`, with `values`;
  - `array`, with `items` and `max_items`;
  - `object`, with `properties` and `required`, closed to the listed properties;
  - `map`, with `values` and `max_items`, for keys the caller names (an MCP toolset's tool names); each key is a name token;
  - `one_of`.
- **Refusals.**
  - A key the policy does not admit for the descriptor's origin is `Unsupported`.
  - A value that does not match its schema is `InvalidRequest`.
  - A key the encoder owns is `InvalidRequest`, in any letter case: a typed control, an alias such as `functions`, or provider-held state such as `conversation`.
- **Replay.** A replay-eligible value joins the configuration digest. A replay-ineligible one leaves the answer without a native seal.
  - An unbound value (`"bound": false`, replay-eligible) never joins the digest. It is for a per-request service control that does not change what the conversation means and may change from turn to turn, such as `diagnostics.previous_message_id`, which names the previous answer.
  - A request whose extensions are all unbound keeps the digest of one without extensions. With bound members beside them, only the bound members bind.
- **Betas.** A Messages fact may name a `beta`, one of the family's `betas` facts. The encoder adds it to the `anthropic-beta` header when the request sets that extension; it never joins the digest.
- **Prices.** A fact may state `prices`, which of its values change what the call bills (`bound` is about native replay, not money). It is a closed object:
  - `values`: an object from a value to how it is priced, `{"tier": "<catalogue tier>"}` (the call is priced under that tier's rows, `input/<tier>`, `output/<tier>` and the rest, as a service tier is) or `{"unmodeled": true}` (the value changes the price in a way no catalogue row states);
  - `other`: how every other value is priced, except null and the values of `values` and `standard`;
  - `standard`: values at the standard rates, listed only beside `other`.

  Null, and a value neither `values` nor `other` prices, bill at the standard rates. Each listed value must be one the fact's `value` schema takes, and a tier a syntactically valid tier name (letters, digits, `.`, `_`, `-` and `:`, at most 64; the catalogue is not consulted, and a family's standard tier name is the standard rates); anything else is a `ConfigError` at `/extensions/prices`. `{}` prices no value. A fact without `prices` takes the embedded policy's `prices` for the family's fact of the same key, where it states some, and the policy's content digest covers them, as for [provider limits](#provider-limits-in-the-policy); an earlier library refuses a policy that states `prices`. `PreparedRequest::facts().priced_extensions` lists each extension the request sends whose value changes the price, with its tier (as `DescriptorPolicy::billing_tier` maps it) or `unmodeled`, and the [bound](#worst-case-cost-of-a-prepared-request) and the estimate read them. `ExtensionFact` and `RequestFacts` grew for this, so `sp::capability::PricedExtensions` (bit 23) is part of `RequiredProvider`; a consumer that calls `require_interface_contract` with it refuses a library built before the members.
- **Default policy.** The built-in policy admits `speed`, `inference_geo`, `diagnostics`, `compaction` and `context_management` on `anthropic.messages` at `https://api.anthropic.com`, all replay-eligible and unbound. It prices `speed: "fast"` under the `fast` tier (`"prices": {"values": {"fast": {"tier": "fast"}}}`) and every `inference_geo` but `global` as no row states (`"prices": {"standard": ["global"], "other": {"unmodeled": true}}`), since the provider bills a region other than its default at a multiple of every rate. The last two name their betas (see [compaction](#reasoning-sampling-and-tool-controls)). A host admits more in its own policy, for example `{"key": "service_hint", "origins": ["https://api.anthropic.com"], "value": {"type": "string", "max_length": 32, "token": true}, "replay_eligible": true}`.

### Owned request members

One compiled table, `descriptor::owned_members(family_or_endpoint)` in `<descriptor/owned_keys.h>`, lists the top-level members each encoder owns, and every guard that keeps a caller or a descriptor off them reads it. Each entry has a role:
- **Written.** The encoder writes the member from a typed field, or from a descriptor binding (`model`, `messages`, `stream` and the output cap).
- **Alias.** Another spelling of a member the encoder writes, or a member of another family's request, which the encoder refuses (`functions` for Chat, `generation_config` for Generate, `input` for Chat).
- **Held.** A provider member the SDK does not model and the encoder never writes (`conversation` and `background` for Responses, `metadata` for Messages, `cachedContent` for Generate).
- **Reserved.** A provider member a descriptor binding may not take, but a policy extension may still admit (`stop_sequences`, `top_k` and `context_management` for Messages, `n` and `stop` for every family).

The chat families are `openai.chat`, `anthropic.messages`, `openai.responses`, `google.generate` and `google.interactions`; the endpoints are `images`, `decisions`, `embeddings`, `rerank`, `moderation`, `speech`, `transcription`, `videos`, `files`, `realtime` and `batches`. An endpoint's table lists the members of its typed requests at every provider shape, and a member no shape sends is Held (`stream` and `partial_images` for images, `stream_format` for speech, `stream` for transcription, `frame_images` for videos). The OpenAI transcription form also carries `response_format`, which is an option the endpoint's policy admits and not a typed member, so the table leaves it out. `owned_tool_members(family)` lists the members of a server tool entry (`type`, `name`, `max_uses`, `input_schema`, `description` and, for Messages, `allowed_callers`, `allowed_domains`, `blocked_domains`, `user_location`, `citations`, `max_content_tokens`). `member_role(family_or_endpoint, name)` answers the role of one member in exactly that spelling. A host that keeps a reserved-member list of its own can read these instead.

What each guard refuses:
- **A policy extension** may not name a member of any role but Reserved, in any letter case. The policy loader and the encoders (`request_key_owned`) ask this.
- **A descriptor binding** (`model`, `messages`, `stream`, `max_output_tokens`) may not name a member of any role, nor a key the family's policy admits as an extension. The load fails with a `ConfigError` at the slot's pointer. Two exceptions keep the descriptors that name the members of the families: a slot may name the member some family's policy binds to that same slot (the messages slot may take `messages`, `input` or `contents`, the output cap `max_tokens`, `max_output_tokens` or `maxOutputTokens`, with the built-in policy) or this descriptor's own default for it (the Chat output cap is `max_completion_tokens` at direct OpenAI), and the Chat output cap may name its alternate, `max_completion_tokens` (`slot_alternate`). A member another slot would take by the policy is reported as the collision it is. Two slots that name one member are still refused, at the later slot.
- **An endpoint's `options`** may not name a member of that endpoint's table, and **a server tool's `options`** may not name one of `owned_tool_members`. A `ConfigError` at `/endpoints/options` or `/server_tools/options`.

The same schemas admit the options of typed containers: OpenRouter plugins (`openrouter_plugins`), OpenRouter server tools (`openrouter_server_tools`), generic Responses tools (`server_tools` entries with `"generic": true`) and typed Messages tools (`server_tools` entries with `options`). `sp::capability::PolicyAdmittedExtensions` is part of `RequiredProvider`.

## Non-chat endpoints

Endpoints outside the chat families run on the same `runtime::Client`, with request and result types of their own (decision [D6](decisions/D6-endpoints.md)). A call uses the client's origin, credential and descriptor headers, and shares its admission slots, retry budget, deadline handling and error classification. The chat `Request`, `Outcome` and `Completion` do not change. Image generation and edits, decisions, embeddings, rerank, moderation, speech, transcription, OpenRouter video jobs, files, batches, search stores and token counting are available; the other endpoints follow ([D7](decisions/D7-files-batches.md)).

```cpp
sp::runtime::Client openai(sp::descriptor::presets::openai_chat(), api_key);
sp::images::Request request{"gpt-image-2", "A flat icon of a red fox"};
request.quality = "low";
request.size = "1024x1024";
auto prepared = openai.prepare(request);       // PreparedEndpoint<images::Outcome>; journal prepared.prepared()
auto outcome = openai.complete(std::move(prepared));
if (auto* result = std::get_if<sp::images::Result>(&outcome))
  for (const auto& image : result->images) save(image);   // Media: inline base64 with its MIME type, or a URL
```

- **Calls.** `prepare` returns a `PreparedEndpoint<T>`, which holds the admission slot and absolute deadline of a `PreparedRequest`. Journal it from `prepared()`; `PreparedRequest::endpoint()` names the endpoint's codec (`images`; a job's poll names its submit's, `videos`), and `PreparedRequest::endpoint_facts()` the policy fact and operation the call reaches (`videos` and `poll`), with how the policy says it is billed (see Money below). `complete` runs a call to its typed outcome. `start` returns an `EndpointCall<T>`, whose `join` returns the same outcome its callback receives. Calls are buffered. A host that runs every call through one path, a journal for example, takes the untyped call with `std::move(prepared).release()`, runs it with `start(PreparedRequest, Callbacks)` like a chat call, and types its `Result` (or one it journaled and restored) with the endpoint's `typed()`: `images::typed`, `jobs::typed`, and so on. `PreparedRequest::method()` and `url()` name what the call sends, which with `encoded_body()` identifies a call whose body is empty (`GET` of a file id) or read from a file. A resumable upload's session URL is as sensitive as the API key. The call has to send it, so `PreparedRequest::url()` shows it and `files::Session::url` holds it, but no `model()` and no raw event does: a chunk's `model()` names its session by the SHA-256 of the URL (`url_sha256`), which is steady and holds no secret. Hash `url()` before journaling it, and never log it.
- **Images.** `images::Request` takes a model, a prompt, `count`, and `size`, `quality`, `background` and `output_format` tokens the provider defines, plus `output_compression` (0 to 100). With `references`, OpenAI edits the source images (`/v1/images/edits`) and OpenRouter takes them as references. An inline image goes as a data URL; OpenAI also takes a provider file id. `images::Result` holds the images in order, each reusable as a reference: a hosted image has an https location (any other location fails as `ProtocolCorrupt`, `images.item.url_invalid`), and an inline image has a MIME type, which is the response's `output_format` or `media_type`, or else the type its bytes show (`images.item.no_media_type` when they show none), the prompt OpenAI rewrote for each, `created`, usage (OpenRouter's cost in `Usage::provider_cost`), the requested model (neither provider names one in an image response), the attempt evidence, and the response document in `raw_events`.
- **Decisions.** `decisions::Request` asks questions about an input: OpenAI `input` (a string or message items), or OpenRouter `state` (a string, an object or an array). Each `Question` has:
  - a name (required on OpenRouter, which keys questions by it);
  - a `Kind`: `Predicate` (OpenRouter `noul`), `Choice`, `Score`, or `Box` (OpenRouter only);
  - instructions: a string, or on OpenRouter a JSON object or array;
  - for a choice or a score, at least two `options`: values or levels, lowest first, each with optional guidance. The values are unique, since an answer names its option by value;
  - on OpenRouter, a predicate's `when_true` and `when_false` guidance.

  On OpenRouter, `Request::assets` sends images once under a key in the top-level `assets` member (`Asset`: a `key` and an inline `Media` image). It is sent as `{"type":"image","format":...,"data_base64":...}`, with the `format` the policy's decisions fact names for the image's MIME type in `asset_formats` (the built-in OpenRouter fact: `image/png` is `png`, `image/jpeg` is `jpg`, the names the service's page lists). A fact without `asset_formats`, or without the type, refuses the asset. The `state` or a question's guidance then names the image by writing its key: the models that read an asset take the key as a whole string at the top level of an array `state`, and Jev and Microsoft-Decision-1.1 also take it inside longer text and in nested `state`, `instructions` and `criteria`. The SDK writes no references and does not read the text, so it does not check that a key is referred to: the service refuses a request with an asset that nothing refers to. Pick keys that cannot occur in your text by accident, such as a UUID per image. A key is a non-empty UTF-8 string, unique in the list, and the service's page states no other rule. An asset is refused before any I/O when it is not an inline image (`request.decisions.asset_unsupported`), when its type has no format in the fact (WebP and GIF under the built-in policy), when its bytes or size do not pass the gateway's image admission, and at OpenAI, whose request has no such member (`request.decisions.assets_unsupported`). `assets` is no extension member: the typed member is the only way, since the endpoint's owned members include it, so `Request::extensions` refuses it and a policy whose `options` name it is refused when the policy loads. The per-model limits (the images a request may hold, their size, which models read assets) are the service's and are not checked here. An asset costs input tokens like an image in `state`: the bound and the estimate state no quantity for it beyond `input`, the input limit.

  `decisions::Result` has the answers in order. Each has a name and a kind (none for a refusal), with the probability, choice, score, confidence and per-option probabilities the provider gave, and the raw answer, which holds a box's edges or a score's legend. It also has the generation id, the OpenRouter provider, usage (OpenRouter's cost in `provider_cost`) and the served model.
- **Embeddings.** `embeddings::Request` embeds `inputs`. Each input is text, media, or both:
  - OpenAI takes text only.
  - OpenRouter takes images as content lists.
  - Google `gemini-embedding-2` takes inline or uploaded media of any kind, through `models/{model}:batchEmbedContents`.

  `dimensions` shortens the vectors. `task` is Google's `taskType` or OpenRouter's `input_type`. `embeddings::Result` has one `std::vector<float>` per input, in input order. A response with more or fewer vectors than inputs, or an `index` that repeats or names no input, fails as `ProtocolCorrupt` (`embeddings.vectors.count_mismatch`, `embeddings.vector.index_invalid`).
- **Rerank.** `rerank::Request` (OpenRouter `/api/v1/rerank`) ranks `documents` against a `query`, optionally only the `top` few. `rerank::Result` lists each document's request index and relevance, most relevant first, with the provider and its cost. It holds as many results as the call asked for (`top`, or every document), each document once; a response that does not fails as `ProtocolCorrupt` (`rerank.results.count_mismatch`, `rerank.result.index_invalid`). The providers list the results most relevant first; the result is sorted by relevance in any case, results of equal relevance keeping the provider's order, and the response document in `raw_events` keeps the provider's own order.
- **Speech.** `speech::Request` (OpenAI `/v1/audio/speech`, OpenRouter `/api/v1/audio/speech`) has the model, the text, the voice, and optional `instructions`, `format` (`mp3`, `wav`, `opus`, `pcm`) and `speed`. The response body is the audio. `speech::Result` holds it as inline `Media`, with the MIME type the response named. OpenRouter adds its generation id (`X-Generation-Id`). `raw_events` records the body's type, size and SHA-256, never the bytes.
  - **OpenAI lists speech models for removal.** OpenAI's [deprecations page](https://developers.openai.com/api/docs/deprecations) lists `tts-1`, `tts-1-hd` and the `gpt-4o-mini-tts` snapshots as removed on January 6, 2027, and names `gpt-realtime-2.1-mini` through the Realtime API as the replacement; it names no model for `/v1/audio/speech`. A caller that needs OpenAI speech after that date can use a [realtime session](#realtime-sessions) with an audio answer. The endpoint and its codec stay: the SDK holds no list of speech models, and OpenRouter has its own.
- **Transcription.** `transcription::Request` turns `audio` into text, with an optional `language`, and on OpenAI a `prompt`.
  - OpenAI (`/v1/audio/transcriptions`) takes the audio inline, as a multipart upload. Options become form fields, and an array is sent as repeated `name[]` fields. The response is `json` unless the option `response_format` names `verbose_json`, which is the only form that reports the spoken language and the audio's length and the only one that takes `timestamp_granularities` (the words or segments stay in the response document in `raw_events`). Asking for `timestamp_granularities` asks for `verbose_json`; naming `json` with them is refused (`request.transcription.timestamps_need_verbose`). Which models answer `verbose_json` is the provider's to say.
  - OpenRouter (`/api/v1/audio/transcriptions`) takes the audio inline or by URL, as `input_audio`.

  A transcription fact lists the audio its endpoint takes (`accepted_audio`): each MIME type with the name the provider reads for it (the file's extension at OpenAI, `input_audio.format` at OpenRouter), and optionally the largest size. OpenAI's fact lists mp3, mpeg, mpga, mp4, m4a, wav, webm, ogg and flac and allows 25 MiB, in place of the chat family's three types and 10 MiB. The request limit then holds what surrounds the audio, so a 25 MiB upload needs no larger `request_bytes`. A fact without `input_audio` admits audio as the descriptor's chat media policy does.

  `transcription::Result` has the text, the language and the audio's length when the provider reports them, and usage with OpenRouter's cost. The usage also records that length in whole seconds, rounded up, as `extra["seconds"]` (`transcription::seconds_counter`), the larger of `duration` and `usage.seconds` when both give a count, else the one that does (a negative number, or one past 64 bits, gives none); a response without a length records none, and so does a length at or above 2^53 seconds that is not an integer, which a double may hold below its value. With `translate`, OpenAI's `/v1/audio/translations` returns English text instead; it takes no language.

  OpenAI's [deprecations page](https://developers.openai.com/api/docs/deprecations) lists `whisper-1`, `gpt-4o-transcribe`, `gpt-4o-mini-transcribe`, `gpt-4o-transcribe-diarize` and `/v1/audio/translations` as removed on February 26, 2027, and names `gpt-live-transcribe` or `gpt-transcribe` as the replacement of the models, and `v1/realtime/translations` as that of the translations endpoint. On 2026-10-22 `gpt-transcribe` answered `/v1/audio/transcriptions` and reported the audio's length in `usage.seconds`, and `gpt-live-transcribe` answered it with HTTP 404 and worked in a [realtime transcription session](#realtime-sessions); OpenAI's [transcription guide](https://developers.openai.com/api/docs/guides/transcription) pairs `gpt-transcribe` with file transcription and `gpt-live-transcribe` with Realtime transcription. For live simultaneous translation over `/v1/realtime/translations`, use `realtime::Endpoint::OpenAITranslations` (with `Setup::target_language`, `noise_reduction`, and `output_speed`), and mint ephemeral browser/client tokens via `sp::realtime_translations::CreateClientSecret` (`POST /v1/realtime/translations/client_secrets`). The ephemeral secret value is returned solely in `ClientSecret::value` (`Completion::secret`) and redacted via `token_sha256` in raw events.
- **Moderation.** `moderation::Request` (OpenAI `/v1/moderations`) checks text and images. `moderation::Result` has one verdict per input: whether it is flagged, and each category with its score. It is free, so its fact does not set `charge_on_accept`.
- **Video jobs.** `videos::Request` supports OpenRouter `/api/v1/videos` (JSON, inline or URL reference images, `duration`, `aspect_ratio`, `resolution`, `size`, `audio`) and OpenAI `/v1/videos` (`multipart/form-data`, `seconds` from `duration`, `size`, and at most one inline `input_reference` image; OpenRouter-only fields `aspect_ratio`, `resolution`, and `audio` are refused). OpenAI also provides `videos::List` (`GET /v1/videos`), `videos::Delete` (`DELETE /v1/videos/{id}`), and `videos::Remix` (`POST /v1/videos/{id}/remix`, billed as `unpriced`). The provider answers at once with a `jobs::State` and makes the video later. A state has:
  - the job's `Handle`: the endpoint, the origin, the provider's id and the model;
  - a `Status` (`Pending`, `Running`, `Completed`, `Failed`, `Cancelled`, `Expired`, or `Unknown` for a word the SDK does not know) and the provider's own word;
  - once the job finishes, the number of outputs (`1` on OpenAI `Completed`), when they expire, the generation id and the cost; on OpenAI also optional `progress` (`0..100`), `created_at`, `completed_at`, `seconds`, `size`, and `remixed_from_video_id`.

  The handle is a plain value. Journal it; `jobs::Poll{handle}` reads the job's state again, also after a restart. A handle reaches only the origin that started its job, and a poll's answer must name the job it asked about: another id fails as `ProtocolCorrupt` (`jobs.state.id_mismatch`) and never replaces the handle's.

  `jobs::Download{handle, index, path, max_bytes, variant}` fetches one output (on OpenRouter `?index=<index>`; on OpenAI `index` must be `0`, `?index=` is omitted, and optional `variant` selects `video`, `thumbnail`, or `spritesheet`):
  - With `path`, the runtime writes the body to `<path>.part` as it arrives, at most `max_bytes` (4 GiB by default), and renames it to `path` once the body is whole and the decoder has accepted it. Nothing touches `path` before then: a failed or refused download removes its partial copy and leaves the file that was at `path`. The client's response limit does not apply. `jobs::Content` has the path, the size, the SHA-256 and the content type.
  - Without `path`, the body is held in memory under the response limit (16 MiB by default), and `jobs::Content` holds it as inline `Media`.
  - A job's output is media, and only a 200 carries it. A JSON or text body in its place is the provider's answer about the job, and is refused (`jobs.download.is_document`); so is any other status (`jobs.download.status`: a 202 says the output is not ready).

  A submit is charged once the provider accepts it. A poll and a download are never charged. They are reads, so the runtime retries their transient failures even when the retry policy accepts no duplicate billing risk.

```cpp
sp::runtime::Client router(sp::descriptor::presets::openrouter_chat(), api_key);
sp::videos::Request video{model, "A red fox trots across fresh snow"};
video.duration = 1;
video.resolution = "480p";
auto outcome = router.complete(video);
while (auto* state = std::get_if<sp::jobs::State>(&outcome)) {    // journal state->handle
  if (state->status == sp::jobs::Status::Completed) {
    auto file = router.complete(sp::jobs::Download{state->handle, 0, "fox.mp4"});
    break;
  }
  if (state->status != sp::jobs::Status::Pending && state->status != sp::jobs::Status::Running) break;
  wait_a_little();
  outcome = router.complete(sp::jobs::Poll{state->handle});
}
```
- **Files.** OpenAI and Anthropic `/v1/files` and Google Files hold files a chat request can name ([D7](decisions/D7-files-batches.md)). Every provider's file is one `files::File`. It has:
  - the origin and id (OpenAI `file-…`, Anthropic `file_…`, Google `files/…`) and Google's URI;
  - the name, the MIME type and the size;
  - creation and expiry times in Unix seconds, and a `State`;
  - OpenAI's purpose and Anthropic's `downloadable`;
  - Google's SHA-256 of the content, and `uploaded_sha256`, the lower-case hex SHA-256 of the file's bytes a `files::Upload` sent: the bytes in memory, or the file slice as the transport read it. It is empty for a file a get or a listing returns, and for the file a chunked upload (OpenAI Uploads, Google's resumable upload) completes, whose bytes no single call sent;
  - the provider's object.

  The calls are these:
  - `files::Upload` sends a whole file in one request: multipart form data at OpenAI and Anthropic, Google's multipart upload. Its `Source` is bytes in memory, held to the request limit (16 MiB by default), or a slice of a local file: a path, an offset, a size and an optional SHA-256. The transport reads a slice while it sends it. It checks the file's length first and hashes the slice on the way. With a SHA-256, it holds back the slice's last bytes until the digest matches, so a file changed since it was hashed never reaches the provider whole. Such a failure is `InvalidRequest` with the reason `transport.upload.source`. OpenAI needs a `purpose` and takes `expires_after` seconds; the others take neither.
  - `files::Get` and `files::Delete` take the id. At Google the id may also be the file's URI at the origin, as a result delivered by URI names it (`…/v1beta/files/<id>:download?alt=media`); a URI at another origin is refused. `files::List` returns a `files::Page`; pass its `next` as the following request's `after` (OpenAI can filter by purpose).
  - `files::Download` fetches content like `jobs::Download`, to a file or to memory. Providers serve only the content of files they made: OpenAI batch output, Anthropic files a tool wrote, Google generated media. A file's content is a document of any type, text, CSV, JSON and Markdown included, so compare `Content::content_type` with `File::mime` when a wrong type matters. Only a 200 carries the content; an error status is an error and any other status is refused (`jobs.download.status`).

  - A large file goes in parts, one call per step: `files::Start`, then `files::Part`s, each answering with a `files::Progress` (the advanced `Session`, and the `File` once it is whole).
    - OpenAI Uploads: parts of at most the fact's `max_part_bytes` (64 MiB), then `files::Complete`.
    - Google's resumable upload: every chunk before the last is a multiple of the session's `granularity` (8 MiB), and the last one completes the file. If a chunk's answer is lost, `files::Query` reads how many bytes Google holds.
    - `files::Cancel` drops an unfinished upload.

    A part given as a slice of a local file reads the file from where the upload stands: the slice's `offset` is `Session::sent`, and any other is refused (`request.files.part_offset_mismatch`). To send other bytes, pass them in memory.

    The session is a plain value to journal between steps. Google's upload URL lets anyone write the file without the API key, so keep the session as private as a credential. A step's `model()` and the raw events of its answer name the session by `url_sha256`, never by the URL, so a journal keyed by family, model and body holds no credential. A result restored from raw events types without `Session::url`; the host keeps the URL with the session. A URL is accepted only under the origin's `/upload/` path, by names (no `.`, `..`, empty or encoded segment): `files::upload_url` checks one the way the encoder does. A file, batch, upload or job id of `.` or `..` is refused, as it would move the request to another path.
  - **OpenRouter** (`https://openrouter.ai/api/v1/files`; [guide](https://openrouter.ai/docs/guides/features/files-api)). `files::Upload` sends the file alone in the multipart field `file` (no `purpose`, no `expires_after`: both are refused), the type being read by the service from the content. The fact's file limit (100 MiB) and name rules (1 to 255 bytes, folders with `/`, none of `< > : " | ? * \`) are checked before sending; an empty file is refused. A file's ids start with `or_file_`. `files::List` pages by `cursor`: pass `Page::next` as `after`, which is sent as `cursor` (`limit` is the page size; the service takes 1 to 1000 and answers a value outside it). A page that says `has_more` without a `cursor` is a protocol failure. The uploaded file's `downloadable` is false, and `files::Download` of it is the service's error (400): only files a model made can be downloaded. No chunked upload exists, and `workspace_id` and `provider` are not sent. The service names the shape of its answers (`_shape`); another shape than its own is a protocol failure. `File::shape` names the shape of the fact that held a file.
  `files::media(file, origin, now)` makes the `Media::file` reference a chat request names: Google's URI, or the OpenAI or Anthropic id, with the MIME type. It refuses a file of another origin, an OpenRouter file (no form in which a request names it is documented; it decides by `File::shape`, which every decoder sets, so a host that builds a `File` itself sets `shape` to the shape of the fact that holds it), one not yet active (Google processes video first), and one that has expired. None of these calls is charged. An upload is not sent again once it may have reached the provider, unless the retry policy accepts duplicate risk; a read is retried.

```cpp
sp::runtime::Client claude(sp::descriptor::presets::anthropic_messages(), api_key);
sp::files::Upload upload{{nullptr, {"/data/report.pdf", 0, size, sha256_hex}}, "report.pdf", "application/pdf"};
auto uploaded = claude.complete(upload);
if (auto* file = std::get_if<sp::files::File>(&uploaded)) {
  auto reference = sp::files::media(*file, "https://api.anthropic.com", unix_now());
  // put std::get<sp::Media>(reference) in a user message, beside its text
}
```
- **Search stores.** OpenAI vector stores (`/v1/vector_stores`) and Google file search stores (`/v1beta/fileSearchStores`) hold the files a chat request searches with Responses `FileSearchTool` or the Gemini file search tool ([D7](decisions/D7-files-batches.md), "Resources"). Each call resolves from the policy's `stores` fact by an operation id, so a caller names ids and typed members, never a path or a header. `stores::operation(shape, request)` names the operation, and `stores::shape(descriptor)` the fact's shape.
  - **Stores.** `stores::Create` (OpenAI: `name`, `description`, `file_ids` to index at once, `expires_after_days` after the store was last active, `metadata`, `chunking_strategy`; Google: `name` as `displayName`, `embedding_model`), `stores::Get`, `stores::List` (a `stores::Page`; pass `next` as the following `after`), `stores::Update` (OpenAI: `name`, `expires_after_days`, `metadata`) and `stores::Delete` (Google `force` deletes the store's documents with it). A `stores::Store` holds the origin and id (OpenAI `vs_…`, Google `fileSearchStores/…`), the name, OpenAI's status (`Completed` once ready, `Expired`), the counts of files by state (Google: active as `completed`, pending as `in_progress`, failed; no total), the bytes used, OpenAI's expiry days and `expires_at`, the creation time, and the provider's object in `raw`.
  - **Files of a store.** OpenAI: `stores::AddFile` indexes a Files API file with optional `attributes` and `chunking_strategy`; `stores::GetFile`, `stores::ListFiles` (by `filter` status, or the files of one file batch with `batch`), `stores::UpdateFile` (replaces the attributes; null clears them), `stores::DeleteFile` (the file stays in Files) and `stores::FileContent` (the parsed text, a `stores::Content` of parts and `has_more`; no request member asks for the following page, so the provider's `next_page` stays in `raw`). Google: the documents of a store, with `GetFile`, `ListFiles` and `DeleteFile` (`force` deletes its chunks), named `<store>/documents/<id>`. A `stores::StoreFile` holds the id, the store, the status in the shape's own words (OpenAI `completed`, `in_progress`, `failed`, `cancelled`; Google's `STATE_ACTIVE` is `Completed`, `STATE_PENDING` `InProgress`, `STATE_FAILED` `Failed`; any other word is `Unknown`, kept in `raw_status`), OpenAI's `last_error`, the attributes (Google `customMetadata`), the bytes, and the provider's object.
  - **Work that ends later** is a `stores::Batch` whose `handle` (origin, shape, store, id) a host journals and polls with `stores::Poll`, as a `jobs::Handle`: an OpenAI file batch (`stores::CreateBatch` with `file_ids` and shared members, or the provider's `files` array; `stores::Cancel` stops it), or the operation a Google `stores::Import` of a Files API file (`files/…`, with `custom_metadata` and `chunking_config`) starts. An OpenAI poll's or cancel's `model()` is `<store>/<batch>`, and an answer about another store or batch is refused (`stores.batch.id_required`); one that omits `vector_store_id` is in the store the call named. Its `status` is `Running` until the provider ends it; a Google operation is `Completed` with the `document` it made once `done`, or `Failed` with its `error`. Google names that document by its id alone; `document` is then `<store>/documents/<id>`, the name `GetFile` and `DeleteFile` take, and a name under another store is refused.
  - **Search.** OpenAI `stores::Search`: one query or several, none empty; `max_num_results` from 1 to the fact's `max_results` (50; a custom stores fact that states none has the embedded policy's for its shape); the provider's `filters` (a comparison or compound filter on attributes) and `ranking_options`; `rewrite_query`. A `stores::SearchPage` holds each result's file id, filename, score, attributes and text parts, and the queries the provider searched. Google stores are searched from a chat request only.
  - **Refused before anything is sent.** An id of `.` or `..`, or one that is not a path segment; a Google store that is not `fileSearchStores/<name>` (a URL included), a document or operation not under the store the call names; a handle of another origin or shape (`request.stores.handle_origin_mismatch`); an empty query (`request.stores.query_empty`); `max_num_results` out of range (`request.stores.results_invalid`); a provider object of the wrong kind (`request.stores.object_invalid`). An operation or member the shape does not have (a Google search, an OpenAI import, an OpenAI `force`) is `Unsupported`, and so is an origin without a `stores` fact.
  - **Money.** OpenAI bills a store's storage per GB per day, and Google the embeddings of indexing a file; neither fee is per request. The built-in policy states `unpriced` for the calls that may store or index (OpenAI `create`, which may name files to index, `search`, `file_add` and `batch_create`; Google `import`): `runtime::worst_case_cost` and `endpoint_worst_case_cost` give them no total (`Unmodeled`, subject `stores/<operation>`, detail `pricing::unpriced_detail`) and `pricing::endpoint_estimate` none (`unpriced`), never a total of zero. Such a call is not sent again once it may have reached the provider, since a second create or index makes another store or bills the indexing again. A get, a listing, a deletion, a poll, a cancel, a content read, an OpenAI `update` and `file_update` (metadata, expiry and attributes only) and a Google `create` (which indexes nothing) are `none`: exactly zero, and retried as reads. `unpriced` is admitted on a stores fact only; on another fact it is refused at `/endpoints/billing`. A chat request that searches a store is billed by its own usage and tool fees, as before.

```cpp
sp::runtime::Client openai(sp::descriptor::presets::openai_responses(), api_key);
auto store = openai.complete(sp::stores::Create{"Support FAQ"});
auto& made = std::get<sp::stores::Store>(store);
openai.complete(sp::stores::AddFile{made.id, uploaded_file_id, attributes});
auto found = openai.complete(sp::stores::Search{made.id, {"What is the return policy?"}, 5});
```
- **Skills (OpenAI).** `/v1/skills` manages versioned agent skill bundles (`SKILL.md` + supporting files or `.zip`) via `sp::skills`: `Create` (single zip in memory or `FileSlice`, or multi-file `files[]` upload in memory), `Get`, `List` (`limit`, `after`, `order`), `Update` (`default_version`), `Delete`, `DownloadContent` (`/v1/skills/{id}/content`), plus version operations `CreateVersion` (with optional `set_default`), `GetVersion`, `ListVersions`, `DeleteVersion`, and `DownloadVersionContent`. All operations have billing `None`.
- **Containers (OpenAI).** `/v1/containers` manages hosted sandbox containers and their files via `sp::containers`: `Create` (`name`, `file_ids`, `expires_after` with `last_active_at` anchor, `memory_limit`, `network_policy` with optional `domain_secrets`, `skills`, `inline_skills`), `Get`, `List` (`limit`, `after`, `order`, `name`), `Delete` (accepting JSON `deleted: true` or HTTP `204`), `CreateFile` (JSON `file_id` reference or multipart file upload, mutually exclusive), `GetFile`, `ListFiles`, `DeleteFile`, and `DownloadFileContent`. Container creation is `charge_on_accept: true` with billing `Unpriced`; reads, file operations, and deletes have billing `None`.
- **Conversations (OpenAI).** `/v1/conversations` manages server-side conversation state and items via `sp::conversations`: `Create` (optional `metadata` up to 16 entries and optional `items` objects), `Get`, `Update` (`metadata`), `Delete`, `CreateItems` (required `items` array with optional repeated `include` query parameters), `GetItem` (optional `include`), `ListItems` (`limit`, `after`, `order`, repeated `include`), and `DeleteItem` (returns the updated `Conversation` object). All operations have billing `None`.
- **Voices & Voice Consents (OpenAI).** `/v1/audio/voices` and `/v1/audio/voice_consents` manage custom voices and speaker consent recordings via `sp::voices`: `Create` (`Mode::AudioSample` multipart upload with `type="audio_sample"`, `name`, `consent`, and `audio_sample` from memory or `FileSlice`; or `Mode::Prompt` JSON with `type="prompt"`, `name`, `prompt`, optional `model`, and optional `script_hint` up to 2,000 Unicode codepoints), `Get`, `List` (`limit`, `after`), `Delete`, `CreateConsent` (multipart `name`, BCP 47 `language`, and `recording`), `GetConsent`, `ListConsents`, `UpdateConsent` (`name`), and `DeleteConsent`. `VoiceConsent::name` prefers `"name"` and falls back to `"label"`. All operations have billing `None`.
- **Batches.** OpenAI `/v1/batches`, Anthropic `/v1/messages/batches`, Google `batchGenerateContent` and OpenRouter `/api/v1/batches` run many chat requests later, at a discount ([D7](decisions/D7-files-batches.md)).
  - Each `batches::Item` is a custom id (up to 64 letters, digits, `_` and `-`) and the family request the host would otherwise send: Chat, Messages, Responses or Generate.
  - Anthropic and Google take the items inline in `batches::Submit`. A Google batch runs one model, which every item names. An Anthropic item cannot need a beta header of its own.
  - OpenAI reads them from a file: `batches::jsonl(family, items)` writes it for the Chat or Responses descriptor. Upload it with `files::Upload` and purpose `batch`, then submit its id and the path its lines call (`/v1/responses`), any path a descriptor may have (`descriptor::valid_path`). Each line calls the path of the descriptor that wrote it, with the item's model in place of `{model}`.
  - A submit is charge-on-accept. `batches::Batch` is a plain value to journal: the id, a `jobs::Status` (`Completed` once the provider ended the batch), the provider's word, request counts, OpenAI's usage, and where the results are. `batches::Get` polls it, `Cancel` stops it, and `Delete` removes an ended one (Anthropic, Google).
  - `batches::Results` downloads the results as JSONL, to a file or to memory: OpenAI's output file (with `errors`, its error file), Anthropic's results, Google's responses file. Google's inline results come with the batch: `batches::inline_lines`.
  - `batches::decode(family, original, line)` turns one line into the outcome `original` would have had, through the family codec, so the result is the same `Completion` a direct call returns. `batches::custom_id(line)` finds the request a line answers. A request the provider failed, cancelled or let expire is a `Failure` (`batches.line.failed`, `Cancelled`, `DeadlineExceeded`) with the provider's line in its raw events.
  - **OpenRouter.** The items go inline, one model and one family per batch: the client's family (Chat, Responses or Messages), sent under the batch `endpoint` the policy's `items.paths` names for it (`/v1/chat/completions`, `/v1/responses`, `/v1/messages`). The batch's own members come first and `requests` last, as the gateway reads them. `Submit::extensions` takes what the fact's `options` admit: `callback_url` and `provider` with `only` and `allow_fallbacks` only, so `order`, `sort` and `zdr` are refused (`request.batches.options_invalid`). `callback_url` is an https URL without credentials (`request.batches.callback_invalid`). Before anything is sent the encoder refuses a request of another family (`item_family`), a second model (`model_mismatch`), a model variant the policy refuses (`:online`, the provider sorts `:nitro` and `:floor`, and `:batch` itself, since the batch path takes the base model: `item_variant`), a hosted tool the batch path does not run (`openrouter:web_search`, `openrouter:image_generation`, `image_generation`: `item_tool`), an item's own `provider` (`item_routing`: it does not route the batch), fallback `models` (`item_fallbacks`), a refused plugin (`web`, `item_plugin`), image or audio output (`modalities`, `audio`, `image_config`: `item_output`), and media the fact's `items.media` does not admit, in a Chat request's typed `messages` as in its `canonical_messages` (`item_media`: only image and document URLs; base64 images, inline files, audio and video are refused). There is no cancel (`request.batches.cancel_unsupported`); `Delete` removes a finished batch, and `batches::List{limit, after}` pages through the workspace's batches, newest first, without their results (`Page::next` is the cursor; a page that says more follow without a `last_id` fails, `batches.page.cursor_missing`). The account's settings can refuse a batch outright: a key under a guardrail with Sensitive Info or prompt-injection rules gets HTTP 403 ("Batch is not available under a guardrail ..."), which the submit returns as the provider's error (`Failure`, `http_status` 403), with nothing charged. The statuses are `validating` (Pending), `in_progress`, `finalizing`, `cancelling` (Running), `completed`, `failed`, `expired` and `cancelled`; any other is Unknown with the word in `raw_status`. `Batch::usage` holds the batch's counters and, in `provider_cost`, `usage.cost`, what OpenRouter charged for the whole batch (with BYOK, `is_byok` and the provider's estimate `cost_details.upstream_inference_cost` as `upstream_total`); its stage is `Final` once the batch ended and `Partial` before. The results come inline in the batch (`results_ready`), in no particular order: `batches::results(family, batch, items)` decodes each against the item of its custom id, and refuses a `family` other than the one the batch's `endpoint` names (`batches.results.family`) and a result of no item or of one item twice (`batches.results.custom_id`). A `callback_url` is a hint to poll: the SDK verifies no OpenRouter webhook, so fetch the batch with `Get` when one arrives.
- **[Token counting](#count-input-tokens).** Use `tokens::GooglePrompt` for Gemini contents or `tokens::Count{request}` for a Generate, Responses or Messages request. Both return the provider's input count without generating a reply.
- **Generation statistics.** `generations::Get{id}` (OpenRouter `/api/v1/generation`) returns what OpenRouter recorded about a generation, by the id its answer carried: the model and provider that served it, the provider's own token counts and the cost in `usage`, OpenRouter's normalized counts, the latency and generation time, the finish reasons, and whether it streamed or was cancelled. The statistics appear some seconds after the generation; until then the get fails as `NotFound`, which a host retries later.
- **Models.** The catalogue refresh already lists the models of every provider (see [refreshing the catalogue](#refreshing-the-catalogue-from-provider-listings)); there is no separate models call.
- **Background interactions as jobs.** An Interactions request with `background` (and `store`) answers at once with a `StopKind::Pending` result and keeps its chat lifecycle. `<codecs/interaction_jobs.h>` reads that lifecycle in the job vocabulary:
  - `jobs::from_interaction(descriptor, completion)` gives its `jobs::Handle` (endpoint `interactions`);
  - `jobs::interaction_poll(handle)` gives the Get request that polls it. Run it buffered, as every lifecycle request.
  - `jobs::interaction_state(descriptor, outcome)` reads an outcome as a `jobs::State`: Pending while queued, Running while in progress, Unknown for a status the SDK does not know (an `Unknown` stop other than `cancelled`; `raw_status` keeps the status), Completed once it stopped otherwise, and Cancelled or Failed when the interaction ended that way.

  The polled outcome is still the chat outcome, with its native replay.
- **Webhooks.** `webhooks::verify(secret, headers, body, now)` checks a signed event a provider posted to the host's server. It does no I/O and keeps no state.
  - OpenAI signs with the Standard Webhooks scheme: the `webhook-id`, `webhook-timestamp` and `webhook-signature` headers, and an HMAC-SHA256 of `id.timestamp.body` under the `whsec_` secret. Header names match in any case. Several signatures may be listed, as during a secret rotation.
  - The timestamp must be within `tolerance` seconds of `now` (300 by default).
  - The result is a `webhooks::Event`: the delivery id, the event's id, type and time, and `data.id` as its subject (a batch or a response).
  - The delivery id is the same for every retry, so the host refuses a replay by remembering the ids it handled.
  - An OpenRouter `callback_url` is not signed. Treat it as a hint to poll the job.
- **Policy facts.** The descriptor policy's `endpoints` list admits each endpoint at its origins. A fact has these members:
  - `endpoint` (`images`);
  - `shape`, the codec's wire (`openai`, `openrouter`);
  - `paths`, the path of each operation (`generate`, `edit`; a job's `submit`, `poll` and `download`);
  - an `options` schema for the members a request may add (OpenAI `moderation`, OpenRouter `aspect_ratio`, `seed`, `provider`), never a member the codec writes;
  - `auth` (`bearer`, `x-api-key`, `x-goog-api-key`), the [credential scheme](#credential-schemes) of its calls, whatever the descriptor's `connection.auth` states;
  - `charge_on_accept`;
  - `headers`, literal headers every call sends (Anthropic's `anthropic-version`). A header the descriptor sets wins, and a fact cannot name a credential or content header;
  - `keep`, for an operation that takes a chat request's body (token counting), the members of that body it keeps;
  - `max_response_bytes`, the size a buffered response of the endpoint may reach where that is above the client's `Limits::max_response_bytes` (the built-in policy sets 48 MiB for images and speech, whose responses hold a whole image or recording). The client's limit still applies where it is higher, and the runtime policy's admission ceiling bounds both. A response over its bound fails as `ResourceLimit` with the reason `runtime.response.limit`; an error answer over `max_error_bytes`, with `runtime.error_body.limit`;
  - `accepted_audio`, on a transcription fact, the audio it takes (see Transcription);
  - `asset_formats`, on an OpenRouter decisions fact, the image MIME types (lowercase essences) its `assets` member takes, each with the format name it is sent under (lowercase letters and digits, at most 16 characters);
  - `max_part_bytes`, on a files fact, the largest part of a chunked upload (64 MiB at OpenAI);
  - `max_file_bytes`, on a files fact, the largest file one upload sends (100 MiB at OpenRouter), and `file_names`, the rules for the name of an uploaded file: `max_bytes` (1 to 255), `folders` (whether `/` makes a path of names, none of them empty, `.` or `..`, the name neither starting nor ending with `/`; without it `/` is forbidden) and `forbidden`, a string of printable ASCII characters the name may not hold (OpenRouter: `< > : " | ? * \`). The encoder's own checks (no control character, quote or backslash) still apply;
  - `max_results`, on a stores fact, the most results one search may ask for (50 at OpenAI). A stores fact without it has the embedded policy's for its shape, and the content digest covers the value it takes; a shape the embedded policy bounds nowhere has no bound;
  - `billing`, whether the provider bills each operation: `none` (it does not), `model` (the call bills the model its request names, by that model's catalogue entry), `carried` (a batch submit, which bills the chat requests it carries) or `unpriced` (the provider bills what the call starts by a fee that is not per request, such as a store's storage or the embeddings of indexing; such a call has no bound and no estimate). A string states one value for every call of the endpoint, the steps of Google's resumable upload included, which have no operation of their own; an object states one per operation, `{"submit":"model","poll":"none","download":"none"}`, and must name every operation of `paths`. Its keys are operations of the fact's shape. `carried` is admitted only for a batch submit, `unpriced` only on a stores fact, and `model` only for an operation whose request names a model (images, decisions, embeddings, rerank, moderation, speech, transcription, a video submit, token counting, a realtime connection). A fact with `charge_on_accept` must bill at least one operation (`model`, `carried` or `unpriced`). Without `billing` the policy states nothing, and every operation reads as `Unstated`, never as not billed;
  - `carried_tier`, with `carried` billing only and then required: the catalogue tier the carried requests are priced under (`batch`);
  - `max_items`, on an Anthropic or Google batch fact, the most requests one batch carries ([provider limits](#provider-limits-in-the-policy)).
  - `output_cap`, on a realtime fact, the property of `options` that caps a response's output tokens ([realtime sessions](#realtime-sessions)).

  The built-in policy admits images, decisions and embeddings at `https://api.openai.com` and `https://openrouter.ai`, and also these:
  - embeddings at `https://generativelanguage.googleapis.com`;
  - rerank at OpenRouter;
  - moderation at OpenAI;
  - speech and transcription at OpenAI and OpenRouter;
  - video jobs at OpenRouter;
  - files, batches and token counting at OpenAI, Anthropic and Google;
  - search stores at OpenAI and Google.

  A path may hold `{model}`, which the request's model fills through `descriptor::model_path`, as a descriptor's path is filled: a model that is not a name of letters, digits, `-`, `.` and `_`, is `.`, holds `..` or makes the path longer than 2048 bytes is refused before anything is sent (`InvalidRequest`, reasons `request.tokens.model_path`, `request.embeddings.model_path` and `request.batches.model_path`). A job's path holds `{id}`, which the handle's id fills. An origin without a fact is `Unsupported` at prepare, with no I/O.
- **Money.** A call whose fact sets `charge_on_accept` is attempted again only when it provably never reached the provider, or when the provider refused it before accepting it with a complete 429 or 503 answer. That needs retry enabled, not the duplicate-billing opt-in, and a refused call's `retry_safety` is `RejectedBeforeOutput`. Any other failure after the request may have arrived is reported after one attempt, even when the retry policy allows duplicate billing risk.

  Before a host sends an endpoint call, it can ask what the call bills by instead of restating it. `PreparedRequest::endpoint_facts()` (`<core/endpoint_facts.h>`) holds the policy fact and operation the call reaches, `billing` (`descriptor::EndpointBilling`: `None`, `Model`, `Carried`, `Unpriced`, or `Unstated` when the policy does not say), for a `Carried` call (a batch submit) the tier its requests are priced under in `carried_tier`, the model the request names (empty for a file, batch or generation read; the job's model for a poll and a download), and the client's family, origin and whether that origin is a routing gateway. For an operation that bills its model the facts also hold the quantities and dimensions of the request ([the bound of a prepared endpoint call](#the-bound-of-a-prepared-endpoint-call)). `runtime::worst_case_cost(prepared)` then holds exactly zero for a call the policy states is not billed, a bound from those quantities and the catalogue's prices for a call that bills its model, a bound from the requests an inline batch submit carries, and no total otherwise ([worst-case cost](#worst-case-cost-of-a-prepared-request)): `Billing` when the policy does not state the operation's billing, `Unmodeled` for an `unpriced` operation (a search store's create or index) and for an OpenAI batch submit, whose requests `batch_worst_case_cost` bounds from the items of its uploaded file ([the bound of a batch](#the-bound-and-the-estimate-of-a-batch)). A host that admits a call only with a bound therefore sends the reads, the free calls and the billed calls its catalogue prices, and refuses an unstated call or prices it itself. `DescriptorPolicy::endpoint_billing(endpoint, origin, operation)` and `carried_tier(endpoint, origin)` answer the same from the policy alone. Once the call returns, `runtime::endpoint_estimate(facts, result, catalogue)` prices it from the same facts and what its result counted ([the estimate of an endpoint call](#the-estimate-of-an-endpoint-call)).

  The built-in policy states `none` for the calls this page says are not charged: moderation, token counting at the three providers, every file call, a job's poll and download, a batch's get, cancel, deletion and results, and generation statistics. It states `model` for images, decisions, embeddings, rerank, speech, transcription and the video submit, `carried` under the tier `batch` for the batch submit at the three providers, `model` for the realtime connection, and for the search stores `unpriced` on the calls that may store or index and `none` on the others (see Search stores). A custom policy states its own; one that leaves `billing` out leaves every operation `Unstated`.
- **Video.** OpenRouter's video models run as jobs (above). Veo is not ported: its preview models end on 2026-10-22. Use Gemini Omni through Interactions (`video_config`, background jobs).

On 2026-10-19 OpenAI `gpt-image-2` (low quality) generated an image and then edited it from a data URL, and OpenRouter `google/gemini-3.1-flash-lite-image` did the same with a reference image and `aspect_ratio`, reporting its cost. The same day `gpt-6-luna` and OpenRouter `typesafe/jev-1.13` each answered a predicate, a choice and a score about a support ticket. OpenRouter served a dated snapshot of the model and reported the cost. Embeddings from `text-embedding-3-small` (OpenAI, and through OpenRouter) and `gemini-embedding-2` (with an image input) put two related sentences closest. OpenRouter `cohere/rerank-v3.5` ranked the relevant document first, and `omni-moderation-latest` flagged a threat and passed a harmless sentence. `gpt-4o-mini-tts` spoke a sentence that `gpt-4o-mini-transcribe` transcribed back word for word. Through OpenRouter, `mistralai/voxtral-mini-tts-2603` and `openai/whisper-large-v3` did the same. OpenRouter `x-ai/grok-imagine-video-1.5-lite` made a one-second 480p video for 2 cents. The job was pending for about half a minute. Its download went to a file with the SHA-256 the result reported, and the same output downloaded to memory matched it. A download past its limit and an output index the job does not have both failed and left no file. Each provider took a note from memory and a 300 KB slice of a local file, reported the slice's digest, and refused the slice when its stated SHA-256 was wrong. Gets, listings with a next page, and deletions answered, and each provider served a file it had made (an OpenAI batch output, an Anthropic spreadsheet, a Google video) while refusing the content of an upload. `claude-haiku-4-5` and `gemini-3.5-flash-lite` read the uploaded slice through `files::media` and answered with the code word in it. A 9 MiB file went up in two parts through OpenAI Uploads and through Google's resumable upload. Google reported the SHA-256 of the whole file, a query after the first chunk returned its offset, and a cancelled session at each provider reported itself cancelled. Two-item batches ran at each provider through the runtime: Anthropic (`claude-haiku-4-5`, inline, ended in about two minutes, results downloaded), Google (`gemini-3.5-flash-lite`, inline results, under a minute and a half) and OpenAI (`gpt-5-nano` from an uploaded JSONL file, twenty seconds, output file downloaded). Every result line decoded through its request's family codec to the expected answer; the ended batches were deleted where the provider allows it, and an Anthropic batch was cancelled. Token counts matched the input each provider then reported for the same request: 25 at Anthropic, 20 at OpenAI and 15 at Google. A background interaction (`gemini-3.5-flash-lite`) answered `in_progress`; polled by its job handle, it reached `completed` with its answer, and was deleted.

### Count input tokens

Use the client for the model you intend to call. The count goes to a separate POST endpoint and returns `sp::tokens::Outcome`. Each call supports `complete` and `start(client.prepare(...))`. The [quickstart](../examples/README.md#count-input-tokens) also accepts `--count-tokens`.

| Client preset | Request | POST path |
| --- | --- | --- |
| `google_generate()` | `tokens::GooglePrompt` or `tokens::Count{gemini::Request}` | [`/v1beta/models/{model}:countTokens`](https://aistudio.google.com/api-reference/tokens/count-tokens) |
| `openai_responses()` | `tokens::Count{responses::Request}` | [`/v1/responses/input_tokens`](https://developers.openai.com/api/reference/resources/responses/subresources/input_tokens/methods/count) |
| `anthropic_messages()` | `tokens::Count{messages::Request}` | [`/v1/messages/count_tokens`](https://platform.claude.com/docs/en/build-with-claude/token-counting) |

```cpp
#include <runtime/client.h>
#include <iostream>

void count_prompt(std::string api_key) {
    sp::runtime::Client client(sp::descriptor::presets::google_generate(), std::move(api_key));
    auto prompt = sp::tokens::GooglePrompt::simple("gemini-2.5-flash", "What is the highest mountain in Africa?");
    auto outcome = client.complete(std::move(prompt));
    if (const auto* failure = std::get_if<sp::Failure>(&outcome)) {
        std::cerr << failure->error.safe_message << '\n';
        return;
    }
    const auto& count = std::get<sp::tokens::Result>(outcome);
    std::cout << count.input << " input tokens\n";
    for (const auto& [modality, tokens] : count.modalities)
        std::cout << modality << ' ' << tokens << '\n';
}
```

`GooglePrompt` sends only `contents`. Supply `GooglePrompt{model, messages}` for a conversation or add `sp::Media` to a user message's `parts`. The same history and media checks apply as for Generate. To include system instructions, tools and generation settings, pass the original `gemini::Request` to `tokens::Count`. The Gemini API receives a single `generateContentRequest` containing that request and its model. Each provider's `tokens` policy selects the accepted members through `keep`.

```cpp
auto request = sp::gemini::Request::simple("gemini-2.5-flash", "Hello", 128, "Reply in French.");
auto full = google_client.complete(sp::tokens::Count{request});
auto openai = responses_client.complete(
    sp::tokens::Count{sp::responses::Request::simple("gpt-5-nano", "Hello")});
auto anthropic = messages_client.complete(
    sp::tokens::Count{sp::messages::Request::simple("claude-haiku-4-5", "Hello")});
```

`input` is the total. Google's `cached` and per-modality counts describe parts of that total. Google Cloud may also report `billable_characters` separately. Missing optional counters stay unset. [Google's multimodal counts](https://docs.cloud.google.com/gemini/platform/models/capabilities/get-token-count) are estimates that can differ from the usage reported after generation.

#### Google Cloud publisher models

For [express mode](https://docs.cloud.google.com/gemini-enterprise-agent-platform/reference/express-mode/rest/v1/publishers.models/countTokens), set `PresetOptions::base_url` to `https://aiplatform.googleapis.com` and pass the options to `google_generate`. The built-in `vertex` token endpoint uses an express mode key and `/v1/publishers/google/models/{model}:countTokens`. It sends the accepted fields at the top level.

For a [regional deployment](https://docs.cloud.google.com/gemini/platform/models/capabilities/get-token-count#gemini-get-token-count-samples-drest), add an entry like this to the `endpoints` array in your copy of the descriptor policy. Replace the project and location before loading the policy.

```json
{
  "endpoint": "tokens",
  "shape": "vertex",
  "origins": ["https://us-central1-aiplatform.googleapis.com"],
  "paths": {"count": "/v1/projects/example/locations/us-central1/publishers/google/models/{model}:countTokens"},
  "auth": "bearer",
  "billing": "none",
  "keep": ["contents", "systemInstruction", "tools", "generationConfig"]
}
```

Use the loaded snapshot as `PresetOptions::policy` and the same regional origin as `base_url`. Pass the current OAuth access token as the client credential without the `Bearer ` prefix. The host obtains and refreshes the token. These Cloud routes apply to counting only.

## Realtime sessions

A realtime session is a full-duplex WebSocket conversation (decision [D8](decisions/D8-realtime-sessions.md)): Google Live (`BidiGenerateContent`) and OpenAI Realtime (`/v1/realtime`). `<codecs/realtime.h>` holds the provider-neutral setup, commands and events and each provider's codec; `<transport/realtime_session.h>` runs a codec over the transport.

```cpp
sp::transport::Transport transport;
sp::realtime::Setup setup;
setup.model = model;                                    // a token; Google's goes in the setup, OpenAI's in the URL
setup.instructions = "Answer in one short sentence.";
setup.input_transcription = setup.output_transcription = true;
sp::realtime::Options options;
options.renew = [&](const sp::Usage& turn) { return budget.charge(turn); };   // false ends the session
auto opened = sp::realtime::open(transport, sp::descriptor::presets::google_generate(), api_key, setup, options);
auto& session = std::get<sp::realtime::Session>(opened);
session.send(sp::realtime::Audio{pcm16k});              // microphone chunks
while (auto event = session.next_event(std::chrono::milliseconds(200))) {
  if (auto* turn = std::get_if<sp::realtime::TurnCommitted>(&*event)) use(turn->turn);   // a chat Completion
}
```

- **Setup.** The model, the output modalities (audio or text), instructions, a voice, input and output transcription (OpenAI names a transcription model), tools, and at Google a resumable session (`resume`, empty or a handle). Members the origin's `realtime` fact admits go in `extensions` (Google `realtimeInputConfig`, `contextWindowCompression`; OpenAI `max_output_tokens`, `tool_choice`). `input_audio` and `output_audio` name an audio format by the `mime` the fact lists (empty: the first). `realtime::open` checks the setup with no I/O, then connects and sends it.
- **Facts.** Besides `paths`, `auth`, `headers` and `options`, a `realtime` fact has `audio` and may have `close_codes` and `output_cap`.
  - `audio` lists the `input` and `output` formats the endpoint takes and sends, each with its `mime` as the provider spells it (`audio/pcm;rate=24000`, `audio/pcmu`), its `rate` in samples per second and its `sample_bytes`. The built-in Google fact lists 16 kHz PCM in and 24 kHz PCM out; OpenAI's lists 24 kHz PCM, `audio/pcmu` and `audio/pcma` (G.711, 8 kHz) both ways. A format that carries a `rate=` parameter must name the same `rate`. The input format sets the pace at which queued audio reaches the socket.
  - `close_codes` lists the WebSocket close codes with which the provider ends a session that failed, each with an optional `reason` (a text the close reason must contain) and the HTTP `status` it stands for. See Lifecycle.
  - `output_cap` names the property of `options` whose integer value caps the output tokens of each model response, reasoning included as the provider counts it in the response's output (`DescriptorPolicy` refuses a name that is not such a property, at `/endpoints/output_cap`, and the member on any other fact). The built-in OpenAI fact names `max_output_tokens`; the Google fact names none, since Live takes its output cap inside the `generationConfig` the codec writes, which is not an option. See Money.
  - A fact's `headers` cannot name `Upgrade`, `Sec-WebSocket-Key`, `Sec-WebSocket-Version`, `Sec-WebSocket-Extensions` or `Sec-WebSocket-Protocol`: the handshake sets them.
- **Commands.** `Audio` (mono audio in the input format; by default 16-bit PCM at the provider's input rate: 16 kHz at Google, 24 kHz at OpenAI), `EndAudio` (Google `audioStreamEnd`, OpenAI `input_audio_buffer.commit`), `Text` (a user turn), `ToolResult`, `Respond` (OpenAI `response.create`; Google answers by itself) and `Cancel` (OpenAI only).
- **Events.** `Ready`, `AudioDelta` (decoded audio, in the format its `mime` names), `TextDelta`, `Transcript` (input or output), `ToolCallEvent`, `ToolCallsCancelled`, `SpeechStarted` and `SpeechStopped`, `TurnAborted` (the model was cut short), `TurnCommitted`, `ResumptionUpdate`, `DrainNotice`, `ProviderError`, and `Unmodelled` for a message the codec does not model, kept whole. Each finished or interrupted turn is also a `TurnCommitted` with the turn as a `Completion`: the model's text, its audio as one inline `Media` part with its transcript, its tool calls, the turn's usage, and a stop (`interrupted` when cut short, `ToolUse` when it ends in calls). The usage keeps the provider's counts by modality beside the totals in `Usage::extra`, so `renew` can tell audio tokens from text tokens: at Google `promptTokensDetails.AUDIO`, `responseTokensDetails.TEXT` and so on (`cacheTokensDetails.*`, `toolUsePromptTokensDetails.*`), with `thoughtsTokenCount` and `toolUsePromptTokenCount`; at OpenAI the paths of `usage` (`input_token_details.audio_tokens`, `input_token_details.cached_tokens_details.text_tokens`, `output_token_details.audio_tokens`). `cache_read` holds the cached prompt tokens at both, and `reasoning` OpenAI's `reasoning_tokens`. Google's `totalTokenCount` did not include `thoughtsTokenCount` in a Live session of 2026-10-20, so the thoughts are kept as reported and not added to `output_total`. A Google tool-call turn waits for the message that ends it, which carries its usage (Live sent `toolCall`, `generationComplete`, then `turnComplete` with `usageMetadata`), so its `TurnCommitted` follows the `ToolCallEvent` by that message. Content of another turn, or the end of the session, commits it earlier, without usage if none came.
- **Inbound.** `next_event` pulls the events in order, waiting up to a timeout. Two bounds cover what the host has not read: queued model audio (`inbound_media_bytes`), and every other queued event, counted by the text, documents and finished turns it holds (`inbound_event_bytes`, twice the audio bound by default, as a finished turn holds its audio again in base64). Past either bound the session ends with `runtime.realtime.inbound_overflow` rather than drop the model's output.
- **Blocking calls.** `next_event` and `join` wait, so they need a thread that is neither an I/O thread (a `renew` callback runs on one) nor a thread the host pumps. Set `Options::executor` to the executor of a host that pumps its own loop on the calling thread (`Executor::host_pumped`, [the host seam](#the-host-seam)), or that is running a task now (`in_thread`): both calls then return at once without waiting. `next_event` returns `std::nullopt` and `last_error()` holds the refusal; `join` returns an `Outcome` whose `error` is the refusal and whose `clean` is false. The kind is `Misuse` and the reason `runtime.blocking.host_pumped` or `runtime.blocking.in_thread`; from an I/O thread the reason is `runtime.blocking.in_thread` whatever the options say. The session is untouched and goes on. Nothing runs a loop of its own.
- **Outbound.** A tool result and a cancel go at once. Audio, the end of the audio, text and `Respond` keep their order in a ring of `media_bytes` (about 2 s at 16 kHz). Audio reaches the socket at most `lead` ahead of real time, so a tool result never waits behind seconds of audio. A full ring drops the oldest audio queued after the last turn marker, or refuses new audio (`MediaPolicy::Refuse`). Audio ahead of a marker still in the ring is never dropped: when only such audio is left to drop, `send` refuses the new audio (returns false) under either policy. `Outcome::media_dropped` counts what was dropped. Queued audio moves on every `send` and `next_event`.
- **Money.** After each turn the session calls `renew` with the turn's usage; when it returns false the session closes with `runtime.realtime.lease_refused`. The session itself prices nothing. A host prices a committed turn with `pricing::estimate` (the turn's usage is a chat usage with the provider's keys), and bounds the next model response before it asks for it with `realtime::response_bound(descriptor, setup, input, catalogue)`, a `pricing::EndpointBound` with its lines (`<codecs/realtime.h>`; the pure form is `pricing::realtime_response_bound` in `<core/endpoint_pricing.h>`). Free of side effects, and nothing is reserved.
  - **One response.** A response is one model invocation: a tool call ends it, and the answer after the tool's result is another response, with its own usage (the codecs commit each as a turn). So there is no invocation cap; the host bounds each response, and reserves the bound before it sends what may start one (`Respond`; at Google also `EndAudio`, audio, `Text` and `ToolResult`, which Live answers by itself).
  - **Turn detection.** While the provider detects the user's turns, one stream of audio may start several responses (a pause, the user speaking over the model), each reading the output of the one before, which no stated input covers. So the bound needs the setup to turn that off: at OpenAI `Setup::turn_detection = false`, which sends `turn_detection: null` (the host then ends each utterance with `EndAudio` and asks with `Respond`), else `Unmodeled`, subject `turn_detection`; at Google the option `realtimeInputConfig.automaticActivityDetection.disabled: true`, else `Unmodeled` with that subject. Google refuses `turn_detection = false` (`request.realtime.turn_detection_unsupported`): its switch is that option. The setup decides, not what the host plans to send.
  - **Input.** The host states the response's input in tokens by modality (`ResponseInput::input_tokens`, a `pricing::RealtimeInputTokens` of text, audio and image), and each count must not understate its modality. The provider reads the conversation again for each response:
    - The first response's input holds the session's instructions and tool declarations, which the host counts as text.
    - A later response's input is the last committed turn's input plus its output (which the conversation keeps), as the turn's usage reports them, plus what the host sends since. Nothing is subtracted for what the provider may drop (a truncation, `contextWindowCompression`).
    - Earlier output comes back as input of a modality the SDK does not verify (OpenAI keeps the model's audio as audio), so the host counts it at the dearer modality: earlier audio output as audio input.
    - A turn committed without usage (a cancelled response, a Live tool call closed by the next turn) leaves no basis for the next count: the host has no bound from then on.
    No input stated is `InputBound`. New audio stated in seconds (`audio_seconds`) has no bound (`Quantity`, subject `input_audio`): no catalogue or policy fact states how many audio tokens a second is, so state the audio in tokens.
  - **Output.** The output cap is the value of the setup's extension member that the fact names in `output_cap` (OpenAI `max_output_tokens`), when it is an unsigned integer. No cap, a cap of zero, OpenAI's `"inf"`, and a fact without `output_cap` are `OutputCap`. Google Live counts thoughts beside the output (`thoughtsTokenCount`), which a cap would not bound, and the policy admits no cap there: a Google response has no bound (`OutputCap`, and `OutputCap` subject `reasoning`). `pricing::realtime_response_bound` takes `thinking_tokens` for such thinking when a host has another way to cap it. With tools, Live may also count a tool-use prompt beside the input (`toolUsePromptTokenCount`), which no price covers: such a setup is `Unmodeled`, subject `toolUsePromptTokenCount` (`RealtimeResponseInput::tool_prompt_beside_input`).
  - **Prices.** Text input at the dearest of `input`, `cache_read`, `cache_write` and `cache_write_1h` (cache reads may bill lower, but the bound does not count on them); audio input at the dearer of `input_audio` and `cache_read_audio` (the estimate bills cached audio at its own rate); image input at `input_image`; the cap at the dearest of `output`, `reasoning`, `output_image` and, when the setup answers with audio, `output_audio`; thinking beside the output at the dearer of `reasoning` and `output`; and the request fee once, each at its dearest over the input bands the stated input reaches. A modality with tokens whose rate the entry does not list is `ModelPrice` with the unit as subject (an audio answer and an entry without `output_audio` included), never a total at the text rate, and so is a unit the bound reads at a variable price. An item unit above zero (`item:second` beside token prices, for one) is `Unmodeled`, a route ceiling `RouteCeiling`, and extensions the fact does not admit `Unmodeled` (subject `extensions`). A setup with `input_transcription` has no bound (`Unmodeled`, subject `input_transcription`): the transcription of the user's audio bills beside the response (OpenAI's `transcription_model`), and the session commits no turn for it, so no usage of it reaches `renew`.
  - **Transcription sessions.** A setup without output bills each utterance: `realtime::transcription_facts(descriptor, setup)` states it as an endpoint call (`realtime`, `connect`, the quantities `item:second`, `input` and `output`), and the bound is `pricing::endpoint_worst_case` over them with `audio_seconds` as the utterance's stated length. An entry without an `item:second` row has no bound, and without the length a priced second is `Quantity`. `pricing::endpoint_estimate` with those facts, the turn's usage and `item:second` its `seconds` (OpenAI reports them; Google reports none) prices a committed utterance, and so does `pricing::estimate` of the turn's usage.
  - **Invariant.** For a committed turn whose usage is within the stated input and the caps, `pricing::estimate` with the same entry is at most the bound. A turn whose usage does not split its input by modality (a Google Live turn without `promptTokensDetails`) states no image tokens, so estimate it with the facts the bound read: `pricing::estimate(catalogue, family, origin, turn.model, turn.usage, facts, tier)` with `RequestFacts::image_input` set exactly when the response's stated `RealtimeInputTokens::image` is above zero. Without them it is estimated as if any of its input may be image tokens where the entry lists `input_image` above `input` ([the estimate](#pricing-by-the-catalogue)), and may be above a bound whose stated image tokens are zero. A committed turn names its model (`Completion::model`): `requested` the setup's, and `served` the one OpenAI reports for the session or the response (`session.model`, `response.model`), classified as a chat response's is; Google reports none. So `pricing::estimate(catalogue, family, origin, turn.model, turn.usage)` finds the entry without the host naming the model. The built-in catalogue lists no realtime model, so with it every response is `ModelPrice`; a host brings the prices in its own catalogue layer. The library advertises the fact member as `sp::capability::RealtimeResponseBound` (bit 25), which `RequiredProvider` includes.
- **Lifecycle.** The session never reconnects. A `ResumptionUpdate` carries the handle to journal; a new session with `resume` set to it continues the conversation. A `DrainNotice` says how long until the provider closes. `close` ends with a closing handshake, `cancel` at once, and `join` returns how the session ended. A session that ends without a clean close sets `Outcome::error`: `Cancelled` (`runtime.realtime.cancelled`) after `cancel`; when the server refused the handshake (`runtime.realtime.refused`), the kind and retry class that `Options::runtime_policy` (the built-in policy by default) gives the status, as for a call (`Authentication` for 401, `Permission` for 403, `LimitUnknown` for 429, `Overloaded` for 503, `RemoteFailure` for a status the policy does not list), with the status in `http_status`; otherwise `Transport` (`runtime.realtime.closed`) or `DeadlineExceeded`. A provider can also finish a session that failed with a close code of its own after a completed handshake: Google closes with 1007 (invalid frame payload data) for a wrong key and for other refusals, OpenAI a wrong key with 3000. When the first Close frame is the provider's and its code matches an entry of the fact's `close_codes` (the close reason, the provider's free text, decides nothing), `Outcome::error` is set with `runtime.realtime.provider_closed`: the kind and retry class that `Options::runtime_policy` gives the entry's status (OpenAI's 3000 is `Authentication`, `Never`; Google's 1007 is an invalid request, `InvalidRequest`, `Never`, whatever its reason text, which stays in the session's close reason), `vendor_code` the close code and no `http_status`. `Outcome::clean` still says that both Close frames were exchanged. A close the fact does not list stays an ordinary close.
- **Duration.** The session ends `Options::max_duration` (15 minutes) after `open`, or at `Options::deadline` when that is set. An `Options` made earlier and kept as a template does not age.
- **Transcription sessions.** A setup with no output modalities (`setup.output = {}`) opens a transcription session.
  - **Models.** The model is a transcription model: Google `gemini-3.5-transcribe-live` or `gemini-transcribe-live-1` on the Live endpoint (supporting `audio/pcm;rate=16000` default and `audio/pcm;rate=8000`, plus `Setup::transcription_language_codes` and `Setup::transcription_vocabulary` up to 1,000 terms), OpenAI `gpt-live-transcribe` (`/v1/realtime?intent=transcription`). The session takes no voice, instructions, tools, output transcription, output audio format or resumption.
  - **Transcripts.** The user's audio comes back as `Transcript` events with `input` set. A partial one (`partial`) holds the utterance's text so far, and later ones replace it until a final one ends the utterance.
  - **Turns.** Each final transcript commits a turn: a user message with the transcript, so `renew` runs once per utterance. OpenAI reports the utterance's seconds of audio in `Usage::extra["seconds"]`; Google reports no usage.
  - **Utterance ends.** OpenAI's transcription model takes no turn detection, so the host ends each utterance with `EndAudio`.
- **Google Live Translate (`gemini-4-live-translate`).** On Google `BidiGenerateContent`, set `Setup::target_language` and/or `Setup::echo_target_language` with `output = {Modality::Audio}` and no instructions or tools to emit `generationConfig.translationConfig` (`targetLanguageCode`, `echoTargetLanguage`). `noise_reduction` and `output_speed` are refused as unsupported on Google. Capability bit 39 (`sp::capability::GoogleAudioAndImageParity`) marks these additions together with Nano Banana 3 image controls and the expanded built-in Google model catalogue.
- **Genie 4 interactive world streaming (`genie-4`, `live_interactions`, D8-rev6).** Create an interaction with `interactions::Request::live("genie-4")` (and optionally mint an ephemeral `auth_tokens::Create` token), then connect with `realtime::open` using `Setup::interaction_id` on `google_interactions()`. Seed the world with `realtime::world_setup(...)` (`WorldSetup` with `prompt` and/or top-level `WorldReferenceImage`), steer with `realtime::user_action(kind, key)` (`WASD`/arrow keys, `key_e`, `space`) and mid-session `realtime::Text` (`input`). Read streamed 24 fps 720p JPEG frames from `realtime::VideoDelta` and 48 kHz stereo PCM chunks from `realtime::AudioDelta` (with `sample_rate`/`channels`), sizing `Options::inbound_media_bytes` for continuous video frames (`VideoDelta::data` counts toward the media cap). Cumulative usage on `step.delta.metadata.total_usage` and `step.stop.usage` emits non-terminal `StatusUpdate` events that invoke `Options::renew`. Genie 4 requires a paid-tier API key (~$0.10/s) and has no resumption; always send `realtime::Complete{}` (`interaction.complete`) to stop server-side generation and billing. Capability bit 40 (`sp::capability::GenieWorldStreaming`) marks these additions.
- **Turn ends.** With automatic activity detection, Google ends the user's turn on about a second of trailing silence; `audioStreamEnd` after a fraction of a second of silence did not end it on 2026-10-20.
- **Conformance.** `tests/conformance/realtime` records one scripted scenario through google-genai Live and the OpenAI realtime client. `realtime_properties` checks that the codecs send the same frames, once canonicalized (sorted keys, Google's snake_case and camelCase taken as the same, base64 by its bytes), and decodes the recorded server frames into the expected events and turns.

- **OpenAI GPT-Live (`live_sessions`, D8-rev3).** Set `Setup::endpoint = realtime::Endpoint::OpenAILive` and `Setup::live_role` (`Primary`, `Sideband`, or `Fork`) to connect via `OpenAILiveCodec` without changing `/v1/realtime`.
  - **Roles.** `Primary` connects to `wss://api.openai.com/v1/live/sessions` (no query parameters) and sends `session.start`. `Sideband` attaches to `/v1/live/sessions/{id}/attach` (with optional `graceful_close`) and sends no `session.start` or idle keepalive audio. `Fork` connects to `/v1/live/sessions/{id}/fork` and sends `session.start` without `model`.
  - **Commands & events.** Covers all 15 Primary + 1 Sideband client events (`Audio`, `InputAudioMute`, `PlayAudioFixture`, `AppendContext` for commentary/thinking/instructions with required nullable `delegation_id`, `UpdateConfig` for `delegation`/`triggers`, `CreateDecision`, `CreateDecisionItem`, `DeleteDecisionItem`, `CreateResponseItem`, `ToolResult` sugar, `Respond`, `Complete` -> `session.close`, `SendDtmf` on Sideband) and all 28 Primary/Fork + 2 Sideband server events (`Ready`, `StatusUpdate` with cumulative `total_audio_seconds`/`total_standby_seconds` and `context_window_usage_ratio`, `MediaState` pause/resume, `AudioDelta` including reflected Sideband input audio with `input = true`, `Transcript` with `start_ms`/`end_ms`, `DelegationCreated`, `DelegatedResponseEvent`, `DelegatedDecisionEvent`, `LiveNotice`, `TransportEvent`, `ProviderError`, `Unmodelled`). `audio/pcmu` and `audio/pcma` always include `"rate":8000`.
  - **HTTP REST (`sp::live_sessions`).** `<codecs/live_sessions.h>` adds `Create` (`POST /v1/live/sessions`), `Fork` (`POST /v1/live/sessions/{id}/fork`), `DownloadRecording` (`GET /v1/live/sessions/{id}/content` -> `jobs::DownloadOutcome`), and SIP controls `Accept`, `Reject`, `Hangup`, `Refer` on `runtime::Client`. `create`, `fork`, `fork_ws`, and `accept` are billed as `unpriced` (`Unmodeled`, never zero); `attach`, `content`, `reject`, `hangup`, and `refer` are `none` (zero). Capability bit 33 (`sp::capability::OpenAILiveSessions`) marks these additions.

Also on 2026-10-20 a transcription session at each provider transcribed a spoken question. `gemini-3.5-transcribe-live` and `gpt-live-transcribe` each streamed partial transcripts and committed one turn, "What is the capital of France?". OpenAI reported 4 seconds of audio, and both closed cleanly.

On 2026-10-20 `gemini-3.8-live` and `gpt-realtime-2.1-mini` each answered a text turn in audio with its transcript, then heard a spoken question ("What is the capital of France?", OpenAI TTS PCM) and answered "Paris", committing each turn with its usage. The Google session sent a resumption handle, and both closed cleanly. On 2026-11-20 `gpt-realtime-2.1-mini` with `Setup::turn_detection = false` heard the same spoken question, sent with `EndAudio` and no `Respond`, and started no response in the 12 seconds after it; a `Respond` then started exactly one, answered in text. The same audio with turn detection on (the default) started a response by itself, after the provider's speech-started event, with no `Respond`.

## Responses provider-held continuation

Responses supports both full client-held native replay and the distinct `previous_response_id` cursor path. A cursor asks the provider to retrieve its own prior conversation state. With a cursor, `messages` contains **new input only**; including captured assistant messages/native output there rejects before dispatch. `previous_response_history` is local validation evidence and is never emitted. A cursor string or raw response JSON is not `NativeReplay` or archive authority.

`parallel_tool_calls` is optional bool. `verbosity` uses `Verbosity::{Low,Medium,High}` and writes `text.verbosity`; `truncation` uses `Truncation::{Disabled,Auto}`. `include` is an optional vector of `Include` values: ReasoningEncryptedContent/WebSearchSources/FileSearchResults/MessageOutputTextLogprobs/ComputerCallOutputImageUrl/CodeInterpreterCallOutputs. Absence preserves the encrypted-reasoning include default; an explicit vector, including an empty vector, is honored. Duplicate/invalid selections reject. Selecting diagnostics does not make an unsupported response item executable or grant native replay when required encrypted state was not returned.

For a text cursor continuation, keep the original request and successful terminal result. Choose `store`, `parallel_tool_calls`, `verbosity`, `truncation` and `include` on that original request, before capture; changing bound controls during continuation rejects. A returned id alone is no service-state availability promise:

```cpp
// original is the sp::responses::Request used for the first completed call.
// first is its successful owned result; terminal is the completed response group.
const auto& terminal = std::get<sp::Completion>(*first).messages.back();
auto next = original;  // Keeps model, instructions, tools and effective controls.
next.previous_response_id = terminal.id;
next.previous_response_history = original.messages;
next.previous_response_history.push_back(terminal);  // Full original prefix, not assistant-only.
sp::Message followup;
followup.role = sp::Role::User;
followup.parts.emplace_back(sp::Text{"Continue with one concrete example."});
next.messages = {followup};  // Only this new message is emitted as input.
auto second = client.complete(std::move(next), run);
```

Plain server-held text state may use no `previous_response_history`. Client tool results require genuine completed ownership evidence: for an initial captured completion, provide its complete original request prefix plus terminal assistant group with `id == previous_response_id`. For a later cursor response, only that genuine in-process completed terminal group supplies its private cursor ownership evidence. Match origin/model/configuration and unedited content; failures, fabricated history, wrong ids or mismatched seals reject. Tool results still name exactly one declared pending client call, and all pending calls need results before sending.

Cursor-generated messages retain a separate in-process terminal-ownership scope, not complete client-held native history: `NativeReplay::complete()` is false and archive/full-native replay is ineligible. No automatic retrieval, transcript backfill, cursor-not-found resend or fallback to full-input replay occurs. If the provider no longer has the referenced response, inspect the actual Failure and decide a new host operation explicitly; do not infer no billing from a missing cursor. Buffered/SSE terminal evidence, failure partials and deadline/cancel rules remain unchanged.

[OpenAI's conversation-state guide](https://developers.openai.com/api/docs/guides/conversation-state) illustrates `previous_response_id` with new input and notes that earlier inputs in a chain still contribute to billing. Sending less history on the wire is not a zero-cost continuation claim.

## Responses WebSocket (`sp::responses_ws`)

OpenAI Responses WebSocket mode (`wss://api.openai.com/v1/responses`, policy endpoint `"responses_ws"`, capability bit 38 `sp::capability::OpenAIResponsesWebSocket`) keeps a single persistent WebSocket connection for multiplexed, steerable Responses turns ([D8 Revision 4](decisions/D8-realtime-sessions.md)).

- **Connection & session.** `<codecs/responses_ws.h>` provides the transport-free `responses_ws::connect` and `responses_ws::Codec`; `<transport/responses_ws_session.h>` wraps it in `responses_ws::open(transport, descriptor, api_key, options)` returning a move-only `responses_ws::Session` (`send`, `next_event`, `ended`, `last_error`, `close`, `cancel`, `join`). No legacy `OpenAI-Beta` header is sent, and sessions never reconnect automatically.
- **Client events.** `CreateResponse` (`response.create`: wraps `responses::Request`, strips `stream`, forbids `background` and non-`Create` lifecycles, adds optional non-empty `stream_id`, `generate: false` warm-up, `conversation` mutually exclusive with `previous_response_id`, and `extra_input_items`), `SteerResponse` (`response.steer`: strictly `type`, `previous_response_id`, and `input`; never `stream_id`), and `CreateContentPartBuffer` / `AppendContentPartBuffer` / `DeleteContentPartBuffer` (`content_part_buffer.{create,append,delete}`, with 256 KiB decoded / 512 KiB JSON event bounds per append).
- **Server events & routing.** `ResponseStreamEvent`, `ResponseTerminal` (per-lane `responses::Codec` projection into `sp::Outcome`, bounded at 64 lanes / 64 pending turns per lane), `SteerEvent` (`Accepted`/`Pending`/`Failed`), `ContentPartBufferEvent` (`Created`/`Appended`/`Deleted`), `ErrorEvent`, and `UnmodelledEvent`. Turns using `generate: false`, `conversation`, `extra_input_items`, or steering continuations strip `Message::native` so WS-only state never grants client-held native replay authority.
- **Billing & bounds.** `Options::renew` runs outside the session lock after each `ResponseTerminal` carrying a `Completion`; returning `false` closes with `runtime.responses_ws.lease_refused`. Queued inbound events are bounded by `Options::inbound_event_bytes` (`runtime.responses_ws.inbound_overflow`). Blocking waits (`next_event`, `join`) refuse immediately on host-pumped executors and I/O threads (`runtime.blocking.host_pumped` / `runtime.blocking.in_thread`). Close code `3000` classifies via the policy's `close_codes` fact as `Authentication` (`runtime.responses_ws.provider_closed`).

## Interactions continuation and service tools

**Service tools.** `interactions::Request::builtin_tools` adds tools the service runs itself: `GoogleSearchTool` (with optional `search_types` such as `web_search` or `image_search`), `UrlContextTool` and `CodeExecutionTool`. Their steps decode as parts:
- **Call.** A `<tool>_call` step is a `ToolCall` of kind `ServerExecuted`, named after the tool (`code_execution`), with `wire_type` the step type and the step's `arguments` as `input`.
- **Result.** A `<tool>_result` step is a `ServerToolResult` whose `tool_use_id` is the step's `call_id` and whose `content` is the whole step.
- **Unknown tools.** Any such pair is admitted, so a tool the service adds decodes without a change.
- **Replay.** The steps stay in `wire_output` with their signatures and replay as received.

**Continuation by id.** The service keeps an interaction only when it is stored: set `store = true` (unset sends `false`). A stored completion's `messages[0].id` is the interaction id.
- **The next turn.** Set `previous_interaction_id` to that id and put only the new input in `messages`. A captured assistant or native message there is refused before dispatch.
- **No client replay.** The service holds the history, so the result has no native seal.
- **Chaining.** Store each turn that a later one continues.

**Background and lifecycle.**
- **Background.** `background = true` (it needs `store = true`) makes the service run the interaction on its own. A buffered request answers at once with `StopKind::Pending` (`stop.raw` is the status, `in_progress` or `queued`). The usage so far is `Partial`, and `messages[0].id` is the interaction id.
- **Operations on a stored interaction.** `lifecycle` acts on `interaction_id` instead of creating one. These requests send no input, are not streamed, and have no client-held replay authority:
  - `Get` reads the interaction: `Pending` while it runs, then the result like any call. A cancelled interaction is a `Cancelled` failure with its partial output.
  - `Cancel` stops a background interaction, and its result is what it produced, with `stop.raw` `cancelled`.
  - `Delete` removes it, and its result has no message and `stop.raw` `deleted`.
- **Polling.** The SDK never polls. The caller decides when to send `Get` again.
- **Echoed input.** A stored interaction read back lists the request's own input as a `user_input` step first. It is not output, so it is left out of the parts and of `wire_output`.

On 2026-10-19 a background `gemini-3.1-flash-lite` interaction answered `Pending`. `Get` returned the answer, `Delete` removed it, and a `Get` after that was `NotFound` (`vendor_code` `not_found`). A cancelled one returned its partial text.

**Agents.** `agent` (`deep-research-preview-04-2026`, for example) runs the interaction instead of `model`; leave `model` empty. An agent's steps (thoughts, service tools, output) decode as above. Its interactions usually run in the background.

**Video task.** `video_task` writes `generation_config.video_config.task` (`text_to_video`, `image_to_video`, `reference_to_video`, `edit`, `extend`; any lower-case token is sent). The service admits only user input with a video task. To edit a generated video in a second turn, continue it by `previous_interaction_id` without a task. On 2026-10-19, `gemini-omni-1.1-flash` returned a `video/mp4` both for the first turn and for the continued edit, and again on 2026-10-20.

**Results by URI.** With `delivery` set to `Delivery::Uri`, the result's `Media` is a reference to a Files API file instead of inline bytes. Download it with `files::Download`, passing the reference as the id. On 2026-10-20 a background `gemini-omni-1.1-flash` video create with URI delivery answered `in_progress`; polled by its job handle (`jobs::from_interaction`), it completed in 27 s, and its reference downloaded through `files::Download` as a 2.5 MB MP4.

## Generate service tools

**Tools.** `gemini::Request::builtin_tools` adds tools the service provides, each at most once:
- **`GoogleSearchTool`.** Optional `start_time` and `end_time` (RFC 3339, both or neither) write `timeRangeFilter`. `web_search` and `image_search` write `searchTypes`; neither means web search only.
- **`UrlContextTool`, `CodeExecutionTool`.** No options.
- **`GoogleMapsTool`.** Optional `enable_widget`.
- **`ComputerUseTool`.** `environment` (`ENVIRONMENT_BROWSER` by default, any UPPER_SNAKE token is sent), `excluded_functions`, `disabled_safety_policies` and `prompt_injection_detection`.
- **`FileSearchTool`.** `store_names` (`fileSearchStores/<id>`, at least one), optional `metadata_filter` and `top_k`. Creating a store and importing files are separate endpoint calls ([search stores](#non-chat-endpoints)).

`mcp_servers` lists remote MCP servers that the service connects to over streamable HTTP and whose tools it runs: `name`, an https `url`, `headers` (single-line values), `timeout` and `sse_read_timeout` as durations such as `"30s"`, and `terminate_on_close`. `retrieval_config` writes `toolConfig.retrievalConfig`: a `latitude`/`longitude` pair and a `language_code` for Maps and Search grounding.

**Invocations.** `server_tool_invocations` writes `toolConfig.includeServerSideToolInvocations`. The service then also returns the calls and results of the tools it runs: every built-in tool except computer use, and MCP servers. The service refuses a built-in tool next to a client function unless the flag is on, so when it is unset the SDK turns it on for exactly that combination. An MCP server next to a client function does not need it, and the SDK leaves it off there (see the MCP replay limit below). Turning it on with no tool the service runs is `InvalidRequest`.

**Decoding.**
- **Calls.** `executableCode` (always) and `toolCall` (with invocations) are `ToolCall`s of kind `ServerExecuted` with the part's `wire_type`. Code execution's name is `code_execution` and its input is the `executableCode` object. A `toolCall` is named by its `toolName` (an MCP server's `context7:resolve-library-id`) or else its lower-cased `toolType` (`google_search_web`), and its input is its `args`.
- **Results.** `codeExecutionResult` and `toolResponse` are `ServerToolResult`s whose `content` is the whole part. Their `tool_use_id` is the part's `id`. Without an id, a result answers the oldest open call of its kind, and a result with no open call gets a local id.
- **Metadata.** `groundingMetadata` and `urlContextMetadata` stay on the candidate, in `Completion::stop.details`.
- **Replay.** These parts stay in `wire_output` with their signatures, and native replay sends them as received. They used to be `Opaque` parts.

**Computer use.** The service declares the environment's actions (`navigate`, `click_at`, `wait`, ...) as functions that the request never lists. With `ComputerUseTool` the decoder admits a call to an undeclared function as a `ClientExecuted` `ToolCall`, and `tool_choice` or `required_tool` may name one. The caller performs the action and answers with a `ToolResult` whose `content` is a JSON object such as `{"url": "https://example.com"}` and whose `content_parts` hold the screenshot.

**Configuration digest.** The tools, their options and the MCP servers are configuration: changing them makes earlier native history ineligible. Header values are credentials, so only their names are bound and a rotated value keeps history replayable. `server_tool_invocations` and `retrieval_config` are per-turn choices, like `tool_choice`. A request without these fields keeps its digest.

**Live check.** On 2026-10-19, `gemini-3.1-flash-lite` answered each case buffered and streamed:
- **Code execution.** Two turns. The second replayed the first turn's `executableCode` and `codeExecutionResult`.
- **Search beside a function.** `google_search` next to a client function, with the invocations on by default, in two turns.
- **Other tools.** `url_context`, `google_maps` with a widget and a location, `file_search` over a store holding one note, and the context7 MCP server.
- **Computer use.** On `gemini-3.6-flash`, the model called `navigate`. The answer with a URL and a PNG screenshot was accepted, and the model called `wait` next.

**Service limits seen in that check.** These are the service's decisions, so the SDK sends the fields either way:
- **Image search.** Not enabled for `gemini-3.1-flash-lite` or `gemini-3.6-flash`.
- **MCP replay.** The service refuses its own MCP `toolCall` in the next turn's history ("Tool type of tool_call part does not match with tool call context"); that part has no `toolType`. Without invocations, the MCP conversation continued, also next to a client function. OpenAI Responses accepted its own `mcp_call` items in the next turn. See the next paragraph for what the SDK does about it.

**Parts the service refuses to take back.** The Generate family policy lists them as `unreplayable_parts`: a part whose data member (`toolCall`) lacks a member (`toolType`). The built-in policy lists the MCP case above.
- **Refusal.** Native history holding such a part is refused before dispatch: `Unsupported`, reason `request.generate.captured_part_refused_by_the_service`, and nothing is sent.
- **Lifting it.** A policy without the entry sends the history again, so if the service starts accepting it, a policy update is enough.
- **Projection.** To continue such a conversation, `gemini::project_portable(captured)` returns the answer's text and client function calls as portable history, with `dropped` naming each part it left out. Send it with `HistoryMode::PortableForeign`. The projection gives up the native seal and the signatures, and the SDK never applies it by itself.
- **Live check.** On 2026-10-19 (`gemini-3.1-flash-lite`, context7, next to a client function, buffered and streamed):
  - with invocations on, turn 2 was refused before dispatch;
  - the projected turn 2 was answered;
  - with invocations unset, both turns were answered;
  - Search next to a client function still replayed.
- **TTS formats.** `gemini-3.8-flash-lite-tts` honoured `AUDIO_L16`, `AUDIO_WAV`, `AUDIO_MULAW` and `AUDIO_MP3`, refused `AUDIO_OGG_OPUS`, `bit_rate` and `delivery`, and answered at 24 kHz whatever `sample_rate` said. The `Media` MIME parameters report the rate it used.

## Explicit portable Gemini history

Generate defaults to `HistoryMode::NativeOnly`, which requires genuine eligible native assistant history. Set `HistoryMode::PortableForeign` only when deliberately importing portable history. It admits caller-created assistant Text and client ToolCall parts with no native sidecar, message wire output, call wire type/metadata, signatures or other native parts. For example:

```cpp
sp::gemini::Request request;
request.model = "your-literal-model";
request.max_output_tokens = 256;
request.history_mode = sp::gemini::HistoryMode::PortableForeign;
sp::Message imported;
imported.role = sp::Role::Assistant;
imported.parts.emplace_back(sp::Text{"A portable earlier explanation."});
request.messages.push_back(imported);
request.messages.push_back(user);
```

Imported text receives no signature. An imported function call must have a unique id, declared name and immutable object arguments, followed by its matching ToolResult. The encoder adds Google's `skip_thought_signature_validator` sentinel only to the first foreign function call in an imported assistant message, never to text-only or genuine native groups. This explicitly requests the service's imported-history bypass; it does not prove the imported call came from that service or mint a seal for it.

[Google's thought-signature guidance](https://ai.google.dev/gemini-api/docs/generate-content/thought-signatures.md.txt) describes the imported/client-generated call exception and discourages its use in place of genuine signatures. The SDK requires the explicit typed mode and never uses that exception to repair authentic carry.

An authentic same-route native group still follows exact native validation in either mode. A failed, edited or mismatched native seal is never stripped, demoted or repaired by switching modes. Imported content enters the ordinary prefix binding for newly generated output; any new response's authority comes from its actual completed runtime generation, not from an imported message. This Generate-only path is distinct from historical cross-origin equivalence and general Drop/Demote treatments.

## Prepare once, then dispatch

The SDK names its send operations `start` and `complete`. NeoGraph calls the corresponding adapter operation `dispatch` (see [Migration](MIGRATION.md#the-neograph-adapter-boundary)). Preparation is useful when a host needs pre-effect admission:

```cpp
// client and request are constructed as in README; run carries the original deadline.
auto prepared = client.prepare(std::move(request), run);
if (const sp::Error* error = prepared.error()) {
    // A semantic/native/configuration preflight error: no request has been sent.
    std::cerr << error->safe_message << '\n';
    // Consume it to obtain the same owned Failure representation.
    auto rejected = client.complete(std::move(prepared));
} else {
    // Inspect family(), model(), max_output_tokens(), deadline(), limits(), facts() here, and bound the cost
    // with runtime::worst_case_cost(prepared, catalogue) (see Pricing by the catalogue).
    // If your host requires a durable receipt/budget claim, persist it here.
    // Do not log encoded_body(): it can contain sensitive native state.
    auto result = client.complete(std::move(prepared));
}
```

`valid()` says the handle has state; `error()` says whether that state contains an initial rejection. A valid handle can therefore carry a preflight error. The handle owns borrowed accessor views; do not retain those views after moving or destroying it. Successful preparation does not guarantee later dispatch: the deadline can expire, cancellation can arrive or the client can shut down before `start`.

`prepare()` reserves one of `Options::limits.max_operations` slots shared by prepared and active operations. Capacity/shutdown/moved-client rejection throws `AdmissionError`; no operation or callback is accepted. `start(PreparedRequest)` requires a live preparation belonging to that same client. A moved-from/default/foreign handle is misuse. Destroying an unconsumed preparation releases its slot without sending, timers or callbacks.

The direct paths call preparation internally:

```cpp
auto result = client.complete(std::move(request), run);  // blocking caller
// Or: auto operation = client.start(std::move(request), run, callbacks);
```

`complete()` translates `AdmissionError` to its owned `Failure` outcome. `prepare`/`start` callers catch `AdmissionError` and can retain `error.outcome()`. Linked-interface mismatch remains `InterfaceContractError`, not a successful provider result. `Client` construction and dispatch perform the out-of-line revision/capability gate; explicitly calling it at application startup makes dependency mismatch visible before doing host work. It checks loaded libraries, not only header constants, and is not a general ABI-safety guarantee.

## Queries for hosts

A host that sends to several families ends up restating what SchemaProvider already holds: which controls a family carries, whether it can route, which tools the caller runs, how a provider's refusal reads. Each of these is a query next to the data it reads, so the host's copy cannot drift. None of them changes a call: they answer, and the encoders and validation decide as before. The request checks read the same `controls` ([request controls and rules](#request-controls-and-rules-in-the-policy)).

**Controls.** `DescriptorPolicy::control_admitted(family, Control)` says whether the family's typed request carries a control, from the optional `controls` list of the family in `descriptor-policy.json` (`max_output_tokens`, `temperature`, `top_p`, `thinking_budget`, `include_thoughts`, `reasoning_effort`, `reasoning_summary`, `thinking_level`, `thinking_summaries`, `service_tier`, `required_tool`, `store`, `max_tool_calls`, `tool_choice`). It answers `std::nullopt` for a family the policy does not have and for a policy written before the list existed. Then the policy says nothing: send the control and let the encoder answer. The request checks read the list too, and a family without one has the embedded policy's there. The list can only narrow what an encoder writes, and the loader refuses a list that names more than the embedded list of the family. It also checks the names, and that a control that takes listed values (`reasoning_effort`, `reasoning_summary`, `thinking_level`, `service_tier`) is carried only where the family lists some. A test checks the shipped lists against `validate_choices` and against the members of each family's request.

**Model facts.** `DescriptorPolicy::temperature_admitted(family, origin, model)` says whether the model takes `temperature` there, and `control_value_admitted(family, origin, model, control, value)` whether it takes that value of a control with listed values (`control_takes_values(Control)`: `reasoning_effort`, `reasoning_summary`, `thinking_level`, `service_tier`). Both read the model catalogue fact by fact, as [the catalogue](#model-catalogue) describes, and answer `std::nullopt` when no entry states the fact: send the request and let the provider answer. A host that keeps its own temperature or effort reject list can ask them instead: `validate_choices` refuses a request whose `temperature`, or whose effective value of such a control, they answer `false` for.

**Routing.** `family_admits_routing(FamilyPolicy)` is true when the family declares OpenRouter routing origins (`openrouter_origins`); `openrouter_gateway(descriptor)` is true when this descriptor's origin is one; and `routed_gateway(descriptor)` (as well as `DescriptorPolicy::routed_origin(family, origin)`) is true when the descriptor targets either `openrouter_origins` or `routed_origins`.

**Credential scheme.** `DescriptorPolicy::auth_scheme(family, origin)` names the scheme a chat call of the family sends the key with at an origin, from the family's `auth` facts, and `descriptor::auth_scheme(descriptor)` the one a descriptor's chat calls use, its `connection.auth` first. `descriptor::credential_header(scheme, key)` gives the header that scheme sends, and `credential_header_name(name)` says whether a header name, in any letter case, is one of them (see [credential schemes](#credential-schemes)).

**Paths.** `DescriptorPolicy::routes(family)` and `route(family, origin)` give the paths a family's descriptors take at an origin, `ValidatedDescriptor::model_routed()`, `resolved_path(streaming, model)` and `route_model()` the route of one descriptor, and `descriptor::route_model_substitute(model)` whether a model may fill `{model}`. A host that builds descriptor paths per provider can read them instead of keeping its own path table (see [paths and route facts](#paths-and-route-facts)).

**Service tiers.** `DescriptorPolicy::billing_tier(family, tier)` returns the tier the catalogue prices a call under: empty for a tier that bills at the standard rates (the family's `standard_service_tiers`: `default` at Chat and Responses, `standard` at Interactions), the name itself for any other. Pass the result as `price_of`'s `service_tier`.

**Tools.** `tool_facts(FamilyPolicy, type)` returns whether the policy lists the type, whether the caller executes it (`client`, which bills tokens only and takes no cap), whether it takes `max_uses`, and the catalogue unit its per-use fee is listed under, `tool_fee_unit(type)` (`tool:<type>`). A type the policy does not list is unknown: treat it as a server tool under that unit, which the catalogue prices or leaves without a price. `responses::tool_type`, `gemini::tool_type` and `interactions::tool_type` give the type of a typed tool alternative, and of a Gemini MCP server (`mcp:<name>`); each fails to compile for an alternative added without one.

**The facts of a prepared request.** `PreparedRequest::facts()` returns what the typed request commits to beyond its body, read when it was prepared: the service tier (the request's, else the policy's default for the model), the fallback models, whether plugins are attached, the routing it sends with its `max_price`, and the tools the service runs grouped by cap with whether the policy admits the cap. A host need not parse `encoded_body()` for any of them. An endpoint call has none.

**Endpoint billing.** `DescriptorPolicy::endpoint_billing(endpoint, origin, operation)` says whether the provider bills an operation of a non-chat endpoint (`EndpointBilling::None`, `Model`, `Carried` or `Unpriced`), from the fact's optional `billing` in `descriptor-policy.json`, and `carried_tier(endpoint, origin)` names the catalogue tier a batch's requests are priced under. They answer `Unstated` and empty when there is no fact, when the fact states nothing, or when its per-operation statement does not name the operation: then the policy says nothing, and a host treats the call as one whose cost it cannot bound, never as free. `PreparedRequest::endpoint_facts()` reads them for a prepared call, with the operation the call performs, so a poll is `poll` and not its submit. Each codec names the operation of its request types (`images::operation`, `transcription::operation`, `files::operation`, `batches::results_operation`, ...), the same one its encoder sends to.

**A declined request.** `request_declined(failure)` is true when the provider refused the request and accepted nothing: `RetrySafety::RejectedBeforeOutput`, the attempt evidence of a complete answer, and no output, stop reason or usage; a raw event, if any, is the error body (`http_error_event`). A host may release the hold it took for such a call. It restates no status list, and a missing usage or a status code alone does not prove it.

**Names of enums.** `to_string` and `from_string<Enum>(name)` (`<core/enum_names.h>`) give the public enums a host stores a stable name, the enumerator's identifier (`RejectedBeforeOutput`, `Overloaded`, `OpenRouterUsd`), so a journal survives an inserted enumerator. They cover `Role`, `ToolCallKind`, `InvalidReason`, `Evidence`, `UsageStage`, `UsageQuality`, `CostSource`, `CostStatus`, `CostRounding`, `StopKind`, `ErrorKind`, `RetryClass`, `RetrySafety`, `ServedRelation`, `ImageDetail`, `MediaKind` and `MediaSource`, and `descriptor::StopKind`, `descriptor::ModelRelation` and `descriptor::EndpointBilling`. A value outside the enumerators has no name, and an unknown name reads back as `std::nullopt`.

**Usage a client reports.** `messages::decode_usage(descriptor, usage_json)` reads an Anthropic-shaped `usage` object that arrives outside a call, such as a coding agent's result event, as the codec reads a response's: the cache and tool details, the thinking tokens, the compaction iterations and the contradictions are normalized, and the stage is `Final`. It is an `Error` for a descriptor of another family and for an object the codec refuses in a response. Other shapes (a different agent's token events) are not SchemaProvider's wire formats.

## Streaming, deadlines, cancellation and backpressure

`RunOptions::streaming` defaults to true. A callback's presence does not choose HTTP/SSE mode. You may stream internally and collect only the final outcome, or choose buffered mode explicitly as in README.

```cpp
#include <atomic>
#include <chrono>
#include <memory>
#include <stop_token>
#include <runtime/client.h>

// client and typed request are already constructed.
std::stop_source stop;
sp::runtime::RunOptions run;
run.streaming = true;
run.deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
run.stop_token = stop.get_token();
auto text_bytes = std::make_shared<std::atomic<std::size_t>>(0);
sp::runtime::Callbacks callbacks;
callbacks.on_event = [text_bytes](const sp::Event& event) {
    if (const auto* delta = std::get_if<sp::PartDelta>(&event)) {
        if (delta->payload.kind == sp::PartKind::Text)
            text_bytes->fetch_add(delta->payload.bytes.size(), std::memory_order_relaxed);
    }
};
auto operation = client.start(std::move(request), run, std::move(callbacks));
// Another thread may call stop.request_stop(); or call operation.cancel().
auto result = operation.join();  // Use a caller thread, never a library callback.
```

`on_event` receives nonterminal borrowed views. Copy only the data you need into your own bounded queue before returning. Callbacks are serialized per operation on shared runtime workers, not the caller's event loop. They must not block. `on_outcome`, if supplied, receives the retainable `shared_ptr<const Outcome>` exactly once after events. `join()` fences callback return, callback storage destruction and slot release; calling a blocking operation from a library worker yields a `Misuse` result (reason `runtime.blocking.in_thread`) rather than deadlocking that worker, and so does any blocking call on a Client whose executor is host-pumped (`runtime.blocking.host_pumped`, see [the host seam](#the-host-seam)).

A `PartDelta` is already part of the partial output when `on_event` receives it. A call that then fails, is cancelled or times out reports every delta its callback was shown in `Failure::partial`, and `RetrySafety::OutputObserved`. A cancel, stop request or deadline is acted on when the running callback returns, including a cancel made from inside that callback, and no later event is delivered after that. A cancel made from another thread between two events lets at most one more event through, and that event is retained as well. Wire content the runtime had received but not yet delivered when the call was cut is not reported. A text `PartDelta` with empty text is never delivered. Wires that open a text part with an empty string (Chat's first chunk, a Messages text block, a Gemini text part) show `PartBegin` and then the first delta that carries text, so the first text delta can be counted as the first token. The empty delta is still applied: a text part that only ever received empty text is sealed as an empty `Text`, as a buffered response returns it, and `on_event` sees its `PartBegin` and `PartSeal` with no delta between. Thinking, refusal and tool-call deltas are delivered as the wire gives them.

A streamed reply has the parts a buffered one has, however many chunks it takes: `SemanticLimits::max_parts` bounds the parts of an answer, not the chunks of the stream. A part grows while chunks continue it. That is Chat text, reasoning and refusal, the text elements of a streamed content array, each Messages block, Responses content part, reasoning summary and Interactions step, and in Generate the text, thought and transcript chunks that differ only in their text and the audio frames of one concatenable MIME. A chunk that carries a signature, a call, another member or another value of one starts a part of its own. Chat's `reasoning_details` fragments merge by index into the entries a buffered reply carries, in one `Opaque` part of type `reasoning_details` that arrives with the finish reason, and Generate's `wire_output` holds the merged parts. Native replay therefore sends what the buffered reply would have carried.

An absolute `steady_clock` deadline includes preparation time, retained-handle waiting, DNS/connect/TLS, request/response I/O and any retry delay. Omitting it computes `now + Options::default_timeout` before encoding in `prepare`; moving the handle does not renew it. A stop requested before preparation or an already expired deadline is inspectable as an initial error; expiry during preparation is still checked before sending. Later cancellation cancels local work without waiting for peer progress. It cannot promise the remote service stops generating or billing. If the outcome was decided before cancellation was observed, that terminal outcome remains.

A Chat stream is bound to one `id` and `model`. Some OpenAI-compatible local servers stamp each chunk with the current time, so `created` may repeat or advance between chunks; it must still be an unsigned count on every chunk, and a decrease, like a changed `id` or `model`, fails with `ProtocolCorrupt`. Google's OpenAI-compatible endpoint leaves `finish_reason` out of every chunk before the last; on an open stream an absent `finish_reason` reads as `null`. The stream still needs a string `finish_reason` (or the audio evidence) before `[DONE]`, and a buffered choice still needs the member.

### Stall bounds for long generations

The deadline is the only time bound by default, so a stream that keeps its connection open and trickles bytes, or goes silent after its headers, runs until the whole deadline expires. That is acceptable at the 30 s default and costly once you raise the deadline for a long generation. Three optional bounds detect a stalled peer without touching the deadline. All are `std::chrono::milliseconds`, **off by default** (zero), and each is measured from the start of every attempt:

| Bound | Fires when | Outcome |
|---|---|---|
| `connect_timeout` | the connection (TCP and TLS) is not established in time | `Failure(Transport)`, `retry_safety == NotSent` |
| `first_byte_timeout` | no response header line arrives in time (includes connect, upload and the server's think time) | `Failure(Transport)`, `NotSent` before possible dispatch, otherwise `PossiblyAccepted` |
| `idle_timeout` | no byte moves in either direction for this long: request headers/body sent, response headers, body chunks and SSE comments or keep-alives all refresh activity | `Failure(Truncated)` once the response head was seen, else `Failure(Transport)` |

Set a client-wide default in `Options::transport`, and override it for one call in `RunOptions` (unset inherits, zero disables for that call). These bounds overlap: idle detection starts with the attempt, not after the first byte. A run with a long overall generation budget but bounded connection, initial response and stream silence:

```cpp
#include <chrono>
#include <runtime/client.h>

sp::runtime::Options options;                          // client-wide defaults
options.transport.connect_timeout = std::chrono::seconds(5);
// options.transport.idle_timeout = std::chrono::seconds(60);   // or for every call
sp::runtime::Client client(std::move(descriptor), options);

sp::runtime::RunOptions run;
run.streaming = true;
run.deadline = std::chrono::steady_clock::now() + std::chrono::minutes(10);  // long generation
run.first_byte_timeout = std::chrono::seconds(20);     // response headers must arrive within 20 s
run.idle_timeout = std::chrono::seconds(30);           // includes pre-head silence; later SSE heartbeats count
auto result = client.complete(std::move(request), run);
```

Pick an `idle_timeout` comfortably above the longest silence a healthy stream can have, including a reasoning model's pause between events; SSE comments and pings from the server count as activity. The bounds never extend the deadline and are never later than it: when the deadline is earlier the outcome stays `DeadlineExceeded`. A stall is not `DeadlineExceeded`, because you still have time budget (should the deadline pass before the runtime has consumed a stall result that is already queued, the deadline wins); it is a retryable `Transport` or `Truncated` failure whose `retry_safety` and `attempt` evidence are exactly those of any other failure at that point, including a stream cut inside a multi-byte UTF-8 character. After the request may have been accepted, an automatic retry still needs the duplicate-billing opt-in, and once semantic output was observed there is no retry and the partial message stays on the `Failure`. Values must be non-negative and not exceed the `default_timeout_ms` admission ceiling: bad client-wide values throw `ConfigError` from the `Client` constructor, bad per-run values give an `InvalidRequest` failure before anything is sent. Pausing delivery through backpressure (a slow consumer) is not counted as peer silence.

`Operation` is move-only. Destruction requests nonblocking cancellation; it does not wait for an already running callback. `detach()` relinquishes the handle without cancellation, so use it only when another owner will observe completion. Destroying a client requests shutdown and drains off-worker; retain outcomes independently of the client.

Wire queues have chunk and byte bounds (`queued_body_chunks`, `queued_body_bytes`), separate response/error limits and semantic/SSE bounds. The runtime pauses transport delivery while its actor drains the bounded queue. This does not make blocking callbacks safe or bound a consumer's own unbounded queue. Limit exhaustion produces a typed failure. Slow-callback and callback-exception counters are available through `Client::diagnostics()`; they report misuse, not preemption.

A throwing nonterminal callback cancels with `Failure(Misuse)`. A throwing terminal callback increments diagnostics but cannot replace the already decided outcome or create a second result. Keep callback errors distinct from provider failures; never redispatch merely because downstream delivery failed.

Retries are off by default. `RunOptions::retry` can replace the client's admitted default policy. If enabled, the runtime is the single retry owner with an attempt cap, shared token bucket and unchanged deadline. Retry class and safety are separate; no observed semantic output is retried, and possible acceptance requires explicit duplicate-billing-risk approval in the current policy. An endpoint call the provider charges for follows the rule under **Money** in the endpoint section instead. Retry-After cannot shorten a server wait to fit the deadline. `AttemptEvidence::prior_usage_unknown` keeps unknown earlier cost visible. If NeoGraph or another host owns retry, leave SDK retry off.

### Connection reuse

The transport keeps connections for reuse in libcurl's connection cache. Left at libcurl's default, that cache holds four connections per transfer running at the moment a connection is returned to it (libcurl 8.5 to 8.21; 8.22 and later hold two per attached transfer and close only a connection idle for a second, which spares a fast burst but can still lose the connections of transfers that finish more than a second apart), so a burst that drains closes the connections it no longer needs room for, and the next burst of the same size opens them again: one TCP and TLS handshake each. In the transport's burst test (256 requests in bursts at a concurrency of 8, 32 and 128, on libcurl 8.5.0) 32, 56 and 62 requests opened a new connection before the cache was sized, and none after. The transport now sets the cache to hold as many connections as the caller may run transfers at once, across all hosts (`CURLMOPT_MAXCONNECTS`):

- **A `Client`** sizes it to `Options::limits.max_operations`, the most operations it admits at once.
- **`Options::transport.connection_cache_size`** overrides it. Zero (the default) means the value above. A smaller value is honoured and trades reconnects for fewer idle sockets; a value above the admitted `max_operations` ceiling is rejected at `/connection_cache_size`.
- **A `transport::Transport` built directly** has no operation limit of its own. Zero there means the larger of the default `max_operations` and `max_host_connections`; set `connection_cache_size` when you run more transfers than that at once.
- **HTTP/2 and HTTP/3** multiplex requests over few connections, so the size matters less; the same cache holds them.

The cache bounds what is kept, not what may run: no transfer waits for it. `max_host_connections` is the per-host bound on connections, and it still applies. A WebSocket connection is never pooled, but while a session is open it occupies one place in the cache.

## WebSocket sessions

Realtime APIs (Gemini Live, Lyria RealTime, OpenAI Realtime and the like) speak WebSocket. `transport/ws_transport.h` opens an RFC 6455 client session on a `sp::transport::Transport`. The session shares that transport's I/O threads, resolver and TLS settings and costs no thread of its own. A `WsSession` moves whole text and binary messages; the provider protocols (setup messages, audio chunks, turn events) are decoded by [realtime sessions](#realtime-sessions), which run on it.

```cpp
#include <chrono>
#include <transport/ws_transport.h>

sp::transport::Transport transport;
sp::transport::WsRequest request;
request.url = "wss://api.openai.com/v1/realtime?model=gpt-realtime-2.1-mini";
request.headers.push_back({"Authorization", "Bearer " + api_key});
request.deadline = std::chrono::steady_clock::now() + std::chrono::minutes(30);
request.idle_timeout = std::chrono::seconds(60);
sp::transport::WsCallbacks callbacks;
callbacks.on_message = [](sp::transport::WsMessageKind kind, std::string_view message) {
    // Copy what you need; the view ends with the call. Runs on an I/O thread: never block.
};
callbacks.on_done = [](const sp::transport::WsResult& result) { /* exactly once */ };
auto session = sp::transport::open_websocket(transport, std::move(request), std::move(callbacks));
session.send_text(R"({"type":"session.update","session":{"type":"realtime","output_modalities":["text"]}})");
// ... later, from any thread:
session.close();
auto result = session.join();  // result.clean: both Close frames were exchanged
```

- **Connection.** libcurl opens the connection (TCP, TLS with ALPN `http/1.1`, the private CA in `ca_file`), and the session writes the opening handshake and every frame itself. A server that does not answer `101` with the right `Sec-WebSocket-Accept`, or that selects an extension or subprotocol, fails the session with `FailureKind::Protocol`. `WsResult::http_status` keeps its status (for example 401). The handshake offers no extension or subprotocol and sets `Host`, `Upgrade`, `Connection` and the `Sec-WebSocket-` headers itself: a request header of those names is not sent.
- **Sending.** `send_text` and `send_binary` are thread-safe and queue the message. Messages sent before the handshake completes are written, in order, once it has. Text must be valid UTF-8. After `close()` or the end of the session, a send returns false.
- **Receiving.** Fragmented messages arrive whole. A Ping is answered with a Pong of the same payload. A server message larger than `limits.max_message_bytes` (64 MiB by default), a masked server frame, a reserved bit or opcode, or invalid UTF-8 fails the session after a Close frame with 1009, 1002 or 1007.
- **Closing.**
  - `close()` starts the closing handshake. `close_timeout` (5 s) bounds the wait for the server's Close.
  - A server's Close is answered with its code. When it is the first Close of the session it is reported through `on_close`; the answer to the client's own Close is not.
  - The session is `Completed` only after a closing handshake. A connection lost without a Close frame is `Failed` with `close_code` 1006.
- **Bounds.** The absolute `deadline` covers the whole session. The optional `connect_timeout`, `handshake_timeout` (until the `101` head) and `idle_timeout` (no byte in either direction) behave as the HTTP stall bounds do. `cancel()`, destroying the handle and destroying the transport end the session at once, without a closing handshake.

The [Autobahn|Testsuite](../tests/autobahn/README.md) fuzzing server checks the framing and closing behaviour: every case 1 to 10 ends `OK` or `INFORMATIONAL`.

## The host seam

A program that runs its own event loop and has its own HTTP stack (a browser, a Worker, Node, a GUI thread) gives a `Client` both, and the `Client` needs neither threads nor libcurl. The seam is two interfaces in `<runtime/host.h>` (installed with `SchemaProvider::runtime`; `<runtime/client.h>` includes it) and one constructor:

```cpp
#include <runtime/client.h>

class MyExecutor final : public sp::runtime::Executor { /* post, schedule, cancel, now, wall_now, in_thread, shutdown, host_pumped */ };
class MyHttp final : public sp::runtime::HostTransport { /* start, shutdown */ };

auto executor = std::make_shared<MyExecutor>();
auto transport = std::make_shared<MyHttp>(executor);
sp::runtime::Client client(descriptor, sp::runtime::Options::with_api_key(key), executor, transport);
auto operation = client.start(request, run, callbacks);   // returns at once; the host's loop does the rest
```

`Client(descriptor, options, executor, transport)` is defined by `sp_runtime`. A null `transport` throws `descriptor::ConfigError` at `/transport`; a null `executor` is the default worker pool, which a build without threads (`SP_THREADS=OFF`) does not have (`/executor`). The test-only controls (the random source and the libcurl factory) stay private. `capability::HostSeam` in the interface contract says that the loaded library has the seam; a host that supplies its own executor requires it with `require_interface_contract(EXPECTED_INTERFACE_REVISION, capability::HostSeam)`.

- **Executor.** `post(task)` and a timer's task never run inline: they run later, from a turn the executor owns, and a throwing `post` has not accepted the task. `schedule` returns a nonzero id (0 when the executor is stopping), `cancel` of an id that already ran does nothing, `now` and `wall_now` are the clocks the runtime reads, `shutdown` is called once when the `Client` has no operation left, and `in_thread` is true on a thread while it runs one of the executor's tasks. The runtime serializes each operation itself, so an executor may run its tasks on one thread or several.
- **Transport.** `start(HttpRequest, Callbacks)` sends one request and returns the handle of the attempt (`HostAttempt`: `cancel`, `resume`). The request and the callbacks are the types of `<transport/http_transport.h>`: the answer is `on_head` once (status and headers, names lower-cased), `on_body` for each chunk in order, and `on_done` exactly once and last, with a `transport::Result` that says whether the body ended normally (`Completed`) or the attempt was cancelled or failed, and how far the request got (`Stage`), which is what decides whether a failed call may be retried.
  - **Never inline.** No callback runs before `start` returns or from inside another one; a host delivers each from a turn of its loop (posting to the executor is the natural way). A request the host cannot even send is reported through `on_done` from a later turn.
  - **Chunks.** The host hands over the bytes as they arrive, cut anywhere. SSE framing and UTF-8 decoding stay in the runtime (`transport::SseFramer`): an event, a line ending or a multi-byte character may be split across chunks, and the result does not depend on where.
  - **Backpressure.** `on_body` returning false means "not consumed": keep the chunk, read no further, and offer it again after `HostAttempt::resume()`. It is the only flow control.
  - **Time.** The client enforces `HttpRequest::deadline` by cancelling the attempt, so the host need not. The stall bounds (`connect_timeout`, `first_byte_timeout`, `idle_timeout`) are the transport's to honor when it can; `http_version` and `ca_file` are the host's own business and may be ignored. A `file_body` (an upload read from a file) can be refused with `FailureKind::UploadSource` where the host has no files.
  - **Cancel.** `HostAttempt::cancel` is non-blocking and idempotent, and an attempt that had not ended still ends with one `on_done` (`Cancelled`).
  - **Streams, reserved.** `HostTransport::open_stream(WsRequest, WsCallbacks)` and `HostStream` declare the place of a WebSocket (an upgrade to a bidirectional byte stream). Nothing calls them and the default returns `nullptr`; they exist so that adding WebSocket to a host does not change the interface again.
- **Blocking calls are refused.** `Client::complete` (every form), `Operation::join`, the typed `EndpointCall::join` and the realtime `next_event`/`join` wait for work that another thread finishes, and the runtime never runs a loop of its own to do it. They return at once, with nothing sent, when the executor declares `host_pumped()` (the host runs it from the thread that would block) and when the call is made from a thread the runtime or the executor is running a task on. The outcome is a `Failure` of kind `Misuse`, retry safety `NotSent`, and the reason `runtime.blocking.host_pumped` or `runtime.blocking.in_thread` (`sp::runtime::blocking_host_pumped_reason`, `blocking_in_thread_reason`). A host-pumped host calls `start` and takes the outcome from `Callbacks::on_outcome`. An executor that does not override `host_pumped` is not host-pumped, so a threaded program is unaffected.
- **Destruction.** A `Client` destroyed while operations are in flight cancels them. With a host-pumped executor the destructor does not wait for them, because only the host's loop can finish them: it returns, the operations end `Cancelled` when the host pumps next, and the last one to end shuts the transport and the executor down. Keep the executor and the loop alive until then.

### The JavaScript host

`SP_BUILD_JS_HOST=ON` (Emscripten, `SP_THREADS=OFF`) builds `SchemaProvider::js_host` and installs `<runtime/js_host.h>`, a reference implementation of the seam for a JavaScript environment: Node 18+, a browser, a Worker or Deno.

```cpp
#include <runtime/client.h>
#include <runtime/js_host.h>

auto executor = sp::runtime::js::make_executor();                    // queueMicrotask and setTimeout
auto transport = sp::runtime::js::make_fetch_transport(executor);    // globalThis.fetch
sp::runtime::Client client(descriptor, options, executor, transport);
```

- **Executor.** `post` runs a task from a microtask, in order, a bounded batch at a time and then from a timer so that input can arrive; `schedule` is a `setTimeout`; `host_pumped()` is true. It has no threads and belongs to the JavaScript thread that created it.
- **Transport.** One `fetch` per attempt, with `redirect: "manual"` (a redirect is the answer, not followed) and no other optional field (a Worker rejects some), an `AbortController` for `cancel`, and a `ReadableStream` reader that is read one chunk at a time: the next read waits until the runtime consumed the last chunk, which is the backpressure. Every callback is posted to the executor; none runs inside `start` or inside the JavaScript continuation that produced it. `first_byte_timeout` and `idle_timeout` are honored (the idle bound does not run while the runtime holds the stream paused); `deadline` is the client's. A request the environment rejects as malformed fails with `FailureKind::Other` before anything is sent, a file body with `UploadSource`, a failure before a response with `Receive`, one after the head with `Truncated`, and an environment that hides a redirect (a browser reports status 0) with `Protocol`.
- **No suspended stack.** It uses neither Asyncify nor JSPI, and not `<emscripten/fetch.h>`, which sits on `XMLHttpRequest` and does not exist in a Worker or in Node. JavaScript calls into the module from its own event loop and the module returns to it, so a blocking call cannot work and the `Client` refuses it.
- **Browsers.** CORS and key exposure are the page's to decide: an API key in a page's memory is visible to the page's user.
- **Host archive custody handoff (`examples/js-host/custody_handoff.mjs`).** When built with `-DSP_WITH_SODIUM=ON`, an asynchronous host resolves secret material outside WebAssembly and loads it into a `sp::PreResolvedSecretSource` before calling `create_header`, `rotate_header`, `retire_key_in_header` or `NativeArchive::open_custody`:
  - **Handoff.** Secrets must be held in a `Uint8Array` (32 to 64 bytes) and must never be converted to or passed as a JavaScript string (which is immutable and garbage-collected without deterministic zeroing). `handoffSecret` awaits any asynchronous secret provider first, calls `sp_custody_secret_alloc` to obtain an exact-length `sodium_malloc` transfer block in WebAssembly memory, indexes `Module.HEAPU8` fresh after the `await` so an intervening `WebAssembly.Memory.grow` cannot leave a stale detached view, calls `sp_custody_secret_commit` with the key id passed as `(ptr, len)` bytes, and in `finally` zeroes both the `Uint8Array` and the transfer slice of `Module.HEAPU8` (calling `sp_custody_secret_free` if commit did not consume the block).
  - **Explicit clearing.** `PreResolvedSecretSource` retains staged secrets in `sodium_malloc` blocks until overwritten, removed (`remove` / `erase`), cleared (`clear()`), or destroyed (`sp_custody_secret_source_destroy`). Clear or destroy the source as soon as header operations and `NativeArchive::open_custody` complete.
  - **WebAssembly trap rule.** A WebAssembly trap (`WebAssembly.RuntimeError`) terminates execution immediately without unwinding the C++ stack or running destructors (`LockedKeyBuffer`, `CleansedBuffer`, `PreResolvedSecretSource`). After any trap, the host must discard the WebAssembly module instance and its `WebAssembly.Memory` rather than reusing it.
  - **Worker isolation.** In a browser, run the WebAssembly module that holds archive custody inside a dedicated Web Worker rather than on the main document thread so scripts in the page realm do not share direct access to the module's linear memory (`WebAssembly.Memory` / `HEAPU8`).

`examples/js-host` is the wiring above as a module and a Node script (`custody_handoff.mjs` is the secret handoff helper). `tests/js_host_test.mjs` runs the host against an HTTP server of its own, with SSE cut inside events and inside UTF-8 sequences, cancellation, deadlines, an idle stream, backpressure, a destroyed `Client`, and the archive custody secret handoff across memory growth.

## Single-thread and WebAssembly hosts

`sp_runtime` and the layers below it build without libcurl and, with `SP_THREADS=OFF`, without threads; the [README](../README.md#build-options-and-webassembly) lists the options and the Emscripten recipe. Such a build is for a host that runs everything on one thread and pumps its own event loop (a browser, a Worker, Node), and it differs from the native one in these ways.

- **The transport is the host's.** `Client(descriptor, Options)` lives in `sp_transport`, which needs libcurl and threads, so it does not exist here. Construct the `Client` with `Client(descriptor, Options, executor, transport)` and give it the host's [executor and HTTP transport](#the-host-seam); `SP_BUILD_JS_HOST` builds both for a JavaScript environment.
- **No default worker pool.** With `SP_THREADS=OFF` a `Client` needs an executor the host supplies. Without one, construction throws `descriptor::ConfigError` at `/executor`; it never tries to start threads. An executor must not run a posted task inline, and `in_thread()` must be true while it runs one.
- **Blocking calls are refused.** `Client::complete()`, `Operation::join()`, the typed `EndpointCall::join()` and the realtime session's `next_event()`/`join()` would wait on a condition variable that nothing can signal when the only thread is the one waiting. An executor that is pumped by that thread says so (`host_pumped()`), and the calls return a `Misuse` failure at once (`runtime.blocking.host_pumped`). Use `Client::start()` with `Callbacks`, and let the host loop deliver them. The destructor of a `Client` does not wait either.
- **Realtime sessions are not available.** They run over the libcurl transport. The host transport reserves a place for the WebSocket they need (`HostTransport::open_stream`) and nothing implements it yet.
- **Directory-backed archive custody is refused; host-backed custody uses a pre-resolved secret source.** The file backend (`archive_fs` in `core/native_archive_fs.h`) needs an atomic no-replace rename and file ownership checks that WebAssembly does not have, so `NativeArchive::provision` and `NativeArchive::open` return an `Error` of kind `Unsupported` with `RetrySafety::NotSent` and a fixed message that names no path. Host-backed custody (`create_header`, `rotate_header`, `retire_key_in_header`, `NativeArchive::open_custody`, `seal`, `open` in `<core/native_archive_custody.h>`, enabled with `-DSP_WITH_SODIUM=ON`) takes its keys from `sp::PreResolvedSecretSource`, populated natively with `put(key_id, bytes)` or from JavaScript through `sp_custody_secret_*` and `examples/js-host/custody_handoff.mjs`. Keys must be passed as `Uint8Array` bytes (never JavaScript strings), copied into a fresh `Module.HEAPU8` view after any `await`, and wiped in `finally`; after a WebAssembly trap the host must discard the module instance and its `WebAssembly.Memory`, and browser deployments must isolate the custody module in a dedicated Web Worker.
- **Entropy comes from the host.** `sp::crypto::random_bytes` calls `getentropy` in chunks of at most 256 bytes (Web Crypto or Node's `crypto` under Emscripten, `random_get` under WASI) and returns `false` if the host has none. Multipart boundaries, Gemini local call ids and archive keys use it. A platform with no entropy source does not compile.
- **Exceptions.** The Emscripten build uses `-fexceptions`, exported with the CMake targets.

A consumer must be compiled with the same thread setting as the SchemaProvider it links: Asio is header-only, and a translation unit that includes it with `ASIO_DISABLE_THREADS` while the library was built without it (or the reverse) violates the one-definition rule without any diagnostic. The installed `sp/build_config.h` records the setting (`SP_BUILD_THREADS`). Every SchemaProvider header includes it, and it stops compilation (`#error`) of a translation unit that disagrees: a single-thread build requires `ASIO_DISABLE_THREADS` (and no `-pthread` under Emscripten), a threaded build forbids it. The `SchemaProvider::*` CMake targets export `ASIO_DISABLE_THREADS` in a single-thread build, so a CMake consumer agrees by construction; a consumer with its own flags must set the same. The check covers translation units that include a SchemaProvider header; a unit that includes only Asio has to be built with the same definition by its owner.

## Outcomes, raw data and nullable usage

Retain the result owner, then inspect its variant. A `Failure` retains `PartialCompletion`: already observed messages, nullable usage, optional stop, wire envelope and raw observations. Partial text is not a successful completion and partial tool fragments are not executable calls.

```cpp
#include <iostream>
#include <json/json.h>
#include <runtime/client.h>

void inspect(const sp::runtime::Result& result) {
    if (const auto* failure = std::get_if<sp::Failure>(result.get())) {
        const auto& error = failure->error;
        // Log only safe_message and approved scalar classification, not raw bodies.
        std::cerr << error.safe_message << " (HTTP " << error.http_status << ")\n";
        const auto& partial = failure->partial;
        // Retain result if partial.messages/raw_events must outlive this call.
        (void)partial;
        return;
    }
    const auto& completion = std::get<sp::Completion>(*result);
    const auto& usage = completion.usage;
    if (usage.input_total) {
        auto tokens = usage.input_total->value;  // uint64_t, including known zero
        auto evidence = usage.input_total->evidence;  // Reported or Derived
        (void)tokens;
        (void)evidence;
    } // Absence remains unknown: do not value_or(Count{}) for billing.
    for (const auto& raw : completion.raw_events) {
        auto owner = raw.payload;  // Shared Document owner can be retained.
        if (owner) {
            auto view = owner->root();  // Borrowed only while owner lives.
            (void)view;
        }
    }
}
```

`Error::safe_message` is fixed per `ErrorKind` (every `ProtocolCorrupt` reads `invalid response protocol`), so it never carries vendor text or payload bytes, and it says nothing about which check failed. `Error::reason` does: a stable code of lower-case dotted segments, `<source>.<subject>.<problem>`, for the check of the SDK that failed. Examples: `responses.event.unsupported` (an event type the codec does not know), `chat.finish_reason.invalid`, `messages.delta.type_required`, `gemini.part.text_invalid`, `interactions.identity.changed`, `accumulator.part.delta_invalid` (a decoder's events broke the part lifecycle), `sse.utf8.invalid` (the stream is not valid UTF-8) and `transport.protocol` (HTTP-level protocol failure). Every decoder failure carries one, whatever its kind (`ProtocolCorrupt`, `Unsupported`, `ResourceLimit`, `Truncated`), and so does an in-band vendor error, which names the path it arrived by (`chat.remote.error_event`) next to its `vendor_code`. So does a request the SDK refuses before dispatch. `Client::prepare` replaces the encoder's text with the generic text of its kind (`invalid request`, `unsupported operation`), and the code names the check: `request.<area>.<check>`, where the area is the family encoder (`request.messages.temperature_is_prohibited_for_this_model`) or a check the encoders share (`request.choice.output_cap_exceeds_admitted_model_limit`, `request.media.media_payload_exceeds_the_decoded_size_limit`). A codec's `encode()` called directly returns the encoder's own text and no code. The code comes from a fixed table in the SDK, keyed by the decoder's own failure string, and is never built from the response, so it holds no vendor text, payload bytes or model output; it is not appended to `safe_message`. It is empty when no check of the SDK failed: transport and HTTP-status failures (including a close the transport reports while a decoder was still reading) keep using `kind`, `http_status` and `vendor_code`. `vendor_code` is the provider's machine-readable code for its own refusal. It is the value the error policy (`config/error-policy.json`) lists, which also sets `kind` and `retry_class`. Otherwise it is any value with the shape of a machine code, kept without changing the classification: Google's `details[].reason`, then its `status` (UPPER_SNAKE, such as `INVALID_ARGUMENT` or `NOT_FOUND`); Anthropic's `error.type`; OpenAI's `error.code`, then `error.type` (lower_snake). Each is at most 64 characters. Free text never has that shape, so a vendor message never reaches the error. A blocked Gemini answer carries its `finishReason` or `blockReason` (`SAFETY`, `PROHIBITED_CONTENT`), which `partial.stop->raw` also holds. Log it next to `safe_message` and put it in a field report. A code is the identity of a check: the decoder's wording may change, the code does not, and a new check adds a code. The linked library advertises the member as `sp::capability::ErrorReason`, which `RequiredProvider` includes, so a consumer's `require_interface_contract(sp::EXPECTED_INTERFACE_REVISION, sp::capability::RequiredProvider)` call refuses a library whose `Error` is smaller.

`Usage` distinguishes input/output/total, provider-reported total, uncached input, cache reads/writes and reasoning counts. `stage` is Missing/Partial/Final; `quality` is Consistent/Inconsistent with conflict details. Do not sum cache/reasoning bands into totals again without applying that family's inclusion rules. Do not substitute reported totals with derived ones or turn an absent count into zero. Error `attempt` and Completion `attempt` carry dispatched-attempt evidence, independent of token usage. A call that is cut off (cancelled, past its deadline, reset) keeps the usage the provider had reported before the cut, and nothing more: stage `Missing` with every counter absent when it had reported nothing, which is *no usage evidence* and not zero, and stage `Partial` when it had, whose counters are only what was seen so far. Neither is ever `Final`, so neither settles a call; a host decides what to hold or charge for it. A streamed Messages call reports its output count only through `message_delta`, because the output count in `message_start` is a placeholder (the first token, often none): a stream cut before that has the input counters, labelled partial, and no output counter.

Read-only projections shorten the common reads and do not replace the variants. `Message`, `Completion` and `PartialCompletion` have `joined_text()` (the `Text` parts in order; refusal, thinking, tool and media parts are not text), `joined_thinking()`, `first_refusal()`, `executable_tool_calls()` (only `ToolCallKind::ClientExecuted`; `ServerExecuted` and `ApprovalRequest` calls and `InvalidToolCall` never appear), `invalid_tool_calls()` and `has_invalid_tool_calls()`. `sp::is_completion`, `is_failure`, `as_completion`, `as_failure`, `as_error` and `joined_text` take an `Outcome` or a `Result` (a null `Result` answers false, null or empty). A `Failure`'s partial has the same projections, and partial text or tool fragments stay non-executable as above. `first_refusal()`, `executable_tool_calls()`, `invalid_tool_calls()` and the `as_*` pointer accessors borrow from the owner and are deleted on a temporary: bind the `Completion` or the `Result` to a variable first, and keep it alive while you use what they return.

`Usage::input_total_value()`, `output_total_value()`, `reasoning_value()`, `total_tokens_value()` and `cost_nano_usd_value()` return the bare number of one counter, and `nullopt` for an unknown one, never zero. They drop `Count::evidence` (Reported or Derived) and say nothing about `Usage::stage`, `quality` or `conflicts`, so a partial or inconsistent usage looks like a final one; read those fields, or the `Count` itself, before you settle or bill on a value. `total_tokens_value()` prefers `total` and falls back to `provider_reported_total`. `cost_nano_usd_value()` is the provider-reported USD total, present only when its status is `Available`, and is not an invoice.

`input_uncached` follows one rule in every family: it is `input_total − cache_read − cache_write`, marked `Evidence::Derived`, once `input_total` and `cache_read` are reported. A reported `cache_write` is always subtracted. An absent one counts as zero only where the wire has no cache-write counter that it always reports: Chat on origins other than a declared OpenRouter origin, Responses (direct OpenAI reports `input_tokens_details.cache_write_tokens`, OpenRouter omits it), Generate and Interactions. A declared OpenRouter Chat origin always reports `prompt_tokens_details.cache_write_tokens`, so when that counter is missing there `input_uncached` stays unknown. Messages reports the exclusive `input_tokens` itself (`Evidence::Reported`) and derives `input_total` from it plus both cache bands, so the identity holds by construction. Generate omits `cachedContentTokenCount` when nothing was read from cache; the SDK does not infer a zero read from that omission, so `input_uncached` is then unknown. Cache bands that exceed `input_total` are a conflict and leave `input_uncached` unknown.

`Usage::extra` holds unmapped vendor counters: integer counters that have no typed slot. It never repeats a typed counter or carries money, and its entries are not to be summed with the typed slots, because many are subsets, breakdowns or alternative views of them. Chat and Responses keep every other nonnegative integer usage leaf under its dotted wire path (for example `prompt_tokens_details.video_tokens`), while Chat's earlier names `input_audio`, `audio_tokens`, `accepted_prediction_tokens` and `rejected_prediction_tokens` are unchanged. Interactions omits `total_input_tokens`, `total_cached_tokens`, `total_thought_tokens` and `total_tokens` (they are `input_total`, `cache_read`, `reasoning` and `provider_reported_total`), keeps `total_output_tokens` (the response-only count; `output_total` is it plus `total_thought_tokens`, so the two differ whenever thoughts are reported) and `total_tool_use_tokens` (no typed slot), and keys modality breakdowns by name, as Generate does: `input_tokens_by_modality.text`. Generate derives `reasoning` zero (`Evidence::Derived`), `output_total` and `total` when `thoughtsTokenCount` is omitted but `totalTokenCount` equals `promptTokenCount` plus `candidatesTokenCount` with no nonzero `toolUsePromptTokenCount`; a larger total or a nonzero tool-use prompt count leaves them unknown. When the output budget is spent while thinking, `usageMetadata` has `promptTokenCount`, `thoughtsTokenCount` and `totalTokenCount` but no `candidatesTokenCount`; Generate then derives `output_total` as the total minus the prompt count and `total` from it, both `Evidence::Derived`, so such a call can still be settled from usage (a total below the prompt count, or thoughts beyond what the total leaves, is a conflict instead, and a nonzero tool-use prompt count leaves them unknown).

`Completion::raw_events` and `wire_envelope` retain owned JSON observations; failures keep their partial equivalents. A vendor 400 on Chat or Responses that names the member it refused (OpenAI's `error.param` with the code `unsupported_parameter` or `unsupported_value`) repeats that name in `Error::safe_message`, for example `invalid request: unsupported parameter 'max_tokens'`; only a plain lowercase member name is kept, never the vendor's message. A bounded non-2xx body may appear as `RawWire` type `http.error`, a diagnostic label rather than vendor message type. Retention is bounded by configured resources, not an unlimited wire dump. `Document` owns JSON; `Value`, string views and iterators borrow it. Raw JSON is not automatically safe to log, nor does it grant native replay authority. Text extraction is a presentation projection: keep the original outcome for storage/accounting/native continuation.

`Options::limits.max_error_bytes` bounds only the error bytes the runtime buffers and parses itself to classify a failure: a non-2xx body, or an in-band error the codec did not admit as a document. An in-band failure the codec already admitted under the response bounds is classified from that document whatever its size. A Responses `response.failed` repeats the whole output, so after a hosted image it is megabytes long; it still fails as `RemoteFailure`, or with the kind, retry class and `vendor_code` of an admitted error code, not as `ResourceLimit`.

Inspect `StopReason::kind` and `raw` rather than assuming all completions mean natural end. Length, refusal, filter, tool use and server pause retain different meanings. Execute only a sealed `sp::ToolCall` with `kind == ClientExecuted` under your host's tool policy. `InvalidToolCall`, `ServerExecuted` and `ApprovalRequest` do not authorize tool execution.

At the semantic event boundary, an otherwise natural `EndTurn` with non-server tool-call intent becomes `ToolUse`, including calls whose arguments later remain `InvalidToolCall`. The Stop event and final outcome use the same normalized kind. Specific MaxTokens/filter/unknown stops remain specific, and server-executed tools alone do not create client execution intent. A ToolUse stop never repairs malformed arguments into an executable call.

**Messages response metadata.** A code-execution `container` and cache `diagnostics` stay in `raw_events`; read `container.id` and `container.expires_at` there. Server-side `context_management` or `input_transformations` that changed the answer still fail the call as `Unsupported`.

### Stop reasons

A family's stop table gives the kind of the provider's stop value: the descriptor policy's `stop_reasons` rows with the descriptor's additions, which `ValidatedDescriptor::stop_mappings()` lists. A value that table has no row for takes the embedded policy's row for the family, so a custom policy that leaves an embedded row out does not change how that value decodes. `ValidatedDescriptor::stop_kind(raw)` answers with the same lookup, so it says what the codecs decode. Chat reads its `finish_reason` there, Messages its `stop_reason`, Responses the `status` of a completed answer and the `incomplete_details.reason` of an incomplete one, and Generate its `finishReason`. Under `EndTurn`, a Responses answer with a function call or a refusal is `ToolUse` or `Refusal`, and a Generate candidate with a function call is `ToolUse`. An incomplete Responses answer is never `EndTurn`, `ToolUse` or `Refusal`: a row that would give it one of those reads as `Unknown`. Interactions and realtime sessions have no table for their lifecycle statuses and map them in code: Interactions `completed`, `requires_action` and `incomplete` (`EndTurn`, `ToolUse`, `MaxTokens`), and an OpenAI realtime `response.done` `completed` (`EndTurn`), with `cancelled` as `Unknown` with the raw value `interrupted`. A realtime `incomplete` response is read by the `status_details.reason` it states, so a blocked response does not read as a truncated one: `content_filter` is `ContentFilter` and `max_output_tokens` is `MaxTokens`, with the reason as the raw value, and without a reason it is `MaxTokens` with the raw value `incomplete`.

A value neither table lists, or a status or reason the code does not map, is delivered as `StopKind::Unknown`, with the provider's value in `StopReason::raw`; an incomplete Responses answer keeps its `incomplete_details` in `StopReason::details`. It is not a failure, and it is never `EndTurn`. An Interactions status update with such a status changes nothing and stays in `raw_events`; the terminal resource decides the stop. A realtime `response.done` with such a status or reason ends a turn even when the response carried no content. Values are matched exactly, so another spelling (another letter case) is such a value.

A failure stays a failure, and a failure-class word (`error`, `failed`, `cancelled`, `incomplete`, whose meaning the codecs decide in code) is never read as an unknown value:
- **Terminals.** An `error`, `failed` or `cancelled` terminal fails, apart from the `cancelled` that answers an Interactions cancel request.
- **Stop values.** A failure-class word is a failure in every family. A Chat `finish_reason`, a Messages `stop_reason` or a Generate `finishReason` of `error` or `failed` fails as `RemoteFailure` (`chat.remote.failure_terminal`, `messages.remote.failure_stop`, `gemini.finish_reason.failure`), one of `cancelled` as `Cancelled` (`chat.finish_reason.cancelled`, `messages.stop.cancelled`, `gemini.finish_reason.cancelled`) and one of `incomplete` as `Unsupported` (`chat.finish_reason.unsupported`, `messages.stop.reason_unsupported`, `gemini.finish_reason.unsupported`). No stop of a table kind is emitted for the word (Generate's stop is `Unknown` with the word as its raw value). In a buffered response the word is decided before anything is sealed. In a stream, parts sealed before the word arrived, a completed tool call among them, stay in the failure's `partial`, as with every streamed failure, and a host does not execute the tool calls of a failed response. A Chat usage tail with such a word fails the call after the stop of the chunk before it.
- **Responses.** An incomplete answer whose reason is `error`, `failed` or `cancelled` fails as `Unsupported` (`responses.incomplete.reason_unsupported`).
- **Interactions.** A status update with `failed` or `cancelled` ends the stream as before, and one with another failure-class word fails as `Unsupported` (`interactions.status.update_unsupported`); `incomplete` is a status of the lifecycle and changes nothing. A terminal resource with `error` fails as `Unsupported`.
- **Realtime.** A `failed` response reports `ProviderError`, and a turn it ends is `Unknown` with the raw value `failed`. An `error` response reports `ProviderError` the same way, but commits no turn, with or without content, and what it carried does not reach the next turn.
- **Generate.** A candidate that ends as `ContentFilter` fails. One that ends with `MISSING_THOUGHT_SIGNATURE` or `MALFORMED_RESPONSE` fails before the stop table is read: whatever row a policy or descriptor gives the value, the stop is `Unknown` and nothing the candidate carried is sealed, so no call in it is executable.
- **Messages.** A `stop_details` type other than `refusal` fails.

For a caller, `Unknown` means that the provider ended the answer in a way the SDK cannot name. The content is delivered and was billed, but it is not a natural end: read `raw` before you treat the answer as finished, and do not execute or continue on it as if it were `EndTurn`.
- **Native replay.** In Responses, Generate and Interactions an answer gets a native seal only under `EndTurn`, `ToolUse` or `Refusal`, so a continuation that replays an `Unknown` answer natively is `ReplayIneligible`. Chat and Messages do not decide the seal by the stop kind.
- **Tool calls.** A Generate function call under a stop other than `EndTurn` or `ToolUse`, `Unknown` included, is an `InvalidToolCall`.
- **Jobs.** `jobs::interaction_state` reports a background interaction with an `Unknown` stop, other than `cancelled`, as `jobs::Status::Unknown`, with the status in `raw_status`.

## Native continuation and persistence

A completed `sp::Message` can own both typed parts and an immutable `NativeReplay` sidecar. Native state includes signed thinking, encrypted reasoning and thought signatures that cannot be reconstructed safely from portable text or editable JSON. Keep the whole ordered message, unchanged, with its sidecar and wire output.

For a Responses tool continuation, retain the original request prefix, tool declarations and controls, then append the real completed messages and a tool result:

```cpp
// first is a successful result of client.complete(request, run).
// request is the original sp::responses::Request with the declared client tool.
const auto& completion = std::get<sp::Completion>(*first);
request.messages.insert(request.messages.end(),
                        completion.messages.begin(), completion.messages.end());
sp::Message tool_result;
tool_result.role = sp::Role::Tool;
tool_result.parts.emplace_back(sp::ToolResult{call_id, "42", false});
request.messages.push_back(std::move(tool_result));
auto second = client.complete(std::move(request), run);
```

Here `call_id` must be the genuine completed client `ToolCall::id`, and `"42"` is an illustrative authorized host tool result. The host must select/check the call before execution. Keep the complete original request prefix before the first consuming call, then append returned messages; assistant-only history, including archive-restored assistant history without its original prefix, is insufficient. Reuse admitted descriptor/model/scope and bound reasoning/tool/content controls. Output generation cap is per-call admission and may change without changing replay configuration; its new effective value still needs resource and host budget admission. Preserve the original deadline for one host budget; a new deadline belongs only to a separately admitted operation.

The native gate checks descriptor/origin, model, original prefix, bound control/scope and completed content. Edited/reordered carry, incomplete/invalid calls and foreign native origins reject before sending. Output cap and documented per-turn tool selection/cursor behavior are not permission to edit bound reasoning or content. Local retention/remote acceptance does not prove vendor cryptographic validation. The explicit Generate portable-history path above imports no native authority; general cross-origin equivalence/Drop/Demote remain unavailable.

In-memory continuation requires no archive. Durable genuine native history uses `<core/native_archive.h>` (directory-backed v3 custody) or `<core/native_archive_custody.h>` (host-backed encrypted custody with `spna4:` record references):

- `NativeArchive::provision(directory, independent_key_file, owner_scope, descriptor)` creates protected owner-only directory custody explicitly.
- `NativeArchive::open(...)` opens existing directory custody without renewing/resetting it.
- `save(messages, binding)` returns a variant of opaque reference or `Error`; `load(reference, binding)` returns messages or `Error`. Check every arm.
- `NativeArchive::open_custody(header_bytes, key_source, owner_scope, descriptor, limits)` opens host-backed encrypted custody (`seal` and `open`); see [Host-native archive custody](#host-native-archive-custody) below.

Archive v3 records and `spna3` references authenticate **local custody**, using an independent key and descriptor/owner/binding facts. They are not encryption, export bundles, vendor-issuer authentication or financial grants. Old v2 references reject rather than upgrading. Protect directory and key separately; never publish native leaves. JSON imports and portable message exports cannot mint the sidecar. NeoGraph owns durable checkpoint/budget integration; the archive does not create graph or dispatch authority.

Interface 4 does not rename this archive format: it remains v3/`spna3`. The new admitted policy/control identity can make older policy-bound archive records honestly `ReplayIneligible` even though their storage format is readable. Format equality is not replay compatibility; do not rebind, relabel or repair old native records to make them pass.

### Host-native archive custody

When the host owns durable storage (SQLite, PostgreSQL, IndexedDB, an object store or a checkpoint table) or manages wrapping keys in a KMS, Vault, OS keychain or JavaScript secret store, `<core/native_archive_custody.h>` and `<core/native_archive.h>` provide encrypted, authenticated record custody without touching the local filesystem:

- **Encoding.** Custody structures are byte sequences of fields in a fixed order. A number is 8 bytes, unsigned and big-endian. A text field is its byte length as such a number, followed by the bytes. `store_id` and `descriptor_identity` are 32 raw bytes each. The six `sp.native.archive.custody.*.v1` domain strings below and the reference prefix `spna4:` are constants of format version 1, compiled into the library from `src/core/native_archive_custody_format.h`; the descriptor domain `sp.native.archive.descriptor.v2` is shared with directory custody. Each domain enters a structure, an HKDF info or a hash input as a text field.
- **Limits.** Zero fields of `HostCustodyLimits::archive` resolve from the descriptor's policy resources, and a value above them is refused. `parse_header` and `serialize_header` take no descriptor and resolve from the built-in policy. `HostCustodyLimits::max_epochs` of zero resolves to `max_epochs` in `config/archive-custody.json` (`4096`), embedded at build time; a caller may lower it but not raise it. `max_epochs` is not stored in the header, and every header read checks `current_epoch` against the resolved value, so a library built with a lower `config/archive-custody.json` value, or a call with a lower `max_epochs`, refuses a header with more epochs as `CustodyFault::CorruptHeader`, `parse_header` included. Below, `max_bytes` is the resolved `NativeArchiveLimits::max_bytes`.
- **Store header (`StoreHeader`, format version `1`).** The header bytes are a body followed by the 32-byte `header_tag`, at most `max_bytes` in all. The body holds, in order:
  - the text `sp.native.archive.custody.header.v1` and `format_version` (`1`);
  - `store_id`, 32 random bytes drawn by `create_header`;
  - `owner_scope` as text (1 to `max_bytes` bytes);
  - `descriptor_identity`, the SHA-256 descriptor binding that directory custody also uses (over the domain `sp.native.archive.descriptor.v2`, the descriptor's id, revision, family, base URL, buffered and streaming paths, policy identity, headers, request members, usage path and stop mappings);
  - `current_epoch` (1 to `max_epochs`), then the number of epoch entries, which must equal `current_epoch`;
  - for each epoch from `1` to `current_epoch` in order: `epoch`, `wrapping_key_id` as text and `wrapped_dek` as text (each 1 to `max_bytes` bytes).
- **Header tag.** `header_tag` is HMAC-SHA256 over the body. Its 32-byte key is HKDF-SHA256 Expand of the current epoch's DEK, used directly as the pseudorandom key, with the text field of `sp.native.archive.custody.header-tag.v1` as info. `create_header` tags with epoch 1's DEK, `rotate_header` with the new epoch's DEK and `retire_key_in_header` with the current epoch's DEK.
  - Only `rotate_header`, `retire_key_in_header` and `NativeArchive::open_custody` verify `header_tag`. Each unwraps the current epoch's DEK through the key source, compares the recomputed tag in constant time and returns `CustodyFault::Tampered` on a mismatch.
  - `parse_header(header_bytes, limits = {})` and `unwrap_requests` hold no key and do not verify `header_tag`. `parse_header` checks the structure only (`CustodyFault::CorruptHeader`). What either returns is unauthenticated and must not be treated as custody state before `open_custody` succeeds.
  - `serialize_header(header, limits = {})` neither computes nor verifies a tag: it writes the body and the `header_tag` it is given, then parses the result again.
- **Key hierarchy.** Each epoch has its own 32-byte data key (DEK), drawn at random when the epoch is created. The key source wraps each DEK under the key that the entry's `wrapping_key_id` names, with the epoch AAD as associated data: the text `sp.native.archive.custody.epoch-aad.v1`, the header format version (`1`), `store_id`, `owner_scope` as text, `descriptor_identity`, `epoch` and `wrapping_key_id` as text. Records are encrypted directly under the DEK of their epoch; there is no per-record key. After every wrap, the library unwraps the new `wrapped_dek` again through the key source and requires the same DEK: an unwrap that fails authentication or gives another DEK is `CustodyFault::InvalidKeyMaterial`, and any other fault the source reports (such as `KeyNotFound`, `Unauthorized`, `SourceUnavailable` or `SourceRateLimited`) is returned as the source reported it.
- **Creating a header and staging keys.**
  - `create_header(source, owner_scope, descriptor, limits = {})` draws `store_id` and epoch 1's DEK, wraps the DEK under `source.active_key_id()`, and returns `CustodyOutcome<std::string>` with the header bytes.
  - `unwrap_requests(header_bytes, owner_scope, descriptor, limits = {})` parses the header, compares `owner_scope` and `descriptor_identity` with the caller's (`CustodyFault::Tampered` on a mismatch), and returns `CustodyOutcome<std::vector<UnwrapRequest>>` with the `(key_id, epoch_aad, wrapped_dek)` of every epoch, so an asynchronous host can stage the required keys before calling `NativeArchive::open_custody`.
- **Key rotation and retirement.**
  - `rotate_header(current_header_bytes, source, target_key_id, owner_scope, descriptor, limits = {})` compares `owner_scope` and `descriptor_identity`, unwraps the current epoch's DEK and verifies `header_tag`, and refuses with `CustodyFault::EpochLimit` when `current_epoch` has reached `max_epochs`. It then draws a DEK for `current_epoch + 1`, wraps it under `target_key_id` (or `source.active_key_id()` when `target_key_id` is empty), appends the entry, and returns the new header bytes, tagged with the new DEK. Earlier entries are carried over unchanged. Persist the new header atomically in your store and open a new `NativeArchive` with `open_custody` so subsequent `seal` calls encrypt under the new epoch while earlier epochs remain readable by `open`.
  - `retire_key_in_header(current_header_bytes, retired_key_id, source, owner_scope, descriptor, limits = {})` makes the same comparisons and verifies `header_tag`. It refuses with `CustodyFault::KeyInUse` when `retired_key_id` is the current epoch's `wrapping_key_id`. Otherwise it unwraps the DEK of every epoch wrapped under `retired_key_id` and wraps it again under the current epoch's `wrapping_key_id`, with that epoch's AAD rebuilt for the new key id. The DEKs do not change, so sealed records need no re-encryption. When no epoch is wrapped under `retired_key_id`, it returns the header bytes unchanged. Otherwise persist the returned header atomically in your store in place of the previous one. Retirement does not change the key source's active key.
  - **Retiring a key without losing the store.** `retire_key_in_header` unwraps the epochs of the retired key and wraps them under the current key, so the key source must hold both keys while it runs. `NativeArchive::open_custody` unwraps the DEK of every epoch and stops at the first one the key source cannot unwrap (`PreResolvedSecretSource` reports `CustodyFault::KeyNotFound` for a removed secret); there is no partial open. A header that still has an epoch wrapped under a destroyed key therefore no longer opens, and no record of the store opens through it. Retire a key in this order:
    1. Make the new key the source's active key (for `PreResolvedSecretSource`, `put` its secret and call `set_active_key_id`), so that `create_header` and a `rotate_header` with an empty `target_key_id` no longer wrap under the key being retired.
    2. Call `rotate_header`, which adds an epoch wrapped under the new key, and persist the returned header atomically. While the current epoch's `wrapping_key_id` is the key being retired, retirement returns `CustodyFault::KeyInUse`.
    3. Call `retire_key_in_header` while the source still holds the retired key, and persist the returned header atomically in place of the previous one.
    4. Destroy the retired key only when no header the host may still open (including copies, replicas and backups) has an epoch wrapped under it. Every header from before step 3 still needs that key.
- **Opening custody, sealing and opening records (format version `1`, references `spna4:`).**
  - `NativeArchive::open_custody(header_bytes, source, owner_scope, descriptor, limits = {})` parses the header, compares `owner_scope` and `descriptor_identity`, unwraps the current epoch's DEK and verifies `header_tag`, then unwraps the DEK of every earlier epoch through the key source. It keeps all DEKs in one `sodium_malloc` block for the life of the archive and returns `CustodyOutcome<std::shared_ptr<NativeArchive>>`.
  - `archive->seal(messages, binding = {})` serializes `messages` into a wiping `CleansedBuffer`, with the message encoding of directory custody records: at most `max_messages` messages and `max_parts` parts, and a message with a native sidecar must be valid for archiving and match the archive's descriptor and policy identity. It encrypts that plaintext with XChaCha20-Poly1305-IETF under the current epoch's DEK, a random 24-byte nonce and the record AAD, and returns `CustodyOutcome<SealedRecord>`.
    - The record AAD is the text `sp.native.archive.custody.record-aad.v1`, the record format version (`1`), `store_id`, `epoch`, `owner_scope` as text, `descriptor_identity` and `binding` as text. `binding` is opaque bytes, at most `max_bytes`.
    - The record bytes (`SealedRecord::bytes`) are the record format version (`1`), `epoch`, the 24-byte nonce, and the ciphertext with its 16-byte tag as a length-prefixed field: 48 bytes of framing. `store_id`, `owner_scope`, `descriptor_identity` and `binding` are not stored in the record; the AAD binds them.
    - The reference (`SealedRecord::reference`) is `spna4:` followed by the 64 lowercase hex digits of SHA-256 over the text field of `sp.native.archive.custody.record-ref.v1` and then the record bytes.
  - `archive->open(reference, bytes, expected_binding = {})` checks, in this order: `expected_binding` is at most `max_bytes` (`CustodyFault::InvalidInput`); `bytes` is at most `max_bytes` plus 64 bytes (`CustodyFault::CorruptRecord`); `reference` has the `spna4:` form and is the reference of `bytes` (`CustodyFault::Tampered`); `bytes` parses as a record (`CustodyFault::CorruptRecord`); the record's epoch has a DEK in this archive (`CustodyFault::Tampered`; an archive holds the DEKs of the epochs in the header it was opened from, so a record sealed after a later rotation needs an archive opened from the newer header); the ciphertext authenticates against the record AAD rebuilt from the archive's `store_id`, `owner_scope` and `descriptor_identity`, the record's epoch and `expected_binding` (`CustodyFault::Tampered`); and the plaintext decodes into messages that pass the native checks (`CustodyFault::CorruptRecord`).
  - Directory-backed and host-backed modes do not mix. `save` or `load` on an archive opened with `open_custody` returns the directory archive's `ErrorKind::Permission` error. `seal` or `open` on an archive opened with `provision` or `open` returns `CustodyFault::InvalidKeyMaterial` (`archive.custody.key_invalid`).
- **Key sources, secret sources and `PreResolvedSecretSource`.**
  - `KeySource` is the synchronous wrapping interface (`active_key_id()`, `wrap_dek(key_id, epoch_aad, dek)`, `unwrap_dek(key_id, epoch_aad, wrapped_dek, dek_out)`). An external source (a KMS, Vault or HSM) uses its own wrapping scheme and returns `wrapped_dek` as opaque bytes. It should bind `epoch_aad` as encryption context or AAD, and return `CustodyFault::SourceUnavailable` or `CustodyFault::SourceRateLimited` on transient network or quota failures.
  - `make_hkdf_key_source(secret_source)` builds an in-process `KeySource` over a `SecretSource` (`active_key_id()`, `load_secret(key_id, SecretBuffer& out, std::size_t* written_size)` writing 32 to 64 secret bytes into `LockedKeyBuffer<64>`). Its key-encryption key (KEK) is HKDF-SHA256: Extract with `store_id`, read from the epoch AAD, as salt and the secret that `key_id` names as input key material, then Expand to 32 bytes with the text field of `sp.native.archive.custody.kek.v1` as info. Its `wrapped_dek` is 72 bytes with no envelope header: a random 24-byte nonce, then the XChaCha20-Poly1305-IETF encryption of the 32-byte DEK under the KEK with `epoch_aad` as associated data, then the 16-byte tag. A different secret under a `key_id` the source knows derives a different KEK, so the unwrap fails with `CustodyFault::Tampered`, and the error carries no `key_id`; only an unknown `key_id` gives `CustodyFault::KeyNotFound`.
  - `CustodyOperationScope(KeySource& source)` is an RAII scope entered by `create_header`, `rotate_header`, `retire_key_in_header` and `NativeArchive::open_custody` (and usable directly around custom batch calls). While one or more scopes are open on an HKDF `KeySource`, the KEK for each `(store_id, key_id)` is derived from the `SecretSource` once and cached in `sodium_malloc` memory (two concurrent first uses of the same pair may each load the secret and derive the KEK, and one result is cached); when the last scope exits, all cached KEKs are wiped. The unwrap check after a wrap derives the KEK from the secret again instead of using the cache.
  - `PreResolvedSecretSource` implements `SecretSource` with one `sodium_malloc` block per staged secret (`set_active_key_id`, `put(key_id, data, size)`, `put(key_id, bytes)`, `remove`/`erase`, `clear`). A block is wiped and freed when its secret is overwritten or removed, on `clear()`, and when the `PreResolvedSecretSource` is destroyed.

```cpp
#include <core/interface_contract.h>
#include <core/native_archive.h>
#include <core/native_archive_custody.h>

// Verify that the loaded sp_core binary was built with libsodium custody support.
const auto contract = sp::core_interface_contract();
if ((contract.capabilities & sp::capability::HostArchiveCustody) == 0) {
    // Built with -DSP_WITH_SODIUM=OFF.
}

auto secrets = std::make_shared<sp::PreResolvedSecretSource>("k1");
secrets->put("k1", master_key_32_to_64_bytes);  // copied into its own sodium_malloc block
auto key_source = sp::make_hkdf_key_source(secrets);

auto header_res = sp::create_header(*key_source, "owner-1", descriptor);
auto archive_res = sp::NativeArchive::open_custody(
    std::get<std::string>(header_res), *key_source, "owner-1", descriptor);
// Clear staged master secrets once open_custody has unwrapped the epoch DEKs.
secrets->clear();

auto archive = std::get<std::shared_ptr<sp::NativeArchive>>(archive_res);
auto sealed = archive->seal(messages, "session-1/turn-1");
const auto& record = std::get<sp::SealedRecord>(sealed);
auto opened = archive->open(record.reference, record.bytes, "session-1/turn-1");
```

- **WebAssembly secret handoff (`sp_custody_secret_*` and `examples/js-host/custody_handoff.mjs`).** Because WebAssembly execution in `sp_runtime` / `sp_js_host` is synchronous and uses neither Asyncify nor JSPI, an asynchronous JavaScript host (Web Crypto, IndexedDB, KMS over `fetch`) resolves the 32-to-64-byte secret in JavaScript first, hands the bytes into a `PreResolvedSecretSource` via the C ABI functions `sp_custody_secret_source_create`, `sp_custody_secret_source_set_active_key_id`, `sp_custody_secret_alloc`, `sp_custody_secret_commit`, `sp_custody_secret_free` and `sp_custody_secret_source_destroy`, and then invokes the synchronous C++ custody entry point:
  - Hold secret bytes in a `Uint8Array` only; never decode or pass a secret as a JavaScript string.
  - `handoffSecret` awaits the asynchronous provider *before* touching WebAssembly memory, calls `sp_custody_secret_alloc(secret.byteLength)` to allocate a `sodium_malloc` transfer block, indexes `Module.HEAPU8` fresh after the `await` so an intervening `WebAssembly.Memory.grow` cannot leave a detached buffer view, copies the bytes into the transfer slice, passes `key_id` as `(ptr, len)` bytes to `sp_custody_secret_commit`, and in `finally` zeroes both the caller's `Uint8Array` and the transfer slice on a fresh `Module.HEAPU8` view (and calls `sp_custody_secret_free` if commit did not consume the block).

#### Custody error table

Low-level callbacks (`SecretSource`, `KeySource`) report `CustodyFault` (`CustodyResult<T>` = `std::variant<T, CustodyFault>`), while high-level custody operations return `CustodyOutcome<T>` (`std::variant<T, CustodyError>`). `CustodyError` holds a populated `sp::Error` (`retry_safety == RetrySafety::NotSent` on all custody errors) plus `store_id` (64 lowercase hex digits when known) and `key_id` (set only for key-attributable faults):

| `CustodyFault` | `ErrorKind` | `RetryClass` | `Error::reason` | Base `Error::safe_message` | `key_id` on `CustodyError` | Trigger |
|---|---|---|---|---|---|---|
| `Tampered` | `Permission` | `Never` | `archive.custody.tampered` | `Host native archive custody verification failed` | empty | `header_tag` mismatch; header `owner_scope` or `descriptor_identity` differing from the caller's; a `wrapped_dek` that the HKDF key source cannot authenticate, including one made with another secret under the same `key_id` (a replaced or misconfigured secret), which this error cannot tell apart from an altered `wrapped_dek`; on `open`, a malformed reference or one that is not the reference of `bytes`, an epoch with no DEK in the archive (such as a record sealed after a rotation, opened by an archive opened from the header before it), or a ciphertext that does not authenticate (another store, owner, descriptor, epoch or `expected_binding`, or altered bytes). |
| `Unauthorized` | `Permission` | `Never` | `archive.custody.unauthorized` | `Host native archive key source rejected authorization` | set | The `KeySource` or `SecretSource` denied access to the requested key. |
| `KeyNotFound` | `NotFound` | `Never` | `archive.custody.key_not_found` | `Host native archive key was not found` | set | A `wrapping_key_id` or the active key id is unknown to the `KeySource` or `SecretSource`; `PreResolvedSecretSource` reports it for a key id it does not hold. |
| `InvalidKeyMaterial` | `Permission` | `Never` | `archive.custody.key_invalid` | `Host native archive key material is invalid` | set | Secret material outside 32 to 64 bytes (`PreResolvedSecretSource::put`, `SecretSource::load_secret`); an empty or oversized key id, or an empty active key id; a `wrapped_dek` that is empty, longer than `max_bytes`, or does not unwrap to the same DEK; a failure of libsodium initialisation, the random source or `sodium_malloc`; `seal` or `open` on a directory-backed `NativeArchive`. |
| `KeyInUse` | `Permission` | `Never` | `archive.custody.key_in_use` | `Host native archive active wrapping key is in use` | set | `retire_key_in_header` was asked to retire the current epoch's `wrapping_key_id` (make another key the source's active key and rotate to it first; retirement does not change the active key). |
| `CorruptHeader` | `Permission` | `Never` | `archive.custody.corrupt_header` | `Host native archive header is malformed` | empty | Header bytes longer than `max_bytes`, truncated, or with trailing bytes; a domain other than `sp.native.archive.custody.header.v1` or a format version other than `1`; an empty or oversized `owner_scope`, `wrapping_key_id` or `wrapped_dek`; `current_epoch` of `0` or above `max_epochs`; an entry count other than `current_epoch`, or entries not numbered `1` to `current_epoch`; limits that do not resolve; a new header body longer than `max_bytes` less the tag. |
| `CorruptRecord` | `Permission` | `Never` | `archive.custody.corrupt_record` | `Host native archive record is malformed` | empty | Record bytes longer than `max_bytes` plus 64 bytes; a record format version other than `1`; a ciphertext shorter than 24 bytes (the 16-byte tag and 8 bytes of plaintext), with more than `max_bytes` of plaintext, or whose length field does not match the bytes; or a plaintext that does not decode into messages that pass the native checks. Record bytes damaged after sealing (truncated or altered) and opened with their stored reference fail the reference check (after the size bound above) and return `Tampered`; the framing faults return `CorruptRecord` when `reference` is the reference of the damaged bytes. |
| `InvalidInput` | `InvalidRequest` | `Never` | `archive.custody.invalid_input` | `Host native archive custody input is invalid` | empty | An empty or oversized `owner_scope` argument; a `binding` or `expected_binding` longer than `max_bytes`; `messages` on `seal` beyond `max_messages` or `max_parts`, whose encoding exceeds `max_bytes` or holds a JSON value deeper than `max_json_depth`, or with a native sidecar that is not valid for this archive's descriptor and policy. |
| `EpochLimit` | `ResourceLimit` | `Never` | `archive.custody.epoch_limit` | `Host native archive epoch limit reached` | empty | `rotate_header` was called on a header whose `current_epoch` has reached `max_epochs`. Epochs are never removed (retirement re-wraps entries and keeps them), and a call cannot raise `max_epochs` above the build's value, so a store at that value cannot rotate again with this build. To rotate further, create a new store with `create_header`, open each record from the old archive and seal it in the new one; the new records have new `spna4:` references, because `store_id` and the nonces change. |
| `SourceUnavailable` | `Transport` | `Transient` | `archive.custody.source_unavailable` | `Host native archive key source is unavailable` | set | A `KeySource` or `SecretSource` (such as a KMS, Vault or HSM) reported a transient connectivity or service failure. |
| `SourceRateLimited` | `RateLimited` | `Transient` | `archive.custody.source_rate_limited` | `Host native archive key source is rate limited` | set | External `KeySource` reported rate limiting or quota throttling. |
| *(Unavailable build: `SP_WITH_SODIUM=OFF`)* | `Unsupported` | `Never` | `archive.custody.unavailable` | `Host native archive custody is unavailable in this build` | empty | `create_header`, `rotate_header`, `retire_key_in_header`, `parse_header`, `serialize_header`, `unwrap_requests`, `NativeArchive::open_custody`, `seal` or the record `open(reference, bytes, expected_binding)` called in a build compiled without libsodium. The lower-level calls report a `CustodyFault` there instead: `DataKeyBuffer` and `SecretBuffer` are not `valid()` and their `assign_exact` and `assign_secret` return `InvalidKeyMaterial`, `PreResolvedSecretSource::put` and `sp_custody_secret_commit` return `InvalidKeyMaterial`, `PreResolvedSecretSource::load_secret` returns `KeyNotFound` (`InvalidKeyMaterial` for an empty key id), the `KeySource` from `make_hkdf_key_source` answers `active_key_id`, `wrap_dek` and `unwrap_dek` with `InvalidKeyMaterial`, and `sp_custody_secret_alloc` returns null. Check `capability::HostArchiveCustody` before staging secrets. |

When `store_id` or a key-attributable `key_id` is present on `CustodyError`, `Error::safe_message` appends ` (key_id="<escaped>", store_id=<hex>)` or ` (store_id=<hex>)` using `quote_key_id_for_message`.

#### Key identifiers as opaque bytes

A `key_id` is an arbitrary sequence of 1 to `max_bytes` (the resolved `NativeArchiveLimits::max_bytes`) opaque bytes. The SDK compares `key_id` values byte for byte and never interprets them as UTF-8, file paths or structured syntax. Whenever `CustodyError` formats a key-attributable `key_id` into `Error::safe_message`, `quote_key_id_for_message` wraps it in double quotes, escapes `"` and `\`, and renders any byte outside printable ASCII (`0x20..0x7E`, including control characters, newlines, NUL and non-UTF-8 bytes) as `\xNN`. Any host diagnostic, audit log or UI that displays `CustodyError::key_id` directly must likewise treat it as untrusted opaque bytes and escape non-printable or non-ASCII bytes before logging or rendering.

#### Version 1 custody limits

Host-native archive custody v1 has three architectural limits that a host must account for in its threat model:

1. **Whole-store rollback is not detected.** Each record's AEAD binds the `store_id`, its `epoch`, `owner_scope`, `descriptor_identity` (which covers the descriptor and its policy identity) and the caller's opaque `binding` bytes, so a record moved to another store, owner, descriptor, epoch or binding fails `open`. However, the archive is stateless across reopenings: if an attacker with write access to the host's database or file store reverts *both* the stored header and the sealed records (or restores an older database/checkpoint row snapshot as a consistent whole), `open_custody` and `open` cannot detect that a newer epoch or a newer record once existed, as long as the wrapping keys of the older header are still available from the key source. `open_custody` unwraps the DEK of every epoch through the key source, so once a key has been retired with `retire_key_in_header` and destroyed, an older header with an epoch still wrapped under it no longer opens. The live header is no exception: while it still has an epoch wrapped under a destroyed key, the store no longer opens, so destroy a key only in the order given under key rotation and retirement above. Detecting whole-store rollback requires an external monotonic counter or append-only audit log outside the store.
2. **Unwrapped DEKs live in process memory while an archive is open.** `NativeArchive::open_custody` unwraps the header's epoch DEKs once and holds them in one `sodium_malloc` block for the lifetime of the `NativeArchive` object, which wipes and frees the block when it is destroyed. While that object stays alive, the unwrapped DEKs reside in the process address space, and operating-system page locking (`mlock` / `VirtualLock` inside `sodium_malloc`) is best-effort and may be declined under OS `RLIMIT_MEMLOCK` or working-set quotas without failing the allocation. Destroy the `NativeArchive` when the conversation or checkpoint is no longer active.
3. **Same-realm JavaScript can read WebAssembly memory, and traps skip destructors.** On Emscripten/WebAssembly, `sodium_malloc` allocates inside the module's linear `WebAssembly.Memory` (`Module.HEAPU8`). Any script running in the same realm that can reach the module instance or its `WebAssembly.Memory` can read all linear memory. In addition, a WebAssembly trap (`WebAssembly.RuntimeError`, such as an unreachable instruction or out-of-bounds fault) halts execution immediately without unwinding the C++ stack or running destructors (`LockedKeyBuffer`, `CleansedBuffer`, `PreResolvedSecretSource`). In a browser, run the custody WebAssembly module inside a dedicated Web Worker rather than on the main document thread, never represent secret bytes as JavaScript strings, and if the module ever traps, discard the WebAssembly instance and its `WebAssembly.Memory` immediately.

#### Building with and without libsodium

Host-native archive custody uses [libsodium](https://doc.libsodium.org/) (`1.0.19` minimum, `1.0.22` pinned in [`config/dependencies.json`](../config/dependencies.json); `crypto_kdf_hkdf_sha256_extract` was added in `1.0.19`). The CMake cache variable `SP_WITH_SODIUM` controls the backend:

- `AUTO` (default): searches for libsodium `>= 1.0.19` via `FindSodium.cmake` and enables custody when found, or builds the unavailable stub when not found.
- `ON`: requires libsodium `>= 1.0.19` (`FATAL_ERROR` at configure time if missing or older) and sets `SP_BUILD_SODIUM` to `1` in `<sp/build_config.h>` and `capability::HostArchiveCustody` in `core_interface_contract().capabilities`.
- `OFF`: never searches for or links libsodium, sets `SP_BUILD_SODIUM` to `0`, leaves `capability::HostArchiveCustody` clear, and compiles `src/core/native_archive_custody_unavailable.cpp`.

`tools/fetch_libsodium.py` (Python 3 standard library only) reads the pinned version, archive name, URL and SHA-256 from `config/dependencies.json`, downloads the release archive (or uses an existing file in `--cache-dir` / `--archive` without network access), prints the SHA-256 digest it checked (`sha256: <hex>`), refuses if the digest does not match the pin, unpacks the archive, and when `--prefix` is given builds and installs a static library:

- **Linux and macOS (from pinned source or system package):**
  ```sh
  python3 tools/fetch_libsodium.py \
    --cache-dir .cache/libsodium \
    --unpack-dir build-sodium-src \
    --prefix "$PWD/install-sodium"
  cmake -S . -B build -DSP_WITH_SODIUM=ON -DSODIUM_ROOT="$PWD/install-sodium" \
    -DYYJSON_ROOT="$YYJSON_ROOT" -DASIO_ROOT="$ASIO_ROOT"
  ```
  System packages providing libsodium `>= 1.0.19` (such as `libsodium-dev` on Ubuntu 24.04 or `brew install libsodium` on macOS) are also detected automatically when `SODIUM_ROOT` is unset.
- **Windows (vcpkg `unofficial-libsodium` and `SODIUM_USE_STATIC_LIBS`):**
  Install `libsodium` with vcpkg (`vcpkg install libsodium:x64-windows` or `libsodium:x64-windows-static`) and configure CMake with `-DCMAKE_TOOLCHAIN_FILE=<vcpkg>/scripts/buildsystems/vcpkg.cmake -DSP_WITH_SODIUM=ON`. `FindSodium.cmake` checks `find_package(unofficial-libsodium CONFIG)` first and forwards the imported `unofficial-libsodium::unofficial-libsodium` target (including its `SODIUM_STATIC` definition on static triplets). When linking against a static libsodium library on Windows *without* a CMake config package (via `SODIUM_ROOT` raw headers and `.lib`/`.a`), pass `-DSODIUM_USE_STATIC_LIBS=ON` so `FindSodium.cmake` searches static library names first and defines `SODIUM_STATIC=1` on `sodium::sodium`.
- **WebAssembly (Emscripten):**
  Build static single-threaded libsodium under `emconfigure`/`emmake` (`--disable-shared --enable-static --with-pic --without-pthreads --disable-ssp --disable-asm`) with `tools/fetch_libsodium.py --wasm`:
  ```sh
  python3 tools/fetch_libsodium.py \
    --cache-dir .cache/libsodium \
    --unpack-dir build-sodium-wasm-src \
    --prefix "$PWD/install-sodium-wasm" \
    --wasm
  emcmake cmake -S . -B build-wasm -G Ninja -DCMAKE_BUILD_TYPE=Release \
    -DYYJSON_ROOT="$YYJSON_ROOT" \
    -DSP_WITH_SODIUM=ON -DSODIUM_ROOT="$PWD/install-sodium-wasm" \
    -DSP_BUILD_TRANSPORT=OFF -DSP_THREADS=OFF -DSP_BUILD_JS_HOST=ON \
    -DSP_BUILD_TESTS=OFF -DSP_BUILD_CANARY=OFF -DSP_BUILD_RUNTIME_TESTS=ON
  ```
- **Building without libsodium (`-DSP_WITH_SODIUM=OFF`):**
  ```sh
  cmake -S . -B build-no-sodium -DSP_WITH_SODIUM=OFF \
    -DYYJSON_ROOT="$YYJSON_ROOT" -DASIO_ROOT="$ASIO_ROOT"
  ```
- **Installed package and licence:** When SchemaProvider is built with `SP_WITH_SODIUM=ON` (or `AUTO` when found), `cmake --install` installs `FindSodium.cmake` into `lib/cmake/SchemaProvider` (pass `-DSODIUM_ROOT=<prefix>` when configuring a downstream CMake consumer if libsodium is in a non-default prefix; see `tests/install_consumer/`) and installs libsodium's ISC licence text from the unpacked pinned source archive to `share/doc/SchemaProvider/third_party/libsodium/LICENSE` (see [`THIRD_PARTY_NOTICES.md`](../THIRD_PARTY_NOTICES.md)).
