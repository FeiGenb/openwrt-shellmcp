#!/usr/bin/env python3
"""device_approval_test.py - verify the approval queue on a REAL OpenWrt device

[意图] 证明 confirm 规则在真实设备上确实走"暂存 → 人工批准(真实 CLI)→ 放行一次"
     这条路,而不是只在 host 替身上成立。检查:
       1) confirm 调用不执行,返回暂存文本与审批 id;
       2) 批准前带 id 重试仍拒绝;
       3) `mcpd --approve <id>` 生效;
       4) 带 id 重试不再被审批闸门拦住(且暂存文件被消费);
       5) 重放同一 id 被拒。

[用法]
   MCPD_SSH_HOST=openwrt python3 tests/e2e/device_approval_test.py

[链路]
   ssh -F ~/.ssh/config <host> "/usr/sbin/mcpd -f"
"""
import json
import os
import re
import select
import subprocess
import sys
import time

SSH_HOST = os.environ.get("MCPD_SSH_HOST", "openwrt")
SSH_OPTS = [o for o in os.environ.get("MCPD_SSH_OPTS", "").split(" ") if o]
SSH_REMOTE = os.environ.get("MCPD_SSH_REMOTE", "/usr/sbin/mcpd -f")
SSH_CONFIG = os.environ.get("MCPD_SSH_CONFIG", os.path.expanduser("~/.ssh/config"))
SSH_BASE = ["ssh", "-F", SSH_CONFIG, *SSH_OPTS,
            "-o", "BatchMode=yes", "-o", "ConnectTimeout=5", SSH_HOST]
PENDING_DIR = "/usr/share/mcp/acl/pending"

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


def ssh_run(cmd, timeout=15):
    return subprocess.run(SSH_BASE + [cmd], capture_output=True, text=True,
                          timeout=timeout)


def read_line(proc, timeout=15.0):
    deadline = time.time() + timeout
    while time.time() < deadline:
        r, _, _ = select.select([proc.stdout], [], [],
                                max(0.0, deadline - time.time()))
        if not r:
            break
        line = proc.stdout.readline()
        if not line:
            break
        text = line.decode("utf-8", errors="replace").strip()
        if text:
            return json.loads(text)
    raise TimeoutError("no response from device mcpd")


def send(srv_state, method, params=None, notify=False):
    msg = {"jsonrpc": "2.0", "method": method}
    if not notify:
        srv_state["id"] += 1
        msg["id"] = srv_state["id"]
    if params is not None:
        msg["params"] = params
    proc = srv_state["proc"]
    proc.stdin.write((json.dumps(msg) + "\n").encode())
    proc.stdin.flush()


def call_tool(srv_state, name, arguments):
    send(srv_state, "tools/call", {"name": name, "arguments": arguments})
    resp = read_line(srv_state["proc"])
    result = (resp or {}).get("result") or {}
    text = ((result.get("content") or [{}])[0]).get("text", "")
    return result.get("isError"), text


def main():
    # Remove stale approval records so the test starts from a clean queue.
    ssh_run(f"rm -f {PENDING_DIR}/approval-*.json")

    proc = subprocess.Popen(SSH_BASE + [SSH_REMOTE], stdin=subprocess.PIPE,
                            stdout=subprocess.PIPE, stderr=subprocess.PIPE,
                            bufsize=0)
    state = {"proc": proc, "id": 0}

    try:
        send(state, "initialize", {
            "protocolVersion": "2025-06-18",
            "capabilities": {},
            "clientInfo": {"name": "device_approval_test", "version": "1.0"},
        })
        resp = read_line(proc)
        check((resp or {}).get("result", {}).get("protocolVersion") is not None,
              "initialize handshake on the device")

        send(state, "notifications/initialized", notify=True)

        is_error, text = call_tool(state, "ubus_call", {
            "object": "network.interface.loopback", "method": "renew",
        })
        check(is_error, "confirm call on device: first attempt is refused")
        check("staged" in text, "confirm call on device: approval request staged",
              text[:200])
        m = re.search(r"request '([0-9a-f]{8})'", text)
        approval_id = m.group(1) if m else ""
        check(bool(approval_id), "confirm call on device: id returned")

        if approval_id:
            is_error, text = call_tool(state, "ubus_call", {
                "object": "network.interface.loopback", "method": "renew",
                "approval": approval_id,
            })
            check(is_error, "unapproved id on device: still refused")
            check("not been approved" in text,
                  "unapproved id on device: refusal explains approval is missing")

            r = ssh_run(f"/usr/sbin/mcpd --approve {approval_id}")
            check(r.returncode == 0 and "approved" in r.stdout,
                  "mcpd --approve on device succeeds",
                  f"rc={r.returncode} out={r.stdout!r} err={r.stderr!r}")

            is_error, text = call_tool(state, "ubus_call", {
                "object": "network.interface.loopback", "method": "renew",
                "approval": approval_id,
            })
            check("requires human approval" not in text,
                  "approved call on device: gate no longer blocks",
                  text[:200])
            r = ssh_run(f"test -f {PENDING_DIR}/approval-{approval_id}.json")
            check(r.returncode != 0,
                  "approved call on device: approval record consumed")

            is_error, text = call_tool(state, "ubus_call", {
                "object": "network.interface.loopback", "method": "renew",
                "approval": approval_id,
            })
            check(is_error and "no approval request" in text,
                  "replay on device: consumed approval is refused",
                  text[:200])

        send(state, "ping")
        resp = read_line(proc)
        check((resp or {}).get("result") == {}, "server still alive on device")
    finally:
        try:
            proc.stdin.close()
        except Exception:
            pass
        try:
            proc.wait(timeout=5)
        except subprocess.TimeoutExpired:
            proc.kill()
            proc.wait()

    print(f"\n{checks - failures}/{checks} device approval checks passed")
    return 1 if failures else 0


if __name__ == "__main__":
    sys.exit(main())
