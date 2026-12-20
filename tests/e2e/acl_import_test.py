#!/usr/bin/env python3
"""Tests for mcpd/files/mcp-acl-import (the operator-side rule-library CLI).

[Intent / 意图] The script must never leave a half-copied library inside the
watched acl/auto tree, must refuse names that could escape it, and must not
install anything when mcpd rejects the rules. These are the properties a
human operator cannot check by hand on a router, so they are pinned here.

本文件测试运维侧规则库安装脚本。关键性质:绝不把拷了一半的规则库留在被监听的
acl/auto 树里;拒绝任何可能越出 auto 目录的库名;mcpd 校验不通过时什么都不装。
"""

import os
import subprocess
import sys
import tempfile
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
SCRIPT = ROOT / "mcpd" / "files" / "mcp-acl-import"

# Stand-in for `mcpd --check-acl <dir>`: accepts a directory whose .acl/.json
# files contain no "bogus" token, rejects otherwise. The real parser is tested
# by the C unit tests; here we only need a controllable accept/reject oracle.
FAKE_MCPD = """#!/bin/sh
# fake mcpd for acl_import_test.py
if [ "$1" != "--check-acl" ] || [ ! -d "$2" ]; then
	echo "usage: mcpd --check-acl DIR" >&2
	exit 2
fi
if grep -Rqs bogus "$2"; then
	echo "fake mcpd: malformed rule found" >&2
	exit 1
fi
echo "fake mcpd: ok ($2)"
exit 0
"""


def run(env, *args):
    p = subprocess.run(
        ["sh", str(SCRIPT), *args],
        env=env, capture_output=True, text=True, timeout=30,
    )
    return p.returncode, p.stdout, p.stderr


