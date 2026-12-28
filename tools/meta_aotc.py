#!/usr/bin/env python3
"""Compiles a WASM gameplay system into a .aot module the Meta-Engine will load.

wamrc's defaults are unsafe here: on 64-bit targets it omits memory bounds
checks (the engine runs without hardware ones), and it has no way to stop a
runaway loop. Neither can be detected in a finished .aot, so this tool adds the
required flags, injects a fuel counter at every loop header and function entry,
and stamps a custom section that the engine insists on. AOT modules are native
code: only ship ones you built yourself.

wamrc also freezes the size of a memory the module never grows or measures,
which would leave the engine no room for its transfer arena. The tool adds a
never-called function containing memory.size to prevent that.
"""

import argparse
import os
import shutil
import subprocess
import sys
import tempfile

# Must match kAotMarkerSection / kAotMarker in src/wasm/wasm_runtime.cpp.
MARKER_SECTION = b"meta.aot"
MARKER = b"bounds+stack+fuel:1"
FUEL_EXPORT = b"meta.fuel"      # mutable i64 global, refilled before every call
INITIAL_FUEL = 200_000_000      # covers constructors that run at instantiation

REQUIRED_FLAGS = [
    "--bounds-checks=1",
    "--stack-bounds-checks=1",
    "--disable-simd",         # the runtime is built without SIMD
    "--emit-custom-sections=" + MARKER_SECTION.decode(),
]
FORBIDDEN_PREFIXES = ("--bounds-checks", "--stack-bounds-checks",
                      "--emit-custom-sections", "--enable-simd", "--format", "-o")


def uleb128(value):
    out = bytearray()
    while True:
        byte, value = value & 0x7F, value >> 7
        out.append(byte | (0x80 if value else 0))
        if not value:
            return bytes(out)


def read_uleb128(data, pos):
    value = shift = 0
    while True:
        byte = data[pos]
        pos += 1
        value |= (byte & 0x7F) << shift
        shift += 7
        if not byte & 0x80:
            return value, pos


def sleb128(value):
    out = bytearray()
    while True:
        byte, value = value & 0x7F, value >> 7
        done = (value == 0 and not byte & 0x40) or (value == -1 and byte & 0x40)
        out.append(byte if done else byte | 0x80)
        if done:
            return bytes(out)


def section(section_id, payload):
    return bytes([section_id]) + uleb128(len(payload)) + payload


def fuel_check(fuel):
    """if (fuel == 0) unreachable; fuel -= 1;"""
    get, put = b"\x23" + uleb128(fuel), b"\x24" + uleb128(fuel)
    return get + b"\x50\x04\x40\x00\x0b" + get + b"\x42\x01\x7d" + put


def skip_leb(code, pos, count=1):
    for _ in range(count):
        while code[pos] & 0x80:
            pos += 1
        pos += 1
    return pos


def skip_instruction(code, pos):
    """Returns the position after the instruction at `pos`."""
    op = code[pos]
    pos += 1
    if op in (0x00, 0x01, 0x05, 0x0B, 0x0F, 0x1A, 0x1B, 0xD1) or 0x45 <= op <= 0xC4:
        return pos
    if op in (0x02, 0x03, 0x04, 0x0C, 0x0D, 0x10, 0x3F, 0x40, 0x41, 0x42, 0xD0, 0xD2) \
            or 0x20 <= op <= 0x26:
        return skip_leb(code, pos)
    if op == 0x11:                      # call_indirect
        return skip_leb(code, pos, 2)
    if 0x28 <= op <= 0x3E:              # memory access: align, offset
        return skip_leb(code, pos, 2)
    if op == 0x43:
        return pos + 4
    if op == 0x44:
        return pos + 8
    if op == 0x0E:                      # br_table
        count, pos = read_uleb128(code, pos)
        return skip_leb(code, pos, count + 1)
    if op == 0x1C:                      # typed select
        count, pos = read_uleb128(code, pos)
        return pos + count
    if op == 0xFC:
        sub, pos = read_uleb128(code, pos)
        if sub <= 17:
            operands = 0 if sub < 8 else 2 if sub in (8, 10, 12, 14) else 1
            return skip_leb(code, pos, operands)
    raise ValueError("unsupported instruction 0x%02x (SIMD, atomics and "
                     "exceptions are not enabled in the engine)" % op)


def add_fuel_to_body(body, fuel):
    """Checks fuel on entry and at the top of every loop."""
    groups, pos = read_uleb128(body, 0)
    for _ in range(groups):
        pos = skip_leb(body, pos) + 1   # count, value type
    check = fuel_check(fuel)
    out = bytearray(body[:pos]) + check
    while pos < len(body):
        end = skip_instruction(body, pos)
        out += body[pos:end]
        if body[pos] == 0x03:           # loop
            out += check
        pos = end
    return bytes(out)


