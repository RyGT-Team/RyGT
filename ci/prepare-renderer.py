"""Prepare the exact renderer source revision used by this RyGT release: this repository's
renderer/ folder (FEAT-RT-058), or, for older commits, a checkout of the pinned shadGT revision."""
import argparse
import json
import os
from pathlib import Path
import re
import subprocess


def run(*args):
    subprocess.run(args, check=True)


IN_REPO_REPOSITORY = "https://github.com/RyGT-Team/RyGT.git"


def prepare_in_repo(root, source, destination):
    """FEAT-RT-058: the renderer's source is this repository's renderer/ folder, at this commit.
    Its submodules are fetched, and the identity (this repository and commit) is written to
    `destination` (CI-SOURCE.txt), with the source folder in SOURCE-DIR.txt."""
    if source.get("repository") != IN_REPO_REPOSITORY or source.get("path") != "renderer":
        raise SystemExit("In-repository renderer must be this repository's renderer/ folder")
    revision = subprocess.check_output(["git", "-C", str(root), "rev-parse", "HEAD"], text=True).strip()
    if not re.fullmatch(r"[0-9a-f]{40}", revision):
        raise SystemExit("Cannot read this checkout's commit")
    expected = os.environ.get("RENDERER_SHA")
    if expected and expected != revision:
        raise SystemExit("Expected renderer SHA differs from this checkout")
    destination = Path(destination).resolve()
    if destination.exists():
        raise SystemExit(f"Refusing to overwrite existing source: {destination}")
    renderer = root / source["path"]
    if not (renderer / "CMakeLists.txt").is_file():
        raise SystemExit(f"No renderer source in {renderer}")
    run("git", "-C", str(root), "-c", "core.longpaths=true",
        "submodule", "update", "--init", "--recursive", "--jobs", "4", "--", source["path"])
    destination.mkdir(parents=True)
    (destination / "CI-SOURCE.txt").write_text(source["repository"] + "\n" + revision + "\n", encoding="utf-8")
    (destination / "SOURCE-DIR.txt").write_text(str(renderer) + "\n", encoding="utf-8")


def prepare(destination):
    root = Path(__file__).resolve().parent.parent
    source = json.loads((root / "renderer/source.json").read_text(encoding="utf-8"))
    if "path" in source:
        return prepare_in_repo(root, source, destination)
    revision = source["commit"]
    expected = os.environ.get("RENDERER_SHA")
    if expected and not re.fullmatch(r"[0-9a-f]{40}", expected):
        raise SystemExit("Invalid expected renderer SHA")
    if revision == "HEAD":
        if expected:
            revision = expected
        else:
            ref = "refs/heads/" + source["branch"]
            result = subprocess.check_output(["git", "ls-remote", "--exit-code", source["repository"], ref], text=True).splitlines()
            if len(result) != 1 or len(result[0].split()) != 2 or result[0].split()[1] != ref:
                raise SystemExit("Cannot resolve renderer branch")
            revision = result[0].split()[0]
    elif expected and expected != revision:
        raise SystemExit("Expected renderer SHA differs from source pin")
    if not re.fullmatch(r"[0-9a-f]{40}", revision):
        raise SystemExit("Renderer source must be HEAD or a full commit SHA")
    destination = Path(destination).resolve()
    if destination.exists():
        raise SystemExit(f"Refusing to overwrite existing source: {destination}")
    run("git", "init", str(destination))
    run("git", "-C", str(destination), "config", "core.longpaths", "true")
    run("git", "-C", str(destination), "remote", "add", "origin", source["repository"])
    run("git", "-C", str(destination), "fetch", "--depth=1", "origin", revision)
    run("git", "-C", str(destination), "checkout", "--detach", "FETCH_HEAD")
    actual = subprocess.check_output(
        ["git", "-C", str(destination), "rev-parse", "HEAD"], text=True).strip()
    if actual != revision:
        raise SystemExit(f"Renderer revision mismatch: {actual}")
    (destination / "CI-SOURCE.txt").write_text(
        source["repository"] + "\n" + revision + "\n", encoding="utf-8")
    run("git", "-C", str(destination), "-c", "core.longpaths=true",
        "submodule", "update", "--init", "--recursive", "--jobs", "4")


if __name__ == "__main__":
    parser = argparse.ArgumentParser()
    parser.add_argument("destination")
    prepare(parser.parse_args().destination)
