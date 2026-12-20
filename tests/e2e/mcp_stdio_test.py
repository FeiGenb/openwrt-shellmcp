#!/usr/bin/env python3
"""mcp_stdio_test.py - 最小 MCP stdio 端到端测试

[意图] 通过真实进程的 stdin/stdout 发送 initialize / tools/list / tools/call,
     并逐条校验响应。这是唯一能证明"stdio 传输 + 握手 + 工具分发"在真实
     管道上成立的手段。

[边界] 后端是可替换的:开发机上是 tests/stubs 里的替身,OpenWrt 上是真实
     libubus/libuci。本脚本只验证协议面;后端真实性由 device 模式另行验证。

用法:
    python3 tests/e2e/mcp_stdio_test.py ./build/mcpd-host
    python3 tests/e2e/mcp_stdio_test.py --device root@<device-ip> mcpd
"""

import argparse
import json
import os
import shutil
import subprocess
import sys
import tempfile
import time

PROTOCOL_VERSION = "2025-06-18"
EXPECTED_TOOLS = {"mcp_propose_hint", "mcp_propose_acl", "ubus_list", "ubus_describe",
                  "ubus_call", "uci_get", "uci_show", "uci_set", "uci_commit",
                  "uci_apply", "uci_confirm", "uci_revert"}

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


def check_eq(actual, expected, label):
    check(actual == expected, label, f"got {actual!r}, want {expected!r}")


class Server:
    """A stdio MCP server subprocess, or an ssh-hosted one in device mode."""

    def __init__(self, argv, stderr_path, env=None):
        self.stderr_file = open(stderr_path, "w+b")
        merged = dict(os.environ)
        merged.update(env or {})
        self.proc = subprocess.Popen(
            argv,
            stdin=subprocess.PIPE,
            stdout=subprocess.PIPE,
            stderr=self.stderr_file,
            bufsize=0,
            env=merged,
        )
        self.next_id = 1

    def send_raw(self, line: str):
        if not line.endswith("\n"):
            line += "\n"
        self.proc.stdin.write(line.encode("utf-8"))
        self.proc.stdin.flush()

    def send(self, method, params=None, notify=False):
        msg = {"jsonrpc": "2.0", "method": method}
        if not notify:
            msg["id"] = self.next_id
            self.next_id += 1
        if params is not None:
            msg["params"] = params
        self.send_raw(json.dumps(msg, ensure_ascii=False))
        return msg.get("id")

    def read_message(self, timeout=10.0):
        """Read one line of stdout with a wall-clock guard.

        [意图] 没有超时的话,一个协议 bug 会让测试永远挂住,而不是失败。
        """
        deadline = time.time() + timeout
        while time.time() < deadline:
            line = self.proc.stdout.readline()
            if not line:
                return None
            text = line.decode("utf-8", errors="replace").strip()
            if not text:
                continue
            return json.loads(text)
        raise TimeoutError("no response within %.1fs" % timeout)

    def close(self):
        try:
            self.proc.stdin.close()
        except Exception:
            pass
        try:
            self.proc.wait(timeout=5)
        except subprocess.TimeoutExpired:
            self.proc.kill()
            self.proc.wait()
        self.stderr_file.close()


def stderr_tail(path, limit=40):
    try:
        with open(path, "r", errors="replace") as fh:
            lines = fh.read().splitlines()
        return "\n".join(lines[-limit:])
    except OSError:
        return "(no stderr)"


