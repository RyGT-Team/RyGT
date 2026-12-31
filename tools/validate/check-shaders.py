#!/usr/bin/env python3
"""FEAT-RT-180: compares the shaders a build has made with the limits of graphics cards.

    python check-shaders.py D:\\RyGT                  every store in the build's shaders folder
    python check-shaders.py D:\\RyGT --only vkcheck   only stores with this in their name
    python check-shaders.py D:\\RyGT --card pascal    also what NVIDIA cards before Turing lack

Reads files only: no game and no GPU. The shaders are the ones made for the card the build ran on, so an
RX 6000's mistakes show in a store of an RX 6000. Needs Python 3.14, or an older one with the zstandard
package. With the Vulkan SDK's spirv-val on the path, --val checks the modules' structure too (slow).
Exit code: 0 within the limits, 1 not, 2 nothing read.
"""
import argparse
import collections
import pathlib
import shutil
import struct
import subprocess
import sys

MAGIC = 0x07230203
HEADER = struct.Struct("<4sIIQ")
STAGES = {0: "vertex", 1: "tessellation control", 2: "tessellation evaluation", 3: "geometry", 4: "pixel", 5: "compute"}
INPUT, OUTPUT, WORKGROUP = 1, 3, 4

# The smallest value among AMD's and NVIDIA's desktop drivers for GCN to RDNA 4 and Pascal to RTX 50.
COMPONENTS = 128        # max*InputComponents and max*OutputComponents of every stage, built-ins included
GEOMETRY_TOTAL = {False: 1024, True: 4095}  # maxGeometryTotalOutputComponents on NVIDIA and on AMD: vertices times components
SHARED_BYTES = 32768    # maxComputeSharedMemorySize
GROUP_THREADS = 1024    # maxComputeWorkGroupInvocations

# Capabilities a kind of card has no feature for.
CARDS = {"pascal": {9: "Float16", 5284: "FragmentBarycentricKHR", 5013: "StencilExportEXT"}}


def instructions(words):
    at = 5
    while at < len(words):
        count = words[at] >> 16
        if count == 0 or at + count > len(words):
            raise ValueError("broken module")
        yield words[at] & 0xFFFF, words[at + 1:at + count]
        at += count


