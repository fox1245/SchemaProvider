#!/usr/bin/env python3
"""Tests for tools/flatten_proto_descriptor.py using protoc + synthetic FileDescriptorSets."""

from __future__ import annotations

import hashlib
import json
import subprocess
import sys
import tempfile
from pathlib import Path


def run_protoc(protoc: str, proto_dir: Path, proto_files: list[str], out_pb: Path, include_imports: bool = True) -> None:
    cmd = [protoc, f"-I{proto_dir}", f"--descriptor_set_out={out_pb}"]
    if include_imports:
        cmd.append("--include_imports")
    cmd.extend(proto_files)
    res = subprocess.run(cmd, capture_output=True, text=True, check=False)
    if res.returncode != 0:
        raise RuntimeError(f"protoc failed: {res.stderr}")


def run_flattener(flattener: str, pb_path: Path, out_json: Path, extra_args: list[str] | None = None) -> subprocess.CompletedProcess[str]:
    cmd = [sys.executable, flattener, "--input", str(pb_path), "--output", str(out_json)]
    if extra_args:
        cmd.extend(extra_args)
    return subprocess.run(cmd, capture_output=True, text=True, check=False)


def encode_varint(n: int) -> bytes:
    parts = bytearray()
    while True:
        b = n & 0x7F
        n >>= 7
        if n:
            parts.append(b | 0x80)
        else:
            parts.append(b)
            return bytes(parts)


def encode_ld(field_num: int, payload: bytes) -> bytes:
    return encode_varint((field_num << 3) | 2) + encode_varint(len(payload)) + payload


def encode_str(field_num: int, text: str) -> bytes:
    return encode_ld(field_num, text.encode("utf-8"))


def test_supported_bundle(protoc: str, flattener: str, tmp: Path) -> None:
    pdir = tmp / "valid"
    pdir.mkdir()
    (pdir / "legacy.proto").write_text(
        'syntax = "proto2";\n'
        'package test.legacy;\n'
        'enum ClosedMode {\n'
        '  CLOSED_UNSPECIFIED = 0;\n'
        '  CLOSED_FAST = 1;\n'
        '}\n'
        'message LegacyHeader {\n'
        '  required string tag = 1;\n'
        '  optional int32 retries = 2 [default = 0];\n'
        '  optional ClosedMode mode = 3;\n'
        '  repeated int32 unpacked_ids = 4;\n'
        '  repeated int32 packed_ids = 5 [packed = true];\n'
        '}\n',
        encoding="utf-8",
    )
    (pdir / "service.proto").write_text(
        'syntax = "proto3";\n'
        'package test.v1;\n'
        'import "legacy.proto";\n'
        'enum OpenState {\n'
        '  OPEN_STATE_UNSPECIFIED = 0;\n'
        '  OPEN_STATE_READY = 2;\n'
        '}\n'
        'message TreeNode {\n'
        '  string name = 1;\n'
        '  TreeNode left = 2;\n'
        '  TreeNode right = 3;\n'
        '}\n'
        'message ComplexRequest {\n'
        '  int32 id = 1;\n'
        '  optional string opt_note = 2;\n'
        '  OpenState state = 3;\n'
        '  test.legacy.LegacyHeader legacy = 4;\n'
        '  repeated int32 nums = 5;\n'
        '  map<string, int64> attrs = 6;\n'
        '  TreeNode root = 7;\n'
        '  oneof payload {\n'
        '    string text_body = 8;\n'
        '    bytes bin_body = 9;\n'
        '  }\n'
        '}\n'
        'message ComplexResponse {\n'
        '  bool ok = 1;\n'
        '  OpenState state = 2;\n'
        '}\n'
        'service EchoService {\n'
        '  rpc Echo(ComplexRequest) returns (ComplexResponse);\n'
        '  rpc StreamEcho(ComplexRequest) returns (stream ComplexResponse);\n'
        '}\n',
        encoding="utf-8",
    )
    pb_path = tmp / "valid.pb"
    run_protoc(protoc, pdir, ["service.proto"], pb_path, include_imports=True)

    out1 = tmp / "bundle1.json"
    out2 = tmp / "bundle2.json"
    r1 = run_flattener(flattener, pb_path, out1, ["--allow-metadata", "X-Trace-Id,X-Request-Id", "--print-sha256"])
    assert r1.returncode == 0, r1.stderr
    r2 = run_flattener(flattener, pb_path, out2, ["--allow-metadata", "x-request-id", "--allow-metadata", "x-trace-id", "--print-sha256"])
    assert r2.returncode == 0, r2.stderr

    b1 = out1.read_bytes()
    b2 = out2.read_bytes()
    assert b1 == b2, "flattener must be deterministic across identical inputs"
    sha = hashlib.sha256(b1).hexdigest()
    assert r1.stdout.strip() == sha

    bundle = json.loads(b1.decode("utf-8"))
    assert bundle["version"] == 1
    assert bundle["metadata_allowlist"] == ["x-request-id", "x-trace-id"]
    enums = {e["name"]: e for e in bundle["enums"]}
    assert enums["test.legacy.ClosedMode"]["closed"] is True
    assert enums["test.v1.OpenState"]["closed"] is False

    msgs = {m["name"]: m for m in bundle["messages"]}
    assert msgs["test.legacy.LegacyHeader"]["syntax"] == "proto2"
    legacy_fields = {f["name"]: f for f in msgs["test.legacy.LegacyHeader"]["fields"]}
    assert legacy_fields["tag"]["presence"] == "required"
    assert legacy_fields["unpacked_ids"]["packed"] is False
    assert legacy_fields["packed_ids"]["packed"] is True

    req_fields = {f["name"]: f for f in msgs["test.v1.ComplexRequest"]["fields"]}
    assert req_fields["opt_note"]["presence"] == "explicit"
    assert req_fields["id"]["presence"] == "implicit"
    assert req_fields["nums"]["packed"] is True
    assert req_fields["attrs"]["cardinality"] == "map"
    assert msgs["test.v1.ComplexRequest.AttrsEntry"]["map_entry"] is True

    # Recursive self-reference resolves cleanly
    tree_fields = {f["name"]: f for f in msgs["test.v1.TreeNode"]["fields"]}
    tree_idx = next(i for i, m in enumerate(bundle["messages"]) if m["name"] == "test.v1.TreeNode")
    assert tree_fields["left"]["type_index"] == tree_idx

    # Service filter error check
    bad_svc = run_flattener(flattener, pb_path, tmp / "missing_svc.json", ["--service", "test.v1.NoSuchService"])
    assert bad_svc.returncode != 0

    # Reserved metadata rejection
    bad_hdr = run_flattener(flattener, pb_path, tmp / "bad_hdr.json", ["--allow-metadata", "grpc-status"])
    assert bad_hdr.returncode != 0


