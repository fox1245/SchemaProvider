# D9 — Optional Schema-Driven gRPC Wire Component (`sp_grpc`)

- Status: ACCEPTED, 2026-12-08. Tracks GitHub issue #243; builds on [D1](D1-transport.md), [D6](D6-endpoints.md), and [D8](D8-realtime-sessions.md).

## Context
`SchemaProvider`'s core design boundary separates compiled wire-protocol state machines and terminal-evidence enforcement (`sp_wire`, `sp_codecs`, `sp_runtime`) from immutable, SHA-256-pinned closed data (`sp_descriptor`). Calling gRPC endpoints—such as model inference servers or RPC services with arbitrary `.proto` message graphs—traditionally requires per-service code generation (`protoc --grpc_out`) and linking `grpc++` + `libprotobuf` into every consumer binary.

On the wire, standard gRPC is HTTP/2 (`POST /<pkg>.<Service>/<Method>`, `content-type: application/grpc`, `te: trailers`) carrying 5-byte Length-Prefixed Message (LPM) frames of Protobuf Tag-Length-Value (TLV) bytes terminated by HTTP/2 `Trailers` (`grpc-status`, `grpc-message`, `grpc-status-details-bin`).

## Decision
1. **Opt-in component (`sp_grpc`), isolated from chat types.** Following [D6](D6-endpoints.md), generic gRPC calls do not alter `sp::runtime::Request`, `Outcome`, or `Completion`. `sp_grpc` (`SchemaProvider::grpc`) is an optional CMake component (`SP_BUILD_GRPC`, default `OFF`) layered over `sp_wire`, `sp_descriptor`, `sp_json`, `sp_core`, and `sp_runtime`.
2. **Pure `sp_wire` framing and TLV codec (stdlib-only).** `grpc_frame` (5-byte LPM + optional gRPC-Web `0x80`/`0x81` trailer frames) and `protobuf_tlv` (bounded Base-128 varint tags, fixed/ZigZag/10-byte negative `int32` primitives, raw field slicing) live in `sp_wire` with standard-library-only public headers, preserving `RuntimeWithoutLibcurl` and `InstallAndDependencyDAG`.
3. **Offline flattening into SHA-256-pinned closed canonical JSON (`GrpcSchemaBundle`).** A build-time stdlib Python tool (`tools/flatten_proto_descriptor.py`) converts `protoc --descriptor_set_out --include_imports` (`FileDescriptorSet`) into a closed, canonical JSON bundle (`version: 1`). Runtime loads bundles via `load_schema_bundle` / `load_schema_bundle_file` verified against an expected 64-character lowercase SHA-256 hex digest using in-tree `sp::crypto`. Runtime Server Reflection is forbidden (`no remote refresh`).
4. **Generic typed values + ProtoJSON helpers.** `sp_grpc` exposes `GrpcMessage` (preserving exact 64-bit integers, raw `bytes`, `oneof`, `map`, and `Opaque` `UnknownField` wire slices) alongside closed-object `message_from_json` / `message_to_json` helpers.
5. **Compatible `proto2` wire subset.** `proto3` and the compatible `proto2` subset (`optional`, `required`, `repeated`, `oneof`, `map`) are admitted. Deprecated `groups` (wire types `3`/`4`), `extensions`/`extension_range`/`extendee`, `editions`, and non-zero `proto2` explicit `default_value` are rejected fail-closed at both flatten time and load time. `proto2` `required` fields are enforced on encode and decode; unknown numeric values for `proto2` closed enums fail under `UnknownFieldPolicy::Reject` and are preserved in `unknown_fields` under `UnknownFieldPolicy::PreserveOpaque`.
6. **Bounded HTTP trailers and `Trailers-Only`.** `sp_transport` and `runtime::HostTransport` add bounded response trailer capture (`max_trailer_bytes`) while keeping `Trailers-Only` (`grpc-status` in initial `200` `HEADERS` with zero `DATA` bytes) unambiguous. Native `application/grpc` refuses silent HTTP/1.1 downgrades.
7. **Default `identity`, opt-in `SP_GRPC_ZLIB`, opt-in `SP_GRPC_NGHTTP2`.**
   - Stage 1 requires zero new runtime dependencies and admits `grpc-encoding: identity` only (`compressed == 1` fails closed as `Unsupported`).
   - `SP_GRPC_ZLIB=ON` adds bounded `gzip` compression/decompression enforcing `max_decompressed_message_bytes` to stop decompression bombs during inflation.
   - `SP_GRPC_NGHTTP2` (`OFF` / `AUTO` / `ON`) adds full-duplex `Client-Stream` and `Bidi-Stream` sessions in `sp_transport` by driving `nghttp2` over `CURLOPT_CONNECT_ONLY` TCP/TLS sockets (ALPN `h2` or loopback `h2c`) on the existing Asio strand, mirroring [D8](D8-realtime-sessions.md).
