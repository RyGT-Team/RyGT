# SPDX-License-Identifier: GPL-2.0-or-later
"""NativeRenderer::ChangeLog as the sources have it: its class and its two functions."""
from pathlib import Path
import sys

header = Path(sys.argv[1]).read_text(encoding="utf-8")
source = Path(sys.argv[2]).read_text(encoding="utf-8")
start = header.index("    class ChangeLog {")
klass = header[start:header.index("\n    ChangeLog buffer_log;", start)].strip()
start = source.index("void NativeRenderer::ChangeLog::Note(")
check = source.index("bool NativeRenderer::ChangeLog::Untouched(", start)
end = source.index("\n}\n", check) + 3
Path(sys.argv[3]).write_text(klass + "\n" + source[start:end].replace("NativeRenderer::ChangeLog::", "ChangeLog::"), encoding="utf-8")