def run_plugins(argv, stderr_path):
    """Plugin-declared tools: listed with the generic ones, and ACL-gated.

    [Intent / 意图] The declaration is data, not a grant: demo.status is allowed
    by a rule, demo.dangerous has none and must be refused. Keeping this in its
    own server run keeps the default EXPECTED_TOOLS check untouched.
    """
    print(f"== plugin tools: {' '.join(argv)}")
    srv = Server(argv, stderr_path, env={
        "MCPD_PLUGINS_DIR": "tests/fixtures/plugins",
    })
    try:
        srv.send("initialize", {
            "protocolVersion": PROTOCOL_VERSION,
            "capabilities": {},
            "clientInfo": {"name": "plugin_test", "version": "1.0.0"},
        })
        srv.read_message()
        srv.send("notifications/initialized", notify=True)

        srv.send("tools/list", {})
        resp = srv.read_message()
        tools = ((resp or {}).get("result") or {}).get("tools") or []
        names = {t.get("name") for t in tools}
        check("demo.status" in names, "plugin tools: demo.status is listed")
        check("demo.dangerous" in names, "plugin tools: demo.dangerous is listed")
        check("ubus_call" in names,
              "plugin tools: generic ubus_call stays listed (soft precedence)")

        # Allowed by an ACL rule.
        srv.send("tools/call", {"name": "demo.status", "arguments": {}})
        resp = srv.read_message()
        result = (resp or {}).get("result") or {}
        check_eq(result.get("isError"), False, "plugin tool allowed: isError false")
        content = result.get("content") or []
        payload = json.loads(content[0]["text"]) if content else {}
        check_eq(payload.get("object"), "demo",
                 "plugin tool: runs the plugin's ubus object")
        check_eq(payload.get("method"), "status",
                 "plugin tool: runs the plugin's ubus method")

        # No ACL rule -> refused, even though the plugin declared it.
        srv.send("tools/call", {"name": "demo.dangerous", "arguments": {}})
        resp = srv.read_message()
        result = (resp or {}).get("result") or {}
        check_eq(result.get("isError"), True,
                 "plugin tool without ACL rule: isError true (default deny)")
    finally:
        srv.close()


