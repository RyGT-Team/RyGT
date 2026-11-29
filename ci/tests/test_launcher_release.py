import sys
import tempfile
import unittest
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
import launcher_release  # noqa: E402

VERSION = '''namespace RyGT
{
    static class LauncherVersion
    {
        public const string Value = "0.3.31";
    }
}
'''
CHANGELOG = '''# RyGT Launcher changelog

Intro.

## Unreleased

* FIX-RT-063: one.
* FIX-RT-064: two.

## 0.3.31 - 2026-11-29

* FEAT-RT-062: older.
'''


class LauncherReleaseTests(unittest.TestCase):
    """FIX-RT-065: the launcher's version is raised at a release, not in each pull request."""

    def test_patch_bump_names_unreleased_and_opens_a_new_one(self):
        version, changelog, number = launcher_release.release(VERSION, CHANGELOG, '2026-12-01')
        self.assertEqual(number, '0.3.32')
        self.assertIn('public const string Value = "0.3.32";', version)
        self.assertIn('## Unreleased\n\n## 0.3.32 - 2026-12-01\n\n* FIX-RT-063: one.\n* FIX-RT-064: two.\n\n'
                      '## 0.3.31 - 2026-11-29', changelog)
        self.assertEqual(changelog.count('## Unreleased'), 1)

    def test_minor_bump_resets_patch(self):
        _, _, number = launcher_release.release(VERSION, CHANGELOG, '2026-12-01', minor=True)
        self.assertEqual(number, '0.4.0')

    def test_empty_unreleased_is_refused(self):
        empty = CHANGELOG.replace('* FIX-RT-063: one.\n* FIX-RT-064: two.\n', '')
        with self.assertRaisesRegex(ValueError, 'empty'):
            launcher_release.release(VERSION, empty, '2026-12-01')

    def test_missing_unreleased_is_refused(self):
        released = CHANGELOG.replace('## Unreleased', '## 0.3.32 - 2026-11-30')
        with self.assertRaisesRegex(ValueError, 'Unreleased'):
            launcher_release.release(VERSION, released, '2026-12-01')

    def test_released_tree_still_passes_the_version_check(self):
        with tempfile.TemporaryDirectory() as folder:
            root = Path(folder)
            (root / 'loader').mkdir()
            (root / 'loader/Version.cs').write_text(VERSION, encoding='utf-8')
            (root / 'loader/CHANGELOG.md').write_text(CHANGELOG, encoding='utf-8')
            self.assertEqual(launcher_release.main(['--root', str(root), '--date', '2026-12-01']), 0)
            self.assertIn('"0.3.32"', (root / 'loader/Version.cs').read_text(encoding='utf-8'))
            # A second release with nothing new is refused, and changes nothing.
            self.assertEqual(launcher_release.main(['--root', str(root), '--date', '2026-12-02']), 1)
            self.assertIn('"0.3.32"', (root / 'loader/Version.cs').read_text(encoding='utf-8'))


if __name__ == '__main__':
    unittest.main()
