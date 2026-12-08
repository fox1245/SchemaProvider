#!/usr/bin/env python3
"""Offline FileDescriptorSet flattener for SchemaProvider sp_grpc.

Reads a binary google.protobuf.FileDescriptorSet (produced by
`protoc --descriptor_set_out=... --include_imports`) using pure Python stdlib
Protobuf TLV decoding, rejects unsupported features fail-closed (editions,
groups, extensions, non-zero proto2 defaults, unresolved symbols), and emits
a deterministic canonical JSON GrpcSchemaBundle with its SHA-256 digest.
"""

from __future__ import annotations

import argparse
import hashlib
import json
import math
import sys
from pathlib import Path
from typing import Any

MAX_FIELD_NUMBER = (1 << 29) - 1

FIELD_TYPE_NAMES = {
    1: "double",
    2: "float",
    3: "int64",
    4: "uint64",
    5: "int32",
    6: "fixed64",
    7: "fixed32",
    8: "bool",
    9: "string",
    10: "group",
    11: "message",
    12: "bytes",
    13: "uint32",
    14: "enum",
    15: "sfixed32",
    16: "sfixed64",
    17: "sint32",
    18: "sint64",
}

PACKABLE_TYPES = {
    "double", "float", "int64", "uint64", "int32", "fixed64", "fixed32",
    "bool", "uint32", "enum", "sfixed32", "sfixed64", "sint32", "sint64",
}

MAP_KEY_TYPES = {
    "int32", "int64", "uint32", "uint64", "sint32", "sint64",
    "fixed32", "fixed64", "sfixed32", "sfixed64", "bool", "string",
}

RESERVED_TRANSPORT_HEADERS = {
    "connection",
    "content-length",
    "content-type",
    "grpc-accept-encoding",
    "grpc-encoding",
    "grpc-message",
    "grpc-status",
    "grpc-status-details-bin",
    "grpc-timeout",
    "host",
    "keep-alive",
    "proxy-connection",
    "te",
    "transfer-encoding",
    "upgrade",
}

TOKEN_EXTRA = set("!#$%&'*+-.^_`|~")


class FlattenError(ValueError):
    """Fail-closed descriptor flattening error."""


def decode_varint(buf: memoryview, pos: int) -> tuple[int, int]:
    result = 0
    shift = 0
    count = 0
    while True:
        if pos >= len(buf):
            raise FlattenError("truncated varint in FileDescriptorSet")
        if count == 10:
            raise FlattenError("varint overflow in FileDescriptorSet")
        byte = buf[pos]
        if count == 9 and byte > 0x01:
            raise FlattenError("varint overflow in FileDescriptorSet")
        pos += 1
        count += 1
        result |= (byte & 0x7F) << shift
        if (byte & 0x80) == 0:
            if count > 1 and byte == 0x00:
                raise FlattenError("overlong varint in FileDescriptorSet")
            return result, pos
        shift += 7


def to_int32(val: int) -> int:
    val &= 0xFFFFFFFF
    if val >= 0x80000000:
        val -= 0x100000000
    return val


def iter_fields(data: bytes | memoryview):
    buf = memoryview(data)
    pos = 0
    while pos < len(buf):
        tag, pos = decode_varint(buf, pos)
        if tag > 0xFFFFFFFF:
            raise FlattenError("tag overflow in FileDescriptorSet")
        wire = tag & 0x07
        num = tag >> 3
        if num == 0 or num > MAX_FIELD_NUMBER or (19000 <= num <= 19999):
            raise FlattenError(f"invalid field number {num} in FileDescriptorSet")
        if wire == 0:
            val, pos = decode_varint(buf, pos)
            yield num, wire, val
        elif wire == 1:
            if pos + 8 > len(buf):
                raise FlattenError("truncated fixed64 in FileDescriptorSet")
            yield num, wire, bytes(buf[pos:pos + 8])
            pos += 8
        elif wire == 2:
            length, pos = decode_varint(buf, pos)
            if pos + length > len(buf):
                raise FlattenError("truncated length-delimited field in FileDescriptorSet")
            yield num, wire, bytes(buf[pos:pos + length])
            pos += length
        elif wire == 5:
            if pos + 4 > len(buf):
                raise FlattenError("truncated fixed32 in FileDescriptorSet")
            yield num, wire, bytes(buf[pos:pos + 4])
            pos += 4
        else:
            raise FlattenError(f"unsupported wire type {wire} in FileDescriptorSet")