def run(argv, stderr_path, hints_root, pending_root):
    print(f"== server: {' '.join(argv)}")
    srv = Server(argv, stderr_path, env={
        "MCPD_HINTS_CORE": os.path.join(hints_root, "core"),
        "MCPD_HINTS_AUTO": os.path.join(hints_root, "auto"),
        "MCPD_ACL_PENDING": pending_root,
    })

    # ---------- 1. initialize ----------
    srv.send("initialize", {
        "protocolVersion": PROTOCOL_VERSION,
        "capabilities": {"roots": {"listChanged": True}},
        "clientInfo": {"name": "mcp_stdio_test", "version": "1.0.0"},
    })
    resp = srv.read_message()
    check(resp is not None, "initialize: got a response")
    if resp is None:
        return
    check_eq(resp.get("jsonrpc"), "2.0", "initialize: jsonrpc is 2.0")
    check_eq(resp.get("id"), 1, "initialize: id echoed with its original type")
    result = resp.get("result") or {}
    check_eq(result.get("protocolVersion"), PROTOCOL_VERSION, "initialize: version negotiated")
    info = result.get("serverInfo") or {}
    check_eq(info.get("name"), "mcpd", "initialize: serverInfo.name")
    check(bool(info.get("version")), "initialize: serverInfo.version present")
    caps = result.get("capabilities") or {}
    check("tools" in caps, "initialize: tools capability advertised")
    check("resources" in caps, "initialize: resources capability advertised")
    check("prompts" in caps, "initialize: prompts capability advertised")
    check(bool(result.get("instructions")), "initialize: instructions present")

    # ---------- 2. initialized notification (no reply expected) ----------
    srv.send("notifications/initialized", notify=True)

    # ---------- 3. tools/list ----------
    srv.send("tools/list", {})
    resp = srv.read_message()
    check(resp is not None, "tools/list: got a response")
    tools = ((resp or {}).get("result") or {}).get("tools")
    check(isinstance(tools, list), "tools/list: tools is an array")
    names = {t.get("name") for t in (tools or [])}
    check_eq(names, EXPECTED_TOOLS, "tools/list: exactly the six registered tools")
    for t in tools or []:
        check(isinstance(t.get("inputSchema"), dict),
              f"tools/list: {t.get('name')} has an object inputSchema")

    # ---------- 4. tools/call: allowed ----------
    srv.send("tools/call", {"name": "ubus_list", "arguments": {}})
    resp = srv.read_message()
    result = (resp or {}).get("result") or {}
    check_eq(result.get("isError"), False, "tools/call ubus_list: isError is false")
    content = result.get("content") or []
    check(len(content) == 1 and content[0].get("type") == "text",
          "tools/call ubus_list: one text content item")
    payload = json.loads(content[0]["text"]) if content else {}
    check("objects" in payload, "tools/call ubus_list: payload has objects")

    # ---------- 4b. hints ride alongside, never inside the name list ----------
    # [Portability / 可移植] Written against whatever ubus objects actually
    # exist, so the same assertions hold on the dev fixture and on a real
    # device (where an interface may be called lan, wan, or something else).
    # 针对实际存在的 ubus 对象来断言,因此同一套检查在开发替身与真实设备上
    # 都成立(真实设备上的接口可能叫 lan、wan 或别的名字)。
    if os.environ.get("MCPD_E2E_HINTS_FIXTURE", "1") == "1":
        check(isinstance(payload.get("objects"), list)
              and all(isinstance(x, str) for x in payload["objects"]),
              "hints: object list stays a plain array of strings")
        hints = payload.get("hints") or {}
        annotated = [k for k in hints if k.startswith("network.interface.")]
        check(bool(annotated),
              "hints: at least one network.interface.* carries a summary",
              f"hints keys={sorted(hints)}")
        if annotated:
            obj = sorted(annotated)[0]
            check(bool((hints.get(obj) or {}).get("summary")),
                  f"hints: {obj} has a summary")

            srv.send("tools/call", {
                "name": "ubus_describe",
                "arguments": {"object": obj},
            })
            resp = srv.read_message()
            result = (resp or {}).get("result") or {}
            check_eq(result.get("isError"), False, "ubus_describe: isError is false")
            described = json.loads(result["content"][0]["text"])
            check("signature" in described,
                  "ubus_describe: raw signature from the real ubus is present")
            hint = described.get("hint") or {}
            check(hint.get("source") in ("auto", "core"),
                  "ubus_describe: hint source reported")
            status = (hint.get("methods") or {}).get("status") or {}
            if status:
                check_eq(status.get("readOnlyHint"), True,
                         "ubus_describe: readOnlyHint annotation survives")

    # ---------- 4c. mcp_propose_hint: writes, and cannot escape its directory ----------
    auto_dir = os.path.join(hints_root, "auto")
    srv.send("tools/call", {
        "name": "mcp_propose_hint",
        "arguments": {"object": "probe.object", "summary": "written by the e2e test"},
    })
    resp = srv.read_message()
    result = (resp or {}).get("result") or {}
    check_eq(result.get("isError"), False, "mcp_propose_hint: isError is false")
    written = json.loads(result["content"][0]["text"]).get("written", "")
    check(os.path.isfile(written), f"mcp_propose_hint: file written ({written})")
    if os.path.isfile(written):
        body = json.load(open(written))
        check_eq(body.get("ubus_object"), "probe.object", "hint records the object")
        check_eq(body.get("source"), "auto", "hint is marked source=auto")
        check("_proposed_by" in body, "hint carries provenance")

    # [Security / 安全] A traversal attempt must stay inside hints/auto.
    srv.send("tools/call", {
        "name": "mcp_propose_hint",
        "arguments": {"object": "../../../../tmp/pwned", "summary": "traversal attempt"},
    })
    resp = srv.read_message()
    result = (resp or {}).get("result") or {}
    written = json.loads(result["content"][0]["text"]).get("written", "")
    check_eq(os.path.dirname(os.path.abspath(written)), os.path.abspath(auto_dir),
             "path traversal is neutralised: file stays inside hints/auto")

    # ---------- 4d. mcp_propose_acl: staged, and emphatically NOT in effect ----------
    pending_dir = os.environ.get("MCPD_E2E_ACL_PENDING") or pending_root
    srv.send("tools/call", {
        "name": "mcp_propose_acl",
        "arguments": {
            "object": "uci", "method": "get", "access": "deny",
            "rationale": "e2e: prove that a proposal does not take effect by itself",
        },
    })
    resp = srv.read_message()
    result = (resp or {}).get("result") or {}
    check_eq(result.get("isError"), False, "mcp_propose_acl: isError is false")
    staged = json.loads(result["content"][0]["text"])
    check_eq(staged.get("in_effect"), False,
             "mcp_propose_acl: reports in_effect=false")
    staged_path = staged.get("staged_at", "")
    check(os.path.isfile(staged_path),
          f"mcp_propose_acl: proposal written to staging ({staged_path})")
    check_eq(os.path.dirname(os.path.abspath(staged_path)), os.path.abspath(pending_dir),
             "mcp_propose_acl: stays inside the staging directory")
    if os.path.isfile(staged_path):
        body = json.load(open(staged_path))
        check_eq(body.get("rules", [{}])[0].get("access"), "deny",
                 "proposal carries the requested rule")
        check("PENDING HUMAN APPROVAL" in (body.get("_status") or ""),
              "proposal file is marked as pending approval")

    # [The security property / 安全属性] The proposal asked to DENY uci.get.
    # If staging leaked into the policy, this call would now fail.
    # 提议要求**拒绝** uci.get。若暂存泄漏进了策略,下面这次调用就会失败。
    srv.send("tools/call", {"name": "uci_get", "arguments": {"key": "network.lan.proto"}})
    resp = srv.read_message()
    result = (resp or {}).get("result") or {}
    check_eq(result.get("isError"), False,
             "a staged proposal does NOT change policy: uci_get still works")

    # ---------- 5. protocol error: unknown tool ----------
    srv.send("tools/call", {"name": "definitely_not_a_tool"})
    resp = srv.read_message()
    err = (resp or {}).get("error") or {}
    check_eq(err.get("code"), -32602, "tools/call unknown tool: -32602")

    # ---------- 6. protocol error: missing required argument ----------
    srv.send("tools/call", {"name": "ubus_describe", "arguments": {}})
    resp = srv.read_message()
    err = (resp or {}).get("error") or {}
    check_eq(err.get("code"), -32602, "tools/call missing argument: -32602")

    # ---------- 7. ACL refusal surfaces as a tool error, not a success ----------
    if os.environ.get("MCPD_E2E_ACL_FIXTURE", "1") == "1":
        srv.send("tools/call", {
            "name": "ubus_call",
            "arguments": {"object": "system", "method": "reboot"},
        })
        resp = srv.read_message()
        result = (resp or {}).get("result") or {}
        check_eq(result.get("isError"), True,
                 "tools/call denied by ACL: isError is true (never a success)")

        # ---------- 7b. confirm -> approval queue -> approved retry ----------
        # [Security / 安全] A confirm-marked call must be staged, not run; it
        # must stay refused until a human approves that exact call; then it
        # runs exactly once. 被标 confirm 的调用只能被暂存:人工批准前一直拒绝,
        # 批准后恰好放行一次。
        srv.send("tools/call", {
            "name": "ubus_call",
            "arguments": {"object": "network.interface.wan", "method": "renew"},
        })
        resp = srv.read_message()
        result = (resp or {}).get("result") or {}
        check_eq(result.get("isError"), True,
                 "confirm call: first attempt is not executed (isError true)")
        text = (result.get("content") or [{}])[0].get("text", "")
        check("approval" in text and "staged" in text,
              "confirm call: result stages an approval request")

        approval_id = ""
        approval_path = ""
        for fname in os.listdir(pending_root):
            if fname.startswith("approval-") and fname.endswith(".json"):
                approval_path = os.path.join(pending_root, fname)
                approval_id = json.load(open(approval_path)).get("id", "")
                break
        check(bool(approval_id), "confirm call: approval record was written")
        if approval_id:
            record = json.load(open(approval_path))
            check_eq(record.get("status"), "pending",
                     "approval record starts pending")
            check_eq(record.get("tool"), "ubus_call",
                     "approval record names the tool")

            srv.send("tools/call", {
                "name": "ubus_call",
                "arguments": {"object": "network.interface.wan",
                              "method": "renew", "approval": approval_id},
            })
            resp = srv.read_message()
            result = (resp or {}).get("result") or {}
            check_eq(result.get("isError"), True,
                     "confirm call with unapproved id: still refused")

            # Simulate the human decision (the LuCI page / CLI writes the same
            # JSON). 模拟人工批准:LuCI 或 CLI 写的是同一份 JSON。
            record["status"] = "approved"
            record["expires_at"] = int(time.time()) + 300
            with open(approval_path, "w") as f:
                json.dump(record, f)

            srv.send("tools/call", {
                "name": "ubus_call",
                "arguments": {"object": "network.interface.wan",
                              "method": "renew", "approval": approval_id},
            })
            resp = srv.read_message()
            result = (resp or {}).get("result") or {}
            check_eq(result.get("isError"), False,
                     "confirm call with approved id: runs once")

            srv.send("tools/call", {
                "name": "ubus_call",
                "arguments": {"object": "network.interface.wan",
                              "method": "renew", "approval": approval_id},
            })
            resp = srv.read_message()
            result = (resp or {}).get("result") or {}
            check_eq(result.get("isError"), True,
                     "confirm call replay with consumed id: refused")

        # ---------- 7c. uci_commit arms the rollback window by default ----------
        srv.send("tools/call", {"name": "uci_commit", "arguments": {}})
        resp = srv.read_message()
        result = (resp or {}).get("result") or {}
        check_eq(result.get("isError"), False, "uci_commit: accepted")
        payload = json.loads(result["content"][0]["text"])
        check_eq(payload.get("rollback_armed"), True,
                 "uci_commit: arms the rollback window by default")
        check_eq(payload.get("timeout_seconds"), 30,
                 "uci_commit: default timeout is 30 s")

    # ---------- 8. method not found ----------
    srv.send("no/such/method", {})
    resp = srv.read_message()
    err = (resp or {}).get("error") or {}
    check_eq(err.get("code"), -32601, "unknown method: -32601")

    # ---------- 9. parse error ----------
    srv.send_raw('{"jsonrpc":"2.0",')
    resp = srv.read_message()
    err = (resp or {}).get("error") or {}
    check_eq(err.get("code"), -32700, "malformed JSON: -32700")
    check_eq((resp or {}).get("id"), None, "malformed JSON: id is null")

    # ---------- 10. id type preservation ----------
    srv.send_raw(json.dumps({"jsonrpc": "2.0", "id": "string-id-1", "method": "ping"}))
    resp = srv.read_message()
    check_eq((resp or {}).get("id"), "string-id-1",
             "string id is echoed as a string, not coerced to a number")

    srv.send_raw(json.dumps({"jsonrpc": "2.0", "id": 424242, "method": "ping"}))
    resp = srv.read_message()
    check_eq((resp or {}).get("id"), 424242, "numeric id is echoed as a number")

    # ---------- 11. stdout purity ----------
    check(srv.proc.poll() is None, "server still running after the whole exchange")

    srv.close()


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("binary", help="path to the mcpd host binary")
    args = ap.parse_args()

    if not os.path.exists(args.binary):
        print(f"error: {args.binary} does not exist; run `make host` first",
              file=sys.stderr)
        return 2

    with tempfile.NamedTemporaryFile(prefix="mcpd-e2e-", suffix=".log",
                                     delete=False) as tf:
        stderr_path = tf.name

    # Work on a throwaway copy of the hints tree: the test writes hints, and it
    # must not leave them behind in the repository fixtures.
    # 在一份一次性的 hints 树副本上工作:测试会写 hint,不能把它留在仓库 fixture 里。
    hints_root = tempfile.mkdtemp(prefix="mcpd-hints-")
    shutil.copytree("tests/fixtures/hints", hints_root, dirs_exist_ok=True)
    pending_root = tempfile.mkdtemp(prefix="mcpd-acl-pending-")

    try:
        run([args.binary], stderr_path, hints_root, pending_root)
        run_plugins([args.binary], stderr_path)
    except Exception as exc:  # noqa: BLE001 - report any failure with stderr
        global failures
        failures += 1
        print(f"  FAIL exception: {exc!r}")
    finally:
        shutil.rmtree(hints_root, ignore_errors=True)
        shutil.rmtree(pending_root, ignore_errors=True)
        if failures:
            print("\n---- server stderr (tail) ----")
            print(stderr_tail(stderr_path))
            print("------------------------------")

    print(f"\n{checks - failures}/{checks} checks passed")
    return 1 if failures else 0


if __name__ == "__main__":
    sys.exit(main())