8. **Client-only SDK boundary.** Inbound gRPC servers/proxies remain outside `SchemaProvider` and belong in a separate consumer/module reusing `sp_wire` and `ValidatedGrpcDescriptor` over an HTTP/2 server stack.

## Fail-Closed Invariants
- **Terminal evidence:** HTTP `200` without `grpc-status` at `END_STREAM`, any `DATA` byte after a `Trailers-Only` status header, an incomplete LPM frame at EOF, a duplicate contradictory `grpc-status`, or a Unary `grpc-status: 0` (`OK`) reply carrying `0` or `> 1` messages fails as `Truncated` or `ProtocolCorrupt`.
- **Non-200 HTTP mapping:** When `http_status != 200` and `grpc-status` is absent, map per the gRPC-over-HTTP/2 table (`400 -> INTERNAL`, `401 -> UNAUTHENTICATED`, `403 -> PERMISSION_DENIED`, `404 -> UNIMPLEMENTED`, `429/502/503/504 -> UNAVAILABLE`, others -> `UNKNOWN`).
- **Protobuf wire strictness:** Decode both packed (`LEN`) and unpacked repeated scalars; recursively merge repeated singular submessage occurrences; reject field `0`, reserved `19000–19999`, overlong varints, mismatched wire types on known non-packable fields, invalid UTF-8 in `string` fields, and `oneof` conflicts on encode; enforce `max_frame_bytes`, `max_stream_bytes`, `max_decompressed_message_bytes`, `max_recursion_depth`, `max_field_count`, `max_unknown_bytes`, and `max_trailer_bytes`.
- **Metadata & safety:** Percent-decode `grpc-message` (strict UTF-8); decode `grpc-status-details-bin` (accepting padded and unpadded canonical base64) via fixed C++ readers for `google.rpc.Status`, `ErrorInfo`, `RetryInfo`, and `QuotaFailure` (preserving unknown `Any` as bounded opaque bytes). Preserve `RetrySafety` (`NotSent` / `RejectedBeforeOutput` / `OutputObserved`): never blindly retry `UNAVAILABLE`.

## Options Considered
- **Wrapping `libprotobuf` `DynamicMessage` + `grpc::GenericStub`:** Provides full `proto2`/`editions` parity out of the box, but forces heavy runtime dependencies (`grpc++`, `libprotobuf`, Abseil, `re2`) onto consumers and leaks third-party lifecycle/ABI assumptions behind the transport boundary. Rejected in favor of a pure `sp_wire` codec verified by test-only differential and interop suites against `libprotobuf` and `grpc++`.
- **Compact binary schema bundle:** Smaller on disk, but less auditable and requires a custom binary parser/fuzzer surface before shipping. Closed canonical JSON reuses `sp_json` (`yyjson`) and `sp::crypto` SHA-256 directly; an additive binary loader remains compatible later without changing wire behavior.

## Verification
- `grpc_wire_test`: 1-byte chunk-partition invariance for LPM and gRPC-Web `0x80`/`0x81` frames, varint/ZigZag/tag/limit edge cases.
- `grpc_flattener_test`: real `protoc` `FileDescriptorSet` flattening, deterministic SHA-256 digests, and fail-closed rejection of `groups`, `extensions`, `editions`, and non-zero `proto2` defaults.
- `grpc_protobuf_differential_test`: test-only differential checks against `libprotobuf` across `proto3` and `proto2` messages.
- `grpc_client_test` & `grpc_bidi_test`: loopback HTTP/2 fault-injection peer covering Unary, Server-Stream, Client-Stream, Bidi-Stream, `Trailers-Only`, `RST_STREAM`, HTTP/1.1 refusal, `gzip` bomb rejection, gRPC-Web, backpressure, cancellation, and deadlines.
- `grpc_cpp_interop_test`: test-only end-to-end Unary, Server-Stream, Client-Stream, and Bidi-Stream calls against a real `grpc::Server` over loopback `h2c` and TLS ALPN `h2`.
- Footprint & DAG checks: `sp_grpc` links neither `libcurl`, `libcrypto`, `libprotobuf`, `grpc++`, nor `libnghttp2`; installed headers stay third-party-free.
