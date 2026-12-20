#!/usr/bin/env python3
"""device_luci_test.py - verify the luci-app-mcpd backend on a REAL OpenWrt device

[意图] 在真实 LuCI 主机上验证 rpcd ucode 后端与 ACL:
       1) /usr/share/rpcd/ucode/luci.mcpd 注册出 ubus 对象 `luci.mcpd`;
       2) get_status / list_rules / 规则库增删改经 rpcd 归档正确(含非法内容拒绝);
       3) 造一个只含部分 ubus 权限的会话,经 HTTPS /ubus 调:
          已授权方法放行,未授权方法被 rpcd 以 -32002 Access denied 拒绝;
       4) 带 access-group 授权的会话能打开 LuCI 页面(200),静态 JS 可取。

[用法]
   MCPD_SSH_HOST=openwrt python3 tests/e2e/device_luci_test.py

[前提]
   - 设备上已安装 luci-app-mcpd(mcpd 后端与 luci-base/rpcd)
   - root 的 SSH 免密已配好(脚本通过 ssh 远程执行 ubus/curl)
   - 设备上有可用的 Web 入口(nginx+uwsgi 或 uhttpd),脚本自动尝试 https/http
"""
import json
import os
import shlex
import subprocess
import sys

SSH_HOST = os.environ.get("MCPD_SSH_HOST", "openwrt")
SSH_OPTS = [o for o in os.environ.get("MCPD_SSH_OPTS", "").split(" ") if o]
SSH_CONFIG = os.environ.get("MCPD_SSH_CONFIG", os.path.expanduser("~/.ssh/config"))
SSH_BASE = ["ssh", "-F", SSH_CONFIG, *SSH_OPTS,
            "-o", "BatchMode=yes", "-o", "ConnectTimeout=5", SSH_HOST]
AUTO_ROOT = "/usr/share/mcp/acl/auto"

checks = 0
failures = 0


def check(cond, label, detail=""):
    global checks, failures
    checks += 1
    if cond:
        print(f"  ok   {label}")
    else:
        failures += 1
        print(f"  FAIL {label}" + (f"  -- {detail}" if detail else ""))


def ssh_run(cmd, timeout=20):
    return subprocess.run(SSH_BASE + [cmd], capture_output=True, text=True,
                          timeout=timeout)


def ubus_call(obj_method, payload=None):
    """Return (rc, parsed_json_or_None, raw_stdout, stderr)."""
    args = f"ubus call {obj_method}"
    if payload is not None:
        args += " " + shlex.quote(json.dumps(payload))
    r = ssh_run(args)
    try:
        data = json.loads(r.stdout) if r.stdout.strip() else None
    except json.JSONDecodeError:
        data = None
    return r.returncode, data, r.stdout, r.stderr