def test_reject_unsupported(protoc: str, flattener: str, tmp: Path) -> None:
    cases = {
        "group": (
            'syntax = "proto2";\npackage test.bad;\n'
            'message WithGroup { optional group G = 1 { optional int32 x = 2; } }\n'
        ),
        "extension_range": (
            'syntax = "proto2";\npackage test.bad;\n'
            'message ExtHost { extensions 100 to 199; }\n'
        ),
        "nonzero_default": (
            'syntax = "proto2";\npackage test.bad;\n'
            'message NonZeroDef { optional int32 port = 1 [default = 8080]; }\n'
        ),
    }
    for name, content in cases.items():
        pdir = tmp / f"bad_{name}"
        pdir.mkdir()
        (pdir / "bad.proto").write_text(content, encoding="utf-8")
        pb = tmp / f"bad_{name}.pb"
        run_protoc(protoc, pdir, ["bad.proto"], pb, include_imports=True)
        res = run_flattener(flattener, pb, tmp / f"bad_{name}.json")
        assert res.returncode != 0, f"expected failure for {name}"

    # Missing imports should fail closed
    imp_dir = tmp / "missing_imp"
    imp_dir.mkdir()
    (imp_dir / "dep.proto").write_text('syntax = "proto3"; package p; message Dep { int32 x = 1; }\n', encoding="utf-8")
    (imp_dir / "main.proto").write_text(
        'syntax = "proto3"; package p; import "dep.proto"; message Top { Dep d = 1; }\n', encoding="utf-8"
    )
    pb_no_imp = tmp / "no_imp.pb"
    run_protoc(protoc, imp_dir, ["main.proto"], pb_no_imp, include_imports=False)
    res_imp = run_flattener(flattener, pb_no_imp, tmp / "no_imp.json")
    assert res_imp.returncode != 0, "expected unresolved import failure"

    # Synthetic FileDescriptorSet with syntax="editions"
    file_proto = encode_str(1, "ed.proto") + encode_str(12, "editions")
    fds = encode_ld(1, file_proto)
    pb_ed = tmp / "editions.pb"
    pb_ed.write_bytes(fds)
    res_ed = run_flattener(flattener, pb_ed, tmp / "editions.json")
    assert res_ed.returncode != 0, "expected editions failure"


def main() -> int:
    if len(sys.argv) != 3:
        print("usage: grpc_flattener_test.py <protoc> <flatten_proto_descriptor.py>", file=sys.stderr)
        return 2
    protoc, flattener = sys.argv[1], sys.argv[2]
    with tempfile.TemporaryDirectory() as td:
        tmp = Path(td)
        test_supported_bundle(protoc, flattener, tmp)
        test_reject_unsupported(protoc, flattener, tmp)
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