def add_entry(payload, entry):
    """Appends to a vector section; returns (payload, index of the entry)."""
    count, start = read_uleb128(payload, 0)
    return uleb128(count + 1) + payload[start:] + entry, count


def prepare(wasm):
    """Instruments a module for the engine and adds the marker section."""
    if wasm[:8] != b"\0asm\x01\0\0\0":
        raise ValueError("not a WebAssembly 1.0 binary")
    sections = []
    pos = 8
    try:
        while pos < len(wasm):
            section_id = wasm[pos]
            size, start = read_uleb128(wasm, pos + 1)
            pos = start + size
            if pos > len(wasm):
                raise ValueError("truncated section")
            sections.append([section_id, wasm[start:pos]])

        by_id = {s[0]: s for s in sections if s[0] != 0}
        if 2 in by_id and read_uleb128(by_id[2][1], 0)[0] != 0:
            raise ValueError("gameplay systems must not import anything")
        if not all(i in by_id for i in (1, 3, 7, 10)):  # type, function, export, code
            raise ValueError("module defines no exported functions")

        # The fuel global, in a new global section if the module has none.
        if 6 not in by_id:
            by_id[6] = [6, b"\0"]
            after = next(i for i, s in enumerate(sections) if s[0] in (7, 8, 9, 10, 11, 12))
            sections.insert(after, by_id[6])
        initial = b"\x7e\x01\x42" + sleb128(INITIAL_FUEL) + b"\x0b"  # mut i64
        by_id[6][1], fuel = add_entry(by_id[6][1], initial)
        export = uleb128(len(FUEL_EXPORT)) + FUEL_EXPORT + b"\x03" + uleb128(fuel)
        by_id[7][1], _ = add_entry(by_id[7][1], export)

        code = by_id[10][1]
        count, start = read_uleb128(code, 0)
        bodies = bytearray(uleb128(count + 1))
        for _ in range(count):
            size, start = read_uleb128(code, start)
            body = add_fuel_to_body(code[start:start + size], fuel)
            bodies += uleb128(len(body)) + body
            start += size

        # An unused () -> () function: memory.size, drop.
        by_id[1][1], type_index = add_entry(by_id[1][1], b"\x60\0\0")
        by_id[3][1], _ = add_entry(by_id[3][1], uleb128(type_index))
        dummy = b"\0\x3f\0\x1a\x0b"
        by_id[10][1] = bytes(bodies) + uleb128(len(dummy)) + dummy
    except (IndexError, StopIteration):
        raise ValueError("truncated or malformed module")

    marker = uleb128(len(MARKER_SECTION)) + MARKER_SECTION + MARKER
    return wasm[:8] + b"".join(section(i, p) for i, p in sections) + section(0, marker)


def main():
    parser = argparse.ArgumentParser(
        description=__doc__.splitlines()[0],
        epilog="Arguments after '--' go to wamrc, e.g. -- --target=aarch64")
    parser.add_argument("input", help=".wasm module")
    parser.add_argument("-o", "--output", help="default: input with .aot suffix")
    parser.add_argument("--wamrc", default=os.environ.get("WAMRC", "wamrc"),
                        help="wamrc executable matching WAMR 2.4.6 (env: WAMRC)")
    argv = sys.argv[1:]
    split = argv.index("--") if "--" in argv else len(argv)
    args = parser.parse_args(argv[:split])
    extra = argv[split + 1:]

    bad = [a for a in extra if a.startswith(FORBIDDEN_PREFIXES)]
    if bad:
        parser.error("these wamrc options are managed by this tool: " + " ".join(bad))
    wamrc = shutil.which(args.wamrc)
    if wamrc is None:
        parser.error("wamrc not found: " + args.wamrc)
    output = args.output or os.path.splitext(args.input)[0] + ".aot"

    with open(args.input, "rb") as f:
        wasm = f.read()
    try:
        prepared = prepare(wasm)
    except ValueError as error:
        parser.error("%s: %s" % (args.input, error))

    with tempfile.TemporaryDirectory() as tmp:
        staged = os.path.join(tmp, "in.wasm")
        result = os.path.join(tmp, "out.aot")
        with open(staged, "wb") as f:
            f.write(prepared)
        run = subprocess.run([wamrc, *extra, *REQUIRED_FLAGS, "-o", result, staged],
                             capture_output=True, text=True)
        if run.returncode != 0 or not os.path.exists(result):
            sys.stderr.write(run.stdout + run.stderr)
            return 1
        shutil.move(result, output)
    return 0


if __name__ == "__main__":
    sys.exit(main())
