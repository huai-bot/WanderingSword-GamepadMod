"""Read-only check of the installed game's timer-save layout (Python 3, no dependencies).

Usage: python tools/test/verify_save_layout.py "C:\\path\\to\\JH-Win64-Shipping.exe"
"""

import argparse
import mmap
from pathlib import Path
import re
import struct
import zlib


IMAGE_SCN_MEM_READ = 0x40000000
IMAGE_SCN_MEM_EXECUTE = 0x20000000
IMAGE_REL_BASED_ABSOLUTE = 0
IMAGE_REL_BASED_DIR64 = 10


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
        self.base, = struct.unpack_from("<Q", data, self.optional + 24)
        self.size, = struct.unpack_from("<I", data, self.optional + 56)
        directory_count, = struct.unpack_from("<I", data, self.optional + 108)
        require(directory_count >= 6, "missing PE data directories")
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

    def mapped(self, rva, flags):
        # Some RIP operands reference zero-initialized globals outside a section's on-disk bytes.
        return any(start <= rva < start + max(virtual_size, raw_size) and properties & flags == flags
                   for virtual_size, start, raw_size, _, properties in self.sections)

    def directory(self, index):
        start, size = struct.unpack_from("<II", self.data, self.optional + 112 + index * 8)
        require(start and size, f"missing PE directory {index}")
        return self.read(start, size)


def verify_rebases(exe, checks, pointers):
    blocks = exe.directory(5)
    protected = set().union(*(range(rva, rva + size) for rva, size in checks))
    rebased_pointers = set()
    cursor = 0
    while cursor < len(blocks):
        page, size = struct.unpack_from("<II", blocks, cursor)
        require(size >= 8 and size % 2 == 0 and cursor + size <= len(blocks), "invalid base-relocation block")
        for (entry,) in struct.iter_unpack("<H", blocks[cursor + 8:cursor + size]):
            kind = entry >> 12
            if kind == IMAGE_REL_BASED_ABSOLUTE:
                continue
            require(kind == IMAGE_REL_BASED_DIR64, f"unexpected PE64 base-relocation kind {kind}")
            address = page + (entry & 0xFFF)
            require(protected.isdisjoint(range(address, address + 8)),
                    f"ASLR alters the verified code at RVA {address:#x}")
            if address in pointers:
                rebased_pointers.add(address)
        cursor += size
    require(rebased_pointers == pointers, "save-path vtable pointers are missing an ASLR fixup")


def verify_copy(exe, source, functions, constants, name, size, destination):
    rva = constants[name + "Rva"]
    end, unwind = functions[rva]
    require(end == rva + size, f"{name}: unexpected runtime function bounds")
    version_flags, prolog, codes, _ = exe.read(unwind, 4, IMAGE_SCN_MEM_READ)
    unwind_size = 4 + 2 * ((codes + 1) & ~1)
    require(version_flags == 0x11 and 0 < prolog <= size and unwind_size <= 0x40,
            f"{name}: unexpected unwind format")
    exe.read(unwind, unwind_size, IMAGE_SCN_MEM_READ)
    block = re.search(rf"\b{name}Relocs\[\]\s*=\s*\{{([^}}]+)\}}", source)
    require(block is not None, f"{name}: missing relocation list in source")
    fields = [int(text, 16) for text in re.findall(r"-?0x[0-9a-fA-F]+", block[1])]
    require(fields and len({abs(value) for value in fields}) == len(fields), f"{name}: invalid relocation list")
    code = exe.read(rva, size, IMAGE_SCN_MEM_EXECUTE)
    for value in fields:
        field = abs(value)
        tail = 4 + (value < 0)  # Some RIP operands are followed by a one-byte immediate.
        require(field + tail <= size, f"{name}: relative field {value:#x} outside function")
        displacement, = struct.unpack_from("<i", code, field)
        target = rva + field + tail + displacement
        require(0 <= target < exe.size and not rva <= target < end,
                f"{name}: relative field {value:#x} does not target external image data/code")
        require(exe.mapped(target, IMAGE_SCN_MEM_READ), f"{name}: relative field {value:#x} targets an unmapped section")
        for near in (0x18000000, 0x47FF0000):  # First/last candidate page of the private allocation.
            relocated = target - (near + destination + field + tail)
            require(-(1 << 31) <= relocated < (1 << 31), f"{name}: relative field {value:#x} cannot reach its target")
    print(f"{name}: verified function bounds, {codes} unwind slots, {len(fields)} relative fields")


