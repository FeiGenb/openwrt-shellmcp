#!/usr/bin/env python3
"""Tests for mcpd/files/mcp-sync (fetch, validate and apply rule/hint libraries).

[Intent / 意图] Syncing is unattended, so every failure path must leave the
previously installed copy untouched and no staging directory behind. These
properties are what makes it safe for a cron-like daemon to run on a router.
本文件测试无人值守的库同步脚本。每条失败路径都必须保留原副本且不留暂存目录,
这是它能在路由器上被守护进程反复调用的前提。
"""

import hashlib
import os
import shutil
import subprocess
import sys
import tarfile
import tempfile
import threading
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
SCRIPT = ROOT / "mcpd" / "files" / "mcp-sync"

# Stand-in for mcpd's dry-run modes: accepts any tree without a "bogus" token.
FAKE_MCPD = """#!/bin/sh
# fake mcpd for mcp_sync_test.py
case "$1" in
--check-acl|--check-hints) ;;
*) echo "usage: mcpd $1 DIR" >&2; exit 2 ;;
esac
[ -d "$2" ] || { echo "no such dir: $2" >&2; exit 2; }
if grep -Rqs bogus "$2"; then
	echo "fake mcpd: refused ($2)" >&2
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


def make_tar(path: Path, top: str, files: dict):
    """Create a .tar.gz with one top-level directory, like a forge archive."""
    with tarfile.open(path, "w:gz") as tf:
        for name, data in files.items():
            src = path.parent / (".src_" + name.replace("/", "_"))
            src.write_text(data)
            tf.add(src, arcname=f"{top}/{name}")
            src.unlink()
    return path


def sha256_of(path: Path) -> str:
    return hashlib.sha256(path.read_bytes()).hexdigest()


class ArchiveHandler(BaseHTTPRequestHandler):
    requests = []
    archive = None
    required_auth = None
    auth_headers = []

    def do_GET(self):
        type(self).requests.append(self.path)
        auth = self.headers.get("Authorization")
        type(self).auth_headers.append(auth)
        if type(self).required_auth is not None and auth != type(self).required_auth:
            self.send_response(401)
            self.send_header("Content-Length", "0")
            self.end_headers()
            return
        data = Path(type(self).archive).read_bytes()
        self.send_response(200)
        self.send_header("Content-Type", "application/gzip")
        self.send_header("Content-Length", str(len(data)))
        self.end_headers()
        self.wfile.write(data)

    def log_message(self, *args):
        pass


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
        acl_root = td / "mcp" / "acl"
        hints_root = td / "mcp" / "hints"
        conf_dir = td / "sync.d"
        conf_dir.mkdir(parents=True)

        fake = td / "fake-mcpd"
        fake.write_text(FAKE_MCPD)
        fake.chmod(0o755)

        env = dict(os.environ)
        env["MCP_ACL_ROOT"] = str(acl_root)
        env["MCP_HINTS_ROOT"] = str(hints_root)
        env["MCP_SYNC_CONF_DIR"] = str(conf_dir)
        env["MCP_SYNC_CONF"] = str(td / "sync.conf")
        env["MCPD_BIN"] = str(fake)

        # --- ACL archive, with single top-level dir + README to strip ------
        acl_tar = make_tar(td / "acl-v1.tar.gz", "rules-main", {
            "rules.acl": "read acme.thing get\n",
            "nested/extra.acl": "read acme.other get\n",
            "README.md": "should be removed\n",
        })
        acl_conf = conf_dir / "demo.conf"
        acl_conf.write_text(
            "KIND=acl\n"
            "NAME=demo\n"
            f"URL=file://{acl_tar}\n"
            f"SHA256={sha256_of(acl_tar)}\n"
            "TOKEN=secret-token-value\n"
        )

        rc, out, err = run(env)
        check(rc == 0, "sync acl archive exits 0", err)
        check((acl_root / "auto" / "demo" / "rules.acl").is_file(),
              "rules.acl installed at acl/auto/demo")
        check((acl_root / "auto" / "demo" / "nested" / "extra.acl").is_file(),
              "nested rule file installed")
        check(not (acl_root / "auto" / "demo" / "README.md").exists(),
              "README.md stripped from installed library")
        check(not list(acl_root.glob(".sync.*")),
              "no staging directory left under acl root")

        # --- list never prints the token -----------------------------------
        rc, out, err = run(env, "--list")
        check(rc == 0 and "kind=acl" in out and "name=demo" in out,
              "list shows configured source", out)
        check("token=set" in out, "list reports token presence", out)
        check("secret-token-value" not in out + err,
              "list never prints the token", out + err)

        # --- preview fetches + validates without installing ---------------
        preview_conf = conf_dir / "preview.conf"
        preview_conf.write_text(
            "KIND=acl\nNAME=previewdemo\n"
            f"URL=file://{acl_tar}\n"
        )
        preview_dest = td / "preview-out"
        rc, out, err = run(env, "--preview", str(preview_conf), str(preview_dest))
        check(rc == 0, "--preview exits 0", err)
        check((preview_dest / "rules.acl").read_text() == "read acme.thing get\n",
              "--preview copies rule files")
        check(not (preview_dest / "README.md").exists(),
              "--preview strips README.md")
        check(not (acl_root / "auto" / "previewdemo").exists(),
              "--preview does not install the library")
        check(not list(acl_root.glob(".sync.*")),
              "--preview leaves no staging directory")
        rc, out, err = run(env, "--preview", str(preview_conf), str(preview_dest))
        check(rc != 0 and "already exists" in err,
              "--preview refuses to overwrite destination", err)
        preview_conf.unlink()
        shutil.rmtree(preview_dest)

        # --- ENABLED=0 is skipped by --all but explicit runs still work ----
        disabled_conf = conf_dir / "disabled.conf"
        disabled_conf.write_text(
            "KIND=acl\nNAME=skiplib\nENABLED=0\n"
            f"URL=file://{acl_tar}\n"
        )
        rc, out, err = run(env, "--all")
        check(rc == 0, "--all exits 0 with a disabled source", err)
        check("skipped (ENABLED=0)" in out + err,
              "--all reports the skipped disabled source", out + err)
        check(not (acl_root / "auto" / "skiplib").exists(),
              "--all skips ENABLED=0 source")
        rc, out, err = run(env, str(disabled_conf))
        check(rc == 0 and (acl_root / "auto" / "skiplib" / "rules.acl").is_file(),
              "explicit config still syncs when ENABLED=0", err)
        disabled_conf.unlink()

        # --- upgrade replaces the installed copy ---------------------------
        v2 = td / "acl-v2.tar.gz"
        make_tar(v2, "rules-main", {
            "rules.acl": "read acme.new get\n",
        })
        acl_conf.write_text(
            "KIND=acl\nNAME=demo\n"
            f"URL=file://{v2}\n"
            f"SHA256={sha256_of(v2)}\n"
        )
        rc, out, err = run(env, str(acl_conf))
        check(rc == 0, "upgrade exits 0", err)
        installed = acl_root / "auto" / "demo"
        check((installed / "rules.acl").read_text() == "read acme.new get\n",
              "upgrade replaces rules.acl")
        check(not (installed / "nested").exists(),
              "upgrade removes files that disappeared upstream")

        # --- validation failure keeps the old copy -------------------------
        bad = td / "acl-bad.tar.gz"
        make_tar(bad, "rules-main", {"rules.acl": "bogus line here\n"})
        acl_conf.write_text("KIND=acl\nNAME=demo\n"
                            f"URL=file://{bad}\n")
        rc, out, err = run(env, str(acl_conf))
        check(rc != 0 and "validation failed" in err,
              "malformed archive is refused", err)
        check((installed / "rules.acl").read_text() == "read acme.new get\n",
              "failed validation keeps the previous copy")
        check(not list(acl_root.glob(".sync.*")),
              "failed validation leaves no staging directory")

        # --- sha256 mismatch keeps the old copy ----------------------------
        acl_conf.write_text("KIND=acl\nNAME=demo\n"
                            f"URL=file://{v2}\nSHA256={'0' * 64}\n")
        rc, out, err = run(env, str(acl_conf))
        check(rc != 0 and "sha256 mismatch" in err, "sha mismatch is refused", err)
        check((installed / "rules.acl").read_text() == "read acme.new get\n",
              "sha mismatch keeps the previous copy")

        # --- config errors --------------------------------------------------
        for label, conf_text, needle in [
            ("unknown key", "KIND=acl\nBOGUS=x\n", "unknown key"),
            ("missing KIND", "NAME=demo\nURL=file:///x\n", "missing KIND"),
            ("bad KIND", "KIND=wat\nURL=file:///x\n", "KIND must be"),
            ("bad name", "KIND=acl\nNAME=../evil\nURL=file:///x\n",
             "invalid library name"),
            ("missing URL", "KIND=acl\nNAME=demo\n", "missing URL"),
            ("missing token file",
             "KIND=acl\nNAME=demo\nURL=file:///x\nTOKEN_FILE=/no/such/file\n",
             "token file not readable"),
        ]:
            conf_dir_bad = conf_dir / "bad.conf"
            conf_dir_bad.write_text(conf_text)
            rc, out, err = run(env, str(conf_dir_bad))
            check(rc != 0 and needle in err, f"config error: {label}", err)
            conf_dir_bad.unlink()

        # --- hints library ---------------------------------------------------
        hints_tar = td / "hints-v1.tar.gz"
        make_tar(hints_tar, "hints-main", {
            "network.json": '{"objects":[{"object":"network"}]}\n',
            "README.md": "removed\n",
        })
        hints_conf = conf_dir / "hintsdemo.conf"
        hints_conf.write_text(
            "KIND=hints\nNAME=hintsdemo\n"
            f"URL=file://{hints_tar}\n"
        )
        acl_conf.write_text(
            "KIND=acl\nNAME=demo\n"
            f"URL=file://{v2}\n"
            f"SHA256={sha256_of(v2)}\n"
        )
        rc, out, err = run(env, "--all")
        check(rc == 0, "--all runs every config", err)
        check((hints_root / "auto" / "hintsdemo" / "network.json").is_file(),
              "hint json installed at hints/auto/hintsdemo")
        check(not (hints_root / "auto" / "hintsdemo" / "README.md").exists(),
              "README stripped from hint library")
        check(not list(hints_root.glob(".sync.*")),
              "no staging directory left under hints root")

        # --- a broken source does not stop the others ----------------------
        broken = conf_dir / "broken.conf"
        broken.write_text("KIND=acl\nNAME=broken\nURL=file:///no/such/archive.tar.gz\n")
        rc, out, err = run(env, "--all")
        check(rc != 0, "--all reports failure when one source fails", err)
        check((installed / "rules.acl").is_file(),
              "other sources still applied after one failure")

        # --- installed-package filtering via requires.conf -----------------
        pkg_tar = td / "pkg-rules.tar.gz"
        make_tar(pkg_tar, "pkg-main", {
            "requires.conf": (
                "# package requirements map\n"
                "core/gated.json   pkg-foo\n"
                "core/both.acl      pkg-foo pkg-bar\n"
                "core/provided.acl  virt-pkg\n"
            ),
            "core/generic.json": '{"objects":[]}\n',
            "core/gated.json": '{"objects":[]}\n',
            "core/both.acl": "read acme.both get\n",
            "core/provided.acl": "read acme.provided get\n",
            "README.md": "strip me\n",
        })
        pkg_conf = conf_dir / "pkgdemo.conf"
        pkg_conf.write_text(
            "KIND=acl\nNAME=pkgdemo\n"
            f"URL=file://{pkg_tar}\n"
        )
        plain_pkgs = td / "pkgs-plain.txt"
        plain_pkgs.write_text("# plain package list\npkg-foo\n")
        env_pkg = dict(env)
        env_pkg["MCP_INSTALLED_PACKAGES_FILE"] = str(plain_pkgs)
        rc, out, err = run(env_pkg, str(pkg_conf))
        pkg_dir = acl_root / "auto" / "pkgdemo"
        check(rc == 0, "package-filtered sync exits 0", err)
        check((pkg_dir / "core" / "generic.json").is_file(),
              "unlisted generic file is always kept", err)
        check((pkg_dir / "core" / "gated.json").is_file(),
              "file whose package is installed is kept", err)
        check(not (pkg_dir / "core" / "both.acl").exists(),
              "file missing one of several packages is skipped")
        check(not (pkg_dir / "core" / "provided.acl").exists(),
              "file missing a package is skipped")
        check(not (pkg_dir / "requires.conf").exists(),
              "requires.conf is not installed")
        check("skip core/both.acl (missing installed package: pkg-bar)" in out + err,
              "skip log names the missing package", out + err)

        # apk installed DB: P: plus p: provides line
        apk_db = td / "installed.apk"
        apk_db.write_text(
            "C:Q1abc=\n"
            "P:pkg-foo\n"
            "V:1\n"
            "p:pkg-bar virt-pkg\n"
        )
        env_apk = dict(env)
        env_apk["MCP_INSTALLED_PACKAGES_FILE"] = str(apk_db)
        rc, out, err = run(env_apk, str(pkg_conf))
        check(rc == 0, "apk database package sync exits 0", err)
        check(all((pkg_dir / "core" / n).is_file()
                  for n in ("gated.json", "both.acl", "provided.acl")),
              "apk P:/p: names (including provides) satisfy requirements", out + err)

        # opkg status DB: Package: plus Provides:
        opkg_db = td / "status.opkg"
        opkg_db.write_text(
            "Package: pkg-foo\n"
            "Version: 1\n"
            "Provides: virt-pkg, pkg-bar\n\n"
        )
        env_opkg = dict(env)
        env_opkg["MCP_INSTALLED_PACKAGES_FILE"] = str(opkg_db)
        rc, out, err = run(env_opkg, str(pkg_conf))
        check(rc == 0, "opkg database package sync exits 0", err)
        check(all((pkg_dir / "core" / n).is_file()
                  for n in ("gated.json", "both.acl", "provided.acl")),
              "opkg Package:/Provides: names satisfy requirements", out + err)

        # Preview applies the same filter and hides requires.conf.
        preview_pkg_conf = conf_dir / "pkgpreview.conf"
        preview_pkg_conf.write_text(
            "KIND=acl\nNAME=pkgpreview\n"
            f"URL=file://{pkg_tar}\n"
        )
        preview_pkg_dest = td / "pkg-preview-out"
        rc, out, err = run(env_pkg, "--preview", str(preview_pkg_conf),
                           str(preview_pkg_dest))
        check(rc == 0, "package-filtered preview exits 0", err)
        check((preview_pkg_dest / "core" / "generic.json").is_file() and
              (preview_pkg_dest / "core" / "gated.json").is_file() and
              not (preview_pkg_dest / "core" / "both.acl").exists() and
              not (preview_pkg_dest / "requires.conf").exists(),
              "preview lists only package-filtered files", out + err)
        preview_pkg_conf.unlink()
        shutil.rmtree(preview_pkg_dest)

        # When no file remains after filtering, the stale installed copy is
        # removed instead of leaving old rules behind.
        allgated_tar = td / "allgated.tar.gz"
        make_tar(allgated_tar, "allgated-main", {
            "requires.conf": "core/only.acl pkg-foo\n",
            "core/only.acl": "read acme.only get\n",
        })
        allgated_conf = conf_dir / "allgated.conf"
        allgated_conf.write_text(
            "KIND=acl\nNAME=allgated\n"
            f"URL=file://{allgated_tar}\n"
        )
        rc, out, err = run(env_pkg, str(allgated_conf))
        allgated_dir = acl_root / "auto" / "allgated"
        check(rc == 0 and (allgated_dir / "core" / "only.acl").is_file(),
              "all-gated library installs while its package is present", err)
        none_pkgs = td / "pkgs-none.txt"
        none_pkgs.write_text("some-other-package\n")
        env_none = dict(env)
        env_none["MCP_INSTALLED_PACKAGES_FILE"] = str(none_pkgs)
        rc, out, err = run(env_none, str(allgated_conf))
        check(rc == 0, "zero-match sync exits 0", err)
        check(not allgated_dir.exists(),
              "zero-match sync removes the previously installed library", out + err)
        check("removed" in out + err, "zero-match sync logs the removal", out + err)

        # A missing explicit package database is an error, not a blind sync.
        env_missing_db = dict(env)
        env_missing_db["MCP_INSTALLED_PACKAGES_FILE"] = str(td / "no-such-pkg-file")
        rc, out, err = run(env_missing_db, str(allgated_conf))
        check(rc != 0 and "installed package file not readable" in err,
              "unreadable installed package file is refused", err)
        check(not allgated_dir.exists(), "refused package database installs nothing")
        allgated_conf.unlink()

        # Malformed requires.conf aborts the sync.
        bad_req_tar = td / "bad-req.tar.gz"
        make_tar(bad_req_tar, "bad-main", {
            "requires.conf": "core/x.json\n",
            "core/x.json": '{"objects":[]}\n',
        })
        bad_req_conf = conf_dir / "badreq.conf"
        bad_req_conf.write_text(
            "KIND=acl\nNAME=badreq\n"
            f"URL=file://{bad_req_tar}\n"
        )
        rc, out, err = run(env_pkg, str(bad_req_conf))
        check(rc != 0 and "invalid requires.conf" in err,
              "malformed requires.conf is refused", err)
        check(not (acl_root / "auto" / "badreq").exists(),
              "malformed requires.conf installs nothing")
        bad_req_conf.unlink()

        # Hints library follows the same package filter.
        hints_pkg_tar = td / "hints-pkg.tar.gz"
        make_tar(hints_pkg_tar, "hints-pkg-main", {
            "requires.conf": "core/extra.json pkg-extra\n",
            "core/generic.json": '{"objects":[]}\n',
            "core/extra.json": '{"objects":[]}\n',
        })
        hints_pkg_conf = conf_dir / "hintspkg.conf"
        hints_pkg_conf.write_text(
            "KIND=hints\nNAME=hintspkg\n"
            f"URL=file://{hints_pkg_tar}\n"
        )
        rc, out, err = run(env_pkg, str(hints_pkg_conf))
        hints_pkg_dir = hints_root / "auto" / "hintspkg"
        check(rc == 0 and (hints_pkg_dir / "core" / "generic.json").is_file() and
              not (hints_pkg_dir / "core" / "extra.json").exists() and
              not (hints_pkg_dir / "requires.conf").exists(),
              "hints library applies installed-package filtering", out + err)
        hints_pkg_conf.unlink()
        pkg_conf.unlink()

        # --- repository page URLs are resolved per hosting platform --------
        def resolve(url):
            p = subprocess.run(
                ["sh", str(SCRIPT), "--resolve-url", url],
                env=env, capture_output=True, text=True, timeout=15,
            )
            fields = dict(line.split("=", 1) for line in p.stdout.strip().splitlines()
                          if "=" in line)
            return p.returncode, fields, p.stderr

        rc, r, err = resolve("http://127.0.0.1:1234/owner/repo")
        check(rc == 0 and
              r.get("url") == "http://127.0.0.1:1234/api/v1/repos/owner/repo/archive/main.tar.gz" and
              r.get("auth") == "Authorization",
              "Forgejo/Gitea page URL resolves to API archive URL", f"{r} {err}")
        rc, r, err = resolve("https://github.com/owner/repo.git/")
        check(rc == 0 and
              r.get("url") == "https://api.github.com/repos/owner/repo/tarball/HEAD" and
              r.get("auth") == "Authorization",
              "GitHub page URL resolves to API tarball URL", f"{r} {err}")
        rc, r, err = resolve("https://github.example.com/owner/repo")
        check(rc == 0 and
              r.get("url") == "https://github.example.com/api/v3/repos/owner/repo/tarball/HEAD" and
              r.get("auth") == "Authorization",
              "GitHub Enterprise URL resolves to /api/v3 tarball", f"{r} {err}")
        rc, r, err = resolve("https://gitlab.com/group/sub/project")
        check(rc == 0 and
              r.get("url") == "https://gitlab.com/api/v4/projects/group%2Fsub%2Fproject/repository/archive.tar.gz" and
              r.get("auth") == "PRIVATE-TOKEN",
              "GitLab page URL resolves to URL-encoded project archive", f"{r} {err}")
        rc, r, err = resolve("https://gitlab.example.com/group/project")
        check(rc == 0 and
              r.get("url") == "https://gitlab.example.com/api/v4/projects/group%2Fproject/repository/archive.tar.gz" and
              r.get("auth") == "PRIVATE-TOKEN",
              "self-hosted GitLab URL resolves to /api/v4 archive", f"{r} {err}")
        rc, r, err = resolve("https://gitee.com/owner/repo")
        check(rc == 0 and
              r.get("url") == "https://gitee.com/owner/repo/repository/archive/HEAD.tar.gz" and
              r.get("auth") == "Authorization",
              "Gitee page URL resolves to repository archive URL", f"{r} {err}")
        rc, r, err = resolve("https://example.org/owner/repo/archive/main.tar.gz")
        check(rc == 0 and
              r.get("url") == "https://example.org/owner/repo/archive/main.tar.gz",
              "direct archive URL is left unchanged", f"{r} {err}")
        rc, r, err = resolve("file:///tmp/rules.tar.gz")
        check(rc == 0 and r.get("url") == "file:///tmp/rules.tar.gz",
              "file:// URL is left unchanged", f"{r} {err}")

        # --- repository page URL is rewritten to the API archive URL -------
        broken.unlink()
        ArchiveHandler.archive = v2
        ArchiveHandler.requests = []
        server = ThreadingHTTPServer(("127.0.0.1", 0), ArchiveHandler)
        thread = threading.Thread(target=server.serve_forever, daemon=True)
        thread.start()
        try:
            port = server.server_address[1]
            repo_conf = conf_dir / "repo.conf"
            repo_conf.write_text(
                "KIND=acl\nNAME=repolib\n"
                f"URL=http://127.0.0.1:{port}/owner/repo\n"
            )
            rc, out, err = run(env, str(repo_conf))
            check(rc == 0, "repository page URL sync exits 0", err)
            check("/api/v1/repos/owner/repo/archive/main.tar.gz" in ArchiveHandler.requests,
                  "repository page URL rewritten to API archive URL",
                  str(ArchiveHandler.requests))
            check((acl_root / "auto" / "repolib" / "rules.acl").is_file(),
                  "rewritten URL installs the library")
            repo_conf.unlink()

            # --- private repository: token goes in Authorization header ----
            ArchiveHandler.required_auth = "token private-secret-token"
            ArchiveHandler.auth_headers = []
            token_file = td / "private.token"
            token_file.write_text("private-secret-token\n")
            token_file.chmod(0o600)
            private_conf = conf_dir / "private.conf"
            private_url = f"http://127.0.0.1:{port}/api/v1/repos/owner/private/archive/main.tar.gz"
            private_conf.write_text(
                "KIND=acl\nNAME=privatelib\n"
                f"URL={private_url}\n"
                f"TOKEN_FILE={token_file}\n"
            )
            rc, out, err = run(env, str(private_conf))
            check(rc == 0, "private repository with TOKEN_FILE sync exits 0", err)
            check(ArchiveHandler.auth_headers and
                  ArchiveHandler.auth_headers[-1] == "token private-secret-token",
                  "private repository sends token in the Authorization header",
                  str(ArchiveHandler.auth_headers))
            check("private-secret-token" not in out + err,
                  "sync output never prints the token", out + err)
            check((acl_root / "auto" / "privatelib" / "rules.acl").is_file(),
                  "private repository installs the library")

            loose_token = td / "loose.token"
            loose_token.write_text("private-secret-token\n")
            loose_token.chmod(0o644)
            private_conf.write_text(
                "KIND=acl\nNAME=loosetokenlib\n"
                f"URL={private_url}\n"
                f"TOKEN_FILE={loose_token}\n"
            )
            rc, out, err = run(env, str(private_conf))
            check(rc != 0 and "must be mode 0600" in err,
                  "group/world-readable token file is rejected", err)
            check(not (acl_root / "auto" / "loosetokenlib").exists(),
                  "rejected token file does not install a library")
            loose_token.unlink()

            private_conf.write_text(
                "KIND=acl\nNAME=noprivatelib\n"
                f"URL={private_url}\n"
            )
            rc, out, err = run(env, str(private_conf))
            check(rc != 0, "private repository without a token is refused", err)
            check(not (acl_root / "auto" / "noprivatelib").exists(),
                  "401 response does not install a partial library")
            private_conf.unlink()
        finally:
            ArchiveHandler.required_auth = None
            server.shutdown()
            server.server_close()

    if failures:
        print(f"{len(failures)} check(s) FAILED")
        return 1
    print("all mcp_sync checks passed")
    return 0


if __name__ == "__main__":
    sys.exit(main())
