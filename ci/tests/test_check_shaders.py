"""FEAT-RT-180: tools/validate/check-shaders.py against small modules with known mistakes."""
import importlib.util
import pathlib
import struct
import unittest

PATH = pathlib.Path(__file__).resolve().parents[2] / "tools" / "validate" / "check-shaders.py"
spec = importlib.util.spec_from_file_location("check_shaders", PATH)
tool = importlib.util.module_from_spec(spec)
spec.loader.exec_module(tool)

VERTEX, EVALUATION, GEOMETRY, PIXEL = 0, 2, 3, 4


def module(stage, storage, locations, vertices=1, capabilities=(), amd=False, position=True):
    """vec4 variables at `locations`, and a position."""
    words = [tool.MAGIC, 0x00010600, 0, 1000, 0]

    def put(op, *a):
        words.append((len(a) + 1) << 16 | op)
        words.extend(a)

    for capability in (1, *capabilities):
        put(17, capability)
    if amd:
        text = b"SPV_AMD_shader_explicit_vertex_parameter\0"
        text += b"\0" * (-len(text) % 4)
        put(10, *struct.unpack(f"<{len(text) // 4}I", text))
    put(15, stage, 1, 0)
    if stage == GEOMETRY:
        put(16, 1, 26, vertices)
    for i, location in enumerate(locations):
        put(71, 100 + i, 30, location)
    if position:
        put(71, 99, 11, 0)
    put(22, 2, 32)             # float
    put(23, 3, 2, 4)           # vec4
    put(32, 4, storage, 3)     # pointer
    for i in range(len(locations)):
        put(59, 4, 100 + i, storage)
    if position:
        put(59, 4, 99, storage)
    return tool.Module(words)


class CheckShaders(unittest.TestCase):
    def rules(self, *args, card=None, amd=False, **kwargs):
        return [rule for rule, _ in tool.check(module(*args, **kwargs), card, amd)]

    def test_the_mistake_of_pr_492(self):
        for stage in (VERTEX, EVALUATION, GEOMETRY):
            self.assertEqual(len(self.rules(stage, tool.OUTPUT, (0, 1, 30, 31))), 1, stage)
            self.assertEqual(self.rules(stage, tool.OUTPUT, (0, 1, 26, 27)), [], stage)

    def test_all_locations_without_built_ins_fit(self):
        self.assertEqual(self.rules(EVALUATION, tool.OUTPUT, range(32), position=False), [])

    def test_vertex_attributes_and_colours_are_left_out(self):
        self.assertEqual(self.rules(VERTEX, tool.INPUT, (31,)), [])
        self.assertEqual(self.rules(PIXEL, tool.OUTPUT, (31,)), [])

    def test_geometry_total_depends_on_the_card(self):
        self.assertEqual(len(self.rules(GEOMETRY, tool.OUTPUT, range(7), vertices=40)), 1)
        self.assertEqual(self.rules(GEOMETRY, tool.OUTPUT, range(7), vertices=40, amd=True), [])
        self.assertTrue(module(GEOMETRY, tool.OUTPUT, (0,), amd=True).amd)
        self.assertFalse(module(GEOMETRY, tool.OUTPUT, (0,)).amd)

    def test_what_pascal_lacks(self):
        self.assertEqual(self.rules(PIXEL, tool.INPUT, (0,), capabilities=(5284,)), [])
        self.assertEqual(self.rules(PIXEL, tool.INPUT, (0,), capabilities=(5284, 9), card="pascal"),
                         ["pascal has no Float16", "pascal has no FragmentBarycentricKHR"])

    def test_broken_modules_are_refused(self):
        for words in ([], [1, 2, 3, 4, 5], [tool.MAGIC, 0, 0, 0, 0, 9 << 16 | 71]):
            with self.assertRaises(ValueError):
                tool.Module(words)


if __name__ == "__main__":
    unittest.main()