def main() -> int:
    failures = []

    def check(cond, label, extra=""):
        if cond:
            print(f"  ok   {label}")
        else:
            print(f"  FAIL {label} {extra}")
            failures.append(label)

    with tempfile.TemporaryDirectory() as td:
        td = Path(td)
        root = td / "mcp" / "acl"
        (root / "auto").mkdir(parents=True)

        fake = td / "fake-mcpd"
        fake.write_text(FAKE_MCPD)
        fake.chmod(0o755)

        env = dict(os.environ)
        env["MCP_ACL_ROOT"] = str(root)
        env["MCPD_BIN"] = str(fake)

        src = td / "libsrc"
        src.mkdir()
        (src / "rules.acl").write_text("read ubus list\n")
        (src / "notes.txt").write_text("ignored\n")

        # --- add a directory --------------------------------------------
        rc, out, err = run(env, "add", str(src), "mylib")
        check(rc == 0, "add directory exits 0", f"rc={rc} {err}")
        check((root / "auto" / "mylib" / "rules.acl").is_file(),
              "add directory installs the rule file")
        check(not list(root.glob(".import.*")),
              "no staging directory left behind after add")

        # --- list --------------------------------------------------------
        rc, out, err = run(env, "list")
        check(rc == 0 and "mylib" in out and "1 rule file" in out,
              "list shows the installed library", out)

        # --- duplicate add refuses ---------------------------------------
        rc, out, err = run(env, "add", str(src), "mylib")
        check(rc != 0 and "already exists" in err,
              "adding an existing library is refused", err)

        # --- name validation ---------------------------------------------
        for bad in ["../evil", "a/b", "", ".", "..", "we ird"]:
            rc, out, err = run(env, "add", str(src), bad)
            check(rc != 0 and "invalid library name" in err,
                  f"name {bad!r} rejected", f"rc={rc} {err}")

        # --- check only, no install --------------------------------------
        rc, out, err = run(env, "check", str(src))
        check(rc == 0, "check accepts a valid library", err)
        check(not list(root.glob(".import.*")),
              "check leaves no staging directory")

        # --- invalid rules: check fails, add installs nothing ------------
        badsrc = td / "badsrc"
        badsrc.mkdir()
        (badsrc / "bad.acl").write_text("bogus foo bar\n")
        rc, out, err = run(env, "check", str(badsrc))
        check(rc == 1, "check fails on malformed rules", f"rc={rc}")

        rc, out, err = run(env, "add", str(badsrc), "badlib")
        check(rc != 0, "add of malformed rules fails", f"rc={rc}")
        check(not (root / "auto" / "badlib").exists(),
              "failed add installs nothing")
        check(not list(root.glob(".import.*")),
              "failed add leaves no staging directory")

        # --- single file, default name strips extension -------------------
        one = td / "solo.acl"
        one.write_text("read acme.* get\n")
        rc, out, err = run(env, "add", str(one))
        check(rc == 0, "add single .acl file works", err)
        check((root / "auto" / "solo" / "solo.acl").is_file(),
              "single file installed under stripped name")

        # --- directory with no rule files --------------------------------
        empty = td / "emptylib"
        empty.mkdir()
        (empty / "readme.txt").write_text("nothing\n")
        rc, out, err = run(env, "add", str(empty), "emptylib")
        check(rc != 0 and "no .acl or .json" in err,
              "directory without rule files is refused", err)

        # --- remove -------------------------------------------------------
        rc, out, err = run(env, "remove", "mylib")
        check(rc == 0 and not (root / "auto" / "mylib").exists(),
              "remove deletes the library", err)
        rc, out, err = run(env, "list")
        check("solo" in out and "mylib" not in out,
              "list reflects removal", out)

        # --- libraries.conf manifest --------------------------------------
        beta_src = td / "betasrc"
        beta_src.mkdir()
        (beta_src / "beta.acl").write_text("read ubus list\n")
        rc, out, err = run(env, "add", str(beta_src), "beta")
        check(rc == 0, "add beta library", err)
        conf = root / "auto" / "libraries.conf"

        rc, out, err = run(env, "unreference", "solo")
        check(rc != 0 and "no " in err and "libraries.conf" in err,
              "unreference without a manifest is refused", err)

        rc, out, err = run(env, "reference", "solo", "primary")
        check(rc == 0, "reference solo primary succeeds", err)
        check(conf.is_file(), "reference creates libraries.conf")
        text = conf.read_text() if conf.is_file() else ""
        check("primary solo" in text and "fallback beta" in text,
              "manifest has solo primary and beta fallback", text)
        check(text.splitlines()[-1] == "primary solo",
              "primary line appended last", text)

        rc, out, err = run(env, "list")
        check(rc == 0 and "loading order" in out and "primary" in out,
              "list shows manifest loading order", out)
        check("unlisted" in out and "(none)" in out,
              "list reports no unlisted libraries yet", out)

        rc, out, err = run(env, "unreference", "beta")
        check(rc == 0, "unreference beta succeeds", err)
        text = conf.read_text()
        check("beta" not in text, "beta removed from manifest", text)
        check((root / "auto" / "beta" / "beta.acl").is_file(),
              "unreferenced library stays installed")
        rc, out, err = run(env, "list")
        check("unlisted" in out and "beta" in out,
              "list shows unreferenced beta as unlisted", out)

        gamma_src = td / "gammasrc"
        gamma_src.mkdir()
        (gamma_src / "gamma.acl").write_text("read ubus list\n")
        rc, out, err = run(env, "add", str(gamma_src), "gamma")
        check(rc == 0 and "fallback gamma" in conf.read_text(),
              "add appends fallback to an existing manifest",
              conf.read_text())

        rc, out, err = run(env, "reference", "gamma", "weird")
        check(rc != 0 and "mode must be primary or fallback" in err,
              "reference rejects a bad mode", err)
        rc, out, err = run(env, "reference", "nosuch", "primary")
        check(rc != 0 and "no such library" in err,
              "reference rejects a missing library", err)
        rc, out, err = run(env, "remove", "solo")
        check(rc == 0 and "solo" not in conf.read_text(),
              "remove drops the library from the manifest", err)

        # --- usage --------------------------------------------------------
        rc, out, err = run(env, "nonsense")
        check(rc == 2 and "usage:" in (out + err), "unknown command prints usage")

    if failures:
        print(f"{len(failures)} check(s) FAILED")
        return 1
    print("all acl_import checks passed")
    return 0


if __name__ == "__main__":
    sys.exit(main())
