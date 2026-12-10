"""Runs nightly-check.sh and publish-nightly.sh against a fake gh that keeps the repository's
tags, releases and runs in a JSON file. --jq filters go through the system jq."""

import json
import os
import pathlib
import subprocess
import sys
import tempfile
import textwrap
import unittest

HERE = pathlib.Path(__file__).resolve().parent
OLD = "1" * 40
NEW = "2" * 40

FAKE_GH = textwrap.dedent(
    r'''
    #!/usr/bin/env python3
    import json, os, subprocess, sys

    path = os.environ["FAKE_GH_STATE"]
    state = json.load(open(path))
    args = sys.argv[1:]
    state["log"].append(args)

    def option(name, default=None):
        return args[args.index(name) + 1] if name in args else default

    def fields():
        values = {}
        for flag in ("-f", "-F"):
            for i, arg in enumerate(args):
                if arg == flag:
                    key, value = args[i + 1].split("=", 1)
                    values[key] = value
        return values

    def out(value):
        text = json.dumps(value)
        jq = option("--jq")
        if jq:
            text = subprocess.run(["jq", "-r", jq], input=text, capture_output=True, text=True,
                                  check=True).stdout
        sys.stdout.write(text if text.endswith("\n") else text + "\n")

    def finish(code=0):
        json.dump(state, open(path, "w"))
        sys.exit(code)

    release = state.get("release")
    if args[0] == "api":
        endpoint = next(a for a in args[1:] if a.startswith("repos/"))
        method = option("--method", "GET")
        if endpoint.endswith("/commits/nx2"):
            out({"sha": state["head"]})
        elif endpoint.endswith("/git/ref/tags/nightly"):
            if not state.get("tag"):
                finish(1)
            out({"object": {"sha": state["tag"], "type": "commit"}})
        elif method == "PATCH" and endpoint.endswith("/git/refs/tags/nightly"):
            assert fields()["force"] == "true"
            state["tag"] = fields()["sha"]
        elif method == "POST" and endpoint.endswith("/git/refs"):
            assert fields()["ref"] == "refs/tags/nightly"
            state["tag"] = fields()["sha"]
        else:
            finish(2)
    elif args[:2] == ["run", "list"]:
        out(state["runs"])
    elif args[:2] == ["release", "view"]:
        if not release:
            finish(1)
        out({"tagName": "nightly", "assets": [{"name": n} for n in release["assets"]]})
    elif args[:2] == ["release", "create"]:
        assert "--verify-tag" in args and state.get("tag")
        files = [a for a in args[3:] if "/dist/" in a]
        state["release"] = {"assets": sorted(os.path.basename(f) for f in files),
                            "title": option("--title"),
                            "notes": open(option("--notes-file")).read(),
                            "prerelease": "--prerelease" in args,
                            "latest": "--latest=false" not in args}
    elif args[:2] == ["release", "upload"]:
        assert "--clobber" in args
        files = [a for a in args[3:] if "/dist/" in a]
        release["assets"] = sorted(set(release["assets"]) | {os.path.basename(f) for f in files})
    elif args[:2] == ["release", "delete-asset"]:
        release["assets"].remove(args[3])
    elif args[:2] == ["release", "edit"]:
        release.update(title=option("--title"), notes=open(option("--notes-file")).read(),
                       prerelease="--prerelease" in args, latest="--latest=false" not in args)
    else:
        finish(2)
    finish()
    ''').lstrip()