class Module:
    def __init__(self, words):
        if len(words) < 5 or words[0] != MAGIC:
            raise ValueError("not SPIR-V")
        self.stage, self.vertices, self.threads = None, 1, 1
        self.amd = False  # made for an AMD card: uses one of AMD's extensions
        self.capabilities, self.types, self.constants, self.variables = set(), {}, {}, []
        self.location, self.builtin, self.patch = {}, set(), set()
        for op, a in instructions(words):
            if op == 17:
                self.capabilities.add(a[0])
            elif op == 10:
                self.amd |= struct.pack(f"<{len(a)}I", *a).startswith(b"SPV_AMD_")
            elif op == 15 and self.stage is None:
                self.stage = a[0]
            elif op == 16 and a[1] == 26:
                self.vertices = a[2]
            elif op == 16 and a[1] == 17:
                self.threads = a[2] * a[3] * a[4]
            elif op == 71 and a[1] == 30:
                self.location[a[0]] = a[2]
            elif op == 71 and a[1] == 11:
                self.builtin.add(a[0])
            elif op == 71 and a[1] == 15:
                self.patch.add(a[0])
            elif op == 72 and a[2] == 11:
                self.builtin.add(a[0])  # a block of built-ins (gl_PerVertex)
            elif op == 43:
                self.constants[a[1]] = a[2]
            elif 19 <= op <= 32:
                self.types[a[0]] = (op, a[1:])
            elif op == 59:
                self.variables.append((a[1], a[0], a[2]))

    def components(self, kind):
        """Numbers of 32 bits in a type."""
        op, a = self.types.get(kind, (0, ()))
        if op in (20, 21, 22):
            return 1 if op == 20 else max(1, a[0] // 32)
        if op in (23, 24):
            return self.components(a[0]) * a[1]
        if op == 28:
            return self.components(a[0]) * self.constants.get(a[1], 1)
        if op == 30:
            return sum(self.components(member) for member in a)
        return 0

    def interface(self, storage):
        """(locations up to the highest used, components of the variables, components of built-ins)."""
        highest = used = builtins = 0
        # Every input of these stages, and the outputs of tessellation control, is an array over vertices.
        arrayed = (storage == INPUT and self.stage in (1, 2, 3)) or (storage == OUTPUT and self.stage == 1)
        for name, pointer, where in self.variables:
            if where != storage or name in self.patch:
                continue
            kind = self.types[pointer][1][1]
            if self.types.get(kind, (0,))[0] == 28 and arrayed:
                kind = self.types[kind][1][0]
            size = self.components(kind)
            if name in self.builtin or kind in self.builtin:
                builtins += size
            elif name in self.location:
                op, a = self.types.get(kind, (0, ()))
                slots = self.constants.get(a[1], 1) if op == 28 else 1
                highest = max(highest, self.location[name] + slots)
                used += size
        return highest, used, builtins


def check(module, card=None, amd=False):
    """The limits the module is over, as (rule, what it has). amd: it was made for an AMD card."""
    over = []
    geometry_total = GEOMETRY_TOTAL[amd]
    stage = STAGES.get(module.stage, "other")
    for storage, side in ((INPUT, "inputs"), (OUTPUT, "outputs")):
        if module.stage == 5 or (module.stage == 0 and storage == INPUT) or (module.stage == 4 and storage == OUTPUT):
            continue  # vertex attributes and colour targets have limits of their own
        slots, used, builtins = module.interface(storage)
        total = slots * 4 + builtins
        if slots and total > COMPONENTS:
            over.append((f"{stage} {side} over {COMPONENTS} components", f"location {slots - 1} is used, with {builtins} of built-ins: {total}"))
        if module.stage == 3 and storage == OUTPUT and module.vertices * (used + builtins) > geometry_total:
            over.append((f"geometry outputs over {geometry_total} components in all", f"{module.vertices} vertices of {used + builtins}"))
    if module.stage == 5:
        shared = 4 * sum(module.components(module.types[p][1][1]) for _, p, where in module.variables if where == WORKGROUP)
        if shared > SHARED_BYTES:
            over.append((f"shared memory over {SHARED_BYTES} bytes", str(shared)))
        if module.threads > GROUP_THREADS:
            over.append((f"a compute group over {GROUP_THREADS} threads", str(module.threads)))
    for capability, name in CARDS.get(card, {}).items():
        if capability in module.capabilities:
            over.append((f"{card} has no {name}", stage))
    return over


def decompressor():
    try:
        from compression import zstd
        return zstd.decompress
    except ImportError:
        pass
    try:
        import zstandard
        return lambda data: zstandard.ZstdDecompressor().decompress(data, max_output_size=1 << 28)
    except ImportError:
        sys.exit("Not run: the stores are compressed. Use Python 3.14, or: python -m pip install zstandard")


def modules(store):
    """(name, bytes) of each module in a store: packed or one file each. A later record replaces an earlier one."""
    found = {}
    for pack in sorted(store.glob("pack-*.dat")):
        with open(pack, "rb") as file:
            while len(header := file.read(HEADER.size)) == HEADER.size:
                magic, name_size, size, _ = HEADER.unpack(header)
                if magic != b"RPK1":
                    break
                name = file.read(name_size).decode(errors="replace")
                if name.endswith(".spv"):
                    found[name] = (pack, file.tell(), size)
                file.seek(size, 1)
    for name, (pack, at, size) in found.items():
        with open(pack, "rb") as file:
            file.seek(at)
            yield name, file.read(size)
    for path in sorted(store.glob("*.spv")):
        if path.name not in found:
            yield path.name, path.read_bytes()


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("build", type=pathlib.Path, help="a build's folder, its shaders folder or one store")
    parser.add_argument("--only", default="", help="only stores with this in their name")
    parser.add_argument("--card", choices=sorted(CARDS), help="also what this kind of card lacks")
    parser.add_argument("--val", action="store_true", help="also run the Vulkan SDK's spirv-val")
    args = parser.parse_args()
    root = args.build / "shaders" if (args.build / "shaders").is_dir() else args.build
    stores = [d for d in [root, *root.iterdir()] if d.is_dir() and args.only in d.name
              and (any(d.glob("pack-*.dat")) or any(d.glob("*.spv")))] if root.is_dir() else []
    if not stores:
        print(f"Not run: no shader store in {root}")
        return 2
    validator = shutil.which("spirv-val") if args.val else None
    if args.val and not validator:
        print("Not run: spirv-val is not on the path. It comes with the Vulkan SDK.")
        return 2
    unpack, bad = None, 0
    for store in stores:
        stages, rules, broken, read = collections.Counter(), collections.defaultdict(list), 0, []
        for name, data in modules(store):
            if data[:4] == b"\x28\xb5\x2f\xfd":
                unpack = unpack or decompressor()
                data = unpack(data)
            try:
                module = Module(struct.unpack(f"<{len(data) // 4}I", data[:len(data) // 4 * 4]))
            except (ValueError, IndexError, KeyError):
                broken += 1
                continue
            stages[STAGES.get(module.stage, "other")] += 1
            read.append((name, module))
            if validator:
                run = subprocess.run([validator, "--target-env", "vulkan1.3", "-"], input=data, capture_output=True)
                if run.returncode:
                    rules["spirv-val"].append(f"{name}: {run.stderr.decode(errors='replace').strip().splitlines()[0]}")
        amd = any(module.amd for _, module in read)
        for name, module in read:
            for rule, has in check(module, args.card, amd):
                rules[rule].append(f"{name}: {has}")
        print(f"\n{store.name}, made for {'AMD' if amd else 'another card than AMD'}: {sum(stages.values())} shaders ({', '.join(f'{n} {s}' for s, n in stages.most_common())})")
        if broken:
            print(f"  {broken} could not be read")
        for rule, hits in sorted(rules.items(), key=lambda r: -len(r[1])):
            print(f"  OVER: {rule}: {len(hits)} shaders")
            for hit in hits[:3]:
                print(f"    {hit}")
        if not rules:
            print("  within the limits")
        bad += len(rules)
    return int(bad != 0)


if __name__ == "__main__":
    sys.exit(main())