def decode_utf8(raw: bytes, context: str) -> str:
    try:
        return raw.decode("utf-8", errors="strict")
    except UnicodeDecodeError as exc:
        raise FlattenError(f"invalid UTF-8 in {context}") from exc


def parse_enum(data: bytes) -> dict[str, Any]:
    name = ""
    values: list[dict[str, Any]] = []
    for num, wire, val in iter_fields(data):
        if num == 1 and wire == 2:
            name = decode_utf8(val, "EnumDescriptorProto.name")
        elif num == 2 and wire == 2:
            v_name = ""
            v_num = 0
            for vn, vw, vv in iter_fields(val):
                if vn == 1 and vw == 2:
                    v_name = decode_utf8(vv, "EnumValueDescriptorProto.name")
                elif vn == 2 and vw == 0:
                    v_num = to_int32(vv)
            if not v_name:
                raise FlattenError("enum value missing name")
            values.append({"name": v_name, "number": v_num})
    if not name or not values:
        raise FlattenError(f"enum '{name}' missing name or values")
    return {"name": name, "values": values}


def parse_field(data: bytes) -> dict[str, Any]:
    out: dict[str, Any] = {
        "name": "",
        "extendee": "",
        "number": 0,
        "label": 0,
        "type": 0,
        "type_name": "",
        "default_value": "",
        "has_default": False,
        "oneof_index": -1,
        "json_name": "",
        "proto3_optional": False,
        "has_packed": False,
        "packed": False,
    }
    for num, wire, val in iter_fields(data):
        if num == 1 and wire == 2:
            out["name"] = decode_utf8(val, "FieldDescriptorProto.name")
        elif num == 2 and wire == 2:
            out["extendee"] = decode_utf8(val, "FieldDescriptorProto.extendee")
        elif num == 3 and wire == 0:
            out["number"] = to_int32(val)
        elif num == 4 and wire == 0:
            out["label"] = to_int32(val)
        elif num == 5 and wire == 0:
            out["type"] = to_int32(val)
        elif num == 6 and wire == 2:
            out["type_name"] = decode_utf8(val, "FieldDescriptorProto.type_name")
        elif num == 7 and wire == 2:
            out["has_default"] = True
            out["default_value"] = decode_utf8(val, "FieldDescriptorProto.default_value")
        elif num == 8 and wire == 2:
            for onum, owire, oval in iter_fields(val):
                if onum == 2 and owire == 0:
                    out["has_packed"] = True
                    out["packed"] = bool(oval)
        elif num == 9 and wire == 0:
            out["oneof_index"] = to_int32(val)
        elif num == 10 and wire == 2:
            out["json_name"] = decode_utf8(val, "FieldDescriptorProto.json_name")
        elif num == 17 and wire == 0:
            out["proto3_optional"] = bool(val)
    return out