def main():
    lib_name = f"luci-e2e-{os.getpid()}"

    # --- 1. ucode 插件注册出 ubus 对象 ---
    r = ssh_run("ubus list luci.mcpd")
    check(r.returncode == 0 and "luci.mcpd" in r.stdout,
          "ubus object luci.mcpd registered",
          f"rc={r.returncode} out={r.stdout!r} err={r.stderr!r}")

    # --- 2. get_status ---
    rc, status, out, err = ubus_call("luci.mcpd get_status")
    check(rc == 0 and isinstance(status, dict) and status.get("ok") is True,
          "get_status returns ok", f"rc={rc} out={out[:200]!r} err={err!r}")
    core = (status or {}).get("core", {}) if isinstance(status, dict) else {}
    check(isinstance(core, dict) and core.get("files", 0) >= 1
          and core.get("malformed", 1) == 0,
          "get_status reports core ACL files without malformed lines",
          repr(core))

    # --- 3. 规则库往返 + 非法内容拒绝 ---
    rc, res, out, err = ubus_call("luci.mcpd create_library", {"name": lib_name})
    check(rc == 0 and isinstance(res, dict) and res.get("ok") is True,
          "create_library succeeds", f"rc={rc} out={out[:200]!r} err={err!r}")

    rc, res, out, err = ubus_call("luci.mcpd save_rule_file", {
        "scope": "library", "library": lib_name, "file": "bad.acl",
        "content": "this is not a rule\n",
    })
    check(isinstance(res, dict) and res.get("error") == "INVALID_RULE",
          "save_rule_file rejects malformed content",
          f"rc={rc} out={out[:300]!r}")

    rc, res, out, err = ubus_call("luci.mcpd save_rule_file", {
        "scope": "library", "library": lib_name, "file": "good.acl",
        "content": "read network.interface.* status\n",
    })
    check(isinstance(res, dict) and res.get("ok") is True
          and res.get("rules") == 1,
          "save_rule_file accepts a valid rule",
          f"rc={rc} out={out[:200]!r}")

    rc, res, out, err = ubus_call("luci.mcpd export_library", {"name": lib_name})
    files = (res or {}).get("files", {}) if isinstance(res, dict) else {}
    check(isinstance(res, dict) and res.get("ok") is True
          and files.get("good.acl") == "read network.interface.* status\n",
          "export_library returns the saved file",
          f"rc={rc} out={out[:300]!r}")

    rc, res, out, err = ubus_call("luci.mcpd delete_library", {"name": lib_name})
    check(isinstance(res, dict) and res.get("ok") is True,
          "delete_library succeeds", f"rc={rc} out={out[:200]!r}")

    r = ssh_run(f"test -d {AUTO_ROOT}/" + shlex.quote(lib_name))
    check(r.returncode != 0, "delete_library removes the directory")

    # --- 3b. libraries.conf loading order -------------------------------
    rc, order, out, err = ubus_call("luci.mcpd get_library_order")
    check(rc == 0 and isinstance(order, dict) and order.get("ok") is True
          and isinstance(order.get("primary"), list)
          and isinstance(order.get("fallback"), list),
          "get_library_order returns ok with both lists",
          f"rc={rc} out={out[:300]!r} err={err!r}")

    orig_manifest = bool((order or {}).get("manifest"))
    orig_primary = list((order or {}).get("primary") or [])
    orig_fallback = list((order or {}).get("fallback") or [])

    order_lib = f"luci-order-{os.getpid()}"
    rc, res, out, err = ubus_call("luci.mcpd create_library", {"name": order_lib})
    check(isinstance(res, dict) and res.get("ok") is True,
          "create order-test library succeeds", f"rc={rc} out={out[:200]!r}")
    rc, res, out, err = ubus_call("luci.mcpd save_rule_file", {
        "scope": "library", "library": order_lib, "file": "r.acl",
        "content": "read acme.order get\n",
    })
    check(isinstance(res, dict) and res.get("ok") is True,
          "save rule in order-test library", f"rc={rc} out={out[:200]!r}")

    wanted_primary = [order_lib] + [n for n in orig_primary if n != order_lib]
    wanted_fallback = [n for n in orig_fallback if n != order_lib]
    rc, res, out, err = ubus_call("luci.mcpd set_library_order", {
        "order": json.dumps({"primary": wanted_primary,
                             "fallback": wanted_fallback}),
    })
    check(isinstance(res, dict) and res.get("ok") is True
          and res.get("manifest") is True,
          "set_library_order writes libraries.conf",
          f"rc={rc} out={out[:300]!r}")

    rc, order2, out, err = ubus_call("luci.mcpd get_library_order")
    check(isinstance(order2, dict) and order2.get("primary") == wanted_primary
          and order2.get("fallback") == wanted_fallback,
          "get_library_order reflects the saved order",
          f"rc={rc} out={out[:300]!r}")

    rc, status2, out, err = ubus_call("luci.mcpd get_status")
    libs = (status2 or {}).get("libraries", []) if isinstance(status2, dict) else []
    modes = {l.get("name"): l.get("mode") for l in libs if isinstance(l, dict)}
    check(modes.get(order_lib) == "primary"
          and (status2 or {}).get("manifest") is True,
          "get_status reports manifest mode per library",
          f"modes={modes!r} manifest={(status2 or {}).get('manifest')!r}")

    rc, res, out, err = ubus_call("luci.mcpd set_library_order", {
        "order": json.dumps({"primary": ["definitely-missing"], "fallback": []}),
    })
    check(isinstance(res, dict) and res.get("error") == "NOT_FOUND",
          "set_library_order rejects an unknown library",
          f"rc={rc} out={out[:200]!r}")

    rc, res, out, err = ubus_call("luci.mcpd set_library_order", {
        "order": json.dumps({"primary": [order_lib], "fallback": [order_lib]}),
    })
    check(isinstance(res, dict) and res.get("error") == "DUP",
          "set_library_order rejects a duplicate entry",
          f"rc={rc} out={out[:200]!r}")

    # restore the original state (remove manifest if there was none)
    if orig_manifest:
        rc, res, out, err = ubus_call("luci.mcpd set_library_order", {
            "order": json.dumps({"primary": orig_primary,
                                 "fallback": orig_fallback}),
        })
    else:
        rc, res, out, err = ubus_call("luci.mcpd set_library_order", {"order": ""})
    rc, order3, out, err = ubus_call("luci.mcpd get_library_order")
    check(isinstance(order3, dict)
          and bool(order3.get("manifest")) == orig_manifest,
          "original manifest state is restored",
          f"rc={rc} out={out[:200]!r}")

    rc, res, out, err = ubus_call("luci.mcpd delete_library", {"name": order_lib})
    check(isinstance(res, dict) and res.get("ok") is True,
          "delete order-test library succeeds", f"rc={rc} out={out[:200]!r}")

    # --- 3c. 仓库同步来源后端(文件归档 + 令牌文件 + 预览 + 立即同步) ---
    rc, sync_list, out, err = ubus_call("luci.mcpd list_sync_sources")
    defaults = (sync_list or {}).get("defaults", {}) if isinstance(sync_list, dict) else {}
    check(rc == 0 and isinstance(sync_list, dict) and sync_list.get("ok") is True
          and isinstance(sync_list.get("sources"), list)
          and defaults.get("acl", "").startswith("https://")
          and defaults.get("hints", "").startswith("https://"),
          "list_sync_sources returns ok, sources and default URLs",
          f"rc={rc} out={out[:300]!r} err={err!r}")

    sync_lib = f"sync-e2e-{os.getpid()}"
    sync_dir = f"/tmp/mcpd-sync-e2e-{os.getpid()}"
    r = ssh_run(
        f"rm -rf {sync_dir} && mkdir -p {sync_dir}/src && "
        f"printf 'read acme.sync get\\n' > {sync_dir}/src/rules.acl && "
        f"printf 'removed\\n' > {sync_dir}/src/README.md && "
        f"tar -czf {sync_dir}/acl.tar.gz -C {sync_dir} src")
    check(r.returncode == 0, "create local test archive on device", r.stderr)
    sync_url = f"file://{sync_dir}/acl.tar.gz"

    rc, res, out, err = ubus_call("luci.mcpd preview_sync_source", {
        "file": "", "kind": "acl", "name": sync_lib,
        "url": sync_url, "sha256": "", "token": "",
    })
    pfiles = (res or {}).get("files", []) if isinstance(res, dict) else []
    check(isinstance(res, dict) and res.get("ok") is True
          and any(f.get("file") == "rules.acl" and
                  f.get("content") == "read acme.sync get\n" for f in pfiles)
          and not any(f.get("file") == "README.md" for f in pfiles),
          "preview_sync_source returns fetched rule content",
          f"rc={rc} out={out[:400]!r}")

    token_value = "sync-token-secret"
    rc, res, out, err = ubus_call("luci.mcpd save_sync_source", {
        "kind": "acl", "name": sync_lib, "url": sync_url,
        "enabled": 1, "sha256": "", "token": token_value,
    })
    sync_file = (res or {}).get("file", "") if isinstance(res, dict) else ""
    check(isinstance(res, dict) and res.get("ok") is True
          and res.get("token_set") is True
          and token_value not in out,
          "save_sync_source stores a source and never echoes the token",
          f"rc={rc} out={out[:300]!r}")

    r = ssh_run(
        f"test -f /etc/mcpd/sync.d/{sync_file} && "
        f"test \"$(ls -l /etc/mcpd/sync.d/acl-{sync_lib}.token | cut -c1-10)\" = '-rw-------' && "
        f"test \"$(ls -ld /etc/mcpd/sync.d | cut -c1-10)\" = 'drwx------' && "
        f"! grep -q {shlex.quote(token_value)} /etc/mcpd/sync.d/{sync_file}")
    check(r.returncode == 0,
          "token file is 0600, sync.d is 0700 and the conf file holds only TOKEN_FILE",
          r.stderr)

    rc, sync_list, out, err = ubus_call("luci.mcpd list_sync_sources")
    found = [s for s in (sync_list or {}).get("sources", [])
             if isinstance(s, dict) and s.get("name") == sync_lib]
    check(len(found) == 1 and found[0].get("enabled") is True
          and found[0].get("token_set") is True
          and token_value not in out,
          "list_sync_sources shows the saved source without the token",
          f"out={out[:400]!r}")

    rc, res, out, err = ubus_call("luci.mcpd save_sync_source", {
        "kind": "acl", "name": sync_lib, "url": sync_url,
        "enabled": 0, "sha256": "", "token": "",
    })
    check(isinstance(res, dict) and res.get("ok") is True
          and res.get("file") == sync_file and res.get("enabled") is False
          and res.get("token_set") is True,
          "saving without a token keeps the token and updates ENABLED",
          f"rc={rc} out={out[:300]!r}")

    rc, res, out, err = ubus_call("luci.mcpd run_sync", {"file": sync_file})
    check(isinstance(res, dict) and res.get("ok") is True,
          "run_sync runs mcp-sync and exits 0",
          f"rc={rc} out={out[:400]!r}")
    r = ssh_run(
        f"test \"$(cat /usr/share/mcp/acl/auto/{sync_lib}/rules.acl)\" "
        f"= 'read acme.sync get'")
    check(r.returncode == 0, "run_sync installs the synced ACL library")

    rc, res, out, err = ubus_call("luci.mcpd delete_sync_source", {"file": sync_file})
    check(isinstance(res, dict) and res.get("ok") is True,
          "delete_sync_source succeeds", f"rc={rc} out={out[:300]!r}")
    r = ssh_run(
        f"test ! -e /etc/mcpd/sync.d/{sync_file} && "
        f"test ! -e /etc/mcpd/sync.d/acl-{sync_lib}.token")
    check(r.returncode == 0, "delete_sync_source removes its token file")
    ubus_call("luci.mcpd delete_library", {"name": sync_lib})
    ssh_run(f"rm -rf {sync_dir}")

    # --- 4. 会话 ACL 经 HTTPS/HTTP /ubus 生效 ---
    rc, ses, out, err = ubus_call("session create", {"timeout": 600})
    sid = (ses or {}).get("ubus_rpc_session") if isinstance(ses, dict) else None
    check(bool(sid), "session create returns an id", f"rc={rc} out={out[:200]!r}")

    if sid:
        ubus_call("session set", {"ubus_rpc_session": sid,
                                  "values": {"token": "tok", "username": "root"}})
        ubus_call("session grant", {
            "ubus_rpc_session": sid, "scope": "ubus",
            "objects": [["luci.mcpd", "get_status"]],
        })
        ubus_call("session grant", {
            "ubus_rpc_session": sid, "scope": "access-group",
            "objects": [["luci-app-mcpd", "read"], ["luci-app-mcpd", "write"]],
        })

        def post_ubus(sid_, method, params):
            body = {"jsonrpc": "2.0", "id": 1, "method": "call",
                    "params": [sid_, "luci.mcpd", method, params]}
            payload = shlex.quote(json.dumps(body))
            return ssh_run(
                f"curl -sk -m 8 -X POST {scheme}://127.0.0.1/ubus -d {payload}")

        # Pick a working web scheme once (nginx https or uhttpd http).
        scheme = "https"
        probe = ssh_run("curl -sk -m 5 -o /dev/null -w '%{http_code}' "
                        "https://127.0.0.1/ubus")
        if not probe.stdout.strip().isdigit() or probe.stdout.strip() == "000":
            scheme = "http"
        print(f"  info web scheme: {scheme}")

        r = post_ubus(sid, "get_status", {})
        try:
            got = json.loads(r.stdout) if r.stdout.strip() else None
        except json.JSONDecodeError:
            got = None
        result = (got or {}).get("result") if isinstance(got, dict) else None
        check(isinstance(result, list) and result and result[0] == 0
              and isinstance(result[1], dict) and result[1].get("ok") is True,
              "authorized /ubus method is allowed by rpcd",
              f"out={r.stdout[:300]!r} err={r.stderr[:200]!r}")

        r = post_ubus(sid, "delete_library", {"name": "x"})
        try:
            got = json.loads(r.stdout) if r.stdout.strip() else None
        except json.JSONDecodeError:
            got = None
        err_obj = (got or {}).get("error") if isinstance(got, dict) else None
        check(isinstance(err_obj, dict) and err_obj.get("code") == -32002,
              "unauthorized /ubus method is denied with -32002",
              f"out={r.stdout[:300]!r}")

        # --- 5. LuCI page + static asset (session cookie) ---
        r = ssh_run(
            f"curl -sk -m 8 -o /tmp/mcpd_luci_probe -w '%{{http_code}}' "
            f"-H {shlex.quote(f'Cookie: sysauth_{scheme}=' + sid)} "
            f"{scheme}://127.0.0.1/cgi-bin/luci/admin/services/mcpd/status")
        check(r.stdout.strip() == "200", "LuCI MCPd page returns 200 with session",
              f"status={r.stdout!r} err={r.stderr[:200]!r}")

        r = ssh_run(
            f"curl -sk -m 8 {scheme}://127.0.0.1/luci-static/resources/view/mcpd/common.js")
        check(r.returncode == 0 and "get_status" in r.stdout,
              "static mcpd view asset is served",
              f"rc={r.returncode} out={r.stdout[:120]!r}")

        r = ssh_run(f"curl -sk -m 8 -o /dev/null -w '%{{http_code}}' "
                    f"{scheme}://127.0.0.1/cgi-bin/luci/admin/services/mcpd/status")
        check(r.stdout.strip() == "403",
              "LuCI MCPd page is 403 without a session",
              f"status={r.stdout!r}")

        ubus_call("session destroy", {"ubus_rpc_session": sid})

    print(f"\n{checks - failures}/{checks} device LuCI checks passed")
    return 1 if failures else 0


if __name__ == "__main__":
    sys.exit(main())