def verify_call(exe, rva, target):
    opcode, delta = struct.unpack("<Bi", exe.read(rva, 5, IMAGE_SCN_MEM_EXECUTE))
    require(opcode == 0xE8 and rva + 5 + delta == target, f"unexpected near CALL at RVA {rva:#x}")


def verify(exe, source):
    constants = {name: int(text, 16) for name, text in re.findall(r"\b(\w+)\s*=\s*0x([0-9a-fA-F]+)", source)}
    require(exe.timestamp == constants["ImageStamp"] and exe.size == constants["ImageSize"],
            f"game build mismatch: PE timestamp {exe.timestamp:#010x}, image size {exe.size:#x}")
    block = re.search(r"\bchecks\[\]\s*=\s*\{(.*?)\};", source, re.DOTALL)
    require(block is not None, "missing fingerprint table in source")
    checks = []
    for label, length, expected in re.findall(r"\{\s*(\w+),\s*(0x\w+),\s*(0x\w+)\s*\}", block[1]):
        rva = int(label, 16) if label.startswith("0x") else constants[label]
        size, crc = int(length, 16), int(expected, 16)
        actual = zlib.crc32(exe.read(rva, size, IMAGE_SCN_MEM_EXECUTE))
        require(actual == crc, f"{label} ({rva:#x}): CRC32 {actual:08X} != {crc:08X}")
        checks.append((rva, size))
    require(len(checks) == 14, "unexpected number of fingerprint regions")

    complete, request = constants["CompleteRva"], constants["RequestRva"]
    functions = {rva: (end, uw) for rva, end, uw in struct.iter_unpack("<III", exe.directory(3))}
    verify_copy(exe, source, functions, constants, "Complete", 0x89B, 0)
    verify_copy(exe, source, functions, constants, "Request", 0x1E9, constants["RequestOffset"])
    for site, target in [(0x7F0, 0x1263E00), (0x806, 0x1263E00), (0x819, constants["NotifyRva"]),
                         (0x388, constants["NpcSnapshotRva"])]:
        verify_call(exe, complete + site, target)
    verify_call(exe, request + 0xFB, 0x1236810)  # Callback registration, omitted from the private copy.
    verify_call(exe, constants["AutoRva"] + 0x67, constants["SaveConfigRva"])
    for site, destination in [(0x62D, 0x6A8), (0x84E, 0x869)]:
        opcode, delta = struct.unpack("<Bb", exe.read(complete + site, 2, IMAGE_SCN_MEM_EXECUTE))
        require(opcode == 0x74 and site + 2 + delta == destination, f"unexpected preview branch at {site:#x}")

    vtable = constants["PathVtableRva"]
    pointers = {constants["PathObjectRva"]: vtable, vtable + 0x30: constants["SavePathRva"], vtable + 0x18: 0x1236230}
    for address, target in pointers.items():
        value, = struct.unpack("<Q", exe.read(address, 8, IMAGE_SCN_MEM_READ))
        require(value == exe.base + target, f"unexpected save-path vtable target at RVA {address:#x}")
    verify_rebases(exe, checks, pointers.keys())
    print(f"PASS: game build, {len(checks)} fingerprints, save call sites, preview branches and save-path vtable")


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
    source_path = Path(__file__).resolve().parents[2] / "src" / "native" / "save_fixed.inc"
    try:
        source = source_path.read_text(encoding="utf-8")
        with args.game_exe.open("rb") as handle, mmap.mmap(handle.fileno(), 0, access=mmap.ACCESS_READ) as data:
            exe = PE(data)
            verify(exe, source)
            verify_interaction(exe, source_path.with_name("interact_filter.inc").read_text(encoding="utf-8"))
    except (OSError, ValueError, struct.error, KeyError) as exc:
        parser.exit(1, f"Save layout verification failed: {exc}\n")


if __name__ == "__main__":
    main()
