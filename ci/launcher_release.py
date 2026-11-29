#!/usr/bin/env python3
"""FIX-RT-065: bumps the launcher's version when a release is made, not in each pull request.

Pull requests add their lines under `## Unreleased` at the top of loader/CHANGELOG.md and leave
loader/Version.cs alone, so two launcher pull requests no longer change the same version line.
At a release, this script:

- raises the patch number in loader/Version.cs (or the minor number with --minor, only when the
  maintainer says so);
- names the Unreleased section `## x.y.z - YYYY-MM-DD`;
- opens a new, empty `## Unreleased` section above it.

Usage: python3 ci/launcher_release.py [--minor] [--date YYYY-MM-DD] [--root PATH]
"""
import argparse
import datetime
import re
import sys
from pathlib import Path

VERSION_LINE = re.compile(r'(public const string Value = ")(\d+)\.(\d+)\.(\d+)(";)')
SECTION = re.compile(r'^## (.+)$', re.MULTILINE)
UNRELEASED = 'Unreleased'


def unreleased_body(changelog):
    """The text of the first section when it is `## Unreleased`, else None."""
    sections = list(SECTION.finditer(changelog))
    if not sections or sections[0].group(1).strip() != UNRELEASED:
        return None
    end = sections[1].start() if len(sections) > 1 else len(changelog)
    return changelog[sections[0].end():end]


def next_version(version, minor):
    major, mid, patch = (int(part) for part in version.split('.'))
    return f'{major}.{mid + 1}.0' if minor else f'{major}.{mid}.{patch + 1}'


def release(version_source, changelog, date, minor=False):
    """Returns (new Version.cs text, new CHANGELOG.md text, new version)."""
    match = VERSION_LINE.search(version_source)
    if not match:
        raise ValueError('LauncherVersion.Value not found in loader/Version.cs')
    body = unreleased_body(changelog)
    if body is None:
        raise ValueError('loader/CHANGELOG.md has no "## Unreleased" section at the top')
    if not body.strip():
        raise ValueError('the Unreleased section is empty: nothing to release')
    version = next_version('.'.join(match.group(2, 3, 4)), minor)
    version_source = VERSION_LINE.sub(lambda m: m.group(1) + version + m.group(5), version_source, count=1)
    heading = SECTION.search(changelog)
    changelog = (changelog[:heading.start()] + f'## {UNRELEASED}\n\n## {version} - {date}' +
                 changelog[heading.end():])
    return version_source, changelog, version


def main(argv=None):
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    parser.add_argument('--minor', action='store_true', help='raise the minor number (maintainer only)')
    parser.add_argument('--date', default=datetime.date.today().isoformat())
    parser.add_argument('--root', default=Path(__file__).resolve().parents[1], type=Path)
    args = parser.parse_args(argv)
    version_path = args.root / 'loader/Version.cs'
    changelog_path = args.root / 'loader/CHANGELOG.md'
    try:
        version_source, changelog, version = release(
            version_path.read_text(encoding='utf-8-sig'), changelog_path.read_text(encoding='utf-8-sig'),
            args.date, args.minor)
    except ValueError as error:
        print(f'launcher_release: {error}', file=sys.stderr)
        return 1
    version_path.write_text(version_source, encoding='utf-8', newline='')
    changelog_path.write_text(changelog, encoding='utf-8', newline='')
    print(f'launcher {version}')
    return 0


if __name__ == '__main__':
    sys.exit(main())