def parse_message(data: bytes) -> dict[str, Any]:
    out: dict[str, Any] = {
        "name": "",
        "fields": [],
        "nested": [],
        "enums": [],
        "oneofs": [],
        "map_entry": False,
        "has_extensions": False,
    }
    for num, wire, val in iter_fields(data):
        if num == 1 and wire == 2:
            out["name"] = decode_utf8(val, "DescriptorProto.name")
        elif num == 2 and wire == 2:
            out["fields"].append(parse_field(val))
        elif num == 3 and wire == 2:
            out["nested"].append(parse_message(val))
        elif num == 4 and wire == 2:
            out["enums"].append(parse_enum(val))
        elif num in (5, 6) and wire == 2:
            out["has_extensions"] = True
        elif num == 7 and wire == 2:
            for onum, owire, oval in iter_fields(val):
                if onum == 7 and owire == 0:
                    out["map_entry"] = bool(oval)
        elif num == 8 and wire == 2:
            oname = ""
            for onum, owire, oval in iter_fields(val):
                if onum == 1 and owire == 2:
                    oname = decode_utf8(oval, "OneofDescriptorProto.name")
            out["oneofs"].append(oname)
    if not out["name"]:
        raise FlattenError("message missing name")
    return out


def parse_service(data: bytes) -> dict[str, Any]:
    name = ""
    methods: list[dict[str, Any]] = []
    for num, wire, val in iter_fields(data):
        if num == 1 and wire == 2:
            name = decode_utf8(val, "ServiceDescriptorProto.name")
        elif num == 2 and wire == 2:
            m = {
                "name": "",
                "input_type": "",
                "output_type": "",
                "client_streaming": False,
                "server_streaming": False,
            }
            for mn, mw, mv in iter_fields(val):
                if mn == 1 and mw == 2:
                    m["name"] = decode_utf8(mv, "MethodDescriptorProto.name")
                elif mn == 2 and mw == 2:
                    m["input_type"] = decode_utf8(mv, "MethodDescriptorProto.input_type")
                elif mn == 3 and mw == 2:
                    m["output_type"] = decode_utf8(mv, "MethodDescriptorProto.output_type")
                elif mn == 5 and mw == 0:
                    m["client_streaming"] = bool(mv)
                elif mn == 6 and mw == 0:
                    m["server_streaming"] = bool(mv)
            if not m["name"] or not m["input_type"] or not m["output_type"]:
                raise FlattenError(f"service '{name}' has incomplete method")
            methods.append(m)
    if not name:
        raise FlattenError("service missing name")
    return {"name": name, "methods": methods}


def parse_file(data: bytes) -> dict[str, Any]:
    out: dict[str, Any] = {
        "name": "",
        "package": "",
        "messages": [],
        "enums": [],
        "services": [],
        "syntax": "",
        "edition": 0,
        "has_extensions": False,
    }
    for num, wire, val in iter_fields(data):
        if num == 1 and wire == 2:
            out["name"] = decode_utf8(val, "FileDescriptorProto.name")
        elif num == 2 and wire == 2:
            out["package"] = decode_utf8(val, "FileDescriptorProto.package")
        elif num == 4 and wire == 2:
            out["messages"].append(parse_message(val))
        elif num == 5 and wire == 2:
            out["enums"].append(parse_enum(val))
        elif num == 6 and wire == 2:
            out["services"].append(parse_service(val))
        elif num == 7 and wire == 2:
            out["has_extensions"] = True
        elif num == 12 and wire == 2:
            out["syntax"] = decode_utf8(val, "FileDescriptorProto.syntax")
        elif num == 14 and wire == 0:
            out["edition"] = to_int32(val)
    return out


def validate_zero_default(field_type: str, default_str: str, enum_values: list[dict[str, Any]] | None) -> None:
    if field_type == "bool":
        if default_str != "false":
            raise FlattenError(f"unsupported non-zero proto2 default '{default_str}' for bool")
    elif field_type in ("string", "bytes"):
        if default_str != "":
            raise FlattenError(f"unsupported non-empty proto2 default '{default_str}' for {field_type}")
    elif field_type in ("float", "double"):
        try:
            fval = float(default_str)
        except ValueError as exc:
            raise FlattenError(f"invalid float default '{default_str}'") from exc
        if not math.isfinite(fval) or fval != 0.0:
            raise FlattenError(f"unsupported non-zero proto2 default '{default_str}' for {field_type}")
    elif field_type == "enum":
        if enum_values is None:
            raise FlattenError("missing enum definition for default validation")
        for ev in enum_values:
            if ev["name"] == default_str and ev["number"] == 0:
                return
        raise FlattenError(f"unsupported non-zero proto2 enum default '{default_str}'")
    else:
        try:
            ival = int(default_str, 0)
        except ValueError as exc:
            raise FlattenError(f"invalid integer default '{default_str}'") from exc
        if ival != 0:
            raise FlattenError(f"unsupported non-zero proto2 default '{default_str}' for {field_type}")


