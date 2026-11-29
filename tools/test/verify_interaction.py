"""Read-only check of the installed game's interaction filter layout (Python 3, no dependencies).

Usage: python tools/test/verify_interaction.py "C:\\path\\to\\JH-Win64-Shipping.exe"
"""

import argparse
import mmap
from pathlib import Path
import re
import struct


IMAGE_SCN_MEM_EXECUTE = 0x20000000


def require(condition, message):
    if not condition:
        raise ValueError(message)


class PE:
    def __init__(self, data):
        self.data = data
        require(data[:2] == b"MZ", "not a PE executable")
        header, = struct.unpack_from("<I", data, 0x3C)
        require(data[header:header + 4] == b"PE\0\0", "invalid PE signature")
        machine, count, self.timestamp = struct.unpack_from("<HHI", data, header + 4)
        optional_size, = struct.unpack_from("<H", data, header + 20)
        self.optional = header + 24
        magic, = struct.unpack_from("<H", data, self.optional)
        require(machine == 0x8664 and magic == 0x20B and optional_size >= 160, "expected a Win64 executable")
        self.size, = struct.unpack_from("<I", data, self.optional + 56)
        start = self.optional + optional_size
        self.sections = [struct.unpack_from("<IIII12xI", data, start + i * 40 + 8) for i in range(count)]

    def offset(self, rva, size, flags=0):
        for _, start, raw_size, raw_offset, properties in self.sections:
            if start <= rva and rva + size <= start + raw_size and properties & flags == flags:
                offset = raw_offset + rva - start
                if offset + size <= len(self.data):
                    return offset
        raise ValueError(f"unmapped RVA {rva:#x} (size {size:#x})")

    def read(self, rva, size, flags=0):
        offset = self.offset(rva, size, flags)
        return self.data[offset:offset + size]


def verify_call(exe, rva, target):
    opcode, delta = struct.unpack("<Bi", exe.read(rva, 5, IMAGE_SCN_MEM_EXECUTE))
    require(opcode == 0xE8 and rva + 5 + delta == target, f"unexpected near CALL at RVA {rva:#x}")


def verify_interaction(exe, source):
    signatures = {name: bytes(int(value, 16) for value in re.findall(r"0x([0-9a-fA-F]+)", body))
                  for name, body in re.findall(r"const unsigned char (\w+)\[\]\s*=\s*\{([^}]+)\}", source)}
    getters = re.search(r"const uintptr_t getters\[\]\s*=\s*\{([^}]+)\}", source)
    require(getters is not None, "missing interaction class getters")
    sites = [(0x2EBDFB9, "call1"), (0x2EE998B, "call2"),
             (0x2EFF510, "overlapCode"), (0x17B70A0, "interfaceCode")]
    sites += [(int(value, 16), "getterCode") for value in re.findall(r"0x([0-9a-fA-F]+)", getters[1])]
    for rva, name in sites:
        expected = signatures[name]
        require(exe.read(rva, len(expected), IMAGE_SCN_MEM_EXECUTE) == expected,
                f"interaction signature {name} mismatch at RVA {rva:#x}")
    for rva in (0x2EBDFB9, 0x2EE998B):
        verify_call(exe, rva, 0x2EFF510)
        require(((rva + 1) & 7) <= 4, "interaction displacement crosses atomic 8-byte boundary")
    print(f"PASS: {len(sites)} interaction signatures, original overlap targets and atomic patch boundaries")


def main():
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    parser.add_argument("game_exe", type=Path, help="path to the installed JH-Win64-Shipping.exe")
    args = parser.parse_args()
    source_path = Path(__file__).resolve().parents[2] / "src" / "native" / "interact_filter.inc"
    try:
        source = source_path.read_text(encoding="utf-8")
        with args.game_exe.open("rb") as handle, mmap.mmap(handle.fileno(), 0, access=mmap.ACCESS_READ) as data:
            exe = PE(data)
            require((exe.timestamp, exe.size) == (0x697C2BF3, 0x5E64000), "unsupported game build")
            verify_interaction(exe, source)
    except (OSError, ValueError, struct.error, KeyError) as exc:
        parser.exit(1, f"Interaction layout verification failed: {exc}\n")


if __name__ == "__main__":
    main()