class NightlyScripts(unittest.TestCase):
    def setUp(self):
        self.dir = pathlib.Path(tempfile.mkdtemp())
        (self.dir / "bin").mkdir()
        gh = self.dir / "bin" / "gh"
        gh.write_text(FAKE_GH)
        gh.chmod(0o755)
        self.state_path = self.dir / "state.json"
        self.env = dict(os.environ, FAKE_GH_STATE=str(self.state_path),
                        GITHUB_REPOSITORY="test/lichii",
                        PATH=f"{self.dir / 'bin'}{os.pathsep}{os.environ['PATH']}")

    def tearDown(self):
        subprocess.run(["rm", "-rf", str(self.dir)], check=True)

    def save(self, **state):
        state.setdefault("log", [])
        state.setdefault("runs", [])
        self.state_path.write_text(json.dumps(state))

    def load(self):
        return json.loads(self.state_path.read_text())

    def check(self, force=False):
        result = subprocess.run([str(HERE / "nightly-check.sh"), "nx2", str(force).lower()],
                                env=self.env, capture_output=True, text=True, check=True)
        return dict(line.split("=", 1) for line in result.stdout.split())

    def publish(self, commit, notes, *files):
        notes_file = self.dir / "notes.md"
        notes_file.write_text(notes)
        paths = []
        for name in files:
            path = self.dir / "dist" / name
            path.parent.mkdir(exist_ok=True)
            path.write_text(name)
            paths.append(str(path))
        return subprocess.run([str(HERE / "publish-nightly.sh"), commit, "Lichii nightly",
                               str(notes_file), *paths],
                              env=self.env, capture_output=True, text=True)

    @staticmethod
    def run_of(sha, status="completed", conclusion="success"):
        return {"displayTitle": f"release-binaries nightly {sha}", "status": status,
                "conclusion": conclusion}

    def test_no_build_when_the_nightly_has_the_head(self):
        self.save(head=NEW, tag=NEW)
        self.assertEqual(self.check(), {"sha": NEW, "dispatch": "false"})

    def test_build_when_nx2_moved(self):
        self.save(head=NEW, tag=OLD, runs=[self.run_of(OLD), {"displayTitle": "release-binaries",
                                                              "status": "in_progress",
                                                              "conclusion": ""}])
        self.assertEqual(self.check(), {"sha": NEW, "dispatch": "true"})

    def test_a_run_of_the_head_blocks_another_unless_cancelled(self):
        for run, dispatch in ((self.run_of(NEW, "queued", ""), "false"),
                              (self.run_of(NEW, "in_progress", ""), "false"),
                              (self.run_of(NEW, conclusion="failure"), "false"),
                              (self.run_of(NEW, conclusion="success"), "false"),
                              (self.run_of(NEW, conclusion="cancelled"), "true")):
            with self.subTest(run=run):
                self.save(head=NEW, tag=OLD, runs=[run])
                self.assertEqual(self.check()["dispatch"], dispatch)

    def test_force_builds_anyway(self):
        self.save(head=NEW, tag=NEW, runs=[self.run_of(NEW, conclusion="failure")])
        self.assertEqual(self.check(force=True), {"sha": NEW, "dispatch": "true"})

    def test_first_publish_tags_the_commit_then_creates_a_prerelease(self):
        self.save(head=NEW)
        result = self.publish(NEW, f"Nightly build of `nx2` at {NEW}.",
                              "lichii-linux-x86_64.AppImage", "lichii-windows-x86_64.zip")
        self.assertEqual(result.returncode, 0, result.stderr)
        state = self.load()
        self.assertEqual(state["tag"], NEW)
        release = state["release"]
        self.assertEqual(release["assets"],
                         ["lichii-linux-x86_64.AppImage", "lichii-windows-x86_64.zip"])
        self.assertTrue(release["prerelease"])
        self.assertFalse(release["latest"])
        self.assertIn(NEW, release["notes"])

    def test_update_replaces_files_before_the_tag_and_notes(self):
        self.save(head=NEW, tag=OLD,
                  release={"assets": ["lichii-linux-x86_64.AppImage", "lichii-dropped.zip"],
                           "title": "old", "notes": OLD, "prerelease": True, "latest": False})
        result = self.publish(NEW, f"Nightly build of `nx2` at {NEW}.",
                              "lichii-linux-x86_64.AppImage", "lichii-windows-x86_64.zip")
        self.assertEqual(result.returncode, 0, result.stderr)
        state = self.load()
        self.assertEqual(state["tag"], NEW)
        self.assertEqual(state["release"]["assets"],
                         ["lichii-linux-x86_64.AppImage", "lichii-windows-x86_64.zip"])
        self.assertIn(NEW, state["release"]["notes"])
        self.assertFalse(state["release"]["latest"])
        steps = [" ".join(call[:2]) for call in state["log"]]
        upload = steps.index("release upload")
        delete = steps.index("release delete-asset")
        move = next(i for i, call in enumerate(state["log"]) if "PATCH" in call)
        edit = steps.index("release edit")
        self.assertLess(upload, delete)
        self.assertLess(delete, move)
        self.assertLess(move, edit)

    def test_refuses_notes_without_the_commit_and_short_shas(self):
        self.save(head=NEW, tag=OLD)
        self.assertNotEqual(self.publish(NEW, "Nightly build", "a.zip").returncode, 0)
        self.assertNotEqual(self.publish(NEW[:7], f"at {NEW[:7]}", "a.zip").returncode, 0)
        self.assertEqual(self.load()["tag"], OLD)
        self.assertNotIn("release", self.load())


if __name__ == "__main__":
    sys.exit(unittest.main())