def strip_leading_dot(name: str) -> str:
    return name[1:] if name.startswith(".") else name


def valid_header_token(name: str) -> bool:
    if not name:
        return False
    for ch in name:
        if not (ch.isalnum() or ch in TOKEN_EXTRA):
            return False
    return True


def normalize_allow_metadata(items: list[str]) -> list[str]:
    result: set[str] = set()
    for item in items:
        for part in item.split(","):
            raw = part.strip().lower()
            if not raw:
                continue
            if raw.startswith(":") or not valid_header_token(raw):
                raise FlattenError(f"invalid metadata header name '{raw}'")
            if raw in RESERVED_TRANSPORT_HEADERS:
                raise FlattenError(f"reserved transport header '{raw}' cannot be in metadata_allowlist")
            result.add(raw)
    return sorted(result)


def flatten_descriptor_set(
    raw_bytes: bytes,
    allow_metadata: list[str],
    service_filter: list[str],
) -> dict[str, Any]:
    files: list[dict[str, Any]] = []
    for num, wire, val in iter_fields(raw_bytes):
        if num == 1 and wire == 2:
            files.append(parse_file(val))
    if not files:
        raise FlattenError("FileDescriptorSet contains no FileDescriptorProto entries")

    enums_by_name: dict[str, dict[str, Any]] = {}
    messages_by_name: dict[str, dict[str, Any]] = {}
    services_by_name: dict[str, dict[str, Any]] = {}

    def register_enum(prefix: str, e: dict[str, Any], closed: bool) -> None:
        fq = f"{prefix}.{e['name']}" if prefix else e["name"]
        if fq in enums_by_name:
            raise FlattenError(f"duplicate enum '{fq}'")
        seen_names: set[str] = set()
        for ev in e["values"]:
            if ev["name"] in seen_names:
                raise FlattenError(f"duplicate enum value '{fq}.{ev['name']}'")
            seen_names.add(ev["name"])
        enums_by_name[fq] = {
            "name": fq,
            "closed": closed,
            "values": sorted(e["values"], key=lambda x: (x["number"], x["name"])),
        }

    def register_message(prefix: str, m: dict[str, Any], syntax: str) -> None:
        if m["has_extensions"]:
            raise FlattenError(f"extensions and extension_range are unsupported (message '{m['name']}')")
        fq = f"{prefix}.{m['name']}" if prefix else m["name"]
        if fq in messages_by_name:
            raise FlattenError(f"duplicate message '{fq}'")
        for sub_e in m["enums"]:
            register_enum(fq, sub_e, syntax == "proto2")
        for sub_m in m["nested"]:
            register_message(fq, sub_m, syntax)
        messages_by_name[fq] = {
            "name": fq,
            "syntax": syntax,
            "map_entry": bool(m["map_entry"]),
            "raw_fields": m["fields"],
            "raw_oneofs": m["oneofs"],
        }

    for f in files:
        if f["has_extensions"]:
            raise FlattenError(f"file-level extensions are unsupported ({f['name']})")
        if f["edition"] != 0 or f["syntax"] == "editions":
            raise FlattenError(f"Protobuf editions are unsupported ({f['name']})")
        if f["syntax"] not in ("", "proto2", "proto3"):
            raise FlattenError(f"unsupported proto syntax '{f['syntax']}' in {f['name']}")
        syntax = "proto3" if f["syntax"] == "proto3" else "proto2"
        pkg = f["package"]
        for e in f["enums"]:
            register_enum(pkg, e, syntax == "proto2")
        for m in f["messages"]:
            register_message(pkg, m, syntax)
        for s in f["services"]:
            fq_svc = f"{pkg}.{s['name']}" if pkg else s["name"]
            if fq_svc in services_by_name:
                raise FlattenError(f"duplicate service '{fq_svc}'")
            services_by_name[fq_svc] = {"name": fq_svc, "raw_methods": s["methods"]}

    # Validate & normalize every message's fields
    for fq, msg in messages_by_name.items():
        syntax = msg["syntax"]
        raw_oneofs: list[str] = msg["raw_oneofs"]
        synthetic_oneof_indices: set[int] = set()
        for rf in msg["raw_fields"]:
            if rf["proto3_optional"]:
                if syntax != "proto3" or rf["oneof_index"] < 0 or rf["oneof_index"] >= len(raw_oneofs):
                    raise FlattenError(f"invalid proto3_optional metadata on '{fq}.{rf['name']}'")
                synthetic_oneof_indices.add(rf["oneof_index"])

        oneof_remap: dict[int, int] = {}
        real_oneofs: list[str] = []
        for idx, oname in enumerate(raw_oneofs):
            if idx in synthetic_oneof_indices:
                continue
            if not oname:
                raise FlattenError(f"unnamed oneof in '{fq}'")
            oneof_remap[idx] = len(real_oneofs)
            real_oneofs.append(oname)

        normalized_fields: list[dict[str, Any]] = []
        seen_numbers: set[int] = set()
        seen_names: set[str] = set()
        seen_json_names: set[str] = set()

        for rf in msg["raw_fields"]:
            if rf["extendee"]:
                raise FlattenError(f"field extendee is unsupported on '{fq}.{rf['name']}'")
            fnum = rf["number"]
            if fnum <= 0 or fnum > MAX_FIELD_NUMBER or (19000 <= fnum <= 19999):
                raise FlattenError(f"invalid field number {fnum} on '{fq}.{rf['name']}'")
            if fnum in seen_numbers:
                raise FlattenError(f"duplicate field number {fnum} on '{fq}'")
            seen_numbers.add(fnum)

            fname = rf["name"]
            if not fname or fname in seen_names:
                raise FlattenError(f"invalid or duplicate field name '{fname}' on '{fq}'")
            seen_names.add(fname)

            jname = rf["json_name"] or fname
            if jname in seen_json_names:
                raise FlattenError(f"duplicate json_name '{jname}' on '{fq}'")
            seen_json_names.add(jname)

            ftype_num = rf["type"]
            if ftype_num == 10:
                raise FlattenError(f"deprecated proto2 groups are unsupported ('{fq}.{fname}')")
            if ftype_num not in FIELD_TYPE_NAMES:
                raise FlattenError(f"unsupported field type {ftype_num} on '{fq}.{fname}'")
            ftype = FIELD_TYPE_NAMES[ftype_num]

            label = rf["label"]
            if label not in (1, 2, 3):
                raise FlattenError(f"invalid label {label} on '{fq}.{fname}'")

            ref_name = strip_leading_dot(rf["type_name"])
            enum_def = None
            if ftype == "message":
                if ref_name not in messages_by_name:
                    raise FlattenError(f"unresolved message type '{rf['type_name']}' (did you pass --include_imports?)")
            elif ftype == "enum":
                if ref_name not in enums_by_name:
                    raise FlattenError(f"unresolved enum type '{rf['type_name']}' (did you pass --include_imports?)")
                enum_def = enums_by_name[ref_name]

            if rf["has_default"]:
                if syntax != "proto2":
                    raise FlattenError(f"default_value unexpected outside proto2 on '{fq}.{fname}'")
                validate_zero_default(ftype, rf["default_value"], enum_def["values"] if enum_def else None)

            if label == 3:  # LABEL_REPEATED
                if ftype == "message" and messages_by_name[ref_name]["map_entry"]:
                    cardinality = "map"
                else:
                    cardinality = "repeated"
            else:
                cardinality = "singular"

            oneof_idx = -1
            if rf["oneof_index"] >= 0 and not rf["proto3_optional"]:
                if rf["oneof_index"] not in oneof_remap:
                    raise FlattenError(f"invalid oneof_index on '{fq}.{fname}'")
                if cardinality != "singular":
                    raise FlattenError(f"non-singular oneof field '{fq}.{fname}'")
                oneof_idx = oneof_remap[rf["oneof_index"]]

            if cardinality != "singular":
                presence = "none"
            elif label == 2:  # LABEL_REQUIRED
                if syntax != "proto2":
                    raise FlattenError(f"required field unexpected in proto3 '{fq}.{fname}'")
                presence = "required"
            elif syntax == "proto2" or rf["proto3_optional"] or ftype == "message" or oneof_idx >= 0:
                presence = "explicit"
            else:
                presence = "implicit"

            if cardinality == "repeated":
                if rf["has_packed"]:
                    if rf["packed"] and ftype not in PACKABLE_TYPES:
                        raise FlattenError(f"packed=true invalid on non-packable field '{fq}.{fname}'")
                    packed = bool(rf["packed"])
                else:
                    packed = (syntax == "proto3") and (ftype in PACKABLE_TYPES)
            else:
                if rf["has_packed"] and rf["packed"]:
                    raise FlattenError(f"packed=true invalid on non-repeated field '{fq}.{fname}'")
                packed = False

            normalized_fields.append({
                "number": fnum,
                "name": fname,
                "json_name": jname,
                "type": ftype,
                "type_ref": ref_name if ftype in ("message", "enum") else "",
                "cardinality": cardinality,
                "presence": presence,
                "packed": packed,
                "oneof_index": oneof_idx,
            })

        msg["fields"] = sorted(normalized_fields, key=lambda x: x["number"])
        msg["oneofs"] = real_oneofs

    # Validate map_entry structural requirements
    for fq, msg in messages_by_name.items():
        if not msg["map_entry"]:
            continue
        by_num = {f["number"]: f for f in msg["fields"]}
        if set(by_num.keys()) != {1, 2}:
            raise FlattenError(f"map_entry message '{fq}' must contain exactly fields 1 and 2")
        kf, vf = by_num[1], by_num[2]
        if kf["cardinality"] != "singular" or kf["type"] not in MAP_KEY_TYPES:
            raise FlattenError(f"invalid map key type '{kf['type']}' in '{fq}'")
        if vf["cardinality"] != "singular":
            raise FlattenError(f"invalid map value cardinality in '{fq}'")

    # Validate services
    requested_services = {s.strip() for item in service_filter for s in item.split(",") if s.strip()}
    if requested_services:
        missing = requested_services - set(services_by_name.keys())
        if missing:
            raise FlattenError(f"requested service(s) not found: {', '.join(sorted(missing))}")
        selected_service_names = sorted(requested_services)
    else:
        selected_service_names = sorted(services_by_name.keys())

    # Reachability filter if --service was given; otherwise keep all sorted enums/messages
    if requested_services:
        needed_msgs: set[str] = set()
        needed_enums: set[str] = set()
        queue: list[str] = []
        for sname in selected_service_names:
            for rm in services_by_name[sname]["raw_methods"]:
                in_ref = strip_leading_dot(rm["input_type"])
                out_ref = strip_leading_dot(rm["output_type"])
                for r in (in_ref, out_ref):
                    if r not in messages_by_name:
                        raise FlattenError(f"unresolved method message '{r}'")
                    if r not in needed_msgs:
                        needed_msgs.add(r)
                        queue.append(r)
        while queue:
            cur = queue.pop()
            for f in messages_by_name[cur]["fields"]:
                if f["type"] == "message" and f["type_ref"] not in needed_msgs:
                    needed_msgs.add(f["type_ref"])
                    queue.append(f["type_ref"])
                elif f["type"] == "enum":
                    needed_enums.add(f["type_ref"])
        selected_enum_names = sorted(needed_enums)
        selected_msg_names = sorted(needed_msgs)
    else:
        selected_enum_names = sorted(enums_by_name.keys())
        selected_msg_names = sorted(messages_by_name.keys())

    enum_index_map = {name: i for i, name in enumerate(selected_enum_names)}
    msg_index_map = {name: i for i, name in enumerate(selected_msg_names)}

    out_enums = [enums_by_name[name] for name in selected_enum_names]
    out_messages = []
    for name in selected_msg_names:
        m = messages_by_name[name]
        out_fields = []
        for f in m["fields"]:
            tidx = -1
            if f["type"] == "message":
                tidx = msg_index_map[f["type_ref"]]
            elif f["type"] == "enum":
                tidx = enum_index_map[f["type_ref"]]
            out_fields.append({
                "cardinality": f["cardinality"],
                "json_name": f["json_name"],
                "name": f["name"],
                "number": f["number"],
                "oneof_index": f["oneof_index"],
                "packed": f["packed"],
                "presence": f["presence"],
                "type": f["type"],
                "type_index": tidx,
            })
        out_messages.append({
            "fields": out_fields,
            "map_entry": m["map_entry"],
            "name": m["name"],
            "oneofs": m["oneofs"],
            "syntax": m["syntax"],
        })

    out_services = []
    for sname in selected_service_names:
        s = services_by_name[sname]
        methods_out = []
        for rm in sorted(s["raw_methods"], key=lambda x: x["name"]):
            in_ref = strip_leading_dot(rm["input_type"])
            out_ref = strip_leading_dot(rm["output_type"])
            if in_ref not in msg_index_map:
                raise FlattenError(f"unresolved method input '{rm['input_type']}'")
            if out_ref not in msg_index_map:
                raise FlattenError(f"unresolved method output '{rm['output_type']}'")
            methods_out.append({
                "client_streaming": bool(rm["client_streaming"]),
                "input_index": msg_index_map[in_ref],
                "name": rm["name"],
                "output_index": msg_index_map[out_ref],
                "path": f"/{sname}/{rm['name']}",
                "server_streaming": bool(rm["server_streaming"]),
            })
        out_services.append({"methods": methods_out, "name": sname})

    return {
        "enums": out_enums,
        "messages": out_messages,
        "metadata_allowlist": normalize_allow_metadata(allow_metadata),
        "services": out_services,
        "version": 1,
    }


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(description="Flatten FileDescriptorSet into canonical GrpcSchemaBundle JSON.")
    parser.add_argument("--input", required=True, help="Path to FileDescriptorSet (.pb)")
    parser.add_argument("--output", required=True, help="Path to output canonical bundle JSON")
    parser.add_argument("--allow-metadata", action="append", default=[], help="Comma-separated allowed metadata headers")
    parser.add_argument("--service", action="append", default=[], help="Optional fully-qualified service name filter")
    parser.add_argument("--print-sha256", action="store_true", help="Print lowercase SHA-256 hex digest of bundle bytes")
    args = parser.parse_args(argv)

    try:
        raw = Path(args.input).read_bytes()
        bundle = flatten_descriptor_set(raw, args.allow_metadata, args.service)
        encoded = json.dumps(bundle, sort_keys=True, separators=(",", ":"), ensure_ascii=False).encode("utf-8")
        digest = hashlib.sha256(encoded).hexdigest()
        out_path = Path(args.output)
        out_path.parent.mkdir(parents=True, exist_ok=True)
        out_path.write_bytes(encoded)
        if args.print_sha256:
            print(digest)
        return 0
    except (OSError, FlattenError) as exc:
        print(f"flatten_proto_descriptor error: {exc}", file=sys.stderr)
        return 1


if __name__ == "__main__":
    raise SystemExit(main())
