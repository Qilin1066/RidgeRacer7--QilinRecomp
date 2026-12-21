"""Make a checked C++ pipeline seed from one or more renderer journals."""
import argparse
from pathlib import Path
import re
import struct
import sys

from shader_build_common import write_generated

GX_HEADER = struct.Struct("<8sII")
RR7_HEADER = struct.Struct("<8sIIQ")
RR7_KEY_BYTES = 64


def fnv64(data):
    value = 0xCBF29CE484222325
    for byte in data:
        value = ((value ^ byte) * 0x100000001B3) & 0xFFFFFFFFFFFFFFFF
    return value


def gx_records(data, path, shape, recover=False):
    if len(data) < GX_HEADER.size:
        raise ValueError(f"{path}: pipeline journal header is incomplete")
    magic, key_bytes, words = GX_HEADER.unpack_from(data)
    if magic != b"POPKEYS1":
        raise ValueError(f"{path}: invalid pipeline journal signature")
    if (key_bytes, words) != shape:
        raise ValueError(f"{path}: pipeline key layout is {key_bytes}/{words}, expected {shape[0]}/{shape[1]}")
    offset = GX_HEADER.size
    result = []
    while offset < len(data):
        kind = data[offset]
        size = 1 + key_bytes + (words * 4 if kind == 1 else 0)
        if kind > 1 or size > len(data) - offset:
            issue = f"{path}: incomplete or invalid pipeline record at byte {offset}"
            if not recover:
                raise ValueError(issue)
            print(f"{issue}; using the complete prefix", file=sys.stderr)
            break
        result.append(data[offset:offset + size])
        offset += size
    return result


def rr7_records(data, path, version):
    if len(data) < RR7_HEADER.size:
        raise ValueError(f"{path}: pipeline journal header is incomplete")
    magic, actual_version, count, checksum = RR7_HEADER.unpack_from(data)
    if magic != b"RR7PKEYS":
        raise ValueError(f"{path}: invalid pipeline journal signature")
    if version != actual_version:
        raise ValueError(f"{path}: pipeline key version is {actual_version}, expected {version}")
    body = data[RR7_HEADER.size:]
    if len(body) != count * RR7_KEY_BYTES or fnv64(body) != checksum:
        raise ValueError(f"{path}: incomplete or damaged pipeline journal")
    return [body[i:i + RR7_KEY_BYTES] for i in range(0, len(body), RR7_KEY_BYTES)]


def read_seed(path):
    text = path.read_text(encoding="utf-8")
    match = re.fullmatch(r"(?:\s*//[^\n]*\n)*\s*static const unsigned char kPipelineSeed\[\]\s*=\s*"
                         r"\{((?:\s*0x[0-9a-fA-F]{2}\s*,)+)\s*\};\s*", text)
    if not match:
        raise ValueError(f"{path}: invalid generated pipeline seed")
    return bytes(int(word, 16) for word in re.findall(r"0x([0-9a-fA-F]{2})", match[1]))


def version_from(header):
    versions = re.findall(r"^[ \t]*(?:inline[ \t]+)?constexpr[ \t]+uint32_t[ \t]+"
                          r"kPipelineKeyVersion[ \t]*=[ \t]*([0-9]+)[ \t]*;",
                          header.read_text(encoding="utf-8"), re.MULTILINE)
    if len(versions) != 1 or not 0 < int(versions[0]) <= 0xffffffff:
        raise ValueError(f"{header}: expected one positive 32-bit pipeline key version")
    return int(versions[0])


def main(*, gx_shape=None, version_header=None):
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--check", action="store_true", help="validate an existing seed")
    if gx_shape is not None:
        parser.add_argument("--recover-prefix", action="store_true", help="use the complete prefix of a damaged journal")
    parser.add_argument("seed", type=Path, help="generated header")
    parser.add_argument("journals", type=Path, nargs="*", help="renderer journal files")
    args = parser.parse_args()
    recover = getattr(args, "recover_prefix", False)
    if args.check and (args.journals or recover):
        parser.error("--check takes one seed")
    # (With none, the seed in the repository was written over with one of no pipelines, and it said so as a success.)
    if not args.check and not args.journals:
        parser.error("give the journals to make the seed from (the renderer's pipelines.keys files)")
    try:
        version = version_from(version_header) if version_header is not None else None
        if gx_shape is not None:
            def read_records(data, path):
                return gx_records(data, path, gx_shape, recover)
        else:
            def read_records(data, path):
                return rr7_records(data, path, version)
        if args.check:
            records = read_records(read_seed(args.seed), args.seed)
            print(f"{args.seed}: {len(records)} pipelines")
            return 0
        sources = args.journals if version_header is None else [version_header, *args.journals]
        if args.seed.exists() and any(args.seed.samefile(path) for path in sources):
            raise ValueError(f"{args.seed}: the seed would replace an input file")
        unique = {}
        for path in args.journals:
            for record in read_records(path.read_bytes(), path):
                unique.setdefault(record, None)
        if not unique:
            raise ValueError("the supplied journals contain no complete pipeline records")
        body = b"".join(unique)
        if gx_shape is not None:
            blob = GX_HEADER.pack(b"POPKEYS1", *gx_shape) + body
            columns = 24
            uber = sum(record[0] == 0 for record in unique)
            detail = f"({uber} of the ubershader's, {len(unique) - uber} specialised). The renderer compiles them as the game starts."
        else:
            blob = RR7_HEADER.pack(b"RR7PKEYS", version, len(unique), fnv64(body)) + body
            columns = 16
            detail = f"({len(unique)}), as pipelines.keys holds them. The renderer makes them ahead as the game starts."
        lines = ["// Generated by tools/make_pipeline_seed.py: the pipelines seen while making this build",
                 f"// {detail}", "static const unsigned char kPipelineSeed[] = {"]
        for i in range(0, len(blob), columns):
            lines.append("    " + ", ".join(f"0x{byte:02x}" for byte in blob[i:i + columns]) + ",")
        lines.append("};")
        write_generated(args.seed, lines)
    except (OSError, ValueError) as error:
        print(f"make_pipeline_seed: {error}", file=sys.stderr)
        return 1
    print(f"{args.seed}: {len(unique)} pipelines, {len(blob)} bytes")
    return 0
